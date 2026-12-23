#pragma once

#include "lemon/backends/backend_descriptor.h"

namespace lemon {
namespace backends {
namespace trellis {

inline const BackendDescriptor descriptor = {
    /*recipe*/          "trellis",
    /*display_name*/    "TRELLIS.2",
    /*binary*/          "trellis-server",
    /*config_section*/  "",
    /*default_device*/  DEVICE_GPU,
    /*slot_policy*/     SlotPolicy::Standard,
    /*selectable_backend*/ true,
    /*uses_ctx_size*/   false,
    /*dynamic_models*/  false,
    /*options*/ {
        {"trellis_device", "--trellis-device", "", "DEVICES",
         "GPU to use: ROCm0, CUDA1, ... or a GPU's uuid or pci_bus_id from system-info; auto selects automatically", "3D Generation Options"},
        {"trellis_backend", "--trellis", "", "BACKEND",
         "Trellis backend to use", "3D Generation Options"},
        {"trellis_args", "--trellis-args", "", "ARGS",
         "Custom arguments to pass to trellis-server", "3D Generation Options"},
    },
    /*support*/ {
        {"cuda12", BackendTier::Experimental, BackendFormat::Native, {"linux", "windows"}, {{"nvidia_gpu", {"sm_60", "sm_61", "sm_62", "sm_70", "sm_72"}}}, "NVIDIA Pascal/Volta GPUs (CUDA 12)"},
        {"cuda", BackendTier::Experimental, BackendFormat::Native, {"linux", "windows"}, {{"nvidia_gpu", {}}}, "NVIDIA GPUs"},
        {"vulkan", BackendTier::Experimental, BackendFormat::Native, {"linux", "windows"}, {{"cpu", {"x86_64"}}, {"amd_gpu", {}}, {"nvidia_gpu", {}}, {"intel_gpu", {"arc"}}}, "Vulkan-capable GPUs"},
        {"rocm", BackendTier::Experimental, BackendFormat::Native, {"linux", "windows"}, {{"amd_gpu", {"gfx1150", "gfx1151", "gfx1152", "gfx103X", "gfx110X", "gfx120X"}}}, "Supported AMD ROCm iGPU/dGPU families (ROCm via TheRock)"},
    },
    /*about*/ {
        {"cuda12", {"Microsoft's TRELLIS.2 image-to-3D pipeline in C++/GGML, built with CUDA 12 for older NVIDIA GPUs.",
                    "Piotr Wilkin (pwilkin)", "Piotr Wilkin (pwilkin)", "MIT", "https://github.com/pwilkin/trellis.cpp"}},
        {"cuda", {"Microsoft's TRELLIS.2 image-to-3D pipeline in C++/GGML, on NVIDIA GPUs.",
                  "Piotr Wilkin (pwilkin)", "Piotr Wilkin (pwilkin)", "MIT", "https://github.com/pwilkin/trellis.cpp"}},
        {"vulkan", {"Microsoft's TRELLIS.2 image-to-3D pipeline in C++/GGML, on Vulkan-capable GPUs.",
                    "Piotr Wilkin (pwilkin)", "Piotr Wilkin (pwilkin)", "MIT", "https://github.com/pwilkin/trellis.cpp"}},
        {"rocm", {"Microsoft's TRELLIS.2 image-to-3D pipeline in C++/GGML, specialized for AMD GPUs.",
                  "Piotr Wilkin (pwilkin)", "Piotr Wilkin (pwilkin)", "MIT", "https://github.com/pwilkin/trellis.cpp"}},
    },
    /*supported_modes*/ {"3d"},
    /*required_checkpoints*/ {"main"},
    /*optional_checkpoints*/ {},
    /*default_capabilities*/ {},
    /*web_display_name*/ "",
    /*rocm_channels*/   {"stable"},
    /*exposes_prometheus_metrics*/ false,
    /*rocm_requires_cwsr_fix*/ false,
    /*version_policy*/  VersionPolicy::Exact,
    /*self_manages_downloads*/ false,
    /*takes_args*/      true,
    /*arg_variants*/    {},
    /*bin_variants*/    {"vulkan", "rocm", "cuda", "cuda12"},
    /*config_extra*/    nlohmann::json::object(),
    /*streams_model_from_storage*/ false,
    /*containers*/      {},
    /*mode_capability_requirements*/ {},
    /*common_gpu_visibility*/ true,
};

}  // namespace trellis
}  // namespace backends
}  // namespace lemon
