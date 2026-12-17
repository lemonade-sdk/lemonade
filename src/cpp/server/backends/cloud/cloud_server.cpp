#include "backend_definition_resources.h"
#include "lemon/backends/backend_utils.h"
#include "lemon/backends/cloud/cloud_server.h"
#include "lemon/backends/configured/backend_definition_store.h"
#include "lemon/backends/configured/configured_backend_entry.h"
#include "lemon/cloud_provider_registry.h"
#include "lemon/model_types.h"
#include "lemon/utils/aixlog.hpp"
#include "lemon/utils/http_client.h"
#include "lemon/wrapped_server.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstddef>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace lemon::backends::cloud {
namespace {

constexpr std::size_t kMaxModelInfoBodyBytes = 8 * 1024 * 1024;

const std::vector<std::string> kEffortTiers = {
    "none", "minimal", "low", "medium", "high", "xhigh", "max", "ultra"};

bool id_contains(const std::string& id, const std::string& needle) {
    return id.find(needle) != std::string::npos;
}

ModelType infer_type(const std::string& id) {
    if (id_contains(id, "flux") || id_contains(id, "stable-diffusion") ||
        id_contains(id, "sdxl") || id_contains(id, "sd-") ||
        id_contains(id, "dall-e") || id_contains(id, "gpt-image") ||
        id_contains(id, "chatgpt-image") || id_contains(id, "sora")) {
        return ModelType::IMAGE;
    }
    if (id_contains(id, "tts")) return ModelType::TTS;
    if (id_contains(id, "whisper") || id_contains(id, "transcribe") ||
        id_contains(id, "realtime") || id_contains(id, "audio")) {
        return ModelType::TRANSCRIPTION;
    }
    if (id_contains(id, "rerank")) return ModelType::RERANKING;
    if (id_contains(id, "embed") || id_contains(id, "bge-") ||
        id_contains(id, "nomic-") || id_contains(id, "moderation")) {
        return ModelType::EMBEDDING;
    }
    return ModelType::LLM;
}

bool is_chat_model(const json& m) {
    if (!m.is_object() || !m.contains("id") || !m["id"].is_string()) return false;
    if (m.contains("kind") && m["kind"].is_string()) {
        const std::string kind = m["kind"].get<std::string>();
        if (kind == "FLUMINA_BASE_MODEL" ||
            kind.find("IMAGE") != std::string::npos ||
            kind.find("AUDIO") != std::string::npos ||
            kind.find("VIDEO") != std::string::npos ||
            kind.find("EMBED") != std::string::npos) {
            return false;
        }
    }
    if (m.contains("supports_chat") && m["supports_chat"].is_boolean()) {
        return m["supports_chat"].get<bool>();
    }
    if (m.contains("capabilities") && m["capabilities"].is_array()) {
        for (const auto& cap : m["capabilities"]) {
            if (!cap.is_string()) continue;
            const std::string s = cap.get<std::string>();
            if (s == "chat" || s == "chat.completions" || s == "completion") return true;
        }
        return false;
    }
    if (m.contains("architecture") && m["architecture"].is_object()) {
        const auto& arch = m["architecture"];
        if (arch.contains("modality") && arch["modality"].is_string()) {
            return arch["modality"].get<std::string>().find("->text") != std::string::npos;
        }
    }
    if (m.contains("type") && m["type"].is_string()) {
        const std::string t = m["type"].get<std::string>();
        if (t == "chat" || t == "language" || t == "code") return true;
        if (t == "image" || t == "embedding" || t == "rerank" ||
            t == "moderation" || t == "audio") return false;
    }
    return infer_type(m["id"].get<std::string>()) == ModelType::LLM;
}

std::vector<std::string> chat_labels() {
    return {"cloud", "chat"};
}

std::optional<bool> explicit_flag(const json& m, std::initializer_list<const char*> keys) {
    if (!m.is_object()) return std::nullopt;
    bool saw = false;
    bool value = false;
    for (const char* key : keys) {
        const auto it = m.find(key);
        if (it != m.end() && it->is_boolean()) {
            saw = true;
            value = it->get<bool>() || value;
        }
    }
    if (!saw) return std::nullopt;
    return value;
}

std::string to_lower(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return s;
}

bool reports_modality_list(const json& m, bool input) {
    if (!m.is_object()) return false;
    const char* top_key = input ? "input_modalities" : "output_modalities";
    if (m.contains(top_key) && m[top_key].is_array()) return true;
    if (input && m.contains("modalities") && m["modalities"].is_array()) return true;
    if (m.contains("modalities") && m["modalities"].is_object()) {
        const char* sub_key = input ? "input" : "output";
        if (m["modalities"].contains(sub_key) && m["modalities"][sub_key].is_array()) return true;
    }
    if (m.contains("architecture") && m["architecture"].is_object()) {
        const char* arch_key = input ? "input_modalities" : "output_modalities";
        if (m["architecture"].contains(arch_key) && m["architecture"][arch_key].is_array()) return true;
    }
    return false;
}

std::vector<std::string> capability_labels(const json& m) {
    std::vector<std::string> labels;
    if (!m.is_object()) return labels;

    auto array_has = [](const json& arr, std::string_view needle) -> bool {
        if (!arr.is_array()) return false;
        for (const auto& e : arr) {
            if (!e.is_string()) continue;
            if (to_lower(e.get<std::string>()) == needle) return true;
        }
        return false;
    };

    std::optional<bool> input_decision;
    if (reports_modality_list(m, true)) {
        const auto resolved = parse_cloud_modalities(m).first;
        input_decision = std::find(resolved.begin(), resolved.end(), "image") != resolved.end();
    }

    const std::optional<bool> vision_flag =
        explicit_flag(m, {"supports_image_input", "supports_vision", "vision"});
    bool vision = vision_flag.value_or(input_decision.value_or(false));

    const json params = m.value("supported_parameters", json::array());
    const json caps = m.value("capabilities", json::array());
    const json openai_params = m.value("supported_openai_params", json::array());
    const std::optional<bool> tools_flag =
        explicit_flag(m, {"supports_tools", "function_calling", "supports_function_calling"});
    bool tools = tools_flag.value_or(
        array_has(params, "tools") || array_has(params, "tool_choice") ||
        array_has(caps, "tools") || array_has(caps, "function_calling") ||
        array_has(caps, "tool_calling") ||
        array_has(openai_params, "tools") || array_has(openai_params, "tool_choice"));

    const std::optional<bool> reasoning_flag = explicit_flag(m, {"reasoning", "supports_reasoning"});
    bool reasoning = reasoning_flag.value_or(
        array_has(params, "reasoning") || array_has(params, "include_reasoning") ||
        array_has(openai_params, "reasoning") || array_has(openai_params, "include_reasoning"));
    if (!reasoning_flag.has_value()) {
        for (const auto& tier : kEffortTiers) {
            const std::string key = "supports_" + tier + "_reasoning_effort";
            if (explicit_flag(m, {key.c_str()}).value_or(false)) reasoning = true;
        }
    }

    const bool has_vision_meta = m.contains("supports_image_input") ||
                                 m.contains("supports_vision") || m.contains("vision") ||
                                 m.contains("input_modalities") || m.contains("capabilities") ||
                                 reports_modality_list(m, true);
    const bool has_tools_meta = m.contains("supports_tools") ||
                                m.contains("function_calling") ||
                                m.contains("supports_function_calling") ||
                                m.contains("capabilities") ||
                                m.contains("supported_parameters") ||
                                m.contains("supported_openai_params");
    const bool has_reasoning_meta = m.contains("reasoning") ||
                                    m.contains("supports_reasoning") ||
                                    m.contains("supported_parameters") ||
                                    m.contains("supported_openai_params") ||
                                    m.contains("reasoning_effort_levels") ||
                                    m.contains("supported_efforts");
    if (m.contains("id") && m["id"].is_string()) {
        const std::string id = to_lower(m["id"].get<std::string>());
        if (!has_vision_meta &&
            (id_contains(id, "gpt-4o") || id_contains(id, "gpt-4.1") ||
             id_contains(id, "gpt-5") || id_contains(id, "-vl") ||
             id_contains(id, "vision") || id_contains(id, "llava") ||
             id_contains(id, "pixtral"))) {
            vision = true;
        }
        if (!has_tools_meta &&
            (id_contains(id, "gpt-4") || id_contains(id, "gpt-5") ||
             id_contains(id, "o1") || id_contains(id, "o3") || id_contains(id, "o4"))) {
            tools = true;
        }
        if (!has_reasoning_meta &&
            (id_contains(id, "o1") || id_contains(id, "o3") || id_contains(id, "o4") ||
             id_contains(id, "reason") || id_contains(id, "-thinking"))) {
            reasoning = true;
        }
    }

    if (vision) labels.push_back("vision");
    if (tools) labels.push_back("tool-calling");
    if (reasoning) labels.push_back("reasoning");
    return labels;
}

std::string build_public_name(const std::string& provider, const std::string& upstream_id) {
    std::string cleaned = upstream_id;
    const std::string accounts_prefix = "accounts/";
    if (cleaned.rfind(accounts_prefix, 0) == 0) {
        const std::string after_accounts = cleaned.substr(accounts_prefix.size());
        const auto slash = after_accounts.find('/');
        if (slash != std::string::npos) {
            const std::string account = after_accounts.substr(0, slash);
            const std::string after_account = after_accounts.substr(slash + 1);
            const std::string models_prefix = "models/";
            if (after_account.rfind(models_prefix, 0) == 0) {
                cleaned = account + "/" + after_account.substr(models_prefix.size());
            }
        }
    }
    const std::string lead_dedup = provider + "/";
    if (cleaned.rfind(lead_dedup, 0) == 0) cleaned = cleaned.substr(lead_dedup.size());
    return provider + "." + cleaned;
}

int64_t safe_to_int64(const json& v) {
    if (v.is_number_integer() || v.is_number_unsigned()) return v.get<int64_t>();
    if (v.is_number_float()) {
        const double d = v.get<double>();
        if (std::isfinite(d) && d > 0 &&
            d < static_cast<double>(std::numeric_limits<int64_t>::max())) {
            return static_cast<int64_t>(d);
        }
        return 0;
    }
    if (v.is_string()) {
        try {
            const std::string s = v.get<std::string>();
            size_t idx = 0;
            const long long val = std::stoll(s, &idx);
            if (idx == s.size() && val > 0) return static_cast<int64_t>(val);
        } catch (...) {}
    }
    return 0;
}

int64_t explicit_context_window(const json& m) {
    if (!m.is_object()) return 0;
    std::vector<const json*> scopes{&m};
    if (const auto top_it = m.find("top_provider"); top_it != m.end() && top_it->is_object()) {
        scopes.push_back(&*top_it);
    }
    for (const json* scope : scopes) {
        for (const char* key : {"context_length", "max_context_length", "context_window", "max_context_window"}) {
            if (const auto it = scope->find(key); it != scope->end()) {
                const int64_t val = safe_to_int64(*it);
                if (val > 0) return val;
            }
        }
    }
    return 0;
}

}

