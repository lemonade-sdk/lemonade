#include "lemon/utils/container_manager.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <set>
#include <sstream>
#include <stdexcept>
#include <thread>

#include "lemon/model_manager.h"
#include "lemon/utils/path_utils.h"
#include "lemon/utils/process_manager.h"

#include <lemon/utils/aixlog.hpp>

#ifndef _WIN32
#include <arpa/inet.h>
#include <cerrno>
#include <fcntl.h>
#include <netdb.h>
#include <poll.h>
#include <pwd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace fs = std::filesystem;

namespace lemon {
namespace utils {

namespace {

constexpr const char* kLabel = "ai.lemonade";
constexpr const char* kServiceAccount = "lemonade";
constexpr int kStopSeconds = 10;
constexpr int kCommandTimeoutSeconds = 60;
constexpr int kDockerInfoTimeoutSeconds = 10;
constexpr int kPullTimeoutSeconds = 3 * 3600;
constexpr const char* kRelogin = "Log out and back in";

std::string trim(const std::string& value) {
    const auto first = value.find_first_not_of(" \t\r\n");
    if (first == std::string::npos) return "";
    const auto last = value.find_last_not_of(" \t\r\n");
    return value.substr(first, last - first + 1);
}

// The process runner answers -1 for a command it killed at the timeout and,
// on Linux, for one a signal ended.
std::string inspect_failure(const CommandResult& result, int timeout_seconds) {
    if (result.exit_code == -1) {
        return "inspect did not finish within " + std::to_string(timeout_seconds) +
               " s or was killed";
    }
    const std::string output = trim(result.output);
    return "inspect exited with " + std::to_string(result.exit_code) +
           (output.empty() ? "" : ": " + output);
}

std::vector<std::string> lines_of(const std::string& text) {
    std::vector<std::string> lines;
    std::istringstream stream(text);
    for (std::string line; std::getline(stream, line);) {
        line = trim(line);
        if (!line.empty()) lines.push_back(line);
    }
    return lines;
}

#ifndef _WIN32
// Desktop distros often grant the logged-in account device access through
// ACLs rather than render membership, so this tests access itself.
bool account_opens_gpu_devices() {
    std::vector<fs::path> nodes = {"/dev/kfd"};
    std::error_code ec;
    for (const auto& entry : fs::directory_iterator("/dev/dri", ec)) {
        if (entry.path().filename().string().rfind("renderD", 0) == 0) {
            nodes.push_back(entry.path());
        }
    }
    for (const auto& node : nodes) {
        if (fs::exists(node, ec) && ::access(node.c_str(), R_OK | W_OK) != 0) return false;
    }
    return true;
}

std::string process_account() {
    struct passwd entry = {};
    struct passwd* found = nullptr;
    std::vector<char> buffer(16384);
    if (::getpwuid_r(::geteuid(), &entry, buffer.data(), buffer.size(), &found) != 0 || !found) {
        return "";
    }
    return found->pw_name;
}

std::vector<std::string> host_device_group_ids(const std::vector<std::string>& paths) {
    std::set<gid_t> gids;
    const auto add = [&gids](const fs::path& node) {
        struct stat info = {};
        // Group 0 would hand the container root's group for nothing a device needs.
        if (::stat(node.c_str(), &info) == 0 && S_ISCHR(info.st_mode) && info.st_gid != 0) {
            gids.insert(info.st_gid);
        }
    };
    for (const auto& path : paths) {
        std::error_code ec;
        if (fs::is_directory(path, ec)) {
            for (const auto& entry : fs::directory_iterator(path, ec)) add(entry.path());
        } else {
            add(path);
        }
    }
    std::vector<std::string> ids;
    for (const gid_t gid : gids) ids.push_back(std::to_string(static_cast<unsigned long>(gid)));
    return ids;
}
#endif

std::string read_file(const std::string& path) {
    std::ifstream in(path);
    std::stringstream buffer;
    buffer << in.rdbuf();
    return buffer.str();
}

CommandResult run_on_host(const std::vector<std::string>& argv, int timeout_seconds,
                          bool capture_stderr) {
    CommandResult result;
    if (argv.empty()) return result;
    const std::vector<std::string> args(argv.begin() + 1, argv.end());
    result.exit_code = ProcessManager::run_process_with_output(
        argv.front(), args,
        [&result](const std::string& line) {
            result.output += line;
            result.output += "\n";
            return true;
        },
        "", timeout_seconds, capture_stderr);
    return result;
}

// A container name accepts [A-Za-z0-9][A-Za-z0-9_.-]*. `_` is the escape
// character, so it is doubled and every other rejected byte becomes `_` plus
// two hex digits, which keeps distinct tokens distinct.
std::string name_token(const std::string& token) {
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out;
    out.reserve(token.size());
    for (const char c : token) {
        const unsigned char uc = static_cast<unsigned char>(c);
        if (std::isalnum(uc) || c == '-' || c == '.') {
            out.push_back(c);
        } else if (c == '_') {
            out += "__";
        } else {
            out.push_back('_');
            out.push_back(kHex[uc >> 4]);
            out.push_back(kHex[uc & 0xf]);
        }
    }
    return out;
}

std::string resolve_ipv4(const std::string& host) {
#ifndef _WIN32
    if (host.empty()) return "";

    in_addr numeric{};
    if (inet_pton(AF_INET, host.c_str(), &numeric) == 1) return host;

    addrinfo hints{};
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    addrinfo* results = nullptr;
    if (getaddrinfo(host.c_str(), nullptr, &hints, &results) != 0) return "";

    std::string resolved;
    for (const addrinfo* current = results; current; current = current->ai_next) {
        if (current->ai_family != AF_INET) continue;
        const auto* address = reinterpret_cast<const sockaddr_in*>(current->ai_addr);
        char buffer[INET_ADDRSTRLEN]{};
        if (inet_ntop(AF_INET, &address->sin_addr, buffer, sizeof(buffer))) {
            resolved = buffer;
            break;
        }
    }
    if (results) freeaddrinfo(results);
    return resolved;
#else
    return host;
#endif
}

bool is_loopback_host(const std::string& host) {
    if (host == "localhost" || host == "::1") return true;
#ifndef _WIN32
    in_addr address{};
    return inet_pton(AF_INET, host.c_str(), &address) == 1 &&
           (ntohl(address.s_addr) >> 24) == 127;
#else
    return host == "127.0.0.1";
#endif
}

#ifndef _WIN32
// A non-loopback publish address can belong to the Podman host rather than to
// lemond's network namespace. Try a local bind first, then probe the address
// with a bounded nonblocking connection when the address is not local.
bool host_port_available(const std::string& host, int port) {
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(static_cast<unsigned short>(port));
    if (inet_pton(AF_INET, host.c_str(), &address.sin_addr) != 1) return false;

    const int binder = socket(AF_INET, SOCK_STREAM, 0);
    if (binder < 0) return false;
    const int bind_result =
        bind(binder, reinterpret_cast<const sockaddr*>(&address), sizeof(address));
    const int bind_error = errno;
    close(binder);
    if (bind_result == 0) return true;
    if (bind_error != EADDRNOTAVAIL) return false;

    const int probe = socket(AF_INET, SOCK_STREAM, 0);
    if (probe < 0) return false;
    const int flags = fcntl(probe, F_GETFL, 0);
    if (flags < 0 || fcntl(probe, F_SETFL, flags | O_NONBLOCK) < 0) {
        close(probe);
        return false;
    }
    const int connect_result =
        connect(probe, reinterpret_cast<const sockaddr*>(&address), sizeof(address));
    if (connect_result == 0) {
        close(probe);
        return false;
    }
    if (errno != EINPROGRESS) {
        const bool available = errno == ECONNREFUSED;
        close(probe);
        return available;
    }

    pollfd ready{probe, POLLOUT, 0};
    if (poll(&ready, 1, 50) <= 0) {
        close(probe);
        return false;
    }
    int error = 0;
    socklen_t error_size = sizeof(error);
    const int option_result = getsockopt(probe, SOL_SOCKET, SO_ERROR, &error, &error_size);
    close(probe);
    if (option_result != 0 || error == 0) return false;
    return error == ECONNREFUSED;
}
#endif

}  // namespace

ContainerHost ContainerHost::real() {
    ContainerHost host;
    host.on_path = [](const std::string& name) { return !find_executable_in_path(name).empty(); };
#ifdef _WIN32
    host.gpu_devices_accessible = []() { return false; };
    host.account = []() { return std::string(); };
    host.device_group_ids = [](const std::vector<std::string>&) {
        return std::vector<std::string>();
    };
#else
    host.gpu_devices_accessible = account_opens_gpu_devices;
    host.account = process_account;
    host.uid = []() { return ::geteuid(); };
    host.device_group_ids = host_device_group_ids;
#endif
    host.env = [](const std::string& name) {
        const char* value = std::getenv(name.c_str());
        return std::string(value ? value : "");
    };
#ifdef _WIN32
    host.is_root = []() { return false; };
#else
    host.is_root = []() { return ::geteuid() == 0; };
#endif
    host.read_file = [](const std::string& path) { return utils::read_file(path); };
#ifndef _WIN32
    host.port_available = host_port_available;
#endif
    host.run = run_on_host;
    return host;
}

ContainerManager::ContainerManager(ContainerHost host) : host_(std::move(host)) {}

ContainerManager& ContainerManager::global() {
    static ContainerManager instance;
    return instance;
}

void ContainerManager::validate_backend_host(const std::string& host) const {
    if (!is_loopback_host(host) &&
        host_.env("LEMONADE_PODMAN_ALLOW_NON_LOOPBACK") != "1") {
        throw std::runtime_error(
            "LEMONADE_PODMAN_HOST must be a loopback address unless "
            "LEMONADE_PODMAN_ALLOW_NON_LOOPBACK=1 is set: " + host);
    }
}

std::string ContainerManager::rootless_backend_host() const {
    const std::string configured = host_.env("LEMONADE_PODMAN_HOST");
    std::string resolved;
    {
        std::lock_guard<std::mutex> lock(rootless_backend_host_mutex_);
        if (rootless_backend_host_cache_ && configured == rootless_backend_host_configured_) {
            resolved = *rootless_backend_host_cache_;
        } else {
            resolved = "127.0.0.1";
            if (!configured.empty()) {
                resolved = resolve_ipv4(configured);
                if (resolved.empty()) {
                    throw std::runtime_error(
                        "LEMONADE_PODMAN_HOST must resolve to an IPv4 address: " + configured);
                }
            }
            rootless_backend_host_configured_ = configured;
            rootless_backend_host_cache_ = resolved;
        }
    }
    validate_backend_host(resolved);
    return resolved;
}

int ContainerManager::find_free_port(int start_port) const {
    if (!rootless_podman()) return ProcessManager::find_free_port(start_port);

    const std::string host = rootless_backend_host();
    if (host == "127.0.0.1" || !host_.port_available) {
        return ProcessManager::find_free_port(start_port);
    }
    for (int port = start_port; port < start_port + 1000; ++port) {
        if (host_.port_available(host, port)) return port;
    }
    return -1;
}

std::optional<ContainerTool> ContainerManager::tool() const {
    if (host_.on_path("podman")) return ContainerTool::Podman;
    // A client-only installation must not try to start a local engine.
    if (!host_.env("CONTAINER_HOST").empty() && host_.on_path("podman-remote")) {
        return ContainerTool::Podman;
    }
    if (host_.on_path("docker")) return ContainerTool::Docker;
    return std::nullopt;
}

const char* ContainerManager::tool_name(ContainerTool tool) const {
    if (tool == ContainerTool::Docker) return "docker";
    return host_.on_path("podman") ? "podman" : "podman-remote";
}

std::optional<bool> ContainerManager::podman_info_rootless() const {
    {
        std::lock_guard<std::mutex> lock(podman_mode_mutex_);
        if (podman_rootless_) return podman_rootless_;
    }
    const CommandResult info = host_.run(
        {tool_name(ContainerTool::Podman), "info", "--format",
         "{{.Host.Security.Rootless}} {{.Host.NetworkBackend}} {{.Host.OCIRuntime.Name}}"},
        kCommandTimeoutSeconds, /*capture_stderr=*/false);
    if (info.exit_code != 0) return std::nullopt;
    std::istringstream fields(info.output);
    std::string rootless_field;
    std::string backend;
    std::string runtime;
    fields >> rootless_field >> backend >> runtime;
    const bool rootless = rootless_field == "true";
    std::lock_guard<std::mutex> lock(podman_mode_mutex_);
    podman_network_backend_ = backend;
    podman_oci_runtime_ = runtime;
    // Asked again while rootless Podman lacks crun, so installing it takes
    // effect without restarting lemond.
    if (!needs_crun(rootless, runtime)) podman_rootless_ = rootless;
    return rootless;
}

bool ContainerManager::needs_crun(bool rootless, const std::string& runtime) {
    return rootless && !runtime.empty() && runtime != "crun";
}

bool ContainerManager::rootless_podman() const {
    return tool() == ContainerTool::Podman && podman_info_rootless().value_or(true);
}

bool ContainerManager::expect_rootless() const {
    {
        std::lock_guard<std::mutex> lock(podman_mode_mutex_);
        if (podman_rootless_) return *podman_rootless_;
    }
    if (host_.env("CONTAINER_HOST").empty()) return !host_.is_root();
    return own_podman_socket();
}

bool ContainerManager::own_podman_socket() const {
    // A socket in the account's own runtime directory is its podman.socket,
    // which runs rootless Podman outside lemond's sandbox.
    const std::string container_host = host_.env("CONTAINER_HOST");
    const std::string runtime_dir = host_.env("XDG_RUNTIME_DIR");
    if (!runtime_dir.empty()) {
        return container_host.rfind("unix://" + runtime_dir + "/", 0) == 0;
    }
    if (!host_.uid) return false;
    const std::string own_runtime_dir = "/run/user/" + std::to_string(host_.uid());
    return container_host.rfind("unix://" + own_runtime_dir + "/", 0) == 0;
}

bool ContainerManager::local_podman_account() const {
    return host_.env("CONTAINER_HOST").empty() || own_podman_socket();
}

std::vector<SetupFailure> ContainerManager::check_host() const {
    std::vector<SetupFailure> failures;
    const bool service = host_.account() == kServiceAccount;
    const std::string member = service ? kServiceAccount : "$USER";
    const std::string apply = service ? "sudo systemctl restart lemond" : kRelogin;
    const std::optional<ContainerTool> chosen = tool();
    if (chosen == ContainerTool::Docker) {
        const CommandResult info = host_.run(
            {"docker", "info", "--format", "{{.OperatingSystem}}|{{json .SecurityOptions}}"},
            kDockerInfoTimeoutSeconds, /*capture_stderr=*/false);
        const std::string install = install_command(host_.read_file("/etc/os-release"), "podman", "Podman");
        if (info.exit_code != 0) {
            failures.push_back({"docker_access", "The Docker daemon refuses the account",
                                {"sudo usermod -aG docker " + member}, apply});
        } else if (info.output.find("Docker Desktop") != std::string::npos) {
            // Its containers run in a VM that has no access to the host GPU.
            failures.push_back(
                {"docker_desktop", "Docker Desktop cannot give containers the GPU", {install}, ""});
        } else if (info.output.find("name=rootless") != std::string::npos) {
            // Rootless Docker can neither publish a port from an --internal
            // network nor expose the container's address to lemond.
            failures.push_back(
                {"docker_rootless", "Rootless Docker cannot run container backends", {install}, ""});
        }
        return failures;
    }
    // With neither tool, the user is told to install Podman, so its group
    // check applies as well.
    if (!chosen) {
        if (host_.on_path("podman-remote")) {
            failures.push_back({"container_tool", "Podman remote endpoint is not configured",
                                {"Set CONTAINER_HOST to the host Podman socket"}, ""});
            return failures;
        }
        failures.push_back({"container_tool", "podman is not on PATH",
                            {install_command(host_.read_file("/etc/os-release"), "podman", "Podman")}, ""});
    }
    if (local_podman_account() && expect_rootless() && !host_.gpu_devices_accessible()) {
        failures.push_back({"device_groups", "Account cannot open the GPU devices",
                            {"sudo usermod -aG render " + member}, apply});
    }
    return failures;
}

std::optional<SetupFailure> ContainerManager::check_podman() const {
    if (tool() != ContainerTool::Podman) return std::nullopt;
    // A foreign Podman socket uses the daemon account's groups and ID mappings,
    // not the client's. The account's own socket still uses its local ranges.
    if (local_podman_account() && host_.account() == kServiceAccount &&
        expect_rootless() && host_.on_path("getsubids")) {
        const auto has_range = [this](const std::vector<std::string>& argv) {
            const CommandResult result =
                host_.run(argv, kCommandTimeoutSeconds, /*capture_stderr=*/false);
            return result.exit_code == 0 && !trim(result.output).empty();
        };
        if (!has_range({"getsubids", kServiceAccount}) ||
            !has_range({"getsubids", "-g", kServiceAccount})) {
            return SetupFailure{"subordinate_ids",
                                "getsubids lemonade or getsubids -g lemonade prints no range",
                                {"Ask the host's administrator to allocate 65,536 subordinate "
                                 "UIDs and GIDs to lemonade"},
                                "sudo systemctl restart lemond"};
        }
    }
    const std::optional<bool> rootless = podman_info_rootless();
    if (!rootless) {
        // A shell may not have the same CONTAINER_HOST as lemond.
        const std::string container_host = host_.env("CONTAINER_HOST");
        const std::string command = std::string(tool_name(ContainerTool::Podman)) + " info";
        std::string step = "Run `" + command + "` and fix the error it prints";
        if (own_podman_socket()) {
            step = "systemctl --user enable --now podman.socket";
        } else if (!container_host.empty()) {
            step = "Run `" + command + "` with CONTAINER_HOST=" + container_host +
                   " and fix the error it prints";
        }
        return SetupFailure{"podman_info", "`" + command + "` fails", {step}, ""};
    }
    std::string runtime;
    {
        std::lock_guard<std::mutex> lock(podman_mode_mutex_);
        runtime = podman_oci_runtime_;
    }
    // Rootless containers reach the GPU through the account's render group,
    // which only crun keeps (keep-groups); runc resets supplementary groups.
    if (needs_crun(*rootless, runtime)) {
        return SetupFailure{
            "oci_runtime",
            "Rootless Podman runs containers with " + runtime + ", which cannot give them the GPU",
            {local_podman_account()
                 ? install_command(host_.read_file("/etc/os-release"), "crun", "crun")
                 : "Install crun on the Podman host and configure Podman to use it"}, ""};
    }
    // Podman 4's CNI backend gives an internal network no gateway on the host,
    // so rootful lemond cannot reach the container's address (see run_command).
    std::string backend;
    {
        std::lock_guard<std::mutex> lock(podman_mode_mutex_);
        backend = podman_network_backend_;
    }
    if (!*rootless && backend == "cni") {
        const bool service = host_.account() == kServiceAccount;
        std::string step = "Run lemond as a regular account to use rootless Podman";
        std::string apply;
        if (!host_.on_path("podman")) {
            step = "Set CONTAINER_HOST to a rootless Podman socket on the host";
            if (service) {
                step += " (in /etc/default/lemond for lemond.service)";
            }
            apply = "Restart lemond with the updated environment (sudo systemctl restart lemond "
                    "for lemond.service, or recreate the Docker container if applicable)";
        } else if (!host_.env("CONTAINER_HOST").empty()) {
            step = service ? "Remove CONTAINER_HOST from /etc/default/lemond to use rootless Podman"
                           : "Unset CONTAINER_HOST to use rootless Podman";
            if (service) apply = "sudo systemctl restart lemond";
        }
        return SetupFailure{
            "rootful_cni",
            "Rootful Podman's CNI network backend gives lemond no route to its containers",
            {step}, apply};
    }
    return std::nullopt;
}

std::optional<SetupFailure> ContainerManager::check_selinux() const {
    // Hosts without SELinux have no /sys/fs/selinux, so both reads come back empty.
    const bool enforcing = host_.read_file("/sys/fs/selinux/enforce").compare(0, 1, "1") == 0;
    const bool devices_allowed =
        host_.read_file("/sys/fs/selinux/booleans/container_use_devices").compare(0, 1, "0") != 0;
    if (enforcing && !devices_allowed) {
        return SetupFailure{"selinux",
                            "SELinux is enforcing and the container_use_devices boolean is off",
                            {"sudo setsebool -P container_use_devices 1"}, ""};
    }
    return std::nullopt;
}

std::vector<std::string> SetupReport::ids() const {
    std::vector<std::string> ids;
    for (const auto& failure : failures) ids.push_back(failure.id);
    return ids;
}

std::string SetupReport::message() const {
    std::string text;
    for (const auto& failure : failures) {
        if (!text.empty()) text += '\n';
        text += failure.message;
    }
    return text;
}

std::string SetupReport::action() const {
    std::vector<std::string> steps;
    std::vector<std::string> applies;
    for (const auto& failure : failures) {
        steps.insert(steps.end(), failure.steps.begin(), failure.steps.end());
        if (!failure.apply.empty() &&
            std::find(applies.begin(), applies.end(), failure.apply) == applies.end()) {
            applies.push_back(failure.apply);
        }
    }
    steps.insert(steps.end(), applies.begin(), applies.end());
    if (steps.size() == 1) return steps.front();
    std::string text;
    for (size_t i = 0; i < steps.size(); ++i) {
        if (i > 0) text += '\n';
        text += std::to_string(i + 1) + ". " + steps[i];
    }
    return text;
}

std::string SetupReport::text() const {
    std::string text;
    for (const auto& line : lines_of(message())) text += "\n  - " + line;
    text += "\nTo fix it:";
    for (const auto& line : lines_of(action())) text += "\n  " + line;
    return text;
}

std::vector<std::string> ContainerManager::run_command(const ContainerRunSpec& spec) const {
    const std::optional<ContainerTool> chosen = tool();
    if (!chosen) {
        throw std::runtime_error("Neither podman nor docker is on PATH");
    }
    const bool rootless = rootless_podman();
    const bool remote_rootless = rootless && !host_.env("CONTAINER_HOST").empty() &&
                                 !own_podman_socket();
    const bool disable_selinux_label = remote_rootless && !spec.mounts.empty();

    std::vector<std::string> argv = {
        tool_name(*chosen), "run", "--rm", "--init", "--name", spec.name,
        "--label", kLabel,
        "--label", std::string(kLabel) + ".recipe=" + spec.recipe,
        "--label", std::string(kLabel) + ".backend=" + spec.backend,
        "--label", std::string(kLabel) + ".model=" + spec.model,
        "--label", std::string(kLabel) + ".port=" + std::to_string(spec.port),
        "--cap-drop=all",
        "--security-opt=no-new-privileges",
        "--pull=never",
        "--network=" + spec.network,
    };
    if (disable_selinux_label) {
        argv.push_back("--security-opt");
        argv.push_back("label=disable");
    }

    for (const auto& device : spec.devices) {
        argv.push_back("--device");
        argv.push_back(device);
    }
    if (!spec.devices.empty()) {
        if (rootless && host_.env("CONTAINER_HOST").empty()) {
            argv.push_back("--group-add");
            argv.push_back("keep-groups");
        } else if (rootless) {
            // The Podman API rejects keep-groups; this is the crun annotation it sets.
            argv.push_back("--annotation");
            argv.push_back("run.oci.keep_original_groups=1");
        } else {
            // Docker resolves a group name in the image's /etc/group, where it
            // may be missing or numbered differently from the device nodes. An
            // image that runs as root opens them as their owner; one that does
            // not needs every group that owns one, such as video for a /dev/kfd
            // that is not render's.
            for (const auto& gid : host_.device_group_ids(spec.devices)) {
                argv.push_back("--group-add");
                argv.push_back(gid);
            }
        }
    }
    if (rootless && spec.user) {
        // Container root is the account itself, so a root image reads the
        // model files as their owner. An image with its own user would read
        // them as an unmapped subordinate ID; keep-id maps the account onto
        // that user instead.
        argv.push_back("--userns=keep-id:uid=" + std::to_string(spec.user->uid) +
                       ",gid=" + std::to_string(spec.user->gid));
    }
    for (const auto& capability : spec.cap_add) {
        argv.push_back("--cap-add");
        argv.push_back(capability);
    }
    const std::string mount_options = remote_rootless ? ":ro" : ":ro,z";
    for (const auto& mount : spec.mounts) {
        // -v splits its argument on ':'.
        if (mount.source.find(':') != std::string::npos) {
            throw std::runtime_error("Cannot mount " + mount.source +
                                     " into a container: its path contains ':'");
        }
        argv.push_back("-v");
        argv.push_back(mount.source + ":" + mount.destination + mount_options);
    }
    argv.push_back("--env");
    argv.push_back("HOME=/tmp");
    for (const auto& [key, value] : spec.env) {
        argv.push_back("--env");
        argv.push_back(key + "=" + value);
    }
    // lemond reaches a rootless container through this published port and a
    // rootful one at the container's address on its network.
    if (rootless) {
        const std::string port = std::to_string(spec.port);
        const std::string backend_host =
            spec.backend_host.empty() ? rootless_backend_host() : spec.backend_host;
        validate_backend_host(backend_host);
        argv.push_back("-p");
        argv.push_back(backend_host + ":" + port + ":" + port);
    }

    argv.push_back(spec.image);
    argv.insert(argv.end(), spec.command.begin(), spec.command.end());
    return argv;
}

CommandResult ContainerManager::invoke(const std::vector<std::string>& args,
                                       int timeout_seconds, bool capture_stderr) const {
    const std::optional<ContainerTool> chosen = tool();
    if (!chosen) {
        throw std::runtime_error("Neither podman nor docker is on PATH");
    }
    std::vector<std::string> argv = {tool_name(*chosen)};
    argv.insert(argv.end(), args.begin(), args.end());
    return host_.run(argv, timeout_seconds, capture_stderr);
}

bool ContainerManager::has_image(const std::string& image) const {
    if (!tool()) return false;
    return invoke({"image", "inspect", "--format", "{{.Id}}", image}, kCommandTimeoutSeconds)
               .exit_code == 0;
}

void ContainerManager::pull(const std::string& image,
                            const DownloadProgressCallback& progress) const {
    const std::optional<ContainerTool> chosen = tool();
    if (!chosen) {
        throw std::runtime_error("Neither podman nor docker is on PATH");
    }
    LOG(INFO, "Container") << "Pulling " << image << std::endl;

    DownloadProgress p;
    p.file = image;
    p.file_index = 1;
    p.total_files = 1;
    if (progress && !progress(p)) {
        throw std::runtime_error("Pull of " + image + " cancelled");
    }

    // Layer lines are the only progress either tool prints without a
    // terminal: Docker's "<layer>: Pulling fs layer" and "<layer>: Pull
    // complete", and Podman's "Copying blob <digest>" and "... done".
    std::set<std::string> layers;
    std::set<std::string> finished;
    std::string output;
    bool cancelled = false;
    const std::vector<std::string> args = {"pull", image};
    const int exit_code = ProcessManager::run_process_with_output(
        tool_name(*chosen), args,
        [&](const std::string& raw) {
            const std::string line = trim(raw);
            output += line + "\n";
            std::string layer;
            bool done = false;
            if (line.rfind("Copying blob ", 0) == 0) {
                std::istringstream words(line.substr(13));
                words >> layer;
                done = line.find(" done") != std::string::npos ||
                       line.find("skipped") != std::string::npos;
            } else if (const auto colon = line.find(": "); colon != std::string::npos) {
                layer = line.substr(0, colon);
                const std::string status = line.substr(colon + 2);
                if (status != "Pulling fs layer" && status != "Pull complete" &&
                    status != "Already exists") {
                    layer.clear();
                }
                done = status == "Pull complete" || status == "Already exists";
            }
            if (layer.empty()) return true;
            layers.insert(layer);
            if (done) finished.insert(layer);
            if (progress) {
                p.percent = static_cast<int>(finished.size() * 99 / layers.size());
                if (!progress(p)) {
                    cancelled = true;
                    return false;
                }
            }
            return true;
        },
        "", kPullTimeoutSeconds, /*capture_stderr=*/true);

    if (cancelled) {
        throw std::runtime_error("Pull of " + image + " cancelled");
    }
    if (exit_code != 0) {
        throw std::runtime_error("Failed to pull " + image + ": " + trim(output));
    }
    p.percent = 100;
    p.complete = true;
    if (progress) progress(p);
}

void ContainerManager::remove_image(const std::string& image) const {
    if (!tool()) return;
    const CommandResult result = invoke({"rmi", image}, kCommandTimeoutSeconds);
    if (result.exit_code == 0) return;
    std::string output = result.output;
    std::transform(output.begin(), output.end(), output.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    if (output.find("image not known") != std::string::npos ||
        output.find("no such image") != std::string::npos) {
        return;
    }
    LOG(WARNING, "Container") << "Could not remove image " << image << ": "
                              << trim(result.output) << std::endl;
}

void ContainerManager::create_network(const std::string& name) const {
    remove_network(name);
    std::vector<std::string> args = {"network", "create", "--internal", "--label", kLabel};
    // Rootless Podman starts the network's DNS server through the account's
    // systemd user manager, which lemond.service's account does not have.
    // Rootful Podman keeps DNS because netavark gives an internal network
    // without it no gateway (see run_command).
    if (rootless_podman()) args.push_back("--disable-dns");
    args.push_back(name);
    const CommandResult result = invoke(args, kCommandTimeoutSeconds);
    if (result.exit_code != 0) {
        throw std::runtime_error("Could not create the network " + name + ": " +
                                 trim(result.output));
    }
}

void ContainerManager::remove_container(const std::string& name) const {
    if (!tool()) return;
    invoke({"rm", "-f", name}, kCommandTimeoutSeconds);
}

void ContainerManager::remove_network(const std::string& name) const {
    if (!tool()) return;
    // A container started with --rm leaves its network asynchronously, so the
    // network can still be in use for a moment after the container is gone.
    for (int attempt = 0; attempt < 20; ++attempt) {
        const CommandResult result = invoke({"network", "rm", name}, kCommandTimeoutSeconds);
        if (result.exit_code == 0) return;
        std::string output = result.output;
        std::transform(output.begin(), output.end(), output.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        if (output.find("no such network") != std::string::npos ||
            output.find("not found") != std::string::npos) {
            return;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(250));
    }
    LOG(WARNING, "Container") << "Could not remove network " << name << std::endl;
}

void ContainerManager::stop(const std::string& name) const {
    if (!tool()) return;
    const CommandResult result =
        invoke({"stop", "--time", std::to_string(kStopSeconds), name}, kStopSeconds + 30);
    if (result.exit_code != 0) {
        LOG(DEBUG, "Container") << "stop " << name << " exited with " << result.exit_code << ": "
                                << trim(result.output) << std::endl;
    }
    remove_container(name);
    remove_network(name);
}

std::string ContainerManager::address(const std::string& name) const {
    if (!tool()) return "";
    const CommandResult result = invoke(
        {"inspect", "--type", "container", "--format",
         "{{range .NetworkSettings.Networks}}{{.IPAddress}}{{end}}", name},
        kCommandTimeoutSeconds, /*capture_stderr=*/false);
    return result.exit_code == 0 ? trim(result.output) : "";
}

std::string ContainerManager::describe_address(const std::string& name,
                                               int timeout_seconds) const {
    if (!tool()) return "neither podman nor docker is on PATH";
    const CommandResult result = invoke(
        {"inspect", "--type", "container", "--format",
         "{{range .NetworkSettings.Networks}}{{.IPAddress}}{{end}}", name},
        timeout_seconds, /*capture_stderr=*/false);
    if (result.exit_code != 0) return inspect_failure(result, timeout_seconds);
    const std::string address = trim(result.output);
    return address.empty() ? "none" : address;
}

std::string ContainerManager::describe(const std::string& name, int timeout_seconds) const {
    if (!tool()) return "neither podman nor docker is on PATH";
    const CommandResult result = invoke(
        {"inspect", "--type", "container", "--format",
         "State={{json .State}} Networks={{json .NetworkSettings.Networks}}", name},
        timeout_seconds);
    if (result.exit_code != 0) return inspect_failure(result, timeout_seconds);
    return trim(result.output);
}

std::string ContainerManager::container_name(int instance, const std::string& recipe,
                                             const std::string& backend,
                                             const std::string& model) {
    return "lemonade-" + std::to_string(instance) + "-" + name_token(recipe) + "-" +
           name_token(backend) + "-" + name_token(model);
}

std::string ContainerManager::install_command(const std::string& os_release,
                                              const std::string& package,
                                              const std::string& name) {
    std::string id;
    std::string id_like;
    for (const auto& line : lines_of(os_release)) {
        const auto eq = line.find('=');
        if (eq == std::string::npos) continue;
        const std::string key = line.substr(0, eq);
        std::string value = line.substr(eq + 1);
        if (value.size() >= 2 && (value.front() == '"' || value.front() == '\'') &&
            value.back() == value.front()) {
            value = value.substr(1, value.size() - 2);
        }
        if (key == "ID") id = value;
        if (key == "ID_LIKE") id_like = value;
    }

    std::vector<std::string> candidates;
    if (!id.empty()) candidates.push_back(id);
    std::istringstream words(id_like);
    for (std::string word; words >> word;) candidates.push_back(word);

    for (const auto& candidate : candidates) {
        if (candidate == "debian") return "sudo apt install " + package;
        if (candidate == "fedora") return "sudo dnf install " + package;
        if (candidate == "arch") return "sudo pacman -S " + package;
    }
    return "Install " + name + " with the host's package manager";
}

bool ContainerManager::allowed_image(const std::string& image) {
    for (const std::string prefix : {"docker.io/kyuz0/", "ghcr.io/peonist-ai/", "ghcr.io/gufo-org/"}) {
        if (image.size() > prefix.size() && image.compare(0, prefix.size(), prefix) == 0) {
            return true;
        }
    }
    return false;
}

std::vector<ContainerMount> ContainerManager::model_mounts(const std::string& host_path,
                                                           const std::string& destination) {
    std::error_code ec;
    const fs::path source = fs::canonical(fs::path(host_path), ec);
    if (ec) {
        throw std::runtime_error("Model file '" + host_path + "' does not exist");
    }
    if (fs::is_regular_file(source, ec)) {
        return {{source.string(), destination}};
    }
    // A socket or FIFO would pass a channel, such as the container tool's own
    // socket, into the backend; a read-only mount does not stop connect().
    if (!fs::is_directory(source, ec)) {
        throw std::runtime_error("Model file '" + host_path + "' is not a regular file");
    }
    std::vector<ContainerMount> mounts;
    const fs::path named = fs::path(host_path).lexically_normal();
    for (const auto& entry : fs::recursive_directory_iterator(named, ec)) {
        if (!entry.is_regular_file(ec)) continue;
        const fs::path file = fs::canonical(entry.path(), ec);
        if (ec) {
            throw std::runtime_error("Model file '" + entry.path().string() +
                                     "' links to a file that does not exist");
        }
        const std::string relative = entry.path().lexically_relative(named).generic_string();
        mounts.push_back({file.string(), destination + "/" + relative});
    }
    if (ec) {
        throw std::runtime_error("Cannot read model directory '" + host_path + "': " +
                                 ec.message());
    }
    std::sort(mounts.begin(), mounts.end(),
              [](const ContainerMount& a, const ContainerMount& b) {
                  return a.destination < b.destination;
              });
    return mounts;
}

}  // namespace utils
}  // namespace lemon
