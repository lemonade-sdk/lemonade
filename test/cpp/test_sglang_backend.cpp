// Offline tests for the experimental sglang:rocm backend: profile validation,
// the install state machine, device and argument policy, and a full launch,
// proxy and unload cycle against a fake SGLang child. No GPU, network or wheel.

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <csignal>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <typeinfo>
#include <vector>

#include <sys/types.h>
#include <unistd.h>

#include <nlohmann/json.hpp>

#include "lemon/auto_tune.h"
#include "lemon/backend_manager.h"
#include "lemon/backends/backend_descriptor_registry.h"
#include "lemon/backends/backend_ops.h"
#include "lemon/backends/backend_registry.h"
#include "lemon/backends/backend_utils.h"
#include "lemon/backends/python_env.h"
#include "lemon/backends/sglang/sglang.h"
#include "lemon/backends/sglang/sglang_launch.h"
#include "lemon/backends/sglang/sglang_profile.h"
#include "lemon/backends/sglang/sglang_server.h"
#include "lemon/error_types.h"
#include "lemon/utils/http_client.h"
#include "lemon/utils/json_utils.h"
#include "lemon/utils/path_utils.h"

namespace fs = std::filesystem;
using json = nlohmann::json;
using namespace lemon::backends;
using namespace lemon::backends::python_env;
using namespace lemon::backends::sglang;

namespace {

int failures = 0;

void expect(bool condition, const std::string& label) {
    std::cout << (condition ? "PASS: " : "FAIL: ") << label << std::endl;
    if (!condition) ++failures;
}

template <typename Fn>
void expect_throws(Fn fn, const std::string& fragment, const std::string& label) {
    try {
        fn();
        expect(false, label + " (no exception)");
    } catch (const std::exception& e) {
        const bool matched = std::string(e.what()).find(fragment) != std::string::npos;
        if (!matched) std::cout << "  got: " << e.what() << std::endl;
        expect(matched, label);
    }
}

struct TempDir {
    fs::path path;
    TempDir() {
        char pattern[] = "/tmp/lemonade-sglang-test-XXXXXX";
        path = mkdtemp(pattern);
    }
    ~TempDir() {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
};

std::string read_text(const fs::path& path) {
    std::ifstream in(path);
    std::stringstream buffer;
    buffer << in.rdbuf();
    return buffer.str();
}

void write_text(const fs::path& path, const std::string& text) {
    fs::create_directories(path.parent_path());
    std::ofstream(path, std::ios::trunc) << text;
}

bool has_env(const EnvVars& env, const std::string& name, const std::string& value) {
    for (const auto& [k, v] : env) {
        if (k == name && v == value) return true;
    }
    return false;
}

bool has_env_name(const EnvVars& env, const std::string& name) {
    for (const auto& entry : env) {
        if (entry.first == name) return true;
    }
    return false;
}

// ---------------------------------------------------------------------------
// Profiles

const std::string kSglang = "1.0.0+lemonade.gfx1151.g16f6c248.rocm100";
const std::string kKernel = "0.4.12+lemonade.gfx1151.g16f6c248.rocm100";
const std::string kTorch = "2.11.0+rocm10.0.0";
const std::string kHip = "7.15.26333";

json package(const std::string& name, const std::string& version,
             const std::string& base = "https://wheels.example.invalid/") {
    return {{"name", name},
            {"version", version},
            {"url", base + name + "-" + version + "-py3-none-any.whl"},
            {"sha256", std::string(64, 'a')},
            {"size", 10}};
}

const json& profile_fixtures() {
    static const json fixtures = lemon::utils::JsonUtils::load_from_file(SGLANG_PROFILE_FIXTURES);
    return fixtures;
}

json valid_profile() {
    return profile_fixtures()["valid"];
}

json fixture_case_profile(const json& c) {
    json patch = json::array();
    const json set = c.value("set", json::object());
    for (const auto& [pointer, value] : set.items()) {
        patch.push_back({{"op", "add"}, {"path", pointer}, {"value", value}});
    }
    const json remove = c.value("remove", json::array());
    for (const auto& pointer : remove) {
        patch.push_back({{"op", "remove"}, {"path", pointer}});
    }
    if (c.contains("add_package")) {
        patch.push_back({{"op", "add"}, {"path", "/packages/-"}, {"value", c["add_package"]}});
    }
    return valid_profile().patch(patch);
}

void test_profile_validation() {
    const Profile profile = parse_profile(valid_profile(), false);
    expect(profile.packages.size() == 6 && profile.packages.front().name == "amd-aiter",
           "profile packages are normalized and sorted");
    expect(profile.sglang_version == kSglang && profile.torch_version == kTorch &&
               profile.plugin_version == "0.1.0",
           "profile keeps the expected versions");
    expect(profile.digest.size() == 64, "profile digest is a SHA-256");

    const std::string requirements = requirements_text(profile.packages);
    expect(requirements.find("sglang @ https://wheels.example.invalid/sglang-" + kSglang +
                             "-py3-none-any.whl --hash=sha256:" + std::string(64, 'a') + "\n") !=
               std::string::npos,
           "requirements pin each wheel by URL and hash");
    expect(download_bytes(profile.packages) == 60, "download size sums the pinned sizes");

    const std::string id = installed_id("sglang-1.0.0", profile);
    expect(id == "sglang-1.0.0-gfx1151-" + profile.digest.substr(0, 12),
           "installed id starts with the version pin");
    json other = valid_profile();
    other["packages"][4]["sha256"] = std::string(64, 'b');
    expect(installed_id("sglang-1.0.0", parse_profile(other, false)) != id,
           "changing a wheel hash changes the installed id");
    expect(installed_id("sglang-1.0.0", parse_profile(valid_profile(), true)).find("-local-") !=
               std::string::npos,
           "a local profile is marked in the installed id");

    for (const auto& c : profile_fixtures()["accepted"]) {
        const json j = fixture_case_profile(c);
        try {
            parse_profile(j, c.value("local", false));
            expect(true, "accepts " + c["label"].get<std::string>());
        } catch (const std::exception& e) {
            std::cout << "  got: " << e.what() << std::endl;
            expect(false, "accepts " + c["label"].get<std::string>());
        }
    }
    for (const auto& c : profile_fixtures()["rejected"]) {
        const json j = fixture_case_profile(c);
        expect_throws([&] { parse_profile(j, c.value("local", false)); }, c["cpp_error"].get<std::string>(),
                      "rejects " + c["label"].get<std::string>());
    }

    json floor = valid_profile();
    floor["min_glibc"] = "2.39";
    expect(parse_profile(floor, false).min_glibc == "2.39", "a glibc floor is read");
    expect(parse_profile(valid_profile(), false).min_glibc.empty(), "the glibc floor is optional");
    expect(version_at_least("2.39", "2.39") && version_at_least("2.40", "2.39") &&
               version_at_least("2.39.1", "2.39") && !version_at_least("2.35", "2.39") &&
               !version_at_least("2.4", "2.39"),
           "glibc versions compare numerically");
}

json wheel_dir_profile() {
    json j = valid_profile();
    for (auto& entry : j["packages"]) {
        const std::string url = entry["url"];
        entry["url"] = url.substr(url.rfind('/') + 1);
    }
    return j;
}

void write_wheels(const fs::path& dir, const json& profile) {
    for (const auto& entry : profile["packages"]) {
        write_text(dir / entry["url"].get<std::string>(),
                   std::string(entry["size"].get<size_t>(), 'w'));
    }
}

void test_local_wheel_dir() {
    const json blocked = {{"targets", {{"gfx1151", {{"profile", nullptr}}}}}};
    TempDir dir;
    const fs::path wheels = dir.path / "dist dir";
    const json profile = wheel_dir_profile();
    write_text(wheels / kLocalProfileFile, profile.dump());
    write_wheels(wheels, profile);

    auto choice = choose_profile(blocked, "gfx1151", lemon::utils::path_to_utf8(wheels));
    expect(choice.profile && choice.profile->local, "a wheel directory is a local profile");
    bool resolved = choice.profile.has_value();
    for (const auto& p : choice.profile ? choice.profile->packages : std::vector<LockedWheel>{}) {
        resolved = resolved && p.url.rfind("file:///", 0) == 0 &&
                   p.url.find("/dist%20dir/") != std::string::npos &&
                   p.url.find(" ") == std::string::npos;
    }
    expect(resolved, "bare wheel names become percent-encoded file URLs in that directory");
    expect(choice.profile && requirements_text(choice.profile->packages).find("sglang @ file:///") !=
                                 std::string::npos,
           "local wheels are installed by file URL and hash");

    choice = choose_profile(blocked, "gfx1151",
                            lemon::utils::path_to_utf8(wheels / kLocalProfileFile));
    expect(choice.profile.has_value(), "the profile file itself may be named");

    const std::string built = installed_id("sglang-1.0.0", *choice.profile);
    fs::remove(wheels / profile["packages"][1]["url"].get<std::string>());
    choice = choose_profile(blocked, "gfx1151", lemon::utils::path_to_utf8(wheels));
    expect(!choice.profile && choice.unavailable_reason.find("is not in") != std::string::npos,
           "a missing wheel is reported before installing");
    expect(choice.unresolved && !choice.unpublished, "a profile with missing wheels still names its build");
    expect(active_env_serves(choice, built, "sglang-1.0.0", "gfx1151"),
           "the environment built from a profile serves after its wheels are deleted");
    expect(!active_env_serves(choice, "sglang-1.0.0-gfx1151-local-000000000000", "sglang-1.0.0", "gfx1151"),
           "an environment built from another profile does not");

    write_wheels(wheels, profile);
    write_text(wheels / profile["packages"][2]["url"].get<std::string>(), "short");
    choice = choose_profile(blocked, "gfx1151", lemon::utils::path_to_utf8(wheels));
    expect(!choice.profile && choice.unavailable_reason.find("bytes") != std::string::npos,
           "a truncated wheel is reported before installing");

    write_wheels(wheels, profile);
    expect(choose_profile(blocked, "gfx1151", lemon::utils::path_to_utf8(wheels)).profile.has_value(),
           "a repaired wheel directory is installable again");
}

void test_choose_profile() {
    const json blocked = {{"targets",
                           {{"gfx1151",
                             {{"profile", nullptr},
                              {"missing", json::array({"published wheels", "aiter"})}}}}}};
    auto choice = choose_profile(blocked, "gfx1151", "");
    expect(!choice.profile, "a null profile is not installable");
    expect(choice.unpublished, "a null profile reads as unpublished");
    expect(active_env_serves(choice, "sglang-1.0.0-gfx1151-aaaaaaaaaaaa", "sglang-1.0.0", "gfx1151"),
           "an installed environment of the same pin serves while nothing is published");
    expect(!active_env_serves(choice, "sglang-1.0.0-gfx942-aaaaaaaaaaaa", "sglang-1.0.0", "gfx1151") &&
               !active_env_serves(choice, "sglang-0.9.0-gfx1151-aaaaaaaaaaaa", "sglang-1.0.0", "gfx1151"),
           "one for another target or pin does not");
    expect(choice.unavailable_reason.find("Missing: published wheels; aiter") != std::string::npos &&
               choice.unavailable_reason.find("sglang-local") != std::string::npos &&
               choice.unavailable_reason.find("LEMONADE_SGLANG_ROCM_PROFILE") != std::string::npos,
           "the diagnostic lists what is missing and the local wheel directory");

    const json pinned = {{"targets", {{"gfx1151", {{"profile", valid_profile()}}}}}};
    choice = choose_profile(pinned, "gfx1151", "");
    expect(choice.profile && !choice.profile->local, "a pinned profile is chosen");
    expect(!choose_profile(pinned, "gfx942", "").profile, "an unknown target has no profile");

    TempDir dir;
    write_text(dir.path / "local.json", valid_profile().dump());
    choice = choose_profile(blocked, "gfx1151", lemon::utils::path_to_utf8(dir.path / "local.json"));
    expect(choice.profile && choice.profile->local, "a local profile overrides the resource");
    choice = choose_profile(blocked, "gfx1151", lemon::utils::path_to_utf8(dir.path / "absent.json"));
    expect(!choice.profile && choice.unavailable_reason.find("readable JSON") != std::string::npos,
           "an unreadable local profile is reported");
    expect(!active_env_serves(choice, "sglang-1.0.0-gfx1151-aaaaaaaaaaaa", "sglang-1.0.0", "gfx1151"),
           "a broken local profile never falls back to an installed environment");
    json bad = valid_profile();
    bad["packages"][1]["sha256"] = "x";
    write_text(dir.path / "bad.json", bad.dump());
    choice = choose_profile(pinned, "gfx1151", lemon::utils::path_to_utf8(dir.path / "bad.json"));
    expect(!choice.profile, "an invalid local profile never falls back to another profile");
}

void test_shipped_resource() {
    const json resource = lemon::utils::JsonUtils::load_from_file(
        lemon::utils::get_resource_path("resources/sglang_rocm_profiles.json"));
    const UvPin uv = shipped_uv_pin();
    expect(uv.url.find("/" + uv.version + "/") != std::string::npos && uv.size > 0,
           "the shipped uv pin is complete");
    expect_throws(
        [&] {
            parse_uv_pin({{"version", "1.0.0"}, {"url", "https://example.com/uv/"},
                          {"sha256", std::string(64, 'a')}, {"size", 1}});
        },
        "file name", "a uv url must name the archive it downloads");
    for (const auto& target : supported_targets()) {
        const auto choice = choose_profile(resource, target, "");
        const json& entry = resource["targets"][target];
        if (entry["profile"].is_null()) {
            expect(!choice.profile && entry["missing"].is_array() && !entry["missing"].empty(),
                   target + " stays uninstallable and says what is missing");
        } else {
            expect(choice.profile && !choice.profile->local, target + " ships a valid profile");
        }
    }
}

// ---------------------------------------------------------------------------
// Probe

json matching_probe() {
    return {{"python", "3.12.13"},  {"sglang", kSglang},  {"sglang-kernel", kKernel},
            {"torch", kTorch},      {"hip", kHip},        {"cuda", nullptr},
            {"cxx11_abi", true},    {"cuda_dists", json::array()},
            {"aiter", true},        {"aiter_core_prebuilt", true},
            {"gpu", "gfx1151:xnack-"},
            {"plugin", "0.1.0"},     {"plugins", json::array({"lemonade_sglang_rocm"})}};
}

void test_probe() {
    const Profile profile = parse_profile(valid_profile(), false);
    const auto line = parse_probe_line(std::string(kProbePrefix) + matching_probe().dump());
    expect(line.has_value(), "the probe line parses");
    expect(!parse_probe_line("LEMONADE_SGLANG_PROBE {broken").has_value(),
           "a malformed probe line is ignored");
    try {
        check_probe(*line, profile);
        expect(true, "a matching environment passes the probe");
    } catch (const std::exception& e) {
        expect(false, std::string("a matching environment passes the probe: ") + e.what());
    }
    const std::vector<std::pair<std::function<void(json&)>, std::string>> cases = {
        {[](json& p) { p["sglang-kernel"] = nullptr; }, "sglang-kernel"},
        {[](json& p) { p["torch"] = "2.11.0+cu128"; }, "torch 2.11.0+cu128"},
        {[](json& p) { p["cuda"] = "12.8"; }, "CUDA build"},
        {[](json& p) { p["cxx11_abi"] = false; }, "ABI"},
        {[](json& p) { p["cuda_dists"] = json::array({"nvidia-nccl-cu12"}); }, "CUDA packages"},
        {[](json& p) { p["aiter"] = false; }, "aiter"},
        {[](json& p) { p.erase("aiter_core_prebuilt"); }, "module_aiter_core"},
        {[](json& p) { p["gpu"] = "gfx1100"; }, "gfx1100"},
        {[](json& p) { p["gpu"] = nullptr; }, "(none)"},
        {[](json& p) { p["gpu_error"] = "HIP failure"; }, "HIP failure"},
        {[](json& p) { p["python"] = "3.12.3"; }, "Python 3.12.3"},
        {[](json& p) { p["plugin"] = nullptr; }, "lemonade-sglang-rocm (none)"},
        {[](json& p) { p["plugins"] = json::array(); }, "plugin entry point"},
    };
    for (const auto& [mutate, fragment] : cases) {
        json probe = matching_probe();
        mutate(probe);
        expect_throws([&] { check_probe(probe, profile); }, fragment,
                      "probe rejects mismatch: " + fragment);
    }
}

// ---------------------------------------------------------------------------
// Install state machine

struct FakeInstall {
    int create_calls = 0;
    std::function<void()> fail_install;
    std::function<void()> fail_validate;

