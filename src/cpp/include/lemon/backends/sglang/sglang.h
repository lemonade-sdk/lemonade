#pragma once

#include "lemon/backends/backend_descriptor.h"

namespace lemon {
namespace backends {
namespace sglang {

inline const BackendDescriptor descriptor = {
    /*recipe*/          "sglang",
    /*display_name*/    "SGLang ROCm",
    // The active-environment record python_env writes; the server process is
    // the environment's own Python interpreter.
    /*binary*/          "active.json",
    /*config_section*/  "",
    /*default_device*/  DEVICE_GPU,
    /*slot_policy*/     SlotPolicy::Standard,
    /*selectable_backend*/ true,
    /*uses_ctx_size*/   true,
    /*dynamic_models*/  false,
    /*options*/ {
        {"sglang_backend", "--sglang", "", "BACKEND",
         "SGLang backend to use", "SGLang Options"},
        {"sglang_args", "--sglang-args", "", "ARGS",
         "Custom arguments to pass to sglang.launch_server", "SGLang Options"},
        {"sglang_device", "--sglang-device", "", "DEVICES",
         "GPU to use: ROCm0, ... or a GPU's uuid or pci_bus_id from system-info; empty selects automatically",
         "SGLang Options"},
    },
    /*support*/ {
        {"rocm", BackendTier::Experimental, BackendFormat::Python, {"linux"}, {{"amd_gpu", {"gfx1151"}}}, "AMD Strix Halo iGPU (gfx1151)"},
    },
    /*about*/ {
        {"rocm", {"SGLang, an LLM serving engine with RadixAttention prefix caching, from experimental Lemonade ROCm wheels.",
                  "SGLang project", "lemonade-sdk", "Apache-2.0", "https://github.com/sgl-project/sglang"}},
    },
    /*supported_modes*/ {"chat"},
    /*required_checkpoints*/ {"main"},
    /*optional_checkpoints*/ {},
    /*default_capabilities*/ {},
    /*web_display_name*/ "",
    /*rocm_channels*/   {},
    /*exposes_prometheus_metrics*/ false,
    /*rocm_requires_cwsr_fix*/ true,
    /*version_policy*/  VersionPolicy::Exact,
    /*self_manages_downloads*/ false,
    /*takes_args*/      true,
    /*arg_variants*/    {},
    /*bin_variants*/    {},
    /*config_extra*/    nlohmann::json::object(),
    /*streams_model_from_storage*/ false,
    /*containers*/      {},
    /*mode_capability_requirements*/ {},
    /*common_gpu_visibility*/ false,
    /*rocm_bundles_runtime*/ true,
};

}  // namespace sglang
}  // namespace backends
}  // namespace lemon
