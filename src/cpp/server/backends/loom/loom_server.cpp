#include "backend_definition_resources.h"
#include "../configured/configured_wave3_runtime_internal.h"
#include "lemon/backend_manager.h"
#include "lemon/backends/backend_ops.h"
#include "lemon/backends/backend_utils.h"
#include "lemon/backends/configured/backend_definition_store.h"
#include "lemon/backends/configured/configured_backend_entry.h"
#include "lemon/backends/hf_cache_util.h"
#include "lemon/backends/loom/loom_bundle.h"
#include "lemon/backends/loom/loom_server.h"
#include "lemon/model_manager.h"
#include "lemon/models/artifact_layout.h"
#include "lemon/models/artifact_ref.h"
#include "lemon/models/artifact_resolver.h"
#include "lemon/models/artifact_transfer.h"
#include "lemon/models/fetchable_repository.h"
#include "lemon/models/registry_id.h"
#include "lemon/models/registry_types.h"
#include "lemon/system_info.h"
#include "lemon/utils/aixlog.hpp"
#include "lemon/utils/http_client.h"
#include "lemon/utils/path_utils.h"
#include "lemon/utils/safe_fs.h"
#include "lemon/wrapped_server.h"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <memory>
#include <stdexcept>
#include <utility>
#include <vector>

namespace fs = std::filesystem;

