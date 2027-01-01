#pragma once

#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace lemon {
struct DownloadProgress;
using DownloadProgressCallback = std::function<bool(const DownloadProgress&)>;
}  // namespace lemon

namespace lemon {
namespace utils {

enum class ContainerTool { Podman, Docker };

// The numeric user an image runs as, when it does not run as root.
struct ContainerUser {
    unsigned uid = 0;
    unsigned gid = 0;
};

struct ContainerMount {
    std::string source;       // path on the host
    std::string destination;  // path inside the container, under /mnt/models
};

// Everything one `run` needs, as plain data; the per-tool options are added
// when the command is built.
struct ContainerRunSpec {
    std::string name;
    std::string recipe;
    std::string backend;
    std::string model;
    int port = 0;
    std::string backend_host;  // resolved rootless publish address, when already known
    std::string network;
    std::vector<std::string> devices;
    std::vector<std::string> cap_add;
    std::optional<ContainerUser> user;  // nullopt when the image runs as root
    std::vector<ContainerMount> mounts;
    std::vector<std::pair<std::string, std::string>> env;
    std::string image;                 // <image>@<digest>
    std::vector<std::string> command;  // program and its arguments
};

// A failed setup check. `id` names the check for clients, `message` says what
// is missing and `steps` are the commands that fix it. `apply` is the step that
// makes a fix take effect, such as logging out and back in, which a report
// lists once, after every other step.
struct SetupFailure {
    std::string id;
    std::string message;
    std::vector<std::string> steps;
    std::string apply;
};

// Every setup step a container backend still needs, in the order the user
// takes them.
struct SetupReport {
    std::vector<SetupFailure> failures;

    bool empty() const { return failures.empty(); }
    std::vector<std::string> ids() const;
    // One failure's message per line.
    std::string message() const;
    // One step per line, numbered when there is more than one.
    std::string action() const;
    // The messages and steps as an indented list, for error text.
    std::string text() const;
};

struct CommandResult {
    int exit_code = -1;
    std::string output;  // stdout and stderr interleaved
};

// Each host read, defaulting to the real host so tests can fake every branch.
struct ContainerHost {
    std::function<bool(const std::string& name)> on_path;
    // True when this account can read and write /dev/kfd and every /dev/dri
    // render node present on the host.
    std::function<bool()> gpu_devices_accessible;
    // The numeric IDs of the groups that own these device nodes, each listed
    // once; a directory such as /dev/dri contributes every device in it.
    std::function<std::vector<std::string>(const std::vector<std::string>& paths)>
        device_group_ids;
    // The name of the account this process runs as, or "" when it is unknown.
    std::function<std::string()> account;
    // The numeric user ID used to locate the account's own runtime directory.
    std::function<unsigned int()> uid;
    // The environment variable's value, or "" when it is unset.
    std::function<std::string(const std::string& name)> env;
    std::function<bool()> is_root;
    std::function<std::string(const std::string& path)> read_file;
    // Tests whether a TCP port can be published on a host address. This can
    // probe a different network namespace from lemond.
    std::function<bool(const std::string& address, int port)> port_available;
    // Runs a command line and waits for it. Without `capture_stderr`, stderr
    // stays out of `output`, since Podman prints warnings there even when the
    // command succeeds.
    std::function<CommandResult(const std::vector<std::string>& argv, int timeout_seconds,
                                bool capture_stderr)>
        run;

    static ContainerHost real();
};

// The one object in lemond that runs Podman or Docker, the container
// counterpart of ProcessManager.
class ContainerManager {
public:
    explicit ContainerManager(ContainerHost host = ContainerHost::real());

    static ContainerManager& global();

    // Podman when it is on PATH, or podman-remote with an explicit CONTAINER_HOST.
    // Docker otherwise, nullopt when neither is available.
    std::optional<ContainerTool> tool() const;
    // Only rootless Podman publishes a port from an --internal network; under
    // rootful Podman or Docker, lemond connects at the container's address.
    bool rootless_podman() const;
    // Address used to publish and reach rootless Podman's backend port.
    // LEMONADE_PODMAN_HOST overrides the default loopback address.
    std::string rootless_backend_host() const;
    // Choose a port that is free where rootless Podman will publish it.
    int find_free_port(int start_port = 8001) const;