std::pair<double, double> parse_cloud_cost(const json& m) {
    std::pair<double, double> cost{-1.0, -1.0};
    if (!m.contains("pricing") || !m["pricing"].is_object()) return cost;
    const auto& p = m["pricing"];
    if (p.contains("currency")) {
        const json& currency = p["currency"];
        std::string code = currency.is_string() ? currency.get<std::string>() : std::string();
        std::transform(code.begin(), code.end(), code.begin(),
                       [](unsigned char c) { return static_cast<char>(std::toupper(c)); });
        if (code != "USD") return cost;
    }
    auto to_num = [](const json& v) -> double {
        if (v.is_number()) return v.get<double>();
        if (v.is_string()) {
            try { return std::stod(v.get<std::string>()); } catch (...) {}
        }
        return -1.0;
    };
    if (p.contains("prompt") || p.contains("completion")) {
        const double in = to_num(p.value("prompt", json(nullptr)));
        const double out = to_num(p.value("completion", json(nullptr)));
        if (in > 0) cost.first = in * 1e6;
        if (out > 0) cost.second = out * 1e6;
    } else if (p.contains("input") || p.contains("output")) {
        const double in = to_num(p.value("input", json(nullptr)));
        const double out = to_num(p.value("output", json(nullptr)));
        if (in > 0) cost.first = in;
        if (out > 0) cost.second = out;
    }
    return cost;
}

