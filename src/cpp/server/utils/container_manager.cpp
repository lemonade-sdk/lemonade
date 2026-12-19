#include "lemon/utils/container_manager.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <regex>
#include <set>
#include <sstream>
#include <stdexcept>
#include <thread>

#include <nlohmann/json.hpp>

#include "lemon/model_manager.h"
#include "lemon/utils/path_utils.h"
#include "lemon/utils/process_manager.h"

#include <lemon/utils/aixlog.hpp>

#ifndef _WIN32
#include <pwd.h>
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
    if (first == std::string::npos)
        return "";
    const auto last = value.find_last_not_of(" \t\r\n");
    return value.substr(first, last - first + 1);
}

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
        if (!line.empty())
            lines.push_back(line);
    }
    return lines;
}

#ifndef _WIN32
bool account_opens_gpu_devices() {
    std::vector<fs::path> nodes = {"/dev/kfd"};
    std::error_code ec;
    for (const auto& entry : fs::directory_iterator("/dev/dri", ec)) {
        if (entry.path().filename().string().rfind("renderD", 0) == 0) {
            nodes.push_back(entry.path());
        }
    }
    for (const auto& node : nodes) {
        if (fs::exists(node, ec) && ::access(node.c_str(), R_OK | W_OK) != 0)
            return false;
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
    if (argv.empty())
        return result;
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

}

ContainerHost ContainerHost::real() {
    ContainerHost host;
    host.on_path = [](const std::string& name) { return !find_executable_in_path(name).empty(); };
#ifdef _WIN32
    host.gpu_devices_accessible = []() { return false; };
    host.account = []() { return std::string(); };
    host.device_group_ids = [](const std::vector<std::string>&) { return std::vector<std::string>{}; };
#else
    host.gpu_devices_accessible = account_opens_gpu_devices;
    host.account = process_account;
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
    host.run = run_on_host;
    host.stream = [](const auto& argv, int timeout, const auto& on_line) {
        return ProcessManager::run_process_with_output(argv.front(), {argv.begin() + 1, argv.end()},
                                                       on_line, "", timeout, true);
    };
    host.canonical = [](const std::string& path) { return fs::canonical(path).string(); };
    host.file_kind = [](const std::string& path) {
        if (fs::is_regular_file(path))
            return ContainerFileKind::File;
        if (fs::is_directory(path))
            return ContainerFileKind::Directory;
        return ContainerFileKind::Other;
    };
    host.files = [](const std::string& path) {
        std::vector<std::string> files;
        for (const auto& entry : fs::recursive_directory_iterator(path)) {
            if (entry.is_directory() && !entry.is_symlink())
                continue;
            if (!entry.is_regular_file())
                throw std::runtime_error("Model file '" + entry.path().string() +
                                         "' is not a regular file");
            files.push_back(entry.path().string());
        }
        return files;
    };
    host.sleep = [](auto duration) { std::this_thread::sleep_for(duration); };
    return host;
}

ContainerManager::ContainerManager(ContainerHost host) : host_(std::move(host)) {
    if (!host_.on_path || !host_.gpu_devices_accessible || !host_.device_group_ids || !host_.account ||
        !host_.env || !host_.is_root || !host_.read_file || !host_.run || !host_.stream ||
        !host_.canonical || !host_.file_kind || !host_.files || !host_.sleep) {
        throw std::invalid_argument("Incomplete container host effects");
    }
}

std::optional<ContainerTool> ContainerManager::tool() const {
    if (host_.on_path("podman"))
        return ContainerTool::Podman;
    if (!host_.env("CONTAINER_HOST").empty() && host_.on_path("podman-remote"))
        return ContainerTool::Podman;
    if (host_.on_path("docker"))
        return ContainerTool::Docker;
    return std::nullopt;
}

const char* ContainerManager::tool_name(ContainerTool tool) const {
    if (tool == ContainerTool::Docker)
        return "docker";
    return host_.on_path("podman") ? "podman" : "podman-remote";
}

std::optional<bool> ContainerManager::podman_info_rootless() const {
    {
        std::lock_guard<std::mutex> lock(podman_mode_mutex_);
        if (podman_rootless_)
            return podman_rootless_;
    }
    const CommandResult info = host_.run(
        {tool_name(ContainerTool::Podman), "info", "--format",
         "{{.Host.Security.Rootless}} {{.Host.NetworkBackend}} {{.Host.OCIRuntime.Name}}"},
        kCommandTimeoutSeconds, false);
    if (info.exit_code != 0)
        return std::nullopt;
    std::istringstream fields(info.output);
    std::string rootless_field;
    std::string backend;
    std::string runtime;
    std::string extra;
    if (!(fields >> rootless_field >> backend >> runtime) ||
        (rootless_field != "true" && rootless_field != "false") ||
        (backend != "netavark" && backend != "cni") || (fields >> extra))
        return std::nullopt;
    const bool rootless = rootless_field == "true";
    std::lock_guard<std::mutex> lock(podman_mode_mutex_);
    if (!needs_crun(rootless, runtime))
        podman_rootless_ = rootless;
    podman_network_backend_ = backend;
    podman_oci_runtime_ = runtime;
    return rootless;
}

bool ContainerManager::needs_crun(bool rootless, const std::string& runtime) {
    return rootless && runtime != "crun";
}

bool ContainerManager::rootless_podman() const {
    if (tool() != ContainerTool::Podman)
        return false;
    const auto rootless = podman_info_rootless();
    if (!rootless)
        throw std::runtime_error("Cannot determine Podman runtime mode");
    return *rootless;
}

bool ContainerManager::expect_rootless() const {
    {
        std::lock_guard<std::mutex> lock(podman_mode_mutex_);
        if (podman_rootless_)
            return *podman_rootless_;
    }
    if (host_.env("CONTAINER_HOST").empty())
        return !host_.is_root();
    return own_podman_socket();
}

bool ContainerManager::own_podman_socket() const {
    const auto runtime_dir = host_.env("XDG_RUNTIME_DIR");
    return !runtime_dir.empty() &&
           host_.env("CONTAINER_HOST").rfind("unix://" + runtime_dir + "/", 0) == 0;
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
            kDockerInfoTimeoutSeconds, false);
        const std::string install =
            install_command(host_.read_file("/etc/os-release"), "podman", "Podman");
        if (info.exit_code != 0) {
            failures.push_back({"docker_access",
                                "The Docker daemon refuses the account",
                                {"sudo usermod -aG docker " + member},
                                apply});
        } else if (info.output.find("Docker Desktop") != std::string::npos) {
            failures.push_back(
                {"docker_desktop", "Docker Desktop cannot give containers the GPU", {install}, ""});
        } else if (info.output.find("name=rootless") != std::string::npos) {
            failures.push_back({"docker_rootless",
                                "Rootless Docker cannot run container backends",
                                {install},
                                ""});
        }
        return failures;
    }
    if (!chosen) {
        if (host_.on_path("podman-remote")) {
            failures.push_back({"container_tool",
                                "Podman remote endpoint is not configured",
                                {"Set CONTAINER_HOST to the host Podman socket"},
                                ""});
            return failures;
        }
        failures.push_back({"container_tool",
                            "podman is not on PATH",
                            {install_command(host_.read_file("/etc/os-release"), "podman", "Podman")},
                            ""});
    }
    if (local_podman_account() && expect_rootless() && !host_.gpu_devices_accessible()) {
        failures.push_back({"device_groups",
                            "Account cannot open the GPU devices",
                            {"sudo usermod -aG render " + member},
                            apply});
    }
    return failures;
}

