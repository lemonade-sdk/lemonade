#include <lemon/process_memory.h>

#include <dlfcn.h>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

namespace lemon {
namespace {

namespace fs = std::filesystem;

// fdinfo and status values are "<n>" in bytes or "<n> kB|KiB|MiB".
std::optional<uint64_t> parse_size(const std::string& value) {
    std::istringstream in(value);
    uint64_t n = 0;
    if (!(in >> n)) return std::nullopt;
    std::string unit;
    in >> unit;
    if (unit.empty()) return n;
    if (unit == "kB" || unit == "KiB") return n << 10;
    if (unit == "MiB") return n << 20;
    return std::nullopt;
}

// VmRSS rather than smaps_rollup Pss: Pss walks every page table, which takes
// tens of milliseconds for a large model.
std::optional<uint64_t> read_rss_bytes(const std::string& proc_dir) {
    std::ifstream in(proc_dir + "/status");
    std::string line;
    while (std::getline(in, line)) {
        if (line.rfind("VmRSS:", 0) == 0) {
            return parse_size(line.substr(6));
        }
    }
    return std::nullopt;
}

struct DrmClientMemory {
    std::string driver;
    std::string client;  // fds that share one DRM file share this id
    std::optional<uint64_t> gtt;
    std::optional<uint64_t> vram;
};

DrmClientMemory read_drm_client(const std::string& fdinfo_path) {
    DrmClientMemory client;
    std::optional<uint64_t> legacy_gtt;
    std::optional<uint64_t> legacy_vram;
    std::string pdev;
    std::string client_id;
    std::ifstream in(fdinfo_path);
    std::string line;
    while (std::getline(in, line)) {
        const size_t colon = line.find(':');
        if (colon == std::string::npos) continue;
        const std::string key = line.substr(0, colon);
        std::string value = line.substr(colon + 1);
        value.erase(0, value.find_first_not_of(" \t"));
        if (key == "drm-driver") client.driver = value;
        else if (key == "drm-pdev") pdev = value;
        else if (key == "drm-client-id") client_id = value;
        else if (key == "drm-resident-gtt") client.gtt = parse_size(value);
        else if (key == "drm-resident-vram") client.vram = parse_size(value);
        else if (key == "drm-memory-gtt") legacy_gtt = parse_size(value);
        else if (key == "drm-memory-vram") legacy_vram = parse_size(value);
    }
    // Older kernels print only the drm-memory-* keys.
    if (!client.gtt && !client.vram) {
        client.gtt = legacy_gtt;
        client.vram = legacy_vram;
    }
    if (!client_id.empty()) client.client = pdev + "/" + client_id;
    return client;
}

// amdxdna reports no memory in fdinfo. Its buffers are resident shmem mapped
// through the accel node and are not in RSS. A buffer mapped twice shares one offset.
std::optional<uint64_t> read_accel_mapped_bytes(const std::string& proc_dir) {
    std::ifstream in(proc_dir + "/maps");
    if (!in) return std::nullopt;
    std::map<std::pair<std::string, uint64_t>, uint64_t> buffers;
    std::string line;
    while (std::getline(in, line)) {
        std::istringstream fields(line);
        std::string range, perms, offset, dev, inode, path;
        if (!(fields >> range >> perms >> offset >> dev >> inode >> path)) continue;
        if (path.rfind("/dev/accel/", 0) != 0) continue;
        const size_t dash = range.find('-');
        if (dash == std::string::npos) continue;
        const uint64_t start = std::stoull(range.substr(0, dash), nullptr, 16);
        const uint64_t end = std::stoull(range.substr(dash + 1), nullptr, 16);
        uint64_t& size = buffers[{path, std::stoull(offset, nullptr, 16)}];
        size = std::max(size, end - start);
    }
    uint64_t total = 0;
    for (const auto& [key, size] : buffers) total += size;
    return total;
}

// NVML is loaded at runtime so neither the build nor CI needs the CUDA toolkit.
class Nvml {
public:
    static const Nvml& instance() {
        static const Nvml nvml;
        return nvml;
    }

    // usedGpuMemory is device memory only; pinned host memory is already in RSS.
    std::optional<uint64_t> process_used_bytes(int pid) const {
        if (!ready_) return std::nullopt;
        unsigned int count = 0;
        if (device_count_(&count) != kSuccess) return std::nullopt;
        uint64_t total = 0;
        bool listed = false;
        for (unsigned int index = 0; index < count; ++index) {
            Device device = nullptr;
            if (device_by_index_(index, &device) != kSuccess) return std::nullopt;
            const bool ok = processes_v3_
                ? add_device_bytes<ProcessInfoV3>(processes_v3_, device, pid, total, listed)
                : add_device_bytes<ProcessInfoV2>(processes_v2_, device, pid, total, listed);
            if (!ok) return std::nullopt;
        }
        if (!listed) return std::nullopt;
        return total;
    }

private:
    using Return = int;
    using Device = struct NvmlDevice*;
    static constexpr Return kSuccess = 0;
    static constexpr Return kInsufficientSize = 7;
    static constexpr unsigned long long kValueNotAvailable = ~0ULL;

    struct ProcessInfoV2 {
        unsigned int pid;
        unsigned long long usedGpuMemory;
        unsigned int gpuInstanceId;
        unsigned int computeInstanceId;
    };
    struct ProcessInfoV3 {
        unsigned int pid;
        unsigned long long usedGpuMemory;
        unsigned int gpuInstanceId;
        unsigned int computeInstanceId;
        unsigned long long usedGpuCcProtectedMemory;
    };