std::pair<int64_t, int64_t> parse_cloud_limits(const json& m, bool include_input_budget) {
    if (!m.is_object()) return {0, 0};

    std::vector<const json*> cap_scopes{&m};
    if (const auto top_it = m.find("top_provider"); top_it != m.end() && top_it->is_object()) {
        cap_scopes.push_back(&*top_it);
    }

    auto find_first_positive = [&](const std::vector<const json*>& scopes,
                                   std::initializer_list<const char*> keys) -> int64_t {
        for (const json* scope : scopes) {
            for (const char* key : keys) {
                if (const auto it = scope->find(key); it != scope->end()) {
                    const int64_t val = safe_to_int64(*it);
                    if (val > 0) return val;
                }
            }
        }
        return 0;
    };

    int64_t ctx = find_first_positive(
        cap_scopes, {"context_length", "max_context_length", "context_window", "max_context_window"});
    if (ctx <= 0) ctx = find_first_positive(cap_scopes, {"max_model_len"});
    if (ctx <= 0 && include_input_budget) ctx = find_first_positive(cap_scopes, {"max_input_tokens"});
    int64_t max_out = find_first_positive(
        cap_scopes, {"max_completion_tokens", "max_output_tokens", "max_tokens"});

    if (const auto req_it = m.find("per_request_limits"); req_it != m.end() && req_it->is_object()) {
        const int64_t req_out = find_first_positive(
            {&*req_it}, {"completion_tokens", "max_completion_tokens", "max_output_tokens", "max_tokens"});
        if (req_out > 0) max_out = (max_out > 0) ? std::min(max_out, req_out) : req_out;
    }

    return {ctx, max_out};
}

