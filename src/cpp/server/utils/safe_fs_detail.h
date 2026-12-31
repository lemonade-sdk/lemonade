#pragma once

#include <cstddef>
#include <filesystem>
#include <string>
#include <system_error>

namespace lemon {
namespace utils {
namespace detail {

#ifdef _WIN32
using NativeFile = void*;
#else
using NativeFile = int;
#endif

// The checks and read behind read_file_inside(), on a file the caller has opened and
// still owns. Private to safe_fs.cpp and its test, which needs the file system changed
// between the open and the checks.
std::error_code read_opened_file_inside(NativeFile file, const std::filesystem::path& root,
                                        std::size_t max_bytes, std::string& contents);

}  // namespace detail
}  // namespace utils
}  // namespace lemon
