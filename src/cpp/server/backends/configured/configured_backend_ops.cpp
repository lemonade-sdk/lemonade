#include "lemon/backends/configured/backend_definition_binding.h"
#include "lemon/backends/configured/backend_hook_registry.h"
#include "lemon/backends/configured/configured_artifact_bridge.h"
#include "lemon/backends/configured/configured_backend_ops.h"
#include "lemon/backends/hf_cache_util.h"
#include "lemon/system_info.h"
#include "lemon/utils/path_utils.h"

#include <algorithm>
#include <filesystem>

namespace lemon::backends {
namespace {
std::string first_sentinel(const std::string& root, const std::string& sentinel, bool directory) {
    const auto path = utils::path_from_utf8(root);
    if (hf_cache::exists(path)) {
        for (const auto& entry : std::filesystem::recursive_directory_iterator(path, hf_cache::dir_options())) {
            if (entry.is_regular_file() && entry.path().filename() == sentinel) {
                return utils::path_to_utf8(directory ? entry.path().parent_path() : entry.path());
            }
        }
    }
    return "";
}
std::string extension_match(const std::string& root, const std::string& extension, bool sorted) {
    const auto path = utils::path_from_utf8(root);
    if (!hf_cache::exists(path)) return "";
    std::vector<std::string> matches;
    for (const auto& entry : std::filesystem::recursive_directory_iterator(path, hf_cache::dir_options())) {
        if (entry.is_regular_file() && entry.path().filename().string().find(extension) != std::string::npos) {
            const auto found = utils::path_to_utf8(entry.path());
            if (!sorted) return found;
            matches.push_back(found);
        }
    }
    if (matches.empty()) return "";
    std::sort(matches.begin(), matches.end());
    return matches.front();
}
}

ConfiguredBackendOps::ConfiguredBackendOps(std::shared_ptr<const BackendDefinition> definition) : definition_(std::move(definition)) {
    const auto artifacts = definition_->records.value("artifacts", json::object());
    for (const auto& [name, artifact] : artifacts.items()) {
        if (artifact.contains("hook")) artifact_hook_ = installed_backend_hooks().target<ArtifactHook>(artifact["hook"]["id"].get<std::string>(), HookStage::Artifacts)();
    }
}
void ConfiguredBackendOps::populate_metadata(ModelInfo& info, const BackendOpsContext& context) const {
    if (artifact_hook_) artifact_hook_->populate_metadata(info, context);
}
std::string ConfiguredBackendOps::validate_registration_checkpoint(const std::string& checkpoint) const {
    return artifact_hook_ ? artifact_hook_->validate_registration_checkpoint(checkpoint) : "";
}
std::string ConfiguredBackendOps::validate_checkpoint_file(const std::string& resolved_path) const {
    return artifact_hook_ ? artifact_hook_->validate_checkpoint_file(resolved_path) : "";
}
std::string ConfiguredBackendOps::resolve_checkpoint_path(const ModelInfo& info, const CheckpointResolveContext& context) const {
    if (artifact_hook_) return artifact_hook_->resolve_checkpoint_path(info, context);
    const auto artifacts = definition_->records.value("artifacts", json::object());
    const json* selected = nullptr;
    for (const auto& [name, artifact] : artifacts.items()) {
        if (artifact["role"] == "main") selected = &artifact;
    }
    for (const auto& [name, artifact] : artifacts.items()) {
        if (artifact["role"] == context.type) selected = &artifact;
    }
    if (selected && selected->value("cache_resolution", "default") == "active_snapshot") return hf_cache::active_snapshot_or_cache_path(context.model_cache_path);
    const auto cache = selected ? selected->value("cache_resolution", "default") : "default";
    if (cache == "sentinel_directory" || cache == "sentinel_file") {
        const auto found = first_sentinel(context.model_cache_path, selected->at("sentinel"), cache == "sentinel_directory");
        return found.empty() ? context.model_cache_path : found;
    }
    if (cache == "extension_file" && context.variant.empty()) {
        const auto found = extension_match(context.model_cache_path, selected->at("extension"),
            selected->value("selection", "sorted_first") == "sorted_first");
        return found.empty() ? context.model_cache_path : found;
    }
    return BackendOps::resolve_checkpoint_path(info, context);
}
std::string ConfiguredBackendOps::find_imported_checkpoint(const std::string& import_directory) const {
    if (artifact_hook_) return artifact_hook_->find_imported_checkpoint(import_directory);
    const auto artifacts = definition_->records.value("artifacts", json::object());
    for (const auto& [name, artifact] : artifacts.items()) {
        if (artifact["role"] != "main") continue;
        const auto import_mode = artifact.value("import_resolution", "default");
        if (import_mode == "sentinel_directory") {
            return first_sentinel(import_directory, artifact.at("sentinel"), true);
        }
        if (import_mode == "extension_file") {
            return extension_match(import_directory, artifact.at("extension"), false);
        }
    }
    return BackendOps::find_imported_checkpoint(import_directory);
}
const models::ArtifactLayout* ConfiguredBackendOps::checkpoint_layout(const models::CheckpointRef& checkpoint) const {
    if (artifact_hook_) return artifact_hook_->checkpoint_layout(checkpoint);
    const auto type = runtime::configured_checkpoint_type(checkpoint);
    const auto artifacts = definition_->records.value("artifacts", json::object());
    for (const auto& [name, artifact] : artifacts.items()) {
        if (artifact["role"] == type && artifact.value("layout", "snapshot") == "sibling") {
            return runtime::configured_sibling_layout();
        }
    }
    return nullptr;
}
bool ConfiguredBackendOps::acquires_lazily(const std::string& checkpoint_type) const {
    if (artifact_hook_) return artifact_hook_->acquires_lazily(checkpoint_type);
    const auto artifacts = definition_->records.value("artifacts", json::object());
    for (const auto& [name, artifact] : artifacts.items()) {
        if (artifact["role"] == checkpoint_type && artifact.value("acquires_lazily", false)) {
            return true;
        }
    }
    return false;
}
InstallParams ConfiguredBackendOps::install_params(const InstallContext& context) const {
    if (context.definition.get() != definition_.get() || context.spec.definition.get() != definition_.get()) throw std::invalid_argument("Install definition/spec ownership mismatch");
    const auto& install = definition_->records.at("install");
    if (install["strategy"] != "github_release") throw std::runtime_error("No install params function for recipe: " + context.public_recipe);
    std::string asset_backend = context.backend;
    if (install.value("asset_backend", "identity") == "collapse_rocm_prefix" && asset_backend.rfind("rocm", 0) == 0) asset_backend = "rocm";
    const std::string rocm_asset_family = context.platform.rocm_arch.empty()
        ? "" : SystemInfo::rocm_asset_family(context.platform.rocm_arch);
    const json values = {{"install", {{"backend", context.backend}, {"asset_backend", asset_backend},
        {"version", context.phase == InstallPhase::Repository ? context.pinned_version : context.resolved_version},
        {"requested_version", context.requested_version}, {"pinned_version", context.pinned_version}, {"resolved_version", context.resolved_version}}},
        {"platform", {{"os", context.platform.os}, {"machine_arch", context.platform.machine_arch},
                      {"rocm_arch", context.platform.rocm_arch}, {"rocm_asset_family", rocm_asset_family}}}};
    auto matches = [](const json& record, const char* selector, const std::string& value) {
        return !record.contains(selector) || std::find(record[selector].begin(), record[selector].end(), value) != record[selector].end();
    };
    std::vector<size_t> eligible;
    for (size_t i = 0; i < install["cases"].size(); ++i) eligible.push_back(i);
    auto filter = [&](const char* axis, const std::string& value, const std::string& error) {
        eligible.erase(std::remove_if(eligible.begin(), eligible.end(), [&](size_t i) { return !matches(install["cases"][i], axis, value); }), eligible.end());
        if (eligible.empty()) {
            const std::string key = install.contains("errors") && install["errors"].contains(error) ? error : "no_case";
            if (install.contains("errors") && install["errors"].contains(key)) throw std::runtime_error(definition_->required_value("/install/errors/" + key, values).get<std::string>());
            throw std::runtime_error("No matching install case");
        }
    };
    filter("backend", context.backend, "backend");
    filter("os", context.platform.os, "os");
    filter("machine_arch", context.platform.machine_arch, "machine_arch");
    if (context.platform.rocm_arch.empty() && std::all_of(eligible.begin(), eligible.end(), [&](size_t i) { return install["cases"][i].contains("arch"); })) {
        if (install.contains("errors") && install["errors"].contains("missing_arch")) throw std::runtime_error(definition_->required_value("/install/errors/missing_arch", values).get<std::string>());
    }
    filter("arch", context.platform.rocm_arch, "arch");
    const size_t index = eligible.front();
    const auto& record = install["cases"][index];
    if (record.value("requires_rocm_asset_family", false) && rocm_asset_family.empty()) {
        if (install.contains("errors") && install["errors"].contains("missing_arch")) {
            throw std::runtime_error(definition_->required_value("/install/errors/missing_arch", values).get<std::string>());
        }
        throw std::runtime_error(SystemInfo::get_unsupported_backend_error(definition_->recipe, context.backend));
    }
    const std::string pointer = "/install/cases/" + std::to_string(index);
    InstallParams result{record["repo"], definition_->required_value(pointer + "/filename", values).get<std::string>(), ""};
    if (record.contains("version_override")) result.version_override = definition_->required_value(pointer + "/version_override", values).get<std::string>();
    result.sha256 = record.value("sha256", "");
    return result;
}
PlatformInfo install_platform(const BackendSpec& spec, const std::string& backend, const InstallPlatformSources& sources) {
    auto platform = native_platform();
    platform.os = sources.os();
    if (spec.executable_definition) {
        const auto& cases = spec.executable_definition->compiled().normalized_declaration()["install"]["cases"];
        const auto matches = [](const json& record, const char* axis, const std::string& value) {
            return !record.contains(axis) || std::find(record[axis].begin(), record[axis].end(), value) != record[axis].end();
        };
        if (std::any_of(cases.begin(), cases.end(), [&](const auto& record) {
            return matches(record, "backend", backend) && matches(record, "os", platform.os) &&
                matches(record, "machine_arch", platform.machine_arch) && record.contains("arch");
        })) platform.rocm_arch = sources.rocm_arch();
    }
    if (spec.definition) {
        const auto& cases = spec.definition->records["install"]["cases"];
        const auto matches = [](const json& record, const char* axis, const std::string& value) {
            return !record.contains(axis) || std::find(record[axis].begin(), record[axis].end(), value) != record[axis].end();
        };
        if (std::any_of(cases.begin(), cases.end(), [&](const auto& record) {
            return matches(record, "backend", backend) && matches(record, "os", platform.os) &&
                (record.contains("arch") || record.value("requires_rocm_asset_family", false));
        })) platform.rocm_arch = sources.rocm_arch();
    }
    return platform;
}

}
