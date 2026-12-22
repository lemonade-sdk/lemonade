#include "lemon/backends/loom/loom_server.h"

#include "lemon/backend_manager.h"
#include "lemon/chat_context.h"
#include "lemon/error_types.h"
#include "lemon/parallel_requests.h"
#include "lemon/backends/backend_ops.h"
#include "lemon/backends/backend_utils.h"
#include "lemon/backends/hf_cache_util.h"
#include "lemon/backends/loom/loom.h"
#include "lemon/backends/loom/loom_bundle.h"
#include "lemon/model_manager.h"
#include "lemon/reasoning_efforts.h"
#include "lemon/models/artifact_transfer.h"
#include "lemon/models/download_markers.h"
#include "lemon/models/fetchable_repository.h"
#include "lemon/models/registry_id.h"
#include "lemon/models/registry_types.h"
#include "lemon/runtime_config.h"
#include "lemon/server_process.h"
#include "lemon/system_info.h"
#include "lemon/utils/http_client.h"
#include "lemon/utils/path_utils.h"
#include "lemon/utils/process_manager.h"
#include "lemon/utils/safe_fs.h"
#include "lemon/utils/custom_args.h"

#include <lemon/utils/aixlog.hpp>

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <stdexcept>
#include <thread>
#include <utility>
#include <vector>

#ifndef _WIN32
#include <unistd.h>
#endif

namespace fs = std::filesystem;

