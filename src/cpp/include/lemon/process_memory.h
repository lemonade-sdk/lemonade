#pragma once

#include <cstdint>
#include <optional>
#include <string>

namespace lemon {

std::optional<uint64_t> sample_process_memory_bytes(int pid);

#ifdef __linux__
// Reads proc_root laid out like /proc, so tests can describe a process tree.
std::optional<uint64_t> sample_process_memory_bytes(int pid, const std::string& proc_root);
#endif

} // namespace lemon
