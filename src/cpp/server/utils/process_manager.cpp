#include <lemon/utils/process_manager.h>
#include <lemon/utils/process_platform.h>

#include <chrono>

namespace lemon {
namespace utils {

void StartupStderr::inspect_line(std::string_view line) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (discarded()) return;

    if (line.find("error loading model:") != std::string_view::npos) {
        reason_ = "error loading model";
    } else if (reason_.empty() && line.find("failed to bind HTTP server socket") != std::string_view::npos) {
        reason_ = "failed to bind HTTP server socket";
    }
}

void StartupStderr::finish() {
    std::lock_guard<std::mutex> lock(mutex_);
    finished_ = true;
    done_.notify_all();
}

void StartupStderr::discard() {
    std::lock_guard<std::mutex> lock(mutex_);
    discarded_ = true;
    reason_ = {};
    done_.notify_all();
}

std::string_view StartupStderr::failure_reason() {
    std::unique_lock<std::mutex> lock(mutex_);
    // The reader may still be draining pending bytes after the backend exits.
    done_.wait_for(lock, std::chrono::milliseconds(250), [this] { return finished_ || discarded(); });
    return reason_;
}

ProcessHandle ProcessManager::start_process(
    const std::string& executable,
    const std::vector<std::string>& args,
    const std::string& working_dir,
    bool inherit_output,
    bool filter_health_logs,
    const std::vector<std::pair<std::string, std::string>>& env_vars,
    const ProcessLineClassifier& classify_line,
    const std::shared_ptr<StartupStderr>& startup_stderr) {

    auto platform = create_process_platform();
    return platform->spawn(executable, args, working_dir, inherit_output, filter_health_logs, env_vars,
                           classify_line, startup_stderr);
}

void ProcessManager::stop_process(ProcessHandle handle) {
    auto platform = create_process_platform();
    platform->terminate(handle);
}

bool ProcessManager::is_running(ProcessHandle handle) {
    auto platform = create_process_platform();
    return platform->is_running(handle);
}

int ProcessManager::get_exit_code(ProcessHandle handle) {
    auto platform = create_process_platform();
    return platform->get_exit_code(handle);
}

int ProcessManager::wait_for_exit(ProcessHandle handle, int timeout_seconds) {
    auto platform = create_process_platform();
    return platform->wait_for_exit(handle, timeout_seconds);
}

int ProcessManager::reap_process(ProcessHandle handle) {
    auto platform = create_process_platform();
    return platform->reap(handle);
}

std::string ProcessManager::read_output(ProcessHandle handle, int max_bytes) {
    // Note: This is a simplified version. Full implementation would need pipes
    // for stdout/stderr capture during process creation.
    return "";
}

int ProcessManager::run_process_with_output(
    const std::string& executable,
    const std::vector<std::string>& args,
    OutputLineCallback on_line,
    const std::string& working_dir,
    int timeout_seconds,
    bool capture_stderr,
    const std::vector<std::pair<std::string, std::string>>& env_vars) {

    auto platform = create_process_platform();
    return platform->run_with_output(executable, args, on_line, working_dir, timeout_seconds,
                                     capture_stderr, env_vars);
}

void ProcessManager::kill_process(ProcessHandle handle) {
    auto platform = create_process_platform();
    platform->kill(handle);
}

void ProcessManager::terminate_process(ProcessHandle handle) {
    auto platform = create_process_platform();
    platform->terminate_without_cleanup(handle);
}

int ProcessManager::find_free_port(int start_port) {
    auto platform = create_process_platform();
    return platform->find_free_port(start_port);
}

int ProcessManager::run_command(const std::string& command, std::string& output, int timeout_seconds) {
    auto platform = create_process_platform();
    return platform->run_command(command, output, timeout_seconds);
}

} // namespace utils
} // namespace lemon
