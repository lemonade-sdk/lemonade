#include "lemon/backends/loom/loom_server.h"

#include "lemon/backend_manager.h"
#include "lemon/backends/backend_ops.h"
#include "lemon/backends/backend_utils.h"
#include "lemon/backends/hf_cache_util.h"
#include "lemon/backends/loom/loom.h"
#include "lemon/backends/loom/loom_bundle.h"
#include "lemon/backends/loom/loom_catalog.h"
#include "lemon/error_types.h"
#include "lemon/model_manager.h"
#include "lemon/models/artifact_layout.h"
#include "lemon/models/artifact_ref.h"
#include "lemon/models/artifact_resolver.h"
#include "lemon/models/artifact_transfer.h"
#include "lemon/models/entry_identity.h"
#include "lemon/models/fetchable_repository.h"
#include "lemon/models/registry_id.h"
#include "lemon/models/registry_types.h"
#include "lemon/models/store_builder.h"
#include "lemon/runtime_config.h"
#include "lemon/server_process.h"
#include "lemon/system_info.h"
#include "lemon/utils/http_client.h"
#include "lemon/utils/json_utils.h"
#include "lemon/utils/path_utils.h"
#include "lemon/utils/process_manager.h"
#include "lemon/utils/safe_fs.h"

#include <lemon/utils/aixlog.hpp>

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <stdexcept>
#include <thread>
#include <utility>
#include <vector>

namespace fs = std::filesystem;