namespace lemon::backends::loom {
namespace {

constexpr const char* k_backend = "hrx";

fs::path hf_cache_root() {
    return utils::path_from_utf8(utils::get_hf_cache_dir());
}

fs::path repo_cache(const std::string& repo_id) {
    return hf_cache_root() / registry_repo_cache_dir_name(repo_id, models::huggingface_descriptor().id);
}

fs::path bundle_cache(const std::string& checkpoint) {
    const std::string repo_id = models::repo_id_from_checkpoint(checkpoint);
    validate_repo_id(repo_id);
    return repo_cache(repo_id);
}

json read_json_file(const fs::path& path) {
    std::ifstream stream(path, std::ios::binary);
    if (!stream) throw std::runtime_error("Cannot read " + utils::path_to_utf8(path));
    return json::parse(stream);
}

bool file_matches(const fs::path& path, std::uint64_t size, const std::string& algorithm,
                  const std::string& hash) {
    std::error_code ec;
    if (!fs::is_regular_file(path, ec) || fs::file_size(path, ec) != size || ec) return false;
    std::string error;
    return hash.empty() ||
           utils::HttpClient::verify_file_digest(utils::path_to_utf8(path), algorithm, hash, error);
}

fs::path cached_origin_copy(const OriginFile& file, bool verify) {
    const fs::path cache = repo_cache(file.repository);
    struct Candidate {
        fs::path path;
        bool needs_digest;
    };
    std::vector<Candidate> candidates;
    if (utils::is_safe_path_component(file.revision)) {
        candidates.push_back({cache / "snapshots" / file.revision / utils::path_from_utf8(file.file), false});
    }
    candidates.push_back({cache / "blobs" / file.sha256, false});
    const fs::path active = hf_cache::active_snapshot_path(cache);
    if (!active.empty()) candidates.push_back({active / utils::path_from_utf8(file.file), true});

    for (const auto& candidate : candidates) {
        std::error_code ec;
        const fs::path resolved = fs::canonical(candidate.path, ec);
        if (ec) continue;
        const bool hash = verify && candidate.needs_digest;
        if (file_matches(resolved, file.size, "sha256", hash ? file.sha256 : "")) return resolved;
    }
    return {};
}

bool place_origin_file(const OriginFile& file, const fs::path& dir) {
    const fs::path target = dir / utils::path_from_utf8(file.path);
    if (file_matches(target, file.size, "sha256", "")) return true;
    const fs::path source = cached_origin_copy(file, true);
    if (source.empty()) return false;

    std::error_code ec;
    fs::remove(target, ec);
    fs::create_directories(target.parent_path(), ec);
    ec.clear();
    fs::create_hard_link(source, target, ec);
    if (ec) {
        ec.clear();
        fs::copy_file(source, target, fs::copy_options::overwrite_existing, ec);
    }
    if (ec) return false;
    LOG(INFO, "Loom") << "Reusing " << utils::path_to_utf8(source) << " for " << file.path << std::endl;
    return true;
}

bool snapshot_ready(const fs::path& dir) {
    std::error_code ec;
    try {
        if (!fs::is_regular_file(dir / kCardFile, ec)) return false;
        if (fs::is_regular_file(dir / kCompleteMarker, ec)) {
            return read_json_file(dir / kCompleteMarker).value("loom", "") == kBundleRevision;
        }
        const json card = read_json_file(dir / kCardFile);
        const BundlePlan plan = plan_bundle(card, read_json_file(dir / kLockFile));
        for (const auto& path : program_files(card)) {
            if (!fs::is_regular_file(dir / utils::path_from_utf8(path), ec)) return false;
        }
        for (const auto& file : plan.locked_files) {
            if (!file_matches(dir / utils::path_from_utf8(file.path), file.size, "sha256", "")) {
                return false;
            }
        }
        for (const auto& file : plan.origin_files) {
            if (!file_matches(dir / utils::path_from_utf8(file.path), file.size, "sha256", "") &&
                cached_origin_copy(file, false).empty()) {
                return false;
            }
        }
        return true;
    } catch (const std::exception&) {
        return false;
    }
}

fs::path bundle_dir(const std::string& checkpoint) {
    const fs::path cache = bundle_cache(checkpoint);
    const fs::path active = hf_cache::active_snapshot_path(cache);
    if (!active.empty() && snapshot_ready(active)) return active;
    std::vector<std::pair<fs::file_time_type, fs::path>> snapshots;
    std::error_code ec;
    for (fs::directory_iterator it(cache / "snapshots", hf_cache::dir_options(), ec), end;
         !ec && it != end; it.increment(ec)) {
        std::error_code entry_ec;
        if (it->path() == active || !it->is_directory(entry_ec)) continue;
        snapshots.emplace_back(it->last_write_time(entry_ec), it->path());
    }
    std::sort(snapshots.begin(), snapshots.end(),
              [](const auto& a, const auto& b) { return a.first > b.first; });
    for (const auto& snapshot : snapshots) {
        if (snapshot_ready(snapshot.second)) return snapshot.second;
    }
    return {};
}

bool bundle_complete(const std::string& checkpoint) {
    return !bundle_dir(checkpoint).empty();
}

json read_info_file(const fs::path& dir) {
    return fs::exists(dir / kInfoFile) ? read_json_file(dir / kInfoFile) : json();
}

void drop_if_resized(const fs::path& path, std::uint64_t size) {
    std::error_code ec;
    if (fs::is_regular_file(path, ec) && fs::file_size(path, ec) != size) fs::remove(path, ec);
}

models::ArtifactRef bundle_ref(const std::string& checkpoint, const models::RegistryId& source) {
    if (source != models::huggingface_descriptor().id) {
        throw std::runtime_error("Loom bundles download from Hugging Face only");
    }
    models::ArtifactRef ref;
    ref.registry = source;
    ref.checkpoint_type = "main";
    ref.repo_id = models::repo_id_from_checkpoint(checkpoint);
    return ref;
}

class BundleFetcher {
public:
    BundleFetcher(std::unique_ptr<models::FetchableRepository> repository,
                  DownloadProgressCallback progress, utils::CancelToken cancel,
                  std::string target = "")
        : repository_(std::move(repository)), repo_id_(repository_->ref().repo_id),
          progress_(std::move(progress)), cancel_(std::move(cancel)),
          target_(std::move(target)) {}

