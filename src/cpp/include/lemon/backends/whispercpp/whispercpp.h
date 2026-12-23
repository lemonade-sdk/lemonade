#pragma once

#include "lemon/backends/backend_descriptor.h"

namespace lemon {
namespace backends {
namespace whispercpp {

// The whispercpp backend descriptor (plain data). Header-only `inline const` so it
// links into both the lemonade CLI and lemond without a separate source file.
inline const BackendDescriptor descriptor = {
    /*recipe*/          "whispercpp",
    /*display_name*/    "Whisper.cpp",
#ifdef _WIN32
    /*binary*/          "whisper-server.exe",
#else
    /*binary*/          "whisper-server",
#endif
    /*config_section*/  "",  // defaults to recipe
    /*default_device*/  DEVICE_CPU,   // npu variant resolves to NPU + ExclusiveNpu via effective_*()
    /*slot_policy*/     SlotPolicy::Standard,
    /*selectable_backend*/ true,
    /*uses_ctx_size*/   false,
    /*dynamic_models*/  false,
    /*options*/ {
        {"whispercpp_backend", "--whispercpp", "", "BACKEND",
         "WhisperCpp backend to use", "Whisper.cpp Options"},
        {"whispercpp_args", "--whispercpp-args", "", "ARGS",
         "Custom arguments to pass to whisper-server", "Whisper.cpp Options"},
    },
    /*support*/ {
        {"npu", BackendTier::Core, BackendFormat::Native, {"windows"}, {{"amd_npu", {"XDNA2"}}}, "XDNA2 NPU"},
        {"metal", BackendTier::Core, BackendFormat::Native, {"macos"}, {{"metal", {}}}, "Apple Silicon GPU"},
        {"vulkan", BackendTier::Core, BackendFormat::Native, {"windows", "linux"}, {{"cpu", {"x86_64"}}, {"amd_gpu", {}}, {"intel_gpu", {"arc"}}}, "x86_64 CPU, AMD GPU, Intel Arc dGPU"},
        {"rocm", BackendTier::Core, BackendFormat::Native, {"windows", "linux"},
         {{"amd_gpu", {"gfx1150", "gfx1151", "gfx110X", "gfx120X"}}}, "Supported AMD ROCm iGPU/dGPU families*"},
        {"cpu", BackendTier::Core, BackendFormat::Native, {"windows", "linux"}, {{"cpu", {"x86_64"}}}, "x86_64 CPU"},
    },
    /*about*/ {
        {"npu", {"whisper.cpp with its encoder offloaded to the Ryzen AI NPU.",
                 "ggml-org", "lemonade-sdk", "MIT", "https://github.com/ggml-org/whisper.cpp"}},
        {"metal", {"whisper.cpp accelerated by Metal on Apple Silicon GPUs.",
                   "ggml-org", "lemonade-sdk", "MIT", "https://github.com/ggml-org/whisper.cpp"}},
        {"vulkan", {"Cross-platform whisper.cpp GPU runtime for most AMD and NVIDIA GPUs.",
                    "ggml-org", "lemonade-sdk", "MIT", "https://github.com/ggml-org/whisper.cpp"}},
        {"rocm", {"whisper.cpp specialized for AMD GPUs, built against ROCm from TheRock.",
                  "ggml-org", "lemonade-sdk", "MIT", "https://github.com/ggml-org/whisper.cpp"}},
        {"cpu", {"whisper.cpp on the CPU alone.",
                 "ggml-org", "lemonade-sdk", "MIT", "https://github.com/ggml-org/whisper.cpp"}},
    },
    /*supported_modes*/ {"transcription"},
    /*required_checkpoints*/ {"main"},  // npu_cache validated in load() (npu variant only)
    /*optional_checkpoints*/ {"npu_cache"},
    /*default_capabilities*/ {"realtime-transcription"},
    /*web_display_name*/ "whisper.cpp",
    /*rocm_channels*/   {},
    /*exposes_prometheus_metrics*/ false,
    /*rocm_requires_cwsr_fix*/ false,
    /*version_policy*/  VersionPolicy::Exact,
    /*self_manages_downloads*/ false,
    /*takes_args*/      true,
    /*arg_variants*/    {"cpu", "npu", "vulkan", "rocm"},
    /*bin_variants*/    {"cpu", "npu"},
    /*config_extra*/    nlohmann::json::object(),
};

}  // namespace whispercpp
}  // namespace backends
}  // namespace lemon