namespace lemon {
namespace backends {

namespace {

constexpr const char* kBackend = "hrx";
constexpr const char* kGufoBackend = "gufo";
constexpr long kBundleTimeoutSeconds = 3600;

fs::path hf_cache_root() {
    return utils::path_from_utf8(utils::get_hf_cache_dir());
}

fs::path repo_cache_in(const fs::path& root, const std::string& repo_id) {
    return root / registry_repo_cache_dir_name(repo_id, models::huggingface_descriptor().id);
}

// The roots a Loom repository is read from: the cache Lemonade fills, then the
// directory an operator pointed extra_models_dir at, which the other recipes
// adopt a moved repository cache from.
std::vector<fs::path> cache_roots() {
    std::vector<fs::path> roots{hf_cache_root()};
    const RuntimeConfig* config = RuntimeConfig::global();
    std::string extra;
    try {
        extra = config != nullptr ? config->extra_models_dir() : std::string();
    } catch (const std::exception&) {
        // A config without the key has no extra models directory.
    }
    if (!extra.empty()) {
        fs::path dir = utils::path_from_utf8(extra).lexically_normal();
        if (dir.lexically_normal() != roots.front().lexically_normal()) {
            roots.push_back(std::move(dir));
        }
    }
    return roots;
}

fs::path repo_cache(const std::string& repo_id) {
    return repo_cache_in(hf_cache_root(), repo_id);
}

std::string bundle_repo_id(const std::string& checkpoint) {
    const std::string repo_id = models::repo_id_from_checkpoint(checkpoint);
    loom::validate_repo_id(repo_id);
    return repo_id;
}

// Bundles download from Hugging Face only, into the cache `hf` and loom-fetch fill.
fs::path bundle_cache(const std::string& checkpoint) {
    return repo_cache(bundle_repo_id(checkpoint));
}

// Reads prefer the managed cache. Only that cache allows removal.
std::vector<fs::path> bundle_caches(const std::string& repo_id) {
    std::vector<fs::path> caches;
    for (const auto& root : cache_roots()) caches.push_back(repo_cache_in(root, repo_id));
    return caches;
}

json read_json_file(const fs::path& path) {
    std::ifstream stream(path, std::ios::binary);
    if (!stream) throw std::runtime_error("Cannot read " + utils::path_to_utf8(path));
    return json::parse(stream);
}

bool file_matches(const fs::path& path, std::uint64_t size, const std::string& algorithm,
                  const std::string& hash, const utils::CancelToken& cancel = {}) {
    std::error_code ec;
    if (!fs::is_regular_file(path, ec) || fs::file_size(path, ec) != size || ec) return false;
    std::string error;
    return hash.empty() ||
           utils::HttpClient::verify_file_digest(utils::path_to_utf8(path), algorithm, hash, error, cancel);
}

// Discovery checks sizes only. A local transfer commits to one source, so verify
// its contents before choosing it over the registry.
fs::path cached_origin_copy(const loom::OriginFile& file, bool verify,
                            const fs::path& previous_bundle = {}, const utils::CancelToken& cancel = {}) {
    std::vector<fs::path> candidates;
    // Both roots: an origin repository an operator moved to extra_models_dir is a
    // copy to reuse, not weights to download again.
    const std::vector<fs::path> roots = cache_roots();
    for (std::size_t index = 0; index < roots.size(); ++index) {
        const bool managed = index == 0;
        const fs::path cache = repo_cache_in(roots[index], file.repository);
        if (utils::is_safe_path_component(file.revision)) {
            candidates.push_back(cache / "snapshots" / file.revision / utils::path_from_utf8(file.file));
        }
        candidates.push_back(cache / "blobs" / file.sha256);
        const fs::path active = hf_cache::active_snapshot_path(cache);
        if (active.empty()) continue;
        if (!managed && !verify) continue;
        candidates.push_back(active / utils::path_from_utf8(file.file));
    }
    if (!previous_bundle.empty()) {
        candidates.push_back(previous_bundle / utils::path_from_utf8(file.path));
    }

    std::set<fs::path> checked;
    for (const auto& candidate : candidates) {
        std::error_code ec;
        const fs::path resolved = fs::canonical(candidate, ec);
        if (ec || !checked.insert(resolved).second) continue;
        if (file_matches(resolved, file.size, "sha256", verify ? file.sha256 : "", cancel)) return resolved;
    }
    return {};
}

// loom-serve reads every file relative to the card, so an origin file cached in
// its own repository is linked beside it.
bool place_origin_file(const loom::OriginFile& file, const fs::path& dir,
                       const utils::CancelToken& cancel) {
    const fs::path target = dir / utils::path_from_utf8(file.path);
    if (file_matches(target, file.size, "sha256", "")) return true;
    const fs::path source = cached_origin_copy(file, true, {}, cancel);
    if (cancel.cancelled()) throw std::runtime_error("Load cancelled");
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

// `may_materialize` is true for the cache Lemonade fills: an origin file the cache
// holds elsewhere is linked beside the card there. A bundle under extra_models_dir
// is read where its owner put it, so it is ready only with its own origin files —
// anything missing is fetched into the managed cache instead.
bool snapshot_ready(const fs::path& dir, bool may_materialize) {
    std::error_code ec;
    try {
        if (!fs::is_regular_file(dir / loom::kCardFile, ec)) return false;
        const json card = read_json_file(dir / loom::kCardFile);
        if (!loom::supports_card(card)) return false;
        const loom::BundlePlan plan = loom::plan_bundle(card, read_json_file(dir / loom::kLockFile));
        for (const auto& path : loom::program_files(card)) {
            if (!fs::is_regular_file(dir / utils::path_from_utf8(path), ec)) return false;
        }
        for (const auto& file : plan.locked_files) {
            if (!file_matches(dir / utils::path_from_utf8(file.path), file.size, "sha256", "")) {
                return false;
            }
        }
        for (const auto& file : plan.origin_files) {
            if (file_matches(dir / utils::path_from_utf8(file.path), file.size, "sha256", "")) {
                continue;
            }
            if (!may_materialize || cached_origin_copy(file, false).empty()) return false;
        }
        return true;
    } catch (const std::exception&) {
        return false;
    }
}

// refs/main's snapshot when it is ready, else the newest ready one: `hf` points
// refs/main at whatever revision it last resolved, a card-only fetch included.
fs::path ready_snapshot(const fs::path& cache, bool may_materialize) {
    const fs::path active = hf_cache::active_snapshot_path(cache);
    const auto ready = [may_materialize](const fs::path& dir) {
        return models::interrupted_download(utils::path_to_utf8(dir)).empty() &&
               snapshot_ready(dir, may_materialize);
    };
    if (!active.empty() && ready(active)) return active;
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
        if (ready(snapshot.second)) return snapshot.second;
    }
    return {};
}

fs::path bundle_dir(const std::string& checkpoint) {
    const std::vector<fs::path> caches = bundle_caches(bundle_repo_id(checkpoint));
    for (std::size_t index = 0; index < caches.size(); ++index) {
        const fs::path dir = ready_snapshot(caches[index], /*may_materialize=*/index == 0);
        if (!dir.empty()) return dir;
    }
    return {};
}

bool bundle_complete(const std::string& checkpoint) {
    return !bundle_dir(checkpoint).empty();
}

json read_info_file(const fs::path& dir) {
    return fs::exists(dir / loom::kInfoFile) ? read_json_file(dir / loom::kInfoFile) : json();
}

void require_huggingface(const models::RegistryId& source) {
    if (source != models::huggingface_descriptor().id) {
        throw std::runtime_error("Loom bundles download from Hugging Face only");
    }
}

bool listing_card_supported(const models::FetchableRepository& repository,
                            const models::RepoListing& listing) {
    const auto url = repository.file_url({listing.repo_id, listing.revision, loom::kCardFile});
    if (models::LocalCopyFileTransfer().handles(url)) {
        const auto path = utils::path_from_utf8(models::path_from_file_url(url));
        return loom::supports_card(read_json_file(path));
    }
    const auto response = utils::HttpClient::get(url, repository.auth_headers());
    if (response.status_code != 200) {
        throw std::runtime_error(listing.repo_id + " has no readable " + loom::kCardFile + " (HTTP " +
                                 std::to_string(response.status_code) + ")");
    }
    return loom::supports_card(json::parse(response.body, nullptr, false));
}

// The default branch, unless its card is newer than this Lemonade reads: then
// the newest SDK tag whose card it does.
models::RepoListing supported_listing(const models::FetchableRepository& repository,
                                      const std::string& repo_id) {
    models::RepoListing listing = repository.list(repo_id);
    if (listing_card_supported(repository, listing)) return listing;

    std::string endpoint = utils::get_environment_variable_utf8("HF_ENDPOINT");
    if (endpoint.empty()) endpoint = models::huggingface_descriptor().endpoint_default;
    const auto refs = utils::HttpClient::get(
        huggingface_repository_api_url(endpoint, repo_id, "") + "/refs",
        repository.auth_headers());
    if (refs.status_code == 200) {
        for (const auto& tag : loom::sdk_tags_newest_first(json::parse(refs.body, nullptr, false))) {
            listing = repository.list(repo_id, tag);
            if (listing_card_supported(repository, listing)) {
                LOG(INFO, "Loom") << repo_id << "'s default branch has a newer card format than "
                                  << "Lemonade reads; using its " << tag << " tag" << std::endl;
                return listing;
            }
        }
    }
    throw std::runtime_error(repo_id + " needs a newer Lemonade: its card format is newer than " +
                             "schema_version " + std::to_string(loom::kCardSchemaVersion) +
                             " and no SDK tag has a supported card");
}

bool quick_start_refresh_checked(const fs::path& dir, const std::string& target);
void mark_quick_start_refresh_checked(const fs::path& dir, const std::string& target);

loom::CandidateList detect_amd_gpus();

bool has_external_loom_device_env() {
    return std::getenv("HAL_AMD_GPU_ASSIGNMENT") != nullptr ||
           std::getenv("HAL_VISIBLE_AMDGPU_DEVICES") != nullptr;
}

struct FetchPreflight {
    loom::CandidateList candidates;
    std::string custom_args;
    std::function<bool(const fs::path& config_path, const json& info)> runtime_supports_assignment;
};

class BundlePlans final : public models::RegistryPlanProvider {
public:
    explicit BundlePlans(bool for_load, std::optional<FetchPreflight> preflight = std::nullopt)
        : for_load_(for_load), preflight_(std::move(preflight)) {}

