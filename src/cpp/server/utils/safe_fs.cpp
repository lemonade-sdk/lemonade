#include <lemon/utils/safe_fs.h>
#include <lemon/utils/path_utils.h>

#include <chrono>
#include <stdexcept>
#include <string>

#ifdef _WIN32
#include <windows.h>
#include <Shlobj.h>
#else
#include <cerrno>
#include <fcntl.h>
#include <unistd.h>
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

std::FILE* open_private_file(const std::filesystem::path& path, const char* mode) {
#ifdef _WIN32
    const std::string flagged = std::string(mode) + "N";
    const std::wstring wide_mode(flagged.begin(), flagged.end());
    return _wfopen(path.c_str(), wide_mode.c_str());
#else
    return std::fopen(path.c_str(), mode);
#endif
}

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
