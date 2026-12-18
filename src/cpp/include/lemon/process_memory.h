#pragma once

#include <cstdint>
#include <optional>

namespace lemon {

std::optional<uint64_t> sample_process_memory_bytes(int pid);

} // namespace lemon
