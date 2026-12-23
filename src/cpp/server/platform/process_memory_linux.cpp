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

// Status counters rather than smaps_rollup Pss: Pss walks every page table,
// which takes tens of milliseconds for a large model, on every /health.
std::optional<uint64_t> read_status_bytes(const std::string& proc_dir, const std::string& key) {
    std::ifstream in(proc_dir + "/status");
    std::string line;
    while (std::getline(in, line)) {
        if (line.rfind(key, 0) == 0) {
            return parse_size(line.substr(key.size()));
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
        unsigned int devices = 0;
        if (device_count_(&devices) != kSuccess) return std::nullopt;
        uint64_t total = 0;
        bool listed = false;
        for (unsigned int index = 0; index < devices; ++index) {
            Device device = nullptr;
            if (device_by_index_(index, &device) != kSuccess) return std::nullopt;
            const std::optional<std::vector<ProcessInfo>> processes = compute_processes(device);
            if (!processes) return std::nullopt;
            for (const ProcessInfo& process : *processes) {
                if (process.pid != static_cast<unsigned int>(pid)) continue;
                if (process.usedGpuMemory == kValueNotAvailable) return std::nullopt;
                total += process.usedGpuMemory;
                listed = true;
            }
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

    // nvmlProcessInfo_t, the record nvmlDeviceGetComputeRunningProcesses_v3 fills.
    struct ProcessInfo {
        unsigned int pid;
        unsigned long long usedGpuMemory;
        unsigned int gpuInstanceId;
        unsigned int computeInstanceId;
    };

    using InitFn = Return (*)();
    using DeviceCountFn = Return (*)(unsigned int*);
    using DeviceByIndexFn = Return (*)(unsigned int, Device*);
    using ProcessesFn = Return (*)(Device, unsigned int*, ProcessInfo*);

    Nvml() {
        void* lib = dlopen("libnvidia-ml.so.1", RTLD_NOW | RTLD_LOCAL);
        if (!lib) return;
        const auto init = reinterpret_cast<InitFn>(dlsym(lib, "nvmlInit_v2"));
        device_count_ = reinterpret_cast<DeviceCountFn>(dlsym(lib, "nvmlDeviceGetCount_v2"));
        device_by_index_ =
            reinterpret_cast<DeviceByIndexFn>(dlsym(lib, "nvmlDeviceGetHandleByIndex_v2"));
        processes_ = reinterpret_cast<ProcessesFn>(
            dlsym(lib, "nvmlDeviceGetComputeRunningProcesses_v3"));
        ready_ = init && device_count_ && device_by_index_ && processes_ && init() == kSuccess;
    }

    std::optional<std::vector<ProcessInfo>> compute_processes(Device device) const {
        unsigned int count = 0;
        const Return status = processes_(device, &count, nullptr);
        if (status == kSuccess) return std::vector<ProcessInfo>{};
        if (status != kInsufficientSize) return std::nullopt;
        // Room for processes that start between the two calls.
        std::vector<ProcessInfo> processes(count + 8);
        count = static_cast<unsigned int>(processes.size());
        if (processes_(device, &count, processes.data()) != kSuccess) return std::nullopt;
        processes.resize(count);
        return processes;
    }

    bool ready_ = false;
    DeviceCountFn device_count_ = nullptr;
    DeviceByIndexFn device_by_index_ = nullptr;
    ProcessesFn processes_ = nullptr;
};

// Multiprocess servers keep their GPU memory in workers, not in the process
// Lemonade launched. Without CONFIG_PROC_CHILDREN only the root is counted.
std::vector<int> process_tree(const std::string& proc_root, int pid) {
    std::vector<int> tree{pid};
    std::set<int> listed{pid};
    for (size_t i = 0; i < tree.size(); ++i) {
        std::error_code ec;
        const std::string tasks = proc_root + "/" + std::to_string(tree[i]) + "/task";
        for (fs::directory_iterator task(tasks, ec), end; !ec && task != end; task.increment(ec)) {
            std::ifstream in(task->path() / "children");
            int child = 0;
            while (in >> child) {
                if (listed.insert(child).second) tree.push_back(child);
            }
        }
    }
    return tree;
}

std::string accel_driver(const std::string& device_path) {
    std::error_code ec;
    const std::string node = fs::path(device_path).filename().string();
    return fs::read_symlink("/sys/class/accel/" + node + "/device/driver", ec)
        .filename()
        .string();
}

std::optional<uint64_t> read_gpu_bytes(int pid,
                                       const std::string& proc_dir,
                                       const std::set<std::string>& seen,
                                       std::set<std::string>& clients) {
    std::error_code ec;
    fs::directory_iterator fds(proc_dir + "/fd", ec);
    if (ec) return std::nullopt;

    uint64_t total = 0;
    bool has_kfd = false;
    bool has_amdgpu_client = false;
    bool has_npu = false;
    bool has_nvidia = false;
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
        DrmClientMemory client = read_drm_client(fdinfo);
        if (client.driver.empty()) {
            // Skip a descriptor closed while we iterated. One still open whose fdinfo
            // is unreadable or lacks drm-* keys (kernels before 5.19) would make the
            // total silently miss its GPU memory.
            const std::string still = fs::read_symlink(entry.path(), link_ec).string();
            if (link_ec || still != target) continue;
            return std::nullopt;
        }
        // amdgpu gtt and vram are not in RSS; its cpu region is.
        if (client.driver != "amdgpu" || client.client.empty() ||
            (!client.gtt && !client.vram)) {
            return std::nullopt;
        }
        has_amdgpu_client = true;
        if (!seen.count(client.client) && clients.insert(client.client).second) {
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

std::optional<uint64_t> sample_process_memory_bytes(int pid, const std::string& proc_root) {
    if (pid <= 0) return std::nullopt;
    const std::vector<int> tree = process_tree(proc_root, pid);
    std::set<std::string> seen;
    uint64_t total = 0;
    for (size_t i = 0; i < tree.size(); ++i) {
        const std::string proc_dir = proc_root + "/" + std::to_string(tree[i]);
        std::set<std::string> clients;
        const std::optional<uint64_t> gpu = read_gpu_bytes(tree[i], proc_dir, seen, clients);
        // A child's file-backed and shared pages are mostly the libraries and
        // shared memory it maps beside the root, already in the root's VmRSS, so
        // only its anonymous pages are added. Pages a forked child still shares
        // copy-on-write with its parent are the exception and count twice.
        // Read last so a process that exits mid-sample reads as gone.
        const std::optional<uint64_t> ram =
            read_status_bytes(proc_dir, i == 0 ? "VmRSS:" : "RssAnon:");
        // A child that exited or is a zombie has no memory lines and holds nothing.
        if (!ram && i > 0) continue;
        if (!gpu || !ram) return std::nullopt;
        // Only now, so a client shared with a child that exited is still counted.
        seen.insert(clients.begin(), clients.end());
        total += *ram + *gpu;
    }
    return total;
}

std::optional<uint64_t> sample_process_memory_bytes(int pid) {
    return sample_process_memory_bytes(pid, "/proc");
}

} // namespace lemon