namespace lemon {
namespace backends {

namespace {

constexpr const char* kBackend = "hrx";
constexpr long kBundleTimeoutSeconds = 3600;
constexpr long kCatalogRequestSeconds = 20;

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

// The bundle repository's cache under each root, in the order a bundle is read
// from. Downloads and removal stay on the first one.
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
                  const std::string& hash) {
    std::error_code ec;
    if (!fs::is_regular_file(path, ec) || fs::file_size(path, ec) != size || ec) return false;
    std::string error;
    return hash.empty() ||
           utils::HttpClient::verify_file_digest(utils::path_to_utf8(path), algorithm, hash, error);
}

// An origin file in its own repository's cache, where `hf`, loom-fetch and the
// other recipes leave it. The pinned revision and the content-addressed blob name
// their bytes, so size is enough; an active snapshot holds another revision's
// file under the same name, so `verify` hashes that one before it is used.
fs::path cached_origin_copy(const loom::OriginFile& file, bool verify,
                            const fs::path& previous_bundle = {}) {
    struct Candidate {
        fs::path path;
        bool needs_digest;  // Hashed when the caller materializes the file.
    };
    std::vector<Candidate> candidates;
    // Both roots: an origin repository an operator moved to extra_models_dir is a
    // copy to reuse, not weights to download again.
    const std::vector<fs::path> roots = cache_roots();
    for (std::size_t index = 0; index < roots.size(); ++index) {
        const bool managed = index == 0;
        const fs::path cache = repo_cache_in(roots[index], file.repository);
        if (utils::is_safe_path_component(file.revision)) {
            candidates.push_back({cache / "snapshots" / file.revision / utils::path_from_utf8(file.file),
                                  false});
        }
        candidates.push_back({cache / "blobs" / file.sha256, false});
        const fs::path active = hf_cache::active_snapshot_path(cache);
        if (active.empty()) continue;
        // An active snapshot names no bytes: only a placement hashes it, and a
        // moved repository's is not even considered for a listing, which must
        // never digest a weight file tens of gigabytes large.
        if (!managed && !verify) continue;
        candidates.push_back({active / utils::path_from_utf8(file.file), true});
    }
    if (!previous_bundle.empty()) {
        candidates.push_back({previous_bundle / utils::path_from_utf8(file.path), true});
    }

    for (const auto& candidate : candidates) {
        std::error_code ec;
        const fs::path resolved = fs::canonical(candidate.path, ec);
        if (ec) continue;
        const bool hash = verify && candidate.needs_digest;
        if (file_matches(resolved, file.size, "sha256", hash ? file.sha256 : "")) return resolved;
    }
    return {};
}

// loom-serve reads every file relative to the card, so an origin file cached in
// its own repository is linked beside it.
bool place_origin_file(const loom::OriginFile& file, const fs::path& dir,
                       const fs::path& previous_bundle = {}) {
    const fs::path target = dir / utils::path_from_utf8(file.path);
    if (file_matches(target, file.size, "sha256", "")) return true;
    const fs::path source = cached_origin_copy(file, true, previous_bundle);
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

// Link a preset file into the snapshot at its runtime path (see PresetFile).
bool place_bundle_file(const fs::path& source, const fs::path& target, bool symlink = false) {
    std::error_code ec;
    if (!fs::is_regular_file(source, ec)) return false;
    // link(2) does not dereference a symlinked source, and the HF cache keeps
    // files as blob symlinks, so resolve before measuring and linking.
    const fs::path resolved = fs::canonical(source, ec);
    if (ec || !fs::is_regular_file(resolved, ec)) return false;
    const auto size = fs::file_size(resolved, ec);
    if (ec) return false;
    fs::remove(target, ec);
    ec.clear();
    fs::create_directories(target.parent_path(), ec);
    ec.clear();
    if (symlink) fs::create_symlink(resolved, target, ec);
    if (!symlink || ec) {
        ec.clear();
        fs::create_hard_link(resolved, target, ec);
    }
    if (ec) {
        ec.clear();
        fs::copy_file(resolved, target, fs::copy_options::overwrite_existing, ec);
    }
    if (ec) return false;
    ec.clear();
    return fs::is_regular_file(target, ec) && !ec && fs::file_size(target, ec) == size && !ec;
}

fs::path preset_mirror_root(const std::string& checkpoint) {
    const fs::path root = utils::path_from_utf8(utils::get_cache_dir()) / "loom" / "presets" /
                          bundle_cache(checkpoint).filename();
    std::error_code ec;
    const fs::path absolute = fs::absolute(root, ec);
    return ec ? root : absolute;
}

// A second deployment selects a different preset of the same card, whose program
// files materialize at the same runtime paths — so it needs its own directory:
// mirror the bundle's entries, then place the edit preset's files beside them.
//
// Every directory on the way to a preset destination is a real directory here, so
// placement can never write through a symlink into the bundle it mirrors. A link the
// filesystem refuses is retried as a hard link or a copy, so one unlinkable entry
// cannot abort the load.
fs::path materialize_preset_dir(const fs::path& dir, const fs::path& edit_dir, const json& card,
                                const std::string& preset) {
    std::error_code ec;
    fs::remove_all(edit_dir, ec);
    fs::create_directories(edit_dir, ec);
    if (ec) throw std::runtime_error("Cannot create the Loom preset directory: " + ec.message());

    const std::vector<loom::PresetFile> files = loom::preset_files(card, preset);
    std::set<fs::path> real_dirs;
    for (const auto& file : files) {
        for (fs::path parent = utils::path_from_utf8(file.path).parent_path();
             !parent.empty(); parent = parent.parent_path()) {
            real_dirs.insert(parent);
        }
    }

    const auto place = [](const fs::path& source, const fs::path& target) {
        std::error_code place_ec;
        const fs::path resolved = fs::canonical(source, place_ec);
        if (!place_ec) {
            fs::create_symlink(resolved, target, place_ec);
            if (!place_ec) return;
            place_ec.clear();
            fs::create_hard_link(resolved, target, place_ec);
            if (!place_ec) return;
            place_ec.clear();
        }
        fs::copy_file(place_ec ? source : resolved, target, fs::copy_options::overwrite_existing,
                      place_ec);
    };

    std::function<void(const fs::path&, const fs::path&)> mirror;
    mirror = [&](const fs::path& source, const fs::path& relative) {
        std::error_code iter_ec;
        for (fs::directory_iterator it(source, iter_ec), end; !iter_ec && it != end;
             it.increment(iter_ec)) {
            const fs::path child = relative / it->path().filename();
            const fs::path target = edit_dir / child;
            std::error_code entry_ec;
            if (!fs::is_directory(it->symlink_status(entry_ec)) || entry_ec ||
                real_dirs.count(child) == 0) {
                place(it->path(), target);
                continue;
            }
            std::error_code make_ec;
            fs::create_directories(target, make_ec);
            if (!make_ec) mirror(it->path(), child);
        }
    };
    mirror(dir, fs::path());

    for (const auto& file : files) {
        if (!place_bundle_file(edit_dir / utils::path_from_utf8(file.origin),
                               edit_dir / utils::path_from_utf8(file.path), true)) {
            throw std::runtime_error(file.origin + " is missing from the Loom bundle for preset " +
                                     preset);
        }
    }
    return edit_dir;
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
    if (!active.empty() && snapshot_ready(active, may_materialize)) return active;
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
        if (snapshot_ready(snapshot.second, may_materialize)) return snapshot.second;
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

// The download re-hashes a file it finds in place, but takes one the listing
// gives no hash for as complete whatever its size.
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

bool listing_card_supported(const models::FetchableRepository& repository,
                            const models::RepoListing& listing,
                            bool missing_is_unsupported = false) {
    const auto response = utils::HttpClient::get(
        repository.file_url({listing.repo_id, listing.revision, loom::kCardFile}),
        repository.auth_headers());
    if (response.status_code == 404 && missing_is_unsupported) return false;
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
            if (listing_card_supported(repository, listing, true)) {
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

// Pulls a bundle repository into its Hugging Face snapshot, with the origin
// files its lock pins beside the card, reusing any copy the cache already holds.
class BundleFetcher {
public:
    // A non-empty `target` refuses a bundle that does not support it before its
    // weights download.
    BundleFetcher(std::unique_ptr<models::FetchableRepository> repository,
                  DownloadProgressCallback progress, utils::CancelToken cancel,
                  std::string target = "")
        : repository_(std::move(repository)), repo_id_(repository_->ref().repo_id),
          progress_(std::move(progress)), cancel_(std::move(cancel)),
          target_(std::move(target)) {}

    void run() {
        const models::RepoListing listing = supported_listing(*repository_, repo_id_);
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

        std::vector<RegistryFile> bundle_files;
        for (const auto& file : listing.files) {
            if (file.directory || file.path == ".gitattributes") continue;
            if (!loom::is_contained_relative_path(file.path)) {
                throw std::runtime_error("Loom bundle file escapes its folder: " + file.path);
            }
            bundle_files.push_back(file);
        }

        models::DownloadPlan card_plan{utils::path_to_utf8(dir_), {}};
        for (const char* name : {loom::kCardFile, loom::kLockFile}) {
            const auto it = std::find_if(bundle_files.begin(), bundle_files.end(),
                                         [&](const RegistryFile& file) { return file.path == name; });
            if (it == bundle_files.end()) {
                throw std::runtime_error(repo_id_ + " is not a Loom bundle: it has no " + name);
            }
            card_plan.files.push_back(bundle_download(*it, listing.revision));
        }
        const auto info_file =
            std::find_if(bundle_files.begin(), bundle_files.end(),
                         [](const RegistryFile& file) { return file.path == loom::kInfoFile; });
        if (!target_.empty() && info_file != bundle_files.end()) {
            card_plan.files.push_back(bundle_download(*info_file, listing.revision));
        }
        execute(card_plan, nullptr);
        if (!target_.empty() && info_file != bundle_files.end() &&
            !loom::bundle_supports_target(read_json_file(dir_ / loom::kInfoFile), target_)) {
            throw std::runtime_error(repo_id_ + " is not supported on this GPU (" + target_ + ")");
        }
        const loom::BundlePlan bundle =
            loom::plan_bundle(read_json_file(dir_ / loom::kCardFile),
                              read_json_file(dir_ / loom::kLockFile));

        models::DownloadPlan plan{utils::path_to_utf8(dir_), {}};
        for (const auto& file : bundle_files) plan.files.push_back(bundle_download(file, listing.revision));
        const fs::path previous = hf_cache::active_snapshot_path(repo_cache(repo_id_));
        for (const auto& file : bundle.origin_files) plan.files.push_back(origin_download(file, previous));
        execute(plan, progress_);
        for (const auto& file : bundle.locked_files) {
            if (!file_matches(dir_ / utils::path_from_utf8(file.path), file.size, "sha256",
                              file.sha256)) {
                throw std::runtime_error(file.path + " does not match the bundle's lock");
            }
        }

        models::hf_hub_layout().activate(placement);

        if (progress_) {
            DownloadProgress done;
            done.complete = true;
            done.percent = 100;
            (void)progress_(done);
        }
    }

private:
    models::DownloadFile bundle_download(const RegistryFile& file, const models::Revision& revision) {
        drop_if_resized(dir_ / utils::path_from_utf8(file.path), file.size);
        return {file.path, repository_->file_url({repo_id_, revision, file.path}), file.size,
                file.hash_algorithm, file.hash, ""};
    }

    models::DownloadFile origin_download(const loom::OriginFile& file, const fs::path& previous) {
        drop_if_resized(dir_ / utils::path_from_utf8(file.path), file.size);
        (void)place_origin_file(file, dir_, previous);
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

// The iGPU is checked first so a Strix Halo with an attached dGPU keeps the
// target it had before the R9700 was supported.
std::string detect_supported_gpu(std::vector<std::string>* found = nullptr) {
    try {
        const auto system_info = create_system_info();
        std::vector<GPUInfo> gpus = {system_info->get_amd_igpu_device()};
        const auto dgpus = system_info->get_amd_dgpu_devices();
        gpus.insert(gpus.end(), dgpus.begin(), dgpus.end());
        for (const auto& gpu : gpus) {
            if (!gpu.available) continue;
            const std::string arch = identify_rocm_arch_from_name(gpu.name);
            const std::string target = loom::device_target(arch, gpu.name, gpu.vram_gb);
            if (!target.empty()) return target;
            if (found != nullptr && !arch.empty()) found->push_back(arch);
        }
    } catch (...) {
    }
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
            "", kProbeSeconds);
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

loom::BundleCatalog& bundle_catalog() {
    static std::mutex mutex;
    static std::map<std::string, std::unique_ptr<loom::BundleCatalog>> catalogs;
    const fs::path file = utils::path_from_utf8(utils::get_cache_dir()) / "loom" / "bundle-catalog.json";
    std::lock_guard<std::mutex> lock(mutex);
    auto& slot = catalogs[utils::path_to_utf8(file)];
    if (!slot) slot = std::make_unique<loom::BundleCatalog>(file);
    return *slot;
}

loom::CatalogTransport catalog_transport(models::ArtifactFetchService& fetch) {
    const std::shared_ptr<models::FetchableRepository> repository = fetch.repository_for(
        bundle_ref(std::string(loom::kBundleOrganization) + "/catalog",
                   models::huggingface_descriptor().id));
    std::string endpoint = utils::get_environment_variable_utf8("HF_ENDPOINT");
    if (endpoint.empty()) endpoint = models::huggingface_descriptor().endpoint_default;
    while (!endpoint.empty() && endpoint.back() == '/') endpoint.pop_back();
    const auto headers = repository->auth_headers();

    loom::CatalogTransport transport;
    transport.list_url = loom::organization_list_url(endpoint, loom::kBundleOrganization);
    transport.get = [headers](const std::string& url, std::atomic<bool>* stop) {
        loom::TextResponse out;
        try {
            const auto response = utils::HttpClient::get(
                url, headers, kCatalogRequestSeconds, utils::HttpSecurityPolicy::ExternalHttpsOnly,
                static_cast<size_t>(loom::kMaxMetadataBytes), utils::RequestCancelToken{stop});
            out.status = response.status_code;
            out.body = response.body;
            out.headers = response.headers;
        } catch (const std::exception&) {
        }
        return out;
    };
    transport.file_url = [repository](const std::string& repo_id, const std::string& revision,
                                      const std::string& path) {
        return repository->file_url({repo_id, models::Revision{revision, true}, path});
    };
    transport.refs_url = [endpoint](const std::string& repo_id) {
        return huggingface_repository_api_url(endpoint, repo_id, "") + "/refs";
    };
    return transport;
}

std::string catalog_model_name(const loom::ListedBundle& bundle, const std::set<std::string>& taken) {
    if (taken.count(bundle.name) == 0) return bundle.name;
    std::string name = bundle.repo_id.substr(bundle.repo_id.find('/') + 1);
    static const std::string kSuffix = "-loom";
    if (name.size() > kSuffix.size() &&
        name.compare(name.size() - kSuffix.size(), kSuffix.size(), kSuffix) == 0) {
        name.resize(name.size() - kSuffix.size());
    }
    const std::string fallback = name + "-Loom";
    std::string candidate = fallback;
    for (std::size_t suffix = 2; taken.count(candidate) > 0; ++suffix) {
        candidate = fallback + "-" + std::to_string(suffix);
    }
    return candidate;
}

}  // namespace

LoomServer::LoomServer(const std::string& log_level, ModelManager* model_manager,
                       BackendManager* backend_manager)
    : WrappedServer("loom-serve", log_level, model_manager, backend_manager) {}

InstallParams LoomServer::get_install_params(const std::string& backend, const std::string& version) {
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
    (void)do_not_upgrade;
    const std::string target = require_supported_gpu();
    device_type_ = DEVICE_GPU;

    const std::string checkpoint = model_info.checkpoint();
    const auto fetch = [&] {
        const models::ArtifactRef ref =
            bundle_ref(checkpoint, model_manager_->download_source_for(model_info));
        BundleFetcher(model_manager_->resolver().repository_for(ref, {}), nullptr, {}, target).run();
    };
    if (!bundle_complete(checkpoint)) fetch();
    fs::path dir = bundle_dir(checkpoint);
    // A bundle downloaded before its card recorded a Quick start for this GPU:
    // fetch the card's current revision once; quick_start() below refuses it if
    // that still records none, or if the fetch fails (offline).
    const bool image_row = model_info.type == ModelType::IMAGE;
    if (!dir.empty()) {
        const json cached = read_info_file(dir);
        const json cached_card = read_json_file(dir / loom::kCardFile);
        if (loom::bundle_supports_target(cached, target) &&
            !loom::can_launch_on(cached, cached_card, loom::launch_mode(cached_card, image_row),
                                 target)) {
            LOG(INFO, "Loom") << checkpoint << " records no Quick start for " << target
                              << "; fetching its current card" << std::endl;
            try {
                fetch();
                dir = bundle_dir(checkpoint);
            } catch (const std::exception& error) {
                LOG(WARNING, "Loom") << "Cannot refresh " << checkpoint << ": " << error.what()
                                     << std::endl;
            }
        }
    }
    if (dir.empty()) throw std::runtime_error("The Loom bundle for " + model_name + " is incomplete");
    const json card = read_json_file(dir / loom::kCardFile);
    const loom::BundlePlan plan = loom::plan_bundle(card, read_json_file(dir / loom::kLockFile));
    for (const auto& file : plan.origin_files) {
        if (!place_origin_file(file, dir)) {
            throw std::runtime_error(file.path + " is missing from the Loom bundle for " + model_name);
        }
    }
    served_model_id_ = plan.model_id;

    const json info = read_info_file(dir);
    if (!loom::bundle_supports_target(info, target)) {
        throw std::runtime_error(model_name + " is not supported on this GPU (" + target + ")");
    }

    constexpr bool kPreload = true;
    const std::string loom_args = options.get_option("loom_args").get<std::string>();
    const loom::BundleMode mode = loom::launch_mode(card, image_row);
    const loom::QuickStart quick_start = loom::resolve_quick_start(info, card, mode, target);
    const fs::path serve_dir = loom::stage_preset(checkpoint, dir, card, quick_start.preset, false);
    fixed_image_size_ = loom::preset_image_size(card, quick_start.preset);
    std::vector<std::string> serve_args = loom::serve_args(quick_start, kPreload, loom_args);

    edit_preset_.clear();
    if (mode == loom::BundleMode::Image) {
        const auto preset = loom::edit_preset_for_target(card, target);
        if (const auto geometry = loom::edit_preset_geometry(card, preset)) {
            edit_preset_ = preset;
            edit_image_size_ =
                std::to_string(geometry->width) + "x" + std::to_string(geometry->height);
            edit_reference_width_ = geometry->reference_width;
            edit_reference_height_ = geometry->reference_height;
            edit_reference_bicubic_ = geometry->bicubic_reference;
            const std::int64_t body_bytes =
                static_cast<std::int64_t>(edit_reference_width_) * edit_reference_height_ * 6 +
                8LL * 1024 * 1024;
            serve_args.push_back("--request_body_bytes=" + std::to_string(body_bytes));
        }
    }

    port_ = choose_port();
    ServerCommand command;
    const fs::path config = dir / loom::kConfigFile;
    const auto release = loom::sdk_release(fs::exists(config) ? read_json_file(config) : json(), info);
    command.program = backend_manager_->ensure_loom_release(release, load_cancel_flag());
    command.args =
        loom::build_server_argv(utils::path_to_utf8(serve_dir), port_, quick_start.preset,
                                serve_args, loom_args, quick_start.device_query);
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
    wait_for_bundle(model_name);
    if (!edit_preset_.empty()) {
        edit_model_name_ = served_model_id_ + "-edit";
        try {
            const fs::path edit_dir = loom::stage_preset(checkpoint, dir, card, edit_preset_, true);
            register_edit_deployment(edit_dir);
            wait_for_model("edit deployment of " + model_name, edit_model_name_);
        } catch (...) {
            stop_server();
            throw;
        }
    }
}

void LoomServer::register_edit_deployment(const fs::path& edit_dir) {
    const json body =
        loom::edit_registration(edit_model_name_, utils::path_to_utf8(edit_dir), edit_preset_);
    const auto response = utils::HttpClient::post(
        "http://127.0.0.1:" + std::to_string(port_) + "/v1/models/register", body.dump(),
        {{"Content-Type", "application/json"}}, 30, utils::HttpSecurityPolicy::TrustedLoopback);
    if (response.status_code != 200 && response.status_code != 202) {
        throw std::runtime_error("loom-serve rejected the edit deployment: " + response.body);
    }
    LOG(INFO, "Loom") << "Registered edit deployment " << edit_model_name_ << " (preset "
                      << edit_preset_ << ")" << std::endl;
}

void LoomServer::wait_for_bundle(const std::string& model_name) {
    wait_for_model(model_name, served_model_id_);
}

void LoomServer::wait_for_model(const std::string& label, const std::string& model_id) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(kBundleTimeoutSeconds);
    while (std::chrono::steady_clock::now() < deadline) {
        if (load_cancelled()) {
            stop_server();
            throw std::runtime_error("Load of " + label + " was cancelled");
        }
        if (!is_backend_alive()) {
            stop_server();
            throw std::runtime_error("loom-serve exited while preparing " + label);
        }
        const loom::ReadinessState state = loom::parse_readiness(
            get_loopback_json(port_, "/v1/models"), get_loopback_json(port_, "/v1/status"),
            model_id);
        if (state.state == loom::Readiness::Ready) {
            LOG(INFO, "Loom") << label << " is ready" << std::endl;
            return;
        }
        if (state.state == loom::Readiness::Failed) {
            stop_server();
            throw std::runtime_error("loom-serve could not prepare " + label + ": " + state.error);
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
    }
    stop_server();
    throw std::runtime_error("loom-serve did not prepare " + label + " in time");
}

json LoomServer::chat_completion(const json& request) {
    if (get_model_type() == ModelType::IMAGE) {
        return ErrorResponse::from_exception(
            UnsupportedOperationException("Chat completion", "loom (image generation model)"));
    }
    return loom::normalize_chat_response(
        forward_request("/v1/chat/completions", loom::prepare_chat_request(request, served_model_id_)),
        request, get_model_name());
}

json LoomServer::image_generations(const json& request) {
    // loom-serve rejects any size other than the one the preset was built with,
    // so answer a conflicting one here with the size it does accept.
    if (!fixed_image_size_.empty()) {
        std::string requested;
        const auto size = request.find("size");
        if (size != request.end() && size->is_string()) {
            requested = size->get<std::string>();
        } else if (request.contains("width") && request.contains("height") &&
                   request["width"].is_number_integer() && request["height"].is_number_integer()) {
            requested = std::to_string(request["width"].get<int>()) + "x" +
                        std::to_string(request["height"].get<int>());
        }
        if (!requested.empty() && requested != fixed_image_size_) {
            return ErrorResponse::from_exception(InvalidRequestException(
                "model '" + get_model_name() + "' is served with the fixed preset image size " +
                fixed_image_size_ + "; omit 'size' or send \"" + fixed_image_size_ + "\""));
        }
    }
    int count;
    try {
        count = loom::validate_image_batch(request);
    } catch (const InvalidRequestException& error) {
        return ErrorResponse::from_exception(error);
    }
    std::vector<json> responses;
    for (int index = 0; index < count; ++index) {
        responses.push_back(forward_request(
            "/v1/images/generations", loom::prepare_image_request(request, served_model_id_, index),
            utils::HttpClient::kNoTimeout));
        if (responses.back().contains("error")) break;
    }
    return loom::merge_image_responses(responses);
}

json LoomServer::image_edits(const json& request) {
    if (edit_preset_.empty()) {
        return ErrorResponse::from_exception(UnsupportedOperationException(
            "Image editing", "loom (this bundle has no edit preset for this GPU)"));
    }
    // The edit deployment runs the same fixed-shape program, so it accepts only
    // the preset's size.
    if (!edit_image_size_.empty()) {
        std::string requested;
        const auto size = request.find("size");
        if (size != request.end() && size->is_string()) {
            requested = size->get<std::string>();
        } else if (request.contains("width") && request.contains("height") &&
                   request["width"].is_number_integer() && request["height"].is_number_integer()) {
            requested = std::to_string(request["width"].get<int>()) + "x" +
                        std::to_string(request["height"].get<int>());
        }
        if (!requested.empty() && requested != edit_image_size_) {
            return ErrorResponse::from_exception(InvalidRequestException(
                "model '" + get_model_name() + "' edits at the fixed preset image size " +
                edit_image_size_ + "; omit 'size' or send \"" + edit_image_size_ + "\""));
        }
    }
    // A mask would have no effect on a preset that rewrites the whole reference, so
    // answering success for one would misreport what was rendered.
    if (request.contains("mask_data") && !request["mask_data"].is_null()) {
        return ErrorResponse::from_exception(
            InvalidRequestException("Loom image editing does not apply a mask"));
    }
    // Collections hand a single encoded image over as `image_data`; the HTTP route
    // sends the uploaded files as `image_files`.
    std::string encoded_image;
    const auto images = request.find("image_files");
    if (images != request.end() && images->is_array() && !images->empty()) {
        if (images->size() > 1) {
            return ErrorResponse::from_exception(
                InvalidRequestException("Loom image editing takes a single reference image"));
        }
        const auto data = images->front().is_object() ? images->front().find("data")
                                                      : images->front().end();
        if (data == images->front().end() || !data->is_string()) {
            return ErrorResponse::from_exception(
                InvalidRequestException("Image editing requires a reference image ('image')"));
        }
        encoded_image = data->get<std::string>();
    } else if (request.contains("image_data") && request["image_data"].is_string()) {
        encoded_image = request["image_data"].get<std::string>();
    } else {
        return ErrorResponse::from_exception(
            InvalidRequestException("Image editing requires a reference image ('image')"));
    }
    const std::string prompt = request.value("prompt", "");
    if (prompt.empty()) {
        return ErrorResponse::from_exception(
            InvalidRequestException("Image editing requires a 'prompt' instruction"));
    }
    std::string reference;
    try {
        reference = utils::JsonUtils::base64_decode(encoded_image);
    } catch (const std::exception&) {
        return ErrorResponse::from_exception(
            InvalidRequestException("The reference image is not valid base64"));
    }
    std::string wire_prompt;
    try {
        wire_prompt = loom::pack_edit_prompt(
            reference, edit_reference_width_, edit_reference_height_, prompt, edit_reference_bicubic_);
    } catch (const std::exception& error) {
        return ErrorResponse::from_exception(InvalidRequestException(error.what()));
    }
    int count;
    try {
        count = loom::validate_image_batch(request);
    } catch (const InvalidRequestException& error) {
        return ErrorResponse::from_exception(error);
    }
    std::vector<json> responses;
    for (int index = 0; index < count; ++index) {
        // The edit protocol rides the generations endpoint of the edit deployment:
        // the prompt is the hex-packed reference image followed by the instruction.
        json body = loom::prepare_image_request(request, edit_model_name_, index);
        body["prompt"] = wire_prompt;
        body["size"] = edit_image_size_;
        responses.push_back(
            forward_request("/v1/images/generations", body, utils::HttpClient::kNoTimeout));
        if (responses.back().contains("error")) break;
    }
    return loom::merge_image_responses(responses);
}

json LoomServer::image_variations(const json&) {
    return ErrorResponse::from_exception(UnsupportedOperationException("Image variations", "loom"));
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

fs::path stage_preset(const std::string& checkpoint, const fs::path& bundle, const json& card,
                      const std::string& preset, bool separate) {
    const std::vector<PresetFile> files = preset_files(card, preset);
    if (!separate && utils::path_inside_lexically(bundle, bundle_cache(checkpoint)) &&
        !preset_overwrites_bundle(card, read_json_file(bundle / kLockFile), preset)) {
        for (const auto& file : files) {
            if (!place_bundle_file(bundle / utils::path_from_utf8(file.origin),
                                   bundle / utils::path_from_utf8(file.path))) {
                throw std::runtime_error(file.origin + " is missing from the Loom bundle for " +
                                         checkpoint);
            }
        }
        return bundle;
    }
    if (!separate && files.empty()) return bundle;
    const std::string name = utils::path_to_utf8(bundle.filename()) + (separate ? "-edit" : "");
    const fs::path mirror = preset_mirror_root(checkpoint) / utils::path_from_utf8(name);
    return materialize_preset_dir(bundle, mirror, card, preset);
}

namespace {

bool discovery_supported(const RuntimeConfig* config) {
    return (config != nullptr && config->disable_model_filtering()) ||
           SystemInfo::check_recipe_supported(descriptor.recipe).empty();
}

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
        const models::ArtifactRef ref =
            bundle_ref(info.checkpoint(), ctx.fetch->download_source_for(info));
        BundleFetcher(ctx.fetch->repository_for(ref), std::move(progress), ctx.cancel).run();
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
        fs::remove_all(preset_mirror_root(info.checkpoint()), ec);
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

    void poll_discovery(const BackendOpsContext& ctx) const override {
        const auto* config = RuntimeConfig::global();
        if (ctx.fetch == nullptr || (config != nullptr && config->offline())) return;

        try {
            auto& catalog = bundle_catalog();
            if (catalog.refresh_due() && discovery_supported(config)) {
                catalog.poll(catalog_transport(*ctx.fetch), ctx.request_rebuild);
            }
        } catch (const std::exception& error) {
            LOG(WARNING, "Loom") << "Cannot list the " << kBundleOrganization
                                 << " bundles: " << error.what() << std::endl;
        }
    }

    std::vector<ModelInfo> discover_models(const BackendOpsContext& ctx) const override {
        const auto* config = RuntimeConfig::global();
        if (!discovery_supported(config)) return {};

        const bool unfiltered = config != nullptr && config->disable_model_filtering();
        const bool offline = config != nullptr && config->offline();
        const auto bundles = bundle_catalog().cached();
        if (bundles.empty()) return {};
        const std::string target = unfiltered ? "" : detect_supported_gpu();
        const bool keep_unverified = offline && !target.empty();
        std::set<std::string> claimed_checkpoints;
        std::set<std::string> taken;
        if (ctx.claimed_models != nullptr) {
            for (const auto& [cache_key, claimed] : *ctx.claimed_models) {
                taken.insert(cache_key);
                if (claimed.recipe == descriptor.recipe) claimed_checkpoints.insert(claimed.checkpoint());
            }
            const auto host = models::filter_for_host(*ctx.claimed_models);
            for (const auto& [cache_key, claimed] : host.visible) {
                taken.insert(models::entry_identity(cache_key, claimed).bare);
            }
        }

        std::vector<ModelInfo> models;
        for (const auto& bundle : bundles) {
            const bool cached_offline = keep_unverified && bundle.targets_unverified;
            if ((!unfiltered && !cached_offline && !listed_bundle_runs_on(bundle, target)) ||
                claimed_checkpoints.count(bundle.repo_id) > 0) {
                continue;
            }
            ModelInfo info;
            info.model_name = catalog_model_name(bundle, taken);
            taken.insert(info.model_name);
            info.checkpoints["main"] = bundle.repo_id;
            info.registry_source = models::huggingface_descriptor().id.str();
            info.recipe = descriptor.recipe;
            info.suggested = true;
            info.labels = bundle.labels;
            fs::path dir;
            try {
                dir = bundle_dir(bundle.repo_id);
            } catch (const std::invalid_argument&) {
                continue;
            }
            info.downloaded = !dir.empty();
            if (info.downloaded) info.resolved_paths["main"] = utils::path_to_utf8(dir);
            const std::set<std::string> wanted =
                unfiltered ? bundle.targets : std::set<std::string>{target};
            std::set<std::string> editable;
            if (!info.downloaded) {
                std::set_intersection(bundle.edit_targets.begin(), bundle.edit_targets.end(),
                                      wanted.begin(), wanted.end(),
                                      std::inserter(editable, editable.begin()));
            } else if (bundle.mode == BundleMode::Image) {
                try {
                    editable = edit_targets(read_json_file(dir / kCardFile), wanted);
                } catch (const std::exception&) {
                }
            }
            if (!editable.empty()) add_label_once(info.labels, "edit");
            info.size = bundle.size_gb;
            info.type = get_model_type_from_labels(info.labels);
            info.device = descriptor.default_device;
            models.push_back(std::move(info));
        }
        return models;
    }

    void quiesce_discovery() const override { bundle_catalog().quiesce(); }

    void populate_metadata(ModelInfo& info, const BackendOpsContext&) const override {
        try {
            const fs::path dir = bundle_dir(info.checkpoint());
            std::error_code ec;
            if (dir.empty() || !fs::is_regular_file(dir / kCardFile, ec)) return;
            const json card = read_json_file(dir / kCardFile);
            const QuickStart start =
                resolve_quick_start(read_info_file(dir), card,
                                    launch_mode(card, info.type == ModelType::IMAGE),
                                    detect_supported_gpu());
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