    bool managed_only() const override { return for_load_; }

    models::DownloadPlan metadata(const models::RegistryPlanContext& ctx) const override {
        const auto& listing = ctx.listing;
        models::DownloadPlan plan{ctx.snapshot, {}};
        for (const std::string name :
             {loom::kCardFile, loom::kLockFile, loom::kInfoFile, loom::kConfigFile}) {
            const bool optional = (name == loom::kInfoFile || name == loom::kConfigFile);
            if (optional && !for_load_) continue;
            const auto it = std::find_if(listing.files.begin(), listing.files.end(),
                [&](const RegistryFile& file) { return !file.directory && file.path == name; });
            if (it != listing.files.end()) {
                plan.files.push_back(bundle_download(ctx, *it));
            } else if (!optional) {
                throw std::runtime_error(listing.repo_id + " is not a Loom bundle: it has no " + name);
            }
        }
        return plan;
    }

    models::DownloadPlan payload(const models::RegistryPlanContext& ctx) override {
        const auto& listing = ctx.listing;
        const auto dir = utils::path_from_utf8(ctx.snapshot);
        if (preflight_ && fs::exists(dir / loom::kInfoFile)) {
            const json info = read_info_file(dir);
            const loom::TargetSelection selection =
                loom::select_bundle_target(preflight_->candidates, info);
            if (!selection.rejected.empty()) {
                throw std::runtime_error(listing.repo_id + " is not supported on this GPU (" +
                                         selection.rejected + ")");
            }
            if (preflight_->candidates.size() > 1 && !selection.target.empty() &&
                !selection.rejected_candidate.empty()) {
                const fs::path config_path =
                    fs::exists(dir / loom::kConfigFile) ? (dir / loom::kConfigFile) : fs::path();
                const bool runtime_supports_assignment =
                    preflight_->runtime_supports_assignment &&
                    preflight_->runtime_supports_assignment(config_path, info);
                const loom::GpuAssignmentPlan gpu_assignment = loom::resolve_gpu_assignment(
                    preflight_->candidates.size(), selection, preflight_->custom_args,
                    runtime_supports_assignment, has_external_loom_device_env());
                if (!gpu_assignment.error.empty()) {
                    throw std::runtime_error(listing.repo_id + ": " + gpu_assignment.error);
                }
            }
        }
        const auto card = read_json_file(dir / loom::kCardFile);
        bundle_ = loom::plan_bundle(card, read_json_file(dir / loom::kLockFile));
        models::DownloadPlan plan{ctx.snapshot, {}};
        for (const auto& file : listing.files) {
            if (file.directory || file.path == ".gitattributes" || file.path == loom::kCardFile ||
                file.path == loom::kLockFile ||
                (for_load_ &&
                 (file.path == loom::kInfoFile || file.path == loom::kConfigFile))) {
                continue;
            }
            if (!loom::is_contained_relative_path(file.path)) {
                throw std::runtime_error("Loom bundle file escapes its folder: " + file.path);
            }
            plan.files.push_back(bundle_download(ctx, file));
        }

        const auto previous = utils::path_from_utf8(ctx.previous);
        for (const auto& file : bundle_.origin_files) {
            const auto listed = std::find_if(plan.files.begin(), plan.files.end(),
                [&](const models::DownloadFile& entry) { return entry.name == file.path; });
            if (listed != plan.files.end()) {
                if (listed->expected_hash_algorithm != "sha256" || listed->expected_hash.empty() ||
                    listed->expected_hash == file.sha256) {
                    listed->size = file.size;
                    listed->expected_hash_algorithm = "sha256";
                    listed->expected_hash = file.sha256;
                    continue;
                }
                plan.files.erase(listed);
            }
            fs::path source;
            if (ctx.managed) {
                // The registry transfer verifies and repairs an existing destination.
                // A local copy skips it, even when the pinned source is valid.
                if (!fs::exists(dir / utils::path_from_utf8(file.path))) {
                    source = cached_origin_copy(file, true, previous, ctx.cancel);
                }
            } else if (!previous.empty()) {
                // A shared cache must never acquire weights from a private repository.
                const auto local = previous / utils::path_from_utf8(file.path);
                if (utils::path_inside(local, previous) &&
                    file_matches(local, file.size, "sha256", file.sha256, ctx.cancel)) {
                    source = local;
                }
            }
            const auto url = source.empty()
                ? ctx.repository.file_url({file.repository, {file.revision, true}, file.file})
                : "file://" + utils::path_to_utf8(source);
            plan.files.push_back({file.path, url, file.size, "sha256", file.sha256, ""});
        }
        return plan;
    }

