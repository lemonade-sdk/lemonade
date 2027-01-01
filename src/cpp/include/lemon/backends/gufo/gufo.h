#pragma once

#include "lemon/backends/backend_descriptor.h"

#include <set>
#include <string>

namespace lemon {
namespace backends {
namespace gufo {

// Arguments gufo_args must not carry: they would move the port out from under
// the proxy, rebind the host, rename the model the router forwards to, or swap
// the weights and drafts the model's checkpoints name.
inline const std::set<std::string>& reserved_custom_arg_flags() {
    static const std::set<std::string> kReserved = {
        "-m", "--model",
        "-c", "--context",
        "--mmproj",
        "--served-model-name",
        "--speculative", "--dflash-model", "--dspark-model", "--mtp-model",
        "-i", "--host",
        "-p", "--port",
        "--api-key",
    };
    return kReserved;
}

// Gufo is an inference engine with model-specific RDNA 3.5 kernels. It reads
// ordinary GGUFs for text models and the official safetensors checkpoint for
// its reranker, and runs only the few models it was written for, so they get
// their own recipe rather than a llamacpp backend.
inline const BackendDescriptor descriptor = {
    /*recipe*/          "gufo",
    /*display_name*/    "Gufo",
#ifdef _WIN32
    /*binary*/          "gufo.exe",
#else
    /*binary*/          "gufo",
#endif
    /*config_section*/  "",  // defaults to recipe
    /*default_device*/  DEVICE_GPU,
    /*slot_policy*/     SlotPolicy::Standard,
    /*selectable_backend*/ false,  // rocm is the only backend
    /*uses_ctx_size*/   true,
    /*dynamic_models*/  false,
    /*options*/ {
        {"gufo_args", "--gufo-args", "", "ARGS",
         "Custom arguments to pass to gufo serve", "Gufo Options"},
        {"parallel_requests", "--parallel-requests", 0, "SIZE",
         "Chat requests that run at the same time in total, each with the full context size (1-8; 0 = backend default, usually one); reload required",
         "Gufo Options"},
    },
    /*support*/ {
        {"rocm", BackendTier::Guest, BackendFormat::Container, {"linux"}, {{"amd_gpu", {"gfx1150", "gfx1151"}}}, "AMD Strix Halo and Strix Point"},
        {"rocm", BackendTier::Guest, BackendFormat::Native, {"windows"}, {{"amd_gpu", {"gfx1151"}}}, "AMD Strix Halo"},
    },
    /*about*/ {
        {"rocm", {"Open-source engine with model-specific RDNA 3.5 kernels, for a handful of top models.",
                  "Gufo (gufo-org)", "Gufo (gufo-org)", "MIT", "https://github.com/gufo-org/gufo"}},
    },
    /*supported_modes*/ {"chat", "reranking"},
    /*required_checkpoints*/ {"main"},
    /*optional_checkpoints*/ {"mmproj", "draft"},
    /*default_capabilities*/ {},
    /*web_display_name*/ "Gufo",
    /*rocm_channels*/   {},
    /*exposes_prometheus_metrics*/ true,
    /*rocm_requires_cwsr_fix*/ true,
    /*version_policy*/  VersionPolicy::Exact,
    /*self_manages_downloads*/ false,
    /*takes_args*/      true,
    /*arg_variants*/    {},
    /*bin_variants*/    {},
    /*config_extra*/    nlohmann::json::object(),
    /*streams_model_from_storage*/ false,
    // The release that publishes the image also attaches the Windows build, which
    // runs on the host.
    /*containers*/ {
#ifndef _WIN32
        {"rocm", {
            /*image*/   "ghcr.io/gufo-org/toolboxes/gufo-runtime",
            /*devices*/ {"/dev/dri", "/dev/kfd"},
            /*cap_add*/ {},
            /*user*/    lemon::utils::ContainerUser{1000, 1000},
            /*former_images*/ {"docker.io/kyuz0/amd-strix-halo-toolboxes"},
        }},
#endif
    },
};

}  // namespace gufo
}  // namespace backends
}  // namespace lemon
