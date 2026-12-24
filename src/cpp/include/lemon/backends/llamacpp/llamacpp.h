#pragma once

#include "lemon/backends/backend_descriptor.h"

namespace lemon {
namespace backends {
namespace llamacpp {

// The llamacpp backend descriptor (plain data). Header-only `inline const` so it
// links into both the lemonade CLI and lemond without a separate source file.
inline const BackendDescriptor descriptor = {
    /*recipe*/          "llamacpp",
    /*display_name*/    "Llama.cpp GPU",
#ifdef _WIN32
    /*binary*/          "llama-server.exe",
#else
    /*binary*/          "llama-server",
#endif
    /*config_section*/  "",  // defaults to recipe
    /*default_device*/  DEVICE_GPU,   // cpu/system variants resolve to CPU via effective_device()
    /*slot_policy*/     SlotPolicy::Standard,
    /*selectable_backend*/ true,
    /*uses_ctx_size*/   true,
    /*dynamic_models*/  false,
    /*options*/ {
        {"llamacpp_backend", "--llamacpp", "", "BACKEND",
         "LlamaCpp backend to use", "Llama.cpp Backend Options"},
        {"llamacpp_device", "--llamacpp-device", "", "DEVICES",
         "Comma-separated list of accelerator devices to use (e.g. Vulkan0)", "Llama.cpp Backend Options"},
        {"llamacpp_args", "--llamacpp-args", "", "ARGS",
         "Custom arguments to pass to llama-server", "Llama.cpp Backend Options"},
        {"parallel_requests", "--parallel-requests", 0, "SIZE",
         "Chat requests that run at the same time in total, each with the full context size (1-8; 0 = backend default, usually one); reload required",
         "Llama.cpp Backend Options"},
    },
    /*support*/ {
        {"system", BackendTier::Core, BackendFormat::Native, {"linux"}, {{"cpu", {"x86_64", "arm64"}}}, "x86_64/ARM64 CPU, GPU"},
        {"metal", BackendTier::Core, BackendFormat::Native, {"macos"}, {{"metal", {}}}, "Apple Silicon GPU"},
        {"cuda", BackendTier::Core, BackendFormat::Native, {"windows", "linux"},
         {{"nvidia_gpu", {"sm_75", "sm_80", "sm_86", "sm_89", "sm_90", "sm_100", "sm_120", "sm_121"}}}, "NVIDIA GPUs (Turing or newer)**"},
        {"vulkan", BackendTier::Core, BackendFormat::Native, {"windows", "linux"}, {{"cpu", {"x86_64", "arm64"}}, {"amd_gpu", {}}, {"intel_gpu", {"arc"}}}, "x86_64 CPU, AMD iGPU, AMD dGPU, Intel Arc dGPU; ARM64 CPU/GPU (Linux)",
         {}, /*excluded_families*/ {{"amd_gpu", {"gfx950"}}}},
        {"rocm", BackendTier::Core, BackendFormat::Native, {"windows", "linux"},
         {{"amd_gpu", {"gfx103X", "gfx110X", "gfx1150", "gfx1151", "gfx1152", "gfx120X", "gfx908", "gfx90a", "gfx942", "gfx950"}}}, "AMD GPUs supported by ROCm",
         // CDNA arches (gfx908, gfx90a, gfx942) lack Windows ROCm binaries; gfx950
         // additionally lacks a nightly-channel asset.
         {{"gfx950", {/*os*/ {"linux"}, /*channels*/ {"stable"}}},
          {"gfx908", {/*os*/ {"linux"}, /*channels*/ {}}},
          {"gfx90a", {/*os*/ {"linux"}, /*channels*/ {}}},
          {"gfx942", {/*os*/ {"linux"}, /*channels*/ {}}}}},
        {"cpu", BackendTier::Core, BackendFormat::Native, {"windows", "linux"}, {{"cpu", {"x86_64", "arm64"}}}, "x86_64 CPU; ARM64 CPU (Linux)"},
        {"nathanw", BackendTier::Guest, BackendFormat::Container, {"linux"}, {{"amd_gpu", {"gfx1151"}}}, "AMD Strix Halo (Vulkan performance fork)"},
        {"halobox", BackendTier::Guest, BackendFormat::Container, {"linux"}, {{"amd_gpu", {"gfx1151"}}}, "AMD Strix Halo (Halo Box ROCm fork)"},
    },
    /*about*/ {
        {"system", {"The llama-server already installed on this Linux system, from a distribution package or your own build.",
                    "ggml-org", "Your system", "MIT", "https://github.com/ggml-org/llama.cpp"}},
        {"metal", {"Upstream llama.cpp accelerated by Metal on Apple Silicon GPUs.",
                   "ggml-org", "ggml-org", "MIT", "https://github.com/ggml-org/llama.cpp"}},
        {"cuda", {"llama.cpp built for each NVIDIA compute capability, with the CUDA runtime bundled.",
                  "ggml-org", "lemonade-sdk", "MIT", "https://github.com/ggml-org/llama.cpp"}},
        {"vulkan", {"Cross-platform GPU runtime that runs on most AMD, NVIDIA, Intel and ARM GPUs.",
                    "ggml-org", "ggml-org", "MIT", "https://github.com/ggml-org/llama.cpp"}},
        {"rocm", {"GPU runtime specialized for AMD GPUs, built against ROCm from TheRock.",
                  "ggml-org", "lemonade-sdk", "MIT", "https://github.com/ggml-org/llama.cpp"}},
        {"cpu", {"Uses only the CPU for inference.",
                 "ggml-org", "ggml-org", "MIT", "https://github.com/ggml-org/llama.cpp"}},
        {"nathanw", {"llama.cpp fork tuned for Strix Halo's Vulkan driver, with faster flash attention, quantized KV cache and MoE prefill.",
                     "NathanW (Nathanw1014)", "Donato Capitella (kyuz0)", "MIT",
                     "https://github.com/Nathanw1014/llama.cpp/tree/strix-halo-vulkan"}},
        {"halobox", {"Halo Box's community llama.cpp fork for Strix Halo, built against a custom ROCm runtime.",
                     "Halo Box (halo-box)", "Donato Capitella (kyuz0)", "MIT",
                     "https://github.com/halo-box/strix-llama.cpp"}},
    },
    /*supported_modes*/ {"chat", "embeddings", "reranking", "classification"},
    /*required_checkpoints*/ {"main"},
    /*optional_checkpoints*/ {"mmproj", "draft", "lora", "rulehead"},
    /*default_capabilities*/ {},
    /*web_display_name*/ "llama.cpp GPU",
    /*rocm_channels*/   {"stable", "nightly"},
    /*exposes_prometheus_metrics*/ true,
    /*rocm_requires_cwsr_fix*/ true,
    /*version_policy*/  VersionPolicy::Exact,
    /*self_manages_downloads*/ false,
    /*takes_args*/      true,
    /*arg_variants*/    {"rocm", "vulkan", "cuda", "cpu"},
    /*bin_variants*/    {"rocm", "vulkan", "cuda", "cpu"},
    /*config_extra*/    {{"prefer_system", true}},
    /*streams_model_from_storage*/ false,
    /*containers*/ {
        {"nathanw", {
            /*image*/   "docker.io/kyuz0/amd-strix-halo-toolboxes",
            /*devices*/ {"/dev/dri"},
            /*cap_add*/ {},
        }},
        {"halobox", {
            /*image*/   "docker.io/kyuz0/amd-strix-halo-toolboxes",
            /*devices*/ {"/dev/dri", "/dev/kfd"},
            /*cap_add*/ {},
        }},
    },
    // see ISystemOneServer and llamacpp_rulehead.h
    /*mode_capability_requirements*/ {{"classification", {"systemone", "zero-shot"}}},
};

}  // namespace llamacpp
}  // namespace backends
}  // namespace lemon