    InstallSteps steps() {
        InstallSteps s;
        s.create_env = [this](const fs::path& env_dir) {
            ++create_calls;
            write_text(env_python(env_dir), "#!/bin/sh\n");
        };
        s.install_packages = [this](const fs::path&) {
            if (fail_install) fail_install();
        };
        s.validate = [this](const fs::path&) {
            if (fail_validate) fail_validate();
            return json{{"probe", "ok"}};
        };
        return s;
    }
};

size_t env_count(const Layout& layout) {
    size_t count = 0;
    for (const auto& entry : fs::directory_iterator(layout.envs())) {
        if (entry.is_directory()) ++count;
    }
    return count;
}

void test_install_state_machine() {
    TempDir dir;
    const Layout layout{dir.path / "sglang" / "rocm"};
    FakeInstall fake;

    expect(!read_active_env(layout), "nothing is active before an install");
    expect(install_env(layout, "sglang-1.0.0-gfx1151-aaa", false, fake.steps()) ==
               InstallOutcome::Installed,
           "a first install builds an environment");
    auto active = read_active_env(layout);
    expect(active && active->id == "sglang-1.0.0-gfx1151-aaa", "the new environment is active");
    expect(read_text(layout.version_file()) == "sglang-1.0.0-gfx1151-aaa",
           "version.txt records the installed id");
    expect(json::parse(read_text(active->dir / kReadyMarker))["id"] == "sglang-1.0.0-gfx1151-aaa",
           "the ready marker names the id");
    const fs::path first = active->dir;

    expect(install_env(layout, "sglang-1.0.0-gfx1151-aaa", false, fake.steps()) ==
                   InstallOutcome::AlreadyInstalled &&
               fake.create_calls == 1,
           "an install of the active id is a no-op");

    fake.fail_install = [] { throw std::runtime_error("corrupted wheel"); };
    expect_throws([&] { install_env(layout, "sglang-1.0.0-gfx1151-bbb", false, fake.steps()); },
                  "corrupted wheel", "a failed install reports its error");
    active = read_active_env(layout);
    expect(active && active->dir == first, "a failed install keeps the previous environment");
    expect(env_count(layout) == 1, "a failed install leaves no partial environment");

    fake.fail_install = nullptr;
    fake.fail_validate = [] { throw InstallCancelled(); };
    expect_throws([&] { install_env(layout, "sglang-1.0.0-gfx1151-bbb", false, fake.steps()); },
                  "cancelled", "a cancelled install stops");
    active = read_active_env(layout);
    expect(active && active->dir == first && env_count(layout) == 1,
           "a cancelled install keeps the previous environment and nothing else");

    {
        auto held = FileLock::try_acquire(first / kInUseLock, false);
        fake.fail_validate = nullptr;
        expect(install_env(layout, "sglang-1.0.0-gfx1151-bbb", false, fake.steps()) ==
                   InstallOutcome::Installed,
               "a retry after a failure succeeds");
        active = read_active_env(layout);
        expect(active && active->id == "sglang-1.0.0-gfx1151-bbb", "the retry activates its environment");
        expect(fs::exists(first), "an environment a running server holds is kept");
    }
    remove_inactive_envs(layout);
    expect(!fs::exists(first) && env_count(layout) == 1,
           "an inactive environment is removed once released");

    const fs::path before_force = read_active_env(layout)->dir;
    expect(install_env(layout, "sglang-1.0.0-gfx1151-bbb", true, fake.steps()) ==
                   InstallOutcome::Installed &&
               read_active_env(layout)->dir != before_force && !fs::exists(before_force),
           "a forced reinstall builds a fresh environment and drops the old one");

    {
        auto install_lock = FileLock::try_acquire(layout.lock_file(), true);
        expect_throws([&] { install_env(layout, "sglang-1.0.0-gfx1151-ccc", false, fake.steps()); },
                      "Another install", "a concurrent install is refused");
    }

    // Records that do not point at a validated environment are never active.
    const fs::path half = layout.envs() / "half";
    write_text(env_python(half), "");
    write_text(layout.active_file(), json{{"id", "x"}, {"env", "half"}}.dump());
    expect(!read_active_env(layout), "an environment without a ready marker is not active");
    write_text(half / kReadyMarker, json{{"id", "other"}}.dump());
    expect(!read_active_env(layout), "a ready marker for another id is not active");
    write_text(layout.active_file(), json{{"id", "x"}, {"env", "../half"}}.dump());
    expect(!read_active_env(layout), "an active record cannot leave the envs directory");
    write_text(layout.active_file(), "{not json");
    expect(!read_active_env(layout), "a corrupted active record is not active");
}

void test_remove_store() {
    TempDir dir;
    const Layout layout{dir.path / "sglang" / "rocm"};
    remove_store(layout);
    expect(!fs::exists(layout.root), "uninstalling nothing is a no-op");

    FakeInstall fake;
    install_env(layout, "sglang-1.0.0-gfx1151-aaa", false, fake.steps());
    const fs::path running = read_active_env(layout)->dir;
    {
        // A second open file description behaves like another lemond.
        auto held = FileLock::try_acquire(running / kInUseLock, false);
        install_env(layout, "sglang-1.0.0-gfx1151-bbb", true, fake.steps());
        expect(fs::exists(running), "the environment a server runs from survives a reinstall");
        expect_throws([&] { remove_store(layout); }, "in use by a running server",
                      "an uninstall refuses while another server runs from an environment");
        expect(read_active_env(layout) && fs::exists(running) && fs::exists(layout.lock_file()),
               "a refused uninstall removes nothing");
    }
    {
        auto install = FileLock::try_acquire(layout.lock_file(), true);
        expect_throws([&] { remove_store(layout); }, "install", "an uninstall refuses during an install");
    }
    expect(hold_env("SGLang", running) != nullptr, "a server can hold an installed environment");
    fs::remove(running / kReadyMarker);
    expect_throws([&] { hold_env("SGLang", running); }, "is being replaced",
                  "a server cannot start from an environment that is being removed");
    remove_store(layout);
    expect(!fs::exists(layout.root), "an uninstall removes every environment once released");

    fs::create_directories(layout.root);
    write_text(layout.active_file(), "{}");
    remove_store(layout);
    expect(!fs::exists(layout.root), "an uninstall finishes after an earlier one removed the environments");
}

void test_file_locks() {
    TempDir dir;
    const fs::path file = dir.path / "plain.lock";
    {
        auto held = FileLock::try_acquire(file, true);
        expect(held != nullptr, "a free lock is taken");
        expect(FileLock::try_acquire(file, false) == nullptr, "a held lock reads as contended");
    }
    expect(FileLock::try_acquire(file, false) != nullptr, "a released lock is free again");

    // A directory in place of the lock file is permanent: nothing may wait on it.
    const fs::path broken = dir.path / "broken.lock";
    fs::create_directories(broken);
    expect_throws([&] { FileLock::try_acquire(broken, true); },
                  "Cannot open lock file " + lemon::utils::path_to_utf8(broken),
                  "an unopenable lock file is an error, not contention");

    const Layout layout{dir.path / "store"};
    fs::create_directories(layout.lock_file());
    expect_throws([&] { install_env(layout, "sglang-1.0.0-gfx1151-aaa", false, InstallSteps{}); },
                  "Cannot open lock file", "an install does not report a broken lock as a running install");

    const SharedTools tools{dir.path / "tools"};
    fs::create_directories(tools.lock_file());
    InstallProgress progress(nullptr, 4, 0);
    expect_throws([&] { ensure_uv(tools, UvPin{"0.0.1", "", "", 1}, progress, 1, "test"); },
                  "Cannot open lock file", "the shared uv install fails instead of waiting on a broken lock");
}

// ---------------------------------------------------------------------------
// Device selection

BackendUtils::RocmGpu gpu(int index, const std::string& family, const std::string& uuid = "") {
    BackendUtils::RocmGpu g;
    g.hip_index = index;
    g.family = family;
    g.uuid = uuid;
    g.pci_bus_id = "0000:0" + std::to_string(index + 3) + ":00.0";
    return g;
}

void test_device_selection() {
    const std::vector<BackendUtils::RocmGpu> halo_and_dgpu = {gpu(0, "gfx1100", "GPU-aaaa"),
                                              gpu(1, "gfx1151", "GPU-bbbb")};
    auto choice = choose_device("", halo_and_dgpu, {});
    expect(choice.target == "gfx1151" && choice.selection == "rocm1",
           "auto picks the supported GPU");
    expect(has_env(choice.env, "ROCR_VISIBLE_DEVICES", "GPU-bbbb") &&
               has_env(choice.env, "HIP_VISIBLE_DEVICES", "0"),
           "the child sees only the chosen GPU");

    choice = choose_device("ROCm1", halo_and_dgpu, {});
    expect(choice.selection == "rocm1", "an explicit index selects that GPU");
    choice = choose_device("GPU-bbbb", halo_and_dgpu, {});
    expect(choice.selection == "rocm1", "a uuid selects that GPU");
    choice = choose_device("0000:04:00.0", halo_and_dgpu, {});
    expect(choice.selection == "rocm1", "a PCI address selects that GPU");

    expect_throws([&] { choose_device("ROCm0", halo_and_dgpu, {}); }, "gfx1100",
                  "an explicit unsupported GPU is refused");
    expect_throws([&] { choose_device("ROCm0,ROCm1", halo_and_dgpu, {}); }, "one GPU",
                  "several GPUs are refused");
    expect_throws([&] { choose_device("ROCm5", halo_and_dgpu, {}); }, "not available",
                  "a missing GPU is refused");
    expect_throws([&] { choose_device("", {gpu(0, "gfx1100")}, {}); }, "gfx1151",
                  "a host without a supported GPU is refused");
    expect_throws([&] { choose_device("", {}, {}); }, "gfx1151", "a host without AMD GPUs is refused");

    choice = choose_device("auto", halo_and_dgpu, {"HIP_VISIBLE_DEVICES"});
    expect(choice.env.empty() && choice.selection.empty() && choice.target == "gfx1151",
           "auto keeps visibility set for Lemonade");
    choice = choose_device("ROCm1", halo_and_dgpu, {"ROCR_VISIBLE_DEVICES"});
    expect(choice.selection == "rocm1" && has_env(choice.env, "ROCR_VISIBLE_DEVICES", "GPU-bbbb"),
           "an explicit GPU overrides inherited visibility");

    choice = choose_device("", {gpu(0, "gfx1151", "GPU-aaaa")}, {});
    expect(choice.env.empty() && choice.selection == "rocm0",
           "auto leaves the sole HIP device zero unmasked");
    choice = choose_device("ROCm0", {gpu(0, "gfx1151", "GPU-aaaa")}, {});
    expect(has_env(choice.env, "ROCR_VISIBLE_DEVICES", "GPU-aaaa"),
           "explicit selection still uses the UUID");
    choice = choose_device("", {gpu(-1, "gfx1151")}, {});
    expect(has_env(choice.env, "HIP_VISIBLE_DEVICES", "0"),
           "a sole GPU without a HIP index is device 0");
}

// ---------------------------------------------------------------------------
// Arguments and child environment

// Excerpt of Qwen4-35B-A3B's config.json.
const std::string kQwen4Config = [] {
    json layers = json::array();
    for (int i = 0; i < 40; ++i) layers.push_back(i % 4 == 3 ? "full_attention" : "linear_attention");
    return json{{"text_config",
                 {{"layer_types", layers}, {"max_position_embeddings", 1048576},
                  {"num_attention_heads", 16}, {"num_key_value_heads", 2}, {"head_dim", 256},
                  {"mtp_num_hidden_layers", 1}, {"linear_num_value_heads", 32},
                  {"linear_value_head_dim", 128}, {"linear_key_head_dim", 128}}}}
        .dump();
}();

void test_launch_plan() {
    const std::vector<std::string> allowed = parse_user_args("--mem-fraction-static 0.8 --chunked-prefill-size 2048");
    expect(allowed.size() == 4, "ordinary SGLang flags pass through");

    for (const std::string& managed :
         {"--port 1", "--host=0.0.0.0", "--model-path /x", "--model /x", "--tp 2", "--tp-size=2",
          "--tensor-parallel-size 2", "--dp-size 2", "--base-gpu-id 1", "--trust-remote-code",
          "--config cfg.yaml", "--api-key k", "--served-model-name y", "--context-length 9",
          "--tokenizer-path /t", "--nnodes 2", "--dist-init-addr h:1", "--device cpu",
          "--hos 0.0.0.0"}) {
        expect_throws([&] { parse_user_args(managed); }, "Lemonade manages",
                      "sglang_args cannot set " + managed);
    }
    expect(parse_user_args("--speculative-algorithm NEXTN --speculative-num-steps 2 "
                           "--speculative-eagle-topk 1 --speculative-num-draft-tokens 3")
                   .size() == 8,
           "speculative decoding flags pass through");
    expect_throws([&] { parse_user_args("--disaggregation-mode prefill"); }, "Disaggregated",
                  "disaggregated serving is refused");
    expect_throws([&] { parse_user_args("--remote-instance-weight-loader-seed-instance-ip=h"); },
                  "local snapshot", "remote weight loading is refused");
    expect(parse_user_args("--disable-radix-cache --skip-server-warmup").size() == 2,
           "flags that share a first letter with a refused family pass through");

    LaunchInputs inputs;
    inputs.env_dir = "/envs/sglang-1.0.0-gfx1151-abc-1f";
    inputs.model_path = "/hf/models--Qwen--Qwen3-0.6B/snapshots/rev";
    inputs.served_model_name = "user.Qwen3-0.6B-SGLang";
    inputs.port = 8123;
    inputs.ctx_size = 4096;
    inputs.target = "gfx1151";
    inputs.user_args = "--mem-fraction-static 0.8";
    const EnvVars device = {{"ROCR_VISIBLE_DEVICES", "GPU-bbbb"}, {"HIP_VISIBLE_DEVICES", "0"}};
    const LaunchPlan plan = build_launch_plan(inputs, device);
    expect(plan.program == "/envs/sglang-1.0.0-gfx1151-abc-1f/venv/bin/python",
           "the environment's own interpreter runs the server");
    const std::vector<std::string> argv = {
        "-I", "-u", "-m", "sglang.launch_server",
        "--model-path", "/hf/models--Qwen--Qwen3-0.6B/snapshots/rev",
        "--served-model-name", "user.Qwen3-0.6B-SGLang",
        "--host", "127.0.0.1", "--port", "8123", "--tp-size", "1", "--base-gpu-id", "0",
        "--context-length", "4096", "--attention-backend", "triton",
        "--disable-multimodal", "--max-total-tokens", "16384", "--mem-fraction-static", "0.8"};
    expect(plan.args == argv, "the launch argv is exact");
    expect(has_env(plan.env, "SGLANG_USE_AITER", "0") &&
               has_env(plan.env, "SGLANG_ENABLE_HEALTH_ENDPOINT_GENERATION", "0") &&
               has_env(plan.env, "HF_HUB_OFFLINE", "1") && has_env(plan.env, "PYTHONNOUSERSITE", "1") &&
               has_env(plan.env, "ROCR_VISIBLE_DEVICES", "GPU-bbbb"),
           "the child environment disables AITER, health generation and Hub access");
    expect(plan.working_dir == inputs.env_dir, "the server runs from its environment");
    std::string child_path;
    for (const auto& [k, v] : plan.env) {
        if (k == "PATH") child_path = v;
    }
    expect(child_path.rfind("/envs/sglang-1.0.0-gfx1151-abc-1f/venv/bin", 0) == 0,
           "the environment's own ROCm tools come first on PATH");
    expect(has_env(plan.env, "LD_LIBRARY_PATH", "") && has_env(plan.env, "GPU_ARCHS", "gfx1151") &&
               !has_env_name(plan.env, "ROCM_PATH"),
           "an inherited library path is cleared and aiter targets gfx1151");

    TempDir envs;
    const fs::path core = envs.path / "venv/lib/python3.12/site-packages/_rocm_sdk_core";
    fs::create_directories(core / "bin");
    const EnvVars pinned = runtime_env("gfx1151", envs.path, {});
    expect(has_env(pinned, "ROCM_PATH", core.string()) && has_env(pinned, "ROCM_HOME", core.string()),
           "ROCM_PATH and ROCM_HOME name the environment's own SDK");
    const fs::path bits = core.parent_path() / "_rocm_sdk_device_gfx1151/amdgcn/bitcode";
    write_text(bits / "ocml.bc", "");
    write_text(bits / "ockl.bc", "");
    expect(!has_env_name(runtime_env("gfx1151", envs.path, {}), "HIP_DEVICE_LIB_PATH"),
           "no incomplete bitcode directory");
    write_text(bits / "oclc_isa_version_1151.bc", "");
    expect(has_env(runtime_env("gfx1151", envs.path, {}), "HIP_DEVICE_LIB_PATH", bits.string()),
           "use device bitcode from the matching wheel");
    auto plain = inputs;
    plain.user_args = "";
    const auto defaults = build_launch_plan(plain, {}).args;
    const auto fraction = std::find(defaults.begin(), defaults.end(), "--mem-fraction-static");
    expect(fraction != defaults.end() && fraction + 1 != defaults.end() && *(fraction + 1) == "0.70",
           "gfx1151 gets a static memory fraction that leaves room in shared memory");
    plain.user_args = "--mem-fraction-static=0.62";
    const auto user_fraction = build_launch_plan(plain, {}).args;
    expect(std::count(user_fraction.begin(), user_fraction.end(), "--mem-fraction-static") == 0 &&
               user_fraction.back() == "--mem-fraction-static=0.62",
           "a user memory fraction replaces the default in either form");

    inputs.user_args = "--attention-backend torch_native";
    inputs.ctx_size = 0;
    const LaunchPlan overridden = build_launch_plan(inputs, {});
    expect(std::count(overridden.args.begin(), overridden.args.end(), "--attention-backend") == 1 &&
               overridden.args.back() == "torch_native",
           "a user attention backend replaces the default");
    expect(std::find(overridden.args.begin(), overridden.args.end(), "--context-length") ==
               overridden.args.end(),
           "an unset context leaves SGLang's model default");

    inputs.user_args = "--disable-multimodal";
    const auto text_plan = build_launch_plan(inputs, {});
    expect(std::count(text_plan.args.begin(), text_plan.args.end(), "--disable-multimodal") == 1,
           "text-only flag is passed once");
    inputs.user_args = "--enable-multimodal";
    const auto mm_plan = build_launch_plan(inputs, {});
    expect(std::find(mm_plan.args.begin(), mm_plan.args.end(), "--disable-multimodal") ==
               mm_plan.args.end(),
           "explicit multimodal mode overrides the text default");

    inputs.target = "gfx942";
    expect(!has_env_name(build_launch_plan(inputs, {}).env, "SGLANG_USE_AITER"),
           "AITER is only disabled where the target needs it");

    TempDir hybrid;
    write_text(hybrid.path / "config.json",
               R"({"text_config": {"layer_types": ["linear_attention", "full_attention"]}})");
    TempDir dense;
    write_text(dense.path / "config.json", R"({"layer_types": ["full_attention"]})");
    TempDir broken;
    write_text(broken.path / "config.json", "{");
    expect(has_linear_attention(hybrid.path), "linear attention layers in text_config are found");
    expect(!has_linear_attention(dense.path) && !has_linear_attention(broken.path) &&
               !has_linear_attention(dense.path / "missing"),
           "full attention, a broken config and no config are not linear attention");

    const auto has_run = [](const std::vector<std::string>& args,
                            const std::vector<std::string>& run) {
        return std::search(args.begin(), args.end(), run.begin(), run.end()) != args.end();
    };
    const auto count = [](const std::vector<std::string>& args, const std::string& arg) {
        return std::count(args.begin(), args.end(), arg);
    };
    const std::vector<std::string> mtp_defaults = {
        "--speculative-algorithm", "NEXTN", "--speculative-num-steps", "2",
        "--speculative-eagle-topk", "1", "--speculative-num-draft-tokens", "3"};
    auto mtp = inputs;
    mtp.target = "gfx1151";
    mtp.user_args = "--max-running-requests 4";
    mtp.model_path = hybrid.path.string();
    mtp.mtp = true;
    auto args = build_launch_plan(mtp, {}).args;
    auto expected = mtp_defaults;
    expected.insert(expected.end(),
                    {"--enable-linear-replayssm-spec", "--max-running-requests", "4"});
    expect(has_run(args, expected), "an mtp model drafts with NEXTN and verifies with ReplaySSM");

    mtp.model_path = dense.path.string();
    args = build_launch_plan(mtp, {}).args;
    expect(has_run(args, mtp_defaults) && count(args, "--enable-linear-replayssm-spec") == 0,
           "ReplaySSM is only added for linear attention");

    mtp.mtp = false;
    mtp.model_path = hybrid.path.string();
    args = build_launch_plan(mtp, {}).args;
    expect(count(args, "--speculative-algorithm") == 0 &&
               count(args, "--enable-linear-replayssm-spec") == 0,
           "a model without MTP launches without speculative decoding");

    mtp.mtp = true;
    mtp.user_args = "--speculative-algorithm=EAGLE3 --speculative-draft-model-path /draft";
    args = build_launch_plan(mtp, {}).args;
    expect(count(args, "NEXTN") == 0 && count(args, "--speculative-num-steps") == 0 &&
               count(args, "--enable-linear-replayssm-spec") == 0,
           "a user's own algorithm replaces every MTP default");

    mtp.user_args = "--speculative-num-steps=3";
    args = build_launch_plan(mtp, {}).args;
    expect(has_run(args, {"--speculative-algorithm", "NEXTN"}) &&
               count(args, "--speculative-num-steps") == 0 &&
               has_run(args, {"--speculative-eagle-topk", "1"}) &&
               count(args, "--enable-linear-replayssm-spec") == 1 &&
               args.back() == "--speculative-num-steps=3",
           "a user's speculative setting replaces only its own default");

    mtp.user_args = "--speculative-eagle-topk 4";
    args = build_launch_plan(mtp, {}).args;
    expect(has_run(args, {"--speculative-algorithm", "NEXTN"}) &&
               count(args, "--enable-linear-replayssm-spec") == 0,
           "a draft tree gets no ReplaySSM, which verifies only a linear chain");

    mtp.user_args = "--enable-linear-replayssm-spec";
    args = build_launch_plan(mtp, {}).args;
    expect(count(args, "--enable-linear-replayssm-spec") == 1, "a user's ReplaySSM flag is passed once");

    mtp.user_args = "--speculative-algo EAGLE3 --speculative-draft-model-path /draft";
    args = build_launch_plan(mtp, {}).args;
    expect(count(args, "NEXTN") == 0 && count(args, "--speculative-num-steps") == 0 &&
               count(args, "--enable-linear-replayssm-spec") == 0,
           "an abbreviated algorithm flag replaces every MTP default, as SGLang reads it");

    mtp.user_args = "--speculative-eagle-topk 1 --speculative-eagle-topk=4";
    args = build_launch_plan(mtp, {}).args;
    expect(count(args, "--enable-linear-replayssm-spec") == 0,
           "the last of repeated top-k values decides ReplaySSM, as SGLang reads it");
    mtp.user_args = "--speculative-eagle-topk 4 --speculative-eagle-top 1";
    args = build_launch_plan(mtp, {}).args;
    expect(count(args, "--enable-linear-replayssm-spec") == 1 &&
               count(args, "--speculative-eagle-topk") == 1,
           "a last top-k of 1, abbreviated, keeps ReplaySSM and replaces the default");

    TempDir qwen4;
    write_text(qwen4.path / "tokenizer_config.json", R"({"tokenizer_class": "Qwen4Tokenizer"})");
    const fs::path compat = qwen4.path / "tokenizer-compat/chat_template.jinja";
    write_text(compat, "{{ messages }}");
    auto templated = inputs;
    templated.user_args = "";
    templated.model_path = qwen4.path.string();
    args = build_launch_plan(templated, {}).args;
    expect(has_run(args, {"--chat-template", compat.string(), "--reasoning-parser", "auto",
                          "--tool-call-parser", "auto"}),
           "a checkpoint without a template of its own chats with its tokenizer-compat template "
           "and the parsers SGLang reads from it");
    templated.user_args = "--reasoning-parser qwen3";
    args = build_launch_plan(templated, {}).args;
    expect(count(args, "--reasoning-parser") == 1 && has_run(args, {"--tool-call-parser", "auto"}),
           "a user parser replaces only its own default");
    templated.user_args = "--chat-template chatml";
    args = build_launch_plan(templated, {}).args;
    expect(count(args, "--chat-template") == 1 && args.back() == "chatml" &&
               count(args, "--reasoning-parser") == 0 && count(args, "--tool-call-parser") == 0 &&
               !build_launch_plan(templated, {}).keep_special_tokens,
           "a user chat template replaces the checkpoint's compat template and its parsers");
    templated.user_args = "";
    expect(build_launch_plan(templated, {}).keep_special_tokens,
           "the compat template's answers keep their reasoning markers");
    templated.user_args = "--chat-template=chatml";
    args = build_launch_plan(templated, {}).args;
    expect(count(args, "--chat-template") == 0 && args.back() == "--chat-template=chatml",
           "a user chat template in = form replaces it too");

    write_text(qwen4.path / "tokenizer_config.json", R"({"chat_template": "{{ messages }}"})");
    expect(!fallback_chat_template(qwen4.path), "a template in tokenizer_config.json is used as is");
    for (const char* unset : {R"({"chat_template": null})", R"({"chat_template": ""})"}) {
        write_text(qwen4.path / "tokenizer_config.json", unset);
        expect(fallback_chat_template(qwen4.path).has_value(),
               "a null or empty template in tokenizer_config.json is none");
    }
    write_text(qwen4.path / "tokenizer_config.json", "{}");
    write_text(qwen4.path / "chat_template.jinja", "{{ messages }}");
    expect(!fallback_chat_template(qwen4.path), "a chat_template.jinja beside the weights is used as is");
    expect(!fallback_chat_template(dense.path) && !fallback_chat_template(dense.path / "missing"),
           "a checkpoint without a compat template gets none");

    TempDir windowed;
    const auto window_of = [&](const std::string& config) {
        write_text(windowed.path / "config.json", config);
        return context_window(windowed.path);
    };
    expect(window_of(R"({"max_position_embeddings": 4096,
                         "text_config": {"max_position_embeddings": 1048576}})") == 1048576,
           "the text model's window is the context window");
    expect(window_of(R"({"seq_length": 8192, "max_position_embeddings": 32768})") == 8192,
           "the first context key SGLang reads wins");
    expect(window_of(R"({"max_position_embeddings": 32768,
                         "rope_scaling": {"rope_type": "yarn", "factor": 4.0}})") == 131072,
           "a RoPE factor stretches the window");
    expect(window_of(R"({"max_position_embeddings": 131072,
                         "rope_scaling": {"factor": 4.0, "original_max_position_embeddings": 32768}})") ==
               131072,
           "a window the config states already stretched is kept");
    expect(window_of(R"({"max_position_embeddings": 131072,
                         "rope_scaling": {"rope_type": "llama3", "factor": 8.0}})") == 131072,
           "a llama3 RoPE factor does not stretch the window");
    expect(context_window(dense.path) == 0 && context_window(broken.path) == 0 &&
               context_window(dense.path / "missing") == 0,
           "a config without a window, a broken config and no config give none");

    TempDir million;
    write_text(million.path / "config.json", kQwen4Config);
    auto sized = inputs;
    sized.user_args = "--max-running-requests 4";
    sized.model_path = million.path.string();
    const auto pool_of = [&](int64_t ctx_size, bool automatic) {
        sized.ctx_size = ctx_size;
        sized.ctx_size_auto = automatic;
        return build_launch_plan(sized, {}).args;
    };
    args = pool_of(4096, false);
    expect(has_run(args, {"--context-length", "4096"}) &&
               has_run(args, {"--max-total-tokens", "16384", "--max-mamba-cache-size", "64"}),
           "a short context gets a KV cache for its four requests, not the memory fraction");
    expect(has_run(pool_of(524288, false), {"--max-total-tokens", "1048576"}) &&
               has_run(pool_of(1048576, false), {"--max-total-tokens", "1048576"}),
           "a long fixed context takes no more than an automatic one, one whole window");
    args = pool_of(1048576, true);
    expect(count(args, "--context-length") == 0 && has_run(args, {"--max-total-tokens", "1048576"}),
           "an automatic context sizes the KV cache for one request over the whole window");
    expect(has_run(pool_of(300000, true), {"--max-total-tokens", "300000"}),
           "an automatic context that memory limits is what the KV cache holds");
    expect(has_run(pool_of(-1, true), {"--max-total-tokens", "1048576"}),
           "an unresolved context is limited to the window");
    sized.user_args = "--max-total-tokens 147456 --max-mamba-cache-size=32";
    args = pool_of(4096, false);
    expect(count(args, "--max-total-tokens") == 1 && count(args, "--max-mamba-cache-size") == 0,
           "the user's own cache sizes replace both limits");
    sized.user_args = "--mamba-full-memory-ratio 0.2";
    expect(count(pool_of(4096, false), "--max-mamba-cache-size") == 0,
           "the user's own state share replaces the state limit");
    sized.user_args = "--max-running-requests 32";
    args = pool_of(4096, false);
    expect(has_run(args, {"--max-total-tokens", "131072", "--max-mamba-cache-size", "160"}),
           "more running requests get a larger KV cache and enough states");
    sized.user_args = "";
    sized.model_path = dense.path.string();
    args = pool_of(4096, false);
    expect(has_run(args, {"--max-total-tokens", "16384"}) &&
               count(args, "--max-mamba-cache-size") == 0,
           "a model without linear attention has no states to limit");

    AutoContextInputs memory;
    memory.model_dir = million.path;
    memory.mtp = true;
    memory.weights_gib = 40.2;
    memory.gpu_free_gib = 93.0;
    memory.ram_free_gib = 112.0;
    expect(auto_context_size(memory) == 1048576, "with memory to spare, auto is the whole window");
    memory.gpu_free_gib = 62.0;
    const int64_t limited = auto_context_size(memory);
    expect(limited > 400000 && limited < 480000,
           "a smaller GPU share of the memory shortens the context to what fits");
    const auto limited_with = [&](const std::string& args) {
        AutoContextInputs typed = memory;
        typed.user_args = args;
        return static_cast<double>(auto_context_size(typed)) / static_cast<double>(limited);
    };
    expect(std::abs(limited_with("--kv-cache-dtype fp8_e4m3") - 2.0) < 0.01 &&
               std::abs(limited_with("--dtype float32") - 0.5) < 0.01,
           "the KV cache's dtype sets how many tokens fit");
    expect(limited_with("--dtype float32 --kv-cache-dtype bf16") == 1.0,
           "an explicit KV cache dtype wins over the model's");
    memory.gpu_free_gib = 93.0;
    memory.ram_free_gib = 82.0;
    const int64_t busy = auto_context_size(memory);
    expect(busy > 400000 && busy < 500000, "RAM that other programs use shortens it as well");
    memory.user_args = "--mem-fraction-static 0.9";
    expect(auto_context_size(memory) == 1048576, "a larger memory fraction gives it back");
    memory.user_args = "--max-total-tokens 147456";
    expect(auto_context_size(memory) == 147456, "a KV cache the user sized bounds the context");
    for (const auto& [count, tokens] : std::vector<std::pair<std::string, int64_t>>{
             {"+8192", 8192}, {"64k", 64000}, {"25.6k", 25600}, {"128Ki", 131072}}) {
        memory.user_args = "--max-total-tokens " + count;
        expect(auto_context_size(memory) == tokens, "a count is read as SGLang reads it: " + count);
    }
    memory.user_args = "--max-total-tokens 64q";
    expect(auto_context_size(memory) == 1048576, "a count SGLang refuses bounds nothing");
    memory.user_args = "";
    memory.gpu_free_gib = memory.ram_free_gib = 30.0;
    expect(auto_context_size(memory) == 4096, "without room, auto asks for the least");
    memory.gpu_free_gib = 0.0;
    expect(auto_context_size(memory) == 1048576, "with unknown memory, SGLang decides");
    memory.model_dir = dense.path;
    expect(auto_context_size(memory) == 0, "a checkpoint without a window has no answer");
}

