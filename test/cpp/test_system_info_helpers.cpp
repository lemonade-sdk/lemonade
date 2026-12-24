// C++ coverage for the pure SystemInfo CUDA mapping and device-family matching
// helpers. These helpers are used directly by system_info.cpp, so the test covers
// the production implementation instead of a Python replica.
//
// Build: cmake --build --preset default --target test_system_info_helpers
// Run:   ctest --test-dir build -R '^SystemInfoHelpersTest$' --output-on-failure

#include "../../src/cpp/hip_probe/runtime_dll.h"
#include "platform/nvidia_metrics.h"
#include "system_info_utils.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <set>
#include <string>
#include <utility>
#include <vector>

using lemon::system_info_detail::compute_cap_to_sm;
using lemon::system_info_detail::cuda_min_driver_version;
using lemon::system_info_detail::cuda_supported_archs;
using lemon::system_info_detail::device_matches_constraint;
using lemon::system_info_detail::gfx_target_version_to_arch;
using lemon::system_info_detail::gpu_display_name;
using lemon::system_info_detail::identify_cuda_arch_from_name;
using lemon::system_info_detail::hip_index_for_pci_bus_id;
using lemon::system_info_detail::hip_visible_device;
using lemon::system_info_detail::kfd_gpu_nodes;
using lemon::system_info_detail::kfd_gpu_properties;
using lemon::system_info_detail::kfd_pci_bus_id;
using lemon::system_info_detail::linux_drm_device_assignment;
using lemon::system_info_detail::parse_hip_probe_output;
using lemon::system_info_detail::rocm_archs_for_visible_devices;
using lemon::system_info_detail::parse_linux_device_assignment;
using lemon::system_info_detail::rocm_uuid;
using lemon::system_info_detail::windows_adapter_assignment;
using lemon::system_info_detail::nvidia_driver_older_than;
using lemon::system_info_detail::nvidia_driver_version_from_windows;
using lemon::system_info_detail::rocm_device_memory_from_sysfs;

static bool expect_string(const char* name,
                          const std::string& actual,
                          const std::string& expected) {
    const bool ok = actual == expected;
    std::printf("[%s] %s\n", ok ? "PASS" : "FAIL", name);
    if (!ok) {
        std::printf("  got:  '%s'\n  want: '%s'\n",
                    actual.c_str(), expected.c_str());
    }
    return ok;
}

static bool expect_bool(const char* name, bool actual, bool expected) {
    const bool ok = actual == expected;
    std::printf("[%s] %s\n", ok ? "PASS" : "FAIL", name);
    if (!ok) {
        std::printf("  got:  %s\n  want: %s\n",
                    actual ? "true" : "false",
                    expected ? "true" : "false");
    }
    return ok;
}

static bool expect_double(const char* name, double actual, double expected) {
    const bool ok = std::fabs(actual - expected) <= 1e-9;
    std::printf("[%s] %s\n", ok ? "PASS" : "FAIL", name);
    if (!ok) std::printf("  got: %.6f, expected: %.6f\n", actual, expected);
    return ok;
}

static bool expect_membership(const char* name,
                              const std::string& arch,
                              bool expected) {
    const bool actual = cuda_supported_archs().count(arch) > 0;
    return expect_bool(name, actual, expected);
}

namespace fs = std::filesystem;

// A throwaway copy of the two world-readable sysfs trees the ROCm memory probe reads,
// so the topology walk is exercised with no GPU present.
class FakeSysfs {
public:
    explicit FakeSysfs(const std::string& tag)
        : root_(fs::temp_directory_path() / ("lemonade_sysfs_" + tag)) {
        fs::remove_all(root_);
        fs::create_directories(kfd_nodes());
        fs::create_directories(drm());
    }

    ~FakeSysfs() {
        std::error_code ec;
        fs::remove_all(root_, ec);
    }

    FakeSysfs(const FakeSysfs&) = delete;
    FakeSysfs& operator=(const FakeSysfs&) = delete;

    fs::path kfd_nodes() const { return root_ / "kfd_nodes"; }
    fs::path drm() const { return root_ / "drm"; }

    void add_node(const std::string& node_id,
                  const std::string& gfx_target_version,
                  const std::string& drm_render_minor) const {
        const fs::path node = kfd_nodes() / node_id;
        fs::create_directories(node);
        std::ofstream props(node / "properties");
        props << "cpu_cores_count 0\n"
              << "gfx_target_version " << gfx_target_version << "\n"
              << "drm_render_minor " << drm_render_minor << "\n";
    }

    void add_ids(const std::string& node_id,
                 const std::string& unique_id,
                 const std::string& domain,
                 const std::string& location_id) const {
        std::ofstream props(kfd_nodes() / node_id / "properties", std::ios::app);
        props << "unique_id " << unique_id << "\n"
              << "domain " << domain << "\n"
              << "location_id " << location_id << "\n";
    }

    void add_memory(const std::string& drm_render_minor,
                    const std::string& used,
                    const std::string& total) const {
        const fs::path device = drm() / ("renderD" + drm_render_minor) / "device";
        fs::create_directories(device);
        std::ofstream(device / "mem_info_vram_used") << used << "\n";
        std::ofstream(device / "mem_info_vram_total") << total << "\n";
    }

private:
    fs::path root_;
};

static bool expect_device_memory(const char* name,
                                 const FakeSysfs& sysfs,
                                 const std::string& arch,
                                 bool expected_found,
                                 uint64_t expected_free = 0,
                                 uint64_t expected_total = 0) {
    uint64_t free_bytes = 0;
    uint64_t total_bytes = 0;
    const bool found = rocm_device_memory_from_sysfs(
        sysfs.kfd_nodes(), sysfs.drm(), arch, free_bytes, total_bytes);

    bool ok = found == expected_found;
    if (ok && found) {
        ok = free_bytes == expected_free && total_bytes == expected_total;
    }
    std::printf("[%s] %s\n", ok ? "PASS" : "FAIL", name);
    if (!ok) {
        std::printf("  got:  found=%s free=%llu total=%llu\n"
                    "  want: found=%s free=%llu total=%llu\n",
                    found ? "true" : "false",
                    static_cast<unsigned long long>(free_bytes),
                    static_cast<unsigned long long>(total_bytes),
                    expected_found ? "true" : "false",
                    static_cast<unsigned long long>(expected_free),
                    static_cast<unsigned long long>(expected_total));
    }
    return ok;
}

