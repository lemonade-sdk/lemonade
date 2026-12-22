// Offline tests for thenoise:rocm on Linux, which runs in a locked environment:
// profile validation, the probe, the launch environment, and install, state and
// uninstall. No GPU, network or wheel.

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include <unistd.h>

#include <nlohmann/json.hpp>

#include "lemon/backends/backend_ops.h"
#include "lemon/backends/backend_registry.h"
#include "lemon/backends/backend_utils.h"
#include "lemon/backends/python_env.h"
#include "lemon/backends/sglang/sglang_profile.h"
#include "lemon/backends/thenoise/thenoise.h"
#include "lemon/backends/thenoise/thenoise_env.h"
#include "lemon/backends/thenoise/thenoise_server.h"
#include "lemon/system_info.h"
#include "lemon/utils/json_utils.h"
#include "lemon/utils/path_utils.h"

namespace fs = std::filesystem;
using json = nlohmann::json;
using namespace lemon::backends;
using namespace lemon::backends::thenoise;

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
        char pattern[] = "/tmp/lemonade-thenoise-test-XXXXXX";
        path = mkdtemp(pattern);
    }
    ~TempDir() {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
};

void write_text(const fs::path& path, const std::string& text) {
    fs::create_directories(path.parent_path());
    std::ofstream(path, std::ios::trunc) << text;
}

std::string env_value(const python_env::EnvVars& env, const std::string& name) {
    for (const auto& [key, value] : env) {
        if (key == name) return value;
    }
    return "(unset)";
}

const json& fixtures() {
    static const json loaded = lemon::utils::JsonUtils::load_from_file(THENOISE_PROFILE_FIXTURES);
    return loaded;
}

json changed_profile(const json& c) {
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
    return fixtures()["valid"].patch(patch);
}

void test_profile_validation() {
    for (const auto& c : fixtures()["accepted"]) {
        const std::string label = "accepts " + c["label"].get<std::string>();
        try {
            parse_profile(changed_profile(c), c.value("local", false));
            expect(true, label);
        } catch (const std::exception& e) {
            std::cout << "  got: " << e.what() << std::endl;
            expect(false, label);
        }
    }
    for (const auto& c : fixtures()["rejected"]) {
        expect_throws([&] { parse_profile(changed_profile(c), c.value("local", false)); },
                      c["cpp_error"].get<std::string>(),
                      "rejects " + c["label"].get<std::string>());
    }
}

void test_shipped_resource() {
    const json resource = lemon::utils::JsonUtils::load_from_file(
        lemon::utils::get_resource_path("resources/thenoise_rocm_profiles.json"));
    const std::string pin = BackendUtils::get_backend_version("thenoise", "rocm");
    for (const auto& target : supported_targets()) {
        expect(resource["targets"].contains(target), "the resource covers " + target);
        const auto choice = choose_profile(resource, target, "");
        expect(choice.profile || choice.unpublished,
               target + " has a valid profile or none: " + choice.unavailable_reason);
        expect(!choice.profile || pin.rfind("thenoise-" + choice.profile->thenoise_version + "-", 0) == 0,
               target + " installs the TheNoise version that " + pin + " names");
    }
}

void test_probe() {
    const Profile profile = parse_profile(fixtures()["valid"], false);
    json matching = fixtures()["valid"]["expect"];
    matching.update({{"python", "3.14.6"}, {"hip", "10.3.0"}, {"cuda", nullptr},
                     {"cuda_dists", json::array()}, {"gpu", "gfx1151"}});
    try {
        check_probe(matching, profile);
        expect(true, "a matching environment passes the probe");
    } catch (const std::exception& e) {
        expect(false, std::string("a matching environment passes the probe: ") + e.what());
    }
    const std::vector<std::pair<json, std::string>> mismatches = {
        {{{"thenoise", "0.20.1"}}, "thenoise 0.20.1"},
        {{{"comfy-kitchen", "0.2.44"}}, "comfy-kitchen 0.2.44"},
        {{{"torch", "2.14.0+cu130"}}, "torch 2.14.0+cu130"},
        {{{"triton_glue_error", "RuntimeError: no compiler"}}, "no compiler"},
        {{{"gpu", "gfx1100"}}, "gfx1100"},
    };
    for (const auto& [change, fragment] : mismatches) {
        json probe = matching;
        probe.update(change);
        expect_throws([&] { check_probe(probe, profile); }, fragment,
                      "the probe rejects " + fragment);
    }
}

void test_runtime_env() {
    TempDir dir;
    const fs::path core = dir.path / "venv/lib/python3.14/site-packages/_rocm_sdk_core";
    fs::create_directories(core / "bin");
    const auto env = runtime_env(dir.path);
    expect(env_value(env, "ROCM_PATH") == core.string() && env_value(env, "LD_LIBRARY_PATH").empty(),
           "TheNoise runs on the environment's ROCm, not the system's");
    const json launcher_env = fixtures()["launcher_env"];
    for (const auto& [name, value] : launcher_env.items()) {
        expect(env_value(env, name) == value.get<std::string>(),
               "TheNoise gets " + name + " as from its own launcher");
    }
    expect(env_value(env, "TRITON_CACHE_MANAGER") == "lemonade_triton_hip:CacheManager",
           "Triton takes its glue from the prebuilt wheel");
}

void activate_env(const std::string& id) {
    python_env::InstallSteps steps;
    steps.create_env = [](const fs::path& env_dir) {
        write_text(python_env::env_python(env_dir), "#!/bin/sh\n");
    };
    steps.install_packages = [](const fs::path&) {};
    steps.validate = [](const fs::path&) { return json::object(); };
    python_env::install_env(env_layout(), id, false, steps);
}

