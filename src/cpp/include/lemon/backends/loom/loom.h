#pragma once

#include "lemon/backends/backend_descriptor.h"

#include <set>
#include <string>

namespace lemon {
namespace backends {
namespace loom {

// loom-serve takes the last occurrence of a flag, so a custom argument naming one
// of these would move the listener off the port Lemonade proxies to, expose it
// beyond loopback, or swap the bundle behind the router. A flagfile could carry
// any of them.
inline const std::set<std::string>& reserved_custom_arg_flags() {
    static const std::set<std::string> flags = {
        "--flagfile",
        "--model",
        "--listen",
        "--devices",
        "--preset",
    };
    return flags;
}

inline const BackendDescriptor descriptor = {
    /*recipe*/          "loom",
    /*display_name*/    "Loom",
    /*binary*/          "loom-serve",
    /*config_section*/  "",  // defaults to recipe
    /*default_device*/  DEVICE_GPU,
    /*slot_policy*/     SlotPolicy::Standard,
    /*selectable_backend*/ true,
    /*uses_ctx_size*/   false,  // the bundle's preset fixes the context capacity
    /*dynamic_models*/  false,
    /*options*/ {
        {"loom_backend", "--loom", "", "BACKEND",
         "Loom backend to use", "Loom Options"},
        {"loom_args", "--loom-args", "", "ARGS",
         "Custom arguments to pass to loom-serve", "Loom Options"},
        {"parallel_requests", "--parallel-requests", 0, "SIZE",
         "Chat requests that run at the same time in total, on an elastic KV pool (1-8; 0 = the card's setting); reload required",
         "Loom Options"},
    },
    /*support*/ {
        {"system", BackendTier::Experimental, BackendFormat::Native, {"linux"},
         {{"amd_gpu", {"gfx1103", "gfx1150", "gfx1151", "gfx1201"}}},
         "AMD Phoenix (gfx1103)"
         ", AMD Strix Point (gfx1150)"
         ", AMD Strix Halo (gfx1151)"
         ", Radeon gfx1201 32 GB (AI PRO R9700)"
         ", Radeon gfx1201 16 GB (RX 9070 XT, RX 9070)"
         },
        // gfx120X because Windows names the R9700 and RX 9070 by family only; load() turns
        // away the gfx1200 parts the family also covers.
        {"hrx", BackendTier::Experimental, BackendFormat::Native, {"windows", "linux"},
         {{"amd_gpu", {"gfx1103", "gfx1150", "gfx1151", "gfx120X"}}},
         "AMD Phoenix (gfx1103)"
         ", AMD Strix Point (gfx1150)"
         ", AMD Strix Halo (gfx1151)"
         ", Radeon gfx1201 32 GB (AI PRO R9700)"
         ", Radeon gfx1201 16 GB (RX 9070 XT, RX 9070)",
         {{"gfx1103", {/*os*/ {"windows", "linux"}, /*channels*/ {}}},
          {"gfx1150", {/*os*/ {"windows", "linux"}, /*channels*/ {}}},
          {"gfx1151", {/*os*/ {"windows", "linux"}, /*channels*/ {}}},
          {"gfx120X", {/*os*/ {"windows", "linux"}, /*channels*/ {}}},
          }},
    },
    /*about*/ {
        {"system", {"The loom-serve already installed on this Linux system, from a distribution package or your own build.",
                    "AMD Loom", "Your system", "Apache-2.0", "https://github.com/ROCm/hrx-system"}},
        {"hrx", {"AMD's experimental HRX Loom runtime, serving compiled Loom model bundles.",
                 "AMD Loom", "AMD Loom", "Apache-2.0", "https://github.com/ROCm/hrx-system"}},
    },
    /*supported_modes*/ {"chat"},
    /*required_checkpoints*/ {"main"},
    /*optional_checkpoints*/ {},
    /*default_capabilities*/ {},
    /*web_display_name*/ "",
    /*rocm_channels*/   {},
    /*exposes_prometheus_metrics*/ false,
    /*rocm_requires_cwsr_fix*/ false,
    /*version_policy*/  VersionPolicy::Exact,
    /*self_manages_downloads*/ true,  // a bundle pulls GGUFs from the repos its card pins
    /*takes_args*/      true,
    /*arg_variants*/    {},
    /*bin_variants*/    {"hrx"},
    /*config_extra*/    {{"prefer_system", true}},
};

}  // namespace loom
}  // namespace backends
}  // namespace lemon
