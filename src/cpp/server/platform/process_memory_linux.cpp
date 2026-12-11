#include <lemon/process_memory.h>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <utility>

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

// VmRSS rather than smaps_rollup's Pss: Pss walks every page table, which takes
// tens of milliseconds for a large model, and it moves whenever another process
// maps or unmaps a shared library.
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
    std::string client;  // drm-pdev + drm-client-id: one DRM file, however many fds share it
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

// amdxdna prints no memory stats in fdinfo. Its buffers are shmem the process
// maps through the accel node and keeps resident, outside its RSS, so their
// mapped size is their memory. A buffer mapped twice shares one offset.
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

std::string accel_driver(const std::string& device_path) {
    std::error_code ec;
    const std::string node = fs::path(device_path).filename().string();
    return fs::read_symlink("/sys/class/accel/" + node + "/device/driver", ec)
        .filename()
        .string();
}

// GPU and NPU memory the process holds through its DRM files, or nullopt when
// it holds a device handle whose memory cannot be attributed.
std::optional<uint64_t> read_gpu_bytes(const std::string& proc_dir) {
    std::error_code ec;
    fs::directory_iterator fds(proc_dir + "/fd", ec);
    if (ec) return std::nullopt;

    uint64_t total = 0;
    bool has_kfd = false;
    bool has_amdgpu_client = false;
    bool has_npu = false;
    std::set<std::string> seen;
    for (const auto& entry : fds) {
        std::error_code link_ec;
        const std::string target = fs::read_symlink(entry.path(), link_ec).string();
        if (link_ec) continue;  // closed while we iterated
        if (target.rfind("/dev/nvidia", 0) == 0) return std::nullopt;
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
        // Only amdgpu is counted. Its gtt and vram regions are pages the process
        // does not map into its RSS (its render-node mappings show Rss 0), and
        // its cpu region is shmem that RSS already holds.
        if (client.driver != "amdgpu" || client.client.empty() ||
            (!client.gtt && !client.vram)) {
            return std::nullopt;
        }
        has_amdgpu_client = true;
        if (seen.insert(client.client).second) {
            total += client.gtt.value_or(0) + client.vram.value_or(0);
        }
    }
    // ROCm allocates through /dev/kfd, and the kernel books those buffers
    // against the process's render-node client.
    if (has_kfd && !has_amdgpu_client) return std::nullopt;
    if (has_npu) {
        const std::optional<uint64_t> npu = read_accel_mapped_bytes(proc_dir);
        if (!npu) return std::nullopt;
        total += *npu;
    }
    return total;
}

} // namespace

std::optional<uint64_t> sample_process_memory_bytes(int pid) {
    if (pid <= 0) return std::nullopt;
    const std::string proc_dir = "/proc/" + std::to_string(pid);
    const std::optional<uint64_t> gpu = read_gpu_bytes(proc_dir);
    if (!gpu) return std::nullopt;
    // Read last, so a process that exits during the sample reads as gone.
    const std::optional<uint64_t> rss = read_rss_bytes(proc_dir);
    if (!rss) return std::nullopt;
    return *rss + *gpu;
}

} // namespace lemon