// ---------------------------------------------------------------------------
// Registration

void test_registration() {
    const auto* descriptor = descriptor_for("sglang");
    expect(descriptor != nullptr, "sglang is registered");
    if (descriptor == nullptr) return;
    expect(descriptor->support.size() == 1, "sglang has one backend");
    const auto& row = descriptor->support.front();
    expect(row.backend == "rocm" && row.tier == lemon::BackendTier::Experimental &&
               row.format == lemon::BackendFormat::Python,
           "sglang:rocm is an experimental Python backend");
    expect(row.supported_os.size() == 1 && row.supported_os.count("linux") == 1,
           "sglang:rocm is Linux only");
    const auto devices = row.devices.find("amd_gpu");
    expect(devices != row.devices.end() && devices->second.size() == 1 &&
               devices->second.count("gfx1151") == 1,
           "sglang:rocm targets gfx1151 only");

    const auto* spec = try_get_spec_for_recipe("sglang");
    expect(spec && spec->custom_install_fn != nullptr && spec->custom_uninstall_fn != nullptr &&
               spec->binary == python_env::Layout{}.active_file().filename().string(),
           "sglang installs and uninstalls through its own locked environment");
    for (const char* other : {"vllm", "llamacpp"}) {
        const auto* other_spec = try_get_spec_for_recipe(other);
        expect(other_spec && other_spec->custom_install_fn == nullptr &&
                   other_spec->custom_uninstall_fn == nullptr,
               std::string(other) + " keeps the archive installer");
    }

    TempDir dir;
    write_text(dir.path / "local.json", valid_profile().dump());
    setenv("LEMONADE_SGLANG_ROCM_PROFILE", (dir.path / "local.json").c_str(), 1);
    expect(!ops_for("sglang")->classify_unavailable("rocm", "", "install"),
           "a valid developer profile makes sglang:rocm installable");
    const std::string pin = BackendUtils::get_backend_version("sglang", "rocm");
    const auto expected = ops_for("sglang")->expected_install_version("rocm");
    expect(expected && *expected == installed_id(pin, parse_profile(valid_profile(), true)),
           "an install is current only as the environment of exactly this profile");
    expect(!ops_for("vllm")->expected_install_version("rocm"), "other backends keep matching by pin");
    setenv("LEMONADE_SGLANG_ROCM_PROFILE", (dir.path / "absent.json").c_str(), 1);
    const auto state = ops_for("sglang")->classify_unavailable("rocm", "", "install");
    expect(state && state->state == "action_required" &&
               state->message.find("readable JSON") != std::string::npos &&
               state->action == "https://lemonade-server.ai/docs/guide/configuration/sglang/",
           "an unusable profile keeps sglang:rocm listed as action required, with a reason and a guide");
    unsetenv("LEMONADE_SGLANG_ROCM_PROFILE");

    const json shipped = lemon::utils::JsonUtils::load_from_file(
        lemon::utils::get_resource_path("resources/sglang_rocm_profiles.json"));
    TempDir cache;
    const std::string previous_cache = lemon::utils::get_cache_dir();
    lemon::utils::set_cache_dir(cache.path.string());
    const json dropped = wheel_dir_profile();
    write_text(cache.path / "sglang-local" / kLocalProfileFile, dropped.dump());
    write_wheels(cache.path / "sglang-local", dropped);
    expect(!ops_for("sglang")->classify_unavailable("rocm", "", "install"),
           "a wheel directory in the cache's sglang-local folder makes sglang:rocm installable");

    const Layout installed{BackendUtils::get_install_directory("sglang", "rocm")};
    expect(!ops_for("sglang")->check_install("rocm", false).installed, "nothing is installed yet");
    FakeInstall fake;
    const std::string dropped_id = installed_id(pin, parse_profile(dropped, true));
    install_env(installed, dropped_id, false, fake.steps());
    expect(ops_for("sglang")->check_install("rocm", false).installed,
           "the environment of the configured profile is installed");
    write_text(installed.version_file(), "stale");
    expect(ops_for("sglang")->resolve_version("rocm", "stale") == dropped_id,
           "the active environment, not version.txt, names the installed version");
    setenv("LEMONADE_SGLANG_ROCM_PROFILE", (cache.path / "absent.json").c_str(), 1);
    const auto broken = ops_for("sglang")->check_install("rocm", false);
    expect(!broken.installed && broken.error.find("readable JSON") != std::string::npos,
           "a broken configured profile shows the environment as unusable, with the reason");
    unsetenv("LEMONADE_SGLANG_ROCM_PROFILE");
    fs::remove_all(cache.path / "sglang-local");
    if (shipped["targets"]["gfx1151"]["profile"].is_null()) {
        expect(ops_for("sglang")->check_install("rocm", false).installed,
               "while nothing is published, the installed environment stays usable");
    }
    lemon::utils::set_cache_dir(previous_cache);

    const auto builtin = ops_for("sglang")->classify_unavailable("rocm", "", "install");
    if (shipped["targets"]["gfx1151"]["profile"].is_null()) {
        expect(builtin && builtin->state == "action_required" &&
                   builtin->message.find("Missing: ") != std::string::npos,
               "without a published build, sglang:rocm says what is missing");
    } else {
        expect(!builtin, "the pinned published build makes sglang:rocm installable");
    }

    TempDir snapshot;
    write_text(snapshot.path / "config.json", R"({"text_config": {"max_position_embeddings": 1048576}})");
    lemon::ModelInfo info;
    info.recipe = "sglang";
    info.type = lemon::ModelType::LLM;
    info.resolved_paths["main"] = snapshot.path.string();
    ops_for("sglang")->populate_metadata(info, {});
    expect(info.max_context_window == 1048576, "the model's window comes from its config.json");
    expect(lemon::resolve_auto_ctx_size(lemon::RecipeOptions("sglang", {{"ctx_size", -1}}), info) ==
               1048576,
           "an automatic context is the whole window when nothing says it does not fit");

    expect_throws([] { SGLangServer::install("cuda", false, nullptr); }, "not supported",
                  "only the rocm backend installs");
    expect_throws([] { SGLangServer::get_install_params("cuda", "sglang-1.0.0"); }, "not supported",
                  "only the rocm backend has install params");
}

