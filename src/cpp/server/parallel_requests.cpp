#include "lemon/parallel_requests.h"

#include "lemon/utils/custom_args.h"

#include <algorithm>
#include <limits>
#include <optional>
#include <stdexcept>

namespace lemon::parallel {
namespace {

// The value of the last `--flag value` or `--flag=value` among the names, if any.
std::optional<std::string> flag_value(const std::vector<std::string>& args,
                                      std::initializer_list<const char*> names) {
    std::optional<std::string> found;
    for (std::size_t i = 0; i < args.size(); ++i) {
        for (const char* name : names) {
            const std::string flag = name;
            if (args[i] == flag && i + 1 < args.size()) {
                found = args[i + 1];
            } else if (args[i].rfind(flag + "=", 0) == 0) {
                found = args[i].substr(flag.size() + 1);
            }
        }
    }
    return found;
}

bool has_flag(const std::vector<std::string>& args, std::initializer_list<const char*> names) {
    for (const auto& arg : args) {
        const std::string token = arg.substr(0, arg.find('='));
        for (const char* name : names) {
            if (token == name) return true;
        }
    }
    return false;
}

int whole_number(const std::optional<std::string>& text) {
    if (!text || text->empty() || text->size() > 6 ||
        text->find_first_not_of("0123456789") != std::string::npos) {
        return 0;
    }
    return std::stoi(*text);
}

std::int64_t count(const json& object, const char* key) {
    if (!object.is_object()) return 0;
    const auto it = object.find(key);
    if (it == object.end() || !it->is_number_integer()) return 0;
    const auto n = it->get<std::int64_t>();
    return n > 0 ? n : 0;
}

}  // namespace

int requested(const json& value) {
    if (value.is_null()) return 0;
    if (!value.is_number_integer() || value.get<std::int64_t>() < 0 ||
        value.get<std::int64_t>() > kMaxRequests) {
        throw std::invalid_argument(std::string(kOption) + " must be an integer from 0 to " +
                                    std::to_string(kMaxRequests));
    }
    return value.get<int>();
}

std::string drop_legacy_parallel_pin(const std::string& llamacpp_args) {
    // Split as utils::parse_custom_args does, keeping where each argument sits
    // in the string, so only the pin is cut and every other byte stays as written.
    struct Argument {
        std::string text;
        std::size_t begin = 0;
        std::size_t end = 0;
    };
    std::vector<Argument> arguments;
    Argument current;
    bool started = false;
    bool in_quotes = false;
    char quote = '\0';
    for (std::size_t i = 0; i < llamacpp_args.size(); ++i) {
        const char c = llamacpp_args[i];
        if (!in_quotes && c == ' ') {
            if (!current.text.empty()) {
                current.end = i;
                arguments.push_back(current);
            }
            current = Argument{};
            started = false;
            continue;
        }
        if (!started) {
            current.begin = i;
            started = true;
        }
        if (!in_quotes && (c == '"' || c == '\'')) {
            in_quotes = true;
            quote = c;
        } else if (in_quotes && c == quote) {
            in_quotes = false;
        } else {
            current.text += c;
        }
    }
    if (!current.text.empty()) {
        current.end = llamacpp_args.size();
        arguments.push_back(current);
    }

    std::string kept;
    std::size_t copied = 0;
    bool dropped = false;
    for (std::size_t i = 0; i < arguments.size(); ++i) {
        const std::string& text = arguments[i].text;
        std::size_t last = i;
        if ((text == "--parallel" || text == "-np") && i + 1 < arguments.size() &&
            arguments[i + 1].text == "1") {
            last = i + 1;
        } else if (text != "--parallel=1" && text != "-np=1") {
            continue;
        }
        // The spaces after the pin go with it, or those before it at the end.
        std::size_t cut_begin = arguments[i].begin;
        std::size_t cut_end = arguments[last].end;
        if (last + 1 < arguments.size()) {
            cut_end = arguments[last + 1].begin;
        } else if (i > 0) {
            cut_begin = std::max(arguments[i - 1].end, copied);
        }
        kept.append(llamacpp_args, copied, cut_begin - copied);
        copied = cut_end;
        dropped = true;
        i = last;
    }
    if (!dropped) return llamacpp_args;
    kept.append(llamacpp_args, copied, std::string::npos);
    return kept;
}

bool recipe_supported(const std::string& recipe) {
    return recipe == "llamacpp" || recipe == "gufo" || recipe == "loom";
}

int total_llama_context(int per_request, int requests) {
    if (requests <= 1) return per_request;
    if (per_request <= 0 || per_request > std::numeric_limits<int>::max() / requests) {
        throw std::invalid_argument(std::string(kOption) +
                                    " needs a positive per-request context size that fits " +
                                    std::to_string(requests) + " requests");
    }
    return per_request * requests;
}

std::int64_t per_request_auto_context(std::int64_t total, int requests) {
    if (total <= 0 || requests <= 1) return total;
    const std::int64_t aligned = (total / requests / 512) * 512;
    if (aligned < 512) {
        throw std::invalid_argument("Not enough memory for " + std::to_string(requests) +
                                    " parallel requests at an automatic context size; "
                                    "choose fewer requests or a fixed ctx_size");
    }
    return aligned;
}

std::string llama_slots_problem(const json& slots, int requests, std::int64_t context) {
    if (!slots.is_array()) return "llama-server did not list its slots";
    if (slots.size() != static_cast<std::size_t>(requests)) {
        return "llama-server started " + std::to_string(slots.size()) + " slots, not " +
               std::to_string(requests);
    }
    for (const auto& slot : slots) {
        const std::int64_t n_ctx = count(slot, "n_ctx");
        if (n_ctx < context) {
            return "a llama-server slot holds " + std::to_string(n_ctx) + " tokens, not " +
                   std::to_string(context);
        }
    }
    return "";
}

std::string gufo_props_problem(const json& props, int requests) {
    const std::int64_t sessions = count(props, "total_slots");
    if (sessions == requests) return "";
    if (sessions == 0) return "gufo did not report its sessions";
    return "gufo started " + std::to_string(sessions) + " sessions, not " +
           std::to_string(requests);
}

json Report::to_json() const {
    json out = json::object();
    if (requests > 0) out["requests"] = requests;
    if (context_tokens > 0) out["context_tokens"] = context_tokens;
    if (!kv.empty()) out["kv"] = kv;
    if (!on_overflow.empty()) out["on_overflow"] = on_overflow;
    if (!out.empty()) out["verified"] = verified;
    return out;
}

Report llama_report(const json& slots, const std::vector<std::string>& launch_args,
                    std::int64_t context_tokens) {
    Report r;
    r.context_tokens = context_tokens;
    if (slots.is_array() && !slots.empty()) {
        r.requests = static_cast<int>(slots.size());
        std::int64_t smallest = 0;
        for (const auto& slot : slots) {
            const std::int64_t n = count(slot, "n_ctx");
            if (n > 0 && (smallest == 0 || n < smallest)) smallest = n;
        }
        if (smallest > 0) r.context_tokens = smallest;
        r.verified = true;
    } else {
        const int parallel = whole_number(flag_value(launch_args, {"--parallel", "-np"}));
        if (parallel > 0) r.requests = parallel;
    }
    // llama-server shares one KV buffer across slots when the last KV-mode flag
    // asks for it, and without one when it picks the slot count itself. A
    // request that outgrows the buffer fails.
    std::optional<bool> unified_flag;
    for (const auto& arg : launch_args) {
        if (arg == "--kv-unified" || arg == "-kvu") unified_flag = true;
        if (arg == "--no-kv-unified" || arg == "-no-kvu") unified_flag = false;
    }
    const bool unified = unified_flag.value_or(
        whole_number(flag_value(launch_args, {"--parallel", "-np"})) == 0);
    if (r.requests == 1 || !unified) {
        r.kv = "per_request";
    } else {
        r.kv = "shared";
        r.on_overflow = "error";
    }
    return r;
}

Report gufo_report(const json& props, const std::vector<std::string>& launch_args,
                   std::int64_t context_tokens) {
    Report r;
    r.context_tokens = context_tokens;
    r.requests = static_cast<int>(count(props, "total_slots"));
    r.verified = r.requests > 0;
    if (r.requests == 0) {
        const auto sessions = flag_value(launch_args, {"--sessions", "-j"});
        r.requests = sessions ? whole_number(sessions) : 1;  // gufo's default is one session
    }
    // Sessions that share their state admit a request when its prompt and the
    // start of its reply fit, and make it wait otherwise. Gufo can also share
    // session memory without reporting it (v0.40.0 on Linux), so an unverified
    // fallback report says nothing about allocation rather than guess.
    if (count(props, "max_prompt_tokens") > 0) {
        r.kv = "shared";
        r.on_overflow = "queue";
    } else if (r.verified) {
        r.kv = "per_request";
    }
    return r;
}

Report loom_report(int requests, std::int64_t context_tokens) {
    Report r;
    r.context_tokens = context_tokens;
    if (requests > 1) {
        r.requests = requests;
        // An elastic pool backs every session's logical context, but not
        // necessarily all of them at full length at once.
        r.kv = "shared";
    }
    return r;
}

Report vllm_report(const std::vector<std::string>& launch_args, std::int64_t context_tokens) {
    Report r;
    r.context_tokens = context_tokens;
    r.requests = whole_number(flag_value(launch_args, {"--max-num-seqs"}));
    r.kv = "paged";
    r.on_overflow = "queue";
    return r;
}

std::vector<std::string> gufo_session_args(int requests, const std::vector<std::string>& custom) {
    if (requests <= 0) return {};
    if (has_flag(custom, {"--sessions", "-j"})) {
        throw std::invalid_argument(std::string(kOption) +
                                    " sets gufo's sessions; remove --sessions from the custom arguments");
    }
    return {"--sessions", std::to_string(requests)};
}

json loom_deployment(const std::string& name, const std::string& card_path,
                     const std::string& preset, int requests,
                     const std::vector<std::string>& custom) {
    const auto backing = flag_value(custom, {"--pool_backing"});
    if (backing && *backing == "fixed") {
        throw std::invalid_argument(std::string(kOption) +
                                    " on Loom needs an elastic pool; remove --pool_backing=fixed "
                                    "from loom_args");
    }
    json reference = {{"path", card_path}};
    if (!preset.empty()) reference["preset"] = preset;
    return {{"name", name},
            {"model", std::move(reference)},
            {"definition", {{"kind", "text"}, {"max_sessions", requests}, {"rows", requests}}}};
}

std::vector<std::string> loom_deployment_args(const std::vector<std::string>& argv,
                                              const std::string& deployment_path) {
    std::vector<std::string> out;
    for (std::size_t i = 0; i < argv.size(); ++i) {
        const std::string& arg = argv[i];
        if (arg.rfind("--model=", 0) == 0) {
            out.push_back("--model=" + deployment_path);
            continue;
        }
        // The deployment names the preset; the card's fixed pool would split one
        // context across the rows.
        if (arg.rfind("--preset=", 0) == 0 || arg.rfind("--pool_backing=", 0) == 0) continue;
        if (arg == "--preset" || arg == "--pool_backing") {
            ++i;
            continue;
        }
        out.push_back(arg);
    }
    out.push_back("--pool_backing=elastic");
    return out;
}

}  // namespace lemon::parallel
