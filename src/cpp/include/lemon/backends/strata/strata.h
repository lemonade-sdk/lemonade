#pragma once

#include "lemon/backends/backend_descriptor.h"

namespace lemon {
namespace backends {
namespace strata {

inline const BackendDescriptor descriptor = {
    /*recipe*/ "strata",
    /*display_name*/ "Strata",
    /*binary*/ "strata",
    /*config_section*/ "strata",
    /*default_device*/ DEVICE_GPU,
    /*slot_policy*/ SlotPolicy::Standard,
    /*selectable_backend*/ true,
    /*uses_ctx_size*/ true,
    /*dynamic_models*/ false,
    /*options*/ {
        {"strata_backend", "--strata", "", "BACKEND",
         "Strata backend to use", "Strata Options"},
        {"strata_parallel", "--strata-parallel", 1, "SIZE",
         "Concurrent Strata slots (1-8); each slot allocates its own context", "Strata Options"},
        {"strata_args", "--strata-args", "", "ARGS",
         "Additional Strata engine arguments; model, context and serving mode are managed by Lemonade",
         "Strata Options"},
    },
    /*support*/ {
        {"cuda", BackendTier::Experimental, BackendFormat::Python, {"linux", "windows"},
         {{"nvidia_gpu", {"sm_75", "sm_86", "sm_89", "sm_120"}}},
         "NVIDIA Turing and newer"},
        {"rocm", BackendTier::Experimental, BackendFormat::Python, {"linux", "windows"},
         {{"amd_gpu", {"gfx1030", "gfx1031", "gfx1100", "gfx1101", "gfx1102", "gfx1151",
                       "gfx1200", "gfx1201"}}},
         "AMD RX 6000/7000/9000, AI PRO R9700, Strix Halo"},
        {"sycl", BackendTier::Experimental, BackendFormat::Python, {"linux"},
         {{"intel_gpu", {"arc"}}}, "Intel Arc A/B"},
        {"cuda", BackendTier::Experimental, BackendFormat::Python, {"linux"},
         {{"nvidia_gpu", {"sm_121"}}}, "NVIDIA GB10"},
        {"metal", BackendTier::Experimental, BackendFormat::Python, {"macos"},
         {{"metal", {}}}, "Apple Silicon"},
    },
    /*about*/ {
        {"cuda", {"Strata's Qwen inference engine with its bundled Python HTTP server.",
                  "Niko1221", "Niko1221", "MIT", "https://github.com/Niko1221/Strata"}},
        {"rocm", {"Strata's Qwen inference engine with its bundled Python HTTP server.",
                  "Niko1221", "Niko1221", "MIT", "https://github.com/Niko1221/Strata"}},
        {"sycl", {"Strata's MoE inference engine for Intel Arc.",
                  "Niko1221", "Niko1221", "MIT", "https://github.com/Niko1221/Strata"}},
        {"metal", {"Strata's Qwen inference engine for Apple Silicon.",
                   "Niko1221", "Niko1221", "MIT", "https://github.com/Niko1221/Strata"}},
    },
    /*supported_modes*/ {"chat"},
    /*required_checkpoints*/ {"main"},
    /*optional_checkpoints*/ {"shard_2", "shard_3", "shard_4", "shard_5", "shard_6", "dense", "ple", "embd",
                              "vision"},
    /*default_capabilities*/ {},
    /*web_display_name*/ "Strata",
    /*rocm_channels*/ {},
    /*exposes_prometheus_metrics*/ false,
    /*rocm_requires_cwsr_fix*/ false,
    /*version_policy*/ VersionPolicy::Exact,
    /*self_manages_downloads*/ false,
    /*takes_args*/ true,
    /*arg_variants*/ {},
    /*bin_variants*/ {"cuda", "rocm", "sycl", "metal"},
    /*config_extra*/ {{"parallel", 1}},
    /*streams_model_from_storage*/ true,
};

}  // namespace strata
}  // namespace backends
}  // namespace lemon
