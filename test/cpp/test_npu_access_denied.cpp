// Build: cmake --build --preset default --target test_npu_access_denied
// Run:   ctest --test-dir build -R '^NpuAccessDeniedTest$' --output-on-failure

#include <iostream>
#include <string>

#include <lemon/config_file.h>
#include <lemon/runtime_config.h>
#include <lemon/system_info.h>

using lemon::json;

namespace {

int failures = 0;

void check(bool condition, const std::string& message) {
    if (condition) {
        std::cout << "[ok] " << message << std::endl;
    } else {
        std::cerr << "[FAIL] " << message << std::endl;
        ++failures;
    }
}

#if (defined(_WIN32) || defined(__linux__)) && (defined(__x86_64__) || defined(_M_X64))

class ScopedRuntimeConfig {
public:
    explicit ScopedRuntimeConfig(lemon::RuntimeConfig* config)
        : previous_(lemon::RuntimeConfig::global()) {
        lemon::RuntimeConfig::set_global(config);
    }
    ~ScopedRuntimeConfig() { lemon::RuntimeConfig::set_global(previous_); }

private:
    lemon::RuntimeConfig* previous_;
};

class TestSystemInfo final : public lemon::SystemInfo {
public:
    lemon::CPUInfo get_cpu_device() override { return {}; }
    lemon::GPUInfo get_amd_igpu_device() override { return {}; }
    std::vector<lemon::GPUInfo> get_amd_dgpu_devices() override { return {}; }
    std::vector<lemon::GPUInfo> get_nvidia_gpu_devices() override { return {}; }
    lemon::NPUInfo get_npu_device() override { return {}; }
};

json devices_with_npu(json npu) {
    return {
        {"cpu", {{"name", "AMD Ryzen AI 9 HX 370"}, {"available", true}, {"family", "x86_64"}}},
        {"amd_npu", npu},
    };
}

json flm_npu_status(const json& devices) {
    json config_json = lemon::ConfigFile::base_defaults();
    lemon::RuntimeConfig config(config_json);
    ScopedRuntimeConfig scope(&config);
    TestSystemInfo system_info;
    const json recipes = system_info.build_recipes_info(devices);
    if (!recipes.contains("flm")) return json::object();
    return recipes["flm"]["backends"].value("npu", json::object());
}

void test_permission_denied_npu_reports_access_problem() {
    const json npu = flm_npu_status(devices_with_npu({
        {"name", "AMD Ryzen AI 9 HX 370"},
        {"available", true},
        {"family", ""},
        {"error", "NPU present but not accessible (permission denied)"},
    }));
    check(npu.value("state", "") == "unsupported", "permission denied: flm npu is unsupported");
    check(npu.value("message", "") == "NPU present but permission denied",
          "permission denied: message says the NPU is present but not accessible (got '" +
              npu.value("message", "") + "')");
}

void test_missing_npu_still_requires_xdna2() {
    const json npu = flm_npu_status(devices_with_npu({
        {"name", "None"},
        {"available", false},
        {"family", ""},
    }));
    check(npu.value("state", "") == "unsupported", "no NPU: flm npu is unsupported");
    check(npu.value("message", "").find("Requires") == 0,
          "no NPU: message is the generic family requirement (got '" + npu.value("message", "") + "')");
}

#endif

}  // namespace

int main() {
#if (defined(_WIN32) || defined(__linux__)) && (defined(__x86_64__) || defined(_M_X64))
    test_permission_denied_npu_reports_access_problem();
    test_missing_npu_still_requires_xdna2();
#else
    std::cout << "[skip] FLM NPU backend is only offered on x86_64 Windows and Linux" << std::endl;
#endif
    if (failures != 0) {
        std::cerr << failures << " failure(s)" << std::endl;
        return 1;
    }
    return 0;
}