static bool expect_missing_rocm_device(
        const char* name, const std::string& selection,
        const std::vector<lemon::system_info_detail::HipProbeDevice>& devices,
        const std::vector<std::string>& windows_pci_ids) {
    try {
        (void)lemon::system_info_detail::llamacpp_rocm_device_for_pci(devices, windows_pci_ids, selection);
        return expect_bool(name, false, true);
    } catch (const std::invalid_argument&) {
        return expect_bool(name, true, true);
    }
}

static bool test_llamacpp_rocm_pci_binding() {
    using lemon::system_info_detail::HipProbeDevice;
    using lemon::system_info_detail::llamacpp_rocm_device_for_pci;
    // Host telemetry lists the iGPU first, but the backend cannot use it.
    const std::vector<HipProbeDevice> devices{
        {-1, "0000:0a:00.0", "Radeon(TM) Graphics"},
        {0, "0000:03:00.0", "Radeon RX 7800 XT"},
    };
    const std::vector<std::string> windows_pci_ids{"0000:03:00.0", "0000:0a:00.0"};
    bool ok = expect_string("Windows ROCm: PCI pin becomes a llama.cpp device",
                            llamacpp_rocm_device_for_pci(devices, windows_pci_ids, "0000:03:00.0"), "ROCm0");
    ok &= expect_string("Windows ROCm: use backend HIP ordinal, not list order",
                        llamacpp_rocm_device_for_pci({{2, "0a:00.0", "GPU"}}, windows_pci_ids,
                                                    "0000:0A:00.0"), "ROCm2");
    ok &= expect_string("Windows ROCm: domainless upper boundary",
                        llamacpp_rocm_device_for_pci({{1, "0004:ff:1f.7", "GPU"}},
                                                    {"0000:ff:1f.7"}, "FF:1F.7"), "ROCm1");
    for (const char* invalid : {"garbage:03:00.0", ":03:00.0", "ffff:03:00.0", "0:03:00.0",
                                "100:00.0", "03:20.0", "03:00.8", "03:0g.0", "03:00.00"}) {
        ok &= expect_missing_rocm_device(invalid, invalid, devices, windows_pci_ids);
    }
    ok &= expect_missing_rocm_device("Windows ROCm: unavailable iGPU is rejected",
                                    "0000:0a:00.0", devices, windows_pci_ids);
    ok &= expect_missing_rocm_device("Windows ROCm: missing PCI pin is rejected",
                                    "0000:04:00.0", devices, windows_pci_ids);
    ok &= expect_missing_rocm_device("Windows ROCm: ambiguous cross-domain match is rejected",
                                    "0000:03:00.0",
                                    {{0, "0000:03:00.0", "GPU A"}, {1, "0001:03:00.0", "GPU B"}},
                                    windows_pci_ids);
    ok &= expect_missing_rocm_device("Windows ROCm: hidden cross-domain twin is rejected",
                                     "0000:03:00.0", {{0, "0001:03:00.0", "GPU B"}},
                                     {"0000:03:00.0", "0000:03:00.0"});
    ok &= expect_missing_rocm_device("Windows ROCm: HIP-only match lacks physical identity",
                                     "0000:03:00.0", {{0, "0001:03:00.0", "GPU B"}},
                                     {"0000:0a:00.0"});
    ok &= expect_missing_rocm_device("Windows ROCm: mixed identifier list is rejected",
                                    "0000:03:00.0,rocm1", devices, windows_pci_ids);
    return ok;
}

static bool test_windows_rocm_runtime_dll_discovery() {
    using lemon::hip_probe_detail::find_runtime_dll;
    const auto root = fs::temp_directory_path() / ("lemonade_hip_dll_" + std::to_string(
        std::chrono::steady_clock::now().time_since_epoch().count()));
    struct Cleanup {
        const fs::path& root;
        ~Cleanup() {
            std::error_code ec;
            fs::remove_all(root, ec);
        }
    } cleanup{root};

    const auto backend = root / "backend";
    const auto system = root / "System32";
    const auto path_dir = root / "TheRock bin";
    const auto later_path_dir = root / "later";
    for (const auto& dir : {backend, system, path_dir, later_path_dir}) {
        fs::create_directories(dir);
    }
    const auto path_env = fs::path("relative;").native() +
        fs::path("\"").native() + path_dir.native() +
        fs::path("\";").native() + later_path_dir.native();
    const auto backend_dll = backend / "amdhip64_7.dll";
    const auto system_dll = system / "amdhip64_7.dll";
    const auto path_dll = path_dir / "amdhip64_7.dll";
    const auto later_dll = later_path_dir / "amdhip64_7.dll";

    bool ok = expect_bool("Windows HIP DLL: missing everywhere",
                          find_runtime_dll(backend, system, path_env, "amdhip64_7.dll").empty(), true);
    std::ofstream(later_dll) << "later";
    ok &= expect_bool("Windows HIP DLL: missing first PATH entry advances to next",
                      find_runtime_dll(backend, system, path_env, "amdhip64_7.dll") == later_dll, true);
    std::ofstream(path_dll) << "not a DLL";
    ok &= expect_bool("Windows HIP DLL: first present PATH candidate wins even if broken",
                      find_runtime_dll(backend, system, path_env, "amdhip64_7.dll") == path_dll, true);
    std::ofstream(system_dll) << "not a DLL";
    ok &= expect_bool("Windows HIP DLL: existing System32 candidate wins over PATH",
                      find_runtime_dll(backend, system, path_env, "amdhip64_7.dll") == system_dll, true);
    std::ofstream(backend_dll) << "not a DLL";
    ok &= expect_bool("Windows HIP DLL: broken backend candidate is not skipped",
                      find_runtime_dll(backend, system, path_env, "amdhip64_7.dll") == backend_dll, true);
    fs::remove(backend_dll);
    fs::remove(system_dll);
    fs::remove(path_dll);
    fs::remove(later_dll);
    fs::create_directories(backend / "relative");
    std::ofstream(backend / "relative" / "amdhip64_7.dll") << "not a DLL";
    ok &= expect_bool("Windows HIP DLL: relative PATH entry is not a lookup root",
                      find_runtime_dll(backend, system, fs::path("relative").native(), "amdhip64_7.dll").empty(), true);
    return ok;
}

