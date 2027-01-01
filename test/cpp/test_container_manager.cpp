// Asserts the container backends spec's Command Contract and setup checks
// against ContainerManager, with a fake host in place of Podman and Docker, and
// checks every container backend's descriptor and pin.

#include "lemon/backends/backend_descriptor_registry.h"
#include "lemon/backends/backend_ops.h"
#include "lemon/backends/backend_registry.h"
#include "lemon/backends/backend_utils.h"
#include "lemon/backends/ds4/ds4.h"
#include "lemon/backends/gufo/gufo.h"
#include "lemon/backends/gufo/gufo_server.h"
#include "lemon/backends/halogen/halogen_server.h"
#include "lemon/system_info.h"
#include "lemon/utils/aixlog.hpp"
#include "lemon/utils/container_manager.h"
#include "lemon/utils/path_utils.h"

#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <nlohmann/json.hpp>
#include <set>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#ifndef _WIN32
#include <arpa/inet.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>
#endif

using lemon::utils::ContainerHost;
using lemon::utils::ContainerManager;
using lemon::utils::ContainerRunSpec;
using lemon::utils::ContainerUser;

namespace {

int failures = 0;

void check(const std::string& what, bool ok) {
    std::printf("%s %s\n", ok ? "PASS" : "FAIL", what.c_str());
    if (!ok) ++failures;
}

std::string join(const std::vector<std::string>& argv) {
    std::string out;
    for (const auto& arg : argv) {
        if (!out.empty()) out += ' ';
        out += arg;
    }
    return out;
}

struct FakeHost {
    std::set<std::string> tools;
    bool gpu_access = false;
    // The groups owning the device nodes a run passes in.
    std::vector<std::string> device_gids = {"990"};
    std::string account = "alice";
    unsigned int uid = 1000;
    std::map<std::string, std::string> subids;  // getsubids arguments -> output
    // `docker info`'s exit code and its OperatingSystem|SecurityOptions answer.
    int docker_info_exit = 0;
    std::string docker_info = "Ubuntu 24.04 LTS|[\"name=apparmor,profile=default\"]";
    // `podman info`'s exit code and its Host.Security.Rootless answer.
    int podman_info_exit = 0;
    std::string podman_rootless = "true";
    std::string network_backend = "netavark";
    std::string oci_runtime = "crun";
    // What Podman prints on stderr, which reaches `output` only when captured.
    std::string stderr_noise =
        "time=\"2026-10-17T00:57:31Z\" level=warning msg=\"Falling back to --cgroup-manager=cgroupfs\"\n";
    std::map<std::string, std::string> files = {{"/etc/os-release", "ID=ubuntu\nID_LIKE=debian\n"}};
    std::map<std::string, std::string> env;
    std::set<std::pair<std::string, int>> occupied_ports;
    bool root = false;
    std::set<std::string> images;  // references `image inspect` finds
    lemon::utils::CommandResult rmi = {0, ""};
    lemon::utils::CommandResult inspect = {0, ""};  // `inspect --type container`
    // How many commands the manager has run on the host.
    mutable int commands = 0;
    mutable std::vector<std::vector<std::string>> runs;
    mutable std::vector<int> timeouts;