    void run() {
        const models::RepoListing listing = list_bundle();
        const models::Placement placement{
            utils::path_to_utf8(hf_cache_root() / repository_->cache_dir_name(repo_id_)),
            listing.revision.id.empty() ? listing.download_revision : listing.revision.id, ""};
        const std::string snapshot = models::hf_hub_layout().directory(placement);
        if (snapshot.empty()) {
            throw std::runtime_error("Refusing to download " + repo_id_ + " into revision '" +
                                     placement.revision + "'");
        }
        dir_ = utils::path_from_utf8(snapshot);
        std::error_code ec;
        fs::create_directories(dir_, ec);
        fs::remove(dir_ / kCompleteMarker, ec);

        std::vector<RegistryFile> bundle_files;
        for (const auto& file : listing.files) {
            if (file.directory || file.path == ".gitattributes") continue;
            if (!is_contained_relative_path(file.path)) {
                throw std::runtime_error("Loom bundle file escapes its folder: " + file.path);
            }
            bundle_files.push_back(file);
        }

        models::DownloadPlan card_plan{utils::path_to_utf8(dir_), {}};
        for (const char* name : {kCardFile, kLockFile}) {
            const auto it = std::find_if(bundle_files.begin(), bundle_files.end(),
                                         [&](const RegistryFile& file) { return file.path == name; });
            if (it == bundle_files.end()) {
                throw std::runtime_error(repo_id_ + " is not a Loom bundle: it has no " + name);
            }
            card_plan.files.push_back(bundle_download(*it, listing.revision));
        }
        const auto info_file = std::find_if(bundle_files.begin(), bundle_files.end(),
                                            [](const RegistryFile& file) { return file.path == kInfoFile; });
        if (!target_.empty() && info_file != bundle_files.end()) {
            card_plan.files.push_back(bundle_download(*info_file, listing.revision));
        }
        execute(card_plan, nullptr);
        if (!target_.empty() && info_file != bundle_files.end() &&
            !bundle_supports_target(read_json_file(dir_ / kInfoFile), target_)) {
            throw std::runtime_error(repo_id_ + " is not supported on this GPU (" + target_ + ")");
        }
        const BundlePlan bundle = plan_bundle(read_json_file(dir_ / kCardFile), read_json_file(dir_ / kLockFile));

        models::DownloadPlan plan{utils::path_to_utf8(dir_), {}};
        for (const auto& file : bundle_files) plan.files.push_back(bundle_download(file, listing.revision));
        for (const auto& file : bundle.origin_files) plan.files.push_back(origin_download(file));
        execute(plan, progress_);
        for (const auto& file : bundle.locked_files) {
            if (!file_matches(dir_ / utils::path_from_utf8(file.path), file.size, "sha256", file.sha256)) {
                throw std::runtime_error(file.path + " does not match the bundle's lock");
            }
        }

        std::ofstream marker(dir_ / kCompleteMarker, std::ios::binary | std::ios::trunc);
        marker << json{{"repo_id", repo_id_}, {"revision", listing.revision.id},
                       {"model_id", bundle.model_id}, {"loom", kBundleRevision}}.dump(2);
        if (!marker.good()) throw std::runtime_error("Cannot record the completed Loom bundle");
        marker.close();
        models::hf_hub_layout().activate(placement);

        if (progress_) {
            DownloadProgress done;
            done.complete = true;
            done.percent = 100;
            (void)progress_(done);
        }
    }

private:
    models::RepoListing list_bundle() const {
        try {
            return repository_->list(repo_id_, kBundleRevision);
        } catch (const RegistryNotFoundError&) {
            LOG(INFO, "Loom") << repo_id_ << " has no " << kBundleRevision
                              << " tag; using its default branch" << std::endl;
            return repository_->list(repo_id_);
        }
    }

    models::DownloadFile bundle_download(const RegistryFile& file, const models::Revision& revision) {
        drop_if_resized(dir_ / utils::path_from_utf8(file.path), file.size);
        return {file.path, repository_->file_url({repo_id_, revision, file.path}), file.size,
                file.hash_algorithm, file.hash, ""};
    }