    // Every failed check of the tool on PATH and the account's access to it.
    // Rerun on each call, so a fix takes effect without a restart.
    std::vector<SetupFailure> check_host() const;
    // lemond.service's subordinate ID ranges, then `podman info`.
    std::optional<SetupFailure> check_podman() const;
    // The SELinux check for a backend whose devices include /dev/kfd, or
    // nullopt when it passes.
    std::optional<SetupFailure> check_selinux() const;

    std::vector<std::string> run_command(const ContainerRunSpec& spec) const;

    bool has_image(const std::string& image) const;
    void pull(const std::string& image, const DownloadProgressCallback& progress) const;
    void remove_image(const std::string& image) const;

    // Replaces any network of that name with an --internal one carrying the
    // ai.lemonade label.
    void create_network(const std::string& name) const;
    void remove_container(const std::string& name) const;
    // Stops the container with SIGTERM and SIGKILL after 10 seconds, then
    // removes it and its network.
    void stop(const std::string& name) const;
    // The container's address on its network, or "" while it has none.
    std::string address(const std::string& name) const;
    // For log lines, these say why inspect failed rather than answering as if
    // the container had no address: its address, or "none" while it has none,
    // and its state and networks as the tool prints them.
    std::string describe_address(const std::string& name, int timeout_seconds) const;
    std::string describe(const std::string& name, int timeout_seconds) const;

    // lemonade-<instance>-<recipe>-<backend>-<model>, reduced to the
    // characters a container name accepts. `instance` is the port the owning
    // lemond listens on, so two lemond instances sharing a container daemon
    // never claim each other's containers.
    static std::string container_name(int instance, const std::string& recipe,
                                      const std::string& backend, const std::string& model);
    // The command that installs `package` on the distribution `os_release`
    // describes, matched on ID, then each word of ID_LIKE. `name` is how the
    // generic step for an unknown distribution refers to it.
    static std::string install_command(const std::string& os_release, const std::string& package,
                                       const std::string& name);
    static bool allowed_image(const std::string& image);
    // Read-only mounts that put `host_path` at `destination`, each source
    // resolved through symlinks. A directory becomes one mount per file inside
    // it, because a Hugging Face cache's links point into a blobs/ folder the
    // container would not see. Throws when `host_path` does not exist.
    static std::vector<ContainerMount> model_mounts(const std::string& host_path,
                                                    const std::string& destination);

private:
    const char* tool_name(ContainerTool tool) const;
    void validate_backend_host(const std::string& host) const;
    CommandResult invoke(const std::vector<std::string>& args, int timeout_seconds,
                         bool capture_stderr = true) const;
    void remove_network(const std::string& name) const;
    // `podman info`'s answer, nullopt while it fails. Cached once it answers,
    // since setup checks run on every /system-info request.
    std::optional<bool> podman_info_rootless() const;
    // `podman info`'s answer once it has given one. Before that, rootless
    // unless lemond runs as root or CONTAINER_HOST points Podman somewhere
    // other than the account's own podman.socket.
    bool expect_rootless() const;
    bool own_podman_socket() const;
    bool local_podman_account() const;
    static bool needs_crun(bool rootless, const std::string& runtime);

    ContainerHost host_;
    mutable std::mutex rootless_backend_host_mutex_;
    mutable std::string rootless_backend_host_configured_;
    mutable std::optional<std::string> rootless_backend_host_cache_;
    mutable std::mutex podman_mode_mutex_;
    mutable std::optional<bool> podman_rootless_;
    // Podman's network backend, "netavark" or "cni", from the same answer.
    mutable std::string podman_network_backend_;
    // Podman's OCI runtime, such as "crun" or "runc", from the same answer.
    mutable std::string podman_oci_runtime_;
};

}  // namespace utils
}  // namespace lemon
