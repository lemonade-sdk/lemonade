#include "lemon/backends/sglang/sglang_profile.h"

#include <algorithm>
#include <filesystem>
#include <regex>

#include "lemon/utils/path_utils.h"

namespace fs = std::filesystem;
using json = nlohmann::json;

namespace lemon {
namespace backends {
namespace sglang {

namespace {

[[noreturn]] void fail(const std::string& message) {
    throw std::invalid_argument("SGLang profile: " + message);
}

std::string required_string(const json& object, const char* key, const std::string& where) {
    if (!object.contains(key) || !object[key].is_string() || object[key].get<std::string>().empty()) {
        fail(where + " needs a non-empty string '" + key + "'");
    }
    return object[key].get<std::string>();
}

}  // namespace

const std::vector<std::string>& supported_targets() {
    static const std::vector<std::string> targets = {"gfx1151"};
    return targets;
}

Profile parse_profile(const json& j, bool local) {
    if (!j.is_object()) fail("expected a JSON object");
    if (!j.contains("schema_version") || !j["schema_version"].is_number_integer() ||
        j["schema_version"].get<int>() != 1) {
        fail("schema_version must be 1");
    }

    Profile profile;
    profile.local = local;
    profile.label = required_string(j, "id", "profile");
    profile.target = required_string(j, "target", "profile");
    profile.python = required_string(j, "python", "profile");
    profile.sglang_source = required_string(j, "sglang_source", "profile");
    if (j.contains("min_glibc")) {
        static const std::regex glibc_re(R"(^\d+\.\d+$)");
        if (!j["min_glibc"].is_string() ||
            !std::regex_match(j["min_glibc"].get<std::string>(), glibc_re)) {
            fail("min_glibc must be a version such as 2.39");
        }
        profile.min_glibc = j["min_glibc"].get<std::string>();
    }

    const auto& targets = supported_targets();
    if (std::find(targets.begin(), targets.end(), profile.target) == targets.end()) {
        fail("target '" + profile.target + "' is not supported by this Lemonade release");
    }
    static const std::regex python_re(R"(^3\.\d+\.\d+$)");
    if (!std::regex_match(profile.python, python_re)) {
        fail("python must be an exact CPython version such as 3.12.13");
    }

    if (!j.contains("expect") || !j["expect"].is_object()) fail("missing 'expect' object");
    const json& expect = j["expect"];
    profile.sglang_version = required_string(expect, "sglang", "expect");
    profile.kernel_version = required_string(expect, "sglang-kernel", "expect");
    profile.torch_version = required_string(expect, "torch", "expect");
    profile.hip_version = required_string(expect, "hip", "expect");
    if (!expect.contains("cxx11_abi") || !expect["cxx11_abi"].is_boolean()) {
        fail("expect.cxx11_abi must be a boolean");
    }
    profile.cxx11_abi = expect["cxx11_abi"].get<bool>();
    // SGLang imports aiter.ops.shuffle at module scope on HIP, even with
    // SGLANG_USE_AITER=0, so an environment without it cannot start a server.
    if (!expect.contains("aiter") || !expect["aiter"].is_boolean() || !expect["aiter"].get<bool>()) {
        fail("expect.aiter must be true: SGLang imports aiter on ROCm");
    }

    if (!j.contains("packages")) fail("packages must be a non-empty array");
    profile.packages = python_env::parse_wheels(j["packages"], local, "SGLang profile",
                                                python_env::require_rocm_wheel);

    const std::pair<const char*, const std::string*> pinned[] = {
        {"sglang", &profile.sglang_version},
        {"sglang-kernel", &profile.kernel_version},
        {"torch", &profile.torch_version},
    };
    for (const auto& [name, expected] : pinned) {
        const auto* wheel = python_env::find_wheel(profile.packages, name);
        if (!wheel) fail(std::string("missing required package ") + name);
        if (wheel->version != *expected) {
            fail(std::string(name) + " " + wheel->version + " does not match expect " + *expected);
        }
    }
    if (!python_env::find_wheel(profile.packages, "aiter") &&
        !python_env::find_wheel(profile.packages, "amd-aiter")) {
        fail("missing required package aiter");
    }
    // Without the plugin, dense W4A16 checkpoints do not load on ROCm and the
    // gfx115x decode kernels are missing.
    const auto* plugin = python_env::find_wheel(profile.packages, kPluginPackage);
    if (!plugin) fail(std::string("missing required package ") + kPluginPackage);
    profile.plugin_version = plugin->version;

    profile.digest = python_env::sha256_hex(j.dump());
    return profile;
}

std::string installed_id(const std::string& pin, const Profile& profile) {
    return pin + "-" + profile.target + "-" + (profile.local ? "local-" : "") +
           profile.digest.substr(0, 12);
}

namespace {

ProfileChoice choose_local_profile(const std::string& target, const std::string& path_text) {
    ProfileChoice choice;
    std::error_code ec;
    fs::path file = fs::absolute(utils::path_from_utf8(path_text), ec);
    if (fs::is_directory(file, ec)) file /= kLocalProfileFile;
    auto local = python_env::read_json(file);
    if (!local) {
        choice.unavailable_reason = "Local SGLang profile is not a readable JSON file: " +
                                    utils::path_to_utf8(file);
        return choice;
    }
    try {
        Profile profile = parse_profile(*local, true);
        if (profile.target != target) {
            choice.unavailable_reason = "Local SGLang profile " + utils::path_to_utf8(file) +
                                        " is for " + profile.target + ", but the selected GPU is " +
                                        target;
            return choice;
        }
        try {
            python_env::resolve_local_wheels(profile.packages, file.parent_path());
        } catch (const std::invalid_argument& e) {
            choice.unavailable_reason = e.what();
            choice.unresolved = std::move(profile);
            return choice;
        }
        choice.profile = std::move(profile);
    } catch (const std::invalid_argument& e) {
        choice.unavailable_reason = e.what();
    }
    return choice;
}

}  // namespace

ProfileChoice choose_profile(const json& resource, const std::string& target,
                             const std::string& local_profile_path) {
    if (!local_profile_path.empty()) return choose_local_profile(target, local_profile_path);

    ProfileChoice choice;

    const json* entry = nullptr;
    if (resource.contains("targets") && resource["targets"].is_object() &&
        resource["targets"].contains(target)) {
        entry = &resource["targets"][target];
    }
    if (!entry) {
        choice.unavailable_reason = "sglang:rocm has no profile for " + target;
        choice.unpublished = true;
        return choice;
    }
    if (!entry->contains("profile") || (*entry)["profile"].is_null()) {
        choice.unpublished = true;
        std::string reason = "No published SGLang ROCm build is pinned for " + target + " yet";
        if (entry->contains("missing") && (*entry)["missing"].is_array()) {
            std::string missing;
            for (const auto& item : (*entry)["missing"]) {
                if (!item.is_string()) continue;
                missing += (missing.empty() ? "" : "; ") + item.get<std::string>();
            }
            if (!missing.empty()) reason += ". Missing: " + missing;
        }
        reason += ". To install an sglang-build wheel directory, copy it to the sglang-local folder "
                  "of the Lemonade cache or set LEMONADE_SGLANG_ROCM_PROFILE to it; see "
                  "https://lemonade-server.ai/docs/guide/configuration/sglang/";
        choice.unavailable_reason = reason;
        return choice;
    }
    try {
        Profile profile = parse_profile((*entry)["profile"], false);
        if (profile.target != target) {
            choice.unavailable_reason = "Built-in SGLang profile for " + target + " names " + profile.target;
            return choice;
        }
        choice.profile = std::move(profile);
    } catch (const std::invalid_argument& e) {
        choice.unavailable_reason = e.what();
    }
    return choice;
}

bool active_env_serves(const ProfileChoice& choice, const std::string& active_id,
                       const std::string& pin, const std::string& target) {
    if (active_id.empty()) return false;
    if (choice.unresolved) return active_id == installed_id(pin, *choice.unresolved);
    return choice.unpublished && active_id.rfind(pin + "-" + target + "-", 0) == 0;
}

const std::string& probe_script() {
    static const std::string script = R"PY(import contextlib
import glob
import importlib.metadata as metadata
import importlib.util
import io
import json
import os
import re
import sys

result = {"python": sys.version.split()[0]}
dists = {}
for dist in metadata.distributions():
    name = dist.metadata["Name"]
    if name:
        dists[re.sub(r"[-_.]+", "-", name).lower()] = dist.version
result["sglang"] = dists.get("sglang")
result["sglang-kernel"] = dists.get("sglang-kernel")
result["plugin"] = dists.get("lemonade-sglang-rocm")
result["plugins"] = sorted(
    ep.name for ep in metadata.entry_points(group="sglang.srt.plugins")
)
result["cuda_dists"] = sorted(
    n for n in dists if n.startswith(("nvidia-", "cuda-", "cupy-cuda"))
)
import torch

result["torch"] = torch.__version__
result["hip"] = torch.version.hip
result["cuda"] = torch.version.cuda
result["cxx11_abi"] = bool(torch.compiled_with_cxx11_abi())
import sgl_kernel.common_ops

spec = importlib.util.find_spec("aiter")
roots = list(spec.submodule_search_locations or []) if spec else []
result["aiter_core_prebuilt"] = any(
    glob.glob(os.path.join(root, "jit", "module_aiter_core*.so")) for root in roots
)
try:
    from aiter.ops.shuffle import shuffle_weight

    result["aiter"] = True
except (ImportError, RuntimeError) as error:
    print(f"aiter: {error}", file=sys.stderr)
    result["aiter"] = False
import sglang.launch_server as entry

entry.load_plugins()
with contextlib.redirect_stdout(io.StringIO()):
    try:
        entry.prepare_server_args(["--help"])
    except SystemExit as stop:
        if stop.code not in (0, None):
            raise
# is_available() can return False without exposing the HIP initialization error.
result["gpu"] = None
try:
    torch.cuda.init()
    result["gpu"] = torch.cuda.get_device_properties(0).gcnArchName
except Exception as error:
    result["gpu_error"] = f"{type(error).__name__}: {error}"
    keys = ("ROCR_VISIBLE_DEVICES", "HIP_VISIBLE_DEVICES", "CUDA_VISIBLE_DEVICES",
            "GPU_DEVICE_ORDINAL", "HSA_OVERRIDE_GFX_VERSION")
    result["visibility"] = {key: os.environ[key] for key in keys if key in os.environ}
    nodes = ["/dev/kfd", *sorted(glob.glob("/dev/dri/renderD*"))]
    result["device_access"] = {}
    for node in nodes:
        try:
            fd = os.open(node, os.O_RDWR | os.O_CLOEXEC)
        except OSError as exc:
            result["device_access"][node] = str(exc)
        else:
            os.close(fd)
            result["device_access"][node] = "ok"
line = "LEMONADE_SGLANG_PROBE " + json.dumps(result)
print(line, flush=True)
with open(sys.argv[1], "w", encoding="utf-8") as out:
    out.write(line + "\n")
)PY";
    return script;
}

std::optional<json> parse_probe_line(const std::string& line) {
    const std::string prefix = kProbePrefix;
    if (line.rfind(prefix, 0) != 0) return std::nullopt;
    try {
        json parsed = json::parse(line.substr(prefix.size()));
        if (parsed.is_object()) return parsed;
    } catch (const json::exception&) {
    }
    return std::nullopt;
}

void check_probe(const json& probe, const Profile& profile) {
    auto text = [&](const char* key) {
        return probe.contains(key) && probe[key].is_string() ? probe[key].get<std::string>()
                                                             : std::string("(none)");
    };
    auto require = [&](bool ok, const std::string& message) {
        if (!ok) throw std::runtime_error("SGLang environment check failed: " + message);
    };
    require(text("python") == profile.python,
            "Python " + text("python") + ", expected " + profile.python);
    require(text("sglang") == profile.sglang_version,
            "sglang " + text("sglang") + ", expected " + profile.sglang_version);
    require(text("sglang-kernel") == profile.kernel_version,
            "sglang-kernel " + text("sglang-kernel") + ", expected " + profile.kernel_version);
    require(text("plugin") == profile.plugin_version,
            std::string(kPluginPackage) + " " + text("plugin") + ", expected " +
                profile.plugin_version);
    const json plugins = probe.value("plugins", json::array());
    require(plugins.is_array() &&
                std::find(plugins.begin(), plugins.end(), kPluginEntryPoint) != plugins.end(),
            std::string("SGLang does not see the ") + kPluginEntryPoint + " plugin entry point");
    require(text("torch") == profile.torch_version,
            "torch " + text("torch") + ", expected " + profile.torch_version);
    require(text("hip") == profile.hip_version,
            "torch HIP " + text("hip") + ", expected " + profile.hip_version);
    require(probe.value("cuda", json()).is_null(), "torch is a CUDA build (" + text("cuda") + ")");
    require(probe.contains("cxx11_abi") && probe["cxx11_abi"].is_boolean() &&
                probe["cxx11_abi"].get<bool>() == profile.cxx11_abi,
            "torch C++11 ABI does not match the SGLang build");
    require(probe.contains("cuda_dists") && probe["cuda_dists"].is_array() &&
                probe["cuda_dists"].empty(),
            "CUDA packages installed: " + probe.value("cuda_dists", json::array()).dump());
    require(probe.value("aiter_core_prebuilt", false),
            "aiter has no prebuilt module_aiter_core; importing it would need a ROCm compiler");
    require(probe.value("aiter", false), "aiter is not importable");
    if (probe.contains("gpu_error")) {
        throw std::runtime_error("SGLang HIP initialization failed: " + text("gpu_error") +
                                 ". See LEMONADE_SGLANG_PROBE for device access and visibility.");
    }
    const std::string gpu = text("gpu");
    require(gpu.substr(0, gpu.find(':')) == profile.target,
            "torch sees GPU " + gpu + ", expected " + profile.target);
}

}  // namespace sglang
}  // namespace backends
}  // namespace lemon
