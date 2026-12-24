// Offline tests for TheNoise's locked environment: which wheels a release
// manifest gives this host, the process environment, and install, state and
// uninstall. No GPU, network or wheel.

#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <random>
#include <stdexcept>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "lemon/backends/backend_ops.h"
#include "lemon/backends/backend_registry.h"
#include "lemon/backends/backend_utils.h"
#include "lemon/backends/python_env.h"
#include "lemon/backends/thenoise/thenoise.h"
#include "lemon/backends/thenoise/thenoise_env.h"
#include "lemon/system_info.h"
#include "lemon/utils/path_utils.h"

namespace fs = std::filesystem;
using json = nlohmann::json;
using namespace lemon::backends;
using namespace lemon::backends::thenoise;
using lemon::utils::path_to_utf8;
using lemon::utils::set_environment_variable_utf8;
using lemon::utils::unset_environment_variable_utf8;

namespace {

int failures = 0;

void expect(bool condition, const std::string& label) {
    std::cout << (condition ? "PASS: " : "FAIL: ") << label << std::endl;
    if (!condition) ++failures;
}

void expect_throws(const std::function<void()>& fn, const std::string& fragment,
                   const std::string& label) {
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
    fs::path path = fs::temp_directory_path() /
                    ("lemonade-thenoise-" + std::to_string(std::random_device{}()));
    TempDir() { fs::create_directories(path); }
    ~TempDir() {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
};

void write_text(const fs::path& path, const std::string& text) {
    fs::create_directories(path.parent_path());
    std::ofstream(path, std::ios::binary | std::ios::trunc) << text;
}

std::string env_value(const python_env::EnvVars& env, const std::string& name) {
    for (const auto& [key, value] : env) {
        if (key == name) return value;
    }
    return "(unset)";
}

json wheel(const std::string& name, const std::string& url) {
    return {{"name", name}, {"version", "1.0"}, {"url", url}, {"sha256", std::string(64, 'a')},
            {"size", 10}};
}

json manifest() {
    const json family = wheel("torch-device-gfx110x", "https://amd.example/torch_gfx110x-1.0.whl");
    json rocm = {
        {"python", "3.14.7"},
        {"env", {{"MIOPEN_FIND_MODE", "FAST"}, {"A_LATER_VARIABLE", "1"}}},
        {"library_dirs", {"_rocm_sdk_core/bin", "torch/lib", "."}},
        {"packages",
         {wheel("thenoise", "thenoise-1.0-py3-none-any.whl"),
          wheel("triton-helper", "triton_helper-1.0+rocm-cp314.whl"),
          wheel("torch", "https://amd.example/torch-1.0.whl")}},
        {"devices",
         {{"gfx1100", {wheel("device-gfx1100", "https://amd.example/gfx1100-1.0.whl"), family}},
          {"gfx1101", {wheel("device-gfx1101", "https://amd.example/gfx1101-1.0.whl"), family}},
          {"gfx1151", {wheel("device-gfx1151", "https://amd.example/gfx1151-1.0.whl")}}}},
    };
    json cuda = rocm;
    cuda.erase("devices");
    return {{"schema_version", 1},
            {"thenoise", "1.0"},
            {"builds",
             {{"rocm-linux-x86_64", rocm}, {"rocm-windows-x86_64", rocm},
              {"cuda-linux-x86_64", cuda}, {"cuda-windows-x86_64", cuda}}}};
}

std::vector<std::string> wheel_names(const Build& build) {
    std::vector<std::string> names;
    for (const auto& package : build.packages) names.push_back(package.name);
    return names;
}

void test_manifest() {
    using Names = std::vector<std::string>;
    const std::string base = "https://github.example/download/tag/";
    const auto parse = [&](const std::vector<std::string>& gpus, json m = manifest()) {
        return parse_manifest(m, "rocm-linux-x86_64", gpus, base);
    };

    const Build one = parse({"gfx1151"});
    expect(wheel_names(one) == Names{"device-gfx1151", "thenoise", "torch", "triton-helper"} &&
               one.devices == Names{"gfx1151"} && one.python == "3.14.7",
           "a GPU gets the common wheels and its own");
    expect(python_env::find_wheel(one.packages, "triton-helper")->url ==
               base + "triton_helper-1.0%2Brocm-cp314.whl",
           "files next to the manifest come from its release");
    expect(one.launch["env"]["A_LATER_VARIABLE"] == "1",
           "a variable Lemonade does not know is passed on");

    expect(parse({"gfx110X"}).devices == Names{"gfx1100", "gfx1101"} &&
               wheel_names(parse({"gfx110X"})).size() == 6,
           "a GPU family gets the wheels of all its members, shared ones once");
    const Build two = parse({"gfx1151", "gfx1100"});
    expect(two.devices == Names{"gfx1100", "gfx1151"} && two.digest != one.digest &&
               two.digest == parse({"gfx1100", "gfx1151"}).digest,
           "all GPUs of a host share one environment, in any order");
    expect(parse({"gfx1151", "gfx1250"}).digest == one.digest,
           "a further GPU without wheels is left out");
    expect_throws([&] { parse({"gfx1250", "gfx1151"}); }, "no wheels for gfx1250",
                  "but the GPU to run on needs them");
    expect(parse_manifest(manifest(), "cuda-linux-x86_64", {}, base).devices.empty(),
           "a CUDA build has no device wheels");

    json changed = manifest();
    changed["schema_version"] = 2;
    expect_throws([&] { parse({"gfx1151"}, changed); }, "newer Lemonade", "a later format is refused");
    changed = manifest();
    changed["builds"].erase("rocm-linux-x86_64");
    expect_throws([&] { parse({"gfx1151"}, changed); }, "no build rocm-linux-x86_64",
                  "a release without this platform is reported");
    changed = manifest();
    changed["builds"]["rocm-linux-x86_64"].erase("python");
    expect_throws([&] { parse({"gfx1151"}, changed); }, "python", "a missing field is named");
    changed = manifest();
    changed["builds"]["rocm-linux-x86_64"]["packages"][0]["sha256"] = "x";
    expect_throws([&] { parse({"gfx1151"}, changed); }, "sha256", "a wheel without a hash is refused");
    changed = manifest();
    changed["builds"]["rocm-linux-x86_64"]["packages"].erase(0);
    expect_throws([&] { parse({"gfx1151"}, changed); }, "no thenoise wheel",
                  "a build without TheNoise itself is refused");
    expect_throws([&] { parse({"gfx1151"}, json::value_t::discarded); }, "not a JSON object",
                  "a download that is not JSON is reported");
}

fs::path make_site_packages(const fs::path& env_dir) {
#ifdef _WIN32
    const fs::path site = env_dir / python_env::kVenvDir / "Lib" / "site-packages";
#else
    const fs::path site = env_dir / python_env::kVenvDir / "lib" / "python3.14" / "site-packages";
#endif
    fs::create_directories(site / "_rocm_sdk_core" / "bin");
    return site;
}

void test_runtime_env() {
    TempDir dir;
    const fs::path site = make_site_packages(dir.path);
    const json launch = parse_manifest(manifest(), "rocm-linux-x86_64", {"gfx1151"}, "").launch;
    const auto env = runtime_env("rocm", dir.path, launch);
    expect(env_value(env, "MIOPEN_FIND_MODE") == "FAST", "TheNoise gets the manifest's variables");
#ifdef _WIN32
    const std::string start = path_to_utf8(site / "_rocm_sdk_core" / "bin") + ";" +
                              path_to_utf8(site / "torch" / "lib") + ";";
    expect(env_value(env, "PATH").rfind(start, 0) == 0, "PATH starts with the library directories");
#else
    expect(env_value(env, "ROCM_PATH") == path_to_utf8(site / "_rocm_sdk_core") &&
               env_value(env, "LD_LIBRARY_PATH").empty(),
           "TheNoise runs on the environment's ROCm, not the system's");
    expect(env_value(runtime_env("cuda", dir.path, launch), "LD_LIBRARY_PATH") == "(unset)",
           "CUDA keeps the user's library path");
#endif
}

void activate_env(const std::string& backend, const std::string& id, const std::vector<std::string>& gpus) {
    python_env::InstallSteps steps;
    steps.create_env = [](const fs::path& env_dir) {
        write_text(python_env::env_python(env_dir), "");
    };
    steps.install_packages = [](const fs::path&) {};
    steps.validate = [&](const fs::path&) {
        return json{{"gpus", gpus}, {"devices", gpus},
                    {"launch", {{"env", json::object()}, {"library_dirs", json::array()}}}};
    };
    python_env::install_env(env_layout(backend), id, true, steps);
}

fs::path write_old_bundle(const std::string& backend) {
    const fs::path root = env_layout(backend).root;
#ifdef _WIN32
    const fs::path launcher = root / "thenoise.bat";
#else
    const fs::path launcher = root / "bin" / "thenoise";
#endif
    write_text(launcher, "");
    write_text(root / "lib" / "module.py", "");
    return launcher;
}

bool install(const std::string& backend, bool force = false) {
    bool complete = false;
    install_env(backend, force, [&](const lemon::DownloadProgress& progress) {
        complete = complete || progress.complete;
        return true;
    });
    return complete;
}

void test_backend(const std::string& backend) {
    const std::string name = "thenoise:" + backend + ": ";
    const auto* ops = ops_for("thenoise");
    const std::string pin = BackendUtils::get_backend_version("thenoise", backend);
    const std::vector<std::string> gpus =
        backend == "rocm" ? std::vector<std::string>{"gfx1151"} : std::vector<std::string>{};
    TempDir cache;
    lemon::utils::set_cache_dir(path_to_utf8(cache.path));

    expect(!ops->check_install(backend, true).installed,
           name + "a launcher somewhere below the install directory does not count");

    const fs::path launcher = write_old_bundle(backend);
    write_text(env_layout(backend).version_file(), "thenoise-0.20.1-rocm10.3.0");
    expect(ops->check_install(backend, false).installed &&
               ops->resolve_version(backend, "thenoise-0.20.1-rocm10.3.0") == "thenoise-0.20.1-rocm10.3.0",
           name + "the bundle of an older Lemonade is an installed, older version");

    const fs::path local = cache.path / "thenoise-local";
    write_text(local / kManifestFile, manifest().dump());
    expect(install(backend) && fs::exists(launcher), name + "a failed update keeps the bundle");
    expect_throws([&] { install(backend, true); }, "is not in",
                  name + "a forced install reports the failure");
    const auto id = ops->expected_install_version(backend);
    expect(id && id->rfind(pin + "-local-", 0) == 0, name + "a local manifest has its own version");

    if (id) activate_env(backend, *id, gpus);
    expect(install(backend) && ops->resolve_version(backend, "") == *id && !fs::exists(launcher) &&
               !fs::exists(env_layout(backend).root / "lib") && usable_env(backend) &&
               fs::exists(env_layout(backend).version_file()),
           name + "an active environment replaces the bundle");

    set_environment_variable_utf8("LEMONADE_THENOISE_MANIFEST", path_to_utf8(cache.path / "absent.json"));
    expect(install(backend) && usable_env(backend), name + "a broken manifest keeps the environment");
    unset_environment_variable_utf8("LEMONADE_THENOISE_MANIFEST");

    fs::remove_all(local);
    expect(!ops->expected_install_version(backend), name + "a release has the version its pin names");
    activate_env(backend, pin, gpus);
    expect(install(backend) && ops->resolve_version(backend, "") == pin,
           name + "an installed release needs no network");

    const std::string bin_variable = backend == "rocm" ? "LEMONADE_THENOISE_ROCM_BIN"
                                                       : "LEMONADE_THENOISE_CUDA_BIN";
    set_environment_variable_utf8(bin_variable, path_to_utf8(cache.path));
    expect(install(backend, true) && ops->check_install(backend, true).installed &&
               !ops->check_install(backend, false).installed,
           name + "with the user's own build there is nothing to install");
    unset_environment_variable_utf8(bin_variable);

    const auto* spec = try_get_spec_for_recipe("thenoise");
    {
        const auto in_use = python_env::hold_env("TheNoise", usable_env(backend)->dir);
        expect_throws([&] { spec->custom_uninstall_fn(backend); }, "in use",
                      name + "an environment that serves a model is not uninstalled");
    }
    spec->custom_uninstall_fn(backend);
    expect(!fs::exists(env_layout(backend).root), name + "uninstalling removes everything");
}

void test_changed_gpu() {
    TempDir cache;
    lemon::utils::set_cache_dir(path_to_utf8(cache.path));
    const std::string pin = BackendUtils::get_backend_version("thenoise", "rocm");
    activate_env("rocm", pin, {"gfx1151", "gfx1100"});
    lemon::SystemInfo::set_rocm_arch_override("gfx1100");
    expect(usable_env("rocm").has_value(), "either GPU of the host can run the environment");
    lemon::SystemInfo::set_rocm_arch_override("gfx1201");
    expect(!usable_env("rocm") && !ops_for("thenoise")->check_install("rocm", true).installed,
           "a GPU without its wheels cannot");
    lemon::SystemInfo::set_rocm_arch_override("gfx1151");
}

}  // namespace

int main() {
    try {
        lemon::SystemInfo::set_rocm_arch_override("gfx1151");
        test_manifest();
        test_runtime_env();
        test_backend("rocm");
        test_backend("cuda");
        test_changed_gpu();
    } catch (const std::exception& e) {
        std::cout << "FAIL: unexpected exception: " << e.what() << std::endl;
        ++failures;
    }
    std::cout << (failures == 0 ? "All TheNoise environment tests passed"
                                : "TheNoise environment tests failed")
              << std::endl;
    return failures == 0 ? 0 : 1;
}
