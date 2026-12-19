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
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <optional>
#include <set>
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

std::optional<std::uint64_t> listing_size(std::uint64_t size) {
    return size > 0 ? std::optional<std::uint64_t>(size) : std::nullopt;
}

bool file_matches(const fs::path& path, std::optional<std::uint64_t> size,
                  const std::string& algorithm, const std::string& hash,
                  const utils::CancelToken& cancel = {}) {
    if (cancel.cancelled()) throw std::runtime_error("Download cancelled");
    std::error_code ec;
    if (!fs::is_regular_file(path, ec) || ec) return false;
    if (size.has_value()) {
        const auto actual = fs::file_size(path, ec);
        if (ec || actual != *size) return false;
    }
    if (hash.empty()) return true;
    std::string error;
    return utils::HttpClient::verify_file_digest(utils::path_to_utf8(path), algorithm, hash, error,
                                                 cancel);
}

bool files_byte_equal(const fs::path& a, const fs::path& b, const utils::CancelToken& cancel) {
    if (cancel.cancelled()) throw std::runtime_error("Download cancelled");
    std::error_code ec;
    const auto sa = fs::file_size(a, ec);
    if (ec) return false;
    const auto sb = fs::file_size(b, ec);
    if (ec || sa != sb) return false;
    std::ifstream fa(a, std::ios::binary);
    std::ifstream fb(b, std::ios::binary);
    if (!fa || !fb) return false;
    char ba[8192];
    char bb[8192];
    while (fa && fb) {
        if (cancel.cancelled()) throw std::runtime_error("Download cancelled");
        fa.read(ba, sizeof(ba));
        fb.read(bb, sizeof(bb));
        const auto ca = fa.gcount();
        const auto cb = fb.gcount();
        if (ca != cb) return false;
        if (ca > 0 && std::memcmp(ba, bb, static_cast<std::size_t>(ca)) != 0) return false;
    }
    return !fa.bad() && !fb.bad();
}

bool verified_file(const fs::path& path, std::optional<std::uint64_t> size,
                   const std::string& algorithm, const std::string& hash,
                   const utils::CancelToken& cancel = {}) {
    if (cancel.cancelled()) throw std::runtime_error("Download cancelled");
    const auto name = utils::path_to_utf8(path);
    if (gguf_reader_detail::ends_with_ignore_case(name, ".gguf") &&
        !gguf_reader_detail::has_gguf_magic(name)) {
        return false;
    }
    return file_matches(path, size, algorithm, hash, cancel);
}

enum class OriginUse { Probe, Managed, Extra };
enum class Reuse { LinkOrCopy, Copy };

struct CachedOrigin {
    fs::path path;
    Reuse reuse = Reuse::Copy;
};

CachedOrigin find_origin(const loom::OriginFile& file, OriginUse use,
                         const std::vector<fs::path>& roots,
                         const utils::CancelToken& cancel = {},
                         const fs::path& previous = {}) {
    std::vector<fs::path> candidates;
    if (!previous.empty()) candidates.push_back(previous / utils::path_from_utf8(file.path));
    for (std::size_t index = 0; index < roots.size(); ++index) {
        const bool managed = index == 0;
        // A digest does not establish that an anonymous registry client can read the file.
        if (managed && use == OriginUse::Extra) continue;
        const fs::path cache = repo_cache_in(roots[index], file.repository);
        if (utils::is_safe_path_component(file.revision)) {
            candidates.push_back(cache / "snapshots" / file.revision / utils::path_from_utf8(file.file));
        }
        candidates.push_back(cache / "blobs" / file.sha256);
        const fs::path active = hf_cache::active_snapshot_path(cache);
        if (active.empty()) continue;
        if (!managed && use == OriginUse::Probe) continue;
        candidates.push_back(active / utils::path_from_utf8(file.file));
    }

    for (const auto& candidate : candidates) {
        if (cancel.cancelled()) throw std::runtime_error("Download cancelled");
        std::error_code ec;
        const fs::path resolved = fs::canonical(candidate, ec);
        if (ec) continue;
        if (use == OriginUse::Probe) {
            if (file_matches(resolved, file.size, "sha256", "")) return {resolved};
            continue;
        }

        const bool in_managed = utils::path_inside(resolved, roots.front());
        const bool in_extra = roots.size() > 1 && utils::path_inside(resolved, roots.back());
        const bool same_cache = use == OriginUse::Extra ? in_extra && !in_managed
                                                       : in_managed && !in_extra;
        if (use == OriginUse::Extra && !same_cache) continue;
        if (verified_file(resolved, file.size, "sha256", file.sha256, cancel)) {
            return {resolved, same_cache ? Reuse::LinkOrCopy : Reuse::Copy};
        }
    }
    return {};
}

void require_directory(const fs::path& dir) {
    const auto status = fs::symlink_status(dir);
    if (fs::exists(status) && !fs::is_directory(status)) {
        throw ConfigurationException("Expected a directory in the Loom cache: " +
                                     utils::path_to_utf8(dir));
    }
}

struct WorkspaceBusy : ConfigurationException {
    using ConfigurationException::ConfigurationException;
};

