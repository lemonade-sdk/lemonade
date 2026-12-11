// Build: cmake --build --preset default --target test_npu_access_denied
// Run:   ctest --test-dir build -R '^NpuAccessDeniedTest$' --output-on-failure

#include <cerrno>
#include <filesystem>
#include <iostream>
#include <string>
#include <system_error>

#ifndef _WIN32
#include <fstream>
#include <map>
#include <random>
#endif

#include <lemon/config_file.h>
#include <lemon/runtime_config.h>
#include <lemon/system_info.h>

#include "system_info_utils.h"

using lemon::json;
using lemon::system_info_detail::detect_npu_arch_linux;
using lemon::system_info_detail::NpuDetection;
using lemon::system_info_detail::NpuOpenResult;

namespace fs = std::filesystem;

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

#ifndef _WIN32

// A throwaway /sys/class/accel, /dev/accel and /sys/bus/pci/devices, so detection
// runs with no NPU present. Opening a device node goes through `results`.
class FakeAccel {
public:
    FakeAccel() {
        root_ = fs::temp_directory_path() /
                ("lemonade-npu-detect-" + std::to_string(std::random_device{}()));
        fs::create_directories(sysfs());
        fs::create_directories(dev());
        fs::create_directories(pci());
        fs::create_directories(root_ / "drivers" / "amdxdna");
        fs::create_directories(root_ / "drivers" / "other");
    }
    ~FakeAccel() {
        std::error_code ec;
        fs::remove_all(root_, ec);
    }

    fs::path sysfs() const { return root_ / "sys" / "class" / "accel"; }
    fs::path dev() const { return root_ / "dev" / "accel"; }
    fs::path pci() const { return root_ / "sys" / "bus" / "pci" / "devices"; }

    void add_node(const std::string& name, NpuOpenResult result, const std::string& driver = "amdxdna",
                  bool with_dev = true) {
        fs::create_directories(sysfs() / name / "device");
        fs::create_symlink(root_ / "drivers" / driver, sysfs() / name / "device" / "driver");
        if (with_dev) {
            std::ofstream(dev() / name) << "";
        }
        results[(dev() / name).string()] = result;
    }

    NpuDetection detect() {
        return detect_npu_arch_linux(sysfs(), dev(), pci(), [this](const fs::path& device) {
            ++opens;
            return results.at(device.string());
        });
    }

    std::map<std::string, NpuOpenResult> results;
    int opens = 0;

private:
    fs::path root_;
};

NpuOpenResult opened(uint32_t cols) {
    NpuOpenResult result;
    result.cols = cols;
    return result;
}

NpuOpenResult failed(int err) {
    NpuOpenResult result;
    result.open_errno = err;
    return result;
}

void test_detect_eacces() {
    FakeAccel accel;
    accel.add_node("accel0", failed(EACCES));
    const NpuDetection d = accel.detect();
    check(d.family.empty(), "EACCES: no family");
    check(d.access_denied, "EACCES: access denied");
    check(d.access_errno == EACCES, "EACCES: errno recorded");
    check(d.denied_device == (accel.dev() / "accel0").string(), "EACCES: denied device recorded");
}

void test_detect_eperm() {
    FakeAccel accel;
    accel.add_node("accel0", failed(EPERM));
    const NpuDetection d = accel.detect();
    check(d.family.empty(), "EPERM: no family");
    check(d.access_denied, "EPERM: access denied");
    check(d.access_errno == EPERM, "EPERM: errno recorded");
}

void test_detect_other_errno_is_not_access_denied() {
    FakeAccel accel;
    accel.add_node("accel0", failed(ENODEV));
    const NpuDetection d = accel.detect();
    check(d.family.empty() && !d.access_denied, "ENODEV: neither found nor access denied");
}

void test_detect_success() {
    FakeAccel accel;
    accel.add_node("accel0", opened(8));
    const NpuDetection d = accel.detect();
    check(d.family == "XDNA2", "success: XDNA2 detected");
    check(!d.access_denied && d.access_errno == 0, "success: no access error");
}