    void verify(const std::string& snapshot, const utils::CancelToken& cancel) const override {
        const auto dir = utils::path_from_utf8(snapshot);
        const auto verify_file = [&](const auto& file) {
            const auto path = dir / utils::path_from_utf8(file.path);
            if (fs::file_size(path) != file.size) {
                throw models::ArtifactIntegrityError(file.path + " does not match the bundle's lock");
            }
            std::string error;
            bool mismatch = false;
            if (!utils::HttpClient::verify_file_digest(utils::path_to_utf8(path), "sha256",
                                                       file.sha256, error, cancel, &mismatch)) {
                if (!mismatch) throw std::runtime_error(file.path + ": " + error);
                throw models::ArtifactIntegrityError(file.path + " does not match the bundle's lock");
            }
        };
        for (const auto& file : bundle_.locked_files) verify_file(file);
        for (const auto& file : bundle_.origin_files) verify_file(file);
        if (!snapshot_ready(dir, false)) {
            throw std::runtime_error("Incomplete Loom bundle in " + snapshot);
        }
    }

private:
    static models::DownloadFile bundle_download(const models::RegistryPlanContext& ctx,
                                                const RegistryFile& file) {
        const auto url = ctx.repository.file_url({ctx.listing.repo_id, ctx.listing.revision, file.path});
        return {file.path, url, file.size, file.hash_algorithm, file.hash, ""};
    }