// ---------------------------------------------------------------------------
// Fake child: launch, proxy, cancellation and unload

const char* kFakeServer = R"PY(
import json, os, signal, subprocess, sys, time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

args = sys.argv[1:]
def flag(name):
    return args[args.index(name) + 1]
state = os.environ["FAKE_SGLANG_STATE"]
mode = os.environ.get("FAKE_SGLANG_MODE", "ok")
port = int(flag("--port"))
name = flag("--served-model-name")
keys = ["SGLANG_USE_AITER", "SGLANG_ENABLE_HEALTH_ENDPOINT_GENERATION", "HF_HUB_OFFLINE",
        "PYTHONNOUSERSITE", "ROCR_VISIBLE_DEVICES", "HIP_VISIBLE_DEVICES"]
with open(os.path.join(state, "launch.json"), "w") as f:
    json.dump({"pid": os.getpid(), "argv": args, "env": {k: os.environ.get(k) for k in keys}}, f)
if mode == "exit":
    sys.exit(3)
child = subprocess.Popen([sys.executable, "-c",
    "import signal, time; signal.signal(signal.SIGTERM, signal.SIG_IGN); time.sleep(600)"])
with open(os.path.join(state, "grandchild.pid"), "w") as f:
    f.write(str(child.pid))
polls = {"n": 0}