    using InitFn = Return (*)();
    using DeviceCountFn = Return (*)(unsigned int*);
    using DeviceByIndexFn = Return (*)(unsigned int, Device*);
    using ProcessesV2Fn = Return (*)(Device, unsigned int*, ProcessInfoV2*);
    using ProcessesV3Fn = Return (*)(Device, unsigned int*, ProcessInfoV3*);

    Nvml() {
        // Never dlclose'd: NVML keeps driver state for the life of the process.
        void* lib = dlopen("libnvidia-ml.so.1", RTLD_NOW | RTLD_LOCAL);
        if (!lib) return;
        const auto init = reinterpret_cast<InitFn>(dlsym(lib, "nvmlInit_v2"));
        device_count_ = reinterpret_cast<DeviceCountFn>(dlsym(lib, "nvmlDeviceGetCount_v2"));
        device_by_index_ =
            reinterpret_cast<DeviceByIndexFn>(dlsym(lib, "nvmlDeviceGetHandleByIndex_v2"));
        processes_v3_ = reinterpret_cast<ProcessesV3Fn>(
            dlsym(lib, "nvmlDeviceGetComputeRunningProcesses_v3"));
        processes_v2_ = reinterpret_cast<ProcessesV2Fn>(
            dlsym(lib, "nvmlDeviceGetComputeRunningProcesses_v2"));
        ready_ = init && device_count_ && device_by_index_ && (processes_v3_ || processes_v2_) &&
                 init() == kSuccess;
    }

    template <typename Info, typename Fn>
    static bool add_device_bytes(Fn query, Device device, int pid, uint64_t& total,
                                 bool& listed) {
        std::vector<Info> infos;
        unsigned int count = 0;
        Return status = query(device, &count, nullptr);
        // Processes can start between the sizing call and the read.
        for (int attempt = 0; status == kInsufficientSize && attempt < 4; ++attempt) {
            infos.resize(count + 8);
            count = static_cast<unsigned int>(infos.size());
            status = query(device, &count, infos.data());
        }
        if (status != kSuccess) return false;
        for (unsigned int i = 0; i < count && i < infos.size(); ++i) {
            if (infos[i].pid != static_cast<unsigned int>(pid)) continue;
            if (infos[i].usedGpuMemory == kValueNotAvailable) return false;
            total += infos[i].usedGpuMemory;
            listed = true;
        }
        return true;
    }

    bool ready_ = false;
    DeviceCountFn device_count_ = nullptr;
    DeviceByIndexFn device_by_index_ = nullptr;
    ProcessesV2Fn processes_v2_ = nullptr;
    ProcessesV3Fn processes_v3_ = nullptr;
};

std::string accel_driver(const std::string& device_path) {
    std::error_code ec;
    const std::string node = fs::path(device_path).filename().string();
    return fs::read_symlink("/sys/class/accel/" + node + "/device/driver", ec)
        .filename()
        .string();
}

std::optional<uint64_t> read_gpu_bytes(int pid, const std::string& proc_dir) {
    std::error_code ec;
    fs::directory_iterator fds(proc_dir + "/fd", ec);
    if (ec) return std::nullopt;

    uint64_t total = 0;
    bool has_kfd = false;
    bool has_amdgpu_client = false;
    bool has_npu = false;
    bool has_nvidia = false;
    std::set<std::string> seen;
    for (const auto& entry : fds) {
        std::error_code link_ec;
        const std::string target = fs::read_symlink(entry.path(), link_ec).string();
        if (link_ec) continue;  // closed while we iterated
        if (target.rfind("/dev/nvidia", 0) == 0) {
            has_nvidia = true;
            continue;
        }
        if (target == "/dev/kfd") {
            has_kfd = true;
            continue;
        }
        if (target.rfind("/dev/accel/", 0) == 0) {
            if (accel_driver(target) != "amdxdna") return std::nullopt;
            has_npu = true;
            continue;
        }
        if (target.rfind("/dev/dri/", 0) != 0) continue;

        const std::string fdinfo = proc_dir + "/fdinfo/" + entry.path().filename().string();
        if (!fs::exists(fdinfo, link_ec)) continue;
        DrmClientMemory client = read_drm_client(fdinfo);
        if (client.driver.empty()) continue;  // closed while we iterated
        // amdgpu gtt and vram are not in RSS; its cpu region is.
        if (client.driver != "amdgpu" || client.client.empty() ||
            (!client.gtt && !client.vram)) {
            return std::nullopt;
        }
        has_amdgpu_client = true;
        if (seen.insert(client.client).second) {
            total += client.gtt.value_or(0) + client.vram.value_or(0);
        }
    }
    // The kernel books /dev/kfd (ROCm) buffers against the render-node client.
    if (has_kfd && !has_amdgpu_client) return std::nullopt;
    if (has_npu) {
        const std::optional<uint64_t> npu = read_accel_mapped_bytes(proc_dir);
        if (!npu) return std::nullopt;
        total += *npu;
    }
    if (has_nvidia) {
        const std::optional<uint64_t> cuda = Nvml::instance().process_used_bytes(pid);
        if (!cuda) return std::nullopt;
        total += *cuda;
    }
    return total;
}

} // namespace

std::optional<uint64_t> sample_process_memory_bytes(int pid) {
    if (pid <= 0) return std::nullopt;
    const std::string proc_dir = "/proc/" + std::to_string(pid);
    const std::optional<uint64_t> gpu = read_gpu_bytes(pid, proc_dir);
    if (!gpu) return std::nullopt;
    // Read last so a process that exits mid-sample reads as gone.
    const std::optional<uint64_t> rss = read_rss_bytes(proc_dir);
    if (!rss) return std::nullopt;
    return *rss + *gpu;
}

} // namespace lemon