    bool for_load_;
    std::optional<FetchPreflight> preflight_;
    loom::BundlePlan bundle_;
};

// The iGPU is listed first so a Strix Halo with an attached dGPU keeps its
// recorded target, while a host whose iGPU is unlisted matches a profiled dGPU.
loom::CandidateList detect_amd_gpus() {
    loom::CandidateList candidates;
    try {
        const auto system_info = create_system_info();
        std::vector<GPUInfo> gpus = {system_info->get_amd_igpu_device()};
        const auto dgpus = system_info->get_amd_dgpu_devices();
        gpus.insert(gpus.end(), dgpus.begin(), dgpus.end());
        for (const auto& gpu : gpus) {
            if (!gpu.available) continue;
            std::string arch;
            try {
                arch = identify_rocm_arch_from_name(gpu.name);
            } catch (const std::exception&) {
            }
            candidates.push_back(
                {std::move(arch), gpu.name, gpu.vram_gb, gpu.amd_hal_identity});
        }
    } catch (...) {
    }
    return candidates;
}

loom::CandidateList require_amd_gpus() {
    loom::CandidateList candidates = detect_amd_gpus();
    if (!candidates.empty()) return candidates;
    throw std::runtime_error("Loom requires an AMD GPU");
}

// gufo's kernels are for gfx1151, so another GPU in the host is no candidate.
loom::CandidateList require_gufo_gpus() {
    loom::CandidateList candidates = require_amd_gpus();
    candidates.erase(std::remove_if(candidates.begin(), candidates.end(),
                                    [](const loom::DeviceCandidate& gpu) { return gpu.arch != "gfx1151"; }),
                     candidates.end());
    if (candidates.empty()) throw std::runtime_error("loom:gufo requires an AMD Strix Halo GPU");
    return candidates;
}

std::mutex& quick_start_refresh_mutex() {
    static std::mutex mutex;
    return mutex;
}

std::set<std::pair<std::string, std::string>>& quick_start_refreshed() {
    static std::set<std::pair<std::string, std::string>> checked;
    return checked;
}

bool quick_start_refresh_checked(const fs::path& dir, const std::string& target) {
    if (dir.empty() || target.empty()) return false;
    std::lock_guard<std::mutex> lock(quick_start_refresh_mutex());
    return quick_start_refreshed().count({utils::path_to_utf8(dir), target}) > 0;
}

void mark_quick_start_refresh_checked(const fs::path& dir, const std::string& target) {
    if (dir.empty() || target.empty()) return;
    std::lock_guard<std::mutex> lock(quick_start_refresh_mutex());
    quick_start_refreshed().insert({utils::path_to_utf8(dir), target});
}

// The server process does not keep its console output, so a failed start is
// re-run once with captured output. Startup failures (device, card) are
// deterministic and happen before loom-serve listens, so the re-run reproduces
// them within seconds; a re-run that keeps serving is cut off by the timeout.
std::string diagnose_startup_failure(const ServerCommand& command) {
    constexpr int kProbeSeconds = 15;
    std::vector<std::string> lines;
    try {
        utils::ProcessManager::run_process_with_output(
            command.program, command.args,
            [&lines](const std::string& line) {
                lines.push_back(line);
                return true;
            },
            "", kProbeSeconds, /*capture_stderr=*/true, command.env);
    } catch (const std::exception& error) {
        LOG(WARNING, "Loom") << "Could not re-run loom-serve to diagnose its startup failure: "
                             << error.what() << std::endl;
        return "";
    }
    return loom::startup_failure_detail(lines);
}

json get_loopback_json(int port, const std::string& path) {
    const auto response = utils::HttpClient::get("http://127.0.0.1:" + std::to_string(port) + path,
                                                 {}, 5, utils::HttpSecurityPolicy::TrustedLoopback);
    if (response.status_code != 200) return json();
    return json::parse(response.body, nullptr, false);
}

bool is_runnable_external_binary(const std::string& path) {
    if (path.empty()) return false;
    std::error_code ec;
    const fs::path resolved = utils::path_from_utf8(path);
    if (!fs::is_regular_file(resolved, ec) || ec) return false;
#ifndef _WIN32
    if (::access(resolved.c_str(), X_OK) != 0) return false;
#endif
    return true;
}

std::string system_loom_version(const std::string& program = loom::spec()->binary) {
    std::string first_line;
    int exit_code = -1;
    try {
        constexpr int kVersionProbeSeconds = 5;
        exit_code = utils::ProcessManager::run_process_with_output(
            program, {"--version"},
            [&first_line](const std::string& line) {
                if (first_line.empty() && line.find_first_not_of(" \t\r\n") != std::string::npos) {
                    first_line = line;
                }
                return true;
            },
            "", kVersionProbeSeconds, /*capture_stderr=*/false);
    } catch (const std::exception&) {
        return "unknown";
    }
    if (exit_code != 0) {
        return "unknown";
    }
    return loom::parse_system_version(first_line);
}

}  // namespace

LoomServer::LoomServer(const std::string& log_level, ModelManager* model_manager,
                       BackendManager* backend_manager)
    : WrappedServer("loom-serve", log_level, model_manager, backend_manager) {}

InstallParams LoomServer::get_install_params(const std::string& backend, const std::string& version) {
    if (backend == "system") {
        return {};
    }
    if (backend != kBackend) {
        throw std::runtime_error("Loom has no '" + backend + "' backend");
    }
    const std::string wheel_version = version.rfind('v', 0) == 0 ? version.substr(1) : version;
    InstallParams params;
    params.repo = "ROCm/hrx-system";
#if defined(_WIN32)
    params.filename = "hrx_loom-" + wheel_version + "-py3-none-win_amd64.whl";
#elif defined(__linux__) && (defined(__x86_64__) || defined(__amd64__))
    params.filename = "hrx_loom-" + wheel_version + "-py3-none-manylinux_2_39_x86_64.whl";
#else
    throw std::runtime_error("Loom is available on Windows and Linux x86-64 only");
#endif
    params.archive_subdir = "hrx_loom-" + wheel_version + ".data/scripts";
    return params;
}

void LoomServer::load(const std::string& model_name, const ModelInfo& model_info,
                      const RecipeOptions& options, bool do_not_upgrade) {
    chat_context_capacity_ = 0;
    set_active_backend("");
    (void)do_not_upgrade;
    const bool explicit_backend = options.has_option("loom_backend");
    const std::string loom_backend = options.get_option("loom_backend").get<std::string>();
    RuntimeConfig::validate_backend_choice("loom", loom_backend);
    LOG(INFO, "Loom") << "Using Loom backend: " << loom_backend << std::endl;

    const std::string checkpoint = model_info.checkpoint();
    const bool in_gufo = loom_backend == kGufoBackend;
    const loom::CandidateList candidates = in_gufo ? require_gufo_gpus() : require_amd_gpus();
    if (in_gufo) backend_manager_->install_backend(loom::descriptor.recipe, kGufoBackend);
    device_type_ = DEVICE_GPU;

    std::string external_hrx_program;
    try {
        external_hrx_program = BackendUtils::find_external_backend_binary("loom", kBackend);
    } catch (const std::exception&) {
        external_hrx_program.clear();
    }
    const bool has_external_hrx_override =
        !explicit_backend && loom_backend == "system" &&
        is_runnable_external_binary(external_hrx_program);

    std::string system_program;
    if (loom_backend == "system") {
        if (explicit_backend) {
            system_program = BackendUtils::get_backend_binary_path(*loom::spec(), loom_backend);
        } else if (!has_external_hrx_override) {
            try {
                system_program = BackendUtils::get_backend_binary_path(*loom::spec(), loom_backend);
            } catch (const std::exception& error) {
                LOG(WARNING, "Loom") << "System loom-serve is unavailable (" << error.what()
                                     << "); falling back to managed loom:hrx backend" << std::endl;
            }
        }
    } else if (loom_backend != kBackend && !in_gufo) {
        throw std::runtime_error("Loom has no '" + loom_backend + "' backend");
    }

    std::optional<std::string> cached_system_version;
    const auto probe_system_version = [&]() -> const std::string& {
        if (!cached_system_version.has_value()) {
            cached_system_version =
                system_program.empty() ? std::string() : system_loom_version(system_program);
        }
        return *cached_system_version;
    };

    std::optional<std::string> cached_external_hrx_version;
    const auto probe_external_hrx_version = [&]() -> const std::string& {
        if (!cached_external_hrx_version.has_value()) {
            cached_external_hrx_version = external_hrx_program.empty()
                ? std::string()
                : system_loom_version(external_hrx_program);
        }
        return *cached_external_hrx_version;
    };

    struct ResolvedRuntime {
        loom::RuntimeChoice choice = loom::RuntimeChoice::ManagedHrx;
        loom::SdkRelease release;
        bool has_release = false;
        std::string system_version;
        std::string runtime_version;
    };

    const auto resolve_runtime = [&](const fs::path& config_path, const json& info_json) {
        const auto read_optional_config = [&]() {
            return !config_path.empty() && fs::exists(config_path) ? read_json_file(config_path)
                                                                   : json();
        };
        ResolvedRuntime resolved;
        if (loom_backend == "system" && explicit_backend) {
            resolved.choice = loom::RuntimeChoice::System;
            resolved.system_version = probe_system_version();
            resolved.runtime_version = resolved.system_version;
            try {
                resolved.release = loom::sdk_release(read_optional_config(), info_json);
                resolved.has_release = true;
            } catch (const std::exception&) {
            }
            return resolved;
        }

        resolved.release = loom::sdk_release(read_optional_config(), info_json);
        resolved.has_release = true;
        if (loom_backend == "system" && !system_program.empty()) {
            resolved.system_version = probe_system_version();
        }
        const loom::RuntimeChoice choice = loom::resolve_runtime_choice(
            loom_backend, explicit_backend, has_external_hrx_override, resolved.system_version,
            resolved.release);
        resolved.choice = (choice == loom::RuntimeChoice::System && !system_program.empty())
            ? loom::RuntimeChoice::System
            : loom::RuntimeChoice::ManagedHrx;
        const bool uses_external_hrx =
            resolved.choice == loom::RuntimeChoice::ManagedHrx && !external_hrx_program.empty();
        resolved.runtime_version = loom::effective_runtime_version(
            resolved.choice, resolved.system_version, uses_external_hrx,
            uses_external_hrx ? probe_external_hrx_version() : std::string(), resolved.release);
        return resolved;
    };

    const utils::CancelToken cancel{load_cancel_flag()};
    const std::string loom_args = options.get_option("loom_args").get<std::string>();
    const auto fetch = [&] {
        require_huggingface(model_manager_->download_source_for(model_info));
        FetchPreflight preflight;
        preflight.candidates = candidates;
        preflight.custom_args = loom_args;
        preflight.runtime_supports_assignment = [&](const fs::path& config_path,
                                                    const json& info_json) {
            return loom::runtime_supports_gpu_assignment(
                resolve_runtime(config_path, info_json).runtime_version);
        };
        BundlePlans plans(/*for_load=*/true, std::move(preflight));
        model_manager_->fetch_for_load(model_info, plans, cancel);
    };
    const bool fetched = !bundle_complete(checkpoint);
    if (fetched) fetch();
    fs::path dir = bundle_dir(checkpoint);
    // A bundle downloaded before its card recorded a Quick start for this GPU:
    // fetch the card's current revision once per cached snapshot; resolve_quick_start()
    // below falls back to default launch settings if it still records none (or offline).
    if (!fetched && !dir.empty()) {
        const json cached = read_info_file(dir);
        const loom::TargetSelection cached_selection = loom::select_bundle_target(candidates, cached);
        if (!cached_selection.target.empty() &&
            !loom::records_quick_start(cached, cached_selection.target) &&
            !quick_start_refresh_checked(dir, cached_selection.target)) {
            LOG(INFO, "Loom") << checkpoint << " records no Quick start for "
                              << cached_selection.target << "; fetching its current card"
                              << std::endl;
            try {
                const fs::path before = dir;
                fetch();
                dir = bundle_dir(checkpoint);
                mark_quick_start_refresh_checked(before, cached_selection.target);
                mark_quick_start_refresh_checked(dir, cached_selection.target);
            } catch (const std::exception& error) {
                if (load_cancelled()) throw;
                LOG(WARNING, "Loom") << "Cannot refresh " << checkpoint << ": " << error.what()
                                     << std::endl;
            }
        }
    }
    if (dir.empty()) throw std::runtime_error("The Loom bundle for " + model_name + " is incomplete");
    const json card = read_json_file(dir / loom::kCardFile);
    const loom::BundlePlan plan = loom::plan_bundle(card, read_json_file(dir / loom::kLockFile));
    for (const auto& file : plan.origin_files) {
        if (!place_origin_file(file, dir, cancel)) {
            throw std::runtime_error(file.path + " is missing from the Loom bundle for " + model_name);
        }
    }
    served_model_id_ = plan.model_id;

    const json info = read_info_file(dir);
    const loom::TargetSelection selection = loom::select_bundle_target(candidates, info);
    if (!selection.rejected.empty()) {
        throw std::runtime_error(model_name + " is not supported on this GPU (" +
                                 selection.rejected + ")");
    }
    if (fetched && !selection.target.empty() &&
        !loom::records_quick_start(info, selection.target)) {
        mark_quick_start_refresh_checked(dir, selection.target);
    }

    if (in_gufo) {
        start_gufo(model_name, utils::path_to_utf8(dir), options);
        return;
    }

    const loom::QuickStart quick_start =
        loom::resolve_quick_start(card, info, selection.target);

    port_ = choose_port();
    ServerCommand command;
    const ResolvedRuntime resolved = resolve_runtime(dir / loom::kConfigFile, info);
    const std::vector<std::string> serve_args = loom::serve_args(
        quick_start, loom::runtime_supports_preload(resolved.runtime_version), loom_args);
    const loom::GpuAssignmentPlan gpu_assignment = loom::resolve_gpu_assignment(
        candidates.size(), selection, loom_args,
        loom::runtime_supports_gpu_assignment(resolved.runtime_version),
        has_external_loom_device_env());
    if (!gpu_assignment.error.empty()) {
        throw std::runtime_error(model_name + ": " + gpu_assignment.error);
    }
    if (resolved.choice == loom::RuntimeChoice::System) {
        if (explicit_backend && resolved.has_release &&
            !loom::system_version_matches_release(resolved.runtime_version, resolved.release)) {
            LOG(WARNING, "Loom")
                << "System loom-serve version (" << resolved.runtime_version
                << ") does not match " << model_name << "'s required Loom SDK ("
                << resolved.release.tag
                << "); continuing because loom:system was explicitly selected" << std::endl;
        }
        command.program = system_program;
        set_active_backend("system");
    } else {
        if (loom_backend == "system" && has_external_hrx_override) {
            LOG(INFO, "Loom") << "Using explicit loom.hrx_bin override instead of auto-selected "
                                 "loom:system backend"
                              << std::endl;
        } else if (loom_backend == "system" && !system_program.empty()) {
            LOG(INFO, "Loom") << "System loom-serve version (" << resolved.system_version
                              << ") does not match " << model_name << "'s required Loom SDK ("
                              << resolved.release.tag
                              << "); falling back to managed loom:hrx backend" << std::endl;
        }
        command.program =
            backend_manager_->ensure_loom_release(resolved.release, load_cancel_flag());
        set_active_backend(kBackend);
    }
    if (!gpu_assignment.assignment.empty()) {
        command.env.push_back({"HAL_AMD_GPU_ASSIGNMENT", gpu_assignment.assignment});
        LOG(INFO, "Loom") << "Binding loom-serve to " << selection.target << " via "
                          << gpu_assignment.assignment << std::endl;
    }
    command.args = loom::build_server_argv(utils::path_to_utf8(dir), port_, quick_start.preset,
                                           serve_args, loom_args, quick_start.device_query);
    // parallel_requests runs a deployment that references the bundle's card
    // (Loom SDK >= 0.2) with that many rows, instead of changing the
    // digest-locked bundle. loom-serve reads it at startup.
    const int parallel_requests = parallel::requested(options.get_option(parallel::kOption));
    struct Deployment {
        fs::path directory;
        ~Deployment() {
            if (!directory.empty()) {
                std::error_code ec;
                fs::remove_all(directory, ec);
            }
        }
    } deployment;
    if (parallel_requests > 1) {
        const json document = parallel::loom_deployment(
            served_model_id_, utils::path_to_utf8(fs::absolute(dir / loom::kCardFile)),
            quick_start.preset, parallel_requests, utils::parse_custom_args(loom_args));
        for (int attempt = 0; attempt < 32 && deployment.directory.empty(); ++attempt) {
            const fs::path candidate =
                fs::temp_directory_path() /
                ("lemonade-loom-" + std::to_string(port_) + "-" +
                 std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + "-" +
                 std::to_string(attempt));
            std::error_code ec;
            if (fs::create_directory(candidate, ec)) deployment.directory = candidate;
        }
        if (deployment.directory.empty()) {
            throw std::runtime_error("Cannot create a Loom deployment directory");
        }
        const fs::path path = deployment.directory / "deployment.json";
        std::ofstream out(path, std::ios::binary);
        out << document.dump(2);
        out.close();
        if (!out) throw std::runtime_error("Cannot write the Loom deployment " + utils::path_to_utf8(path));
        command.args = parallel::loom_deployment_args(command.args, utils::path_to_utf8(path));
    }
    command.port = port_;
    command.ready_endpoint = "/readyz";

    LOG(INFO, "Loom") << "Starting loom-serve for " << model_name << " (" << served_model_id_
                      << ") on port " << port_ << std::endl;
    const bool inherit_output = (log_level_ == "info") || is_debug();
    try {
        start_server(std::make_unique<NativeProcess>(ProcessOutput{inherit_output, false}), command);
    } catch (const std::runtime_error&) {
        if (load_cancelled()) throw;
        const std::string detail = diagnose_startup_failure(command);
        if (detail.empty()) throw;
        throw std::runtime_error("loom-serve failed to start: " + detail);
    }
    // Older bundle releases may omit context_length from the catalog. The
    // selected compiled preset fixes this limit; prefer the deployed value.
    chat_context_capacity_ = loom::preset_limits(card, quick_start.preset).context_capacity;
    wait_for_bundle(model_name);
    parallel_report_ = parallel::loom_report(parallel_requests, chat_context_capacity_).to_json();
}

void LoomServer::start_gufo(const std::string& model_name, const std::string& bundle_dir,
                            const RecipeOptions& options) {
    const std::string loom_args = options.get_option("loom_args");
    const int parallel_requests = parallel::requested(options.get_option(parallel::kOption));
    server_name_ = "gufo";
    served_model_id_ = model_name;
    port_ = choose_port();

    ServerCommand command;
    command.program = "gufo";
    command.args = loom::build_gufo_argv(model_name, bundle_dir, port_, loom_args);
    const auto sessions =
        parallel::gufo_session_args(parallel_requests, utils::parse_custom_args(loom_args));
    command.args.insert(command.args.end(), sessions.begin(), sessions.end());
    command.model_files = {bundle_dir};
    command.port = port_;
    // /health answers as soon as the process is up; /ready waits for the model.
    command.ready_endpoint = "/ready";

    set_active_backend(kGufoBackend);
    start_server(std::make_unique<ContainerProcess>(
                     ProcessOutput{(log_level_ == "info") || is_debug(), true},
                     loom::descriptor.recipe, kGufoBackend, model_name,
                     *loom::descriptor.container_for(kGufoBackend),
                     BackendUtils::get_backend_image(loom::descriptor.recipe, kGufoBackend)),
                 command);

    const json models = read_context_metadata("/v1/models");
    chat_context_capacity_ = chat_context::model_capacity(models, model_name, "context_length");
    const json props = read_context_metadata("/props");
    if (parallel_requests > 0) {
        const std::string problem = parallel::gufo_props_problem(props, parallel_requests);
        if (!problem.empty()) {
            stop_server();
            // The same arguments start the same sessions on every attempt.
            throw ConfigurationException("gufo did not start " + std::to_string(parallel_requests) +
                                         " parallel requests: " + problem);
        }
    }
    parallel_report_ =
        parallel::gufo_report(props, get_launch_command(), chat_context_capacity_).to_json();
    set_reasoning_effort_levels(
        reasoning::from_models(models, model_name).value_or(std::vector<std::string>{}));
}

void LoomServer::wait_for_bundle(const std::string& model_name) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(kBundleTimeoutSeconds);
    while (std::chrono::steady_clock::now() < deadline) {
        if (load_cancelled()) {
            stop_server();
            throw std::runtime_error("Load of " + model_name + " was cancelled");
        }
        if (!is_backend_alive()) {
            stop_server();
            throw std::runtime_error("loom-serve exited while preparing " + model_name);
        }
        const json models = get_loopback_json(port_, "/v1/models");
        const loom::ReadinessState state = loom::parse_readiness(
            models, get_loopback_json(port_, "/v1/status"), served_model_id_);
        if (state.state == loom::Readiness::Ready) {
            const auto deployed = chat_context::model_capacity(models, served_model_id_, "context_length");
            if (deployed > 0) chat_context_capacity_ = deployed;
            set_reasoning_effort_levels(reasoning::from_models(models, served_model_id_)
                                            .value_or(std::vector<std::string>{}));
            LOG(INFO, "Loom") << model_name << " is ready" << std::endl;
            return;
        }
        if (state.state == loom::Readiness::Failed) {
            stop_server();
            throw std::runtime_error("loom-serve could not prepare " + model_name + ": " + state.error);
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
    }
    stop_server();
    throw std::runtime_error("loom-serve did not prepare " + model_name + " in time");
}

json LoomServer::chat_completion(const json& request) {
    return loom::normalize_chat_response(
        forward_request("/v1/chat/completions", loom::prepare_chat_request(request, served_model_id_)),
        request, get_model_name());
}

void LoomServer::forward_streaming_request(const std::string& endpoint,
                                           const std::string& request_body,
                                           httplib::DataSink& sink, bool sse,
                                           long timeout_seconds,
                                           TelemetryCallback telemetry_callback) {
    std::string body = request_body;
    if (endpoint.find("chat/completions") != std::string::npos) {
        const json parsed = json::parse(request_body, nullptr, false);
        if (!parsed.is_discarded()) body = loom::prepare_chat_request(parsed, served_model_id_).dump();
    }
    WrappedServer::forward_streaming_request(endpoint, body, sink, sse, timeout_seconds,
                                             std::move(telemetry_callback));
}

namespace loom {

namespace {

class LoomOps : public BackendOps {
public:
    std::string resolve_checkpoint_path(const ModelInfo& info,
                                        const CheckpointResolveContext& ctx) const override {
        (void)info;
        try {
            return utils::path_to_utf8(bundle_dir(ctx.checkpoint));
        } catch (const std::invalid_argument&) {
            return "";
        }
    }