class Handler(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"
    def log_message(self, *a):
        pass
    def send_json(self, code, body):
        data = json.dumps(body).encode()
        self.send_response(code)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(data)))
        self.end_headers()
        self.wfile.write(data)
    def do_GET(self):
        if self.path == "/health":
            polls["n"] += 1
            ready = mode != "never_ready" and polls["n"] >= 3
            self.send_json(200 if ready else 503, {})
        elif self.path == "/v1/models":
            self.send_json(200, {"object": "list", "data": [
                {"id": name, "object": "model", "max_model_len": 4096}]})
        elif self.path == "/get_server_info":
            self.send_json(503 if mode == "no_limits" else 200,
                           {"context_length": 4096, "max_req_len": 3000})
        else:
            self.send_json(404, {})
    def do_POST(self):
        body = json.loads(self.rfile.read(int(self.headers.get("Content-Length", 0))) or b"{}")
        with open(os.path.join(state, "requests.jsonl"), "a") as f:
            f.write(json.dumps({"path": self.path, "body": body}) + "\n")
        if body.get("model") != name:
            return self.send_json(404, {"error": {"message": "model not found"}})
        if not body.get("stream"):
            return self.send_json(200, {"id": "c1", "object": "chat.completion", "model": name,
                "choices": [{"index": 0, "message": {"role": "assistant", "content": "hello"},
                             "finish_reason": "stop"}],
                "usage": {"prompt_tokens": 3, "completion_tokens": 1, "total_tokens": 4}})
        self.send_response(200)
        self.send_header("Content-Type", "text/event-stream")
        self.send_header("Connection", "close")
        self.end_headers()
        count = 200 if mode == "long_stream" else 2
        try:
            for i in range(count):
                chunk = {"id": "c1", "object": "chat.completion.chunk", "model": name,
                         "choices": [{"index": 0, "delta": {"content": "tok%d " % i}}]}
                self.wfile.write(("data: " + json.dumps(chunk) + "\n\n").encode())
                self.wfile.flush()
                time.sleep(0.05)
            usage = {"id": "c1", "object": "chat.completion.chunk", "model": name, "choices": [],
                     "usage": {"prompt_tokens": 3, "completion_tokens": count, "total_tokens": 3 + count}}
            self.wfile.write(("data: " + json.dumps(usage) + "\n\ndata: [DONE]\n\n").encode())
            self.wfile.flush()
        except (BrokenPipeError, ConnectionResetError):
            with open(os.path.join(state, "disconnected"), "w") as f:
                f.write("1")
        self.close_connection = True

