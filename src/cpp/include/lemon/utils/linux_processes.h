#pragma once

#include <string>
#include <vector>

// Process lookups through /proc, implemented on Linux only.
namespace lemon::utils::linux_processes {

// A PID alone may be recycled; with its start time it names one process.
struct ProcessId {
    int pid = 0;
    unsigned long long start_time = 0;
};

std::vector<ProcessId> descendants(int root);

// Every process whose environment holds `entry` (NAME=value). A process keeps
// it after its parent dies, unlike its place in the process tree.
std::vector<ProcessId> with_env_entry(const std::string& entry);

// False once the process has exited, including as a zombie.
bool is_running(const ProcessId& process);

}  // namespace lemon::utils::linux_processes
