#include "configured_fixture.h"
#include "lemon/backends/configured/configured_server.h"
#include "lemon/container_process.h"
#include "lemon/utils/container_manager.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

#ifdef __linux__
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>
#endif

namespace {

namespace fs = std::filesystem;
using namespace lemon;
using namespace lemon::utils;
using json = nlohmann::json;
int checks = 0;
int failures = 0;

void check(bool ok, const std::string& label) {
    ++checks;
    if (!ok)
        ++failures;
    std::printf("%s %s\n", ok ? "PASS" : "FAIL", label.c_str());
}

template <class F> void rejects(F action, const std::string& label) {
    bool threw = false;
    try {
        action();
    } catch (const std::exception&) {
        threw = true;
    }
    check(threw, label);
}

template <class F> std::string error_of(F action) {
    try {
        action();
    } catch (const std::exception& error) {
        return error.what();
    }
    return "";
}

bool contains(const std::vector<std::string>& argv, const std::string& value) {
    return std::find(argv.begin(), argv.end(), value) != argv.end();
}

std::vector<std::string> values(const std::vector<std::string>& argv, const std::string& option) {
    std::vector<std::string> result;
    for (size_t i = 0; i + 1 < argv.size(); ++i)
        if (argv[i] == option)
            result.push_back(argv[i + 1]);
    return result;
}

ContainerRunSpec spec() {
    ContainerRunSpec result;
    result.recipe = "fixture";
    result.backend = "rocm";
    result.model = "org/model";
    result.name = ContainerManager::container_name(result.recipe, result.backend, result.model);
    result.network = result.name;
    result.port = 32123;
    result.image = "docker.io/kyuz0/toolbox@sha256:" + std::string(64, 'a');
    return result;
}

struct FakeHost {
    bool podman = true;
    bool podman_remote = false;
    bool docker = true;
    bool root = false;
    bool gpu = true;
    bool subids = true;
    bool cancelled_stream = false;
    int info_status = 0;
    int inspect_status = 0;
    int stream_status = 0;
    int network_status = 0;
    std::string podman_info = "true netavark crun";
    std::string docker_info = "Linux|[]";
    std::string user = "fixture-user";
    std::string fail_command;
    std::string inspect;
    std::vector<std::vector<std::string>> commands;
    std::vector<int> timeouts;
    std::vector<std::string> groups;
    std::vector<std::string> stream_lines;
    std::map<std::string, std::string> env;
    std::map<std::string, std::string> files;
    std::map<std::string, std::string> links;
    std::map<std::string, ContainerFileKind> kinds;
    std::vector<std::string> inventory;
    int sleeps = 0;

