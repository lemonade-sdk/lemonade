#include "lemon/backends/backend_ops.h"

#include <algorithm>
#include <filesystem>
#include "lemon/backends/backend_descriptor.h"
#include "lemon/backends/backend_descriptor_registry.h"
#include "lemon/backends/backend_registry.h"
#include "lemon/backends/backend_utils.h"
#include "lemon/backends/hf_cache_util.h"
#include "lemon/models/artifact_ref.h"
#include "lemon/models/artifact_store.h"
#include "lemon/models/fetchable_repository.h"
#include "lemon/utils/path_utils.h"

namespace fs = std::filesystem;

namespace lemon {
namespace backends {

using lemon::utils::path_from_utf8;
using lemon::utils::path_to_utf8;

std::string validate_companion_directory(const ModelInfo& info,
                                         const std::string& directory,
                                         const std::vector<std::string>& roles) {
    // Also called during collection registration, before artifacts are fetched.
    // Missing files are handled by the artifact store and download/load path.
    if (directory.empty()) return "";
    const auto model_dir = path_from_utf8(directory);
    if (!hf_cache::exists(model_dir)) return "";

    for (const auto& role : roles) {
        if (info.checkpoint(role).empty()) continue;
        const std::string path = info.resolved_path(role);
        if (path.empty()) continue;
        const auto companion = path_from_utf8(path);
        if (!hf_cache::exists(companion)) continue;
        std::error_code ec;
        if (!fs::equivalent(model_dir, companion.parent_path(), ec) || ec) {
            return "model '" + info.model_name + "' checkpoint '" + role +
                   "' must be in the model directory scanned by " + info.recipe +
                   " (" + directory + "). Select a colocated companion.";
        }
    }
    return "";
}

// Default checkpoint resolution: the shared remote-registry cache behavior. Locate the
// requested variant (or auxiliary file like mmproj) within the active snapshot,
// falling back to the main repo and finally the model cache directory.
std::string BackendOps::resolve_checkpoint_path(const ModelInfo& info,
                                                const CheckpointResolveContext& ctx) const {
    // A checkpoint that lives in no snapshot of its own — a side cache placed beside
    // the file it was built for — has nothing to find here. The source that fetches
    // it knows where it lands.
    if (checkpoint_layout(models::CheckpointRef{info.model_name, ctx.type}) != nullptr) {
        return "";
    }

    fs::path model_cache_path_fs = path_from_utf8(ctx.model_cache_path);

    if (!ctx.variant.empty()) {
        // Prefer refs/main for auxiliary checkpoints too (e.g. mmproj) so
        // companion files stay on the active snapshot as the main model.
        fs::path active_snapshot = hf_cache::active_snapshot_path(model_cache_path_fs);
        if (!active_snapshot.empty()) {
            fs::path direct_variant_path = active_snapshot / path_from_utf8(ctx.variant);
            if (hf_cache::exists(direct_variant_path)) {
                return path_to_utf8(direct_variant_path);
            }
            std::error_code ec;
            for (const auto& entry :
                 fs::recursive_directory_iterator(active_snapshot, hf_cache::dir_options(), ec)) {
                if (ec) break;
                if (entry.is_regular_file(ec)) {
                    if (entry.path().filename().string() == ctx.variant) {
                        return path_to_utf8(entry.path());
                    }
                } else if (entry.is_directory(ec)) {
                    fs::path variant_path = entry.path() / path_from_utf8(ctx.variant);
                    if (hf_cache::exists(variant_path)) {
                        return path_to_utf8(variant_path);
                    }
                }
                ec.clear();
            }
        }

        // Try to find the exact variant in the cache directory's subtree.
        if (hf_cache::exists(model_cache_path_fs)) {
            for (const auto& entry :
                 fs::recursive_directory_iterator(model_cache_path_fs, hf_cache::dir_options())) {
                if (entry.is_regular_file()) {
                    if (entry.path().filename().string() == ctx.variant) {
                        return path_to_utf8(entry.path());
                    }
                } else if (entry.is_directory()) {
                    fs::path variant_path = entry.path() / path_from_utf8(ctx.variant);
                    if (hf_cache::exists(variant_path)) {
                        return path_to_utf8(variant_path);
                    }
                }
            }
        }

        // Backward-compat: older downloads placed all files in the main repo dir.
        if (ctx.repo_id != ctx.main_repo_id) {
            std::string main_cache_path =
                ctx.hf_cache + "/" + hf_cache::repo_id_to_cache_dir_name(ctx.main_repo_id, ctx.registry_source);
            fs::path main_cache_path_fs = path_from_utf8(main_cache_path);
            if (fs::exists(main_cache_path_fs)) {
                for (const auto& entry : fs::recursive_directory_iterator(main_cache_path_fs)) {
                    if (entry.is_regular_file()) {
                        if (entry.path().filename().string() == ctx.variant) {
                            return path_to_utf8(entry.path());
                        }
                    } else if (entry.is_directory()) {
                        fs::path variant_path = entry.path() / path_from_utf8(ctx.variant);
                        if (fs::exists(variant_path)) {
                            return path_to_utf8(variant_path);
                        }
                    }
                }
            }
        }

        // Variant not found — signal not downloaded.
        return "";
    }

    fs::path active_snapshot = hf_cache::active_snapshot_path(model_cache_path_fs);
    if (!active_snapshot.empty()) {
        return path_to_utf8(active_snapshot);
    }

    // A snapshots directory without a usable refs/main is an interrupted or
    // otherwise uncommitted pull. Do not expose the cache root as a downloaded
    // model; a later pull can resume the preserved .partial files.
    if (hf_cache::exists(model_cache_path_fs / "snapshots")) {
        return "";
    }
    return ctx.model_cache_path;
}

bool BackendOps::is_downloaded(const ModelInfo& info, const BackendOpsContext& ctx) const {
    return ctx.artifacts != nullptr && ctx.artifacts->complete(info);
}

DownloadPolicy BackendOps::plan_download(const ModelInfo& info,
                                         const BackendOpsContext&) const {
    const lemon::BackendDescriptor* descriptor = descriptor_for(info.recipe);
    if (descriptor != nullptr && descriptor->self_manages_downloads) {
        return DownloadPolicy::SelfManaged;
    }
    return DownloadPolicy::Repository;
}

models::RepoListing BackendOps::latest_listing(const models::FetchableRepository& repository,
                                              const std::string& repo_id) const {
    return repository.list(repo_id, "");
}

void BackendOps::download_model(const ModelInfo& info, bool do_not_upgrade,
                                DownloadProgressCallback progress, const BackendOpsContext& ctx) const {
    (void)do_not_upgrade;
    if (ctx.fetch == nullptr) {
        throw std::runtime_error("No fetch service for " + info.checkpoint());
    }
    ctx.fetch->fetch_registry_artifacts(info, progress, ctx.cancel);
}

const BackendOps* default_backend_ops() {
    static const BackendOps kDefault;
    return &kDefault;
}

std::optional<utils::SetupReport> container_setup_failure() {
    const auto& manager = utils::ContainerManager::global();
    // check_podman() first, so check_host() sees Podman's actual rootless mode.
    const std::optional<utils::SetupFailure> podman = manager.check_podman();
    utils::SetupReport report;
    report.failures = manager.check_host();
    if (report.empty() && podman) report.failures.push_back(*podman);
    if (report.empty()) return std::nullopt;
    return report;
}

std::optional<utils::SetupReport> container_setup_failure(
    const std::string& recipe, const std::string& backend,
    const std::optional<utils::SetupReport>& host) {
    utils::SetupReport report = host.value_or(utils::SetupReport{});
    if (auto failure = ops_for(recipe)->check_container_host(backend)) {
        report.failures.push_back(*failure);
    }
    const ContainerPolicy* policy = BackendUtils::get_container_policy(recipe, backend);
    if (report.empty() && policy &&
        std::find(policy->devices.begin(), policy->devices.end(), "/dev/kfd") !=
            policy->devices.end()) {
        if (auto failure = utils::ContainerManager::global().check_selinux()) {
            report.failures.push_back(*failure);
        }
    }
    if (report.empty()) return std::nullopt;
    return report;
}

} // namespace backends
} // namespace lemon