void test_detect_incompatible_npu() {
    FakeAccel accel;
    accel.add_node("accel0", opened(4));
    const NpuDetection d = accel.detect();
    check(d.family.empty() && !d.access_denied, "4 columns, no XDNA2 PCI ID: not detected, no access error");
}

void test_detect_pci_fallback() {
    FakeAccel accel;
    accel.add_node("accel0", opened(0));
    const fs::path npu = accel.pci() / "0000:c6:00.1";
    fs::create_directories(npu);
    std::ofstream(npu / "class") << "0x118000\n";
    std::ofstream(npu / "vendor") << "0x1022\n";
    std::ofstream(npu / "device") << "0x17f0\n";
    std::ofstream(npu / "revision") << "0x10\n";
    const NpuDetection d = accel.detect();
    check(d.family == "XDNA2" && !d.access_denied, "column query failed, XDNA2 PCI ID: XDNA2 detected");
}

void test_detect_ignores_other_drivers() {
    FakeAccel accel;
    accel.add_node("accel0", failed(EACCES), "other");
    const NpuDetection d = accel.detect();
    check(accel.opens == 0, "non-amdxdna node: never opened");
    check(d.family.empty() && !d.access_denied, "non-amdxdna node: nothing reported");
}

void test_detect_mixed_ok_wins() {
    for (const auto& [denied, ok] : {std::pair<std::string, std::string>{"accel0", "accel1"},
                                     std::pair<std::string, std::string>{"accel1", "accel0"}}) {
        FakeAccel accel;
        accel.add_node(denied, failed(EACCES));
        accel.add_node(ok, opened(8));
        const NpuDetection d = accel.detect();
        check(d.family == "XDNA2", "mixed (" + denied + " denied): XDNA2 detected");
        check(!d.access_denied && d.access_errno == 0 && d.denied_device.empty(),
              "mixed (" + denied + " denied): no access error");
    }
}

void test_detect_denied_plus_incompatible_reports_denied() {
    FakeAccel accel;
    accel.add_node("accel0", failed(EPERM));
    accel.add_node("accel1", opened(4));
    const NpuDetection d = accel.detect();
    check(d.family.empty() && d.access_denied && d.access_errno == EPERM,
          "denied + incompatible: access denied reported");
}

void test_detect_missing_device_node() {
    FakeAccel accel;
    accel.add_node("accel0", opened(8), "amdxdna", false);
    const NpuDetection d = accel.detect();
    check(accel.opens == 0, "missing /dev node: never opened");
    check(d.family.empty() && !d.access_denied, "missing /dev node: nothing detected");
    check(d.missing_devices.size() == 1 && d.missing_devices[0] == (accel.dev() / "accel0").string(),
          "missing /dev node: reported as missing");
}

void test_detect_does_not_leak_between_calls() {
    FakeAccel accel;
    accel.add_node("accel0", failed(EACCES));
    check(accel.detect().access_denied, "first call: access denied");
    accel.results[(accel.dev() / "accel0").string()] = opened(8);
    const NpuDetection d = accel.detect();
    check(d.family == "XDNA2" && !d.access_denied, "second call after access is granted: clean result");

    FakeAccel empty;
    const NpuDetection none = empty.detect();
    check(none.family.empty() && !none.access_denied && none.missing_devices.empty(),
          "call with no NPU after a denied call: clean result");
}

#endif

void test_detect_without_accel_class() {
    const NpuDetection d = detect_npu_arch_linux(
        fs::path("/nonexistent-lemonade-accel"), fs::path("/nonexistent-lemonade-dev"),
        fs::path("/nonexistent-lemonade-pci"), [](const fs::path&) { return NpuOpenResult{}; });
    check(d.family.empty() && !d.access_denied, "no accel class: nothing detected");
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
#ifndef _WIN32
    test_detect_eacces();
    test_detect_eperm();
    test_detect_other_errno_is_not_access_denied();
    test_detect_success();
    test_detect_incompatible_npu();
    test_detect_pci_fallback();
    test_detect_ignores_other_drivers();
    test_detect_mixed_ok_wins();
    test_detect_denied_plus_incompatible_reports_denied();
    test_detect_missing_device_node();
    test_detect_does_not_leak_between_calls();
#endif
    test_detect_without_accel_class();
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