ThreadingHTTPServer(("127.0.0.1", port), Handler).serve_forever()
)PY";

bool process_alive(int pid) {
    if (pid <= 0 || ::kill(pid, 0) != 0) return false;
    const std::string stat = read_text("/proc/" + std::to_string(pid) + "/stat");
    const size_t end = stat.rfind(')');
    return end != std::string::npos && end + 2 < stat.size() && stat[end + 2] != 'Z';
}

bool wait_until(const std::function<bool()>& condition, std::chrono::milliseconds timeout) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
        if (condition()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    return condition();
}

int free_port() {
    return lemon::utils::ProcessManager::find_free_port(20000 + (getpid() % 20000));
}

struct FakeEnv {
    TempDir dir;
    fs::path env_dir;
    fs::path state;

    explicit FakeEnv(const std::string& python) {
        env_dir = dir.path / "envs" / "sglang-1.0.0-gfx1151-fake";
        state = dir.path / "state";
        fs::create_directories(state);
        write_text(dir.path / "fake_sglang.py", kFakeServer);
        const fs::path interpreter = env_python(env_dir);
        write_text(interpreter, "#!/bin/sh\nexec '" + python + "' '" +
                                    (dir.path / "fake_sglang.py").string() + "' \"$@\"\n");
        fs::permissions(interpreter, fs::perms::owner_all);
        write_text(env_dir / kReadyMarker, "{}");
    }

