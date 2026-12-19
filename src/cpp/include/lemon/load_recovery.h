#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

namespace lemon {

// A failed load may be retried after other models are unloaded, because the
// usual cause is memory. These rules decide when that can help, and which
// models may be unloaded for it.

struct ResidentModel {
    bool pinned = false;
    bool busy = false;
};

// True when the exit code of a backend says that it can never run on this
// machine as installed, so freeing memory and starting it again gives the same
// result. Abort (134) and segmentation fault (139) are not listed: a backend
// also ends that way when an allocation fails.
inline bool is_permanent_start_failure(int exit_code) {
#ifdef _WIN32
    switch (static_cast<std::uint32_t>(exit_code)) {
        case 0xC000001Du:  // STATUS_ILLEGAL_INSTRUCTION
        case 0xC0000135u:  // STATUS_DLL_NOT_FOUND
        case 0xC0000139u:  // STATUS_ENTRYPOINT_NOT_FOUND
            return true;
        default:
            return false;
    }
#else
    switch (exit_code) {
        case 126:  // found, but cannot be executed
        case 127:  // program or shared library not found
        case 132:  // 128 + SIGILL: the CPU lacks an instruction
            return true;
        default:
            return false;
    }
#endif
}

// The positions in `residents` of the models that may be unloaded to retry a
// failed load: neither pinned nor answering a request. When this is empty, a
// retry cannot have more memory than the first attempt had. Positions, not
// names: an old instance that still drains and its replacement share a name.
inline std::vector<std::size_t> load_recovery_victims(const std::vector<ResidentModel>& residents) {
    std::vector<std::size_t> victims;
    for (std::size_t i = 0; i < residents.size(); ++i) {
        if (!residents[i].pinned && !residents[i].busy) {
            victims.push_back(i);
        }
    }
    return victims;
}

} // namespace lemon
