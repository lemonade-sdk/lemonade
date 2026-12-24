// Unit tests for the file checks behind BackendUtils::stage_therock_hip_runtime().

#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>

#include <lemon/backends/backend_utils.h>

using lemon::backends::BackendUtils;

namespace {

int g_failures = 0;

void check(bool cond, const std::string& msg) {
    if (cond) {
        std::cout << "[ok] " << msg << std::endl;
    } else {
        std::cerr << "[FAIL] " << msg << std::endl;
        ++g_failures;
    }
}

void write_file(const fs::path& path, const std::string& bytes) {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out << bytes;
}

}  // namespace

int main() {
    check(BackendUtils::is_hip_runtime_dll("amdhip64_7.dll"), "amdhip64_7.dll is staged");
    check(BackendUtils::is_hip_runtime_dll("AMDHIP64_6.DLL"), "names match case-insensitively");
    check(BackendUtils::is_hip_runtime_dll("amd_comgr_3.dll"), "amd_comgr_3.dll is staged");
    check(BackendUtils::is_hip_runtime_dll("amd_comgr.dll"), "amd_comgr.dll is staged");
    check(BackendUtils::is_hip_runtime_dll("rocm_kpack.dll"), "rocm_kpack.dll is staged");
    check(!BackendUtils::is_hip_runtime_dll("rocblas.dll"), "rocblas.dll is not staged");
    check(!BackendUtils::is_hip_runtime_dll("hipblaslt.dll"), "hipblaslt.dll is not staged");
    check(!BackendUtils::is_hip_runtime_dll("amdhip64_7.lib"), "non-DLL files are not staged");
    check(!BackendUtils::is_hip_runtime_dll("amdhip64_7.dll.bak"), "a DLL suffix must end the name");

    const fs::path dir = fs::temp_directory_path() / "lemonade_test_hip_staging";
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir);

    // Same size, different bytes: two builds that carry one file version.
    write_file(dir / "therock.dll", "runtime-build-a");
    write_file(dir / "bundled.dll", "runtime-build-b");
    write_file(dir / "copy.dll", "runtime-build-a");
    write_file(dir / "longer.dll", "runtime-build-a-and-more");
    write_file(dir / "empty_a.dll", "");
    write_file(dir / "empty_b.dll", "");
    std::string big(200000, 'x');
    write_file(dir / "big_a.dll", big);
    big.back() = 'y';
    write_file(dir / "big_b.dll", big);

    check(BackendUtils::files_identical(dir / "therock.dll", dir / "copy.dll"),
          "identical bytes compare equal");
    check(!BackendUtils::files_identical(dir / "therock.dll", dir / "bundled.dll"),
          "same-size files with different bytes differ");
    check(!BackendUtils::files_identical(dir / "therock.dll", dir / "longer.dll"),
          "files of different sizes differ");
    check(BackendUtils::files_identical(dir / "empty_a.dll", dir / "empty_b.dll"),
          "two empty files compare equal");
    check(!BackendUtils::files_identical(dir / "big_a.dll", dir / "big_b.dll"),
          "a difference past the first read buffer is found");
    check(!BackendUtils::files_identical(dir / "therock.dll", dir / "missing.dll"),
          "a missing file never compares equal");

    fs::remove_all(dir, ec);

    if (g_failures > 0) {
        std::cerr << "Total failures: " << g_failures << std::endl;
        return 1;
    }

    std::cout << "All HIP runtime staging tests passed!" << std::endl;
    return 0;
}