    ContainerHost host() const {
        ContainerHost h;
        h.on_path = [this](const std::string& name) { return tools.count(name) > 0; };
        h.gpu_devices_accessible = [this]() { return gpu_access; };
        h.account = [this]() { return account; };
        h.uid = [this]() { return uid; };
        h.device_group_ids = [this](const std::vector<std::string>&) { return device_gids; };
        h.env = [this](const std::string& name) {
            const auto it = env.find(name);
            return it == env.end() ? std::string() : it->second;
        };
        h.is_root = [this]() { return root; };
        h.read_file = [this](const std::string& path) {
            const auto it = files.find(path);
            return it == files.end() ? std::string() : it->second;
        };
        h.port_available = [this](const std::string& address, int port) {
            return occupied_ports.count({address, port}) == 0;
        };
        h.run = [this](const std::vector<std::string>& argv, int timeout_seconds,
                       bool capture_stderr) {
            ++commands;
            runs.push_back(argv);
            timeouts.push_back(timeout_seconds);
            lemon::utils::CommandResult result;
            if (argv.size() > 1 && (argv[0] == "podman" || argv[0] == "podman-remote") &&
                argv[1] == "info") {
                result.exit_code = podman_info_exit;
                result.output = podman_rootless + " " + network_backend + " " + oci_runtime + "\n";
            } else if (argv.size() > 1 && argv[1] == "network") {
                result.exit_code = 0;
            } else if (argv.size() > 1 && argv[1] == "rmi") {
                result = rmi;
            } else if (argv.size() > 1 && argv[1] == "inspect") {
                result = inspect;
            } else if (argv.size() > 2 && argv[1] == "image" && argv[2] == "inspect") {
                result.exit_code = images.count(argv.back()) ? 0 : 1;
            } else if (argv.front() == "getsubids") {
                const auto it = subids.find(join({argv.begin() + 1, argv.end()}));
                result.exit_code = it == subids.end() ? 1 : 0;
                if (it != subids.end()) result.output = it->second;
            }
            if (argv.size() > 1 && argv[0] == "docker" && argv[1] == "info") {
                result = {docker_info_exit, docker_info + "\n"};
            }
            if (capture_stderr) result.output += stderr_noise;
            return result;
        };
        return h;
    }
};

// The spec's Complete Example: Qwen3-4B-GGUF on llamacpp:nathanw.
ContainerRunSpec example_spec() {
    ContainerRunSpec spec;
    spec.name = "lemonade-13305-llamacpp-nathanw-Qwen3-4B-GGUF";
    spec.recipe = "llamacpp";
    spec.backend = "nathanw";
    spec.model = "Qwen3-4B-GGUF";
    spec.port = 8001;
    spec.network = spec.name;
    spec.devices = {"/dev/dri"};
    spec.mounts = {{"/home/alice/model.gguf", "/mnt/models/Qwen3-4B-Q4_K_M.gguf"}};
    spec.image = "docker.io/kyuz0/amd-strix-halo-toolboxes@sha256:abc";
    spec.command = {"llama-server", "-m", "/mnt/models/Qwen3-4B-Q4_K_M.gguf", "--ctx-size",
                    "8192", "--port", "8001", "--host", "0.0.0.0"};
    return spec;
}

void test_run_command() {
    const std::string common =
        " run --rm --init --name lemonade-13305-llamacpp-nathanw-Qwen3-4B-GGUF"
        " --label ai.lemonade"
        " --label ai.lemonade.recipe=llamacpp"
        " --label ai.lemonade.backend=nathanw"
        " --label ai.lemonade.model=Qwen3-4B-GGUF"
        " --label ai.lemonade.port=8001"
        " --cap-drop=all --security-opt=no-new-privileges"
        " --pull=never --network=lemonade-13305-llamacpp-nathanw-Qwen3-4B-GGUF"
        " --device /dev/dri";
    const std::string mount_and_home =
        " -v /home/alice/model.gguf:/mnt/models/Qwen3-4B-Q4_K_M.gguf:ro,z"
        " --env HOME=/tmp";
    const std::string image_and_program =
        " docker.io/kyuz0/amd-strix-halo-toolboxes@sha256:abc"
        " llama-server -m /mnt/models/Qwen3-4B-Q4_K_M.gguf --ctx-size 8192 --port 8001"
        " --host 0.0.0.0";

    FakeHost podman;
    podman.tools = {"podman", "docker"};
    const std::string podman_command = join(ContainerManager(podman.host()).run_command(example_spec()));
    check("podman run matches the spec's Complete Example",
          podman_command == "podman" + common + " --group-add keep-groups" + mount_and_home +
                                " -p 127.0.0.1:8001:8001" + image_and_program);

    FakeHost user_socket;
    user_socket.tools = {"podman"};
    user_socket.env = {{"CONTAINER_HOST", "unix:///run/user/1000/podman/podman.sock"},
                       {"XDG_RUNTIME_DIR", "/run/user/1000"}};
    const std::string user_socket_command =
        join(ContainerManager(user_socket.host()).run_command(example_spec()));
    check("podman run through the account's podman.socket keeps groups by annotation",
          user_socket_command == "podman" + common +
                                     " --annotation run.oci.keep_original_groups=1" +
                                     mount_and_home + " -p 127.0.0.1:8001:8001" +
                                     image_and_program);

    FakeHost docker;
    docker.tools = {"docker"};
    const std::string docker_command = join(ContainerManager(docker.host()).run_command(example_spec()));
    check("docker run adds the device nodes' group IDs and publishes no port",
          docker_command == "docker" + common + " --group-add 990" +
                                mount_and_home + image_and_program);

    FakeHost rootful;
    rootful.tools = {"podman"};
    rootful.podman_rootless = "false";
    const ContainerManager rootful_manager(rootful.host());
    check("rootful podman run takes Docker's group IDs and publishes no port",
          !rootful_manager.rootless_podman() &&
              join(rootful_manager.run_command(example_spec())) ==
                  "podman" + common + " --group-add 990" + mount_and_home +
                      image_and_program);

    ContainerRunSpec policy = example_spec();
    policy.devices = {"/dev/dri", "/dev/kfd"};
    policy.cap_add = {"SYS_PTRACE"};
    policy.env = {{"HIP_VISIBLE_DEVICES", "0"}, {"ROCBLAS_USE_HIPBLASLT", "1"}};
    const std::string policy_command = join(ContainerManager(podman.host()).run_command(policy));
    check("a policy's permissions and the command's variables follow the devices",
          policy_command.find(" --device /dev/dri --device /dev/kfd --group-add keep-groups"
                              " --cap-add SYS_PTRACE -v ") != std::string::npos &&
              policy_command.find(" --env HOME=/tmp --env HIP_VISIBLE_DEVICES=0"
                                  " --env ROCBLAS_USE_HIPBLASLT=1 -p ") != std::string::npos);

    FakeHost video_kfd;
    video_kfd.tools = {"docker"};
    video_kfd.device_gids = {"44", "990"};
    check("docker run adds every group that owns a device node",
          join(ContainerManager(video_kfd.host()).run_command(policy))
                  .find(" --device /dev/dri --device /dev/kfd --group-add 44 --group-add 990"
                        " --cap-add SYS_PTRACE ") != std::string::npos);

    FakeHost root_owned;
    root_owned.tools = {"docker"};
    root_owned.device_gids = {};
    check("docker run adds no group when no device node has one",
          join(ContainerManager(root_owned.host()).run_command(example_spec()))
                  .find("--group-add") == std::string::npos);

    ContainerRunSpec non_root = example_spec();
    non_root.user = ContainerUser{1000, 1000};
    check("rootless podman maps the account onto an image's own user",
          join(ContainerManager(podman.host()).run_command(non_root)) ==
              "podman" + common + " --group-add keep-groups --userns=keep-id:uid=1000,gid=1000" +
                  mount_and_home + " -p 127.0.0.1:8001:8001" + image_and_program);
    check("rootless podman through the account's podman.socket maps the image's user too",
          join(ContainerManager(user_socket.host()).run_command(non_root))
                  .find(" --annotation run.oci.keep_original_groups=1"
                        " --userns=keep-id:uid=1000,gid=1000 -v ") != std::string::npos);
    check("docker and rootful podman run an image's own user unmapped",
          join(ContainerManager(docker.host()).run_command(non_root)).find("--userns") ==
                  std::string::npos &&
              join(rootful_manager.run_command(non_root)).find("--userns") == std::string::npos);

    ContainerRunSpec colon = example_spec();
    colon.mounts = {{"/home/alice/a:b.gguf", "/mnt/models/a:b.gguf"}};
    bool refused = false;
    try {
        ContainerManager(podman.host()).run_command(colon);
    } catch (const std::runtime_error&) {
        refused = true;
    }
    check("a model path containing ':' is refused, since -v would split it", refused);
}

void test_tool_choice_and_setup() {
    FakeHost none;
    const ContainerManager no_tool(none.host());
    check("no tool is chosen when neither is on PATH", !no_tool.tool());
    const lemon::utils::SetupReport fresh{no_tool.check_host()};
    check("with no tool, every host step is reported at once: install Podman, then its groups",
          fresh.ids() == std::vector<std::string>({"container_tool", "device_groups"}));
    check("the host checks run no command", none.commands == 0);
    check("the steps are numbered, logging out last",
          fresh.action() ==
              "1. sudo apt install podman\n2. sudo usermod -aG render $USER\n"
              "3. Log out and back in");
    check("error text lists the problems, then the steps",
          fresh.text() ==
              "\n  - podman is not on PATH\n  - Account cannot open the GPU devices\n"
              "To fix it:\n  1. sudo apt install podman\n"
              "  2. sudo usermod -aG render $USER\n  3. Log out and back in");

    FakeHost both;
    both.tools = {"podman", "docker"};
    const lemon::utils::SetupReport groups{ContainerManager(both.host()).check_host()};
    check("Podman needs the account to open the GPU devices",
          groups.ids() == std::vector<std::string>({"device_groups"}) &&
              groups.message() == "Account cannot open the GPU devices" &&
              groups.action() == "1. sudo usermod -aG render $USER\n"
                                 "2. Log out and back in");
    both.gpu_access = true;
    check("Podman passes once the account can open the GPU devices", ContainerManager(both.host()).check_host().empty());

    FakeHost remote;
    remote.tools = {"podman"};
    remote.env["CONTAINER_HOST"] = "unix:///run/podman/podman.sock";
    check("before podman info runs, Podman behind CONTAINER_HOST needs neither group",
          ContainerManager(remote.host()).check_host().empty() && remote.commands == 0);
    FakeHost own_socket;
    own_socket.tools = {"podman"};
    own_socket.env = {{"CONTAINER_HOST", "unix:///run/user/1000/podman/podman.sock"},
                      {"XDG_RUNTIME_DIR", "/run/user/1000"}};
    check("before podman info runs, the account's own podman.socket needs the GPU devices",
          lemon::utils::SetupReport{ContainerManager(own_socket.host()).check_host()}.ids() ==
                  std::vector<std::string>({"device_groups"}) &&
              own_socket.commands == 0);
    FakeHost as_root;
    as_root.tools = {"podman"};
    as_root.root = true;
    check("before podman info runs, Podman run as root needs neither group",
          ContainerManager(as_root.host()).check_host().empty());

    FakeHost rootful;
    rootful.tools = {"podman"};
    rootful.podman_rootless = "false";
    const ContainerManager rootful_manager(rootful.host());
    check("rootful Podman passes podman info", !rootful_manager.check_podman());
    check("once podman info says rootful, Podman needs neither group",
          rootful_manager.check_host().empty());

    FakeHost noisy;
    noisy.tools = {"podman"};
    check("Podman's stderr warnings do not hide that it is rootless",
          ContainerManager(noisy.host()).rootless_podman());

    FakeHost broken;
    broken.tools = {"podman"};
    broken.gpu_access = true;
    broken.podman_info_exit = 125;
    const auto silent = ContainerManager(broken.host()).check_podman();
    check("Podman must answer podman info",
          silent && silent->id == "podman_info" && silent->message == "`podman info` fails" &&
              lemon::utils::SetupReport{{*silent}}.action() ==
                  "Run `podman info` and fix the error it prints");

    FakeHost no_socket = broken;
    no_socket.env = {{"CONTAINER_HOST", "unix:///run/user/1000/podman/podman.sock"},
                     {"XDG_RUNTIME_DIR", "/run/user/1000"}};
    const auto unreachable = ContainerManager(no_socket.host()).check_podman();
    check("an unreachable podman.socket of the account's own asks to start it",
          unreachable && unreachable->id == "podman_info" &&
              lemon::utils::SetupReport{{*unreachable}}.action() ==
                  "systemctl --user enable --now podman.socket");

    FakeHost own_without_xdg = broken;
    own_without_xdg.env = {{"CONTAINER_HOST", "unix:///run/user/1000/podman/podman.sock"}};
    const auto own_without_xdg_failure =
        ContainerManager(own_without_xdg.host()).check_podman();
    check("an own socket is recognized when XDG_RUNTIME_DIR is unset",
          own_without_xdg_failure && own_without_xdg_failure->id == "podman_info" &&
              lemon::utils::SetupReport{{*own_without_xdg_failure}}.action() ==
                  "systemctl --user enable --now podman.socket");

    FakeHost foreign_socket = own_without_xdg;
    foreign_socket.uid = 1001;
    const auto foreign_failure = ContainerManager(foreign_socket.host()).check_podman();
    check("another account's socket remains remote",
          foreign_failure && foreign_failure->id == "podman_info" &&
              lemon::utils::SetupReport{{*foreign_failure}}.action().find(
                  "with CONTAINER_HOST=") != std::string::npos);

    FakeHost elsewhere = broken;
    elsewhere.env = {{"CONTAINER_HOST", "unix:///run/podman-lemonade.sock"}};
    const auto remote_info = ContainerManager(elsewhere.host()).check_podman();
    check("a failing Podman behind another CONTAINER_HOST names it",
          remote_info && remote_info->id == "podman_info" &&
              lemon::utils::SetupReport{{*remote_info}}.action() ==
                  "Run `podman info` with CONTAINER_HOST=unix:///run/podman-lemonade.sock and fix "
                  "the error it prints");

    FakeHost docker;
    docker.tools = {"docker"};
    docker.docker_info_exit = 1;
    const lemon::utils::SetupReport refused{ContainerManager(docker.host()).check_host()};
    check("Docker needs the daemon to accept the account",
          refused.ids() == std::vector<std::string>({"docker_access"}) &&
              refused.message() == "The Docker daemon refuses the account" &&
              refused.action() == "1. sudo usermod -aG docker $USER\n2. Log out and back in");
    docker.docker_info_exit = 0;
    check("Docker passes once the daemon accepts the account",
          ContainerManager(docker.host()).check_host().empty());
    docker.docker_info = "Docker Desktop|[\"name=seccomp,profile=unconfined\"]";
    const lemon::utils::SetupReport desktop{ContainerManager(docker.host()).check_host()};
    check("Docker Desktop is refused, with Podman as the fix",
          desktop.ids() == std::vector<std::string>({"docker_desktop"}) &&
              desktop.action() == "sudo apt install podman");
    docker.docker_info = "Ubuntu 24.04 LTS|[\"name=seccomp,profile=builtin\",\"name=rootless\"]";
    const lemon::utils::SetupReport rootless{ContainerManager(docker.host()).check_host()};
    check("rootless Docker is refused, with Podman as the fix",
          rootless.ids() == std::vector<std::string>({"docker_rootless"}) &&
              rootless.action() == "sudo apt install podman");

    lemon::utils::SetupReport both_relogins{groups.failures};
    both_relogins.failures.push_back(refused.failures.front());
    check("logging out and back in is listed once, last",
          both_relogins.action() ==
              "1. sudo usermod -aG render $USER\n2. sudo usermod -aG docker $USER\n"
              "3. Log out and back in");
}

// lemond.service runs as the lemonade account, so each fix names it and
// restarts the service.
void test_system_service_setup() {
    FakeHost podman;
    podman.account = "lemonade";
    podman.tools = {"podman", "getsubids"};
    podman.subids = {{"lemonade", "0: lemonade 165536 65536\n"}};
    const lemon::utils::SetupReport groups{ContainerManager(podman.host()).check_host()};
    check("the service's group fix names lemonade and restarts lemond",
          groups.ids() == std::vector<std::string>({"device_groups"}) &&
              groups.action() == "1. sudo usermod -aG render lemonade\n"
                                 "2. sudo systemctl restart lemond");
    check("check_host runs no commands",
          podman.commands == 0);

    const auto subids = ContainerManager(podman.host()).check_podman();
    check("the service needs subordinate GIDs as well as UIDs",
          subids && subids->id == "subordinate_ids" &&
              lemon::utils::SetupReport{{*subids}}.action() ==
                  "1. Ask the host's administrator to allocate 65,536 subordinate UIDs and "
                  "GIDs to lemonade\n"
                  "2. sudo systemctl restart lemond");
    podman.subids["-g lemonade"] = "0: lemonade 165536 65536\n";
    podman.gpu_access = true;
    const ContainerManager ready(podman.host());
    check("the service passes with both ranges and GPU access",
          ready.check_host().empty() && !ready.check_podman());

    FakeHost user = podman;
    user.account = "alice";
    user.subids.clear();
    check("a user-started lemond skips the subordinate ID check",
          !ContainerManager(user.host()).check_podman());

    FakeHost docker;
    docker.account = "lemonade";
    docker.tools = {"docker"};
    docker.docker_info_exit = 1;
    const lemon::utils::SetupReport refused{ContainerManager(docker.host()).check_host()};
    check("the service's Docker fix names lemonade and restarts lemond",
          refused.action() == "1. sudo usermod -aG docker lemonade\n"
                              "2. sudo systemctl restart lemond");
}

// The network create command, as run for each tool.
std::string network_create(const FakeHost& fake) {
    const ContainerManager manager(fake.host());
    manager.create_network("lemonade-n");
    for (const auto& argv : fake.runs) {
        if (argv.size() > 2 && argv[1] == "network" && argv[2] == "create") return join(argv);
    }
    return "";
}

void test_create_network() {
    FakeHost podman;
    podman.tools = {"podman"};
    check("rootless Podman's per-model network is internal and has no DNS server",
          network_create(podman) ==
              "podman network create --internal --label ai.lemonade --disable-dns lemonade-n");
    FakeHost rootful;
    rootful.tools = {"podman"};
    rootful.podman_rootless = "false";
    check("rootful Podman's per-model network keeps its DNS server",
          network_create(rootful) == "podman network create --internal --label ai.lemonade lemonade-n");
    FakeHost docker;
    docker.tools = {"docker"};
    check("Docker's per-model network is internal",
          network_create(docker) == "docker network create --internal --label ai.lemonade lemonade-n");
}

// Rootful Podman through CONTAINER_HOST never uses lemonade's local subordinate
// IDs, so their absence must not block it.
void test_rootful_service() {
    FakeHost rootful_service;
    rootful_service.account = "lemonade";
    rootful_service.tools = {"podman", "getsubids"};
    rootful_service.env = {{"CONTAINER_HOST", "unix:///run/podman-lemonade.sock"}};
    rootful_service.podman_rootless = "false";
    const auto failure = ContainerManager(rootful_service.host()).check_podman();
    check("rootful Podman via CONTAINER_HOST needs no local subordinate IDs",
          !failure || failure->id != "subordinate_ids");
}

void test_remote_podman_client() {
    FakeHost remote;
    remote.account = "lemonade";
    remote.tools = {"podman-remote", "getsubids"};
    remote.env["XDG_RUNTIME_DIR"] = "/run/lemonade";

    check("an unconfigured remote-only client is not a local engine",
          !ContainerManager(remote.host()).tool());
    const lemon::utils::SetupReport missing_endpoint{ContainerManager(remote.host()).check_host()};
    check("the remote-only client asks for an endpoint instead of local Podman setup",
          missing_endpoint.ids() == std::vector<std::string>({"container_tool"}) &&
              missing_endpoint.action() == "Set CONTAINER_HOST to the host Podman socket");
    remote.tools.insert("docker");
    check("an unconfigured remote-only client does not shadow Docker",
          ContainerManager(remote.host()).tool() == lemon::utils::ContainerTool::Docker);

    remote.env["CONTAINER_HOST"] = "unix:///run/host-podman/podman.sock";
    const ContainerManager manager(remote.host());
    check("an explicit remote Podman endpoint takes precedence over Docker",
          manager.tool() == lemon::utils::ContainerTool::Podman);
    check("rootless remote Podman answers info without local subordinate IDs",
          !manager.check_podman() && manager.rootless_podman() &&
              remote.runs.size() == 1 && remote.runs.front().front() == "podman-remote");
    check("cached rootless info does not introduce client-side GPU group checks",
          manager.check_host().empty() && !manager.check_podman() &&
              remote.runs.size() == 1);

    const std::string command = join(manager.run_command(example_spec()));
    check("remote client uses the existing rootless GPU annotation and loopback port",
          command.rfind("podman-remote run ", 0) == 0 &&
              command.find(" --annotation run.oci.keep_original_groups=1") != std::string::npos &&
              command.find(" --group-add keep-groups") == std::string::npos &&
              command.find(" -p 127.0.0.1:8001:8001") != std::string::npos);
    check("remote image inspection uses the selected client",
          !manager.has_image("missing-image") &&
              remote.runs.back().front() == "podman-remote");
    check("remote rootless Podman defaults to loopback",
          manager.rootless_backend_host() == "127.0.0.1");

    FakeHost addressed = remote;
    addressed.env["LEMONADE_PODMAN_HOST"] = "192.0.2.10";
    addressed.env["LEMONADE_PODMAN_ALLOW_NON_LOOPBACK"] = "1";
    const ContainerManager addressed_manager(addressed.host());
    check("remote rootless Podman uses the configured backend address",
          addressed_manager.rootless_backend_host() == "192.0.2.10" &&
              join(addressed_manager.run_command(example_spec())).find(
                  " -p 192.0.2.10:8001:8001") != std::string::npos);

#ifndef _WIN32
    FakeHost localhost_address = remote;
    localhost_address.env["LEMONADE_PODMAN_HOST"] = "localhost";
    check("podman host names are resolved for publishing",
          ContainerManager(localhost_address.host()).rootless_backend_host() == "127.0.0.1");
#endif

    ContainerRunSpec fixed_address = example_spec();
    fixed_address.backend_host = "192.0.2.20";
    check("an already resolved backend address is reused for publishing",
          join(addressed_manager.run_command(fixed_address)).find(
              " -p 192.0.2.20:8001:8001") != std::string::npos);

    FakeHost allocating = remote;
    allocating.env["LEMONADE_PODMAN_HOST"] = "192.0.2.10";
    allocating.env["LEMONADE_PODMAN_ALLOW_NON_LOOPBACK"] = "1";
    allocating.occupied_ports = {{"192.0.2.10", 8001}};
    const ContainerManager allocating_manager(allocating.host());
    check("port allocation checks the configured publish address",
          allocating_manager.find_free_port(8001) == 8002);

    FakeHost changing = remote;
    changing.env["LEMONADE_PODMAN_HOST"] = "127.0.0.1";
    changing.env["LEMONADE_PODMAN_ALLOW_NON_LOOPBACK"] = "1";
    const ContainerManager changing_manager(changing.host());
    check("the resolved backend address is cached",
          changing_manager.rootless_backend_host() == "127.0.0.1");
    changing.env["LEMONADE_PODMAN_HOST"] = "192.0.2.10";
    check("changing the configured address refreshes the cache",
          changing_manager.rootless_backend_host() == "192.0.2.10");

    FakeHost rejected = remote;
    rejected.env["LEMONADE_PODMAN_HOST"] = "192.0.2.10";
    bool rejected_host = false;
    try {
        (void)ContainerManager(rejected.host()).rootless_backend_host();
    } catch (const std::runtime_error&) {
        rejected_host = true;
    }
    check("non-loopback host requires explicit opt-in", rejected_host);

    ContainerRunSpec rejected_spec = example_spec();
    rejected_spec.backend_host = "192.0.2.20";
    bool rejected_command = false;
    try {
        (void)ContainerManager(rejected.host()).run_command(rejected_spec);
    } catch (const std::runtime_error&) {
        rejected_command = true;
    }
    check("run_command rejects non-loopback spec host without opt-in", rejected_command);

#ifndef _WIN32
    FakeHost loopback_alias = remote;
    loopback_alias.env["LEMONADE_PODMAN_HOST"] = "127.0.0.2";
    check("loopback aliases do not require opt-in",
          ContainerManager(loopback_alias.host()).rootless_backend_host() == "127.0.0.2");
#endif

    changing.env.erase("LEMONADE_PODMAN_ALLOW_NON_LOOPBACK");
    bool cache_rejected = false;
    try {
        (void)changing_manager.rootless_backend_host();
    } catch (const std::runtime_error&) {
        cache_rejected = true;
    }
    check("cached non-loopback address is revalidated when opt-in is removed", cache_rejected);

#if !defined(_WIN32) && !defined(__APPLE__)
    const int listener = socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = 0;
    address.sin_addr.s_addr = inet_addr("127.0.0.2");
    const bool listener_ready = listener >= 0 &&
                                bind(listener, reinterpret_cast<const sockaddr*>(&address),
                                     sizeof(address)) == 0 &&
                                listen(listener, 1) == 0;
    socklen_t address_size = sizeof(address);
    const bool address_ready = listener_ready &&
                               getsockname(listener, reinterpret_cast<sockaddr*>(&address),
                                           &address_size) == 0;
    const int probe_port = address_ready ? ntohs(address.sin_port) : 0;
    const auto real_host = ContainerHost::real();
    const bool detected = address_ready &&
                          !real_host.port_available("127.0.0.2", probe_port);
    if (listener >= 0) close(listener);
    const bool released = address_ready &&
                          real_host.port_available("127.0.0.2", probe_port);
    check("host port probe tracks non-default loopback listeners", detected && released);
#endif

    FakeHost selinux_remote = remote;
    selinux_remote.files["/sys/fs/selinux/enforce"] = "0";
    const std::string selinux_command =
        join(ContainerManager(selinux_remote.host()).run_command(example_spec()));
    check("remote rootless Podman disables label separation for host model mounts",
          selinux_command.find("--security-opt label=disable") != std::string::npos &&
              selinux_command.find(":ro,z") == std::string::npos &&
              selinux_command.find(":ro --env") != std::string::npos);

    FakeHost own_mount = selinux_remote;
    own_mount.env["CONTAINER_HOST"] = "unix:///run/user/1000/podman/podman.sock";
    own_mount.env.erase("XDG_RUNTIME_DIR");
    const std::string own_command =
        join(ContainerManager(own_mount.host()).run_command(example_spec()));
    check("own socket without XDG keeps SELinux mount labels",
          own_command.find("--security-opt label=disable") == std::string::npos &&
              own_command.find(":ro,z") != std::string::npos);

    FakeHost unreachable = remote;
    unreachable.podman_info_exit = 125;
    const auto failure = ContainerManager(unreachable.host()).check_podman();
    check("remote-only setup names the actual client and its endpoint",
          failure && failure->id == "podman_info" &&
              failure->message == "`podman-remote info` fails" &&
              lemon::utils::SetupReport{{*failure}}.action() ==
                  "Run `podman-remote info` with CONTAINER_HOST=unix:///run/host-podman/podman.sock"
                  " and fix the error it prints");

    FakeHost runc = remote;
    runc.oci_runtime = "runc";
    const auto runtime_failure = ContainerManager(runc.host()).check_podman();
    check("remote rootless Podman requires crun on the daemon host",
          runtime_failure && runtime_failure->id == "oci_runtime" &&
              lemon::utils::SetupReport{{*runtime_failure}}.action() ==
                  "Install crun on the Podman host and configure Podman to use it");

    remote.tools.insert("podman");
    check("the full Podman CLI still takes precedence when present",
          join(ContainerManager(remote.host()).run_command(example_spec()))
              .rfind("podman run ", 0) == 0);
}

void test_rootful_cni() {
    // Rootful lemond connects to the container's address, which an internal
    // network on Podman 4's CNI backend leaves unreachable. Either the port is
    // published or setup reports the problem, instead of a load that times out.
    FakeHost cni;
    cni.tools = {"podman"};
    cni.podman_rootless = "false";
    cni.network_backend = "cni";
    const ContainerManager cni_manager(cni.host());
    const bool published =
        join(cni_manager.run_command(example_spec())).find(" -p 127.0.0.1:") != std::string::npos;
    check("rootful Podman on CNI publishes the port or reports a setup failure",
          published || cni_manager.check_podman().has_value());

    FakeHost cni_service = cni;
    cni_service.account = "lemonade";
    cni_service.env = {{"CONTAINER_HOST", "unix:///run/podman-lemonade.sock"}};
    const auto cni_failure = ContainerManager(cni_service.host()).check_podman();
    check("the service's CNI fix removes CONTAINER_HOST and restarts lemond",
          cni_failure && cni_failure->id == "rootful_cni" &&
              lemon::utils::SetupReport{{*cni_failure}}.action() ==
                  "1. Remove CONTAINER_HOST from /etc/default/lemond to use rootless Podman\n"
                  "2. sudo systemctl restart lemond");
    FakeHost remote_only = cni_service;
    remote_only.tools = {"podman-remote"};
    const auto remote_failure = ContainerManager(remote_only.host()).check_podman();
    check("remote-only Podman on rootful CNI asks for a rootless endpoint and restart",
          remote_failure && remote_failure->id == "rootful_cni" &&
              lemon::utils::SetupReport{{*remote_failure}}.action() ==
                  "1. Set CONTAINER_HOST to a rootless Podman socket on the host "
                  "(in /etc/default/lemond for lemond.service)\n"
                  "2. Restart lemond with the updated environment (sudo systemctl restart lemond "
                  "for lemond.service, or recreate the Docker container if applicable)");
    remote_only.account = "alice";
    const auto user_failure = ContainerManager(remote_only.host()).check_podman();
    check("a user-started remote-only client also needs a configured endpoint and restart",
          user_failure && user_failure->id == "rootful_cni" &&
              lemon::utils::SetupReport{{*user_failure}}.action() ==
                  "1. Set CONTAINER_HOST to a rootless Podman socket on the host\n"
                  "2. Restart lemond with the updated environment (sudo systemctl restart lemond "
                  "for lemond.service, or recreate the Docker container if applicable)");

    FakeHost netavark = cni;
    netavark.network_backend = "netavark";
    check("rootful Podman on netavark passes the setup check",
          !ContainerManager(netavark.host()).check_podman());
    FakeHost rootless_cni = cni;
    rootless_cni.podman_rootless = "true";
    check("rootless Podman on CNI passes the setup check, since it publishes a port",
          !ContainerManager(rootless_cni.host()).check_podman());
}

void test_install_commands() {
    const auto podman = [](const std::string& os_release) {
        return ContainerManager::install_command(os_release, "podman", "Podman");
    };
    check("Rocky Linux matches fedora through ID_LIKE",
          podman("ID=\"rocky\"\nID_LIKE=\"rhel centos fedora\"\n") == "sudo dnf install podman");
    check("Fedora matches on ID", podman("ID=fedora\n") == "sudo dnf install podman");
    check("an unknown distribution gets the generic step",
          podman("ID=gentoo\n") == "Install Podman with the host's package manager");
    check("crun installs through the same package manager",
          ContainerManager::install_command("ID=ubuntu\nID_LIKE=debian\n", "crun", "crun") ==
                  "sudo apt install crun" &&
              ContainerManager::install_command("ID=gentoo\n", "crun", "crun") ==
                  "Install crun with the host's package manager");
}

void test_oci_runtime() {
    FakeHost runc;
    runc.tools = {"podman"};
    runc.gpu_access = true;
    runc.oci_runtime = "runc";
    const ContainerManager manager(runc.host());
    const auto failure = manager.check_podman();
    check("rootless Podman on runc asks for crun",
          failure && failure->id == "oci_runtime" &&
              failure->message ==
                  "Rootless Podman runs containers with runc, which cannot give them the GPU" &&
              lemon::utils::SetupReport{{*failure}}.action() == "sudo apt install crun");
    runc.oci_runtime = "crun";
    check("installing crun clears the failure without restarting lemond", !manager.check_podman());

    FakeHost fedora = runc;
    fedora.oci_runtime = "runc";
    fedora.files["/etc/os-release"] = "ID=fedora\n";
    const auto dnf = ContainerManager(fedora.host()).check_podman();
    check("Fedora is told to install crun with dnf",
          dnf && lemon::utils::SetupReport{{*dnf}}.action() == "sudo dnf install crun");

    FakeHost rootful = runc;
    rootful.oci_runtime = "runc";
    rootful.podman_rootless = "false";
    check("rootful Podman on runc passes, since it adds the device nodes' groups by ID",
          !ContainerManager(rootful.host()).check_podman());

    FakeHost own_socket = runc;
    own_socket.oci_runtime = "runc";
    own_socket.env = {{"CONTAINER_HOST", "unix:///run/user/1000/podman/podman.sock"},
                      {"XDG_RUNTIME_DIR", "/run/user/1000"}};
    const auto api = ContainerManager(own_socket.host()).check_podman();
    check("the account's podman.socket on runc asks for crun", api && api->id == "oci_runtime");
}

void test_helpers() {
    check("characters a container name rejects are escaped as _ plus hex",
          ContainerManager::container_name(13305, "llamacpp", "nathanw", "user.My Model:Q4/x") ==
              "lemonade-13305-llamacpp-nathanw-user.My_20Model_3aQ4_2fx");
    check("names that differ only in rejected characters keep distinct containers",
          ContainerManager::container_name(13305, "llamacpp", "nathanw", "user.foo/bar") !=
                  ContainerManager::container_name(13305, "llamacpp", "nathanw", "user.foo-bar") &&
              ContainerManager::container_name(13305, "llamacpp", "nathanw", "user.foo_2fbar") ==
                  "lemonade-13305-llamacpp-nathanw-user.foo__2fbar");
    check("two lemond instances loading the same model get distinct containers",
          ContainerManager::container_name(13305, "llamacpp", "nathanw", "Qwen3-4B-GGUF") !=
              ContainerManager::container_name(13306, "llamacpp", "nathanw", "Qwen3-4B-GGUF"));

    FakeHost ubuntu;
    check("a host without SELinux passes the SELinux check",
          !ContainerManager(ubuntu.host()).check_selinux());
    FakeHost fedora;
    fedora.files["/sys/fs/selinux/enforce"] = "1";
    fedora.files["/sys/fs/selinux/booleans/container_use_devices"] = "0 0";
    const auto selinux = ContainerManager(fedora.host()).check_selinux();
    check("enforcing SELinux without container_use_devices fails with its fix",
          selinux &&
              selinux->message ==
                  "SELinux is enforcing and the container_use_devices boolean is off" &&
              selinux->steps ==
                  std::vector<std::string>({"sudo setsebool -P container_use_devices 1"}));
    fedora.files["/sys/fs/selinux/booleans/container_use_devices"] = "1 1";
    check("the SELinux check passes once container_use_devices is on",
          !ContainerManager(fedora.host()).check_selinux());
    fedora.files["/sys/fs/selinux/booleans/container_use_devices"] = "0 0";
    fedora.files["/sys/fs/selinux/enforce"] = "0";
    check("permissive SELinux passes the SELinux check",
          !ContainerManager(fedora.host()).check_selinux());

    check("other publishers are refused",
          !ContainerManager::allowed_image("docker.io/library/ubuntu") &&
              !ContainerManager::allowed_image("docker.io/kyuz0x/image") &&
              !ContainerManager::allowed_image("docker.io/kyuz0/"));

    const std::string digest =
        "sha256:e79f876de3be84200172552b7abe5686a230f1fce02caa65dbba90372e3255c6";
    const auto pin = lemon::backends::parse_container_pin("vulkan-radv-performance@" + digest);
    check("a pin splits into tag and digest",
          pin && pin->tag == "vulkan-radv-performance" && pin->digest == digest);
    check("a pin needs a full sha256 digest",
          !lemon::backends::parse_container_pin("vulkan-radv-performance@sha256:e79f") &&
              !lemon::backends::parse_container_pin("vulkan-radv-performance") &&
              !lemon::backends::parse_container_pin("b0001"));
}

#ifndef _WIN32
// A Hugging Face cache, where each snapshot file links into blobs/.
void test_model_mounts() {
    namespace fs = std::filesystem;
    const fs::path repo = fs::temp_directory_path() / "lemonade-test-model-mounts";
    fs::remove_all(repo);
    const fs::path blobs = repo / "blobs";
    const fs::path snapshot = repo / "snapshots" / "abc";
    fs::create_directories(blobs);
    fs::create_directories(snapshot / "tokenizer" / "extra");
    for (const char* blob : {"b1", "b2", "b3"}) std::ofstream(blobs / blob) << blob;
    fs::create_symlink("../../blobs/b1", snapshot / "model.hgn");
    fs::create_symlink("../../../blobs/b2", snapshot / "tokenizer" / "vocab.json");
    fs::create_symlink("../../../../blobs/b3", snapshot / "tokenizer" / "extra" / "merges.txt");
    const std::string real_blobs = fs::canonical(blobs).string();

    const auto file = ContainerManager::model_mounts((snapshot / "model.hgn").string(),
                                                     "/mnt/models/model.hgn");
    check("a linked file mounts its blob",
          file.size() == 1 && file[0].source == real_blobs + "/b1" &&
              file[0].destination == "/mnt/models/model.hgn");

    const auto dir = ContainerManager::model_mounts((snapshot / "tokenizer").string(),
                                                    "/mnt/models/tokenizer");
    check("a directory mounts each file inside it, at the same relative path",
          dir.size() == 2 && dir[0].source == real_blobs + "/b3" &&
              dir[0].destination == "/mnt/models/tokenizer/extra/merges.txt" &&
              dir[1].source == real_blobs + "/b2" &&
              dir[1].destination == "/mnt/models/tokenizer/vocab.json");

    bool threw = false;
    try {
        ContainerManager::model_mounts((repo / "missing").string(), "/mnt/models/missing");
    } catch (const std::exception&) {
        threw = true;
    }
    check("a missing model file is refused", threw);

    check("a FIFO is created", ::mkfifo((repo / "fifo").c_str(), 0600) == 0);
    const int sock = ::socket(AF_UNIX, SOCK_STREAM, 0);
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    std::snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", (repo / "podman.sock").c_str());
    check("a socket is created",
          sock >= 0 && ::bind(sock, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0);
    fs::create_symlink("fifo", repo / "model.gguf");
    for (const char* name : {"fifo", "podman.sock", "model.gguf"}) {
        std::string error;
        try {
            ContainerManager::model_mounts((repo / name).string(), "/mnt/models/x");
        } catch (const std::exception& e) {
            error = e.what();
        }
        check(std::string("a model file that is not a regular file is refused: ") + name,
              error.find("is not a regular file") != std::string::npos);
    }
    if (sock >= 0) ::close(sock);
    fs::remove_all(repo);
}
#endif

void test_halogen_kernel_check() {
    // A Strix Halo on Linux 7.0: SVM set, cwsr_size = 16384 + 40 * 479232.
    const std::string node = "gfx_target_version 110501\ncapability 671326848\n"
                             "simd_count 80\nctl_stack_size 16384\ncwsr_size 19185664\n";
    check("Halogen passes a kernel with SVM and the gfx1151 fixes",
          !lemon::backends::halogen::check_kfd_node(node));
    const auto no_svm = lemon::backends::halogen::check_kfd_node(
        "capability 537109120\nsimd_count 80\nctl_stack_size 16384\ncwsr_size 19185664\n");
    check("Halogen refuses a kernel built without SVM",
          no_svm && no_svm->steps == std::vector<std::string>(
                        {"Install Linux 6.18.4 or newer, built with CONFIG_HSA_AMD_SVM"}));
    const auto old_cwsr = lemon::backends::halogen::check_kfd_node(
        "capability 671326848\nsimd_count 80\nctl_stack_size 16384\ncwsr_size 19169280\n");
    check("Halogen refuses a kernel whose CWSR size predates the gfx1151 fixes",
          old_cwsr && old_cwsr->steps ==
                          std::vector<std::string>({"Install Linux 6.18.4 or newer"}));
    check("Halogen refuses a kernel too old to report the CWSR sizes",
          lemon::backends::halogen::check_kfd_node("capability 671326848\nsimd_count 80\n")
              .has_value());
}

void test_gufo_argv() {
    const std::string argv = join(lemon::backends::gufo::build_server_argv(
        "Qwen3.8-27B-Gufo", "/mnt/models/target.gguf", "/mnt/models/mmproj-BF16.gguf",
        "/mnt/models/draft.gguf", "dflash2", 8192, "0.0.0.0", 8001, "--think off"));
    check("gufo serves the target under Lemonade's model name, with its projector and its "
          "DFlash2 draft",
          argv == "serve llm --model /mnt/models/target.gguf --served-model-name "
                  "Qwen3.8-27B-Gufo --context 8192 --host 0.0.0.0 --port 8001 --mmproj "
                  "/mnt/models/mmproj-BF16.gguf --speculative dflash2 --dflash-model "
                  "/mnt/models/draft.gguf --think off");
    check("gufo passes an MTP draft through --mtp-model and a DSpark draft through --dspark-model",
          join(lemon::backends::gufo::build_server_argv("m", "t.gguf", "", "d.gguf", "mtp", 0,
                                                        "127.0.0.1", 1, ""))
                      .find("--speculative mtp --mtp-model d.gguf") != std::string::npos &&
              join(lemon::backends::gufo::build_server_argv("m", "t.gguf", "", "d.gguf",
                                                            "dspark", 0, "127.0.0.1", 1, ""))
                      .find("--speculative dspark --dspark-model d.gguf") != std::string::npos);
    check("gufo serves a reranker from its model directory without llm-only flags",
          join(lemon::backends::gufo::build_rerank_argv(
              "Qwen3-Reranker-0.6B-Gufo", "/mnt/models/reranker", "127.0.0.1", 8002,
              "--max-connections 8")) ==
              "serve rerank --model /mnt/models/reranker --served-model-name "
              "Qwen3-Reranker-0.6B-Gufo --host 127.0.0.1 --port 8002 --max-connections 8");
    bool rerank_threw = false;
    try {
        lemon::backends::gufo::build_rerank_argv("m", "/m", "127.0.0.1", 1, "--port 9");
    } catch (const std::invalid_argument&) {
        rerank_threw = true;
    }
    check("gufo_args cannot move a reranker's port", rerank_threw);
    lemon::ModelInfo rerank_info;
    rerank_info.recipe = "gufo";
    rerank_info.type = lemon::ModelType::RERANKING;
    rerank_info.labels = {"reranking"};
    rerank_info.resolved_paths["main"] = "/nonexistent/reranker";
    lemon::backends::gufo::ops()->populate_metadata(rerank_info, {});
    check("gufo caps a reranker's context at its pair limit",
          rerank_info.max_context_window == 8192);
    const std::string own_head = join(lemon::backends::gufo::build_server_argv(
        "m", "t.gguf", "", "", "mtp", 0, "127.0.0.1", 1, ""));
    check("gufo drafts with the target's own MTP head when it has no MTP draft",
          own_head.find("--speculative mtp") != std::string::npos &&
              own_head.find("--mtp-model") == std::string::npos);
    const auto gguf = std::filesystem::temp_directory_path() / "lemonade_gufo_mtp_test.gguf";
    {
        std::string bytes("GGUF", 4);
        const auto put = [&bytes](auto value) {
            bytes.append(reinterpret_cast<const char*>(&value), sizeof(value));
        };
        const auto put_string = [&](const std::string& value) {
            put(static_cast<uint64_t>(value.size()));
            bytes.append(value);
        };
        put(uint32_t{3});
        put(uint64_t{0});
        put(uint64_t{2});
        put_string("general.architecture");
        put(uint32_t{8});
        put_string("qwen4exp");
        put_string("qwen4exp.nextn_predict_layers");
        put(uint32_t{4});
        put(uint32_t{1});
        std::ofstream(gguf, std::ios::binary | std::ios::trunc) << bytes;
    }
    lemon::ModelInfo found;
    found.recipe = "gufo";
    found.resolved_paths["main"] = lemon::utils::path_to_utf8(gguf);
    lemon::ModelInfo declared = found;
    declared.labels = {"mtp"};
    lemon::backends::gufo::ops()->populate_metadata(found, {});
    lemon::backends::gufo::ops()->populate_metadata(declared, {});
    std::filesystem::remove(gguf);
    check("gufo reads a GGUF's metadata but takes its mtp label only from the registry",
          found.gguf.caps.mtp &&
              std::find(found.labels.begin(), found.labels.end(), "mtp") == found.labels.end() &&
              declared.labels == std::vector<std::string>{"mtp"});
    check("gufo runs without speculative decoding when it has no mode",
          join(lemon::backends::gufo::build_server_argv("m", "t.gguf", "", "", "", 0,
                                                        "127.0.0.1", 1, ""))
                  .find("--speculative") == std::string::npos);
    using lemon::backends::gufo::speculative_mode;
    check("gufo reads a draft's mode from its GGUF architecture",
          speculative_mode("dflash", "qwen35") == "dflash2" &&
              speculative_mode("deepseek4-dspark", "deepseek4") == "dspark" &&
              speculative_mode("qwen4exp", "qwen4exp") == "mtp");
    bool threw = false;
    try {
        speculative_mode("llama", "qwen35");
    } catch (const std::invalid_argument&) {
        threw = true;
    }
    check("gufo refuses a draft of an architecture it cannot run", threw);
    threw = false;
    try {
        lemon::backends::gufo::build_server_argv("m", "t.gguf", "", "", "", 0, "127.0.0.1", 1,
                                                 "--port 9");
    } catch (const std::invalid_argument&) {
        threw = true;
    }
    check("gufo_args cannot move the port", threw);
    using lemon::backends::gufo::release_tag;
    check("gufo's host build comes from the release its image pin is tagged with",
          release_tag("0.34.0@sha256:49b1fce40cb43e33c46d91595e300cb320cdec768fcd976f8c8da24b402fc133") ==
                  "v0.34.0" &&
              release_tag("v0.35.0") == "v0.35.0");
    using lemon::backends::gufo::installed_version;
    const std::string pin =
        "0.35.0@sha256:99e9b5471b7a0000000000000000000000000000000000000000000000000000";
    check("a host install of the pinned gufo release reports the pin",
          installed_version("v0.35.0", pin, "") == pin &&
              installed_version("v0.35.0", pin, "builtin") == pin &&
              installed_version("v0.34.0", pin, "") == "v0.34.0");
    check("a gufo release the user pinned is reported as that release",
          installed_version("v0.35.0", pin, "v0.35.0") == "v0.35.0" &&
              installed_version("v0.34.0", pin, "v0.34.0") == "v0.34.0");
}

void test_ds4_memory_plan() {
    using lemon::backends::ds4::memory_plan;
    // The IQ2XXS model (80.8 GiB) with its DSpark support file (5.6 GiB).
    const auto small_pool = memory_plan(62.0, 86.4);
    check("ds4 streams on a 62 GiB pool with the expert, model and free budgets it was tuned for",
          !small_pool.resident && small_pool.expert_cache_gb == 24 &&
              small_pool.model_cache_gb == 12 && small_pool.free_reserve_gb == 37);
    const auto large_pool = memory_plan(115.0, 86.4);
    check("ds4 runs resident on a 115 GiB pool and leaves 16 GiB free",
          large_pool.resident && large_pool.expert_cache_gb == 0 &&
              large_pool.free_reserve_gb == 16);
    check("ds4 streams a model that would leave less than 16 GiB free",
          !memory_plan(115.0, 100.0).resident);
}

void test_descriptors_and_pins() {
    std::ifstream in(BACKEND_VERSIONS_JSON_PATH);
    const nlohmann::json versions = nlohmann::json::parse(in);
    for (const auto* desc : lemon::backends::all_descriptors()) {
        for (const auto& row : desc->support) {
            // A backend can run in a container on one OS and on the host on another.
            if (row.supported_os.count(lemon::get_current_os()) == 0) {
                continue;
            }
            const bool container = desc->container_for(row.backend) != nullptr;
            check(desc->recipe + ":" + row.backend + " is labeled container exactly when it has a policy",
                  container == (row.format == lemon::BackendFormat::Container));
        }
        for (const auto& [backend, policy] : desc->containers) {
            const std::string id = desc->recipe + ":" + backend;
            check(id + " pulls an allowed image",
                  ContainerManager::allowed_image(policy.image));
            const bool pinned = versions.contains(desc->recipe) &&
                                versions[desc->recipe].contains(backend) &&
                                versions[desc->recipe][backend].is_string();
            check(id + " is pinned to <tag>@<digest>",
                  pinned && lemon::backends::parse_container_pin(
                                versions[desc->recipe][backend].get<std::string>()));
        }
    }
#ifdef _WIN32
    check("gufo:rocm runs the release's Windows build on the host",
          lemon::backends::gufo::descriptor.container_for("rocm") == nullptr);
#else
    const auto& gufo_user = lemon::backends::gufo::descriptor.container_for("rocm")->user;
    check("gufo:rocm declares the gufo-org image's 1000:1000 user",
          gufo_user && gufo_user->uid == 1000 && gufo_user->gid == 1000);
#endif
}

// A version marker holds only a tag and digest, so an install made before a
// backend changed repositories still names an image under the old one.
void test_installed_images() {
    const fs::path cache = fs::temp_directory_path() / "lemonade-test-installed-images";
    fs::remove_all(cache);
    fs::create_directories(cache / "bin" / "gufo" / "rocm");
    const std::string previous_cache = lemon::utils::get_cache_dir();
    lemon::utils::set_cache_dir(cache.string());
    using lemon::backends::BackendUtils;

    check("a backend with no version marker names no installed image",
          BackendUtils::get_installed_backend_images("gufo", "rocm").empty());

    const std::string digest =
        "sha256:2d7e9995ff2dfd7035f610a419b4f38d5d1604c0c7ab7f3b81415ad6f3e8db8b";
    const std::string current = "ghcr.io/gufo-org/toolboxes/gufo-runtime@" + digest;
    const std::string former = "docker.io/kyuz0/amd-strix-halo-toolboxes@" + digest;
    std::ofstream(cache / "bin" / "gufo" / "rocm" / "version.txt") << "rocm-10.0-gufo@" << digest
                                                                    << "\n";
    const bool has_container_policy =
        lemon::backends::gufo::descriptor.container_for("rocm") != nullptr;
    const auto expected_images = has_container_policy ? std::vector<std::string>{current, former}
                                                      : std::vector<std::string>{};
    check("a version marker names the current and former images only for a container backend",
          BackendUtils::get_installed_backend_images("gufo", "rocm") == expected_images);

    FakeHost host;
    host.tools = {"podman"};
    host.images = {former, "docker.io/kyuz0/amd-strix-halo-toolboxes@sha256:other"};
    const auto expected_present = has_container_policy ? std::vector<std::string>{former}
                                                       : std::vector<std::string>{};
    check("only a container install's matching former image is reported as present",
          BackendUtils::get_present_installed_images(ContainerManager(host.host()), "gufo",
                                                     "rocm") == expected_present);
    host.images = {};
    check("an install whose image is gone has no present image",
          BackendUtils::get_present_installed_images(ContainerManager(host.host()), "gufo",
                                                     "rocm")
              .empty());

    lemon::utils::set_cache_dir(previous_cache);
    fs::remove_all(cache);
}

// Upgrade and uninstall remove every repository's name for an install, most of
// which never existed, so only a tool that cannot answer is worth a warning.
void test_remove_image() {
    std::vector<std::string> warnings;
    AixLog::Log::init({std::make_shared<AixLog::SinkCallback>(
        AixLog::Severity::warning,
        [&warnings](const AixLog::Metadata&, const std::string& message) {
            if (message.find("Could not remove image") != std::string::npos) {
                warnings.push_back(message);
            }
        })});
    const std::string image = "docker.io/kyuz0/amd-strix-halo-toolboxes@sha256:abc";

    FakeHost podman;
    podman.tools = {"podman"};
    podman.rmi = {125, "Error: " + image + ": image not known\n"};
    ContainerManager(podman.host()).remove_image(image);
    FakeHost docker;
    docker.tools = {"docker"};
    docker.rmi = {1, "Error response from daemon: No such image: " + image + "\n"};
    ContainerManager(docker.host()).remove_image(image);
    check("removing an image Podman or Docker does not have logs no warning", warnings.empty());

    docker.rmi = {1, "Cannot connect to the Docker daemon at unix:///var/run/docker.sock. "
                     "Is the docker daemon running?\n"};
    ContainerManager(docker.host()).remove_image(image);
    check("removing an image when the tool cannot answer still warns", warnings.size() == 1);
    AixLog::Log::init();
}

// Readiness diagnostics run between health probes, so they take a short
// timeout of their own.
void test_diagnostic_lookups() {
    FakeHost host;
    host.tools = {"docker"};
    host.stderr_noise = "";
    const ContainerManager manager(host.host());

    host.inspect = {0, "172.18.0.2\n"};
    check("address answers the container's address",
          manager.address("c") == "172.18.0.2" && host.timeouts.back() == 60);
    check("describe_address answers the address within its own timeout",
          manager.describe_address("c", 5) == "172.18.0.2" && host.timeouts.back() == 5 &&
              join(host.runs.back()) ==
                  "docker inspect --type container --format "
                  "{{range .NetworkSettings.Networks}}{{.IPAddress}}{{end}} c");
    host.inspect = {0, "\n"};
    check("describe_address of a container without an address says none",
          manager.describe_address("c", 5) == "none");
    host.inspect = {-1, ""};
    check("describe_address of an inspect that timed out does not say none",
          manager.describe_address("c", 5) ==
              "inspect did not finish within 5 s or was killed");
    host.inspect = {1, ""};
    check("describe_address of a failed inspect gives its exit code",
          manager.describe_address("c", 5) == "inspect exited with 1");

    host.inspect = {0, "State={\"Status\":\"running\"} Networks={}\n"};
    check("describe prints the container's state and networks",
          manager.describe("c", 5) == "State={\"Status\":\"running\"} Networks={}" &&
              host.timeouts.back() == 5 &&
              join(host.runs.back()) ==
                  "docker inspect --type container --format State={{json .State}} "
                  "Networks={{json .NetworkSettings.Networks}} c");

    host.inspect = {1, "Error response from daemon: No such container: c\n"};
    check("describe of a missing container gives the tool's error",
          manager.describe("c", 5) ==
              "inspect exited with 1: Error response from daemon: No such container: c");
    host.inspect = {-1, ""};
    check("describe of an inspect that timed out says so",
          manager.describe("c", 5) == "inspect did not finish within 5 s or was killed");

    FakeHost none;
    const ContainerManager without_tool(none.host());
    check("describe without a container tool says so",
          without_tool.describe("c", 5) == "neither podman nor docker is on PATH" &&
              without_tool.describe_address("c", 5) == "neither podman nor docker is on PATH" &&
              none.commands == 0);
}

}  // namespace

int main() {
    test_run_command();
    test_tool_choice_and_setup();
    test_system_service_setup();
    test_create_network();
    test_rootful_service();
    test_remote_podman_client();
    test_rootful_cni();
    test_install_commands();
    test_oci_runtime();
    test_helpers();
#ifndef _WIN32
    test_model_mounts();
#endif

    test_halogen_kernel_check();
    test_gufo_argv();
    test_ds4_memory_plan();
    test_descriptors_and_pins();
    test_installed_images();
    test_remove_image();
    test_diagnostic_lookups();

    if (failures == 0) {
        std::printf("\nAll container manager checks passed.\n");
        return 0;
    }
    std::printf("\n%d container manager check(s) failed.\n", failures);
    return 1;
}