std::vector<std::string> parse_cloud_reasoning_efforts(const json& m) {
    if (!m.is_object()) return {};

    static const std::set<std::string> kKnownTierSet(kEffortTiers.begin(), kEffortTiers.end());

    std::vector<std::string> efforts;
    auto add = [&](const std::string& raw) {
        const std::string tier = to_lower(raw);
        if (!kKnownTierSet.count(tier)) return;
        if (std::find(efforts.begin(), efforts.end(), tier) == efforts.end()) efforts.push_back(tier);
    };
    auto add_all = [&](const json& arr) {
        for (const auto& e : arr) {
            if (e.is_string()) add(e.get<std::string>());
        }
    };

    if (const auto reasoning_it = m.find("reasoning"); reasoning_it != m.end() && reasoning_it->is_object()) {
        if (const auto efforts_it = reasoning_it->find("supported_efforts");
            efforts_it != reasoning_it->end() && efforts_it->is_array()) {
            add_all(*efforts_it);
        }
    }
    if (const auto flat_it = m.find("supported_efforts"); flat_it != m.end() && flat_it->is_array()) {
        add_all(*flat_it);
    }
    if (const auto levels_it = m.find("reasoning_effort_levels"); levels_it != m.end() && levels_it->is_array()) {
        add_all(*levels_it);
    }
    for (const auto& tier : kEffortTiers) {
        const auto it = m.find("supports_" + tier + "_reasoning_effort");
        if (it != m.end() && it->is_boolean() && it->get<bool>()) add(tier);
    }
    return efforts;
}

