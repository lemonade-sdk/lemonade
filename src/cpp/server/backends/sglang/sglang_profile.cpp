#include "lemon/backends/sglang/sglang_profile.h"

#include <algorithm>

using json = nlohmann::json;

namespace lemon {
namespace backends {
namespace sglang {

const python_env::ProfileNaming& naming() {
    static const python_env::ProfileNaming names = {
        /*product*/    "SGLang",
        /*backend*/    "sglang:rocm",
        /*local_dir*/  "sglang-local",
        /*local_env*/  "LEMONADE_SGLANG_ROCM_PROFILE",
        /*build_hint*/ "an sglang-build wheel directory",
        /*guide_url*/  "https://lemonade-server.ai/docs/guide/configuration/sglang/",
    };
    return names;
}

const std::vector<std::string>& supported_targets() {
    static const std::vector<std::string> targets = {"gfx1151"};
    return targets;
}

Profile parse_profile(const json& j, bool local) {
    Profile profile;
    python_env::parse_locked_profile(naming(), j, local, supported_targets(), profile);
    profile.sglang_source = python_env::profile_string(naming(), j, "sglang_source", "profile");

    const json& expect = j["expect"];
    profile.sglang_version = python_env::profile_string(naming(), expect, "sglang", "expect");
    profile.kernel_version = python_env::profile_string(naming(), expect, "sglang-kernel", "expect");
    profile.hip_version = python_env::profile_string(naming(), expect, "hip", "expect");
    if (!expect.contains("cxx11_abi") || !expect["cxx11_abi"].is_boolean()) {
        python_env::fail_profile(naming(), "expect.cxx11_abi must be a boolean");
    }
    profile.cxx11_abi = expect["cxx11_abi"].get<bool>();
    // SGLang imports aiter.ops.shuffle at module scope on HIP, even with
    // SGLANG_USE_AITER=0, so an environment without it cannot start a server.
    if (!expect.contains("aiter") || !expect["aiter"].is_boolean() || !expect["aiter"].get<bool>()) {
        python_env::fail_profile(naming(), "expect.aiter must be true: SGLang imports aiter on ROCm");
    }

    python_env::require_wheel(naming(), profile, "sglang", profile.sglang_version);
    python_env::require_wheel(naming(), profile, "sglang-kernel", profile.kernel_version);
    if (!python_env::find_wheel(profile.packages, "aiter") &&
        !python_env::find_wheel(profile.packages, "amd-aiter")) {
        python_env::fail_profile(naming(), "missing required package aiter");
    }
    // Without the plugin, dense W4A16 checkpoints do not load on ROCm and the
    // gfx115x decode kernels are missing.
    const auto* plugin = python_env::find_wheel(profile.packages, kPluginPackage);
    if (!plugin) {
        python_env::fail_profile(naming(), std::string("missing required package ") + kPluginPackage);
    }
    profile.plugin_version = plugin->version;
    return profile;
}

ProfileChoice choose_profile(const json& resource, const std::string& target,
                             const std::string& local_profile_path) {
    return python_env::choose_profile<Profile>(naming(), resource, target, local_profile_path,
                                               parse_profile);
}

const std::string& probe_script() {
    static const std::string script = python_env::probe_script(kProbePrefix, R"PY(
import contextlib
import importlib.util
import io

result["sglang"] = dists.get("sglang")
result["sglang-kernel"] = dists.get("sglang-kernel")
result["plugin"] = dists.get("lemonade-sglang-rocm")
result["plugins"] = sorted(
    ep.name for ep in metadata.entry_points(group="sglang.srt.plugins")
)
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
)PY");
    return script;
}

std::optional<json> parse_probe_line(const std::string& line) {
    return python_env::parse_probe_line(kProbePrefix, line);
}

void check_probe(const json& probe, const Profile& profile) {
    const python_env::ProbeCheck check(naming(), probe);
    check.require_rocm_torch(profile);
    check.require_version("sglang", "sglang", profile.sglang_version);
    check.require_version("sglang-kernel", "sglang-kernel", profile.kernel_version);
    check.require_version("plugin", kPluginPackage, profile.plugin_version);
    const json plugins = probe.value("plugins", json::array());
    check.require(plugins.is_array() &&
                      std::find(plugins.begin(), plugins.end(), kPluginEntryPoint) != plugins.end(),
                  std::string("SGLang does not see the ") + kPluginEntryPoint + " plugin entry point");
    check.require_version("hip", "torch HIP", profile.hip_version);
    check.require(probe.contains("cxx11_abi") && probe["cxx11_abi"].is_boolean() &&
                      probe["cxx11_abi"].get<bool>() == profile.cxx11_abi,
                  "torch C++11 ABI does not match the SGLang build");
    check.require(probe.value("aiter_core_prebuilt", false),
                  "aiter has no prebuilt module_aiter_core; importing it would need a ROCm compiler");
    check.require(probe.value("aiter", false), "aiter is not importable");
    check.require_gpu(profile, "LEMONADE_SGLANG_PROBE");
}

}  // namespace sglang
}  // namespace backends
}  // namespace lemon
