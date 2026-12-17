#include "lemon/backends/hf_cache_util.h"

#include <cerrno>
#include <chrono>
#include <cstdio>
#include <fstream>
#include <memory>
#include <system_error>

#include <lemon/models/registry_types.h>
#include "lemon/utils/path_utils.h"
#include "lemon/utils/safe_fs.h"

#ifdef _WIN32
#include <windows.h>
#else
#include <fcntl.h>
#include <unistd.h>
#endif

namespace fs = std::filesystem;

namespace lemon {
namespace backends {
namespace hf_cache {

bool exists(const fs::path& p) {
#ifdef _WIN32
    // The HF cache uses symlinks for dedup; MSVC's std::filesystem refuses
    // "untrusted" reparse points when the token lacks symlink privilege, so use
    // the Win32 API which has no such restriction.
    return GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES;
#else
    std::error_code ec;
    return fs::exists(p, ec);
#endif
}

fs::directory_options dir_options() {
#ifdef _WIN32
    return fs::directory_options::skip_permission_denied;
#else
    return fs::directory_options::none;
#endif
}

std::string read_ref_main(const fs::path& model_cache_path) {
    std::ifstream refs_file(model_cache_path / "refs" / "main");
    if (!refs_file.is_open()) {
        return "";
    }
    std::string ref;
    std::getline(refs_file, ref);
    ref.erase(0, ref.find_first_not_of(" \t\r\n"));
    size_t last = ref.find_last_not_of(" \t\r\n");
    if (last == std::string::npos) {
        return "";
    }
    ref.erase(last + 1);
    // Read back as a path component, so held to the grammar one written here obeys.
    return lemon::utils::is_safe_path_component(ref) ? ref : std::string();
}

void write_ref_main(const fs::path& model_cache_path, const std::string& revision) {
    if (!lemon::utils::is_safe_path_component(revision)) {
        return;
    }
    const fs::path refs_dir = model_cache_path / "refs";
    lemon::utils::ensure_create_directories(refs_dir);
    // Keep the directory fixed while replacing main. A shared cache may contain
    // links at either level, and opening main for writing would follow them.
    const auto tick = std::chrono::steady_clock::now().time_since_epoch().count();
    const auto temp = ".main-" + std::to_string(tick);
    const auto failure = [&](std::error_code ec) {
        return fs::filesystem_error("Cannot publish revision", refs_dir / "main", ec);
    };
#ifdef _WIN32
    const auto last_error = [] {
        return std::error_code(static_cast<int>(GetLastError()), std::system_category());
    };
    HANDLE handle = CreateFileW(refs_dir.c_str(), FILE_READ_ATTRIBUTES,
                                FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
                                FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (handle == INVALID_HANDLE_VALUE) throw failure(last_error());
    std::unique_ptr<void, decltype(&CloseHandle)> directory(handle, CloseHandle);
    BY_HANDLE_FILE_INFORMATION info{};
    if (!GetFileInformationByHandle(handle, &info)) throw failure(last_error());
    if (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) {
        throw failure(std::make_error_code(std::errc::too_many_symbolic_link_levels));
    }
    const auto staged = refs_dir / temp;
    auto* out = utils::open_private_file(staged, "wbx");
    if (!out) throw failure({errno, std::generic_category()});
    const bool written = std::fwrite(revision.data(), 1, revision.size(), out) == revision.size();
    std::error_code ec;
    if (std::fclose(out) != 0 || !written) {
        ec = std::make_error_code(std::errc::io_error);
    } else if (!MoveFileExW(staged.c_str(), (refs_dir / "main").c_str(), MOVEFILE_REPLACE_EXISTING)) {
        ec = last_error();
    }
    if (ec) {
        DeleteFileW(staged.c_str());
        throw failure(ec);
    }
#else
    const int dir = ::open(refs_dir.c_str(), O_DIRECTORY | O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (dir < 0) throw failure({errno, std::generic_category()});
    const int fd = ::openat(dir, temp.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0666);
    if (fd < 0) {
        const int error = errno;
        ::close(dir);
        throw failure({error, std::generic_category()});
    }
    const auto written = ::write(fd, revision.data(), revision.size());
    int error = written < 0 ? errno : (static_cast<size_t>(written) == revision.size() ? 0 : EIO);
    if (::close(fd) != 0 && !error) error = errno;
    if (!error && ::renameat(dir, temp.c_str(), dir, "main") != 0) error = errno;
    if (error) ::unlinkat(dir, temp.c_str(), 0);
    ::close(dir);
    if (error) throw failure({error, std::generic_category()});
#endif
}

fs::path active_snapshot_path(const fs::path& model_cache_path) {
    std::string ref = read_ref_main(model_cache_path);
    if (ref.empty()) {
        return fs::path();
    }
    fs::path snapshot_path = model_cache_path / "snapshots" / ref;
    return lemon::backends::hf_cache::exists(snapshot_path) ? snapshot_path : fs::path();
}

std::string active_snapshot_or_cache_path(const std::string& model_cache_path) {
    fs::path root = utils::path_from_utf8(model_cache_path);
    fs::path snapshot = active_snapshot_path(root);
    if (!snapshot.empty() && hf_cache::exists(snapshot)) {
        return utils::path_to_utf8(snapshot);
    }
    return model_cache_path;
}

std::string repo_id_to_cache_dir_name(const std::string& repo_id,
                                      const std::string& registry_source) {
    return registry_repo_cache_dir_name(repo_id,
        parse_remote_registry_source(registry_source));
}

} // namespace hf_cache
} // namespace backends
} // namespace lemon
