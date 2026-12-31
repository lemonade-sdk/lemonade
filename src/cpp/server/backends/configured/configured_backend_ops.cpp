#include "configured_vllm_sdcpp_thenoise_runtime_internal.h"
#include "configured_cloud_flm_loom_runtime_internal.h"
#include "lemon/backend_manager.h"
#include "lemon/backends/configured/backend_definition_binding.h"
#include "lemon/backends/configured/backend_hook_registry.h"
#include "lemon/backends/configured/configured_artifact_bridge.h"
#include "lemon/backends/configured/configured_backend_ops.h"
#include "lemon/backends/fastflowlm/fastflowlm_models.h"
#include "lemon/backends/hf_cache_util.h"
#include "lemon/backends/strata/strata_runtime.h"
#include "lemon/runtime_config.h"
#include "lemon/system_info.h"
#include "lemon/utils/json_utils.h"
#include "lemon/utils/path_utils.h"

#include <algorithm>
#include <cctype>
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
    if (definition_->records.value("launch", json::object()).value("profile", "") == "strata") profile_ops_ = strata::engine_ops();
}
std::string ConfiguredBackendOps::device_family(const std::string& family, const std::string& name) const {
    return profile_ops_ ? profile_ops_->device_family(family, name) : BackendOps::device_family(family, name);
}
std::string ConfiguredBackendOps::model_management_kind() const {
    if (!definition_->records.contains("model_management")) return "";
    return definition_->records["model_management"].value("kind", "");
}
void ConfiguredBackendOps::populate_metadata(ModelInfo& info, const BackendOpsContext& context) const {
    const std::string mm = model_management_kind();
    if (mm == "flm_cli") { info.max_context_window = fastflowlm::read_flm_max_context_window(info); return; }
    if (mm == "loom_bundle") { loom::bundle_ops::populate_metadata(info, context); return; }
    if (profile_ops_) { profile_ops_->populate_metadata(info, context); return; }
    if (artifact_hook_) artifact_hook_->populate_metadata(info, context);
}
std::string ConfiguredBackendOps::validate_registration_checkpoint(const std::string& checkpoint) const {
    if (model_management_kind() == "loom_bundle") return loom::bundle_ops::validate_registration_checkpoint(checkpoint);
    if (profile_ops_) return profile_ops_->validate_registration_checkpoint(checkpoint);
    return artifact_hook_ ? artifact_hook_->validate_registration_checkpoint(checkpoint) : "";
}
std::string ConfiguredBackendOps::validate_checkpoint_file(const std::string& resolved_path) const {
    if (profile_ops_) return profile_ops_->validate_checkpoint_file(resolved_path);
    return artifact_hook_ ? artifact_hook_->validate_checkpoint_file(resolved_path) : "";
}
std::optional<std::vector<std::string>> ConfiguredBackendOps::model_backends(const ModelInfo& info) const {
    return profile_ops_ ? profile_ops_->model_backends(info) : BackendOps::model_backends(info);
}
std::string ConfiguredBackendOps::checkpoint_revision(const ModelInfo& info, const std::string& type) const {
    return profile_ops_ ? profile_ops_->checkpoint_revision(info, type) : BackendOps::checkpoint_revision(info, type);
}
std::optional<double> ConfiguredBackendOps::streaming_memory_pool_gb(const ModelInfo& info, double system_ram_gb,
                                                                     double device_pool_gb) const {
    return profile_ops_ ? profile_ops_->streaming_memory_pool_gb(info, system_ram_gb, device_pool_gb)
                        : BackendOps::streaming_memory_pool_gb(info, system_ram_gb, device_pool_gb);
}
std::string ConfiguredBackendOps::validate_load(const ModelInfo& info) const {
    if (profile_ops_) return profile_ops_->validate_load(info);
    const auto artifacts = definition_->records.value("artifacts", json::object());
    for (const auto& [name, artifact] : artifacts.items()) {
        if (artifact.value("companion_placement", "") != "same_directory") continue;
        return validate_companion_directory(info, info.resolved_path(artifact["role"].get<std::string>()),
            definition_->records.at("metadata").value("optional_checkpoints", std::vector<std::string>{}));
    }
    return "";
}
DownloadPolicy ConfiguredBackendOps::plan_download(const ModelInfo& info, const BackendOpsContext& context) const {
    if (model_management_kind() == "none") return DownloadPolicy::None;
    return BackendOps::plan_download(info, context);
}
bool ConfiguredBackendOps::is_downloaded(const ModelInfo& info, const BackendOpsContext& context) const {
    const std::string mm = model_management_kind();
    if (mm == "none") return true;
    if (mm == "flm_cli") {
        const auto installed = fastflowlm::flm_installed_checkpoints();
        return std::find(installed.begin(), installed.end(), info.checkpoint()) != installed.end();
    }
    if (mm == "loom_bundle") return loom::bundle_ops::is_downloaded(info, context);
    return BackendOps::is_downloaded(info, context);
}
void ConfiguredBackendOps::download_model(const ModelInfo& info, bool do_not_upgrade, DownloadProgressCallback progress,
                                          const BackendOpsContext& context) const {
    const std::string mm = model_management_kind();
    if (mm == "none") return;
    if (mm == "flm_cli") {
        if (context.fetch == nullptr) {
            throw std::runtime_error("No fetch service while resolving the download source for: " + info.checkpoint());
        }
        fastflowlm::flm_download(info.checkpoint(), do_not_upgrade, progress,
                                 context.fetch->download_source_for(info));
        return;
    }
    if (mm == "loom_bundle") {
        loom::bundle_ops::download_model(info, do_not_upgrade, std::move(progress), context);
        return;
    }
    BackendOps::download_model(info, do_not_upgrade, std::move(progress), context);
}
void ConfiguredBackendOps::remove_self_managed_model(const ModelInfo& info) const {
    const std::string mm = model_management_kind();
    if (mm == "flm_cli") { fastflowlm::flm_remove(info.checkpoint()); return; }
    if (mm == "loom_bundle") { loom::bundle_ops::remove_self_managed_model(info); return; }
    BackendOps::remove_self_managed_model(info);
}
bool ConfiguredBackendOps::invalidates_cache_after_download() const {
    const std::string mm = model_management_kind();
    return mm == "flm_cli" || mm == "loom_bundle";
}
std::vector<ModelInfo> ConfiguredBackendOps::discover_models(const BackendOpsContext& context) const {
    if (model_management_kind() == "flm_cli") return fastflowlm::flm_discover_models();
    return BackendOps::discover_models(context);
}
std::string ConfiguredBackendOps::resolve_version(const std::string& backend, const std::string& file_version) const {
    const std::string mm = model_management_kind();
    if (mm == "flm_cli") {
        if (file_version.empty() || file_version == "unknown") return fastflowlm::flm_version();
        return file_version;
    }
    if (mm == "loom_bundle" && backend == "system") return loom::bundle_ops::system_version();
    return BackendOps::resolve_version(backend, file_version);
}
BackendOps::InstallCheck ConfiguredBackendOps::check_install(const std::string& backend, bool binary_found) const {
    if (model_management_kind() == "flm_cli") {
        if (!fastflowlm::flm_runtime_matches()) return {false, "Installed FastFlowLM build does not match 'flm.runtime'."};
        return {!fastflowlm::find_flm_executable().empty(), ""};
    }
    if (profile_ops_) return profile_ops_->check_install(backend, binary_found);
    return BackendOps::check_install(backend, binary_found);
}
std::optional<BackendOps::UnavailableState> ConfiguredBackendOps::classify_unavailable(
    const std::string& backend, const std::string& install_error, const std::string& install_command) const {
    if (model_management_kind() == "flm_cli") {
        if (install_error.empty()) return std::nullopt;
        return UnavailableState{"update_required", install_error, install_command, true};
    }
    if (profile_ops_) return profile_ops_->classify_unavailable(backend, install_error, install_command);
    return BackendOps::classify_unavailable(backend, install_error, install_command);
}
BackendSpec::BuildMatchesFn ConfiguredBackendOps::build_matches() const {
    if (model_management_kind() == "flm_cli") return fastflowlm::flm_build_matches;
    return {};
}
BackendSpec::ResolveAssetFn ConfiguredBackendOps::resolve_asset_fn() const {
    if (profile_ops_) return strata::resolve_engine_asset;
    return {};
}
BackendSpec::AdditionalAssetsFn ConfiguredBackendOps::additional_assets_fn() const {
    if (profile_ops_) return strata::additional_assets;
    return {};
}
BackendSpec::AssetHashFn ConfiguredBackendOps::asset_hash_fn() const {
    if (profile_ops_) return strata::asset_hash;
    return {};
}
std::string ConfiguredBackendOps::resolve_checkpoint_path(const ModelInfo& info, const CheckpointResolveContext& context) const {
    const std::string mm = model_management_kind();
    if (mm == "none") return "";
    if (mm == "flm_cli") return context.checkpoint;
    if (mm == "loom_bundle") return loom::bundle_ops::resolve_checkpoint_path(info, context);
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
    if (profile_ops_) return profile_ops_->find_imported_checkpoint(import_directory);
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
bool ConfiguredBackendOps::resolves_download_protocol(const std::string& protocol) const {
    const auto protocols = definition_->records.value("download_protocols", json::array());
    return std::find(protocols.begin(), protocols.end(), protocol) != protocols.end();
}
std::optional<std::vector<std::pair<std::string, std::string>>> ConfiguredBackendOps::runtime_devices(const std::string& backend) const {
    if (!definition_->records.contains("runtime_devices")) return std::nullopt;
    const auto& rd = definition_->records.at("runtime_devices");
    const auto& allowed = rd.at("backends");
    if (std::find(allowed.begin(), allowed.end(), backend) == allowed.end()) return std::nullopt;
    return runtime::probe_configured_runtime_devices(*definition_, backend);
}
namespace {
std::string strip_middle_digits(const std::string& version) {
    const size_t first_dash = version.find('-');
    const size_t second_dash = first_dash == std::string::npos ? std::string::npos : version.find('-', first_dash + 1);
    if (first_dash == std::string::npos || second_dash == std::string::npos) return version;
    const std::string middle = version.substr(first_dash + 1, second_dash - first_dash - 1);
    if (middle.empty() || !std::all_of(middle.begin(), middle.end(), [](unsigned char c) { return std::isdigit(c); })) return version;
    return version.substr(0, first_dash) + "-" + version.substr(second_dash + 1);
}
std::string load_therock_version() {
    auto config = utils::JsonUtils::load_from_file(utils::get_resource_path("resources/backend_versions.json"));
    if (!config.contains("therock") || !config["therock"].is_object() ||
        !config["therock"].contains("version") || !config["therock"]["version"].is_string()) {
        throw std::runtime_error("backend_versions.json is missing 'therock.version'");
    }
    std::string version = config["therock"]["version"].get<std::string>();
    if (!version.empty() && version[0] == 'v') version = version.substr(1);
    return version;
}
}
InstallParams ConfiguredBackendOps::install_params(const InstallContext& context) const {
    if (context.definition.get() != definition_.get() || context.spec.definition.get() != definition_.get()) throw std::invalid_argument("Install definition/spec ownership mismatch");
    const auto& install = definition_->records.at("install");
    const std::string strategy = install["strategy"];
    if (strategy != "github_release" && strategy != "direct_url") throw std::runtime_error("No install params function for recipe: " + context.public_recipe);
    if (profile_ops_) return strata::install_params(context.backend, context.phase == InstallPhase::Repository ? context.pinned_version : context.resolved_version);
    std::string effective_backend = context.backend;
    if (install.contains("rocm_channel_fallback") && effective_backend == "rocm") {
        std::string channel = "stable";
        if (const auto* cfg = RuntimeConfig::global()) channel = cfg->rocm_channel();
        if (channel == "nightly") channel = install["rocm_channel_fallback"].get<std::string>();
        effective_backend = "rocm-" + channel;
    } else if (effective_backend == "rocm" &&
               !definition_->records.at("metadata").value("rocm_channels", std::vector<std::string>{}).empty()) {
        effective_backend = BackendManager::canonical_backend_name(definition_->recipe, effective_backend);
    }
    std::string asset_backend = effective_backend;
    if (install.value("asset_backend", "identity") == "collapse_rocm_prefix" && asset_backend.rfind("rocm", 0) == 0) asset_backend = "rocm";
    const std::string raw_version = context.phase == InstallPhase::Repository ? context.pinned_version : context.resolved_version;
    const std::string transform = install.value("version_transform", "identity");
    std::string version = raw_version;
    if (transform == "strip_middle_digits") {
        version = strip_middle_digits(raw_version);
    } else if (transform == "strip_leading_v" && !raw_version.empty() && raw_version[0] == 'v') {
        version = raw_version.substr(1);
    }
    const std::string rocm_arch = context.platform.rocm_arch;
    const std::string rocm_asset_family = rocm_arch.empty() ? "" : SystemInfo::rocm_asset_family(rocm_arch);
    std::string cuda_arch;
    std::string therock_version;
    const auto* cfg = RuntimeConfig::global();
    const json install_config = cfg ? cfg->backend_config(RuntimeConfig::recipe_to_config_section(definition_->recipe))
                                    : json::object();
    const json base_values = {{"install", {{"backend", effective_backend}, {"raw_backend", context.backend}, {"asset_backend", asset_backend},
        {"version", version}, {"raw_version", raw_version}, {"config", install_config},
        {"requested_version", context.requested_version}, {"pinned_version", context.pinned_version}, {"resolved_version", context.resolved_version}}},
        {"platform", {{"os", context.platform.os}, {"machine_arch", context.platform.machine_arch},
                      {"rocm_arch", rocm_arch}, {"rocm_asset_family", rocm_asset_family},
                      {"cuda_arch", cuda_arch}, {"therock_version", therock_version}}}};
    auto matches = [](const json& record, const char* selector, const std::string& value) {
        return !record.contains(selector) || std::find(record[selector].begin(), record[selector].end(), value) != record[selector].end();
    };
    std::vector<size_t> eligible;
    for (size_t i = 0; i < install["cases"].size(); ++i) eligible.push_back(i);
    auto filter = [&](const char* axis, const std::string& value, const std::string& error) {
        eligible.erase(std::remove_if(eligible.begin(), eligible.end(), [&](size_t i) { return !matches(install["cases"][i], axis, value); }), eligible.end());
        if (eligible.empty()) {
            const std::string key = install.contains("errors") && install["errors"].contains(error) ? error : "no_case";
            if (install.contains("errors") && install["errors"].contains(key)) throw std::runtime_error(definition_->required_value("/install/errors/" + key, base_values).get<std::string>());
            throw std::runtime_error("No matching install case");
        }
    };
    filter("backend", effective_backend, "backend");
    filter("os", context.platform.os, "os");
    filter("machine_arch", context.platform.machine_arch, "machine_arch");
    if (context.platform.rocm_arch.empty() && std::all_of(eligible.begin(), eligible.end(), [&](size_t i) { return install["cases"][i].contains("arch"); })) {
        if (install.contains("errors") && install["errors"].contains("missing_arch")) throw std::runtime_error(definition_->required_value("/install/errors/missing_arch", base_values).get<std::string>());
    }
    filter("arch", context.platform.rocm_arch, "arch");
    const size_t index = eligible.front();
    const auto& record = install["cases"][index];
    const std::string pointer = "/install/cases/" + std::to_string(index);
    json values = base_values;
    if (record.value("requires_rocm_asset_family", false) && rocm_asset_family.empty()) {
        if (install.contains("errors") && install["errors"].contains("missing_arch")) {
            throw std::runtime_error(definition_->required_value("/install/errors/missing_arch", values).get<std::string>());
        }
        throw std::runtime_error(SystemInfo::get_unsupported_backend_error(definition_->recipe, context.backend));
    }
    if (record.value("requires_rocm_arch", false)) {
        if (rocm_arch.empty()) {
            throw std::runtime_error(SystemInfo::get_unsupported_backend_error(definition_->recipe, "rocm"));
        }
        values["platform"]["therock_version"] = load_therock_version();
    }
    if (record.value("requires_cuda_arch", false)) {
        cuda_arch = SystemInfo::get_cuda_arch();
        if (cuda_arch.empty()) {
            throw std::runtime_error(SystemInfo::get_unsupported_backend_error(definition_->recipe, "cuda"));
        }
        values["platform"]["cuda_arch"] = cuda_arch;
    }
    if (record.contains("version_prefix")) {
        const std::string prefix = record["version_prefix"].get<std::string>();
        if (raw_version.rfind(prefix, 0) != 0) {
            if (record.contains("version_prefix_error")) {
                throw std::runtime_error(definition_->required_value(pointer + "/version_prefix_error", values).get<std::string>());
            }
            throw std::runtime_error("Version '" + raw_version + "' must start with '" + prefix + "'");
        }
    }
    InstallParams result{record.value("repo", std::string()), definition_->required_value(pointer + "/filename", values).get<std::string>(), ""};
    if (record.contains("url")) result.url = definition_->required_value(pointer + "/url", values).get<std::string>();
    if (record.contains("archive_subdir")) result.archive_subdir = definition_->required_value(pointer + "/archive_subdir", values).get<std::string>();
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
        const auto& install = spec.definition->records["install"];
        const auto& cases = install["cases"];
        std::string effective_backend = backend;
        if (install.contains("rocm_channel_fallback") && effective_backend == "rocm") {
            std::string channel = "stable";
            if (const auto* cfg = RuntimeConfig::global()) channel = cfg->rocm_channel();
            if (channel == "nightly") channel = install["rocm_channel_fallback"].get<std::string>();
            effective_backend = "rocm-" + channel;
        }
        const auto matches = [](const json& record, const char* axis, const std::string& value) {
            return !record.contains(axis) || std::find(record[axis].begin(), record[axis].end(), value) != record[axis].end();
        };
        if (std::any_of(cases.begin(), cases.end(), [&](const auto& record) {
            return matches(record, "backend", effective_backend) && matches(record, "os", platform.os) &&
                (record.contains("arch") || record.value("requires_rocm_asset_family", false) ||
                 record.value("requires_rocm_arch", false) ||
                 record.dump().find("/platform/rocm_") != std::string::npos);
        })) platform.rocm_arch = sources.rocm_arch();
    }
    return platform;
}

}
