#include <lemon/process_memory.h>

#include <libproc.h>
#include <sys/resource.h>

namespace lemon {

// Resident size rather than phys_footprint: llama.cpp maps the GGUF and wraps
// those clean file-backed pages in Metal buffers, which the footprint leaves out.
std::optional<uint64_t> sample_process_memory_bytes(int pid) {
    if (pid <= 0) return std::nullopt;
    rusage_info_v4 info{};
    if (proc_pid_rusage(pid, RUSAGE_INFO_V4, reinterpret_cast<rusage_info_t*>(&info)) != 0) {
        return std::nullopt;
    }
    return info.ri_resident_size;
}

} // namespace lemon
