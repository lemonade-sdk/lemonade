#pragma once

#include <set>
#include <string>

#include "lemon/backends/backend_descriptor.h"

namespace lemon {
namespace backends {
namespace thenoise {

// Flags that thenoise_args may not carry, because Lemonade sets them itself.
inline const std::set<std::string>& reserved_custom_arg_flags() {
    static const std::set<std::string> flags = {
        "--dit", "--dit-low", "--text-encoder", "--vae", "--audio-vae", "--spatial-upscaler",
        "--text-projection", "--host", "--port", "--cache-dir", "--lora-dir", "--upscaler-dir",
    };
    return flags;
}

// The thenoise backend descriptor (plain data). Header-only `inline const` so it
// links into both the lemonade CLI and lemond without a separate source file.
inline const BackendDescriptor descriptor = {
    /*recipe*/          "thenoise",
    /*display_name*/    "TheNoise",
#ifdef _WIN32
    /*binary*/          "thenoise.bat",
#else
    /*binary*/          "thenoise",
#endif
    /*config_section*/  "thenoise",
    /*default_device*/  DEVICE_GPU,
    /*slot_policy*/     SlotPolicy::Standard,
    /*selectable_backend*/ true,
    /*uses_ctx_size*/   false,
    /*dynamic_models*/  false,
    /*options*/ {
        {"thenoise_backend", "--thenoise", "", "BACKEND",
         "TheNoise backend to use", "TheNoise Options"},
        {"thenoise_device", "--thenoise-device", "", "DEVICES",
         "GPU to use: ROCm0, CUDA1, ... or a GPU's uuid or pci_bus_id from system-info; empty selects automatically", "TheNoise Options"},
        {"thenoise_args", "--thenoise-args", "", "ARGS",
         "Custom arguments to pass to thenoise serve (must not conflict with managed args)", "TheNoise Options"},
        // Image generation defaults (recipe-level only, not CLI flags).
        {"steps", "", 20, "SIZE", "Number of denoising steps", "TheNoise Options"},
        {"cfg_scale", "", 7.0, "SIZE", "CFG scale (<= 1.0 disables CFG)", "TheNoise Options"},
        {"width", "", 512, "SIZE", "Output image width", "TheNoise Options"},
        {"height", "", 512, "SIZE", "Output image height", "TheNoise Options"},
        {"sampler", "", "", "ARGS", "Denoising solver (e.g. euler, er_sde, unipc)", "TheNoise Options"},
        // Mesh generation defaults; 0 leaves octree resolution to the model.
        {"octree_resolution", "", 0, "SIZE", "Mesh extraction grid resolution (8-768; 0 = model default)", "TheNoise Options"},
        {"triangles", "", 0.05, "SIZE", "Fraction of mesh triangles to retain (0.001-1.0)", "TheNoise Options"},
        // Shared defaults must match sd-cpp: RecipeOptions keys are global.
        // TheNoise forwards only stored overrides; otherwise use native defaults.
        {"video_frames", "", 33, "SIZE", "Number of video frames", "TheNoise Options"},
        {"fps", "", 16, "SIZE", "Video frames per second", "TheNoise Options"},
        {"flow_shift", "", 0.0, "SIZE", "Video flow shift (0 = model default)", "TheNoise Options"},
        {"negative_prompt", "", "", "ARGS", "Negative prompt", "TheNoise Options"},
        {"qwen_vae_enhance", "", false, "BOOL", "Nyquist notch post-filter (removes 2px grid artifacts)", "TheNoise Options"},
        {"film_grain", "", 0.0, "SIZE", "Film grain strength (0.0-10.0)", "TheNoise Options"},
        {"sharpening", "", 0.0, "SIZE", "RCAS sharpening strength (0.0-1.0)", "TheNoise Options"},
        {"lora_specs", "", "", "ARGS", "Comma-separated LoRA specs, e.g. \"style:0.8,sub/detail:0.5\"", "TheNoise Options"},
        {"optimizations", "", "", "ARGS", "Comma-separated lossy accelerations to permit, e.g. \"int8_attention,kv_cache\"; \"none\" computes everything exactly; empty uses the model defaults", "TheNoise Options"},
        {"soft_pixel_cap", "", 0, "SIZE", "Largest output area, in pixels, that images/edits infers from the first reference image when size is omitted (0 = server default)", "TheNoise Options", false},
    },
    /*support*/ {
        {"rocm", BackendTier::Core, BackendFormat::Python, {"linux", "windows"}, {{"amd_gpu", {"gfx103X", "gfx110X", "gfx120X", "gfx1150", "gfx1151", "gfx1152"}}}, "Supported AMD ROCm families"},
#if defined(__x86_64__) || defined(_M_X64) || defined(_M_AMD64)
        {"cuda", BackendTier::Experimental, BackendFormat::Python, {"linux", "windows"}, {{"nvidia_gpu", {}}}, "NVIDIA GPUs"},
#endif
    },
    /*about*/ {
        {"rocm", {"Lemonade's PyTorch image, video and 3D generation engine, tuned for AMD GPUs.",
                  "lemonade-sdk", "lemonade-sdk", "Apache-2.0", "https://github.com/lemonade-sdk/thenoise"}},
#if defined(__x86_64__) || defined(_M_X64) || defined(_M_AMD64)
        {"cuda", {"Lemonade's PyTorch image, video and 3D generation engine, on NVIDIA GPUs.",
                  "lemonade-sdk", "lemonade-sdk", "Apache-2.0", "https://github.com/lemonade-sdk/thenoise"}},
#endif
    },
    /*supported_modes*/ {"image", "video", "3d"},
    /*required_checkpoints*/ {"main"},  // Additional checkpoints depend on the deployment mode.
    /*optional_checkpoints*/ {"text_encoder", "vae", "dit_low", "audio_vae", "spatial_upscaler", "text_projection"},
    /*default_capabilities*/ {},
    /*web_display_name*/ "thenoise",
    /*rocm_channels*/   {},  // single rocm artifact, no stable/nightly channels
    /*exposes_prometheus_metrics*/ false,
    /*rocm_requires_cwsr_fix*/ true,
    /*version_policy*/  VersionPolicy::Exact,
    /*self_manages_downloads*/ false,
    /*takes_args*/      true,
    /*arg_variants*/    {"rocm", "cuda"},
    /*bin_variants*/    {"rocm", "cuda"},
    /*config_extra*/    {{"lora_dir", ""}, {"upscaler_dir", ""}},
};

}  // namespace thenoise
}  // namespace backends
}  // namespace lemon
