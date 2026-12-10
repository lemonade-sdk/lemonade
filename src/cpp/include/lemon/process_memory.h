#pragma once

#include <cstdint>
#include <optional>

namespace lemon {

// Physical memory attributable to one process: its resident pages plus the GPU
// memory allocated through it, each page counted once. nullopt when the process
// is gone, or when the platform or GPU driver offers no per-process counters that
// support an estimate.
std::optional<uint64_t> sample_process_memory_bytes(int pid);

} // namespace lemon