    LaunchPlan plan(int port, const std::string& mode) const {
        LaunchInputs inputs;
        inputs.env_dir = env_dir;
        inputs.model_path = (dir.path / "snapshot").string();
        inputs.served_model_name = "user.Fake-SGLang";
        inputs.port = port;
        inputs.ctx_size = 4096;
        inputs.target = "gfx1151";
        LaunchPlan plan = build_launch_plan(inputs, {{"HIP_VISIBLE_DEVICES", "0"}});
        plan.env.emplace_back("FAKE_SGLANG_STATE", state.string());
        plan.env.emplace_back("FAKE_SGLANG_MODE", mode);
        return plan;
    }

    json launch_record() const { return json::parse(read_text(state / "launch.json")); }
    int grandchild() const {
        const std::string text = read_text(state / "grandchild.pid");
        return text.empty() ? 0 : std::stoi(text);
    }
    std::vector<json> requests() const {
        std::vector<json> out;
        std::istringstream lines(read_text(state / "requests.jsonl"));
        std::string line;
        while (std::getline(lines, line)) {
            if (!line.empty()) out.push_back(json::parse(line));
        }
        return out;
    }
};

struct CollectingSink {
    std::string data;
    std::atomic<int> writes{0};
    int fail_after = -1;
    httplib::DataSink sink;

    CollectingSink() {
        sink.write = [this](const char* bytes, size_t size) {
            if (fail_after >= 0 && writes.load() >= fail_after) return false;
            ++writes;
            data.append(bytes, size);
            return true;
        };
        sink.is_writable = [this] { return fail_after < 0 || writes.load() < fail_after; };
        sink.done = [] {};
        sink.done_with_trailer = [](const httplib::Headers&) {};
    }
};

// The router unloads every other model and retries a load that fails with any
// other type, which cannot help when the host, install or snapshot is the problem.
template <typename Fn>
void expect_no_eviction(Fn fn, const std::string& label) {
    try {
        fn();
        expect(false, label + " (no exception)");
    } catch (const lemon::ConfigurationException&) {
        expect(true, label);
    } catch (const std::invalid_argument&) {
        expect(true, label);
    } catch (const std::exception& e) {
        std::cout << "  got " << typeid(e).name() << ": " << e.what() << std::endl;
        expect(false, label);
    }
}

void test_load_failures() {
    TempDir cache;
    const std::string previous_cache = lemon::utils::get_cache_dir();
    lemon::utils::set_cache_dir(cache.path.string());
    setenv("LEMONADE_SGLANG_ROCM_PROFILE", (cache.path / "absent.json").c_str(), 1);
    {
        lemon::BackendManager backends;
        SGLangServer server("error", nullptr, &backends);
        const lemon::ModelInfo info;
        const lemon::RecipeOptions unknown_gpu("sglang", {{"sglang_device", "ROCm99"}});
        expect_no_eviction([&] { server.load("user.X-SGLang", info, unknown_gpu); },
                           "an unknown GPU fails the load without unloading other models");
        const lemon::RecipeOptions defaults("sglang", json::object());
        expect_no_eviction([&] { server.load("user.X-SGLang", info, defaults); },
                           "a failed install fails the load without unloading other models");
    }
    unsetenv("LEMONADE_SGLANG_ROCM_PROFILE");
    lemon::utils::set_cache_dir(previous_cache);
}

// The router names a server before it loads, and SGLang serves that name.
class NamedSGLangServer : public SGLangServer {
public:
    NamedSGLangServer() : SGLangServer("error", nullptr, nullptr) {
        set_model_metadata("user.Fake-SGLang", "", lemon::ModelType::LLM, lemon::DEVICE_GPU,
                           lemon::RecipeOptions());
    }
};

std::optional<std::string> getenv_value(const char* name) {
    const char* value = std::getenv(name);
    return value ? std::optional<std::string>(value) : std::nullopt;
}