void write_local_dir(const fs::path& dir) {
    json profile = fixtures()["valid"];
    for (auto& entry : profile["packages"]) {
        const std::string url = entry["url"];
        entry["url"] = url.substr(url.rfind('/') + 1);
        write_text(dir / entry["url"].get<std::string>(), std::string(10, 'w'));
    }
    write_text(dir / python_env::kLocalProfileFile, profile.dump());
}

void test_backend_state() {
    const auto* spec = try_get_spec_for_recipe("thenoise");
    expect(spec && spec->custom_install_fn && spec->custom_uninstall_fn && spec->install_params_fn,
           "thenoise installs and uninstalls its own way");
    const auto* ops = ops_for("thenoise");
    TempDir cache;
    lemon::utils::set_cache_dir(cache.path.string());
    lemon::SystemInfo::set_rocm_arch_override("gfx1151");
    const auto install = [](bool force = false) {
        return TheNoiseServer::install("rocm", force, nullptr);
    };
    const auto action_required = [&](const std::string& fragment) {
        const auto check = ops->check_install("rocm", false);
        const auto state = ops->classify_unavailable("rocm", check.error, "install");
        return !check.installed && state && state->state == "action_required" &&
               state->message.find(fragment) != std::string::npos;
    };

    expect(!TheNoiseServer::install("cuda", false, nullptr) && !TheNoiseServer::uninstall("cuda") &&
               !ops->expected_install_version("cuda") && ops->check_install("cuda", true).installed &&
               !ops->check_install("cuda", false).installed,
           "thenoise:cuda keeps the archive installer");

    const fs::path local = cache.path / "thenoise-local";
    write_local_dir(local);
    const std::string id = python_env::installed_id(
        BackendUtils::get_backend_version("thenoise", "rocm"),
        parse_profile(lemon::utils::JsonUtils::load_from_file(
                          (local / python_env::kLocalProfileFile).string()), true));

    // Older Lemonade releases installed a bundle into the same directory.
    const fs::path bundle_launcher = env_layout().root / "bin/thenoise";
    write_text(bundle_launcher, "#!/bin/sh\n");
    write_text(env_layout().version_file(), "thenoise-0.20.1-rocm10.3.0");
    expect(!ops->check_install("rocm", true).installed &&
               !ops->classify_unavailable("rocm", "", "install") &&
               ops->expected_install_version("rocm") == id,
           "the bundle of an older Lemonade does not count as installed");

    setenv("LEMONADE_THENOISE_ROCM_BIN", "latest", 1);
    expect(action_required("set it to builtin"), "a rocm_bin release asks the user to act");
    expect_throws([&] { install(); }, "set it to builtin", "and is not installed");
    setenv("LEMONADE_THENOISE_ROCM_BIN", cache.path.c_str(), 1);
    expect(install() && ops->check_install("rocm", true).installed &&
               !ops->expected_install_version("rocm") && fs::exists(bundle_launcher),
           "with the user's own build there is nothing to install");
    unsetenv("LEMONADE_THENOISE_ROCM_BIN");

    fs::remove_all(env_layout().root);
    activate_env(id);
    expect(install() && ops->check_install("rocm", false).installed &&
               ops->resolve_version("rocm", "") == id,
           "the environment is the installed backend");
    lemon::SystemInfo::set_rocm_arch_override("gfx1100");
    expect(!ops->check_install("rocm", false).installed, "but not on another GPU family");
    lemon::SystemInfo::set_rocm_arch_override("gfx1151");

    fs::remove(local / "numpy-2.3.5-py3-none-any.whl");
    expect(install() && ops->check_install("rocm", false).installed &&
               ops->expected_install_version("rocm") == id,
           "the environment serves on after its wheels are deleted");
    expect_throws([&] { install(true); }, "is not in", "but a forced reinstall reports them");

    setenv("LEMONADE_THENOISE_ROCM_PROFILE", (cache.path / "absent.json").c_str(), 1);
    expect(action_required("readable JSON"), "a broken local profile asks the user to act");
    expect_throws([&] { install(); }, "readable JSON", "and does not install");
    unsetenv("LEMONADE_THENOISE_ROCM_PROFILE");

    {
        const auto in_use = python_env::hold_env(naming(), python_env::read_active_env(env_layout())->dir);
        expect_throws([] { TheNoiseServer::uninstall("rocm"); }, "in use",
                      "an environment that serves a model is not uninstalled");
    }
    expect(TheNoiseServer::uninstall("rocm") && !fs::exists(env_layout().root),
           "uninstalling removes the environment");
    lemon::SystemInfo::set_rocm_arch_override("");
}

// The point of one uv, cache and CPython store: a wheel both backends pin at
// the same URL is downloaded and stored once.
void test_shared_store() {
    expect(python_env::shared_tools().root ==
               fs::path(BackendUtils::get_install_directory("uv", "")),
           "all Python backends share one uv");
    const python_env::Layout sglang_env{BackendUtils::get_install_directory("sglang", "rocm")};
    expect(sglang_env.root != env_layout().root && naming().local_dir != sglang::naming().local_dir &&
               naming().local_env != sglang::naming().local_env,
           "but keep their environments and local profiles apart");
}

}  // namespace

int main() {
    try {
        test_profile_validation();
        test_shipped_resource();
        test_probe();
        test_runtime_env();
        test_backend_state();
        test_shared_store();
    } catch (const std::exception& e) {
        std::cout << "FAIL: unexpected exception: " << e.what() << std::endl;
        ++failures;
    }
    std::cout << (failures == 0 ? "All TheNoise environment tests passed"
                                : "TheNoise environment tests failed")
              << std::endl;
    return failures == 0 ? 0 : 1;
}