    bool is_downloaded(const ModelInfo& info, const BackendOpsContext&) const override {
        try {
            return bundle_complete(info.checkpoint());
        } catch (const std::invalid_argument&) {
            return false;
        }
    }

    void download_model(const ModelInfo& info, bool do_not_upgrade,
                        DownloadProgressCallback progress,
                        const BackendOpsContext& ctx) const override {
        if (do_not_upgrade && is_downloaded(info, ctx)) return;
        if (ctx.fetch == nullptr) {
            throw std::runtime_error("No fetch service while resolving the download source for: " +
                                     info.checkpoint());
        }
        require_huggingface(ctx.fetch->download_source_for(info));
        BundlePlans plans(/*for_load=*/false);
        ctx.fetch->fetch_registry_artifacts(info, std::move(progress), ctx.cancel, &plans);
    }

    models::RepoListing latest_listing(const models::FetchableRepository& repository,
                                       const std::string& repo_id) const override {
        return supported_listing(repository, repo_id);
    }

    void remove_self_managed_model(const ModelInfo& info) const override {
        // A bundle read from extra_models_dir is the operator's, as an imported
        // model is, so the delete names it instead of removing it.
        const std::vector<fs::path> caches =
            bundle_caches(bundle_repo_id(info.checkpoint()));
        const fs::path dir = bundle_dir(info.checkpoint());
        if (caches.size() > 1 && !dir.empty() && utils::path_inside_lexically(dir, caches[1])) {
            throw std::runtime_error(
                "Cannot delete the Loom bundle for " + info.checkpoint() +
                ": it is stored in extra_models_dir, whose files are user-managed. Delete " +
                utils::path_to_utf8(dir) + " manually.");
        }
        std::error_code ec;
        fs::remove_all(bundle_cache(info.checkpoint()), ec);
        if (ec) {
            throw std::runtime_error("Failed to remove the Loom bundle for " + info.checkpoint() +
                                     ": " + ec.message());
        }
    }

