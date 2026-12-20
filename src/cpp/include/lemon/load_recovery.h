#pragma once

#include <cerrno>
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

// The exit code a shell reports for a program the system refused to start: 127
// when it is missing, 126 when it cannot be executed. Every other error (no
// memory, too many open files, file busy) may pass, so it gets the generic 1.
// `system_error` is errno, or GetLastError() on Windows.
inline int spawn_failure_exit_code(unsigned long system_error) {
#ifdef _WIN32
    switch (system_error) {
        case 2:    // ERROR_FILE_NOT_FOUND
        case 3:    // ERROR_PATH_NOT_FOUND
            return 127;
        case 5:    // ERROR_ACCESS_DENIED
        case 193:  // ERROR_BAD_EXE_FORMAT
        case 216:  // ERROR_EXE_MACHINE_TYPE_MISMATCH
            return 126;
        default:
            return 1;
    }
#else
    switch (system_error) {
        case ENOENT:
        case ENOTDIR:
            return 127;
        case EACCES:
        case EISDIR:
        case ELOOP:
        case ENAMETOOLONG:
        case ENOEXEC:
        case EPERM:
#ifdef __APPLE__
        case EBADARCH:
#endif
            return 126;
        default:
            return 1;
    }
#endif
}

// True when the exit code of a backend says that it can never run on this
// machine as installed, so freeing memory and starting it again gives the same
// result. Abort (134) and segmentation fault (139) are not listed: a backend
// also ends that way when an allocation fails.
inline bool is_permanent_start_failure(int exit_code) {
    switch (static_cast<std::uint32_t>(exit_code)) {
        case 126:  // found, but cannot be executed
        case 127:  // program or shared library not found
#ifdef _WIN32
        case 0xC000001Du:  // STATUS_ILLEGAL_INSTRUCTION
        case 0xC0000135u:  // STATUS_DLL_NOT_FOUND
        case 0xC0000139u:  // STATUS_ENTRYPOINT_NOT_FOUND
#else
        case 132:  // 128 + SIGILL: the CPU lacks an instruction
#endif
            return true;
        default:
            return false;
    }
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