std::optional<SetupFailure> ContainerManager::check_podman() const {
    if (tool() != ContainerTool::Podman)
        return std::nullopt;
    if (local_podman_account() && host_.account() == kServiceAccount && expect_rootless() &&
        host_.on_path("getsubids")) {
        const auto has_range = [this](const std::vector<std::string>& argv) {
            const CommandResult result = host_.run(argv, kCommandTimeoutSeconds, false);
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
    std::string backend, runtime;
    {
        std::lock_guard<std::mutex> lock(podman_mode_mutex_);
        backend = podman_network_backend_;
        runtime = podman_oci_runtime_;
    }
    if (needs_crun(*rootless, runtime)) {
        return SetupFailure{
            "oci_runtime",
            "Rootless Podman runs containers with " + runtime + ", which cannot give them the GPU",
            {local_podman_account()
                 ? install_command(host_.read_file("/etc/os-release"), "crun", "crun")
                 : "Install crun on the Podman host and configure Podman to use it"},
            ""};
    }
    if (!*rootless && backend == "cni") {
        const bool service = host_.account() == kServiceAccount;
        std::string step = "Run lemond as a regular account to use rootless Podman";
        std::string apply;
        if (!host_.on_path("podman")) {
            step = "Set CONTAINER_HOST to a rootless Podman socket on the host";
            if (service)
                step += " (in /etc/default/lemond for lemond.service)";
            apply = "Restart lemond with the updated environment (sudo systemctl restart lemond "
                    "for lemond.service, or recreate the Docker container if applicable)";
        } else if (!host_.env("CONTAINER_HOST").empty()) {
            step = service ? "Remove CONTAINER_HOST from /etc/default/lemond to use rootless Podman"
                           : "Unset CONTAINER_HOST to use rootless Podman";
            if (service)
                apply = "sudo systemctl restart lemond";
        }
        return SetupFailure{
            "rootful_cni",
            "Rootful Podman's CNI network backend gives lemond no route to its containers",
            {step},
            apply};
    }
    return std::nullopt;
}

std::optional<SetupFailure> ContainerManager::check_selinux() const {
    const bool enforcing = host_.read_file("/sys/fs/selinux/enforce").compare(0, 1, "1") == 0;
    const bool devices_allowed =
        host_.read_file("/sys/fs/selinux/booleans/container_use_devices").compare(0, 1, "0") != 0;
    if (enforcing && !devices_allowed) {
        return SetupFailure{"selinux",
                            "SELinux is enforcing and the container_use_devices boolean is off",
                            {"sudo setsebool -P container_use_devices 1"},
                            ""};
    }
    return std::nullopt;
}

std::vector<std::string> SetupReport::ids() const {
    std::vector<std::string> ids;
    for (const auto& failure : failures)
        ids.push_back(failure.id);
    return ids;
}

std::string SetupReport::message() const {
    std::string text;
    for (const auto& failure : failures) {
        if (!text.empty())
            text += '\n';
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
    if (steps.size() == 1)
        return steps.front();
    std::string text;
    for (size_t i = 0; i < steps.size(); ++i) {
        if (i > 0)
            text += '\n';
        text += std::to_string(i + 1) + ". " + steps[i];
    }
    return text;
}

std::string SetupReport::text() const {
    std::string text;
    for (const auto& line : lines_of(message()))
        text += "\n  - " + line;
    text += "\nTo fix it:";
    for (const auto& line : lines_of(action()))
        text += "\n  " + line;
    return text;
}

std::vector<std::string> ContainerManager::run_command(const ContainerRunSpec& spec) const {
    const std::optional<ContainerTool> chosen = tool();
    if (!chosen) {
        throw std::runtime_error("Neither podman nor docker is on PATH");
    }
    require_image(spec.image);
    if (spec.name != container_name(spec.recipe, spec.backend, spec.model, spec.instance_port) ||
        spec.network != spec.name || spec.port < 1 || spec.port > 65535)
        throw std::invalid_argument("Invalid owned container run spec");
    SetupReport report{check_host()};
    if (auto failure = check_podman())
        report.failures.push_back(*failure);
    if (std::find(spec.devices.begin(), spec.devices.end(), "/dev/kfd") != spec.devices.end()) {
        if (auto failure = check_selinux())
            report.failures.push_back(*failure);
    }
    if (!report.empty())
        throw std::runtime_error(report.text());
    const bool rootless = rootless_podman();

    std::vector<std::string> argv = {
        tool_name(*chosen),
        "run",
        "--rm",
        "--init",
        "--name",
        spec.name,
        "--label",
        kLabel,
        "--label",
        std::string(kLabel) + ".recipe=" + spec.recipe,
        "--label",
        std::string(kLabel) + ".backend=" + spec.backend,
        "--label",
        std::string(kLabel) + ".model=" + spec.model,
        "--label",
        std::string(kLabel) + ".port=" + std::to_string(spec.port),
        "--cap-drop=all",
        "--security-opt=no-new-privileges",
        "--pull=never",
        "--network=" + spec.network,
    };

    for (const auto& device : spec.devices) {
        argv.push_back("--device");
        argv.push_back(device);
    }
    if (!spec.devices.empty()) {
        if (rootless) {
            {
                std::lock_guard<std::mutex> lock(podman_mode_mutex_);
                if (podman_oci_runtime_ != "crun")
                    throw std::runtime_error("Rootless Podman GPU containers require crun");
            }
            if (host_.env("CONTAINER_HOST").empty()) {
                argv.push_back("--group-add");
                argv.push_back("keep-groups");
            } else {
                argv.push_back("--annotation");
                argv.push_back("run.oci.keep_original_groups=1");
            }
        } else {
            for (const auto& gid : host_.device_group_ids(spec.devices)) {
                argv.push_back("--group-add");
                argv.push_back(gid);
            }
        }
    }
    if (rootless && spec.user) {
        argv.push_back("--userns=keep-id:uid=" + std::to_string(spec.user->uid) +
                       ",gid=" + std::to_string(spec.user->gid));
    }
    for (const auto& capability : spec.cap_add) {
        if (!std::regex_match(capability, std::regex("[A-Z][A-Z0-9_]*")) || capability == "ALL") {
            throw std::invalid_argument("Invalid granted container capability");
        }
        argv.push_back("--cap-add");
        argv.push_back(capability);
    }
    for (const auto& mount : spec.mounts) {
        if (mount.source.find_first_of(":\r\n") != std::string::npos ||
            mount.source.find('\0') != std::string::npos || !fs::path(mount.source).is_absolute()) {
            throw std::runtime_error("Cannot mount " + mount.source +
                                     " into a container: invalid source path");
        }
        const fs::path destination(mount.destination);
        if (!destination.is_absolute() || destination.lexically_normal() != destination ||
            mount.destination.rfind("/mnt/models/", 0) != 0 ||
            mount.destination.find_first_of(":\r\n") != std::string::npos ||
            mount.destination.find('\0') != std::string::npos) {
            throw std::invalid_argument("Invalid container mount destination");
        }
        argv.push_back("-v");
        argv.push_back(mount.source + ":" + mount.destination + ":ro,z");
    }
    argv.push_back("--env");
    argv.push_back("HOME=/var/tmp");
    argv.push_back("--env");
    argv.push_back("TMPDIR=/var/tmp");
    for (const auto& [key, value] : spec.env) {
        argv.push_back("--env");
        argv.push_back(key + "=" + value);
    }
    if (rootless) {
        const std::string port = std::to_string(spec.port);
        argv.push_back("-p");
        argv.push_back("127.0.0.1:" + port + ":" + port);
    }

    argv.push_back(spec.image);
    argv.insert(argv.end(), spec.command.begin(), spec.command.end());
    return argv;
}

CommandResult ContainerManager::invoke(const std::vector<std::string>& args, int timeout_seconds,
                                       bool capture_stderr) const {
    const std::optional<ContainerTool> chosen = tool();
    if (!chosen) {
        throw std::runtime_error("Neither podman nor docker is on PATH");
    }
    std::vector<std::string> argv = {tool_name(*chosen)};
    argv.insert(argv.end(), args.begin(), args.end());
    return host_.run(argv, timeout_seconds, capture_stderr);
}

bool ContainerManager::has_image(const std::string& image) const {
    require_image(image);
    if (!tool())
        return false;
    return invoke({"image", "inspect", "--format", "{{.Id}}", image}, kCommandTimeoutSeconds)
               .exit_code == 0;
}

void ContainerManager::pull(const std::string& image,
                            const DownloadProgressCallback& progress) const {
    const std::optional<ContainerTool> chosen = tool();
    if (!chosen) {
        throw std::runtime_error("Neither podman nor docker is on PATH");
    }
    require_image(image);
    LOG(INFO, "Container") << "Pulling " << image << std::endl;

    DownloadProgress p;
    p.file = image;
    p.file_index = 1;
    p.total_files = 1;
    if (progress && !progress(p)) {
        throw std::runtime_error("Pull of " + image + " cancelled");
    }
    std::set<std::string> layers;
    std::set<std::string> finished;
    std::string output;
    bool cancelled = false;
    const int exit_code = host_.stream(
        {tool_name(*chosen), "pull", image}, kPullTimeoutSeconds, [&](const std::string& raw) {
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
            if (layer.empty())
                return true;
            layers.insert(layer);
            if (done)
                finished.insert(layer);
            if (progress) {
                p.percent = static_cast<int>(finished.size() * 99 / layers.size());
                if (!progress(p)) {
                    cancelled = true;
                    return false;
                }
            }
            return true;
        });

    if (cancelled) {
        throw std::runtime_error("Pull of " + image + " cancelled");
    }
    if (exit_code != 0) {
        throw std::runtime_error("Failed to pull " + image + ": " + trim(output));
    }
    p.percent = 100;
    p.complete = true;
    if (progress)
        progress(p);
}

void ContainerManager::remove_image(const std::string& image) const {
    require_image(image);
    if (!tool())
        return;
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
    if (rootless_podman())
        args.push_back("--disable-dns");
    args.push_back(name);
    const CommandResult result = invoke(args, kCommandTimeoutSeconds);
    if (result.exit_code != 0) {
        throw std::runtime_error("Could not create the network " + name + ": " +
                                 trim(result.output));
    }
}

void ContainerManager::remove_container(const std::string& name) const {
    if (!tool())
        return;
    const auto result = invoke({"rm", "-f", name}, kCommandTimeoutSeconds);
    if (result.exit_code != 0) {
        LOG(DEBUG, "Container") << "rm " << name << " failed: " << trim(result.output) << std::endl;
    }
}

void ContainerManager::remove_network(const std::string& name) const {
    if (!tool())
        return;
    // The runtime detaches --rm containers from their network asynchronously.
    for (int attempt = 0; attempt < 20; ++attempt) {
        const CommandResult result = invoke({"network", "rm", name}, kCommandTimeoutSeconds);
        if (result.exit_code == 0)
            return;
        std::string output = result.output;
        std::transform(output.begin(), output.end(), output.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        if (output.find("no such network") != std::string::npos ||
            output.find("not found") != std::string::npos) {
            return;
        }
        host_.sleep(std::chrono::milliseconds(250));
    }
    LOG(WARNING, "Container") << "Could not remove network " << name << std::endl;
}

void ContainerManager::stop(const std::string& name) const {
    if (!tool())
        return;
    const auto attempt = [&](const auto& action) {
        try {
            action();
        } catch (const std::exception& error) {
            LOG(WARNING, "Container")
                << "Cleanup of " << name << " failed: " << error.what() << std::endl;
        }
    };
    attempt([&] {
        const auto result =
            invoke({"stop", "--time", std::to_string(kStopSeconds), name}, kStopSeconds + 30);
        if (result.exit_code != 0) {
            LOG(WARNING, "Container")
                << "stop " << name << " failed: " << trim(result.output) << std::endl;
        }
    });
    attempt([&] { remove_container(name); });
    attempt([&] { remove_network(name); });
}

std::string ContainerManager::address(const std::string& name, const std::string& network,
                                      int timeout_seconds) const {
    if (name.empty() || network != name || timeout_seconds < 1 || timeout_seconds > 5) {
        throw std::invalid_argument("Invalid owned container address request");
    }
    const auto result = invoke({"inspect", "--type", "container", name}, timeout_seconds, false);
    if (result.exit_code != 0)
        throw ContainerAddressPending("Cannot inspect owned container " + name);
    using json = nlohmann::json;
    std::vector<std::set<std::string>> keys;
    const auto value =
        json::parse(result.output, [&keys](int, json::parse_event_t event, json& parsed) {
            if (event == json::parse_event_t::object_start)
                keys.emplace_back();
            if (event == json::parse_event_t::key &&
                !keys.back().insert(parsed.get<std::string>()).second) {
                throw std::runtime_error("Ambiguous container inspection field");
            }
            if (event == json::parse_event_t::object_end)
                keys.pop_back();
            return true;
        });
    if (!value.is_array() || value.size() != 1)
        throw std::runtime_error("Ambiguous container inspection");
    const auto& container = value.at(0);
    const auto actual_name = container.at("Name").get<std::string>();
    if ((actual_name != name && actual_name != "/" + name) ||
        container.at("Config").at("Labels").value(kLabel, std::string("unowned")) != "") {
        throw std::runtime_error("Inspected container is not owned");
    }
    const auto& networks = container.at("NetworkSettings").at("Networks");
    if (!networks.is_object() || !networks.contains(network))
        throw ContainerAddressPending("Owned network is missing");
    const auto& attachment = networks.at(network);
    const auto address = attachment.at("IPAddress").get<std::string>();
    if (!attachment.value("GlobalIPv6Address", std::string()).empty()) {
        throw std::runtime_error("Ambiguous container address");
    }
    if (address.empty())
        throw ContainerAddressPending("Owned container address is missing");
    // Only an unambiguous unicast IPv4 literal may become an HTTP host.
    std::istringstream octets(address);
    int parts[4] = {};
    for (int i = 0; i < 4; ++i) {
        std::string part;
        if (!std::getline(octets, part, '.') || part.empty() || part.size() > 3 ||
            (part.size() > 1 && part.front() == '0') ||
            !std::all_of(part.begin(), part.end(),
                         [](unsigned char c) { return c >= '0' && c <= '9'; })) {
            throw std::runtime_error("Invalid container address");
        }
        parts[i] = std::stoi(part);
        if (parts[i] > 255)
            throw std::runtime_error("Invalid container address");
    }
    if (octets.rdbuf()->in_avail() || address.back() == '.' || parts[0] == 0 || parts[0] == 127 ||
        parts[0] >= 224 || (parts[0] == 169 && parts[1] == 254)) {
        throw std::runtime_error("Invalid container address");
    }
    return address;
}

std::string ContainerManager::describe_address(const std::string& name,
                                               int timeout_seconds) const {
    if (!tool())
        return "neither podman nor docker is on PATH";
    const CommandResult result =
        invoke({"inspect", "--type", "container", "--format",
                "{{range .NetworkSettings.Networks}}{{.IPAddress}}{{end}}", name},
               timeout_seconds, false);
    if (result.exit_code != 0)
        return inspect_failure(result, timeout_seconds);
    const std::string address = trim(result.output);
    return address.empty() ? "none" : address;
}

std::string ContainerManager::describe(const std::string& name, int timeout_seconds) const {
    if (!tool())
        return "neither podman nor docker is on PATH";
    const CommandResult result =
        invoke({"inspect", "--type", "container", "--format",
                "State={{json .State}} Networks={{json .NetworkSettings.Networks}}", name},
               timeout_seconds);
    if (result.exit_code != 0)
        return inspect_failure(result, timeout_seconds);
    return trim(result.output);
}

std::string ContainerManager::container_name(const std::string& recipe, const std::string& backend,
                                             const std::string& model, int instance_port) {
    const auto instance = instance_port > 0 ? std::to_string(instance_port) + "-" : std::string();
    return "lemonade-" + instance + name_token(recipe) + "-" + name_token(backend) + "-" + name_token(model);
}

std::string ContainerManager::install_command(const std::string& os_release,
                                              const std::string& package,
                                              const std::string& name) {
    std::string id;
    std::string id_like;
    for (const auto& line : lines_of(os_release)) {
        const auto eq = line.find('=');
        if (eq == std::string::npos)
            continue;
        const std::string key = line.substr(0, eq);
        std::string value = line.substr(eq + 1);
        if (value.size() >= 2 && (value.front() == '"' || value.front() == '\'') &&
            value.back() == value.front()) {
            value = value.substr(1, value.size() - 2);
        }
        if (key == "ID")
            id = value;
        if (key == "ID_LIKE")
            id_like = value;
    }

    std::vector<std::string> candidates;
    if (!id.empty())
        candidates.push_back(id);
    std::istringstream words(id_like);
    for (std::string word; words >> word;)
        candidates.push_back(word);

    for (const auto& candidate : candidates) {
        if (candidate == "debian")
            return "sudo apt install " + package;
        if (candidate == "fedora")
            return "sudo dnf install " + package;
        if (candidate == "arch")
            return "sudo pacman -S " + package;
    }
    return "Install " + name + " with the host's package manager";
}

bool ContainerManager::allowed_image(const std::string& image) {
    static const std::regex repository("(docker\\.io/kyuz0/|ghcr\\.io/peonist-ai/|ghcr\\.io/gufo-org/"
                                       ")[a-z0-9]+([._-][a-z0-9]+)*(/[a-z0-9]+([._-][a-z0-9]+)*)*");
    return std::regex_match(image, repository);
}

std::optional<ContainerPin> parse_container_pin(const std::string& pin) {
    static const std::regex syntax("([A-Za-z0-9_][A-Za-z0-9_.-]{0,127})@(sha256:[0-9a-f]{64})");
    std::smatch match;
    if (!std::regex_match(pin, match, syntax))
        return std::nullopt;
    return ContainerPin{match[1], match[2]};
}

std::string short_container_pin(const std::string& pin) {
    const auto parsed = parse_container_pin(pin);
    return parsed ? parsed->tag + "@" + parsed->digest.substr(7, 12) : pin;
}

std::string container_image(const std::string& repository, const std::string& pin) {
    const auto parsed = parse_container_pin(pin);
    if (!ContainerManager::allowed_image(repository) || !parsed) {
        throw std::invalid_argument("Expected an allowed repository and <tag>@sha256:<digest> pin");
    }
    return repository + "@" + parsed->digest;
}

void ContainerManager::require_image(const std::string& image) {
    const auto at = image.find('@');
    if (at == std::string::npos || !allowed_image(image.substr(0, at)) ||
        !parse_container_pin("pin@" + image.substr(at + 1))) {
        throw std::invalid_argument("Expected an allowed immutable container image");
    }
}

std::vector<ContainerMount> ContainerManager::model_mounts(const std::string& host_path,
                                                           const std::string& destination) const {
    const fs::path target(destination);
    if (!target.is_absolute() || target.lexically_normal() != target ||
        destination.rfind("/mnt/models/", 0) != 0 ||
        destination.find_first_of(":\r\n") != std::string::npos ||
        destination.find('\0') != std::string::npos)
        throw std::invalid_argument("Invalid model mount target");
    std::string source;
    try {
        source = host_.canonical(host_path);
    } catch (const std::exception&) {
        throw std::runtime_error("Model file '" + host_path + "' does not exist");
    }
    const auto kind = host_.file_kind(source);
    if (kind == ContainerFileKind::File)
        return {{source, destination}};
    if (kind != ContainerFileKind::Directory)
        throw std::runtime_error("Model file '" + host_path + "' is not a regular file");
    std::vector<ContainerMount> mounts;
    const auto named = fs::path(host_path).lexically_normal();
    std::set<std::string> destinations;
    // HF snapshot links resolve outside the directory, so mount their resolved files individually.
    for (const auto& file : host_.files(host_path)) {
        const auto relative = fs::path(file).lexically_relative(named);
        if (relative.empty() || relative.is_absolute())
            throw std::runtime_error("Invalid model inventory path");
        for (const auto& part : relative) {
            if (part == ".." || part == ".")
                throw std::runtime_error("Escaped model inventory path");
        }
        std::string resolved;
        try {
            resolved = host_.canonical(file);
        } catch (const std::exception&) {
            throw std::runtime_error("Model file '" + file + "' links to a file that does not exist");
        }
        if (host_.file_kind(resolved) != ContainerFileKind::File)
            throw std::runtime_error("Model file '" + file + "' is not a regular file");
        const auto inside = (target / relative).generic_string();
        if (!destinations.insert(inside).second)
            throw std::runtime_error("Ambiguous model mount target");
        mounts.push_back({resolved, inside});
    }
    std::sort(mounts.begin(), mounts.end(),
              [](const auto& a, const auto& b) { return a.destination < b.destination; });
    return mounts;
}

}
}