std::pair<std::vector<std::string>, std::vector<std::string>> parse_cloud_modalities(const json& m) {
    if (!m.is_object()) return {};

    auto norm = [](const json& arr) -> std::vector<std::string> {
        std::vector<std::string> out;
        if (!arr.is_array()) return out;
        for (const auto& e : arr) {
            if (!e.is_string()) continue;
            std::string s = to_lower(e.get<std::string>());
            if (s == "speech") s = "audio";
            if (s != "text" && s != "audio" && s != "image" && s != "video" && s != "pdf") continue;
            if (std::find(out.begin(), out.end(), s) == out.end()) out.push_back(s);
        }
        return out;
    };

    std::vector<std::string> input, output;
    bool input_reported = false;
    bool output_reported = false;
    if (const auto arch_it = m.find("architecture"); arch_it != m.end() && arch_it->is_object()) {
        if (const auto arch_in = arch_it->find("input_modalities"); arch_in != arch_it->end() && arch_in->is_array()) {
            input = norm(*arch_in);
            input_reported = true;
        }
        if (const auto arch_out = arch_it->find("output_modalities"); arch_out != arch_it->end() && arch_out->is_array()) {
            output = norm(*arch_out);
            output_reported = true;
        }
    }
    const auto mod_it = m.find("modalities");
    if (mod_it != m.end() && mod_it->is_object()) {
        if (!input_reported) {
            if (const auto mod_in = mod_it->find("input"); mod_in != mod_it->end() && mod_in->is_array()) {
                input = norm(*mod_in);
                input_reported = true;
            }
        }
        if (!output_reported) {
            if (const auto mod_out = mod_it->find("output"); mod_out != mod_it->end() && mod_out->is_array()) {
                output = norm(*mod_out);
                output_reported = true;
            }
        }
    } else if (mod_it != m.end() && mod_it->is_array() && !input_reported) {
        input = norm(*mod_it);
        input_reported = true;
    }
    if (!input_reported) {
        if (const auto in_it = m.find("input_modalities"); in_it != m.end() && in_it->is_array()) {
            input = norm(*in_it);
            input_reported = true;
        }
    }
    if (!output_reported) {
        if (const auto out_it = m.find("output_modalities"); out_it != m.end() && out_it->is_array()) {
            output = norm(*out_it);
            output_reported = true;
        }
    }
    return {input, output};
}

bool parse_cloud_temperature(const json& m) {
    if (!m.is_object()) return false;
    auto has_temperature_param = [&](const char* key) -> bool {
        const auto it = m.find(key);
        if (it == m.end() || !it->is_array()) return false;
        for (const auto& e : *it) {
            if (e.is_string() && e.get<std::string>() == "temperature") return true;
        }
        return false;
    };
    return has_temperature_param("supported_parameters") || has_temperature_param("supported_openai_params");
}

std::map<std::string, json> parse_model_info_index(const json& body) {
    std::map<std::string, json> index;
    const json* arr = nullptr;
    if (body.is_array()) {
        arr = &body;
    } else if (body.is_object() && body.contains("data") && body["data"].is_array()) {
        arr = &body["data"];
    } else {
        return index;
    }
    std::map<std::string, int> counts;
    for (const auto& entry : *arr) {
        if (!entry.is_object()) continue;
        const auto name_it = entry.find("model_name");
        if (name_it == entry.end() || !name_it->is_string()) continue;
        counts[name_it->get<std::string>()]++;
    }
    for (const auto& entry : *arr) {
        if (!entry.is_object()) continue;
        const auto name_it = entry.find("model_name");
        if (name_it == entry.end() || !name_it->is_string()) continue;
        const auto info_it = entry.find("model_info");
        if (info_it == entry.end() || !info_it->is_object()) continue;
        const std::string name = name_it->get<std::string>();
        if (counts[name] != 1) continue;
        index[name] = *info_it;
    }
    return index;
}

