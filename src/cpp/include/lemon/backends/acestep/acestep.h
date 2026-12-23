#pragma once

#include "lemon/backends/backend_descriptor.h"

namespace lemon {
namespace backends {
namespace acestep {

// ACE-Step music generation, wrapped via its resident ace-server (an async job
// API). Serves the /audio/generations capability.
inline const BackendDescriptor descriptor = {
    /*recipe*/          "acestep",
    /*display_name*/    "ACE-Step",
    /*binary*/          "ace-server",
    /*config_section*/  "",  // defaults to recipe
    /*default_device*/  DEVICE_GPU,
    /*slot_policy*/     SlotPolicy::Standard,
    /*selectable_backend*/ true,
    /*uses_ctx_size*/   false,
    /*dynamic_models*/  false,
    /*options*/ {
        {"acestep_device", "--acestep-device", "", "DEVICES",
         "GPU to use: ROCm0, CUDA1, ... or a GPU's uuid or pci_bus_id from system-info; auto selects automatically", "Audio Generation Options"},
        {"acestep_backend", "--acestep", "", "BACKEND",
         "ACE-Step backend to use", "Audio Generation Options"},
    },
    /*support*/ {
        {"cuda", BackendTier::Experimental, BackendFormat::Native, {"linux", "windows"}, {{"nvidia_gpu", {}}}, "NVIDIA GPUs"},
        {"vulkan", BackendTier::Experimental, BackendFormat::Native, {"linux", "windows"}, {{"cpu", {"x86_64"}}, {"amd_gpu", {}}, {"nvidia_gpu", {}}, {"intel_gpu", {"arc"}}}, "Vulkan-capable GPUs"},
        {"rocm", BackendTier::Experimental, BackendFormat::Native, {"linux", "windows"}, {{"amd_gpu", {"gfx1150", "gfx1151", "gfx1152", "gfx103X", "gfx110X", "gfx120X"}}}, "Supported AMD ROCm iGPU/dGPU families (ROCm via TheRock)"},
    },
    /*about*/ {
        {"cuda", {"ACE-Step 1.5 music generation in C++/GGML, on NVIDIA GPUs.",
                  "ServeurpersoCom (acestep.cpp)", "Piotr Wilkin (pwilkin)", "MIT",
                  "https://github.com/ServeurpersoCom/acestep.cpp"}},
        {"vulkan", {"ACE-Step 1.5 music generation in C++/GGML, on Vulkan-capable GPUs.",
                    "ServeurpersoCom (acestep.cpp)", "Piotr Wilkin (pwilkin)", "MIT",
                    "https://github.com/ServeurpersoCom/acestep.cpp"}},
        {"rocm", {"ACE-Step 1.5 music generation in C++/GGML, specialized for AMD GPUs.",
                  "ServeurpersoCom (acestep.cpp)", "Piotr Wilkin (pwilkin)", "MIT",
                  "https://github.com/ServeurpersoCom/acestep.cpp"}},
    },
    /*supported_modes*/ {"audio-generation"},
    /*required_checkpoints*/ {"main"},
    /*optional_checkpoints*/ {"lm", "text_encoder", "vae"},
    /*default_capabilities*/ {},
    /*web_display_name*/ "",
    /*rocm_channels*/   {"stable"},
    /*exposes_prometheus_metrics*/ false,
    /*rocm_requires_cwsr_fix*/ false,
    /*version_policy*/  VersionPolicy::Exact,
    /*self_manages_downloads*/ false,
    /*takes_args*/      false,
    /*arg_variants*/    {},
    /*bin_variants*/    {"vulkan", "rocm", "cuda"},
    /*config_extra*/    nlohmann::json::object(),
    /*streams_model_from_storage*/ false,
    /*containers*/      {},
    /*mode_capability_requirements*/ {},
    /*common_gpu_visibility*/ true,
};

}  // namespace acestep
}  // namespace backends
}  // namespace lemon
