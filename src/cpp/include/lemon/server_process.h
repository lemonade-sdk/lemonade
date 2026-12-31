#pragma once

#include <functional>
#include <string>
#include <utility>
#include <vector>

#include "lemon/backends/backend_descriptor.h"
#include "lemon/utils/process_manager.h"

namespace lemon {

namespace utils {
struct ContainerStatus;
}  // namespace utils

struct ServerCommand {
    std::string program;
    std::vector<std::string> args;
    std::vector<std::pair<std::string, std::string>> env;
    std::vector<std::string> model_files;
    int port = 0;
    // Polled until it answers before the load completes, then polled by the
    // backend watchdog for as long as the server runs.
    std::string ready_endpoint = "/health";
};

// Whether the server behind a ServerProcess is still there, for a process
// whose handle() is not the server itself.
struct ServerPresence {
    enum class State { Present, Gone, Unknown };
    State state = State::Unknown;
    std::string detail;  // what was found, for logs and reset reasons
};

struct ProcessOutput {
    bool inherit = false;
    bool filter_health_logs = false;
    utils::ProcessLineClassifier classify_line;
};

// Destroying a ServerProcess stops its server, so a load that throws after
// start() cannot leave the process running.
class ServerProcess {
public:
    explicit ServerProcess(ProcessOutput output) : output_(output) {}
    virtual ~ServerProcess();
    ServerProcess(const ServerProcess&) = delete;
    ServerProcess& operator=(const ServerProcess&) = delete;

    // Starts the server and returns the host that serves `command.port`.
    virtual std::string start(const ServerCommand& command) = 0;
    // Terminates the server, or reaps it and logs its exit code when it has
    // already exited. Does nothing when it never started.
    virtual void stop();
    virtual bool running() const;
    // For a process whose handle() is not the server, a check of the server
    // itself. The check holds copies of what it needs, so the caller can run
    // it after releasing its locks: it may run a command for seconds. Empty
    // when running() already answers for the server, as for a native one.
    virtual std::function<ServerPresence()> presence_probe() const { return {}; }
    virtual bool in_container() const { return false; }

    utils::ProcessHandle handle() const { return handle_; }
    const std::vector<std::string>& command_line() const { return command_line_; }

protected:
    void spawn(std::vector<std::string> command_line, const std::string& working_dir,
               const std::vector<std::pair<std::string, std::string>>& env);

    utils::ProcessHandle handle_{nullptr, 0};
    std::vector<std::string> command_line_;

private:
    ProcessOutput output_;
};

class NativeProcess : public ServerProcess {
public:
    explicit NativeProcess(ProcessOutput output, std::string working_dir = "")
        : ServerProcess(output), working_dir_(std::move(working_dir)) {}

    std::string start(const ServerCommand& command) override;

private:
    std::string working_dir_;
};

// The presence of the container `name`, from what the tool reports about it.
ServerPresence container_presence(const std::string& name, const utils::ContainerStatus& status);

// A backend server that runs in a container from a pinned image, through a
// `podman run` or `docker run` client that is a child of lemond. handle() is
// that client: when lemond dies it gets SIGTERM and forwards it to the
// container.
class ContainerProcess : public ServerProcess {
public:
    // `image` is <image>@<digest>; `model` names the container.
    ContainerProcess(ProcessOutput output, std::string recipe, std::string backend,
                     std::string model, ContainerPolicy policy, std::string image);
    ~ContainerProcess() override;

    std::string start(const ServerCommand& command) override;
    // Stops the container by name first: the client forwards SIGTERM into the
    // container, but SIGKILL would end only the client. The client then exits
    // on its own and is reaped quietly; the exit log is for a client that had
    // already exited before stop().
    void stop() override;
    // The client can outlive its container, for instance when the tool's own
    // state is lost, so the probe asks the tool about the container by name.
    std::function<ServerPresence()> presence_probe() const override;
    bool in_container() const override { return true; }

    const std::string& name() const { return name_; }

private:
    std::string recipe_;
    std::string backend_;
    std::string model_;
    ContainerPolicy policy_;
    std::string image_;
    std::string name_;
};

}  // namespace lemon