ModelInfo build_discovered_model(const std::string& provider, const json& listing, const json* model_info) {
    const std::string upstream_id = listing["id"].get<std::string>();
    const bool listing_reports_input = reports_modality_list(listing, true);
    const bool listing_reports_output = reports_modality_list(listing, false);
    bool input_array_reported = listing_reports_input;
    const std::optional<bool> listing_reasoning = explicit_flag(listing, {"reasoning", "supports_reasoning"});
    json merged = listing;
    if (model_info != nullptr && model_info->is_object()) {
        for (auto it = model_info->begin(); it != model_info->end(); ++it) {
            if (it.key() == "id" || it.value().is_null()) continue;
            const auto listed = merged.find(it.key());
            if (listed != merged.end() && listed->is_object() && it.value().is_object()) {
                for (auto sub = it.value().begin(); sub != it.value().end(); ++sub) {
                    if (sub.value().is_null()) continue;
                    (*listed)[sub.key()] = sub.value();
                }
            } else {
                merged[it.key()] = it.value();
            }
        }
        struct FlagGroup {
            const char* canonical;
            std::initializer_list<const char*> aliases;
        };
        for (const FlagGroup& group : {FlagGroup{"supports_vision", {"supports_image_input", "supports_vision", "vision"}},
                                       FlagGroup{"supports_tools", {"supports_tools", "function_calling", "supports_function_calling"}},
                                       FlagGroup{"supports_reasoning", {"reasoning", "supports_reasoning"}}}) {
            const std::optional<bool> mi_decision = explicit_flag(*model_info, group.aliases);
            if (mi_decision.has_value()) {
                for (const char* alias : group.aliases) {
                    const auto alias_it = merged.find(alias);
                    if (alias_it != merged.end() && alias_it->is_boolean()) merged.erase(alias_it);
                }
                merged[group.canonical] = *mi_decision;
            } else if (!explicit_flag(merged, group.aliases).has_value()) {
                const std::optional<bool> listing_decision = explicit_flag(listing, group.aliases);
                if (listing_decision.has_value()) merged[group.canonical] = *listing_decision;
            }
        }

        const auto listing_modalities = parse_cloud_modalities(listing);
        const auto mi_modalities = parse_cloud_modalities(*model_info);
        const bool mi_reports_input = reports_modality_list(*model_info, true);
        const bool mi_reports_output = reports_modality_list(*model_info, false);
        input_array_reported = input_array_reported || mi_reports_input;
        const std::vector<std::string> resolved_input =
            mi_reports_input ? mi_modalities.first : listing_modalities.first;
        const std::vector<std::string> resolved_output =
            mi_reports_output ? mi_modalities.second : listing_modalities.second;
        merged.erase("architecture");
        merged.erase("modalities");
        merged.erase("input_modalities");
        merged.erase("output_modalities");
        if (mi_reports_input || listing_reports_input) merged["input_modalities"] = resolved_input;
        if (mi_reports_output || listing_reports_output) merged["output_modalities"] = resolved_output;
    }

    ModelInfo info;
    info.model_name = build_public_name(provider, upstream_id);
    info.checkpoints["main"] = upstream_id;
    info.recipe = "cloud";
    info.cloud_provider = provider;
    info.suggested = true;
    info.downloaded = true;
    info.size = 0.0;
    info.type = ModelType::LLM;
    info.device = DEVICE_NONE;
    info.labels = chat_labels();
    for (auto& cap : capability_labels(merged)) info.labels.push_back(std::move(cap));
    auto limits = parse_cloud_limits(listing);
    if (model_info != nullptr && model_info->is_object()) {
        const auto mi_limits = parse_cloud_limits(*model_info);
        const int64_t mi_explicit_ctx = explicit_context_window(*model_info);
        if (mi_explicit_ctx > 0) {
            limits.first = mi_explicit_ctx;
        } else if (explicit_context_window(listing) <= 0) {
            const bool mi_has_fallback = parse_cloud_limits(*model_info, false).first > 0;
            const bool listing_has_fallback = parse_cloud_limits(listing, false).first > 0;
            if (mi_has_fallback || (!listing_has_fallback && mi_limits.first > 0)) {
                limits.first = mi_limits.first;
            }
        }
        if (mi_limits.second > 0) limits.second = mi_limits.second;
    }
    info.max_context_window = limits.first;
    info.max_output_tokens = limits.second;
    const auto cost = parse_cloud_cost(listing);
    info.cost_input_per_million = cost.first;
    info.cost_output_per_million = cost.second;
    info.reasoning_effort_levels = parse_cloud_reasoning_efforts(merged);
    const std::optional<bool> reasoning_flag = explicit_flag(merged, {"reasoning", "supports_reasoning"});
    const std::optional<bool> effective_reasoning = reasoning_flag.has_value() ? reasoning_flag : listing_reasoning;
    if (effective_reasoning.has_value() && !*effective_reasoning) {
        info.reasoning_effort_levels.clear();
        info.labels.erase(std::remove(info.labels.begin(), info.labels.end(), "reasoning"), info.labels.end());
    }
    const auto modalities = parse_cloud_modalities(merged);
    info.input_modalities = modalities.first;
    info.output_modalities = modalities.second;
    auto has_parameter_list = [](const json& m) {
        for (const char* key : {"supported_parameters", "supported_openai_params"}) {
            const auto it = m.find(key);
            if (it != m.end() && it->is_array()) return true;
        }
        return false;
    };
    if (has_parameter_list(merged)) info.supports_temperature = parse_cloud_temperature(merged);

    if (!info.reasoning_effort_levels.empty() && !has_label(info.labels, "reasoning")) {
        info.labels.push_back("reasoning");
    }
    if (!has_label(info.labels, "vision")) {
        info.input_modalities.erase(
            std::remove(info.input_modalities.begin(), info.input_modalities.end(), "image"),
            info.input_modalities.end());
    }
    if (!input_array_reported && info.input_modalities.empty() && has_label(info.labels, "vision")) {
        info.input_modalities = {"text", "image"};
    }
    return info;
}