// Minimal PE32+ image whose import (or delay-load) table names one DLL.
static std::vector<std::uint8_t> fake_pe_importing(const std::string& dll_name, bool delay) {
    std::vector<std::uint8_t> data(0x400, 0);
    const auto put16 = [&](std::size_t offset, std::uint16_t value) {
        data[offset] = static_cast<std::uint8_t>(value);
        data[offset + 1] = static_cast<std::uint8_t>(value >> 8);
    };
    const auto put32 = [&](std::size_t offset, std::uint32_t value) {
        for (int i = 0; i < 4; ++i) {
            data[offset + i] = static_cast<std::uint8_t>(value >> (8 * i));
        }
    };
    data[0] = 'M';
    data[1] = 'Z';
    put32(0x3c, 0x80);  // e_lfanew
    data[0x80] = 'P';
    data[0x81] = 'E';
    put16(0x80 + 6, 1);     // one section
    put16(0x80 + 20, 240);  // optional header size
    const std::size_t optional = 0x80 + 24;
    put16(optional, 0x20b);          // PE32+
    put32(optional + 108, 16);       // data directories
    const std::uint32_t section_rva = 0x1000;
    const std::size_t section = optional + 240;
    put32(section + 8, 0x200);       // virtual size
    put32(section + 12, section_rva);
    put32(section + 16, 0x200);      // raw size
    put32(section + 20, 0x200);      // raw pointer
    const std::uint32_t descriptor_rva = section_rva;
    const std::uint32_t name_rva = section_rva + 0x40;
    put32(optional + 112 + (delay ? 13 : 1) * 8, descriptor_rva);
    if (delay) {
        put32(0x200, 1);             // attributes: name is an RVA
        put32(0x200 + 4, name_rva);
    } else {
        put32(0x200 + 12, name_rva);
    }
    std::copy(dll_name.begin(), dll_name.end(), data.begin() + 0x240);
    return data;
}

static bool test_windows_rocm_runtime_import_resolution() {
    using lemon::hip_probe_detail::find_runtime_dll;
    using lemon::hip_probe_detail::hip_runtime_name_for_backend;
    const auto root = fs::temp_directory_path() / ("lemonade_hip_import_" + std::to_string(
        std::chrono::steady_clock::now().time_since_epoch().count()));
    struct Cleanup {
        const fs::path& root;
        ~Cleanup() {
            std::error_code ec;
            fs::remove_all(root, ec);
        }
    } cleanup{root};

    const auto backend = root / "backend";
    const auto system = root / "System32";
    fs::create_directories(backend);
    fs::create_directories(system);
    const auto write_binary = [&](const char* name, const std::string& imported, bool delay) {
        const auto bytes = fake_pe_importing(imported, delay);
        std::ofstream output(backend / name, std::ios::binary);
        output.write(reinterpret_cast<const char*>(bytes.data()),
                     static_cast<std::streamsize>(bytes.size()));
    };
    const auto resolve = [&]() -> fs::path {
        const auto name = hip_runtime_name_for_backend(backend);
        if (!name) return {};
        return find_runtime_dll(backend, system, fs::path::string_type{}, *name);
    };

    // The reviewer's case: older backend runtime beside a newer System32 one.
    write_binary("ggml-hip.dll", "amdhip64_6.dll", false);
    std::ofstream(backend / "amdhip64_6.dll") << "backend";
    std::ofstream(system / "amdhip64_7.dll") << "system";
    bool ok = expect_bool("Windows HIP import: backend _6 wins over System32 _7",
                          resolve() == backend / "amdhip64_6.dll", true);

    fs::remove(backend / "amdhip64_6.dll");
    write_binary("ggml-hip.dll", "amdhip64.dll", true);
    std::ofstream(backend / "amdhip64.dll") << "backend";
    ok &= expect_bool("Windows HIP import: unversioned delay-loaded runtime resolves",
                      resolve() == backend / "amdhip64.dll", true);

    fs::remove(backend / "amdhip64.dll");
    write_binary("ggml-hip.dll", "amdhip64_6.dll", false);
    ok &= expect_bool("Windows HIP import: named runtime missing fails despite System32 _7",
                      resolve().empty(), true);

    fs::remove(backend / "ggml-hip.dll");
    write_binary("llama-server.exe", "kernel32.dll", false);
    ok &= expect_bool("Windows HIP import: no HIP import fails explicitly",
                      resolve().empty(), true);
    return ok;
}

