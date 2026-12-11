// Standalone test for lemon::utils::long_path and the install paths that use
// it: a tree the server cannot walk is an install that neither completes nor
// clears for a retry.
//
// Compile with:
//   g++ -std=c++17 -I src/cpp/include test/cpp/test_long_path.cpp -o long_path_test
//   cl /std:c++17 /EHsc /I src/cpp/include test/cpp/test_long_path.cpp

#include "lemon/backends/install_staging.h"
#include "lemon/utils/long_path.h"

#include <cstdio>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <string>

namespace fs = std::filesystem;
using lemon::backends::commit_staged_install;
using lemon::backends::find_executable_in_dir;
using lemon::utils::long_path;
using lemon::utils::remove_all_long;

struct TestResult {
    int passed = 0;
    int failed = 0;

    void check(bool cond, const std::string& name) {
        if (cond) {
            printf("[PASS] %s\n", name.c_str());
            ++passed;
        } else {
            printf("[FAIL] %s\n", name.c_str());
            ++failed;
        }
    }
};

static fs::path make_temp_root(const std::string& tag) {
    static int counter = 0;
    fs::path root = fs::temp_directory_path() / ("long_path_test_" + tag + "_");
    root += std::to_string(std::hash<std::string>{}(
        std::to_string(std::time(nullptr)) + tag + std::to_string(counter++)));
    fs::create_directories(long_path(root));
    return root;
}

// Written the way an extractor would leave it; the helpers under test still
// have to reach the tree on their own.
static void write_file(const fs::path& p, const std::string& contents) {
    fs::create_directories(long_path(p.parent_path()));
    std::ofstream f(long_path(p));
    f << contents;
}

// Nesting that carries a leaf past MAX_PATH even from a short temp root.
constexpr int kDeepLevels = 8;
const std::string kDeepComponent = "hipdnn_plugins_heuristics_uuid_dir";
const std::string kBinary = "thenoise.bat";
const std::string kLongPrefix = "\\\\?\\";

static fs::path deep_tree(const fs::path& root) {
    fs::path deep = root;
    for (int level = 0; level < kDeepLevels; ++level) {
        deep /= kDeepComponent + std::to_string(level);
    }
    return deep;
}

// A shorter root would quietly turn every case below back into a plain one.
static void expect_past_max_path(TestResult& r, const fs::path& leaf) {
    r.check(leaf.string().size() > 260,
            "fixture leaf exceeds MAX_PATH (" + std::to_string(leaf.string().size()) + " chars)");
}

static void test_long_path_shape(TestResult& r) {
#ifdef _WIN32
    const auto spelled = [](const std::wstring& in) { return long_path(fs::path(in)).native(); };
    r.check(spelled(LR"(C:\lemonade\rocm)") == LR"(\\?\C:\lemonade\rocm)", "absolute path");
    r.check(spelled(LR"(\\?\C:\lemonade\rocm)") == LR"(\\?\C:\lemonade\rocm)",
            "an extended path is left as written");
    r.check(long_path(long_path(LR"(C:\lemonade\rocm)")) == long_path(LR"(C:\lemonade\rocm)"),
            "prefixing is idempotent");
    r.check(spelled(LR"(C:\lemonade\old\..\rocm)") == LR"(\\?\C:\lemonade\rocm)",
            "a parent reference is collapsed");
    r.check(spelled(LR"(C:/lemonade/rocm)") == LR"(\\?\C:\lemonade\rocm)",
            "separators become backslashes");
    r.check(spelled(LR"(\\server\share\rocm)") == LR"(\\?\UNC\server\share\rocm)",
            "UNC path");
#else
    const fs::path p = "/home/user/.cache/lemonade/bin/thenoise/rocm";
    r.check(long_path(p) == p, "no prefix is added off Windows");
    r.check(long_path("rocm/../bin") == "rocm/../bin", "nothing is normalized off Windows");
#endif
}

// find_executable_in_dir reaches past MAX_PATH and hands back the caller's own
// spelling of what it found.
static void test_find_executable_past_max_path(TestResult& r) {
    const fs::path root = make_temp_root("find");
    const fs::path install = root / "rocm";
    const fs::path exe = deep_tree(install) / kBinary;
    write_file(exe, "@echo off");
    expect_past_max_path(r, exe);

    const std::string found = find_executable_in_dir(install.string(), kBinary);
    r.check(found == exe.string(), "binary past MAX_PATH is found at its own-spelling path");
    r.check(found.find(kLongPrefix) == std::string::npos, "no prefix in the result");
    r.check(find_executable_in_dir(install.string(), "absent").empty(),
            "an absent binary is still reported absent");

    std::error_code ec;
    remove_all_long(root, ec);
}

// Updating a deep install swaps it and leaves neither staging nor backup.
static void test_commit_staged_install_past_max_path(TestResult& r) {
    const fs::path root = make_temp_root("swap");
    const fs::path install_dir = root / "rocm";
    const fs::path staging_dir = root / "rocm.staging";
    write_file(deep_tree(staging_dir) / kBinary, "NEW");
    write_file(deep_tree(staging_dir) / "heuristic.json", "{}");
    expect_past_max_path(r, deep_tree(staging_dir) / kBinary);

    std::string exe;
    bool threw = false;
    try {
        exe = commit_staged_install(staging_dir.string(), install_dir.string(), kBinary);
    } catch (const std::exception& e) {
        threw = true;
        printf("       threw: %s\n", e.what());
    }

    r.check(!threw, "swap of a tree past MAX_PATH does not throw");
    r.check(exe == (deep_tree(install_dir) / kBinary).string(),
            "swap returns the installed binary path");
    std::error_code ec;
    r.check(fs::exists(long_path(deep_tree(install_dir) / "heuristic.json"), ec),
            "deep payload is promoted");
    r.check(!fs::exists(long_path(staging_dir), ec), "staging dir consumed by the rename");
    r.check(!fs::exists(long_path(install_dir.string() + ".old"), ec), "no .old backup left behind");

    remove_all_long(root, ec);
}

// The pre-extract clear of a stale staging tree is what blocks every retry
// once the tree outgrows MAX_PATH.
static void test_remove_all_long_clears_deep_tree(TestResult& r) {
    const fs::path root = make_temp_root("clear");
    const fs::path staging = root / "rocm.staging";
    const fs::path leaf = deep_tree(staging) / "heuristic.json";
    write_file(leaf, "{}");
    write_file(deep_tree(staging) / "bin" / "amdhip64.dll", "x");
    expect_past_max_path(r, leaf);

    std::error_code ec;
    remove_all_long(staging, ec);
    r.check(!ec, "removing a tree past MAX_PATH reports no error");
    r.check(!fs::exists(long_path(staging), ec), "tree past MAX_PATH is gone");

    remove_all_long(root, ec);
}

int main() {
    TestResult r;
    printf("=== long path tests ===\n");
    test_long_path_shape(r);
    test_find_executable_past_max_path(r);
    test_commit_staged_install_past_max_path(r);
    test_remove_all_long_clears_deep_tree(r);
    printf("\n%d passed, %d failed\n", r.passed, r.failed);
    return r.failed == 0 ? 0 : 1;
}