    models::DownloadFile origin_download(const OriginFile& file) {
        drop_if_resized(dir_ / utils::path_from_utf8(file.path), file.size);
        (void)place_origin_file(file, dir_);
        return {file.path,
                repository_->file_url({file.repository, models::Revision{file.revision, true}, file.file}),
                file.size, "sha256", file.sha256, ""};
    }

    void execute(const models::DownloadPlan& plan, DownloadProgressCallback progress) {
        models::ArtifactTransfer::with_default_transfers().execute(
            plan, repository_->auth_headers(), std::move(progress), cancel_);
    }

    std::unique_ptr<models::FetchableRepository> repository_;
    std::string repo_id_;
    DownloadProgressCallback progress_;
    utils::CancelToken cancel_;
    std::string target_;
    fs::path dir_;
};

std::string detect_supported_gpu(std::vector<std::string>* found = nullptr) {
    try {
        const auto system_info = create_system_info();
        std::vector<GPUInfo> gpus = {system_info->get_amd_igpu_device()};
        const auto dgpus = system_info->get_amd_dgpu_devices();
        gpus.insert(gpus.end(), dgpus.begin(), dgpus.end());
        for (const auto& gpu : gpus) {
            if (!gpu.available) continue;
            const std::string arch = identify_rocm_arch_from_name(gpu.name);
            const std::string target = device_target(arch, gpu.name, gpu.vram_gb);
            if (!target.empty()) return target;
            if (found != nullptr && !arch.empty()) found->push_back(arch);
        }
    } catch (...) {}
    return "";
}

std::string require_supported_gpu() {
    std::vector<std::string> found;
    const std::string target = detect_supported_gpu(&found);
    if (!target.empty()) return target;
    std::string detail;
    for (const auto& arch : found) detail += (detail.empty() ? ", found " : ", ") + arch;
    throw std::runtime_error(
        "Loom requires an AMD Strix Halo (gfx1151), Radeon gfx1201 32 GB (AI PRO R9700) or "
        "Radeon gfx1201 16 GB (RX 9070 XT, RX 9070) GPU" + detail);
}

}

namespace bundle_ops {

std::string resolve_checkpoint_path(const ModelInfo&, const CheckpointResolveContext& ctx) {
    try {
        return utils::path_to_utf8(bundle_dir(ctx.checkpoint));
    } catch (const std::invalid_argument&) {
        return "";
    }
}

bool is_downloaded(const ModelInfo& info, const BackendOpsContext&) {
    try {
        return bundle_complete(info.checkpoint());
    } catch (const std::invalid_argument&) {
        return false;
    }
}

void download_model(const ModelInfo& info, bool do_not_upgrade, DownloadProgressCallback progress,
                    const BackendOpsContext& ctx) {
    if (do_not_upgrade && is_downloaded(info, ctx)) return;
    if (ctx.fetch == nullptr) {
        throw std::runtime_error("No fetch service while resolving the download source for: " +
                                 info.checkpoint());
    }
    const models::ArtifactRef ref = bundle_ref(info.checkpoint(), ctx.fetch->download_source_for(info));
    BundleFetcher(ctx.fetch->repository_for(ref), std::move(progress), ctx.cancel).run();
}

void remove_self_managed_model(const ModelInfo& info) {
    std::error_code ec;
    fs::remove_all(bundle_cache(info.checkpoint()), ec);
    if (ec) {
        throw std::runtime_error("Failed to remove the Loom bundle for " + info.checkpoint() +
                                 ": " + ec.message());
    }
}

std::string validate_registration_checkpoint(const std::string& checkpoint) {
    if (checkpoint.find(':') != std::string::npos) {
        return "Loom checkpoints name a whole bundle repository (org/name), without a variant";
    }
    try {
        validate_repo_id(checkpoint);
    } catch (const std::invalid_argument& error) {
        return error.what();
    }
    return "";
}

void populate_metadata(ModelInfo& info, const BackendOpsContext&) {
    try {
        const fs::path dir = bundle_dir(info.checkpoint());
        std::error_code ec;
        if (dir.empty() || !fs::is_regular_file(dir / kCardFile, ec)) return;
        const json card = read_json_file(dir / kCardFile);
        const QuickStart start = quick_start(read_json_file(dir / kInfoFile), detect_supported_gpu());
        const PresetLimits limits = preset_limits(card, start.preset);
        if (limits.context_capacity > 0) info.max_context_window = limits.context_capacity;
        if (limits.max_tokens > 0) info.max_output_tokens = limits.max_tokens;
    } catch (const std::exception& error) {
        LOG(WARNING, "Loom") << "Cannot read the card for " << info.checkpoint() << ": "
                             << error.what() << std::endl;
    }
}

std::string prepare_bundle_for_load(const std::string& model_name, const ModelInfo& model_info,
                                    const RecipeOptions& options, ModelManager* model_manager,
                                    BackendManager* backend_manager, int port,
                                    std::string& served_model_id, ServerCommand& command) {
    const std::string target = require_supported_gpu();
    backend_manager->install_backend(spec()->recipe, k_backend);

    const std::string checkpoint = model_info.checkpoint();
    const auto fetch = [&] {
        const models::ArtifactRef ref = bundle_ref(checkpoint, model_manager->download_source_for(model_info));
        BundleFetcher(model_manager->resolver().repository_for(ref, {}), nullptr, {}, target).run();
    };
    if (!bundle_complete(checkpoint)) fetch();
    fs::path dir = bundle_dir(checkpoint);
    if (!dir.empty()) {
        const json cached = read_info_file(dir);
        if (bundle_supports_target(cached, target) && !records_quick_start(cached, target)) {
            LOG(INFO, "Loom") << checkpoint << " records no Quick start for " << target
                              << "; fetching its current card" << std::endl;
            try {
                fetch();
                dir = bundle_dir(checkpoint);
            } catch (const std::exception& error) {
                LOG(WARNING, "Loom") << "Cannot refresh " << checkpoint << ": " << error.what() << std::endl;
            }
        }
    }
    if (dir.empty()) throw std::runtime_error("The Loom bundle for " + model_name + " is incomplete");
    const json card = read_json_file(dir / kCardFile);
    const BundlePlan plan = plan_bundle(card, read_json_file(dir / kLockFile));
    for (const auto& file : plan.origin_files) {
        if (!place_origin_file(file, dir)) {
            throw std::runtime_error(file.path + " is missing from the Loom bundle for " + model_name);
        }
    }
    served_model_id = plan.model_id;

    const json info = read_info_file(dir);
    if (!bundle_supports_target(info, target)) {
        throw std::runtime_error(model_name + " is not supported on this GPU (" + target + ")");
    }

    constexpr bool k_preload = true;
    const std::string loom_args = options.get_option("loom_args").get<std::string>();
    const QuickStart qs = quick_start(info, target);
    const std::vector<std::string> sa = serve_args(qs, k_preload, loom_args);

    command.program = BackendUtils::get_backend_binary_path(*spec(), k_backend);
    command.args = build_server_argv(utils::path_to_utf8(dir), port, qs.preset, sa, loom_args, qs.device_query);
    command.port = port;
    command.ready_endpoint = "/readyz";
    LOG(INFO, "Loom") << "Starting loom-serve for " << model_name << " (" << served_model_id
                      << ") on port " << port << std::endl;
    return target;
}

}

std::shared_ptr<const ConfiguredBackendEntry> configured_entry() {
    static const auto entry = [] {
        auto result = BackendDefinitionStore().validate({"embedded:loom.json", k_loom_definition, DefinitionOrigin::Builtin});
        if (!result.definition) throw DefinitionValidationError(std::move(result.diagnostics));
        return ConfiguredBackendEntry::make(result.definition, TrustedCompatibility::LegacyCompletionAndResponsesSse);
    }();
    return entry;
}

std::unique_ptr<WrappedServer> create(const BackendContext& ctx) { return configured_entry()->factory(ctx); }
const BackendSpec* spec() { return &configured_entry()->spec; }
const BackendOps* ops() { return configured_entry()->ops.get(); }

}
