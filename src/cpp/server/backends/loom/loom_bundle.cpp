#include "lemon/backends/loom/loom_bundle.h"

#include "lemon/backends/gufo/gufo.h"
#include "lemon/backends/loom/loom.h"
#include "lemon/utils/custom_args.h"
#include "lemon/utils/version_utils.h"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <functional>
#include <map>
#include <regex>
#include <set>
#include <stdexcept>

namespace lemon {
namespace backends {
namespace loom {

namespace {

struct Origin {
    std::string repository;
    std::string revision;
};

std::string string_field(const json& object, const char* key) {
    if (!object.is_object()) return "";
    const auto it = object.find(key);
    return it != object.end() && it->is_string() ? it->get<std::string>() : "";
}

std::map<std::string, Origin> read_origins(const json& card, const json& lock) {
    std::map<std::string, Origin> origins;
    const auto declared = card.find("origins");
    if (declared == card.end() || !declared->is_object()) return origins;
    const json locked = lock.is_object() ? lock.value("origins", json::object()) : json::object();
    for (const auto& [name, origin] : declared->items()) {
        const std::string kind = string_field(origin, "kind");
        if (kind != "hf") {
            throw std::runtime_error("Loom origin '" + name + "' has kind '" + kind +
                                     "'; only Hugging Face origins are supported");
        }
        Origin resolved{string_field(origin, "repository"), string_field(origin, "revision")};
        if (locked.contains(name)) {
            const std::string pinned = string_field(locked[name].value("resolved", json::object()),
                                                    "revision");
            if (!pinned.empty()) resolved.revision = pinned;
        }
        if (resolved.repository.empty() || resolved.revision.empty()) {
            throw std::runtime_error("Loom origin '" + name + "' does not pin a repository revision");
        }
        origins[name] = resolved;
    }
    return origins;
}

std::map<std::string, LockedFile> read_lock_files(const json& lock) {
    std::map<std::string, LockedFile> files;
    const auto entries = lock.is_object() ? lock.find("files") : lock.end();
    if (!lock.is_object() || entries == lock.end() || !entries->is_array()) {
        throw std::runtime_error("Loom lock has no files list");
    }
    for (const auto& entry : *entries) {
        const std::string origin = string_field(entry, "origin");
        const std::string sha256 = string_field(entry, "sha256");
        if (origin.empty() || sha256.empty() || !entry.contains("size") ||
            !entry["size"].is_number_unsigned()) {
            throw std::runtime_error("Loom lock has a malformed file entry");
        }
        files[origin] = LockedFile{origin, entry["size"].get<std::uint64_t>(), sha256};
    }
    return files;
}

void visit_file_references(const json& node,
                           const std::function<void(const std::string&, const std::string&)>& visit) {
    if (node.is_object()) {
        const std::string path = string_field(node, "path");
        const std::string origin = string_field(node, "origin");
        if (!path.empty() && !origin.empty()) visit(path, origin);
        for (const auto& [key, value] : node.items()) {
            if (key != "origins") visit_file_references(value, visit);
        }
    } else if (node.is_array()) {
        for (const auto& value : node) visit_file_references(value, visit);
    }
}

bool starts_with(const std::string& text, const std::string& prefix) {
    return text.rfind(prefix, 0) == 0;
}

// info.json is bundle data, so it may only size and back the pool. A listener,
// model, device or flagfile flag from it would escape Lemonade's auth and routing.
bool is_recordable_serve_arg(const std::string& arg) {
    static const char* const kPrefixes[] = {
        "--memory_bytes=", "--memory_prewarm_bytes=", "--parameter_mode=", "--pool_backing=",
        "--state_slab_bytes=", "--weight_slab_bytes=",
    };
    for (const char* prefix : kPrefixes) {
        const std::string value = arg.substr(std::min(arg.size(), std::strlen(prefix)));
        if (starts_with(arg, prefix) && !value.empty() &&
            std::all_of(value.begin(), value.end(),
                        [](char c) { return std::isalnum(static_cast<unsigned char>(c)) || c == '_'; })) {
            return true;
        }
    }
    return false;
}

bool is_repo_id_char(char c) {
    return std::isalnum(static_cast<unsigned char>(c)) || c == '-' || c == '_' || c == '.';
}

bool published_sdk(const json& pin) {
    const auto source = string_field(pin, "source");
    return !string_field(pin, "hrx_loom").empty() &&
           (source == "pypi" || (source == "release" && !string_field(pin, "wheel_sha256").empty()));
}

SdkRelease parse_release(const json& pin) {
    const auto source = pin.value("source", std::string("pypi"));
    if (source != "pypi" && source != "release") {
        throw std::runtime_error("Loom SDK source '" + source + "' is not a published release");
    }
    const auto version = string_field(pin, "hrx_loom");
    const auto branch = source == "release" ? string_field(pin, "branch") : "";
    const auto tag = branch.empty() ? "v" + version : branch;
    const auto safe = [](const std::string& value) {
        return !value.empty() && std::isalnum(static_cast<unsigned char>(value.front())) &&
               value.back() != '.' && value.find("..") == std::string::npos &&
               std::all_of(value.begin(), value.end(), [](char c) { return is_repo_id_char(c) || c == '+'; });
    };
    if (!safe(version) || !std::isdigit(static_cast<unsigned char>(version.front())) || !safe(tag)) {
        throw std::runtime_error("Invalid Loom SDK release version or tag");
    }
    return {version, tag};
}

PresetLimits execution_limits(const json& preset) {
    PresetLimits limits;
    if (!preset.is_object()) return limits;
    const auto execution = preset.find("execution");
    if (execution == preset.end() || !execution->is_object()) return limits;
    if (execution->contains("context_capacity") && (*execution)["context_capacity"].is_number_integer()) {
        const auto value = (*execution)["context_capacity"].get<std::int64_t>();
        if (value > 0) limits.context_capacity = value;
    }
    if (execution->contains("max_tokens") && (*execution)["max_tokens"].is_number_integer()) {
        const auto value = (*execution)["max_tokens"].get<std::int64_t>();
        if (value > 0) limits.max_tokens = value;
    }
    return limits;
}

}  // namespace

SdkRelease sdk_release(const json& config, const json& info) {
    if (config.contains("sdk") && !config["sdk"].empty()) return parse_release(config["sdk"]);
    const json::json_pointer generator("/generator/hrx_loom"), package("/versions/package/hrx_loom");
    if (config.contains(generator) && published_sdk(config.at(generator))) return parse_release(config.at(generator));
    if (info.contains(package) && published_sdk(info.at(package))) return parse_release(info.at(package));
    std::set<std::string> versions;
    if (info.contains("sources")) {
        for (const auto& run : info.at("sources")) {
            if (run.contains("hrx_loom") && published_sdk(run.at("hrx_loom"))) {
                versions.insert(string_field(run.at("hrx_loom"), "hrx_loom"));
            }
        }
    }
    if (versions.size() > 1) throw std::runtime_error("Loom package has conflicting SDK versions and no pin");
    // Loom's sdk_pin.py assigns pre-pin packages to the 0.1.0 release.
    return parse_release({{"hrx_loom", versions.empty() ? "0.1.0" : *versions.begin()}});
}

bool supports_card(const json& card) {
    const auto it = card.find("schema_version");
    return it != card.end() && it->is_number_integer() && it->get<int>() >= 1 &&
           it->get<int>() <= kCardSchemaVersion;
}

std::vector<std::string> sdk_tags_newest_first(const json& refs) {
    std::vector<std::string> tags;
    if (!refs.is_object() || !refs.contains("tags") || !refs["tags"].is_array()) return tags;
    for (const auto& tag : refs["tags"]) {
        const auto name = tag.is_object() ? string_field(tag, "name") : "";
        if (name.size() > 1 && name[0] == 'v' && std::isdigit(static_cast<unsigned char>(name[1]))) {
            tags.push_back(name);
        }
    }
    // A release sorts before its candidates: "v0.3.0" before "v0.3.0rc1".
    std::stable_sort(tags.begin(), tags.end(), [](const std::string& a, const std::string& b) {
        const auto va = utils::Version::parse(a), vb = utils::Version::parse(b);
        return vb < va || (va == vb && a.size() < b.size());
    });
    return tags;
}

bool is_contained_relative_path(const std::string& path) {
    if (path.empty() || path.front() == '/' || path.find('\\') != std::string::npos ||
        path.find(':') != std::string::npos) {
        return false;
    }
    std::size_t start = 0;
    while (start <= path.size()) {
        const std::size_t end = std::min(path.find('/', start), path.size());
        const std::string segment = path.substr(start, end - start);
        if (segment.empty() || segment == "." || segment == "..") return false;
        start = end + 1;
    }
    return true;
}

BundlePlan plan_bundle(const json& card, const json& lock) {
    if (!card.is_object()) throw std::runtime_error("Loom card is not a JSON object");
    BundlePlan plan;
    plan.model_id = string_field(card.value("model", json::object()), "id");
    if (plan.model_id.empty()) throw std::runtime_error("Loom card has no model.id");

    const auto origins = read_origins(card, lock);
    const auto locked = read_lock_files(lock);

    std::map<std::string, std::string> origin_by_path;
    visit_file_references(card, [&](const std::string& path, const std::string& origin) {
        if (origin.empty() || origin.front() != '@') return;
        if (!is_contained_relative_path(path)) {
            throw std::runtime_error("Loom card places a file outside its folder: " + path);
        }
        const auto [seen, inserted] = origin_by_path.emplace(path, origin);
        if (!inserted) {
            if (seen->second != origin) {
                throw std::runtime_error("Loom card maps " + path + " to two origins");
            }
            return;
        }
        const std::size_t slash = origin.find('/');
        const std::string name = origin.substr(1, slash == std::string::npos ? 0 : slash - 1);
        const std::string file = slash == std::string::npos ? "" : origin.substr(slash + 1);
        const auto source = origins.find(name);
        if (source == origins.end() || !is_contained_relative_path(file)) {
            throw std::runtime_error("Loom card names an undeclared origin: " + origin);
        }
        const auto digest = locked.find(origin);
        if (digest == locked.end()) {
            throw std::runtime_error("Loom lock has no digest for " + origin);
        }
        plan.origin_files.push_back(OriginFile{path, source->second.repository,
                                               source->second.revision, file,
                                               digest->second.size, digest->second.sha256});
    });

    for (const auto& [origin, file] : locked) {
        if (origin.front() == '@') continue;
        if (!is_contained_relative_path(origin)) {
            throw std::runtime_error("Loom lock names a file outside the bundle: " + origin);
        }
        plan.locked_files.push_back(file);
    }
    return plan;
}

std::vector<std::string> program_files(const json& card) {
    std::vector<std::string> files;
    const auto add = [&files](const json& entry) {
        const std::string path = entry.is_string() ? entry.get<std::string>() : string_field(entry, "path");
        if (path.empty()) return;
        if (!is_contained_relative_path(path)) {
            throw std::runtime_error("Loom card names a program file outside its folder: " + path);
        }
        files.push_back(path);
    };
    const auto programs = card.is_object() ? card.find("programs") : card.end();
    if (!card.is_object() || programs == card.end() || !programs->is_object()) return files;
    for (const auto& [name, program] : programs->items()) {
        (void)name;
        if (!program.is_object()) continue;
        for (const char* role : {"inputs", "libraries"}) {
            const auto entries = program.find(role);
            if (entries == program.end() || !entries->is_array()) continue;
            for (const auto& entry : *entries) {
                add(entry);
                if (!entry.is_object()) continue;
                const auto data = entry.find("data");
                if (data == entry.end() || !data->is_array()) continue;
                for (const auto& auxiliary : *data) add(auxiliary);
            }
        }
    }
    return files;
}

void validate_repo_id(const std::string& repo_id) {
    const std::size_t slash = repo_id.find('/');
    if (slash == std::string::npos || slash == 0 || slash + 1 == repo_id.size() ||
        repo_id.find('/', slash + 1) != std::string::npos ||
        !std::all_of(repo_id.begin(), repo_id.end(),
                     [](char c) { return c == '/' || is_repo_id_char(c); }) ||
        repo_id.find("..") != std::string::npos) {
        throw std::invalid_argument("Not an org/name repository id: " + repo_id);
    }
}

std::string device_target(const std::string& arch, const std::string& gpu_name, double vram_gb) {
    if (arch == "gfx1151") return kStrixHaloTarget;
    std::string lower = gpu_name;
    std::transform(lower.begin(), lower.end(), lower.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    // Windows reports only the gfx120X family; the RX 9060 (gfx1200) is not Navi 48.
    const bool navi48 = arch == "gfx1201" ||
                        (arch == "gfx120X" && lower.find("9060") == std::string::npos);
    if (navi48) {
        if (vram_gb <= 0.0 || vram_gb >= 24.0) return kRadeonR9700Target;
        if (vram_gb >= 14.0) return kGfx120116gbTarget;
    }
    if (arch == "gfx120X" && lower.find("9060") != std::string::npos) return "gfx1200";
    return arch;
}

namespace {

bool target_explicitly_rejected(const json& info, const std::string& target) {
    const auto devices = info.is_object() ? info.find("devices") : info.end();
    if (!info.is_object() || devices == info.end() || !devices->is_object()) return false;
    const auto entry = devices->find(target);
    if (entry == devices->end() || !entry->is_object()) return false;
    const std::string state = string_field(*entry, "state");
    return state == "unsupported" || state == "not_a_target";
}

std::string default_preset(const json& card, const json& info) {
    const auto presets = card.is_object() ? card.find("presets") : card.end();
    if (!card.is_object() || presets == card.end() || !presets->is_object() || presets->empty()) {
        return "";
    }
    const auto allowed = [&](const std::string& name) {
        return !name.empty() && presets->contains(name) &&
               std::all_of(name.begin(), name.end(), is_repo_id_char);
    };
    if (presets->size() == 1) {
        const std::string only = presets->begin().key();
        return allowed(only) ? only : "";
    }
    if (info.is_object()) {
        const auto devices = info.find("devices");
        if (devices != info.end() && devices->is_object()) {
            const auto strix = devices->find(kStrixHaloTarget);
            if (strix != devices->end() && strix->is_object() &&
                strix->contains("quick_start") && (*strix)["quick_start"].is_object()) {
                const std::string preset = string_field((*strix)["quick_start"], "preset");
                if (allowed(preset)) return preset;
            }
        }
    }
    if (allowed("chat")) return "chat";
    std::vector<std::string> base;
    for (const auto& [name, value] : presets->items()) {
        (void)value;
        if (!allowed(name)) continue;
        bool is_variant = false;
        for (const auto& [other, other_value] : presets->items()) {
            (void)other_value;
            if (other != name && starts_with(name, other + "-")) {
                is_variant = true;
                break;
            }
        }
        if (!is_variant) base.push_back(name);
    }
    return base.size() == 1 ? base.front() : "";
}

}  // namespace

TargetSelection select_bundle_target(const CandidateList& candidates, const json& info) {
    if (candidates.empty()) return {};
    const auto devices = info.is_object() ? info.find("devices") : info.end();
    if (!info.is_object() || devices == info.end() || !devices->is_object()) {
        return {};
    }

    TargetSelection result;
    for (const auto& candidate : candidates) {
        const std::string target =
            device_target(candidate.arch, candidate.gpu_name, candidate.vram_gb);
        if (target.empty()) continue;
        if (result.target.empty() && bundle_supports_target(info, target)) {
            result.target = target;
            result.hal_assignment = candidate.hal_assignment;
        } else if (result.rejected_candidate.empty() &&
                   target_explicitly_rejected(info, target)) {
            result.rejected_candidate = target;
        }
    }

    if (result.target.empty()) {
        result.rejected = result.rejected_candidate;
    }
    return result;
}

bool runtime_supports_gpu_assignment(const std::string& runtime_version) {
    if (runtime_version == "development") return true;
    const utils::Version parsed = utils::Version::parse(runtime_version);
    static const utils::Version kMinVersion = utils::Version::parse("0.2.0");
    return !parsed.empty() && parsed >= kMinVersion;
}

bool runtime_supports_preload(const std::string& runtime_version) {
    const utils::Version parsed = utils::Version::parse(runtime_version);
    static const utils::Version kRemovedIn = utils::Version::parse("0.3.0");
    return !parsed.empty() && parsed < kRemovedIn;
}

GpuAssignmentPlan resolve_gpu_assignment(std::size_t candidate_count,
                                         const TargetSelection& selection,
                                         const std::string& custom_args,
                                         bool runtime_supports_assignment,
                                         bool external_device_env) {
    if (candidate_count <= 1 || external_device_env || selection.target.empty()) {
        return {};
    }
    if (!custom_args.empty()) {
        const auto custom_args_map =
            utils::build_custom_args_map(utils::parse_custom_args(custom_args));
        if (custom_args_map.count("--device") > 0) {
            return {};
        }
    }
    if (runtime_supports_assignment && !selection.hal_assignment.empty()) {
        return {selection.hal_assignment, ""};
    }
    if (!selection.rejected_candidate.empty()) {
        const std::string reason =
            !runtime_supports_assignment
                ? "the selected Loom runtime does not support HAL_AMD_GPU_ASSIGNMENT"
                : "Lemonade could not determine the native AMD HAL identity for " +
                      selection.target;
        return {"", "this host also has an unsupported AMD GPU (" + selection.rejected_candidate +
                        ") and " + reason +
                        "; pass --device=... in loom_args to select a GPU explicitly"};
    }
    return {};
}

bool bundle_supports_target(const json& info, const std::string& target) {
    const auto devices = info.is_object() ? info.find("devices") : info.end();
    if (!info.is_object() || devices == info.end() || !devices->is_object()) return true;
    const auto entry = devices->find(target);
    if (entry == devices->end() || !entry->is_object()) return false;
    const std::string state = string_field(*entry, "state");
    return state != "unsupported" && state != "not_a_target";
}

PresetLimits preset_limits(const json& card, const std::string& preset) {
    const auto presets = card.is_object() ? card.find("presets") : card.end();
    if (!card.is_object() || presets == card.end() || !presets->is_object()) return {};
    if (!preset.empty()) {
        return presets->contains(preset) ? execution_limits((*presets)[preset]) : PresetLimits{};
    }
    if (presets->size() == 1) return execution_limits(presets->begin().value());
    return {};
}

bool records_quick_start(const json& info, const std::string& target) {
    const auto devices = info.is_object() ? info.find("devices") : info.end();
    if (devices == info.end() || !devices->is_object()) return false;
    const auto entry = devices->find(target);
    return entry != devices->end() && entry->is_object() && entry->contains("quick_start") &&
           (*entry)["quick_start"].is_object();
}

QuickStart quick_start(const json& info, const std::string& target) {
    const auto devices = info.is_object() ? info.find("devices") : info.end();
    const json entry = devices != info.end() && devices->is_object()
                           ? devices->value(target, json::object())
                           : json::object();
    const auto recorded = entry.is_object() ? entry.find("quick_start") : entry.end();
    if (!entry.is_object() || recorded == entry.end() || !recorded->is_object()) {
        throw std::runtime_error("Loom bundle records no Quick start for " + target);
    }
    QuickStart qs;
    const json preset = recorded->value("preset", json());
    if (preset.is_string()) qs.preset = preset.get<std::string>();
    if ((!preset.is_null() && !preset.is_string()) ||
        !std::all_of(qs.preset.begin(), qs.preset.end(), is_repo_id_char)) {
        throw std::runtime_error("Loom bundle records a preset Lemonade does not allow for " +
                                 target + ": " + preset.dump());
    }
    const std::string device = string_field(*recorded, "device");
    const std::size_t query = device.find('?');
    qs.device_query = query == std::string::npos ? "" : device.substr(query + 1);
    if (!starts_with(device, "amdgpu://") ||
        !std::all_of(qs.device_query.begin(), qs.device_query.end(), [](char c) {
            return std::isalnum(static_cast<unsigned char>(c)) || c == '_' || c == '=' || c == '&';
        })) {
        throw std::runtime_error("Loom bundle records a device Lemonade does not allow for " +
                                 target + ": " + device);
    }
    const auto args = recorded->find("args");
    if (args == recorded->end() || !args->is_array()) {
        throw std::runtime_error("Loom bundle records no Quick start flags for " + target);
    }
    for (const auto& arg : *args) {
        const std::string text = arg.is_string() ? arg.get<std::string>() : "";
        if (!is_recordable_serve_arg(text)) {
            throw std::runtime_error("Loom bundle records a serve argument Lemonade does not "
                                     "allow for " + target + ": " + (arg.is_string() ? text : arg.dump()));
        }
        qs.args.push_back(text);
    }
    return qs;
}

QuickStart default_quick_start(const json& card, const json& info) {
    QuickStart qs;
    qs.preset = default_preset(card, info);
    qs.args = {kPreloadFlag};
    return qs;
}

QuickStart resolve_quick_start(const json& card, const json& info, const std::string& target) {
    if (!target.empty() && records_quick_start(info, target)) {
        return quick_start(info, target);
    }
    return default_quick_start(card, info);
}

std::vector<std::string> serve_args(const QuickStart& quick_start,
                                    bool preload, const std::string& custom_args) {
    std::vector<std::string> args = quick_start.args;
    if (!preload) args.erase(std::remove(args.begin(), args.end(), kPreloadFlag), args.end());
    const auto custom_args_map = utils::build_custom_args_map(utils::parse_custom_args(custom_args));
    const auto backing = custom_args_map.find("--pool_backing");
    const bool fixed = backing != custom_args_map.end() && !backing->second.back().empty() &&
                       backing->second.back().front() == "fixed";
    if (fixed || custom_args_map.count("--memory_bytes")) {
        args.erase(std::remove_if(args.begin(), args.end(),
                                  [](const std::string& arg) {
                                      return starts_with(arg, "--pool_backing=") ||
                                             starts_with(arg, "--memory_bytes=") ||
                                             starts_with(arg, "--memory_prewarm_bytes=");
                                  }),
                   args.end());
    }
    return args;
}

std::vector<std::string> build_server_argv(const std::string& model_dir, int port,
                                           const std::string& preset,
                                           const std::vector<std::string>& serve_args,
                                           const std::string& custom_args,
                                           const std::string& device_query) {
    std::vector<std::string> parsed_custom_args;
    bool has_custom_device = false;
    if (!custom_args.empty()) {
        const std::string error =
            utils::validate_custom_args(custom_args, reserved_custom_arg_flags());
        if (!error.empty()) {
            throw std::invalid_argument("Invalid custom loom-serve arguments:\n" + error);
        }
        parsed_custom_args = utils::parse_custom_args(custom_args);
        has_custom_device = utils::build_custom_args_map(parsed_custom_args).count("--device") > 0;
    }

    std::vector<std::string> argv = {
        "--model=" + model_dir + "/" + kCardFile,
        "--listen=127.0.0.1:" + std::to_string(port),
    };
    if (!has_custom_device) {
        argv.push_back("--device=amdgpu://" + (device_query.empty() ? "" : "?" + device_query));
    }
    if (!preset.empty()) argv.push_back("--preset=" + preset);
    argv.insert(argv.end(), serve_args.begin(), serve_args.end());
    argv.insert(argv.end(), parsed_custom_args.begin(), parsed_custom_args.end());
    return argv;
}

std::vector<std::string> build_gufo_argv(const std::string& model_name,
                                         const std::string& model_dir, int port,
                                         const std::string& custom_args) {
    // Lemonade sets neither for a bundle: the card carries the context and drafter.
    std::set<std::string> reserved = gufo::reserved_custom_arg_flags();
    for (const char* flag : {"-c", "--context", "--speculative"}) reserved.erase(flag);
    const std::string error = utils::validate_custom_args(custom_args, reserved);
    if (!error.empty()) {
        throw std::invalid_argument("Invalid custom gufo arguments:\n" + error);
    }

    // A container's port is published from its own network namespace.
    std::vector<std::string> argv = {
        "serve", "llm",
        "--model", model_dir,
        "--served-model-name", model_name,
        "--host", "0.0.0.0",
        "--port", std::to_string(port),
    };
    const std::vector<std::string> custom = utils::parse_custom_args(custom_args);
    argv.insert(argv.end(), custom.begin(), custom.end());
    return argv;
}

json prepare_chat_request(json request, const std::string& model_id) {
    request["model"] = model_id;
    const auto kwargs = request.find("chat_template_kwargs");
    const bool thinking_off = kwargs != request.end() && kwargs->is_object() &&
                              kwargs->contains("enable_thinking") &&
                              (*kwargs)["enable_thinking"].is_boolean() &&
                              !(*kwargs)["enable_thinking"].get<bool>();
    if (!thinking_off) return request;

    // Legacy Lemonade thinking-off sends both controls. Keep the template
    // switch for older cards; standalone native reasoning_effort is untouched.
    if (request.value("reasoning_effort", json()) == "none") request.erase("reasoning_effort");

    static const std::string kPrefix = "/no_think\n";
    if (request.contains("messages") && request["messages"].is_array()) {
        for (auto& message : request["messages"]) {
            if (message.is_object() && message.value("role", "") == "user" &&
                message.contains("content") && message["content"].is_string()) {
                const std::string content = message["content"].get<std::string>();
                if (content.rfind(kPrefix, 0) == 0) message["content"] = content.substr(kPrefix.size());
            }
        }
    }
    return request;
}

json normalize_chat_response(json response, const json& request, const std::string& fallback_model) {
    if (response.is_object() && response.contains("model")) {
        const std::string requested = string_field(request, "model");
        const std::string model = requested.empty() ? fallback_model : requested;
        if (!model.empty()) response["model"] = model;
    }
    return response;
}

ReadinessState parse_readiness(const json& models, const json& status, const std::string& model_id) {
    if (models.is_object() && models.contains("data") && models["data"].is_array()) {
        for (const auto& entry : models["data"]) {
            if (string_field(entry, "id") == model_id) return {Readiness::Ready, ""};
        }
    }
    if (status.is_object() && status.contains("data") && status["data"].is_array()) {
        for (const auto& entry : status["data"]) {
            if (string_field(entry, "id") != model_id) continue;
            const json loom = entry.value("loom", json::object());
            if (string_field(loom, "registration") != "failed") break;
            std::string message = string_field(loom.value("error", json::object()), "message");
            if (message.empty()) message = "loom-serve could not prepare " + model_id;
            return {Readiness::Failed, message};
        }
    }
    return {Readiness::Pending, ""};
}

std::string startup_failure_detail(const std::vector<std::string>& output_lines) {
    constexpr std::size_t kMaxLines = 4;
    constexpr std::size_t kMaxChars = 1000;
    std::vector<std::string> kept;
    for (const auto& raw : output_lines) {
        const auto first = raw.find_first_not_of(" \t\r\n");
        if (first == std::string::npos) continue;
        const auto last = raw.find_last_not_of(" \t\r\n");
        kept.push_back(raw.substr(first, last - first + 1));
        if (kept.size() > kMaxLines) kept.erase(kept.begin());
    }
    std::string detail;
    for (const auto& line : kept) {
        if (!detail.empty()) detail += "; ";
        detail += line;
    }
    if (detail.size() > kMaxChars) detail = "..." + detail.substr(detail.size() - kMaxChars);
    return detail;
}

std::string parse_system_version(const std::string& output) {
    const auto first = output.find_first_not_of(" \t\r\n");
    if (first == std::string::npos) return "unknown";
    const auto line_end = output.find_first_of("\r\n", first);
    const std::string line =
        output.substr(first, line_end == std::string::npos ? std::string::npos : line_end - first);
    static const std::regex kSemver(
        R"((?:^|[^0-9A-Za-z])v?(\d+\.\d+(?:\.\d+)?(?:[A-Za-z0-9.+-]*)?))");
    std::smatch match;
    if (std::regex_search(line, match, kSemver)) {
        return "v" + match[1].str();
    }
    std::string lower = line;
    std::transform(lower.begin(), lower.end(), lower.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    if (lower.find("development") != std::string::npos) {
        return "development";
    }
    return "detected";
}

bool system_version_matches_release(const std::string& system_version, const SdkRelease& release) {
    auto strip_v = [](const std::string& value) -> std::string {
        if (!value.empty() && (value.front() == 'v' || value.front() == 'V')) {
            return value.substr(1);
        }
        return value;
    };
    const std::string installed = strip_v(system_version);
    if (installed.empty() || !std::isdigit(static_cast<unsigned char>(installed.front()))) {
        return false;
    }
    const std::string expected_version = strip_v(release.version);
    const std::string expected_tag = strip_v(release.tag);
    return (!expected_version.empty() && installed == expected_version) ||
           (!expected_tag.empty() && installed == expected_tag);
}

RuntimeChoice resolve_runtime_choice(const std::string& requested_backend,
                                     bool explicit_backend,
                                     bool has_external_hrx_override,
                                     const std::string& system_version,
                                     const SdkRelease& release) {
    if (requested_backend != "system") {
        return RuntimeChoice::ManagedHrx;
    }
    if (explicit_backend) {
        return RuntimeChoice::System;
    }
    if (has_external_hrx_override) {
        return RuntimeChoice::ManagedHrx;
    }
    return system_version_matches_release(system_version, release)
        ? RuntimeChoice::System
        : RuntimeChoice::ManagedHrx;
}

std::string effective_runtime_version(RuntimeChoice choice,
                                      const std::string& system_version,
                                      bool has_external_hrx_override,
                                      const std::string& external_hrx_version,
                                      const SdkRelease& release) {
    if (choice == RuntimeChoice::System) {
        return system_version;
    }
    if (has_external_hrx_override) {
        return external_hrx_version;
    }
    return release.version;
}

std::vector<std::string> suggested_labels(const json& info, const std::string& name) {
    const json card = info.is_object() ? info.value("card", json::object()) : json::object();
    const json features = card.is_object() ? card.value("features", json::object()) : json::object();
    const auto on = [&](const char* feature) {
        return features.is_object() && features.contains(feature) &&
               string_field(features[feature], "status") == "yes";
    };
    std::vector<std::string> labels = {"chat"};
    if (on("image_input")) labels.push_back("vision");
    if (on("tool_calling")) labels.push_back("tool-calling");
    if (on("thinking")) labels.push_back("reasoning");
    std::string lower = name;
    std::transform(lower.begin(), lower.end(), lower.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    if (lower.find("coder") != std::string::npos) labels.push_back("coding");
    if (on("speculative_decoding")) {
        const std::string method =
            string_field(features["speculative_decoding"].value("value", json::object()), "method");
        if (method == "mtp" || method == "dflash") labels.push_back(method);
    }
    return labels;
}

std::string suggested_name(const std::string& repo_id, const json& card) {
    std::string name = repo_id.substr(repo_id.find('/') + 1);
    static const std::string kSuffix = "-loom";
    if (name.size() > kSuffix.size() &&
        name.compare(name.size() - kSuffix.size(), kSuffix.size(), kSuffix) == 0) {
        name.resize(name.size() - kSuffix.size());
    }
    const json origins = card.is_object() ? card.value("origins", json::object()) : json::object();
    if (origins.is_object()) {
        for (const auto& [key, origin] : origins.items()) {
            (void)key;
            const std::string repository = string_field(origin, "repository");
            const std::string owner = repository.substr(0, repository.find('/'));
            if (!owner.empty() && name.size() > owner.size() + 1 &&
                name.compare(0, owner.size() + 1, owner + "-") == 0) {
                name = name.substr(owner.size() + 1);
                break;
            }
        }
    }
    return name + "-Loom";
}

std::uint64_t locked_bytes(const json& lock) {
    std::uint64_t total = 0;
    if (!lock.is_object() || !lock.contains("files") || !lock["files"].is_array()) return total;
    for (const auto& entry : lock["files"]) {
        if (entry.is_object() && entry.contains("size") && entry["size"].is_number_unsigned()) {
            total += entry["size"].get<std::uint64_t>();
        }
    }
    return total;
}

}  // namespace loom
}  // namespace backends
}  // namespace lemon
