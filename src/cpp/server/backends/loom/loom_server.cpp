#include "lemon/backends/loom/loom_server.h"

#include "lemon/backend_manager.h"
#include "lemon/backends/backend_ops.h"
#include "lemon/backends/backend_utils.h"
#include "lemon/backends/hf_cache_util.h"
#include "lemon/backends/loom/loom.h"
#include "lemon/backends/loom/loom_bundle.h"
#include "lemon/chat_context.h"
#include "lemon/error_types.h"
#include "lemon/gguf_reader.h"
#include "lemon/model_manager.h"
#include "lemon/models/artifact_ref.h"
#include "lemon/models/artifact_resolver.h"
#include "lemon/models/artifact_transfer.h"
#include "lemon/models/fetchable_repository.h"
#include "lemon/models/registry_id.h"
#include "lemon/models/registry_types.h"
#include "lemon/parallel_requests.h"
#include "lemon/reasoning_efforts.h"
#include "lemon/runtime_config.h"
#include "lemon/server_process.h"
#include "lemon/system_info.h"
#include "lemon/utils/custom_args.h"
#include "lemon/utils/http_client.h"
#include "lemon/utils/path_utils.h"
#include "lemon/utils/process_manager.h"
#include "lemon/utils/safe_fs.h"

#include <lemon/utils/aixlog.hpp>

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <memory>
#include <stdexcept>
#include <thread>
#include <utility>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#else
#include <cerrno>
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>
#endif

namespace fs = std::filesystem;

