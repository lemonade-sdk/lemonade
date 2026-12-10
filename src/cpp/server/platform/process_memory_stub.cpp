#include <lemon/process_memory.h>

namespace lemon {

std::optional<uint64_t> sample_process_memory_bytes(int) {
    return std::nullopt;
}

} // namespace lemon