    bool invalidates_cache_after_download() const override { return true; }

    std::string validate_registration_checkpoint(const std::string& checkpoint) const override {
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

    std::string resolve_version(const std::string& backend,
                                const std::string& file_version) const override {
        if (backend == "system") {
            return system_loom_version();
        }
        return file_version;
    }

    void populate_metadata(ModelInfo& info, const BackendOpsContext&) const override {
        try {
            const fs::path dir = bundle_dir(info.checkpoint());
            std::error_code ec;
            if (dir.empty() || !fs::is_regular_file(dir / kCardFile, ec)) return;
            const json card = read_json_file(dir / kCardFile);
            const json bundle_info = read_info_file(dir);
            const TargetSelection selection = select_bundle_target(detect_amd_gpus(), bundle_info);
            const QuickStart start = resolve_quick_start(card, bundle_info, selection.target);
            const PresetLimits limits = preset_limits(card, start.preset);
            if (limits.context_capacity > 0) {
                info.max_context_window = limits.context_capacity;
            }
            if (limits.max_tokens > 0) {
                info.max_output_tokens = limits.max_tokens;
            }
        } catch (const std::exception& error) {
            LOG(WARNING, "Loom") << "Cannot read the card for " << info.checkpoint() << ": "
                                 << error.what() << std::endl;
        }
    }
};

}  // namespace

std::unique_ptr<WrappedServer> create(const BackendContext& ctx) {
    return make_server<LoomServer>(ctx);
}

const BackendSpec* spec() { return make_spec<LoomServer>(descriptor); }

const BackendOps* ops() { return single_ops<LoomOps>(); }

}  // namespace loom

}  // namespace backends
}  // namespace lemon