namespace lemon {
namespace backends {

namespace {

constexpr const char* kBackend = "hrx";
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

std::string bundle_repo_id(const std::string& checkpoint) {
    const std::string repo_id = models::repo_id_from_checkpoint(checkpoint);
    loom::validate_repo_id(repo_id);
    return repo_id;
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

// An origin file in its own repository's cache, where `hf`, loom-fetch and the
// other recipes leave it. The pinned revision and the content-addressed blob name
// their bytes, so size is enough; an active snapshot holds another revision's
// file under the same name, so `verify` hashes that one before it is used.
fs::path cached_origin_copy(const loom::OriginFile& file, bool verify) {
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
bool link_or_copy(const fs::path& source, const fs::path& target) {
    fs::remove(target);
    fs::create_directories(target.parent_path());
    std::error_code ec;
    fs::create_hard_link(source, target, ec);
    if (ec && !fs::copy_file(source, target, ec)) return false;
    LOG(INFO, "Loom") << "Reusing " << utils::path_to_utf8(source) << std::endl;
    return true;
}

bool place_origin_file(const loom::OriginFile& file, const fs::path& dir) {
    const auto target = dir / utils::path_from_utf8(file.path);
    if (file_matches(target, file.size, "sha256", "")) return true;
    const auto source = cached_origin_copy(file, true);
    return !source.empty() && link_or_copy(source, target);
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

fs::path update_dir(const fs::path& cache) {
    return cache / ".lemonade-loom-update";
}

fs::path pending_ref(const fs::path& cache, const fs::path& snapshot) {
    return update_dir(cache) / "pending" / snapshot.filename();
}

// refs/main's snapshot when it is ready, else the newest ready one: `hf` points
// refs/main at whatever revision it last resolved, a card-only fetch included.
fs::path ready_snapshot(const fs::path& cache, bool may_materialize) {
    const auto ready = [&](const fs::path& dir) {
        std::error_code ec;
        return !fs::exists(pending_ref(cache, dir), ec) && !ec && snapshot_ready(dir, may_materialize);
    };
    const fs::path active = hf_cache::active_snapshot_path(cache);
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

struct BundleLocation {
    fs::path cache;
    fs::path snapshot;
    bool managed;
};

BundleLocation locate_bundle(const std::string& checkpoint) {
    const auto repo_id = bundle_repo_id(checkpoint);
    const auto roots = cache_roots();
    for (const auto& root : roots) {
        const auto cache = repo_cache_in(root, repo_id);
        const bool managed = root == roots.front();
        const auto snapshot = ready_snapshot(cache, managed);
        if (!snapshot.empty()) return {cache, snapshot, managed};
    }
    return {repo_cache_in(roots.front(), repo_id), {}, true};
}

fs::path bundle_dir(const std::string& checkpoint) {
    return locate_bundle(checkpoint).snapshot;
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
                            const models::RepoListing& listing) {
    const auto url = repository.file_url({listing.repo_id, listing.revision, loom::kCardFile});
    if (models::LocalCopyFileTransfer().handles(url)) {
        return loom::supports_card(read_json_file(utils::path_from_utf8(models::path_from_file_url(url))));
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

// Keep the lock file in place. Unlinking it could let two writers lock different
// inodes. The OS releases ownership even when lemond exits without cleanup.
class StageLock {
public:
    explicit StageLock(const fs::path& dir) {
        const auto lock = dir / "lock";
        fs::create_directory(dir);
        if (!fs::is_empty(dir) && !fs::is_regular_file(fs::symlink_status(lock))) {
            throw ConfigurationException("Unrecognized Loom staging directory: " + utils::path_to_utf8(dir));
        }
#ifdef _WIN32
        handle_ = CreateFileW(lock.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_ALWAYS,
                              FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
        if (handle_ != INVALID_HANDLE_VALUE) return;
        const bool busy = GetLastError() == ERROR_SHARING_VIOLATION;
#else
        fd_ = ::open(lock.c_str(), O_CREAT | O_RDWR | O_CLOEXEC | O_NOFOLLOW, 0666);
        if (fd_ >= 0 && ::flock(fd_, LOCK_EX | LOCK_NB) == 0) return;
        const bool busy = fd_ >= 0 && errno == EWOULDBLOCK;
        if (fd_ >= 0) ::close(fd_);
#endif
        throw ConfigurationException(std::string(busy ? "Loom update already in progress: "
                                                      : "Cannot lock Loom update directory: ") +
                                     utils::path_to_utf8(dir));
    }

    StageLock(const StageLock&) = delete;
    StageLock& operator=(const StageLock&) = delete;

    ~StageLock() {
#ifdef _WIN32
        CloseHandle(handle_);
#else
        ::close(fd_);
#endif
    }

private:
#ifdef _WIN32
    HANDLE handle_;
#else
    int fd_;
#endif
};

// Keep only private partials from this revision. A finished file may be a
// hard link to an installed weight, or metadata with no published digest.
void prepare_download(const fs::path& work, const fs::path& staged) {
    if (!fs::is_directory(fs::symlink_status(work))) fs::remove(work);
    fs::create_directory(work);
    for (const auto& entry : fs::directory_iterator(work)) {
        if (entry.path() != staged || !fs::is_directory(entry.symlink_status())) {
            fs::remove_all(entry.path());
        }
    }
    fs::create_directory(staged);
    for (const auto& entry : fs::recursive_directory_iterator(staged)) {
        if (!fs::is_directory(entry.symlink_status()) &&
            !models::ArtifactTransfer::is_resumable_partial(entry)) {
            fs::remove(entry.path());
        }
    }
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

    void run() try {
        const auto location = locate_bundle(repo_id_);
        const auto listing = supported_listing(*repository_, repo_id_);
        const auto& revision =
            listing.revision.id.empty() ? listing.download_revision : listing.revision.id;
        if (!utils::is_safe_path_component(revision)) {
            throw std::runtime_error("Invalid Loom revision: " + revision);
        }

        const auto destination = location.cache / "snapshots" / revision;
        if (location.managed) {
            download(listing, destination, location.snapshot);
            check_cancelled();
            hf_cache::write_ref_main(location.cache, revision);
        } else {
            update_extra(location, listing, destination);
        }

        if (progress_) {
            DownloadProgress done;
            done.complete = true;
            done.percent = 100;
            (void)progress_(done);
        }
    } catch (const fs::filesystem_error& error) {
        throw ConfigurationException(error.what());
    }

private:
    void check_cancelled() const {
        if (cancel_.cancelled()) throw std::runtime_error("Download cancelled");
    }

    static bool is_origin(const loom::BundlePlan& bundle, const std::string& path) {
        return std::any_of(bundle.origin_files.begin(), bundle.origin_files.end(),
                           [&](const auto& file) { return file.path == path; });
    }

    void check_target(const fs::path& dir, const models::RepoListing& listing) const {
        if (target_.empty()) return;
        const bool listed = std::any_of(listing.files.begin(), listing.files.end(),
            [](const RegistryFile& file) { return !file.directory && file.path == loom::kInfoFile; });
        if (listed && !loom::bundle_supports_target(read_json_file(dir / loom::kInfoFile), target_)) {
            throw std::runtime_error(repo_id_ + " is not supported on this GPU (" + target_ + ")");
        }
    }

    bool verified(const fs::path& path, std::uint64_t size, const std::string& algorithm,
                  const std::string& hash) const {
        const auto name = utils::path_to_utf8(path);
        return (!gguf_reader_detail::ends_with_ignore_case(name, ".gguf") ||
                gguf_reader_detail::has_gguf_magic(name)) &&
               file_matches(path, size, algorithm, hash, cancel_);
    }

    void verify_existing_snapshot(const fs::path& dir, const models::RepoListing& listing) const {
        const auto invalid = [&] {
            throw ConfigurationException("Cannot reuse the existing Loom snapshot. Move it aside "
                                         "and retry the pull: " + utils::path_to_utf8(dir));
        };
        if (!fs::is_directory(fs::symlink_status(dir)) || !snapshot_ready(dir, false)) invalid();
        const auto plan = loom::plan_bundle(read_json_file(dir / loom::kCardFile),
                                            read_json_file(dir / loom::kLockFile));
        for (const auto& file : listing.files) {
            if (file.directory || file.path == ".gitattributes" || is_origin(plan, file.path)) continue;
            if (!loom::is_contained_relative_path(file.path) ||
                !verified(dir / utils::path_from_utf8(file.path), file.size,
                          file.hash_algorithm, file.hash)) invalid();
        }
        check_target(dir, listing);
        const auto verify = [&](const auto& file) {
            if (!verified(dir / utils::path_from_utf8(file.path), file.size,
                          "sha256", file.sha256)) invalid();
        };
        for (const auto& file : plan.locked_files) verify(file);
        for (const auto& file : plan.origin_files) verify(file);
        check_cancelled();
    }

    void update_extra(const BundleLocation& location, const models::RepoListing& listing,
                      const fs::path& destination) {
        const auto& cache = location.cache;
        const auto refs = cache / "refs";
        const auto snapshots = cache / "snapshots";
        const auto staging = update_dir(cache);
        for (const auto& dir : {cache, snapshots, refs, staging, staging / "pending"}) {
            const auto status = fs::symlink_status(dir);
            if (fs::exists(status) && (!fs::is_directory(status) || !utils::path_inside(dir, cache))) {
                throw ConfigurationException("Expected a directory in the Loom cache: " +
                                             utils::path_to_utf8(dir));
            }
        }
        const auto work = staging / "work";
        const auto pending = pending_ref(cache, destination);
        const auto current = [&] {
            return hf_cache::active_snapshot_path(cache) == destination && !fs::exists(pending);
        };
        if (!fs::exists(fs::symlink_status(work)) && current()) {
            return verify_existing_snapshot(destination, listing);
        }

        StageLock lock(staging);
        const bool existing = fs::exists(fs::symlink_status(destination));
        if (existing) {
            fs::remove_all(work);
            verify_existing_snapshot(destination, listing);
            if (current()) return;
        }
        fs::create_directories(refs);
        for (const auto& dir : {snapshots, refs}) {
            if (auto ec = utils::probe_directory_writable(dir)) {
                throw fs::filesystem_error("Cannot update Loom bundle", dir, ec);
            }
        }
        const auto staged = work / destination.filename();
        if (!existing) {
            prepare_download(work, staged);
            download(listing, staged, location.snapshot);
        }

        // The pending ref hides a newly installed snapshot from fallback lookup
        // until the rename to refs/main commits, even across a process exit.
        const auto next = staging / "next";
        fs::remove(next);
        std::ofstream out(next, std::ios::binary);
        out << destination.filename().string();
        out.close();
        if (!out) throw ConfigurationException("Cannot write " + utils::path_to_utf8(next));
        check_cancelled();
        if (existing && !fs::exists(pending)) {
            return fs::rename(next, refs / "main");
        }
        fs::create_directory(pending.parent_path());
        fs::rename(next, pending);
        if (!existing) fs::rename(staged, destination);
        try {
            fs::rename(pending, refs / "main");
        } catch (...) {
            if (!existing) fs::rename(destination, staged);
            throw;
        }
        std::error_code ec;
        fs::remove(work, ec);
    }

    void download(const models::RepoListing& listing, const fs::path& dir,
                  const fs::path& previous) {
        dir_ = dir;
        fs::create_directories(dir_);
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
        check_target(dir_, listing);
        const loom::BundlePlan bundle =
            loom::plan_bundle(read_json_file(dir_ / loom::kCardFile),
                              read_json_file(dir_ / loom::kLockFile));

        models::DownloadPlan plan{utils::path_to_utf8(dir_), {}};
        for (const auto& file : bundle_files) {
            if (!is_origin(bundle, file.path)) plan.files.push_back(bundle_download(file, listing.revision));
        }
        for (const auto& file : bundle.origin_files) {
            const auto path = utils::path_from_utf8(file.path);
            const bool reused = !previous.empty() && previous != dir_ &&
                verified(previous / path, file.size, "sha256", file.sha256) &&
                link_or_copy(fs::canonical(previous / path), dir_ / path);
            if (!reused) plan.files.push_back(origin_download(file));
        }
        execute(plan, progress_);
        for (const auto& file : bundle.locked_files) {
            if (!file_matches(dir_ / utils::path_from_utf8(file.path), file.size, "sha256",
                              file.sha256, cancel_)) {
                fs::remove(dir_ / loom::kLockFile);
                throw std::runtime_error(file.path + " does not match the bundle's lock");
            }
        }
        if (!snapshot_ready(dir_, false)) {
            throw std::runtime_error("Incomplete Loom bundle: " + repo_id_);
        }
    }

    models::DownloadFile bundle_download(const RegistryFile& file, const models::Revision& revision) {
        drop_if_resized(dir_ / utils::path_from_utf8(file.path), file.size);
        return {file.path, repository_->file_url({repo_id_, revision, file.path}), file.size,
                file.hash_algorithm, file.hash, ""};
    }

    models::DownloadFile origin_download(const loom::OriginFile& file) {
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

    const std::string target = require_supported_gpu();
    device_type_ = DEVICE_GPU;

    bool has_external_hrx_override = false;
    if (!explicit_backend && loom_backend == "system") {
        try {
            has_external_hrx_override = is_runnable_external_binary(
                BackendUtils::find_external_backend_binary("loom", kBackend));
        } catch (const std::exception&) {
            has_external_hrx_override = false;
        }
    }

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
    } else if (loom_backend != kBackend) {
        throw std::runtime_error("Loom has no '" + loom_backend + "' backend");
    }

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
    if (!dir.empty()) {
        const json cached = read_info_file(dir);
        if (loom::bundle_supports_target(cached, target) &&
            !loom::records_quick_start(cached, target)) {
            LOG(INFO, "Loom") << checkpoint << " records no Quick start for " << target
                              << "; fetching its current card" << std::endl;
            try {
                fetch();
                dir = bundle_dir(checkpoint);
            } catch (const ConfigurationException&) {
                throw;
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
    const loom::QuickStart quick_start = loom::quick_start(info, target);
    const std::vector<std::string> serve_args = loom::serve_args(quick_start, kPreload, loom_args);

    port_ = choose_port();
    ServerCommand command;
    const fs::path config = dir / loom::kConfigFile;
    if (loom_backend == "system" && explicit_backend) {
        try {
            const auto release =
                loom::sdk_release(fs::exists(config) ? read_json_file(config) : json(), info);
            const std::string system_version = system_loom_version(system_program);
            if (!loom::system_version_matches_release(system_version, release)) {
                LOG(WARNING, "Loom")
                    << "System loom-serve version (" << system_version << ") does not match "
                    << model_name << "'s required Loom SDK (" << release.tag
                    << "); continuing because loom:system was explicitly selected" << std::endl;
            }
        } catch (const std::exception&) {
        }
        command.program = system_program;
        set_active_backend("system");
    } else {
        const auto release = loom::sdk_release(fs::exists(config) ? read_json_file(config) : json(), info);
        const std::string system_version =
            (loom_backend == "system" && !system_program.empty())
                ? system_loom_version(system_program)
                : std::string();
        const loom::RuntimeChoice runtime = loom::resolve_runtime_choice(
            loom_backend, explicit_backend, has_external_hrx_override, system_version, release);
        if (runtime == loom::RuntimeChoice::System && !system_program.empty()) {
            command.program = system_program;
            set_active_backend("system");
        } else {
            if (loom_backend == "system" && has_external_hrx_override) {
                LOG(INFO, "Loom") << "Using explicit loom.hrx_bin override instead of auto-selected "
                                     "loom:system backend"
                                  << std::endl;
            } else if (loom_backend == "system" && !system_program.empty()) {
                LOG(INFO, "Loom") << "System loom-serve version (" << system_version
                                  << ") does not match " << model_name << "'s required Loom SDK ("
                                  << release.tag << "); falling back to managed loom:hrx backend"
                                  << std::endl;
            }
            command.program = backend_manager_->ensure_loom_release(release, load_cancel_flag());
            set_active_backend(kBackend);
        }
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
        const models::ArtifactRef ref =
            bundle_ref(info.checkpoint(), ctx.fetch->download_source_for(info));
        BundleFetcher(ctx.fetch->repository_for(ref), std::move(progress), ctx.cancel).run();
    }

    models::RepoListing latest_listing(const models::FetchableRepository& repository,
                                       const std::string& repo_id) const override {
        return supported_listing(repository, repo_id);
    }

    void remove_self_managed_model(const ModelInfo& info) const override {
        const auto bundle = locate_bundle(info.checkpoint());
        if (!bundle.managed) {
            throw std::runtime_error(
                "Deleting a Loom bundle in extra_models_dir is not supported. To remove all "
                "revisions of " + info.checkpoint() + ", delete " +
                utils::path_to_utf8(bundle.cache) + " manually.");
        }
        std::error_code ec;
        fs::remove_all(bundle.cache, ec);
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
            const QuickStart start = quick_start(read_json_file(dir / kInfoFile), detect_supported_gpu());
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