std::map<std::string, std::string> upstream_headers(
    const CloudProviderRegistry::AuthHeader& auth_header,
    const std::string& api_key,
    const std::string& wire_format) {
    std::map<std::string, std::string> headers = {
        {auth_header.name, auth_header.prefix + api_key}
    };
    if (wire_format == "anthropic") headers["anthropic-version"] = kAnthropicVersion;
    return headers;
}

std::string upstream_url(const std::string& base_url, const std::string& endpoint) {
    std::string normalized = base_url;
    while (!normalized.empty() && normalized.back() == '/') normalized.pop_back();
    const std::string v1_prefix = "/v1";
    const bool strip = endpoint.rfind(v1_prefix, 0) == 0 &&
                       (endpoint.size() == v1_prefix.size() || endpoint[v1_prefix.size()] == '/');
    return normalized + (strip ? endpoint.substr(v1_prefix.size()) : endpoint);
}

utils::HttpSecurityPolicy discovery_policy(const std::string& base_url, bool allow_insecure_http) {
    return allow_insecure_http && CloudProviderRegistry::is_http_base_url(base_url)
        ? utils::HttpSecurityPolicy::AllowInsecureHttp
        : utils::HttpSecurityPolicy::ExternalHttpsOnly;
}

std::vector<ModelInfo> discover_provider_models(
    const CloudProviderRegistry& registry, const std::string& provider) {
    const std::string api_key = registry.resolve_key(provider);
    const std::string base_url = registry.base_url_for(provider);
    if (api_key.empty() || base_url.empty()) {
        LOG(INFO, "CloudServer") << "Skipping cloud listing for '" << provider
                                 << "': no API key resolvable (set "
                                 << CloudProviderRegistry::env_var_name(provider)
                                 << " or POST /v1/cloud/auth)" << std::endl;
        return {};
    }
    const bool insecure_allowed = registry.allow_insecure_http_for(provider);
    if (CloudProviderRegistry::is_http_base_url(base_url) && !insecure_allowed) {
        LOG(WARNING, "CloudServer") << "Skipping cloud listing for '" << provider
                                    << "': http:// with API key requires allow_insecure_http=true"
                                    << std::endl;
        return {};
    }
    try {
        return discover_models(provider, api_key, base_url, insecure_allowed,
                               registry.auth_header_for(provider),
                               registry.wire_format_for(provider));
    } catch (const std::exception& e) {
        LOG(WARNING, "CloudServer") << "Cloud listing threw for '" << provider << "': "
                                    << e.what() << std::endl;
        return {};
    }
}