int main() {
    const bool rocm_pci_binding_ok = test_llamacpp_rocm_pci_binding();
    const bool rocm_runtime_dll_ok = test_windows_rocm_runtime_dll_discovery();
    const bool rocm_runtime_import_ok = test_windows_rocm_runtime_import_resolution();
    int failures = (rocm_pci_binding_ok && rocm_runtime_dll_ok && rocm_runtime_import_ok) ? 0 : 1;

    const std::vector<std::pair<std::string, std::string>> compute_cap_cases = {
        {"7.5", "sm_75"},
        {"8.0", "sm_80"},
        {"8.6", "sm_86"},
        {"8.9", "sm_89"},
        {"9.0", "sm_90"},
        {"10.0", "sm_100"},
        {"12.0", "sm_120"},
        {"12.1", "sm_121"},
        {"6.1", "sm_61"},
        {"5.0", "sm_50"},
    };
    for (const auto& [input, expected] : compute_cap_cases) {
        const std::string name = "compute_cap " + input;
        failures += !expect_string(name.c_str(), compute_cap_to_sm(input), expected);
    }

    for (const char* input : {"", "86", "8", ".", "abc", "8.x"}) {
        const std::string name = std::string("invalid compute_cap ") + input;
        failures += !expect_string(name.c_str(), compute_cap_to_sm(input), "");
    }

    for (const char* cap : {"7.5", "8.0", "8.6", "8.9", "9.0", "10.0", "12.0", "12.1"}) {
        const std::string arch = compute_cap_to_sm(cap);
        const std::string name = "supported CUDA arch " + arch;
        failures += !expect_membership(name.c_str(), arch, true);
    }
    for (const char* cap : {"6.1", "7.0", "5.0"}) {
        const std::string arch = compute_cap_to_sm(cap);
        const std::string name = "unsupported CUDA arch " + arch;
        failures += !expect_membership(name.c_str(), arch, false);
    }

    // Only the managed llama.cpp CUDA backend opts into universal assets.
    using lemon::system_info_detail::select_cuda_asset_arch;
    using lemon::system_info_detail::cuda_asset_covers_arch;
    using lemon::system_info_detail::llamacpp_cuda_has_sm_all;
    using lemon::system_info_detail::llamacpp_cuda_asset_arch;
    using lemon::system_info_detail::llamacpp_cuda_asset_matches;
    failures += !expect_string("RTX 4090 + RTX 5090 uses sm_all",
                               select_cuda_asset_arch({"sm_89", "sm_120"}, true), "sm_all");
    failures += !expect_string("mixed SM order does not matter",
                               select_cuda_asset_arch({"sm_120", "sm_89"}, true), "sm_all");
    failures += !expect_string("two identical SMs use single-SM archive",
                               select_cuda_asset_arch({"sm_89", "sm_89"}, true), "sm_89");
    failures += !expect_string("single GPU uses small archive",
                               select_cuda_asset_arch({"sm_121"}, true), "sm_121");
    failures += !expect_string("legacy / sd.cpp keeps highest numeric SM",
                               select_cuda_asset_arch({"sm_89", "sm_120"}, false), "sm_120");
    failures += !expect_string("unsupported GPU does not require universal archive",
                               select_cuda_asset_arch({"sm_61", "sm_89", ""}, true), "sm_89");
    failures += !expect_string("all unsupported GPUs stay unsupported",
                               select_cuda_asset_arch({"sm_61", "sm_70", "sm_all"}, true), "");
    failures += !expect_string("mixed supported and unsupported GPUs use sm_all",
                               select_cuda_asset_arch({"sm_61", "sm_89", "sm_120"}, true), "sm_all");
    for (const auto& arch : cuda_supported_archs()) {
        failures += !expect_bool(("sm_all covers " + arch).c_str(),
                                 cuda_asset_covers_arch("sm_all", arch), true);
    }
    failures += !expect_bool("sm_all is not a GPU family", cuda_supported_archs().count("sm_all"), false);
    failures += !expect_bool("sm_all excludes Pascal", cuda_asset_covers_arch("sm_all", "sm_61"), false);
    failures += !expect_bool("sm_all excludes unknown GPU", cuda_asset_covers_arch("sm_all", ""), false);
    failures += !expect_bool("single-SM excludes other SM", cuda_asset_covers_arch("sm_120", "sm_89"), false);
    failures += !expect_bool("legacy pin has no sm_all", llamacpp_cuda_has_sm_all("b12625"), false);
    failures += !expect_bool("first universal release", llamacpp_cuda_has_sm_all("b12644"), true);
    failures += !expect_bool("newer release has sm_all", llamacpp_cuda_has_sm_all("b12832"), true);
    failures += !expect_bool("unknown release is not assumed universal", llamacpp_cuda_has_sm_all("custom"), false);
    using lemon::system_info_detail::cuda_visibility_for_asset;
    const std::vector<std::pair<std::string, std::string>> mixed_gpus = {
        {"sm_89", "GPU-4090"}, {"sm_120", "GPU-5090"}
    };
    failures += !expect_bool("sm_all leaves both supported GPUs visible",
                             cuda_visibility_for_asset("sm_all", mixed_gpus) == std::string{}, true);
    failures += !expect_bool("legacy SM keeps only its compatible GPU",
                             cuda_visibility_for_asset("sm_120", mixed_gpus) == std::string("GPU-5090"), true);
    failures += !expect_bool("sm_all does not need UUIDs if all GPUs are supported",
                             cuda_visibility_for_asset("sm_all", {{"sm_89", ""}, {"sm_120", ""}}) == std::string{}, true);
    failures += !expect_bool("sm_all hides unsupported GPUs without hiding other SMs",
                             cuda_visibility_for_asset("sm_all", {{"sm_89", "GPU-4090"}, {"sm_61", "GPU-1080"}, {"sm_120", "GPU-5090"}}) == std::string("GPU-4090,GPU-5090"), true);
    failures += !expect_bool("unsafe mask is not mistaken for unrestricted enumeration",
                             cuda_visibility_for_asset("sm_all", {{"sm_89", ""}, {"sm_61", "GPU-1080"}}).has_value(), false);
    const std::string single_asset = "llama-b12644-ubuntu-cuda-sm_89-x64.tar.xz";
    const std::string all_asset = "llama-b12644-ubuntu-cuda-sm_all-x64.tar.xz";
    failures += !expect_string("universal archive marker", llamacpp_cuda_asset_arch(all_asset), "sm_all");
    failures += !expect_bool("legacy install without marker must refresh",
                             llamacpp_cuda_asset_matches("", all_asset), false);
    failures += !expect_bool("same tag different SM must refresh",
                             llamacpp_cuda_asset_matches(single_asset, all_asset), false);
    failures += !expect_bool("same universal archive can be reused",
                             llamacpp_cuda_asset_matches(all_asset, all_asset), true);
    failures += !expect_bool("universal archive can serve a single SM",
                             llamacpp_cuda_asset_matches(all_asset, single_asset), true);
    failures += !expect_bool("universal marker from another platform cannot be reused",
                             llamacpp_cuda_asset_matches(all_asset, "llama-b12644-windows-cuda-sm_89-x64.7z"), false);

    const std::vector<std::pair<std::string, std::string>> gpu_name_cases = {
        {"NVIDIA GeForce RTX 3080", "sm_86"},
        {"NVIDIA GeForce RTX 4090", "sm_89"},
        {"NVIDIA GeForce RTX 2080 Ti", "sm_75"},
        {"NVIDIA GeForce RTX 5090", "sm_120"},
        {"NVIDIA GeForce RTX 5080", "sm_120"},
        {"NVIDIA GTX 1660 Super", "sm_75"},
        {"NVIDIA H100 PCIe", "sm_90"},
        {"NVIDIA A100-SXM4-80GB", "sm_80"},
        {"NVIDIA A10", "sm_86"},
        {"NVIDIA A40", "sm_86"},
        {"NVIDIA GB10", "sm_121"},
        {"GB10", "sm_121"},
        {"NVIDIA RTX PRO 3000 Blackwell Generation Laptop GPU", "sm_120"},
        {"NVIDIA RTX PRO 6000 Blackwell", "sm_120"},
        {"NVIDIA RTX PRO 4000 Blackwell", "sm_120"},
        {"NVIDIA RTX PRO 1000", "sm_120"},
        {"NVIDIA B200", "sm_100"},
        {"NVIDIA B200 (Blackwell)", "sm_100"},
        {"NVIDIA B100", "sm_100"},
        {"NVIDIA B100 Blackwell", "sm_100"},
        {"NVIDIA B200 Blackwell", "sm_100"},
    };
    for (const auto& [input, expected] : gpu_name_cases) {
        const std::string name = "GPU name " + input;
        failures += !expect_string(
            name.c_str(), identify_cuda_arch_from_name(input), expected);
    }

    for (const char* input : {
             "AMD Radeon RX 7900 XTX", "Intel Arc A770", "Apple M3", "",
             "NVIDIA GTX 1080 Ti", "NVIDIA GTX 980", "NVIDIA Tesla K80"}) {
        const std::string name = std::string("unsupported GPU name ") + input;
        failures += !expect_string(
            name.c_str(), identify_cuda_arch_from_name(input), "");
    }

    failures += !expect_bool(
        "gfx1103 matches gfx110X",
        device_matches_constraint("gfx1103", {"gfx110X"}), true);
    failures += !expect_bool(
        "gfx1201 matches gfx120X",
        device_matches_constraint("gfx1201", {"gfx120X"}), true);
    failures += !expect_bool(
        "gfx1151 exact match",
        device_matches_constraint("gfx1151", {"gfx1151"}), true);
    failures += !expect_bool(
        "gfx1152 exact match",
        device_matches_constraint("gfx1152", {"gfx1152"}), true);
    failures += !expect_bool(
        "gfx1151 does not match gfx110X",
        device_matches_constraint("gfx1151", {"gfx110X"}), false);
    failures += !expect_bool(
        "empty allowed family matches everything",
        device_matches_constraint("gfx1151", {}), true);
    failures += !expect_bool(
        "matches one of multiple wildcard families",
        device_matches_constraint("gfx1103", {"gfx103X", "gfx110X"}), true);
    failures += !expect_bool(
        "matches second wildcard family",
        device_matches_constraint("gfx1201", {"gfx110X", "gfx120X"}), true);
    failures += !expect_bool(
        "does not match any wildcard family",
        device_matches_constraint("gfx1151", {"gfx103X", "gfx110X"}), false);

    // KFD publishes a GPU's ISA as packed decimal, with hex minor and step nibbles.
    failures += !expect_string(
        "gfx_target_version 110501 is gfx1151",
        gfx_target_version_to_arch("110501"), "gfx1151");
    failures += !expect_string(
        "gfx_target_version 90010 is gfx90a, whose step is a hex nibble",
        gfx_target_version_to_arch("90010"), "gfx90a");
    failures += !expect_string(
        "gfx_target_version 120001 is gfx1201",
        gfx_target_version_to_arch("120001"), "gfx1201");
    failures += !expect_string(
        "gfx_target_version 90402 is gfx942",
        gfx_target_version_to_arch("90402"), "gfx942");
    // Preserved from the original inline conversion: 0 formats rather than erroring, and
    // the result cannot collide with a real ISA, so the CPU node needs no special case.
    failures += !expect_string(
        "the CPU node's zero version yields an unmatchable ISA",
        gfx_target_version_to_arch("0"), "gfx000");
    failures += !expect_string(
        "an already-formatted ISA is not a packed version",
        gfx_target_version_to_arch("gfx1151"), "");
    failures += !expect_string(
        "an empty version has no ISA",
        gfx_target_version_to_arch(""), "");

    {
        // 27.07 of 32.0 GiB free: the reading from the gfx1151 merge-queue failures.
        FakeSysfs sysfs("single");
        sysfs.add_node("0", "0", "-1");
        sysfs.add_node("1", "110501", "128");
        sysfs.add_memory("128", "5292500582", "34359738368");
        failures += !expect_device_memory(
            "a single matching GPU reports its own free and total bytes",
            sysfs, "gfx1151", true, 34359738368ULL - 5292500582ULL, 34359738368ULL);
        failures += !expect_device_memory(
            "an ISA absent from the topology is not reported",
            sysfs, "gfx942", false);
        failures += !expect_device_memory(
            "an empty ISA is not reported",
            sysfs, "", false);
    }

    {
        // A machine-wide pressure reading would return the exhausted card here. Sizing a
        // launch against that number is what this probe exists to avoid.
        FakeSysfs sysfs("hybrid");
        sysfs.add_node("0", "0", "-1");
        sysfs.add_node("1", "110501", "128");
        sysfs.add_node("2", "110000", "129");
        sysfs.add_memory("128", "0", "34359738368");
        sysfs.add_memory("129", "17179869184", "17179869184");
        failures += !expect_device_memory(
            "an exhausted second GPU does not affect the requested one",
            sysfs, "gfx1151", true, 34359738368ULL, 34359738368ULL);
    }

    {
        FakeSysfs sysfs("duplicate");
        sysfs.add_node("1", "110501", "128");
        sysfs.add_node("2", "110501", "129");
        sysfs.add_memory("128", "0", "34359738368");
        sysfs.add_memory("129", "0", "34359738368");
        failures += !expect_device_memory(
            "two GPUs of one ISA are ambiguous and go unreported",
            sysfs, "gfx1151", false);
    }

    {
        FakeSysfs sysfs("norender");
        sysfs.add_node("1", "110501", "-1");
        failures += !expect_device_memory(
            "a GPU with no render node goes unreported",
            sysfs, "gfx1151", false);
    }

    {
        FakeSysfs sysfs("unreadable");
        sysfs.add_node("1", "110501", "128");
        failures += !expect_device_memory(
            "a missing memory reading goes unreported",
            sysfs, "gfx1151", false);
    }

    {
        FakeSysfs sysfs("zerototal");
        sysfs.add_node("1", "110501", "128");
        sysfs.add_memory("128", "0", "0");
        failures += !expect_device_memory(
            "a zero total goes unreported",
            sysfs, "gfx1151", false);
    }

    {
        FakeSysfs sysfs("overused");
        sysfs.add_node("1", "110501", "128");
        sysfs.add_memory("128", "34359738369", "34359738368");
        failures += !expect_device_memory(
            "used exceeding total goes unreported",
            sysfs, "gfx1151", false);
    }

    {
        FakeSysfs sysfs("empty");
        failures += !expect_device_memory(
            "an empty topology goes unreported",
            sysfs, "gfx1151", false);
    }

    {
        FakeSysfs sysfs("hip");
        sysfs.add_node("0", "0", "-1");
        sysfs.add_node("1", "120001", "128");
        sysfs.add_node("2", "110501", "129");
        failures += !expect_string(
            "the HIP index skips the CPU node and counts other GPUs before the match",
            hip_visible_device(sysfs.kfd_nodes(),
                               [](const std::string& arch) { return arch == "gfx1151"; }),
            "1");
        failures += !expect_string(
            "no HIP index when no GPU matches",
            hip_visible_device(sysfs.kfd_nodes(),
                               [](const std::string& arch) { return arch == "gfx942"; }),
            "");
        failures += !expect_string(
            "the KFD properties are the matching GPU's",
            kfd_gpu_properties(sysfs.kfd_nodes(), "gfx1151"),
            "cpu_cores_count 0\ngfx_target_version 110501\ndrm_render_minor 129\n");
    }

    {
        // A dGPU at node 2 and an iGPU at node 10: "10" sorts before "2" as text,
        // so only a numeric sort gives HIP's order.
        FakeSysfs sysfs("hip_ids");
        sysfs.add_node("0", "0", "-1");
        sysfs.add_node("10", "110500", "129");
        sysfs.add_ids("10", "0", "0", "49920");
        sysfs.add_node("2", "110000", "128");
        sysfs.add_ids("2", "1311768467294899696", "0", "768");
        const auto gpus = kfd_gpu_nodes(sysfs.kfd_nodes());
        failures += !expect_bool("KFD lists the two GPU nodes", gpus.size() == 2, true);
        if (gpus.size() == 2) {
            failures += !expect_string("node 2 is HIP 0",
                std::to_string(gpus[0].node_id) + ":" + std::to_string(gpus[0].hip_index), "2:0");
            failures += !expect_string("node 10 is HIP 1",
                std::to_string(gpus[1].node_id) + ":" + std::to_string(gpus[1].hip_index), "10:1");
            failures += !expect_string("the UUID is unique_id in 16 hex digits",
                rocm_uuid(gpus[0].unique_id), "GPU-1234567890abcdf0");
            failures += !expect_string("a GPU without unique_id has no UUID",
                rocm_uuid(gpus[1].unique_id), "");
            failures += !expect_string("location_id decodes to a PCI address",
                kfd_pci_bus_id(gpus[1]), "0000:c3:00.0");
        }
    }

    {
        FakeSysfs sysfs("rocm_mask");
        sysfs.add_node("0", "0", "-1");
        sysfs.add_node("10", "110000", "129");
        sysfs.add_ids("10", "170", "0", "49920");
        sysfs.add_node("2", "120001", "128");
        const auto archs = [&sysfs](std::string_view mask) {
            return rocm_archs_for_visible_devices(sysfs.kfd_nodes(), mask);
        };
        failures += !expect_bool("ROCm mask 0 selects the first GPU's ISA",
            archs("0") == std::vector<std::string>{"gfx1201"}, true);
        failures += !expect_bool("a mixed ROCm mask reports both ISAs in mask order",
            archs(" 1 ,0") == std::vector<std::string>{"gfx1100", "gfx1201"}, true);
        failures += !expect_bool("a UUID after the first ordinal contributes its device ISA",
            archs("0,gpu-00000000000000AA") == std::vector<std::string>{"gfx1201", "gfx1100"}, true);
        failures += !expect_bool("a UUID in the first mask position selects its GPU's ISA",
            archs("gpu-00000000000000aa") == std::vector<std::string>{"gfx1100"}, true);
        failures += !expect_bool("a UUID-first mask keeps the following ordinal in order",
            archs("gpu-00000000000000aa,0") == std::vector<std::string>{"gfx1100", "gfx1201"}, true);
        failures += !expect_bool("ROCr ignores devices after its first invalid ordinal",
            archs("1,2,0") == std::vector<std::string>{"gfx1100"}, true);
        failures += !expect_bool("ROCr ignores devices after a duplicate ordinal",
            archs("1,1,0") == std::vector<std::string>{"gfx1100"}, true);
        failures += !expect_bool("an empty ROCm mask leaves ISA selection to the caller",
            archs("").empty(), true);
        failures += !expect_bool("an out-of-range ROCm ordinal leaves ISA selection to the caller",
            archs("2").empty(), true);
        failures += !expect_bool("a malformed ROCm ordinal leaves ISA selection to the caller",
            archs("1x").empty(), true);
    }

    {
        const auto devices = parse_hip_probe_output(
            "0\t0000:03:00.0\tAMD Radeon RX 7900 XTX\r\n"
            "1\t0000:c3:00.0\tAMD Radeon(TM) 890M Graphics\n"
            "not a probe line\n");
        failures += !expect_bool("the probe output has two devices", devices.size() == 2, true);
        failures += !expect_string("a PCI address finds its HIP index regardless of domain or case",
            std::to_string(hip_index_for_pci_bus_id(devices, "0001:C3:00.0")), "1");
        failures += !expect_string("an unknown PCI address has no HIP index",
            std::to_string(hip_index_for_pci_bus_id(devices, "0000:04:00.0")), "-1");
    }

    failures += !expect_string(
        "a marketing name keeps the ISA alongside it",
        gpu_display_name("AMD Radeon RX 9070 XT", "gfx1201"),
        "AMD Radeon RX 9070 XT (gfx1201)");
    failures += !expect_string(
        "no marketing name leaves the ISA alone",
        gpu_display_name("", "gfx1201"), "gfx1201");
    failures += !expect_string(
        "an unrecognized ISA leaves the marketing name alone",
        gpu_display_name("AMD Radeon RX 9070 XT", ""),
        "AMD Radeon RX 9070 XT");
    failures += !expect_string(
        "a driver that reports the ISA as its marketing name is not doubled up",
        gpu_display_name("gfx1201", "gfx1201"), "gfx1201");
    failures += !expect_string(
        "neither half available yields an empty name",
        gpu_display_name("", ""), "");

    // Enumeration order, not memory capacity or activity, sets the primary GPU.
    {
        lemon::GpuMetricsTracker tracker;
        std::vector<lemon::GpuDeviceMetrics> devices = {
            {"amd:0000:c1:00.0", "amd", "Strix Halo", "shared", 25.0, 120.0, 18.0},
            {"nvidia:GPU-1", "nvidia", "RTX", "dedicated", 95.0, 24.0, 12.0},
            {"amd:0000:01:00.0", "amd", "small dGPU", "dedicated", 100.0, 2.0, 1.0}
        };
        auto stats = tracker.update(devices);
        failures += !expect_string("first discovered GPU remains primary",
                                   stats.primary_gpu_id, "amd:0000:c1:00.0");
        failures += !expect_double("primary utilization belongs to Strix Halo",
                                   stats.gpu_percent, 25.0);
        failures += !expect_double("primary memory belongs to Strix Halo",
                                   stats.vram_used_gb, 18.0);
        failures += !expect_bool("three devices are individually represented",
                                 stats.gpus.size() == 3, true);
        failures += !expect_string("NVIDIA remains slot two",
                                   stats.gpus.at(1).id, "nvidia:GPU-1");

        devices[0].gpu_percent = 0.0;
        devices[1].gpu_percent = 100.0;
        devices[2].gpu_percent = 0.0;
        stats = tracker.update(devices);
        failures += !expect_string("utilization changes never switch primary",
                                   stats.primary_gpu_id, "amd:0000:c1:00.0");
        failures += !expect_double("primary utilization is valid zero",
                                   stats.gpu_percent, 0.0);

        // Simulate one poll with only NVIDIA data: retain device identity and
        // memory capacity, but do not reuse stale live values.
        stats = tracker.update({devices[1]});
        failures += !expect_string("transient telemetry loss preserves primary",
                                   stats.primary_gpu_id, "amd:0000:c1:00.0");
        failures += !expect_double("unavailable primary utilization stays unknown",
                                   stats.gpu_percent, -1.0);
        failures += !expect_double("unavailable primary usage stays unknown",
                                   stats.vram_used_gb, -1.0);
        failures += !expect_double("remembered primary capacity remains stable",
                                   stats.gpus.at(0).memory_total_gb, 120.0);
    }
    {
        lemon::GpuMetricsTracker tracker;
        const lemon::GpuDeviceMetrics a =
            {"nvidia:GPU-a", "nvidia", "GPU A", "dedicated", 90.0, 8.0, 1.0};
        auto b = lemon::GpuDeviceMetrics{
            "nvidia:GPU-b", "nvidia", "GPU B", "dedicated", 3.0, 24.0, 20.0};
        auto stats = tracker.update({a, b});
        failures += !expect_string("NVIDIA first enumerated device is primary",
                                   stats.primary_gpu_id, "nvidia:GPU-a");
        failures += !expect_double("paired utilization comes from selected GPU",
                                   stats.gpu_percent, 90.0);
        failures += !expect_double("paired memory comes from selected GPU",
                                   stats.vram_used_gb, 1.0);
        b.memory_total_gb = 48.0;
        stats = tracker.update({b, a});
        failures += !expect_string("reordered samples and changing capacity preserve GPU zero",
                                   stats.gpus.at(0).id, a.id);
        failures += !expect_string("primary follows stable discovery order",
                                   stats.primary_gpu_id, a.id);
        failures += !expect_double("primary live reading stays paired",
                                   stats.gpu_percent, 90.0);
        failures += !expect_double("primary memory stays paired",
                                   stats.vram_used_gb, a.memory_used_gb);
    }
    {
        lemon::GpuMetricsTracker tracker;
        const auto start = std::chrono::steady_clock::now();
        const lemon::GpuDeviceMetrics first =
            {"nvidia:GPU-first", "nvidia", "First", "dedicated", 11.0, 8.0, 2.0};
        const lemon::GpuDeviceMetrics second =
            {"nvidia:GPU-second", "nvidia", "Second", "dedicated", 22.0, 16.0, 4.0};
        tracker.update({first, second}, start);
        auto stats = tracker.update({second, first}, start + std::chrono::minutes(6));
        failures += !expect_string("reappearing sampled GPU keeps its original position",
                                   stats.primary_gpu_id, first.id);
        failures += !expect_double("reappearing GPU utilization remains paired",
                                   stats.gpu_percent, first.gpu_percent);
        failures += !expect_double("reappearing GPU memory remains paired",
                                   stats.vram_used_gb, first.memory_used_gb);

        stats = tracker.update({second}, start + std::chrono::minutes(12));
        failures += !expect_string("expired absent GPU is removed from primary slot",
                                   stats.primary_gpu_id, second.id);
        failures += !expect_bool("expired absent GPU leaves the device list",
                                 stats.gpus.size() == 1, true);
        stats = tracker.update({first, second}, start + std::chrono::minutes(12)
                                                + std::chrono::seconds(1));
        failures += !expect_string("previously expired GPU is appended on return",
                                   stats.gpus.at(1).id, first.id);
    }
    {
        lemon::GpuMetricsTracker tracker;
        const auto stats = tracker.update({
            {"nvidia:GPU-unknown", "nvidia", "unified GPU", "unknown", 40.0, -1.0, -1.0},
            {"amd:card0", "amd", "dGPU", "dedicated", 0.0, 2.0, 0.0}
        });
        failures += !expect_string("unknown capacity is not assumed zero",
                                   stats.gpus.front().id, "nvidia:GPU-unknown");
        failures += !expect_double("unknown primary memory stays unknown",
                                   stats.vram_used_gb, -1.0);
        failures += !expect_double("valid zero memory on another GPU is preserved",
                                   stats.gpus.at(1).memory_used_gb, 0.0);
    }
    {
        lemon::NvidiaNvmlDevice gpu;
        gpu.index = 7;
        gpu.uuid = "GPU-test";
        gpu.name = "RTX";
        gpu.vram_total_gb = 32.0;
        gpu.vram_used_gb = 14.0;
        gpu.gpu_percent = -1.0;
        const auto sample = lemon::nvidia_device_metrics(gpu);
        failures += !expect_string("NVIDIA UUID creates stable device id",
                                   sample.id, "nvidia:GPU-test");
        failures += !expect_double("NVML used memory survives failed utilization",
                                   sample.memory_used_gb, 14.0);
        failures += !expect_string("NVML memory totals do not prove dedicated VRAM",
                                   sample.memory_type, "unknown");
    }

    failures += !expect_bool("Windows driver below minimum is too old",
                             nvidia_driver_older_than("516.94", "528.33"), true);
    failures += !expect_bool("Windows driver at minimum is accepted",
                             nvidia_driver_older_than("528.33", "528.33"), false);
    failures += !expect_bool("Windows driver above minimum is accepted",
                             nvidia_driver_older_than("560.94", "528.33"), false);
    failures += !expect_bool("Linux driver with older patch is too old",
                             nvidia_driver_older_than("525.60.12", "525.60.13"), true);
    failures += !expect_bool("Linux two-part driver compares against three-part minimum",
                             nvidia_driver_older_than("580.95", "525.60.13"), false);
    failures += !expect_bool("Unknown driver version is never too old",
                             nvidia_driver_older_than("Unknown", "576.02"), false);
    failures += !expect_bool("Empty driver version is never too old",
                             nvidia_driver_older_than("", "576.02"), false);
    failures += !expect_bool("No minimum never blocks",
                             nvidia_driver_older_than("400.00", ""), false);

    failures += !expect_string("Windows driver-store version maps to NVIDIA version",
                               nvidia_driver_version_from_windows("32.0.15.7602"), "576.02");
    failures += !expect_string("Windows driver-store version keeps leading-zero minor",
                               nvidia_driver_version_from_windows("31.0.15.2802"), "528.02");
    failures += !expect_string("NVIDIA-format version passes through",
                               nvidia_driver_version_from_windows("576.02"), "576.02");
    failures += !expect_string("Unparseable version passes through",
                               nvidia_driver_version_from_windows("Unknown"), "Unknown");

    failures += !expect_string("llamacpp:cuda Windows minimum",
                               cuda_min_driver_version("llamacpp", "cuda", "windows"), "580");
    failures += !expect_string("llamacpp:cuda Linux minimum",
                               cuda_min_driver_version("llamacpp", "cuda", "linux"), "580");
    failures += !expect_string("legacy CUDA Windows minimum",
                               cuda_min_driver_version("llamacpp", "cuda", "windows", true), "528.33");
    failures += !expect_string("legacy CUDA Linux minimum",
                               cuda_min_driver_version("llamacpp", "cuda", "linux", true), "525.60.13");
    failures += !expect_bool("R570 is too old for CUDA 13",
                             nvidia_driver_older_than("570.86.16", "580"), true);
    failures += !expect_bool("R580 accepted for CUDA 13",
                             nvidia_driver_older_than("580.65.06", "580"), false);
    failures += !expect_string("Non-CUDA backend has no minimum",
                               cuda_min_driver_version("llamacpp", "vulkan", "windows"), "");
    failures += !expect_string("Other CUDA backends have no minimum yet",
                               cuda_min_driver_version("sd-cpp", "cuda", "windows"), "");

    failures += !expect_string("Linux sysfs dev attribute formats HAL assignment",
                               parse_linux_device_assignment("226:128\n"), "linux_device:226:128");
    failures += !expect_string("Linux sysfs dev attribute handles CRLF and no newline",
                               parse_linux_device_assignment("226:129\r\n"), "linux_device:226:129");
    failures += !expect_string("Linux sysfs dev rejects negative major",
                               parse_linux_device_assignment("-1:128\n"), "");
    failures += !expect_string("Linux sysfs dev rejects trailing garbage",
                               parse_linux_device_assignment("226:128x\n"), "");
    failures += !expect_string("Linux sysfs dev rejects uint32 overflow",
                               parse_linux_device_assignment("226:4294967296\n"), "");
    failures += !expect_string("Linux sysfs dev rejects missing colon",
                               parse_linux_device_assignment("226\n"), "");
    {
        FakeSysfs sysfs("drm_assignment");
        fs::create_directories(sysfs.drm() / "renderD129");
        std::ofstream(sysfs.drm() / "renderD129" / "dev") << "226:129\n";
        failures += !expect_string("DRM render minor resolves HAL assignment from sysfs",
                                   linux_drm_device_assignment(sysfs.drm(), "129"),
                                   "linux_device:226:129");
        failures += !expect_string("Missing DRM render minor returns empty assignment",
                                   linux_drm_device_assignment(sysfs.drm(), "130"), "");
        failures += !expect_string("Non-numeric DRM render minor is rejected",
                                   linux_drm_device_assignment(sysfs.drm(), "../129"), "");
    }
    failures += !expect_string("Windows LUID formats HAL assignment without 0x prefix",
                               windows_adapter_assignment(0x00000001, 0x000123ab, 0),
                               "windows_adapter:00000001000123ab:0");
    failures += !expect_string("Windows negative HighPart encodes unsigned upper 32 bits",
                               windows_adapter_assignment(-1, 0x76543210, 2),
                               "windows_adapter:ffffffff76543210:2");

    std::printf("\n%d failures\n", failures);
    return failures == 0 ? 0 : 1;
}