    FakeHost() { inspection(); }
    void inspection() {
        auto s = spec();
        json container;
        container["Name"] = "/" + s.name;
        container["Config"]["Labels"]["ai.lemonade"] = "";
        container["NetworkSettings"]["Networks"][s.network]["IPAddress"] = "10.88.0.4";
        inspect = json::array({container}).dump();
    }
    ContainerHost host() {
        ContainerHost result;
        result.on_path = [this](const auto& name) {
            return (name == "podman" && podman) || (name == "podman-remote" && podman_remote) ||
                   (name == "docker" && docker) || name == "getsubids";
        };
        result.gpu_devices_accessible = [this] { return gpu; };
        result.device_group_ids = [this](const auto& paths) {
            groups = paths;
            return std::vector<std::string>{"109"};
        };
        result.account = [this] { return user; };
        result.env = [this](const auto& name) { return env[name]; };
        result.is_root = [this] { return root; };
        result.read_file = [this](const auto& path) { return files[path]; };
        result.run = [this](const auto& argv, int timeout, bool) {
            commands.push_back(argv);
            timeouts.push_back(timeout);
            if (contains(argv, fail_command))
                throw std::runtime_error("injected host failure");
            if (argv.at(1) == "info")
                return CommandResult{info_status,
                                     argv.front() == "docker" ? docker_info : podman_info};
            if (argv.front() == "getsubids")
                return CommandResult{0, subids ? "0: lemonade 100000 65536" : ""};
            if (argv.at(1) == "inspect")
                return CommandResult{inspect_status, inspect};
            if (argv.at(1) == "network" && argv.at(2) == "create")
                return CommandResult{network_status, "fixture failure"};
            return CommandResult{0, ""};
        };
        result.stream = [this](const auto& argv, int timeout, const auto& on_line) {
            commands.push_back(argv);
            timeouts.push_back(timeout);
            for (const auto& line : stream_lines)
                if (!on_line(line)) {
                    cancelled_stream = true;
                    return -1;
                }
            return stream_status;
        };
        result.canonical = [this](const auto& path) {
            if (!links.count(path))
                throw std::runtime_error("Missing fake file");
            return links.at(path);
        };
        result.file_kind = [this](const auto& path) {
            return kinds.count(path) ? kinds.at(path) : ContainerFileKind::Other;
        };
        result.files = [this](const auto&) { return inventory; };
        result.sleep = [this](auto) { ++sleeps; };
        return result;
    }
    bool ran(const std::vector<std::string>& command) const {
        return std::find(commands.begin(), commands.end(), command) != commands.end();
    }
};

void pins_and_commands() {
    for (const auto& repo :
         {"docker.io/kyuz0/toolbox", "ghcr.io/peonist-ai/halogen-flash-server"}) {
        check(ContainerManager::allowed_image(repo),
              "Accepted image namespace " + std::string(repo));
        check(container_image(repo, "latest@sha256:" + std::string(64, 'a')) ==
                  std::string(repo) + "@sha256:" + std::string(64, 'a'),
              "Pin resolves to immutable identity");
    }
    for (const auto& repo :
         {"docker.io/other/toolbox", "docker.io/kyuz0/", "docker.io/kyuz0evil/toolbox",
          "ghcr.io/peonist-ai/../evil", "https://docker.io/kyuz0/toolbox",
          "docker.io/kyuz0/toolbox:latest", "docker.io/kyuz0/toolbox\n"}) {
        check(!ContainerManager::allowed_image(repo),
              "Rejected image repository " + std::string(repo));
    }
    check(parse_container_pin("latest@sha256:" + std::string(64, 'a')).has_value(),
          "Valid lowercase SHA256 pin");
    for (const auto& pin : std::vector<std::string>{
             "latest", "@sha256:" + std::string(64, 'a'), "latest@sha256:" + std::string(64, 'A'),
             "latest@sha256:" + std::string(63, 'a'), "latest@sha512:" + std::string(64, 'a'),
             "a/b@sha256:" + std::string(64, 'a')}) {
        check(!parse_container_pin(pin), "Malformed pin rejected");
    }
    check(short_container_pin("latest@sha256:" + std::string(64, 'a')) == "latest@aaaaaaaaaaaa",
          "Short pin retains channel");
    check(short_container_pin("invalid") == "invalid", "Invalid short pin unchanged");
    FakeHost host;
    ContainerManager manager(host.host());
    auto run = spec();
    run.devices = {"/dev/dri", "/dev/kfd"};
    run.cap_add = {"SYS_PTRACE"};
    run.mounts = {{"/cache/blob", "/mnt/models/main"}};
    run.env = {{"ENGINE", "a b"}};
    run.command = {"engine", "--pull=always", "a b", ";echo ignored"};
    auto argv = manager.run_command(run);
    check(argv.front() == "podman", "Podman preferred over Docker");
    check(contains(argv, "--rm") && contains(argv, "--init"),
          "Attached run retains init and automatic removal");
    check(contains(argv, "--pull=never"), "Run never pulls");
    check(contains(argv, "--cap-drop=all"), "All capabilities dropped");
    check(values(argv, "--cap-add") == run.cap_add, "Only granted capabilities added");
    check(std::find(argv.begin(), argv.end(), "--cap-drop=all") <
              std::find(argv.begin(), argv.end(), "--cap-add"),
          "Drop precedes capability grants");
    check(contains(argv, "--security-opt=no-new-privileges"), "No new privileges");
    check(!contains(argv, "--privileged") && !contains(argv, "--security-opt=seccomp=unconfined"),
          "Default seccomp and no privileged mode");
    check(values(argv, "--device") == run.devices, "Exact granted devices");
    check(values(argv, "--group-add") == std::vector<std::string>{"keep-groups"} && host.groups.empty(),
          "Rootless Podman retains host supplementary groups");
    FakeHost socket_host;
    socket_host.env["CONTAINER_HOST"] = "unix:///run/user/1000/podman/podman.sock";
    ContainerManager socket_manager(socket_host.host());
    const auto socket_args = socket_manager.run_command(run);
    check(values(socket_args, "--annotation") == std::vector<std::string>{"run.oci.keep_original_groups=1"} &&
          values(socket_args, "--group-add").empty(), "Podman socket uses the crun group annotation");
    FakeHost runc_host;
    runc_host.podman_info = "true netavark runc";
    ContainerManager runc_manager(runc_host.host());
    const auto problem = runc_manager.check_podman();
    check(problem && problem->id == "oci_runtime", "Setup reports rootless GPU crun requirement");
    rejects([&] { runc_manager.run_command(run); }, "Rootless GPU run without crun is refused");
    runc_host.podman_info = "true netavark crun";
    check(!runc_manager.check_podman(), "A newly installed crun is detected");
    check(values(argv, "-p") == std::vector<std::string>{"127.0.0.1:32123:32123"},
          "Rootless loopback publication only");
    check(values(argv, "-v") == std::vector<std::string>{"/cache/blob:/mnt/models/main:ro,z"},
          "Read only SELinux mount");
    check(values(argv, "--env") == std::vector<std::string>{"HOME=/var/tmp", "TMPDIR=/var/tmp", "ENGINE=a b"},
          "Environment remains separate argv values");
    auto image = std::find(argv.begin(), argv.end(), run.image);
    check(image != argv.end() && std::vector<std::string>(image + 1, argv.end()) == run.command,
          "Engine flags occur after immutable image");
    check(contains(argv, "--network=" + run.network), "Owned network attached");
    for (const auto& bad :
         std::vector<std::string>{"docker.io/kyuz0/toolbox:latest", "docker.io/kyuz0/toolbox",
                                  "docker.io/other/toolbox@sha256:" + std::string(64, 'a'),
                                  "docker.io/kyuz0/toolbox@sha256:" + std::string(63, 'a')}) {
        auto invalid = spec();
        invalid.image = bad;
        rejects([&] { manager.run_command(invalid); },
                "Mutable or untrusted image cannot reach run");
    }
    auto invalid = run;
    invalid.cap_add = {"ALL"};
    rejects([&] { manager.run_command(invalid); }, "All-capability wildcard rejected");
    invalid = run;
    invalid.network = "host";
    rejects([&] { manager.run_command(invalid); }, "Unowned run network rejected");
    for (const auto& mount : std::vector<ContainerMount>{{"/cache/a:rw", "/mnt/models/a"},
                                                         {"/cache/a", "/mnt/models/../a"},
                                                         {"/cache/a", "/mnt/models/a:rw"}}) {
        invalid = run;
        invalid.mounts = {mount};
        rejects([&] { manager.run_command(invalid); }, "Mount syntax escape rejected");
    }
    for (bool docker : {false, true}) {
        FakeHost rootful;
        rootful.podman = !docker;
        rootful.podman_info = "false netavark runc";
        ContainerManager runtime(rootful.host());
        argv = runtime.run_command(run);
        check(values(argv, "--group-add") == std::vector<std::string>{"109"} &&
                  rootful.groups == run.devices,
              "Groups are derived from the granted device nodes");
        check(values(argv, "-p").empty(), "Rootful runtime never publishes host port");
        check(argv.front() == (docker ? "docker" : "podman"), "Rootful tool selection");
    }
    check(ContainerManager::container_name("r", "b", "A/_ snow") == "lemonade-r-b-A_2f___20snow",
          "Container name byte escaping");
    check(ContainerManager::container_name("llamacpp", "nathanw", "user.My Model:Q4/x", 13305) ==
              "lemonade-13305-llamacpp-nathanw-user.My_20Model_3aQ4_2fx",
          "Instance-scoped name is lemonade-<instance>-<recipe>-<backend>-<model>");
    check(ContainerManager::container_name("llamacpp", "nathanw", "Qwen3-4B-GGUF", 13305) !=
              ContainerManager::container_name("llamacpp", "nathanw", "Qwen3-4B-GGUF", 13306),
          "Two lemond instances loading the same model get distinct containers");
}

void host_checks() {
    for (const auto& info : {"Docker Desktop|[]", "Linux|[\"name=rootless\"]"}) {
        FakeHost host;
        host.podman = false;
        host.docker_info = info;
        ContainerManager manager(host.host());
        check(manager.check_host().size() == 1, "Unsupported Docker host diagnosed");
        rejects([&] { manager.run_command(spec()); }, "Unsupported Docker rejected before run");
    }
    for (const auto& info : {"false cni runc", "garbage", "false unknown", "true netavark crun trailing"}) {
        FakeHost host;
        host.podman_info = info;
        ContainerManager manager(host.host());
        check(manager.check_podman().has_value(), "Unsafe or unknown Podman mode diagnosed");
        rejects([&] { manager.run_command(spec()); }, "Unsafe or unknown Podman mode rejected");
    }
    FakeHost host;
    host.podman = false;
    host.info_status = 1;
    ContainerManager docker(host.host());
    check(docker.check_host().front().id == "docker_access", "Docker daemon access checked");
    host.podman = true;
    ContainerManager podman(host.host());
    check(podman.check_podman()->id == "podman_info",
          "Unusable preferred Podman does not fall back");
    host.podman = host.docker = false;
    ContainerManager absent(host.host());
    check(!absent.tool(), "No runtime detected");
    rejects([&] { absent.run_command(spec()); }, "No runtime fails closed");
    host.podman = true;
    host.info_status = 0;
    host.gpu = false;
    host.user = "lemonade";
    ContainerManager inaccessible(host.host());
    auto failures = inaccessible.check_host();
    check(failures.front().steps == std::vector<std::string>{"sudo usermod -aG render lemonade"},
          "Setup requests render only");
    host.subids = false;
    check(inaccessible.check_podman()->id == "subordinate_ids", "Service subordinate IDs checked");
    host.subids = true;
    host.gpu = true;
    host.files["/sys/fs/selinux/enforce"] = "1";
    host.files["/sys/fs/selinux/booleans/container_use_devices"] = "0 0";
    check(inaccessible.check_selinux()->id == "selinux", "SELinux device permission checked");
    auto run = spec();
    run.devices = {"/dev/kfd"};
    rejects([&] { inaccessible.run_command(run); }, "KFD run enforces SELinux check");
    const auto install_podman = [](const std::string& os_release) {
        return ContainerManager::install_command(os_release, "podman", "Podman");
    };
    check(install_podman("ID=ubuntu\nID_LIKE=debian") == "sudo apt install podman",
          "Distro ancestor selects apt");
    check(install_podman("ID=\"rocky\"\nID_LIKE=\"rhel centos fedora\"\n") == "sudo dnf install podman",
          "Quoted ID_LIKE selects dnf");
    check(install_podman("ID=fedora") == "sudo dnf install podman", "Fedora selects dnf");
    check(install_podman("ID=arch") == "sudo pacman -S podman", "Arch selects pacman");
    check(install_podman("ID=gentoo\n") == "Install Podman with the host's package manager",
          "Unknown distribution gets the generic step");
    check(ContainerManager::install_command("ID=ubuntu\nID_LIKE=debian\n", "crun", "crun") ==
                  "sudo apt install crun" &&
              ContainerManager::install_command("ID=gentoo\n", "crun", "crun") ==
                  "Install crun with the host's package manager",
          "crun installs through the same package manager");
    rejects([] { ContainerManager incomplete(ContainerHost{}); },
            "Incomplete effects never fall back to host");
}

void mounts_images_networks() {
    FakeHost host;
    ContainerManager manager(host.host());
    host.links = {{"/snapshot", "/snapshot"},
                  {"/snapshot/a", "/blobs/a"},
                  {"/snapshot/sub/b", "/blobs/b"},
                  {"/alias", "/blobs/a"}};
    host.kinds = {{"/snapshot", ContainerFileKind::Directory},
                  {"/blobs/a", ContainerFileKind::File},
                  {"/blobs/b", ContainerFileKind::File}};
    host.inventory = {"/snapshot/sub/b", "/snapshot/a"};
    auto mounts = manager.model_mounts("/snapshot", "/mnt/models/bundle");
    check(mounts.size() == 2 && mounts[0].source == "/blobs/a" &&
              mounts[0].destination == "/mnt/models/bundle/a" && mounts[1].source == "/blobs/b" &&
              mounts[1].destination == "/mnt/models/bundle/sub/b",
          "HF links materialize as sorted individual files");
    check(manager.model_mounts("/alias", "/mnt/models/main")[0].source == "/blobs/a",
          "Single model symlink resolved");
    check(error_of([&] { manager.model_mounts("/missing", "/mnt/models/main"); }) ==
              "Model file '/missing' does not exist",
          "Missing model rejected");
    host.links["/socket"] = "/socket";
    check(error_of([&] { manager.model_mounts("/socket", "/mnt/models/main"); }) ==
              "Model file '/socket' is not a regular file",
          "Model path that is neither a file nor a directory rejected");
    host.inventory.push_back("/snapshot/a");
    rejects([&] { manager.model_mounts("/snapshot", "/mnt/models/bundle"); },
            "Duplicate mount target rejected");
    host.inventory = {"/elsewhere/a"};
    rejects([&] { manager.model_mounts("/snapshot", "/mnt/models/bundle"); },
            "Escaped inventory rejected");
    host.inventory = {"/snapshot/a"};
    host.kinds["/blobs/a"] = ContainerFileKind::Other;
    check(error_of([&] { manager.model_mounts("/snapshot", "/mnt/models/bundle"); }) ==
              "Model file '/snapshot/a' is not a regular file",
          "Unsupported model type rejected");
    host.kinds["/blobs/a"] = ContainerFileKind::File;
    host.inventory = {"/snapshot/broken"};
    check(error_of([&] { manager.model_mounts("/snapshot", "/mnt/models/bundle"); }) ==
              "Model file '/snapshot/broken' links to a file that does not exist",
          "Broken model link rejected");
    const auto s = spec();
    check(manager.has_image(s.image), "Image presence uses fake host");
    manager.remove_image(s.image);
    host.stream_lines = {"Copying blob aaa", "Copying blob aaa done", "bbb: Pulling fs layer",
                         "bbb: Pull complete"};
    std::vector<int> progress;
    manager.pull(s.image, [&](const DownloadProgress& p) {
        progress.push_back(p.percent);
        return true;
    });
    check(progress.front() == 0 && progress.back() == 100, "Pull progress ends at 100");
    check(host.ran({"podman", "pull", s.image}) && host.ran({"podman", "rmi", s.image}),
          "Pinned image pull/remove exact argv");
    rejects([&] { manager.pull(s.image, [](const auto&) { return false; }); },
            "Pull cancellation before host execution");
    rejects([&] { manager.pull(s.image, [](const auto& p) { return p.percent == 0; }); },
            "Pull cancellation during stream");
    check(host.cancelled_stream, "Host stream receives cancellation");
    host.stream_status = 2;
    rejects([&] { manager.pull(s.image, {}); }, "Failed pull rejected");
    manager.create_network(s.network);
    check(host.ran({"podman", "network", "create", "--internal", "--label", "ai.lemonade",
                    "--disable-dns", s.network}),
          "Labelled internal network created");
    manager.stop(s.name);
    check(host.ran({"podman", "stop", "--time", "10", s.name}) &&
              host.ran({"podman", "rm", "-f", s.name}) &&
              host.ran({"podman", "network", "rm", s.network}),
          "Stop removes container and owned network");
    host.fail_command = "stop";
    const auto before = host.commands.size();
    manager.stop(s.name);
    check(host.commands.size() == before + 3, "Cleanup continues after host stop exception");
    host.fail_command = "rm";
    manager.stop(s.name);
    check(host.commands.back() == std::vector<std::string>{"podman", "network", "rm", s.network},
          "Network cleanup survives container remove exception");
    FakeHost rootful;
    rootful.podman_info = "false netavark runc";
    ContainerManager root_manager(rootful.host());
    root_manager.create_network(s.network);
    check(rootful.ran(
              {"podman", "network", "create", "--internal", "--label", "ai.lemonade", s.network}),
          "Rootful network retains DNS gateway");
}

void addresses() {
    FakeHost host;
    ContainerManager manager(host.host());
    const auto s = spec();
    check(manager.address(s.name, s.network) == "10.88.0.4", "Owned network address returned");
    check(host.ran({"podman", "inspect", "--type", "container", s.name}) &&
              host.timeouts.back() == 5,
          "Inspector targets owned container with bound");
    auto original = json::parse(host.inspect);
    auto wrong = original;
    wrong[0]["NetworkSettings"]["Networks"]["aaa-other"] = {{"IPAddress", "10.99.0.8"}};
    host.inspect = wrong.dump();
    check(manager.address(s.name, s.network) == "10.88.0.4", "Wrong network address ignored");
    wrong[0]["NetworkSettings"]["Networks"].erase(s.network);
    host.inspect = wrong.dump();
    rejects([&] { manager.address(s.name, s.network); }, "Missing expected network fails closed");
    wrong = original;
    wrong[0]["Name"] = "/another-container";
    host.inspect = wrong.dump();
    rejects([&] { manager.address(s.name, s.network); }, "Wrong container rejected");
    wrong = original;
    wrong[0]["Config"]["Labels"] = json::object();
    host.inspect = wrong.dump();
    rejects([&] { manager.address(s.name, s.network); }, "Unlabelled container rejected");
    wrong = original;
    wrong.push_back(original[0]);
    host.inspect = wrong.dump();
    rejects([&] { manager.address(s.name, s.network); }, "Ambiguous inspection array rejected");
    wrong = original;
    wrong[0]["NetworkSettings"]["Networks"][s.network]["GlobalIPv6Address"] = "fd00::1";
    host.inspect = wrong.dump();
    rejects([&] { manager.address(s.name, s.network); }, "Ambiguous dual address rejected");
    host.inspect = original.dump();
    auto pos = host.inspect.find("\"IPAddress\":\"10.88.0.4\"");
    host.inspect.replace(pos, std::string("\"IPAddress\":\"10.88.0.4\"").size(),
                         "\"IPAddress\":\"10.88.0.4\",\"IPAddress\":\"10.88.0.5\"");
    rejects([&] { manager.address(s.name, s.network); }, "Duplicate inspection keys rejected");
    for (const auto& address :
         {"", "127.0.0.1", "0.1.2.3", "224.1.2.3", "169.254.2.3", "10.1.2.999", "10.1.2.3.4",
          "10.1.2.3.", "10.01.2.3", "10.1.2.3\n10.1.2.4", "http://10.1.2.3", "10.1.2.3:8000"}) {
        wrong = original;
        wrong[0]["NetworkSettings"]["Networks"][s.network]["IPAddress"] = address;
        host.inspect = wrong.dump();
        rejects([&] { manager.address(s.name, s.network); },
                "Invalid or missing address rejected " + std::string(address));
    }
    host.inspect = "garbage";
    rejects([&] { manager.address(s.name, s.network); }, "Malformed inspection rejected");
    rejects([&] { manager.address(s.name, "unowned-network"); },
            "Unowned address request rejected");
}

void remote_podman() {
    FakeHost remote;
    remote.podman = false;
    remote.docker = false;
    remote.podman_remote = true;
    remote.user = "lemonade";
    remote.env["XDG_RUNTIME_DIR"] = "/run/lemonade";
    check(!ContainerManager(remote.host()).tool(), "Unconfigured podman-remote is not a local engine");
    const SetupReport missing{ContainerManager(remote.host()).check_host()};
    check(missing.ids() == std::vector<std::string>{"container_tool"} &&
              missing.action() == "Set CONTAINER_HOST to the host Podman socket",
          "Unconfigured podman-remote asks for an endpoint instead of local Podman setup");
    remote.docker = true;
    check(ContainerManager(remote.host()).tool() == ContainerTool::Docker,
          "Unconfigured podman-remote does not shadow Docker");

    remote.env["CONTAINER_HOST"] = "unix:///run/host-podman/podman.sock";
    remote.subids = false;
    remote.gpu = false;
    remote.commands.clear();
    ContainerManager manager(remote.host());
    check(manager.tool() == ContainerTool::Podman,
          "Explicit remote Podman endpoint takes precedence over Docker");
    check(!manager.check_podman() && manager.rootless_podman() && remote.commands.size() == 1 &&
              remote.commands.front().front() == "podman-remote",
          "Rootless remote Podman answers info without local subordinate IDs");
    check(manager.check_host().empty() && !manager.check_podman() && remote.commands.size() == 1,
          "Cached remote info adds no client-side GPU group checks");
    auto run = spec();
    run.devices = {"/dev/dri"};
    const auto argv = manager.run_command(run);
    check(argv.front() == "podman-remote" &&
              values(argv, "--annotation") ==
                  std::vector<std::string>{"run.oci.keep_original_groups=1"} &&
              values(argv, "--group-add").empty() &&
              values(argv, "-p") == std::vector<std::string>{"127.0.0.1:32123:32123"},
          "Remote client uses the rootless GPU annotation and loopback port");
    manager.has_image(run.image);
    check(remote.commands.back().front() == "podman-remote",
          "Remote image inspection uses the selected client");

    FakeHost unreachable = remote;
    unreachable.info_status = 125;
    const auto failure = ContainerManager(unreachable.host()).check_podman();
    check(failure && failure->id == "podman_info" &&
              failure->message == "`podman-remote info` fails" &&
              SetupReport{{*failure}}.action() ==
                  "Run `podman-remote info` with CONTAINER_HOST=unix:///run/host-podman/podman.sock"
                  " and fix the error it prints",
          "Remote-only setup names the actual client and its endpoint");

    FakeHost runc = remote;
    runc.podman_info = "true netavark runc";
    const auto runtime_failure = ContainerManager(runc.host()).check_podman();
    check(runtime_failure && runtime_failure->id == "oci_runtime" &&
              runtime_failure->message ==
                  "Rootless Podman runs containers with runc, which cannot give them the GPU" &&
              SetupReport{{*runtime_failure}}.action() ==
                  "Install crun on the Podman host and configure Podman to use it",
          "Remote rootless Podman requires crun on the daemon host");

    remote.podman = true;
    check(ContainerManager(remote.host()).run_command(run).front() == "podman",
          "The full Podman CLI still takes precedence when present");
}

void podman_sockets() {
    FakeHost own;
    own.user = "lemonade";
    own.subids = false;
    own.env["XDG_RUNTIME_DIR"] = "/run/user/1000";
    own.env["CONTAINER_HOST"] = "unix:///run/user/1000/podman/podman.sock";
    const auto own_ids = ContainerManager(own.host()).check_podman();
    check(own_ids && own_ids->id == "subordinate_ids",
          "The account's own podman.socket still needs local subordinate IDs");
    own.subids = true;
    own.info_status = 1;
    const auto own_info = ContainerManager(own.host()).check_podman();
    check(own_info && own_info->id == "podman_info" &&
              SetupReport{{*own_info}}.action() == "systemctl --user enable --now podman.socket",
          "A failing own podman.socket is enabled through the user manager");
    own.info_status = 0;
    own.podman_info = "true netavark runc";
    own.files["/etc/os-release"] = "ID=fedora\n";
    const auto own_runtime = ContainerManager(own.host()).check_podman();
    check(own_runtime && own_runtime->id == "oci_runtime" &&
              SetupReport{{*own_runtime}}.action() == "sudo dnf install crun",
          "The account's own podman.socket on runc installs crun locally");
    own.gpu = false;
    own.podman_info = "true netavark crun";
    check(SetupReport{ContainerManager(own.host()).check_host()}.ids() ==
              std::vector<std::string>{"device_groups"},
          "The account's own podman.socket checks local GPU access");

    FakeHost local;
    local.info_status = 1;
    const auto local_info = ContainerManager(local.host()).check_podman();
    check(local_info && local_info->message == "`podman info` fails" &&
              SetupReport{{*local_info}}.action() ==
                  "Run `podman info` and fix the error it prints",
          "Local Podman failure names podman info");

    FakeHost rootful_service;
    rootful_service.user = "lemonade";
    rootful_service.subids = false;
    rootful_service.gpu = false;
    rootful_service.podman_info = "false netavark runc";
    rootful_service.env["CONTAINER_HOST"] = "unix:///run/podman-lemonade.sock";
    ContainerManager rootful_manager(rootful_service.host());
    check(!rootful_manager.check_podman() && rootful_manager.check_host().empty(),
          "Rootful Podman through CONTAINER_HOST needs no local subordinate IDs or GPU groups");
    check(std::none_of(rootful_service.commands.begin(), rootful_service.commands.end(),
                       [](const auto& argv) { return argv.front() == "getsubids"; }),
          "A foreign Podman socket never asks getsubids");

    FakeHost cni = rootful_service;
    cni.podman_info = "false cni runc";
    const auto cni_failure = ContainerManager(cni.host()).check_podman();
    check(cni_failure && cni_failure->id == "rootful_cni" &&
              SetupReport{{*cni_failure}}.action() ==
                  "1. Remove CONTAINER_HOST from /etc/default/lemond to use rootless Podman\n"
                  "2. sudo systemctl restart lemond",
          "The service's CNI fix removes CONTAINER_HOST and restarts lemond");
    FakeHost remote_only = cni;
    remote_only.podman = false;
    remote_only.docker = false;
    remote_only.podman_remote = true;
    const auto remote_failure = ContainerManager(remote_only.host()).check_podman();
    check(remote_failure && remote_failure->id == "rootful_cni" &&
              SetupReport{{*remote_failure}}.action() ==
                  "1. Set CONTAINER_HOST to a rootless Podman socket on the host "
                  "(in /etc/default/lemond for lemond.service)\n"
                  "2. Restart lemond with the updated environment (sudo systemctl restart lemond "
                  "for lemond.service, or recreate the Docker container if applicable)",
          "Remote-only Podman on rootful CNI asks for a rootless endpoint and restart");
    remote_only.user = "alice";
    const auto user_failure = ContainerManager(remote_only.host()).check_podman();
    check(user_failure && user_failure->id == "rootful_cni" &&
              SetupReport{{*user_failure}}.action() ==
                  "1. Set CONTAINER_HOST to a rootless Podman socket on the host\n"
                  "2. Restart lemond with the updated environment (sudo systemctl restart lemond "
                  "for lemond.service, or recreate the Docker container if applicable)",
          "A user-started remote-only client also needs a configured endpoint and restart");
}

void diagnostic_lookups() {
    FakeHost host;
    host.podman = false;
    ContainerManager manager(host.host());
    host.inspect = "172.18.0.2\n";
    check(manager.describe_address("c", 5) == "172.18.0.2" && host.timeouts.back() == 5 &&
              host.commands.back() ==
                  std::vector<std::string>{"docker", "inspect", "--type", "container", "--format",
                                           "{{range .NetworkSettings.Networks}}{{.IPAddress}}{{end}}",
                                           "c"},
          "describe_address answers the address within its own timeout");
    host.inspect = "\n";
    check(manager.describe_address("c", 5) == "none",
          "describe_address of a container without an address says none");
    host.inspect = "";
    host.inspect_status = -1;
    check(manager.describe_address("c", 5) == "inspect did not finish within 5 s or was killed",
          "describe_address of an inspect that timed out does not say none");
    host.inspect_status = 1;
    check(manager.describe_address("c", 5) == "inspect exited with 1",
          "describe_address of a failed inspect gives its exit code");

    host.inspect_status = 0;
    host.inspect = "State={\"Status\":\"running\"} Networks={}\n";
    check(manager.describe("c", 5) == "State={\"Status\":\"running\"} Networks={}" &&
              host.timeouts.back() == 5 &&
              host.commands.back() ==
                  std::vector<std::string>{"docker", "inspect", "--type", "container", "--format",
                                           "State={{json .State}} Networks={{json "
                                           ".NetworkSettings.Networks}}",
                                           "c"},
          "describe prints the container's state and networks");
    host.inspect_status = 1;
    host.inspect = "Error response from daemon: No such container: c\n";
    check(manager.describe("c", 5) ==
              "inspect exited with 1: Error response from daemon: No such container: c",
          "describe of a missing container gives the tool's error");
    host.inspect_status = -1;
    host.inspect = "";
    check(manager.describe("c", 5) == "inspect did not finish within 5 s or was killed",
          "describe of an inspect that timed out says so");

    FakeHost none;
    none.podman = none.docker = false;
    ContainerManager without_tool(none.host());
    check(without_tool.describe("c", 5) == "neither podman nor docker is on PATH" &&
              without_tool.describe_address("c", 5) == "neither podman nor docker is on PATH" &&
              none.commands.empty(),
          "describe without a container tool says so");
}

#ifdef __linux__
void special_model_files() {
    const auto root = fs::temp_directory_path() /
                      ("lemonade-container-mounts-" + std::to_string(::getpid()));
    fs::remove_all(root);
    fs::create_directories(root / "dir");
    std::ofstream(root / "model.gguf") << "GGUF";
    std::ofstream(root / "dir" / "vocab.json") << "{}";
    check(::mkfifo((root / "fifo").c_str(), 0600) == 0, "A FIFO is created");
    const int sock = ::socket(AF_UNIX, SOCK_STREAM, 0);
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    std::snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", (root / "podman.sock").c_str());
    check(sock >= 0 && ::bind(sock, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0,
          "A socket is created");
    fs::create_symlink("fifo", root / "link.gguf");
    fs::create_symlink("model.gguf", root / "alias.gguf");
    const ContainerManager manager(ContainerHost::real());
    for (const char* name : {"fifo", "podman.sock", "link.gguf"}) {
        check(error_of([&] { manager.model_mounts((root / name).string(), "/mnt/models/x"); })
                      .find("is not a regular file") != std::string::npos,
              std::string("A model path that is not a regular file is refused: ") + name);
    }
    const auto alias = manager.model_mounts((root / "alias.gguf").string(), "/mnt/models/x");
    check(alias.size() == 1 && alias[0].source == fs::canonical(root / "model.gguf").string(),
          "A model symlink mounts the regular file it resolves to");
    const auto directory = manager.model_mounts((root / "dir").string(), "/mnt/models/tokenizer");
    check(directory.size() == 1 && directory[0].destination == "/mnt/models/tokenizer/vocab.json",
          "A model directory mounts each regular file inside it");
    fs::create_symlink("../fifo", root / "dir" / "pipe");
    check(error_of([&] { manager.model_mounts((root / "dir").string(), "/mnt/models/tokenizer"); })
                  .find("is not a regular file") != std::string::npos,
          "A model directory holding a link to a FIFO is refused");
    check(error_of([&] { manager.model_mounts((root / "missing").string(), "/mnt/models/x"); })
                  .find("does not exist") != std::string::npos,
          "A missing model path is refused");
    if (sock >= 0)
        ::close(sock);
    fs::remove_all(root);
}
#endif

struct ClientState {
    ServerCommand invocation;
    bool alive = true;
    bool throw_start = false;
    int starts = 0;
    int stops = 0;
};
class FakeClient : public ServerProcess {
public:
    explicit FakeClient(std::shared_ptr<ClientState> state)
        : ServerProcess({}), state_(std::move(state)) {}
    ~FakeClient() override { handle_ = {nullptr, 0}; }
    std::string start(const ServerCommand& invocation) override {
        ++state_->starts;
        state_->invocation = invocation;
        if (state_->throw_start)
            throw std::runtime_error("injected spawn failure");
        handle_.pid = 4242;
        return "unused-client-host";
    }
    void stop() override {
        ++state_->stops;
        state_->alive = false;
        handle_ = {nullptr, 0};
    }
    bool running() const override { return handle_.pid && state_->alive; }

private:
    std::shared_ptr<ClientState> state_;
};

void processes() {
#ifdef __linux__
    const auto s = spec();
    ServerCommand command;
    command.program = "engine";
    command.args = {"--port", "32123"};
    command.port = s.port;
    command.env = {{"ENGINE", "1"}};
    for (bool rootless : {true, false}) {
        FakeHost host;
        host.podman_info = rootless ? "true netavark crun" : "false netavark runc";
        auto manager = std::make_shared<ContainerManager>(host.host());
        auto client = std::make_shared<ClientState>();
        {
            ContainerProcess process({}, s, manager, std::make_unique<FakeClient>(client));
            check(host.commands.empty(), "Container process construction is inert");
            check(process.manager() == manager && process.container_name() == s.name,
                  "Readiness diagnostics reach the process's own manager and container");
            check(process.start(command) == (rootless ? "127.0.0.1" : "10.88.0.4"),
                  "Process returns mode specific host");
            check(process.running() && process.handle().pid == 4242,
                  "Process seam reports client liveness and handle");
            check(client->invocation.program == "podman" && client->invocation.env.empty(),
                  "Only container client spawned without engine host environment");
            check(contains(process.command_line(), "ENGINE=1") &&
                      process.command_line().back() == "32123",
                  "Start command bound to image invocation");
            rejects([&] { process.start(command); }, "Repeated start rejected");
        }
        check(!client->alive && host.ran({"podman", "stop", "--time", "10", s.name}),
              "Destructor stops owned container and client");
    }
    for (const auto& failure : {"spawn", "network", "address", "exited", "timeout", "cancelled"}) {
        FakeHost host;
        host.podman_info = "false netavark runc";
        auto client = std::make_shared<ClientState>();
        auto now = std::chrono::steady_clock::time_point{};
        bool cancelled = false;
        ContainerProcessServices services{[&] { return cancelled; }, [&] { return now; },
                                          [&](auto duration) {
                                              now += duration;
                                              if (std::string(failure) == "cancelled")
                                                  cancelled = true;
                                          }};
        if (std::string(failure) == "spawn")
            client->throw_start = true;
        if (std::string(failure) == "network")
            host.network_status = 1;
        if (std::string(failure) == "address")
            host.inspect = "[]";
        if (std::string(failure) == "exited")
            client->alive = false;
        if (std::string(failure) == "timeout" || std::string(failure) == "cancelled")
            host.inspect_status = 1;
        ContainerProcess process({}, s, std::make_shared<ContainerManager>(host.host()),
                                 std::make_unique<FakeClient>(client), services);
        const auto error = error_of([&] { process.start(command); });
        check(!error.empty(), "Failed process start " + std::string(failure));
        if (std::string(failure) == "exited") {
            check(error == s.name + " exited before it started; its error is in the log above",
                  "A client that exits during start points at its own error");
        } else if (std::string(failure) == "timeout") {
            check(error == s.name + " got no address on its network",
                  "A container without an address names itself");
        }
        check(!process.running() && process.handle().pid == 0 && !client->alive &&
                  std::count(host.commands.begin(), host.commands.end(),
                             std::vector<std::string>{"podman", "rm", "-f", s.name}) == 2 &&
                  std::count(host.commands.begin(), host.commands.end(),
                             std::vector<std::string>{"podman", "network", "rm", s.name}) == 2,
              "Partial start cleans up " + std::string(failure));
    }
    {
        thinksound_oracle::HttpFixture http;
        thinksound_oracle::EffectsFixture effects(http.port);
        FakeHost host;
        auto manager = std::make_shared<ContainerManager>(host.host());
        auto client = std::make_shared<ClientState>();
        int factories = 0;
        auto run = s;
        run.port = 0;
        backends::ConfiguredServer server(
            thinksound_oracle::entry(), backends::BackendContext{"error"},
            {std::make_shared<thinksound_oracle::FixtureLaunchServices>(effects),
             [&](ProcessOutput output, const std::string&) {
                 ++factories;
                 return std::make_unique<ContainerProcess>(output, run, manager,
                                                           std::make_unique<FakeClient>(client));
             }});
        auto options = thinksound_oracle::empty_options();
        server.load("fixture", thinksound_oracle::model(), options);
        check(factories == 1 && client->starts == 1 && client->invocation.program == "podman",
              "ConfiguredServer make_process seam launches container adapter");
        server.unload();
        check(!client->alive && host.ran({"podman", "network", "rm", s.name}),
              "Configured unload owns container teardown");
    }
#endif
}

}

int main() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    try {
#ifdef __linux__
        pins_and_commands();
        host_checks();
        mounts_images_networks();
        addresses();
        remote_podman();
        podman_sockets();
        diagnostic_lookups();
        special_model_files();
        processes();
#else
        FakeHost host;
        auto client = std::make_shared<ClientState>();
        ContainerProcess process({}, spec(), std::make_shared<ContainerManager>(host.host()),
                                 std::make_unique<FakeClient>(client));
        rejects([&] { process.start({}); }, "Non-Linux container start rejected");
        check(host.commands.empty() && client->starts == 0,
              "Non-Linux rejection precedes host effects");
#endif
    } catch (const std::exception& error) {
        check(false, std::string("Unexpected exception: ") + error.what());
    }
    std::printf("%d checks, %d failures\n", checks, failures);
    return failures ? 1 : 0;
}
