// Checks observable behavior (directories exist, files open) rather than the
// encoding of individual strings, so a typed fs::path refactor can change the
// representation without invalidating the test.

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <utility>

#include <lemon/utils/path_utils.h>

#ifdef _WIN32
#include <windows.h>
#endif

namespace fs = std::filesystem;

static int passed = 0;
static int failed = 0;

static void check(bool cond, const std::string& desc) {
    if (cond) {
        std::printf("[PASS] %s\n", desc.c_str());
        ++passed;
    } else {
        std::printf("[FAIL] %s\n", desc.c_str());
        ++failed;
    }
}

#ifdef __linux__
// get_runtime_dir() resolves XDG_RUNTIME_DIR on Linux; point it at a scratch
// directory so the check does not depend on the runner's session setup.
class ScopedEnvVar {
public:
    ScopedEnvVar(std::string name, std::string value) : name_(std::move(name)) {
        const char* old = std::getenv(name_.c_str());
        if (old) {
            had_old_value_ = true;
            old_value_ = old;
        }
        setenv(name_.c_str(), value.c_str(), 1);
    }

    ~ScopedEnvVar() {
        if (had_old_value_) {
            setenv(name_.c_str(), old_value_.c_str(), 1);
        } else {
            unsetenv(name_.c_str());
        }
    }

private:
    std::string name_;
    std::string old_value_;
    bool had_old_value_ = false;
};
#elif defined(_WIN32)
// SetEnvironmentVariableW updates the Win32 environment that GetTempPathW
// reads; the CRT's own copy of the environment is separate.
class ScopedEnvVarW {
public:
    ScopedEnvVarW(const wchar_t* name, const std::wstring& value) : name_(name) {
        DWORD len = GetEnvironmentVariableW(name_.c_str(), nullptr, 0);
        if (len > 0) {
            had_old_value_ = true;
            old_value_.resize(len);
            GetEnvironmentVariableW(name_.c_str(), old_value_.data(), len);
            old_value_.resize(len - 1);
        }
        SetEnvironmentVariableW(name_.c_str(), value.c_str());
    }

    ~ScopedEnvVarW() {
        SetEnvironmentVariableW(name_.c_str(), had_old_value_ ? old_value_.c_str() : nullptr);
    }

    ScopedEnvVarW(const ScopedEnvVarW&) = delete;
    ScopedEnvVarW& operator=(const ScopedEnvVarW&) = delete;

private:
    std::wstring name_;
    std::wstring old_value_;
    bool had_old_value_ = false;
};
#endif

static void test_non_ascii_round_trip() {
    const std::string utf8 =
        u8"Le\u00f3n-\u041b\u0435\u043c\u043e\u043d\u0430\u0434-\u00fcml\u00e4ute";
    check(lemon::utils::path_to_utf8(lemon::utils::path_from_utf8(utf8)) == utf8,
          "non-ASCII UTF-8 path round-trips through path_from_utf8/path_to_utf8");
}

static void test_non_ascii_directory_round_trip() {
    std::error_code ec;
    const fs::path root =
        fs::temp_directory_path() /
        lemon::utils::path_from_utf8(
            u8"lemonade-path-\u041f\u0443\u0442\u044c-\u00fcml\u00e4ute");
    fs::remove_all(root, ec);
    fs::create_directories(root, ec);
    check(!ec, "non-ASCII directory is created through path_from_utf8");

    const fs::path probe = root / "probe.txt";
    {
        std::ofstream out(probe);
        out << "probe\n";
        check(out.good(), "file in a non-ASCII directory opens for writing");
    }
    {
        std::ifstream in(lemon::utils::path_from_utf8(lemon::utils::path_to_utf8(probe)));
        check(in.good(), "file in a non-ASCII directory opens after a UTF-8 round-trip");
    }

    fs::remove_all(root, ec);
}

static void test_executable_dir_is_directory() {
    const fs::path exe_dir = lemon::utils::path_from_utf8(lemon::utils::get_executable_dir());
    check(fs::is_directory(exe_dir), "get_executable_dir resolves to an existing directory");
}

static void test_runtime_dir_is_directory() {
#ifdef _WIN32
    // GetTempPathW resolves TMP/TEMP; point them at a non-ASCII directory so a
    // runtime dir returned as ANSI bytes instead of UTF-8 cannot match.
    std::error_code ec;
    const fs::path scratch =
        fs::temp_directory_path() /
        lemon::utils::path_from_utf8(
            u8"lemonade-path-\u041f\u0443\u0442\u044c-\u00fcml\u00e4ute-runtime");
    fs::remove_all(scratch, ec);
    fs::create_directories(scratch, ec);
    {
        ScopedEnvVarW tmp(L"TMP", scratch.wstring());
        ScopedEnvVarW temp(L"TEMP", scratch.wstring());

        const fs::path runtime_dir = lemon::utils::path_from_utf8(lemon::utils::get_runtime_dir());
        check(fs::is_directory(runtime_dir), "get_runtime_dir resolves to an existing directory");
        std::error_code eq_ec;
        check(fs::equivalent(runtime_dir, scratch, eq_ec),
              "get_runtime_dir resolves a non-ASCII TEMP directory");
    }
    fs::remove_all(scratch, ec);
#else
#ifdef __linux__
    const fs::path runtime_root =
        fs::temp_directory_path() / "lemonade_path_utf8_runtime";
    fs::create_directories(runtime_root);
    ScopedEnvVar xdg_runtime("XDG_RUNTIME_DIR", runtime_root.string());
#endif
    const fs::path runtime_dir = lemon::utils::path_from_utf8(lemon::utils::get_runtime_dir());
    check(fs::is_directory(runtime_dir), "get_runtime_dir resolves to an existing directory");
#ifdef __linux__
    fs::remove_all(runtime_root);
#endif
#endif
}

static void test_resource_file_opens() {
    const std::string resource = lemon::utils::get_resource_path("resources/defaults.json");
    std::ifstream in(lemon::utils::path_from_utf8(resource));
    check(in.good(), "get_resource_path(\"resources/defaults.json\") can be opened");
}

int main() {
    test_non_ascii_round_trip();
    test_non_ascii_directory_round_trip();
    test_executable_dir_is_directory();
    test_runtime_dir_is_directory();
    test_resource_file_opens();

    std::printf("\n%d passed, %d failed\n", passed, failed);
    return failed == 0 ? 0 : 1;
}
