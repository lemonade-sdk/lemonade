#pragma once

#include "lemon/backends/backend_descriptor.h"

namespace lemon {
namespace backends {
namespace vllm {

// The vllm backend descriptor (plain data). Header-only `inline const` so it
// links into both the lemonade CLI and lemond without a separate source file.
inline const BackendDescriptor descriptor = {
    /*recipe*/          "vllm",
    /*display_name*/    "vLLM ROCm",
    /*binary*/          "vllm-server",
    /*config_section*/  "",  // defaults to recipe
    /*default_device*/  DEVICE_GPU,
    /*slot_policy*/     SlotPolicy::Standard,
    /*selectable_backend*/ true,
    /*uses_ctx_size*/   true,
    /*dynamic_models*/  false,
    /*options*/ {
        {"vllm_backend", "--vllm", "", "BACKEND",
         "vLLM backend to use", "vLLM Options"},
        {"vllm_args", "--vllm-args", "", "ARGS",
         "Custom arguments to pass to vllm-server", "vLLM Options"},
    },
    /*support*/ {
        {"rocm", BackendTier::Experimental, BackendFormat::Python, {"linux"}, {{"amd_gpu", {"gfx1150", "gfx1151", "gfx110X", "gfx120X", "gfx942", "gfx950"}}}, "AMD ROCm iGPU/dGPU and Instinct (gfx1150, gfx1151, gfx110X, gfx120X, gfx942, gfx950)"},
        // Optional full-bundle Omni add-on, managed under the same vllm recipe.
        {"omni-rocm", BackendTier::Experimental, BackendFormat::Python, {"linux"}, {{"amd_gpu", {"gfx1151"}}}, "Strix Halo (Omni extension)"},
    },
    /*about*/ {
        {"rocm", {"vLLM, the high-throughput serving engine for batched requests, packaged with ROCm PyTorch.",
                  "vLLM project", "AMD", "Apache-2.0", "https://github.com/vllm-project/vllm"}},
        {"omni-rocm", {"vLLM with the Omni extension for multimodal inference and speech, packaged with ROCm PyTorch.",
                       "vLLM project", "Lemonade SDK", "Apache-2.0", "https://github.com/vllm-project/vllm-omni"}},
    },
    /*supported_modes*/ {"chat", "tts"},
    /*required_checkpoints*/ {"main"},
    /*default_capabilities*/ {},
    /*web_display_name*/ "",
    /*rocm_channels*/   {},  // single rocm artifact, no stable/nightly channels
    /*exposes_prometheus_metrics*/ false,
    /*rocm_requires_cwsr_fix*/ true,
    /*version_policy*/  VersionPolicy::Exact,
    /*self_manages_downloads*/ false,
    /*takes_args*/      true,
    /*arg_variants*/    {},
    /*bin_variants*/    {},
    /*config_extra*/    nlohmann::json::object(),
};

}  // namespace vllm
}  // namespace backends
}  // namespace lemon