std::vector<ModelInfo> discover_models(const std::string& provider,
                                       const std::string& api_key,
                                       const std::string& base_url,
                                       bool allow_insecure_http,
                                       const CloudProviderRegistry::AuthHeader& auth_header,
                                       const std::string& wire_format) {
    std::vector<ModelInfo> models;
    if (api_key.empty()) return models;
    if (base_url.empty()) {
        LOG(WARNING, "Cloud") << "Skipping discovery for provider '" << provider
                              << "': no base_url configured" << std::endl;
        return models;
    }

    const std::string url = upstream_url(base_url, "/models");
    const auto headers = upstream_headers(auth_header, api_key, wire_format);
    const auto policy = discovery_policy(base_url, allow_insecure_http);

    utils::HttpResponse response;
    try {
        response = utils::HttpClient::get(url, headers, 15, policy);
    } catch (const std::exception& e) {
        LOG(WARNING, "Cloud") << "Model discovery failed for provider '" << provider
                              << "': " << e.what() << std::endl;
        return models;
    }
    if (response.status_code != 200) {
        LOG(WARNING, "Cloud") << "GET " << url << " returned HTTP "
                              << response.status_code
                              << " — no models discovered for provider '" << provider
                              << "'. Body: " << response.body.substr(0, 200) << std::endl;
        return models;
    }

    json body;
    try {
        body = json::parse(response.body);
    } catch (const std::exception& e) {
        LOG(WARNING, "Cloud") << "Failed to parse /v1/models response from provider '"
                              << provider << "': " << e.what() << std::endl;
        return models;
    }

    const json* model_array = nullptr;
    if (body.is_array()) {
        model_array = &body;
    } else if (body.contains("data") && body["data"].is_array()) {
        model_array = &body["data"];
    } else {
        LOG(WARNING, "Cloud") << "/v1/models response from provider '" << provider
                              << "' is neither a JSON array nor an object with a 'data' array"
                              << std::endl;
        return models;
    }

    std::vector<const json*> chat_models;
    for (const auto& m : *model_array) {
        if (is_chat_model(m)) chat_models.push_back(&m);
    }

    std::map<std::string, json> model_info_by_name;
    if (!chat_models.empty()) {
        const std::string info_url = upstream_url(base_url, "/model/info");
        try {
            const utils::HttpResponse info_response = utils::HttpClient::get(
                info_url, headers, 5, policy, kMaxModelInfoBodyBytes, {}, false);
            if (info_response.status_code == 200) {
                model_info_by_name = parse_model_info_index(json::parse(info_response.body));
            } else if (info_response.status_code == 404 || info_response.status_code == 405 ||
                       info_response.status_code == 501) {
                LOG(DEBUG, "Cloud") << "GET " << info_url << " returned HTTP "
                                    << info_response.status_code
                                    << " — provider has no /v1/model/info endpoint" << std::endl;
            } else {
                LOG(WARNING, "Cloud") << "GET " << info_url << " returned HTTP "
                                      << info_response.status_code
                                      << " — skipping /v1/model/info enrichment" << std::endl;
            }
        } catch (const std::exception& e) {
            LOG(WARNING, "Cloud") << "/v1/model/info fetch failed for provider '" << provider
                                  << "': " << e.what() << std::endl;
        }
    }

    for (const json* m : chat_models) {
        const auto info_it = model_info_by_name.find((*m)["id"].get<std::string>());
        models.push_back(build_discovered_model(
            provider, *m, info_it == model_info_by_name.end() ? nullptr : &info_it->second));
    }

    LOG(INFO, "Cloud") << "Discovered " << models.size()
                       << " model(s) from provider '" << provider
                       << "' via " << url << std::endl;
    return models;
}

std::shared_ptr<const ConfiguredBackendEntry> configured_entry() {
    static const auto entry = [] {
        auto result = BackendDefinitionStore().validate({"embedded:cloud.json", k_cloud_definition, DefinitionOrigin::Builtin});
        if (!result.definition) throw DefinitionValidationError(std::move(result.diagnostics));
        return ConfiguredBackendEntry::make(result.definition, TrustedCompatibility::LegacyResponsesSse);
    }();
    return entry;
}

std::unique_ptr<WrappedServer> create(const BackendContext& ctx) { return configured_entry()->factory(ctx); }
const BackendSpec* spec() { return &configured_entry()->spec; }
const BackendOps* ops() { return configured_entry()->ops.get(); }

}
