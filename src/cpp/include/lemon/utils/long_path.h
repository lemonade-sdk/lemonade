#pragma once

#include <chrono>
#include <filesystem>
#include <system_error>
#include <thread>

namespace lemon {
namespace utils {

// Absolute, dot-dot resolved, platform separators.
inline std::filesystem::path normalized_absolute(const std::filesystem::path& path) {
    std::error_code ec;
    std::filesystem::path absolute = std::filesystem::absolute(path, ec);
    if (ec) {
        absolute = path;
    }
    return absolute.lexically_normal().make_preferred();
}

// Windows caps an ordinary path at MAX_PATH unless the process declares
// longPathAware *and* the machine sets LongPathsEnabled; the extended-length
// prefix needs neither. A prefixed path goes only to <filesystem> / Win32
// calls: a command line or a client response takes the prefix literally.
#ifdef _WIN32
inline std::filesystem::path long_path(const std::filesystem::path& path) {
    static const std::wstring kPrefix = L"\\\\?\\";
    if (path.native().rfind(kPrefix, 0) == 0) {
        return path;
    }

    const std::wstring native = normalized_absolute(path).native();
    // The extended UNC form; the ordinary prefix reads as a server named "?".
    if (native.rfind(L"\\\\", 0) == 0) {
        return std::filesystem::path(kPrefix + L"UNC" + native.substr(1));
    }
    return std::filesystem::path(kPrefix + native);
}
#else
inline std::filesystem::path long_path(const std::filesystem::path& path) {
    return path;
}
#endif

inline void remove_all_long(const std::filesystem::path& dir, std::error_code& ec) {
    ec.clear();
    std::filesystem::remove_all(long_path(dir), ec);
}

// On Windows, antivirus scanning or indexing can briefly lock files after they
// were written, so a removal that fails is tried again.
inline void remove_all_retrying(const std::filesystem::path& dir, std::error_code& ec) {
    remove_all_long(dir, ec);
#ifdef _WIN32
    for (int attempt = 0; ec && attempt < 4; ++attempt) {
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
        remove_all_long(dir, ec);
    }
#endif
}

}  // namespace utils
}  // namespace lemon
