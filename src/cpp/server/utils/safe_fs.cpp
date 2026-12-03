#include <lemon/utils/safe_fs.h>
#include <lemon/utils/path_utils.h>

#include "safe_fs_detail.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <stdexcept>
#include <string>

#ifdef _WIN32
#include <windows.h>
#include <Shlobj.h>
#else
#include <cerrno>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#ifdef __APPLE__
#include <sys/param.h>
#endif
#endif

namespace lemon {
namespace utils {

#ifdef _WIN32
bool safe_exists(const std::filesystem::path& path) {
    return GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES;
}

bool safe_is_directory(const std::filesystem::path& path) {
    DWORD attrs = GetFileAttributesW(path.c_str());
    return attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY);
}

void ensure_create_directories(const std::filesystem::path& path) {
    if (path.empty()) return;
    if (safe_is_directory(path)) return;
    if (safe_exists(path)) {
        throw std::runtime_error("Cannot create directory; a non-directory already exists at '" +
                                 path_to_utf8(path) + "'");
    }
    std::error_code ec;
    std::filesystem::create_directories(path, ec);
    if (!ec) return;
    // SHCreateDirectoryExW succeeds where create_directories reports an
    // untrusted mount point for a symlink crossing volumes.
    std::wstring wpath = path.wstring();
    DWORD result = SHCreateDirectoryExW(NULL, wpath.c_str(), NULL);
    if (result != ERROR_SUCCESS && result != ERROR_ALREADY_EXISTS) {
        char error_msg[256];
        FormatMessageA(
            FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
            nullptr,
            result,
            0,
            error_msg,
            sizeof(error_msg),
            nullptr
        );
        std::string desc = error_msg[0] ? error_msg : "unknown error";
        throw std::runtime_error("Failed to create directory '" + path_to_utf8(path) +
                                 "': " + desc);
    }
}
#else
bool safe_exists(const std::filesystem::path& path) {
    std::error_code ec;
    return std::filesystem::exists(path, ec);
}

bool safe_is_directory(const std::filesystem::path& path) {
    std::error_code ec;
    return std::filesystem::is_directory(path, ec);
}

void ensure_create_directories(const std::filesystem::path& path) {
    if (path.empty()) return;
    if (safe_is_directory(path)) return;
    if (safe_exists(path)) {
        throw std::runtime_error("Cannot create directory; a non-directory already exists at '" +
                                 path_to_utf8(path) + "'");
    }
    std::error_code ec;
    std::filesystem::create_directories(path, ec);
    if (ec) {
        throw std::runtime_error("Failed to create directory '" + path_to_utf8(path) +
                                 "': " + ec.message());
    }
}
#endif

std::error_code probe_directory_writable(const std::filesystem::path& dir) {
    const auto tick = std::chrono::steady_clock::now().time_since_epoch().count();
#ifdef _WIN32
    const std::filesystem::path probe =
        dir / (".lemonade-write-probe-" + std::to_string(GetCurrentProcessId()) + "-" +
               std::to_string(tick));
    HANDLE handle = CreateFileW(probe.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW,
                                FILE_ATTRIBUTE_TEMPORARY | FILE_ATTRIBUTE_HIDDEN |
                                    FILE_FLAG_DELETE_ON_CLOSE,
                                nullptr);
    if (handle == INVALID_HANDLE_VALUE) {
        return std::error_code(static_cast<int>(GetLastError()), std::system_category());
    }
    const char byte = 0;
    DWORD written = 0;
    std::error_code result;
    if (!WriteFile(handle, &byte, 1, &written, nullptr) || written != 1) {
        result = std::error_code(static_cast<int>(GetLastError()), std::system_category());
    }
    CloseHandle(handle);
    return result;
#else
    const std::filesystem::path probe =
        dir / (".lemonade-write-probe-" + std::to_string(getpid()) + "-" +
               std::to_string(tick));
    const int fd = ::open(probe.c_str(), O_WRONLY | O_CREAT | O_EXCL, 0600);
    if (fd < 0) {
        return std::error_code(errno, std::generic_category());
    }
    const char byte = 0;
    std::error_code result;
    if (::write(fd, &byte, 1) != 1) {
        result = std::error_code(errno, std::generic_category());
    }
    ::close(fd);
    ::unlink(probe.c_str());
    return result;
#endif
}

std::filesystem::path long_path(const std::filesystem::path& path) {
#ifdef _WIN32
    static const std::wstring kPrefix = L"\\\\?\\";
    if (path.native().rfind(kPrefix, 0) == 0) {
        return path;
    }
    // The prefix turns off Win32 normalization, so the path is normalized here.
    std::error_code ec;
    std::filesystem::path absolute = std::filesystem::absolute(path, ec);
    if (ec) absolute = path;
    const std::wstring native = absolute.lexically_normal().make_preferred().native();
    // \\server\share has to take the UNC form; prefixing it as-is would
    // produce \\?\\\server, which Windows rejects.
    if (native.rfind(L"\\\\", 0) == 0) {
        return std::filesystem::path(kPrefix + L"UNC" + native.substr(1));
    }
    return std::filesystem::path(kPrefix + native);
#else
    return path;
#endif
}

bool path_inside(const std::filesystem::path& path, const std::filesystem::path& root) {
    if (path.empty() || root.empty()) return false;
    std::error_code ec;
    const std::filesystem::path actual = std::filesystem::weakly_canonical(path, ec);
    if (ec) return false;
    const std::filesystem::path base = std::filesystem::weakly_canonical(root, ec);
    if (ec) return false;
    const std::filesystem::path relative = actual.lexically_relative(base);
    return !relative.empty() && *relative.begin() != std::filesystem::path("..");
}

bool path_inside_lexically(const std::filesystem::path& path, const std::filesystem::path& root) {
    if (path.empty() || root.empty()) return false;
    const std::filesystem::path relative = path.lexically_relative(root);
    return !relative.empty() && !relative.is_absolute() &&
           *relative.begin() != std::filesystem::path("..");
}

namespace detail {

std::error_code read_opened_file_inside(NativeFile file, const std::filesystem::path& root,
                                        std::size_t max_bytes, std::string& contents) {
    contents.clear();
    std::error_code ec;
    const std::filesystem::path base = std::filesystem::canonical(root, ec);
    if (ec) return ec;
    const std::error_code refused = std::make_error_code(std::errc::permission_denied);
    const std::error_code result = [&]() -> std::error_code {
#ifdef _WIN32
        const HANDLE handle = file;
        BY_HANDLE_FILE_INFORMATION info{};
        if (!GetFileInformationByHandle(handle, &info)) {
            return std::error_code(static_cast<int>(GetLastError()), std::system_category());
        }
        if (GetFileType(handle) != FILE_TYPE_DISK ||
            (info.dwFileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY)) ||
            info.nNumberOfLinks != 1) {
            return refused;
        }
        std::wstring opened(MAX_PATH, L'\0');
        DWORD length = GetFinalPathNameByHandleW(handle, opened.data(),
                                                 static_cast<DWORD>(opened.size()), FILE_NAME_NORMALIZED);
        if (length >= opened.size()) {
            opened.resize(length);
            length = GetFinalPathNameByHandleW(handle, opened.data(),
                                               static_cast<DWORD>(opened.size()), FILE_NAME_NORMALIZED);
        }
        if (length == 0 || length >= opened.size()) return refused;
        opened.resize(length);
        // The path must still name the opened file, and as its only link.
        HANDLE named = CreateFileW(opened.c_str(), FILE_READ_ATTRIBUTES,
                                   FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                                   OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
        if (named == INVALID_HANDLE_VALUE) return refused;
        BY_HANDLE_FILE_INFORMATION named_info{};
        const bool same = GetFileInformationByHandle(named, &named_info) &&
                          named_info.dwVolumeSerialNumber == info.dwVolumeSerialNumber &&
                          named_info.nFileIndexHigh == info.nFileIndexHigh &&
                          named_info.nFileIndexLow == info.nFileIndexLow &&
                          named_info.nNumberOfLinks == 1;
        CloseHandle(named);
        if (!same) return refused;
        // std::filesystem::canonical drops the \\?\ prefix, so the root has none to match.
        if (opened.rfind(L"\\\\?\\UNC\\", 0) == 0) {
            opened = L"\\\\" + opened.substr(8);
        } else if (opened.rfind(L"\\\\?\\", 0) == 0) {
            opened.erase(0, 4);
        }
        if (!path_inside_lexically(opened, base)) return refused;
        const std::uint64_t size =
            (static_cast<std::uint64_t>(info.nFileSizeHigh) << 32) | info.nFileSizeLow;
        if (size > max_bytes) return std::make_error_code(std::errc::file_too_large);
        contents.resize(static_cast<std::size_t>(size));
        std::size_t total = 0;
        while (total < contents.size()) {
            const DWORD want = static_cast<DWORD>((std::min)(contents.size() - total,
                                                             std::size_t{1} << 30));
            DWORD got = 0;
            if (!ReadFile(handle, contents.data() + total, want, &got, nullptr)) {
                return std::error_code(static_cast<int>(GetLastError()), std::system_category());
            }
            if (got == 0) break;
            total += got;
        }
        contents.resize(total);
        return {};
#else
        const int fd = file;
        struct stat st {};
        if (::fstat(fd, &st) != 0) return std::error_code(errno, std::generic_category());
        if (!S_ISREG(st.st_mode) || st.st_nlink != 1) return refused;
#ifdef __APPLE__
        char opened[MAXPATHLEN];
        if (::fcntl(fd, F_GETPATH, opened) == -1) {
            return std::error_code(errno, std::generic_category());
        }
#else
        std::error_code link_ec;
        const std::filesystem::path opened =
            std::filesystem::read_symlink("/proc/self/fd/" + std::to_string(fd), link_ec);
        if (link_ec) return link_ec;
        // An unlinked entry reads back as "<path> (deleted)"; a file really named so is refused too.
        const std::string& opened_name = opened.native();
        const std::string deleted = " (deleted)";
        if (opened_name.size() >= deleted.size() &&
            opened_name.compare(opened_name.size() - deleted.size(), deleted.size(), deleted) == 0) {
            return refused;
        }
#endif
        if (!path_inside_lexically(opened, base)) return refused;
        // The path must still name the opened file as its only link: an entry unlinked since
        // the open names nothing or another file, and a link made since shows in st_nlink.
        struct stat named {};
        if (::lstat(std::filesystem::path(opened).c_str(), &named) != 0 ||
            named.st_dev != st.st_dev || named.st_ino != st.st_ino || named.st_nlink != 1) {
            return refused;
        }
        if (static_cast<std::uintmax_t>(st.st_size) > max_bytes) {
            return std::make_error_code(std::errc::file_too_large);
        }
        contents.resize(static_cast<std::size_t>(st.st_size));
        std::size_t total = 0;
        while (total < contents.size()) {
            const ssize_t got = ::read(fd, contents.data() + total, contents.size() - total);
            if (got < 0 && errno == EINTR) continue;
            if (got < 0) return std::error_code(errno, std::generic_category());
            if (got == 0) break;
            total += static_cast<std::size_t>(got);
        }
        contents.resize(total);
        return {};
#endif
    }();
    if (result) contents.clear();
    return result;
}

}  // namespace detail

std::error_code read_file_inside(const std::filesystem::path& path,
                                 const std::filesystem::path& root, std::size_t max_bytes,
                                 std::string& contents) {
    contents.clear();
#ifdef _WIN32
    // FILE_FLAG_OPEN_REPARSE_POINT opens a symlink or junction itself, so the check below rejects it.
    HANDLE handle = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                                FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (handle == INVALID_HANDLE_VALUE) {
        return std::error_code(static_cast<int>(GetLastError()), std::system_category());
    }
    struct HandleGuard {
        HANDLE handle;
        ~HandleGuard() { CloseHandle(handle); }
    } handle_guard{handle};
    return detail::read_opened_file_inside(handle, root, max_bytes, contents);
#else
    // O_NONBLOCK keeps a FIFO swapped in after an earlier check from blocking the open.
    const int fd = ::open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) return std::error_code(errno, std::generic_category());
    struct FdGuard {
        int fd;
        ~FdGuard() { ::close(fd); }
    } fd_guard{fd};
    return detail::read_opened_file_inside(fd, root, max_bytes, contents);
#endif
}

bool is_safe_path_component(const std::string& name) {
    // 255 is the longest name any supported filesystem holds.
    if (name.empty() || name.size() > 255 || name == "." || name == "..") {
        return false;
    }
    for (const char raw : name) {
        const unsigned char c = static_cast<unsigned char>(raw);
        if (raw == '/' || raw == '\\' || raw == ':' || c < 0x20 || c == 0x7f) {
            return false;
        }
    }
    return true;
}

bool is_safe_relative_path(const std::string& path) {
    if (path.empty()) {
        return false;
    }
    std::size_t start = 0;
    while (true) {
        const std::size_t separator = path.find_first_of("/\\", start);
        const std::size_t length =
            separator == std::string::npos ? std::string::npos : separator - start;
        if (!is_safe_path_component(path.substr(start, length))) {
            return false;
        }
        if (separator == std::string::npos) {
            return true;
        }
        start = separator + 1;
    }
}

}  // namespace utils
}  // namespace lemon