void test_fake_child(const std::string& python) {
    {
        FakeEnv env(python);
        NamedSGLangServer server;
        const int port = free_port();
        const auto parent_aiter = getenv_value("SGLANG_USE_AITER");
        server.set_ctx_size_auto(true);
        LaunchPlan plan = env.plan(port, "ok");
        plan.keep_special_tokens = true;
        server.launch(plan, port, 60);
        expect(server.get_backend_port() == port, "the server listens on its chosen port");
        expect(server.chat_context_capacity() == 3000,
               "a request is limited to what the KV pool holds when that is below the context length");
        expect(server.get_recipe_options().get_option("ctx_size") == 3000,
               "an automatic context reports what SGLang serves");

        const json record = env.launch_record();
        expect(record["argv"][0] == "-I" && record["argv"][3] == "sglang.launch_server",
               "the child is started with the managed argv");
        expect(record["env"]["SGLANG_USE_AITER"] == "0" &&
                   record["env"]["SGLANG_ENABLE_HEALTH_ENDPOINT_GENERATION"] == "0" &&
                   record["env"]["HIP_VISIBLE_DEVICES"] == "0",
               "the child receives the managed environment");
        expect(getenv_value("SGLANG_USE_AITER") == parent_aiter,
               "the managed environment is set for the child only");

        const json reply = server.chat_completion(
            {{"model", "Fake-SGLang"}, {"messages", json::array({{{"role", "user"}, {"content", "hi"}}})}});
        expect(reply.contains("choices") && reply["choices"][0]["message"]["content"] == "hello",
               "a non-streaming request is proxied");
        expect(env.requests().back()["body"]["model"] == "user.Fake-SGLang",
               "the request names the served model");
        expect(env.requests().back()["body"]["skip_special_tokens"] == false,
               "a chat request keeps the special tokens the reasoning parser needs");
        server.chat_completion({{"model", "Fake-SGLang"},
                                {"messages", json::array({{{"role", "user"}, {"content", "hi"}}})},
                                {"skip_special_tokens", true}});
        expect(env.requests().back()["body"]["skip_special_tokens"] == true,
               "a request's own skip_special_tokens is kept");
        expect(!env.requests().back()["body"].contains("separate_reasoning"),
               "a request that may reason leaves the split to SGLang");
        for (const std::string off : {R"({"reasoning_effort": "none"})",
                                      R"({"chat_template_kwargs": {"enable_thinking": false}})",
                                      R"({"chat_template_kwargs": {"reasoning_effort": "off"}})"}) {
            json request = {{"model", "Fake-SGLang"},
                            {"messages", json::array({{{"role", "user"}, {"content", "hi"}}})}};
            request.update(json::parse(off));
            server.chat_completion(request);
            const json sent = env.requests().back()["body"];
            expect(!sent.contains("reasoning_effort") && sent["separate_reasoning"] == false &&
                       sent["chat_template_kwargs"].dump() == R"({"enable_thinking":false})",
                   "thinking off reaches the template and keeps the answer in the content: " + off);
        }
        server.completion({{"model", "Fake-SGLang"}, {"prompt", "hi"}});
        expect(!env.requests().back()["body"].contains("skip_special_tokens"),
               "a raw completion keeps SGLang's default");

        CollectingSink stream;
        server.forward_streaming_request(
            "/v1/chat/completions",
            json{{"model", "Fake-SGLang"}, {"stream", true},
                 {"messages", json::array({{{"role", "user"}, {"content", "hi"}}})}}
                .dump(),
            stream.sink, true, 30);
        expect(stream.data.find("tok1") != std::string::npos &&
                   stream.data.find("[DONE]") != std::string::npos,
               "an SSE stream is proxied to the end");
        const json streamed = env.requests().back()["body"];
        expect(streamed["model"] == "user.Fake-SGLang" &&
                   streamed["stream_options"]["include_usage"] == true &&
                   streamed["skip_special_tokens"] == false,
               "a stream asks SGLang for usage and keeps special tokens");

        const int root = record["pid"].get<int>();
        const int grandchild = env.grandchild();
        expect(process_alive(root) && process_alive(grandchild), "the fake server tree is running");

        // Another install must not remove an environment this server runs from.
        const Layout layout{env.dir.path};
        remove_inactive_envs(layout);
        expect(fs::exists(env.env_dir), "a running server keeps its environment");

        server.unload();
        expect(!process_alive(root), "unload stops the server");
        expect(wait_until([&] { return !process_alive(grandchild); }, std::chrono::seconds(5)),
               "unload leaves no orphaned child");
        expect(server.get_backend_port() == 0 || !process_alive(root), "the server is gone after unload");
        remove_inactive_envs(layout);
        expect(!fs::exists(env.env_dir), "an unloaded environment can be removed");
    }

    {
        FakeEnv env(python);
        NamedSGLangServer server;
        const int port = free_port();
        server.launch(env.plan(port, "ok"), port, 60);
        const int root = env.launch_record()["pid"].get<int>();
        const int grandchild = env.grandchild();
        ::kill(root, SIGKILL);
        expect(wait_until([&] { return !process_alive(root); }, std::chrono::seconds(5)) &&
                   process_alive(grandchild),
               "a crashed launcher leaves its child running");
        server.unload();
        expect(wait_until([&] { return !process_alive(grandchild); }, std::chrono::seconds(5)),
               "unload kills what a crashed launcher left behind");
        const Layout layout{env.dir.path};
        remove_inactive_envs(layout);
        expect(!fs::exists(env.env_dir), "the environment is released after the cleanup");
    }

    {
        FakeEnv env(python);
        NamedSGLangServer server;
        const int port = free_port();
        server.launch(env.plan(port, "long_stream"), port, 60);
        CollectingSink stream;
        stream.fail_after = 2;
        const auto started = std::chrono::steady_clock::now();
        server.forward_streaming_request(
            "/v1/chat/completions",
            json{{"model", "user.Fake-SGLang"}, {"stream", true},
                 {"messages", json::array({{{"role", "user"}, {"content", "hi"}}})}}
                .dump(),
            stream.sink, true, 30);
        const auto elapsed = std::chrono::steady_clock::now() - started;
        expect(elapsed < std::chrono::seconds(8), "a client disconnect ends the proxied stream");
        expect(wait_until([&] { return fs::exists(env.state / "disconnected"); }, std::chrono::seconds(10)),
               "a client disconnect reaches SGLang");
        const int root = env.launch_record()["pid"].get<int>();
        server.unload();
        expect(!process_alive(root), "the server stops after a cancelled stream");
    }

    {
        FakeEnv env(python);
        NamedSGLangServer server;
        server.set_model_metadata("user.Fake-SGLang", "", lemon::ModelType::LLM, lemon::DEVICE_GPU,
                                  lemon::RecipeOptions("sglang", {{"ctx_size", 2048}}));
        server.set_ctx_size_auto(true);
        const int port = free_port();
        server.launch(env.plan(port, "no_limits"), port, 60);
        expect(server.get_recipe_options().get_option("ctx_size") == 2048,
               "without the pool's limit, an automatic context keeps the size it was launched with");
        server.unload();
    }

    {
        FakeEnv env(python);
        NamedSGLangServer server;
        const int port = free_port();
        expect_throws([&] { server.launch(env.plan(port, "exit"), port, 30); },
                      "failed to start", "a server that exits at startup fails the load");
        const int root = env.launch_record()["pid"].get<int>();
        expect(!process_alive(root), "a failed start leaves no process");
    }

    {
        FakeEnv env(python);
        NamedSGLangServer server;
        const int port = free_port();
        expect_throws([&] { server.launch(env.plan(port, "never_ready"), port, 3); },
                      "failed to start", "a server that never gets ready fails the load");
        const int root = env.launch_record()["pid"].get<int>();
        const int grandchild = env.grandchild();
        expect(!process_alive(root), "a readiness timeout stops the server");
        expect(grandchild > 0 &&
                   wait_until([&] { return !process_alive(grandchild); }, std::chrono::seconds(5)),
               "a readiness timeout leaves no orphaned child");
    }

    {
        FakeEnv env(python);
        NamedSGLangServer server;
        const int port = free_port();
        const auto replacing = FileLock::try_acquire(env.env_dir / kInUseLock, true);
        expect_no_eviction([&] { server.launch(env.plan(port, "ok"), port, 30); },
                           "an environment being replaced fails the load without unloading other models");
        expect(!fs::exists(env.state / "launch.json"), "nothing starts from an environment being replaced");
    }
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        std::cerr << "usage: test_sglang_backend <python3>" << std::endl;
        return 2;
    }
    try {
        test_profile_validation();
        test_choose_profile();
        test_local_wheel_dir();
        test_shipped_resource();
        test_probe();
        test_install_state_machine();
        test_file_locks();
        test_remove_store();
        test_device_selection();
        test_launch_plan();
        test_registration();
        test_load_failures();
        test_fake_child(argv[1]);
    } catch (const std::exception& e) {
        std::cout << "FAIL: unexpected exception: " << e.what() << std::endl;
        ++failures;
    }
    std::cout << (failures == 0 ? "All SGLang backend tests passed" : "SGLang backend tests failed")
              << std::endl;
    return failures == 0 ? 0 : 1;
}