class StageLock {
public:
    explicit StageLock(const fs::path& dir, const char* name = loom::kUpdateLockFile) {
        const auto lock = dir / name;
        require_directory(dir);
        fs::create_directory(dir);
        if (!fs::is_empty(dir) && !fs::is_regular_file(fs::symlink_status(lock))) {
            throw ConfigurationException("Unrecognized Loom staging directory: " + utils::path_to_utf8(dir));
        }
#ifdef _WIN32
        handle_ = CreateFileW(lock.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_ALWAYS,
                              FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
        if (handle_ != INVALID_HANDLE_VALUE) return;
        const DWORD err = GetLastError();
        const bool busy = err == ERROR_SHARING_VIOLATION;
        const std::string detail = std::system_category().message(static_cast<int>(err));
#else
        fd_ = ::open(lock.c_str(), O_CREAT | O_RDWR | O_CLOEXEC | O_NOFOLLOW, 0666);
        if (fd_ >= 0 && ::flock(fd_, LOCK_EX | LOCK_NB) == 0) return;
        const int err = errno;
        const bool busy = fd_ >= 0 && err == EWOULDBLOCK;
        if (fd_ >= 0) ::close(fd_);
        const std::string detail = std::strerror(err);
#endif
        if (busy) throw WorkspaceBusy("Loom update already in progress: " + utils::path_to_utf8(dir));
        throw ConfigurationException("Cannot lock Loom update directory: " +
                                     utils::path_to_utf8(dir) + " (" + detail + ")");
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

// The lock and its directory survive a crash. Only the lock holder owns the
// payload below it, so recovery never has to guess ownership from a name prefix.
class LockedWorkspace {
public:
    explicit LockedWorkspace(const fs::path& dir)
        : lock_(dir, kOwner), path_(dir / "payload") {
        fs::remove_all(path_);
    }

    ~LockedWorkspace() {
        std::error_code ec;
        fs::remove_all(path_, ec);
    }

    const fs::path& path() const { return path_; }

    static void reclaim(const fs::path& dir) {
        if (fs::is_directory(fs::symlink_status(dir)) &&
            fs::is_regular_file(fs::symlink_status(dir / kOwner)) &&
            fs::exists(fs::symlink_status(dir / "payload"))) {
            try {
                LockedWorkspace abandoned(dir);
            } catch (const WorkspaceBusy&) {
                // A load can still be copying into a different snapshot.
            }
        }
    }

private:
    static constexpr const char* kOwner = ".lemonade-scratch-v1";
    StageLock lock_;
    fs::path path_;
};

fs::path repository_lock(const fs::path& cache) {
    return cache.parent_path() / (".lemonade-loom-" + utils::path_to_utf8(cache.filename()));
}

constexpr const char* kCopyDir = ".lemonade-loom-copy";

void install_file(const fs::path& source, const fs::path& target, bool replace);

// A nested directory can be a separate mount. Keep the final rename local
// even when copying from another snapshot or the resumable download area.
class PreparedFile {
public:
    PreparedFile(const fs::path& source, const fs::path& target, bool replace,
                 const utils::CancelToken& cancel, Reuse reuse = Reuse::LinkOrCopy,
                 const std::string& sha256 = "")
        : target_(target), replace_(replace), scratch_(target.parent_path() / kCopyDir) {
        fs::create_directory(scratch_.path());
        if (reuse == Reuse::LinkOrCopy) {
            std::error_code ec;
            fs::create_hard_link(source, path(), ec);
            if (!ec) return;
        }
        const models::DownloadFile file{"file", {}, 0, "sha256", sha256, "", true};
        models::LocalCopyFileTransfer::copy_from(
            source, file, utils::path_to_utf8(scratch_.path()), {}, cancel);
        if (cancel.cancelled()) throw models::TransferError("Download cancelled", true);
    }

    fs::path read_path(const fs::path& file) const { return file == target_ ? path() : file; }
    void install() const { install_file(path(), target_, replace_); }

private:
    fs::path path() const { return scratch_.path() / "file"; }

    fs::path target_;
    bool replace_;
    LockedWorkspace scratch_;
};

bool place_origin_file(const loom::OriginFile& file, const fs::path& target, OriginUse use,
                       const std::vector<fs::path>& roots, const utils::CancelToken& cancel,
                       const fs::path& previous = {}) {
    const auto source = find_origin(file, use, roots, cancel, previous);
    if (cancel.cancelled()) throw models::TransferError("Download cancelled", true);
    if (source.path.empty()) return false;
    fs::remove(target);
    fs::create_directories(target.parent_path());
    try {
        PreparedFile(source.path, target, false, cancel, source.reuse, file.sha256).install();
    } catch (const models::TransferError& error) {
        if (error.cancelled) throw;
        return false;
    } catch (const fs::filesystem_error&) {
        return false;
    }
    LOG(INFO, "Loom") << "Reusing " << utils::path_to_utf8(source.path) << std::endl;
    return true;
}

// A missing input also tells the installer which file to publish last.
// Older servers know the bundle format but do not consult pending markers.
fs::path missing_input(const fs::path& dir, bool may_materialize,
                       const std::vector<fs::path>& roots,
                       const std::optional<PreparedFile>& prepared = {}) {
    fs::path input = loom::kCardFile;
    const auto path = [&] { return prepared ? prepared->read_path(dir / input) : dir / input; };
    try {
        std::error_code ec;
        if (!fs::is_regular_file(path(), ec)) return input;
        const json card = read_json_file(path());
        if (!loom::supports_card(card)) return input;
        input = loom::kLockFile;
        const auto plan = loom::plan_bundle(card, read_json_file(path()));
        for (const auto& program : loom::program_files(card)) {
            input = utils::path_from_utf8(program);
            if (!fs::is_regular_file(path(), ec)) return input;
        }
        for (const auto& file : plan.locked_files) {
            input = utils::path_from_utf8(file.path);
            if (!file_matches(path(), file.size, "sha256", "")) return input;
        }
        for (const auto& file : plan.origin_files) {
            input = utils::path_from_utf8(file.path);
            if (file_matches(path(), file.size, "sha256", "")) continue;
            if (!may_materialize || find_origin(file, OriginUse::Probe, roots).path.empty()) return input;
        }
        return {};
    } catch (const std::exception&) {
        return input;
    }
}

bool snapshot_ready(const fs::path& dir, bool may_materialize, const std::vector<fs::path>& roots) {
    return missing_input(dir, may_materialize, roots).empty();
}

// Test the marker last. A writer may have started installing during the readiness check.
fs::path ready_snapshot(const fs::path& cache, bool managed, const std::vector<fs::path>& roots) {
    const auto usable = [&](const fs::path& dir) {
        return snapshot_ready(dir, managed, roots) &&
               !fs::exists(fs::symlink_status(loom::pending_marker(dir)));
    };
    const auto active = hf_cache::active_snapshot_path(cache);
    if (!active.empty() && usable(active)) return active;
    std::vector<std::pair<fs::file_time_type, fs::path>> snapshots;
    std::error_code ec;
    for (fs::directory_iterator it(cache / "snapshots", ec), end; it != end; ++it) {
        if (it->path() != active && it->is_directory()) {
            snapshots.emplace_back(it->last_write_time(), it->path());
        }
    }
    if (ec && ec != std::errc::no_such_file_or_directory) {
        throw fs::filesystem_error("Cannot inspect Loom snapshots", cache / "snapshots", ec);
    }
    std::sort(snapshots.rbegin(), snapshots.rend());
    for (const auto& snapshot : snapshots) {
        if (usable(snapshot.second)) return snapshot.second;
    }
    return {};
}

struct BundleLocation {
    fs::path cache;
    fs::path snapshot;
    bool managed;
};

bool recorded_update(const fs::path& cache, const std::string& revision) {
    if (fs::exists(fs::symlink_status(loom::pending_marker(cache / "snapshots" / revision)))) {
        return true;
    }
    const auto stage = cache / loom::kUpdateDir;
    const auto work = stage / loom::kWorkDir;
    return fs::is_directory(fs::symlink_status(stage)) &&
           fs::is_regular_file(fs::symlink_status(stage / loom::kUpdateLockFile)) &&
           fs::is_directory(fs::symlink_status(work)) &&
           fs::is_directory(fs::symlink_status(work / revision));
}

BundleLocation locate_bundle_in(const std::vector<fs::path>& roots, const std::string& repo_id,
                                const std::string& revision = {}) {
    for (std::size_t index = 0; index < roots.size(); ++index) {
        const auto cache = repo_cache_in(roots[index], repo_id);
        const auto snapshot = ready_snapshot(cache, index == 0, roots);
        if (!snapshot.empty()) return {cache, snapshot, index == 0};
        if (index != 0 && !revision.empty() && recorded_update(cache, revision)) {
            return {cache, {}, false};
        }
    }
    return {repo_cache_in(roots.front(), repo_id), {}, true};
}

BundleLocation locate_bundle_for_deletion(const std::vector<fs::path>& roots,
                                          const std::string& repo_id) {
    auto location = locate_bundle_in(roots, repo_id);
    if (!location.snapshot.empty()) return location;
    for (std::size_t index = 1; index < roots.size(); ++index) {
        const auto cache = repo_cache_in(roots[index], repo_id);
        const auto pending = cache / loom::kUpdateDir / loom::kPendingDir;
        if (fs::is_directory(fs::symlink_status(pending)) && !fs::is_empty(pending)) {
            return {cache, {}, false};
        }
    }
    return location;
}

fs::path bundle_dir(const std::string& checkpoint) try {
    return locate_bundle_in(cache_roots(), bundle_repo_id(checkpoint)).snapshot;
} catch (const fs::filesystem_error& error) {
    LOG(WARNING, "Loom") << error.what() << std::endl;
    return {};
}

bool bundle_complete(const std::string& checkpoint) {
    return !bundle_dir(checkpoint).empty();
}

json read_info_file(const fs::path& dir) {
    return fs::exists(dir / loom::kInfoFile) ? read_json_file(dir / loom::kInfoFile) : json();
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
                            utils::HttpSecurityPolicy policy =
                                utils::HttpSecurityPolicy::ExternalHttpsOnly) {
    const auto url = repository.file_url({listing.repo_id, listing.revision, loom::kCardFile});
    if (models::LocalCopyFileTransfer().handles(url)) {
        return loom::supports_card(read_json_file(utils::path_from_utf8(models::path_from_file_url(url))));
    }
    const auto response = utils::HttpClient::get(url, repository.auth_headers(), 0, policy);
    if (response.status_code != 200) {
        throw std::runtime_error(listing.repo_id + " has no readable " + loom::kCardFile + " (HTTP " +
                                 std::to_string(response.status_code) + ")");
    }
    return loom::supports_card(json::parse(response.body, nullptr, false));
}

models::RepoListing supported_listing(const models::FetchableRepository& repository,
                                      const std::string& repo_id,
                                      utils::HttpSecurityPolicy policy =
                                          utils::HttpSecurityPolicy::ExternalHttpsOnly) {
    models::RepoListing listing = repository.list(repo_id);
    if (listing_card_supported(repository, listing, policy)) return listing;

    std::string endpoint = utils::get_environment_variable_utf8("HF_ENDPOINT");
    if (endpoint.empty()) endpoint = models::huggingface_descriptor().endpoint_default;
    const auto refs = utils::HttpClient::get(
        huggingface_repository_api_url(endpoint, repo_id, "") + "/refs",
        repository.auth_headers(), 0, policy);
    if (refs.status_code == 200) {
        for (const auto& tag : loom::sdk_tags_newest_first(json::parse(refs.body, nullptr, false))) {
            listing = repository.list(repo_id, tag);
            if (listing_card_supported(repository, listing, policy)) {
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

void check_parents(const fs::path& root, const fs::path& relative) {
    auto parent = root;
    for (const auto& part : relative.parent_path()) {
        parent /= part;
        require_directory(parent);
    }
}

void require_writable(const fs::path& dir) {
    fs::create_directories(dir);
    if (auto ec = utils::probe_directory_writable(dir)) {
        throw fs::filesystem_error("Cannot update Loom bundle", dir, ec);
    }
}

void install_file(const fs::path& source, const fs::path& target, bool replace) {
#ifdef _WIN32
    if (MoveFileExW(source.c_str(), target.c_str(), replace ? MOVEFILE_REPLACE_EXISTING : 0)) return;
    const std::error_code ec(GetLastError(), std::system_category());
#else
    if (replace) {
        fs::rename(source, target);
        return;
    }
    // A concurrent cache writer may fill a missing path after inspection.
#if defined(__linux__)
    if (::renameat2(AT_FDCWD, source.c_str(), AT_FDCWD, target.c_str(), RENAME_NOREPLACE) == 0) return;
    const std::error_code ec(errno, std::generic_category());
#elif defined(__APPLE__)
    if (::renamex_np(source.c_str(), target.c_str(), RENAME_EXCL) == 0) return;
    const std::error_code ec(errno, std::generic_category());
#else
    std::error_code ec;
    fs::create_hard_link(source, target, ec);
    if (!ec) return;
#endif
#endif
    throw fs::filesystem_error("Cannot install Loom file", source, target, ec);
}

void install_verified(const fs::path& source, const fs::path& target, bool replace,
                      const utils::CancelToken& cancel) {
    fs::create_directories(target.parent_path());
    try {
        install_file(source, target, replace);
        return;
    } catch (const fs::filesystem_error& error) {
#ifdef _WIN32
        if (error.code().value() != ERROR_NOT_SAME_DEVICE) throw;
#else
        if (error.code() != std::errc::cross_device_link) throw;
#endif
    }
    PreparedFile(source, target, replace, cancel).install();
}

struct UpdatePaths {
    fs::path cache;
    std::string revision;
    fs::path stage = cache / loom::kUpdateDir;
    fs::path work = stage / loom::kWorkDir;
    fs::path staged = work / revision;
    fs::path destination = cache / "snapshots" / revision;
    fs::path pending = loom::pending_marker(destination);
    fs::path main = cache / "refs" / "main";
    fs::path journal = main.parent_path() / ".lemonade-loom-ref";

    bool needs_cleanup() const {
        return fs::exists(fs::symlink_status(journal / "undo")) ||
               fs::exists(fs::symlink_status(journal / "previous"));
    }

    bool clean_current() const {
        return !needs_cleanup() && hf_cache::active_snapshot_path(cache) == destination &&
               !fs::exists(fs::symlink_status(work)) && !fs::exists(fs::symlink_status(pending));
    }

    void reclaim_copies() const {
        const auto snapshots = destination.parent_path();
        if (!fs::is_directory(snapshots)) return;
        const auto options = fs::directory_options::skip_permission_denied;
        for (fs::recursive_directory_iterator it(snapshots, options), end; it != end; ++it) {
            if (it->path().filename() != kCopyDir) continue;
            it.disable_recursion_pending();
            LockedWorkspace::reclaim(it->path());
        }
    }

    void recover_work() const {
        reclaim_copies();
        LockedWorkspace::reclaim(stage / "copy");
        require_directory(work);
        if (!fs::exists(work)) return;
        for (const auto& entry : fs::directory_iterator(work)) {
            if (entry.path() == staged && fs::is_directory(entry.symlink_status())) continue;
            fs::remove_all(entry.path());
        }
    }
};

std::string existing_write_blocker(const fs::path& cache) {
    for (const auto& dir : {cache, cache / "snapshots", cache / "refs"}) {
        const auto status = fs::symlink_status(dir);
        if (!fs::exists(status)) continue;
        if (!fs::is_directory(status)) {
            return utils::path_to_utf8(dir) + " (not a directory inside cache)";
        }
#ifndef _WIN32
        if (::access(dir.c_str(), W_OK | X_OK) != 0) {
            return utils::path_to_utf8(dir) + " (" + std::strerror(errno) + ")";
        }
#endif
    }
    return "";
}

fs::path write_ref_temp(const fs::path& staging, const std::string& revision) {
    const fs::path next = staging / "next";
    fs::remove(next);
    std::ofstream out(next, std::ios::binary | std::ios::trunc);
    out << revision;
    out.close();
    if (!out) throw ConfigurationException("Cannot write " + utils::path_to_utf8(next));
    return next;
}

// The pending marker hides the snapshot from new readers. The undo record
// covers the shorter interval when older readers can already see its ref.
class RefUpdate {
public:
    explicit RefUpdate(const UpdatePaths& paths) : paths_(paths), lock_(paths.journal) {}

    static void recover(const UpdatePaths& paths) {
        require_directory(paths.journal);
        if (paths.needs_cleanup()) RefUpdate(paths).rollback();
    }

    void publish(const std::optional<PreparedFile>& last) const {
        const auto& p = paths_;
        if (last && hf_cache::read_ref_main(p.cache) != p.revision) {
            fs::remove(previous_);
            const auto status = fs::symlink_status(p.main);
            if (fs::is_regular_file(status) || fs::is_symlink(status)) {
                fs::copy(p.main, previous_, fs::copy_options::copy_symlinks);
            }
            fs::rename(write_ref_temp(p.journal, p.revision), undo_);
        }
        try {
            fs::rename(write_ref_temp(p.journal, p.revision), p.main);
            if (last) last->install();
        } catch (...) {
            rollback();
            throw;
        }
        fs::remove(p.pending);
        finish();
    }

private:
    void rollback() const {
        if (!fs::exists(fs::symlink_status(undo_))) return finish();
        if (!fs::is_regular_file(fs::symlink_status(undo_))) {
            throw ConfigurationException("Invalid Loom rollback record " + utils::path_to_utf8(undo_));
        }
        std::string revision;
        std::ifstream record(undo_, std::ios::binary);
        if (!std::getline(record, revision) || !utils::is_safe_path_component(revision)) {
            throw ConfigurationException("Cannot read Loom rollback record " + utils::path_to_utf8(undo_));
        }
        record.close();
        const auto pending = paths_.pending.parent_path() / utils::path_from_utf8(revision);
        if (fs::exists(fs::symlink_status(pending)) && hf_cache::read_ref_main(paths_.cache) == revision) {
            if (fs::exists(fs::symlink_status(previous_))) {
                fs::rename(previous_, paths_.main);
            } else {
                fs::remove(paths_.main);
            }
        }
        finish();
    }

    void finish() const {
        // Removing the pending marker commits the ref. A cleanup failure
        // must not make a committed update look like a failed pull.
        for (const auto& file : {undo_, previous_}) {
            std::error_code ec;
            fs::remove(file, ec);
            if (ec) {
                LOG(WARNING, "Loom") << "Cannot clean up " << utils::path_to_utf8(file)
                                     << ": " << ec.message() << std::endl;
                return;
            }
        }
    }

    const UpdatePaths& paths_;
    StageLock lock_;
    fs::path previous_ = paths_.journal / "previous";
    fs::path undo_ = paths_.journal / "undo";
};

struct PlannedEntry {
    const RegistryFile* listed = nullptr;
    const loom::OriginFile* origin = nullptr;
    const loom::LockedFile* locked = nullptr;

    std::optional<std::uint64_t> size() const {
        if (origin) return origin->size;
        if (locked) return locked->size;
        return listed ? listing_size(listed->size) : std::nullopt;
    }

    std::string digest() const {
        if (origin) return origin->sha256;
        if (locked) return locked->sha256;
        return listed ? listed->hash : "";
    }

    std::string algorithm() const {
        return origin || locked ? "sha256" : listed ? listed->hash_algorithm : "";
    }
};

enum class Placement { Keep, Compare, Install, Repair };
using Changes = std::map<fs::path, Placement>;
using Manifest = std::map<std::string, PlannedEntry>;

Manifest listed_files(const models::RepoListing& listing) {
    Manifest files;
    for (const auto& file : listing.files) {
        if (file.directory || file.path == ".gitattributes") continue;
        if (!loom::is_contained_relative_path(file.path) ||
            !utils::is_safe_relative_path(file.path) ||
            !files.emplace(file.path, PlannedEntry{&file}).second) {
            throw std::runtime_error("Invalid or duplicate Loom file: " + file.path);
        }
    }
    for (const char* name : {loom::kCardFile, loom::kLockFile}) {
        if (!files.count(name)) throw std::runtime_error(listing.repo_id + " has no " + name);
    }
    return files;
}

void apply_lock(Manifest& files, const loom::BundlePlan& bundle, const json& card) {
    for (const auto& path : loom::program_files(card)) files.try_emplace(path);
    for (const auto& origin : bundle.origin_files) {
        auto& entry = files[origin.path];
        if (entry.origin || origin.path == loom::kCardFile || origin.path == loom::kLockFile ||
            origin.path == loom::kInfoFile) {
            throw std::runtime_error("Conflicting Loom origin: " + origin.path);
        }
        entry = {nullptr, &origin};
    }
    std::set<fs::path> outputs;
    for (const auto& locked : bundle.locked_files) {
        auto& entry = files[locked.path];
        if (entry.origin || entry.locked || (entry.size() && *entry.size() != locked.size)) {
            throw std::runtime_error("Conflicting Loom lock entry: " + locked.path);
        }
        entry.locked = &locked;
    }
    for (const auto& [name, entry] : files) {
        const auto path = utils::path_from_utf8(name);
        if (!utils::is_safe_relative_path(name) ||
            std::find(path.begin(), path.end(), kCopyDir) != path.end() ||
            !outputs.insert(path).second ||
            !outputs.insert(models::ArtifactTransfer::partial_path(path)).second) {
            throw std::runtime_error("Conflicting Loom file: " + name);
        }
    }
}

class BundleFetcher {
public:
    BundleFetcher(std::unique_ptr<models::FetchableRepository> repository,
                  DownloadProgressCallback progress, utils::CancelToken cancel,
                  std::string target = "",
                  utils::HttpSecurityPolicy policy = utils::HttpSecurityPolicy::ExternalHttpsOnly)
        : repository_(std::move(repository)), repo_id_(repository_->ref().repo_id),
          progress_(std::move(progress)), cancel_(std::move(cancel)),
          target_(std::move(target)), policy_(policy), headers_(repository_->auth_headers()) {}

    void run(const std::vector<fs::path>& roots = cache_roots()) try {
        const auto served = update_location(roots, {});
        const auto blocker = served.managed ? std::string() : existing_write_blocker(served.cache);

        models::RepoListing listing;
        try {
            listing = supported_listing(*repository_, repo_id_, policy_);
        } catch (const std::exception& error) {
            if (!blocker.empty()) {
                throw ConfigurationException("Cannot update Loom bundle at " + blocker +
                                             ". Registry lookup failed: " + error.what());
            }
            throw;
        }
        const auto& revision = listing.revision.id;
        if (!listing.revision.pinned || !utils::is_safe_path_component(revision)) {
            throw std::runtime_error("Invalid Loom revision: " + revision);
        }

        const auto location = update_location(roots, revision);
        update_cache(roots, location, listing, revision);

        if (progress_) {
            DownloadProgress done;
            done.complete = true;
            done.percent = 100;
            (void)progress_(done);
        }
    } catch (const fs::filesystem_error& error) {
        throw ConfigurationException(error.what());
    } catch (const models::TransferError& error) {
        if (error.filesystem_error) throw ConfigurationException(error.what());
        throw std::runtime_error(error.what());
    }

private:
    void check_cancelled() const {
        if (cancel_.cancelled()) throw std::runtime_error("Download cancelled");
    }

    BundleLocation update_location(const std::vector<fs::path>& roots,
                                   const std::string& revision) const {
        const auto source = locate_bundle_in(roots, repo_id_, revision);
        // Only an anonymous pull may write to an operator's possibly shared mount.
        // The old snapshot remains a source of verified weights in either case.
        if (!source.managed && (!target_.empty() || !headers_.empty())) {
            return {repo_cache_in(roots.front(), repo_id_), source.snapshot, true};
        }
        return source;
    }

    void check_target(const fs::path& dir, const models::RepoListing& listing) const {
        if (target_.empty()) return;
        const bool listed = std::any_of(listing.files.begin(), listing.files.end(),
            [](const RegistryFile& file) { return !file.directory && file.path == loom::kInfoFile; });
        const auto info = listed ? read_json_file(dir / loom::kInfoFile) : json();
        if (!loom::bundle_supports_target(info, target_)) {
            throw std::runtime_error(repo_id_ + " is not supported on this GPU (" + target_ + ")");
        }
        (void)loom::quick_start(info, target_);
    }

    bool matches(const fs::path& path, const PlannedEntry& entry) const {
        if (!verified_file(path, entry.size(), entry.algorithm(), entry.digest(), cancel_)) return false;
        // A locked local file can also carry a Git blob hash from the registry.
        if (entry.locked && entry.listed && !entry.listed->hash.empty() &&
            !file_matches(path, {}, entry.listed->hash_algorithm, entry.listed->hash, cancel_)) {
            return false;
        }
        return !entry.digest().empty() || std::ifstream(path, std::ios::binary).good();
    }

    void verify(const UpdatePaths& paths, const Manifest& files,
                const Changes& changes = {}) const {
        for (const auto& [name, entry] : files) {
            const auto rel = utils::path_from_utf8(name);
            const bool staged = changes.count(rel) != 0;
            const auto& root = staged ? paths.staged : paths.destination;
            const auto path = root / rel;
            check_parents(root, rel);
            // Installed origin weights may link into the separately cached origin repo.
            // Only a digest from the lock authorizes that read. Never install a link.
            if (staged && !fs::is_regular_file(fs::symlink_status(path))) conflict(path);
            if (!staged && !entry.origin && !utils::path_inside(path, paths.destination.parent_path()) &&
                !utils::path_inside(path, paths.cache)) conflict(path);
            if (!matches(path, entry)) conflict(path);
        }
        check_cancelled();
    }

    [[noreturn]] static void conflict(const fs::path& path) {
        throw ConfigurationException("Cannot reuse the existing Loom snapshot. Check " +
                                     utils::path_to_utf8(path) + " and retry the pull");
    }

    void update_cache(const std::vector<fs::path>& roots, BundleLocation location,
                      const models::RepoListing& listing, const std::string& revision) {
        const auto owner = repository_lock(repo_cache_in(roots.front(), repo_id_));
        for (;;) {
            const UpdatePaths paths{location.cache, revision};
            // Operators may relocate the managed Hugging Face cache or its snapshots.
            if (!location.managed) {
                require_directory(paths.cache);
                require_directory(paths.destination.parent_path());
            }
            for (const auto& dir : {paths.destination, paths.main.parent_path(), paths.stage,
                                    paths.pending.parent_path()}) {
                require_directory(dir);
            }
            if (!location.managed) LockedWorkspace::reclaim(owner);
            const auto selected = [&] { return update_location(roots, revision); };
            if (!location.managed && paths.clean_current() &&
                snapshot_ready(paths.destination, false, roots)) {
                paths.reclaim_copies();
                reconcile(paths, listing, roots, location, true);
                if (paths.clean_current() && selected().cache == paths.cache) return;
            }

            // Only deletion needs to create a lock outside the repository.
            // If it appeared while taking the stage lock, retry in lock order.
            std::optional<LockedWorkspace> lifetime;
            if (location.managed && fs::exists(fs::symlink_status(owner))) lifetime.emplace(owner);
            fs::create_directories(paths.cache);
            StageLock lock(paths.stage);
            if (location.managed && !lifetime && fs::exists(fs::symlink_status(owner))) continue;
            RefUpdate::recover(paths);
            location = selected();
            if (location.cache != paths.cache) continue;

            require_directory(paths.destination);
            paths.recover_work();
            const bool pending = fs::exists(fs::symlink_status(paths.pending));
            const auto missing = missing_input(paths.destination, location.managed, roots);
            const bool visible = !pending && missing.empty();
            const bool verify_only = !location.managed && visible;
            const bool current = hf_cache::active_snapshot_path(paths.cache) == paths.destination;
            if (!current || !visible) require_writable(paths.main.parent_path());
            if (!verify_only) {
                require_writable(paths.destination.parent_path());
                if (fs::exists(paths.destination)) require_writable(paths.destination);
                if (!visible) require_writable(paths.pending.parent_path());
                require_writable(paths.staged);
            }
            const auto changes = reconcile(paths, listing, roots, location, verify_only);
            if (!visible || !current || !changes.empty()) {
                publish(paths, changes, visible, missing, roots);
            }
            std::error_code ec;
            fs::remove_all(paths.work, ec);
            return;
        }
    }

    void publish(const UpdatePaths& paths, const Changes& changes, bool visible,
                 const fs::path& missing, const std::vector<fs::path>& roots) const {
        if (!visible) {
            const auto marker = write_ref_temp(paths.stage, paths.revision);
            check_cancelled();
            fs::rename(marker, paths.pending);
        }
        const auto last = changes.find(missing);
        for (auto it = changes.begin(); it != changes.end(); ++it) {
            check_cancelled();
            if (it == last) continue;
            const auto& [rel, action] = *it;
            check_parents(paths.destination, rel);
            install_verified(paths.staged / rel, paths.destination / rel,
                             action == Placement::Repair, cancel_);
        }

        // Keep the last required file out of reach of older readers until the
        // ref is in place. Finish any cross-device copy before changing the ref.
        std::optional<PreparedFile> prepared;
        const auto target = paths.destination / missing;
        if (last != changes.end()) {
            check_parents(paths.destination, missing);
            fs::create_directories(target.parent_path());
            if (last->second == Placement::Install && fs::exists(fs::symlink_status(target))) {
                conflict(target);
            }
            prepared.emplace(paths.staged / missing, target, last->second == Placement::Repair, cancel_);
        }
        if (!missing_input(paths.destination, false, roots, prepared).empty()) {
            conflict(paths.destination);
        }
        check_cancelled();
        RefUpdate(paths).publish(prepared);
    }

    models::DownloadFile download(const std::string& name, const PlannedEntry& entry,
                                  const models::Revision& revision) const {
        if (!entry.listed && !entry.origin) throw std::runtime_error(repo_id_ + " is missing " + name);
        const auto url = entry.origin
            ? repository_->file_url({entry.origin->repository, {entry.origin->revision, true}, entry.origin->file})
            : repository_->file_url({repo_id_, revision, name});
        return {name, url, entry.size().value_or(0), entry.algorithm(), entry.digest(), "", true};
    }

    Placement placement(const fs::path& path, const PlannedEntry& entry, bool managed) const {
        if (!fs::exists(fs::symlink_status(path))) return Placement::Install;
        if (managed) {
            // An unreadable managed file is not evidence that the file is corrupt.
            if (!fs::is_regular_file(path) || !std::ifstream(path, std::ios::binary)) conflict(path);
            if (!matches(path, entry)) return Placement::Repair;
        }
        return entry.digest().empty() ? Placement::Compare : Placement::Keep;
    }

    Changes reconcile(const UpdatePaths& paths, const models::RepoListing& listing,
                      const std::vector<fs::path>& roots,
                      const BundleLocation& location, bool verify_only) {
        auto files = listed_files(listing);
        const auto& dir = verify_only ? paths.destination : paths.staged;
        const auto control = [&](const std::string& name) {
            return name == loom::kCardFile || name == loom::kLockFile ||
                   (!target_.empty() && name == loom::kInfoFile);
        };
        models::DownloadPlan plan{utils::path_to_utf8(dir), {}};
        if (!verify_only) {
            for (const auto& [name, entry] : files) {
                if (!control(name)) continue;
                const auto path = dir / name;
                if (!entry.digest().empty() && fs::is_regular_file(fs::symlink_status(path)) &&
                    matches(path, entry)) continue;
                fs::remove(path);
                fs::remove(models::ArtifactTransfer::partial_path(path));
                plan.files.push_back(download(name, entry, listing.revision));
            }
            execute(plan, nullptr);
            plan.files.clear();
        }
        check_target(dir, listing);
        const auto card = read_json_file(dir / loom::kCardFile);
        if (!loom::supports_card(card)) throw std::runtime_error("Unsupported Loom card in " + repo_id_);
        const auto bundle = loom::plan_bundle(card, read_json_file(dir / loom::kLockFile));
        apply_lock(files, bundle, card);
        if (verify_only) {
            verify(paths, files);
            std::vector<fs::path> compared;
            for (const auto& [name, entry] : files) {
                if (!entry.digest().empty()) continue;
                auto file = download(name, entry, listing.revision);
                compared.push_back(paths.destination / utils::path_from_utf8(name));
                file.name = std::to_string(plan.files.size());
                plan.files.push_back(std::move(file));
            }
            if (plan.files.empty()) return {};

            fs::create_directories(roots.front());
            LockedWorkspace scratch(repository_lock(repo_cache_in(roots.front(), repo_id_)));
            fs::create_directory(scratch.path());
            plan.download_path = utils::path_to_utf8(scratch.path());
            execute(plan, nullptr);
            for (std::size_t i = 0; i < compared.size(); ++i) {
                if (!files_byte_equal(compared[i], scratch.path() / plan.files[i].name, cancel_)) {
                    conflict(compared[i]);
                }
            }
            check_cancelled();
            return {};
        }

        Changes changes;
        bool downloading = false;
        std::vector<std::string> compare;
        std::set<fs::path> keep;
        for (const auto& [name, entry] : files) {
            check_cancelled();
            const auto rel = utils::path_from_utf8(name);
            const auto installed = paths.destination / rel;
            const auto staged = dir / rel;
            check_parents(paths.destination, rel);
            check_parents(dir, rel);
            const auto action = placement(installed, entry, location.managed);
            if (action == Placement::Keep) continue;
            keep.insert(staged);
            if (action == Placement::Compare) {
                compare.push_back(name);
                if (!control(name)) {
                    fs::remove(staged);
                    fs::remove(models::ArtifactTransfer::partial_path(staged));
                    plan.files.push_back(download(name, entry, listing.revision));
                }
                continue;
            }

            changes.emplace(rel, action);
            // Older staging directories can contain hard links across cache roots.
            if (fs::is_regular_file(fs::symlink_status(staged)) && fs::hard_link_count(staged) == 1 &&
                (control(name) || !entry.digest().empty()) && matches(staged, entry)) continue;
            fs::remove(staged);
            const auto use = location.managed ? OriginUse::Managed : OriginUse::Extra;
            if (entry.origin && place_origin_file(*entry.origin, staged, use, roots, cancel_,
                                                 location.snapshot)) continue;

            const auto partial = models::ArtifactTransfer::partial_path(staged);
            if (fs::exists(fs::symlink_status(partial)) &&
                models::ArtifactTransfer::is_resumable_partial(fs::directory_entry(partial)) &&
                (!entry.size() || fs::file_size(partial) <= *entry.size())) {
                if (entry.size() && fs::file_size(partial) == *entry.size() &&
                    !entry.digest().empty() && matches(partial, entry)) {
                    fs::rename(partial, staged);
                    if (verified_file(staged, entry.size(), "", "", cancel_)) continue;
                    fs::remove(staged);
                } else {
                    keep.insert(partial);
                }
            }
            downloading = true;
            plan.files.push_back(download(name, entry, listing.revision));
        }
        for (const auto& entry : fs::recursive_directory_iterator(dir)) {
            if (!fs::is_directory(entry.symlink_status()) && !keep.count(entry.path())) {
                fs::remove(entry.path());
            }
        }
        execute(plan, downloading ? progress_ : nullptr);
        verify(paths, files, changes);
        for (const auto& name : compare) {
            const auto rel = utils::path_from_utf8(name);
            const auto installed = paths.destination / rel;
            const auto staged = dir / rel;
            if (files_byte_equal(installed, staged, cancel_)) continue;
            if (!location.managed || !fs::is_regular_file(fs::symlink_status(staged)) ||
                !matches(staged, files.at(name))) conflict(installed);
            changes.emplace(rel, Placement::Repair);
        }
        check_cancelled();
        return changes;
    }

    void execute(const models::DownloadPlan& plan, DownloadProgressCallback progress) {
        if (plan.files.empty()) return;
        models::ArtifactTransfer::with_default_transfers(policy_).execute(
            plan, headers_, std::move(progress), cancel_);
    }

    std::unique_ptr<models::FetchableRepository> repository_;
    std::string repo_id_;
    DownloadProgressCallback progress_;
    utils::CancelToken cancel_;
    std::string target_;
    utils::HttpSecurityPolicy policy_;
    const std::map<std::string, std::string> headers_;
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

void loom::fetch_for_load(std::unique_ptr<models::FetchableRepository> repository,
                          const std::string& target, const utils::CancelToken& cancel,
                          const std::vector<fs::path>& roots) {
    BundleFetcher(std::move(repository), nullptr, cancel, target).run(roots);
}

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
    const auto roots = cache_roots();
    utils::CancelToken load_cancel;
    load_cancel.flag = load_cancel_flag();
    const auto locate = [&] { return locate_bundle_in(roots, bundle_repo_id(checkpoint)); };
    const auto fetch = [&] {
        const models::ArtifactRef ref =
            bundle_ref(checkpoint, model_manager_->download_source_for(model_info));
        loom::fetch_for_load(model_manager_->resolver().repository_for(ref, {}), target, load_cancel, roots);
        return locate();
    };
    auto location = locate();
    if (location.snapshot.empty()) location = fetch();
    // A bundle downloaded before its card recorded a Quick start for this GPU:
    // fetch the card's current revision once; quick_start() below refuses it if
    // that still records none, or if the fetch fails (offline).
    if (!location.snapshot.empty()) {
        const json cached = read_info_file(location.snapshot);
        if (loom::bundle_supports_target(cached, target) &&
            !loom::records_quick_start(cached, target)) {
            LOG(INFO, "Loom") << checkpoint << " records no Quick start for " << target
                              << "; fetching its current card" << std::endl;
            try {
                location = fetch();
            } catch (const ConfigurationException&) {
                throw;
            } catch (const std::exception& error) {
                if (load_cancel.cancelled()) throw;
                LOG(WARNING, "Loom") << "Cannot refresh " << checkpoint << ": " << error.what()
                                     << std::endl;
            }
        }
    }
    const auto& dir = location.snapshot;
    if (dir.empty()) throw std::runtime_error("The Loom bundle for " + model_name + " is incomplete");
    const json card = read_json_file(dir / loom::kCardFile);
    const loom::BundlePlan plan = loom::plan_bundle(card, read_json_file(dir / loom::kLockFile));
    for (const auto& file : plan.origin_files) {
        const auto path = dir / utils::path_from_utf8(file.path);
        if (file_matches(path, file.size, "sha256", "", load_cancel)) continue;
        if (!location.managed || !place_origin_file(file, path, OriginUse::Managed, roots, load_cancel)) {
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
        BundleFetcher(ctx.fetch->repository_for(ref), std::move(progress), ctx.cancel, "",
                      ctx.fetch->http_security_policy())
            .run();
    }

    models::RepoListing latest_listing(const models::FetchableRepository& repository,
                                       const std::string& repo_id) const override {
        return supported_listing(repository, repo_id);
    }

    void remove_self_managed_model(
        const ModelInfo& info, const std::function<void()>& before_remove) const override {
        const auto roots = cache_roots();
        const auto repo = bundle_repo_id(info.checkpoint());
        const auto managed_cache = [&] {
            const auto bundle = locate_bundle_for_deletion(roots, repo);
            if (bundle.managed) return bundle.cache;
            throw std::runtime_error(
                "Deleting a Loom bundle in extra_models_dir is not supported. To remove all "
                "revisions of " + info.checkpoint() + ", delete " +
                utils::path_to_utf8(bundle.cache) + " manually.");
        };
        const auto cache = managed_cache();
        fs::create_directories(cache.parent_path());
        LockedWorkspace lifetime(repository_lock(cache));
        // The lifetime lock excludes new writers. Check for an earlier
        // writer, then close the stage handle before removing it on Windows.
        const auto stage = managed_cache() / loom::kUpdateDir;
        if (fs::exists(fs::symlink_status(stage))) {
            StageLock writer(stage);
        }
        before_remove();
        std::error_code ec;
        fs::remove_all(cache, ec);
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
