#pragma once

#include "lemon/backends/backend_descriptor.h"

namespace lemon {
namespace backends {
namespace sdcpp {

// The sdcpp backend descriptor (plain data). Header-only `inline const` so it
// links into both the lemonade CLI and lemond without a separate source file.
inline const BackendDescriptor descriptor = {
    /*recipe*/          "sd-cpp",
    /*display_name*/    "StableDiffusion.cpp",
#ifdef _WIN32
    /*binary*/          "sd-server.exe",
#else
    /*binary*/          "sd-server",
#endif
    /*config_section*/  "sdcpp",
    /*default_device*/  DEVICE_CPU,
    /*slot_policy*/     SlotPolicy::Standard,
    /*selectable_backend*/ true,
    /*uses_ctx_size*/   false,
    /*dynamic_models*/  false,
    /*options*/ {
        {"sd-cpp_backend", "--sdcpp", "", "BACKEND",
         "SD.cpp backend to use", "Stable Diffusion Options"},
        {"sd-cpp_device", "--sdcpp-device", "", "DEVICES",
         "GPU to use: ROCm0, CUDA1, Vulkan0, ... or a GPU's uuid or pci_bus_id from system-info; empty selects automatically", "Stable Diffusion Options"},
        {"sdcpp_args", "--sdcpp-args", "", "ARGS",
         "Custom arguments to pass to sd-server (must not conflict with managed args)", "Stable Diffusion Options"},
        {"steps", "", 20, "SIZE", "Number of diffusion steps", "Stable Diffusion Options"},
        {"cfg_scale", "", 7.0, "SIZE", "Classifier-free guidance scale", "Stable Diffusion Options"},
        {"width", "", 512, "SIZE", "Output image width", "Stable Diffusion Options"},
        {"height", "", 512, "SIZE", "Output image height", "Stable Diffusion Options"},
        {"sampling_method", "", "", "ARGS", "Sampling method", "Stable Diffusion Options"},
        {"flow_shift", "", 0.0, "SIZE", "Flow shift", "Stable Diffusion Options"},
        // sd-server generates a single frame unless told otherwise, and video
        // models need a few dozen before they animate rather than drift, so
        // this default is applied even when the model itself sets nothing.
        {"video_frames", "", 33, "SIZE", "Number of video frames", "Stable Diffusion Options"},
        {"fps", "", 16, "SIZE", "Video frames per second", "Stable Diffusion Options"},
        {"soft_pixel_cap", "", 0, "SIZE", "Largest output area, in pixels, that images/edits infers from the first reference image when size is omitted (0 = server default)", "Stable Diffusion Options", false},
    },
    /*support*/ {
        {"metal", BackendTier::Core, BackendFormat::Native, {"macos"}, {{"metal", {}}}, "Apple Silicon GPU"},
        {"cuda", BackendTier::Core, BackendFormat::Native, {"windows", "linux"},
         {{"nvidia_gpu", {"sm_75", "sm_80", "sm_86", "sm_89", "sm_90", "sm_100", "sm_120", "sm_121"}}}, "NVIDIA GPUs (Turing or newer)**"},
        {"vulkan", BackendTier::Core, BackendFormat::Native, {"windows", "linux"}, {{"cpu", {"x86_64"}}, {"amd_gpu", {}}, {"nvidia_gpu", {}}}, "Vulkan-capable GPUs"},
        {"rocm", BackendTier::Core, BackendFormat::Native, {"windows", "linux"},
         {{"amd_gpu", {"gfx1150", "gfx1151", "gfx1152", "gfx103X", "gfx110X", "gfx120X"}}}, "Supported AMD ROCm iGPU/dGPU families*"},
        {"cpu", BackendTier::Core, BackendFormat::Native, {"windows", "linux"}, {{"cpu", {"x86_64"}}}, "x86_64 CPU"},
    },
    /*about*/ {
        {"metal", {"stable-diffusion.cpp image generation accelerated by Metal on Apple Silicon GPUs.",
                   "leejet", "lemonade-sdk", "MIT", "https://github.com/leejet/stable-diffusion.cpp"}},
        {"cuda", {"stable-diffusion.cpp image generation on NVIDIA GPUs.",
                  "leejet", "lemonade-sdk", "MIT", "https://github.com/leejet/stable-diffusion.cpp"}},
        {"vulkan", {"Cross-platform stable-diffusion.cpp GPU runtime for most AMD and NVIDIA GPUs.",
                    "leejet", "lemonade-sdk", "MIT", "https://github.com/leejet/stable-diffusion.cpp"}},
        {"rocm", {"stable-diffusion.cpp specialized for AMD GPUs, built against ROCm from TheRock.",
                  "leejet", "lemonade-sdk", "MIT", "https://github.com/leejet/stable-diffusion.cpp"}},
        {"cpu", {"stable-diffusion.cpp on the CPU alone.",
                 "leejet", "lemonade-sdk", "MIT", "https://github.com/leejet/stable-diffusion.cpp"}},
    },
    /*supported_modes*/ {"image", "video"},
    /*required_checkpoints*/ {"main"},  // flux text_encoder+vae validated together in load()
    /*optional_checkpoints*/ {"text_encoder", "vae", "t5xxl", "high_noise_diffusion_model", "clip_vision",
                               "llm_vision", "embeddings_connectors", "audio_vae", "audio_encoder"},
    /*default_capabilities*/ {},
    /*web_display_name*/ "stable-diffusion.cpp",
    /*rocm_channels*/   {"stable"},
    /*exposes_prometheus_metrics*/ false,
    /*rocm_requires_cwsr_fix*/ true,
    /*version_policy*/  VersionPolicy::Exact,
    /*self_manages_downloads*/ false,
    /*takes_args*/      true,
    /*arg_variants*/    {"cpu", "rocm", "vulkan", "cuda"},
    /*bin_variants*/    {"cpu", "rocm", "vulkan", "cuda"},
    /*config_extra*/    {{"steps", 20}, {"cfg_scale", 7.0}, {"width", 512}, {"height", 512}},
};

}  // namespace sdcpp
}  // namespace backends
}  // namespace lemon
