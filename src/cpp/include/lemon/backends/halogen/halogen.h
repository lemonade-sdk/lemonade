#pragma once

#include "lemon/backends/backend_descriptor.h"

namespace lemon {
namespace backends {
namespace halogen {

// Halogen is Peonist's inference engine with hand-written gfx1151
// kernels. It serves each model as an HGN checkpoint beside its lookup table,
// from one image that picks the engine from the checkpoint, and takes its
// settings as HALOGEN_* environment variables rather than a command line.
inline const BackendDescriptor descriptor = {
    /*recipe*/          "halogen",
    /*display_name*/    "Halogen",
    /*binary*/          "",  // the image's entrypoint serves the model
    /*config_section*/  "",  // defaults to recipe
    /*default_device*/  DEVICE_GPU,
    // Halogen is built to own its machine: it sizes its KV pool from MemTotal,
    // and the free-memory readings everything else relies on count its pinned
    // weights as reclaimable cache.
    /*slot_policy*/     SlotPolicy::ExclusiveHost,
    /*selectable_backend*/ false,  // rocm is the only backend
    /*uses_ctx_size*/   true,
    /*dynamic_models*/  false,
    /*options*/ {
        // #4505: small Halogen checkpoints can fit next to other local servers;
        // let per-model options relax the recipe-wide exclusivity instead of
        // flipping the descriptor default for everyone.
        {"slot_policy", "", "exclusive_host",
         "ARGS",
         "Slot/eviction policy for this model: exclusive_host (default, owns the machine), "
         "standard (counts toward LRU slots), or coexist_by_type (one server per model type)",
         "Eviction", true},
    },
    /*support*/ {
        {"rocm", BackendTier::Guest, BackendFormat::Container, {"linux"}, {{"amd_gpu", {"gfx1151"}}}, /*device_summary*/ "AMD Strix Halo"},
    },
    /*about*/ {
        {"rocm", {"Strix Halo engine for AI agents, with kernels purpose-built for each model it runs.",
                  "Peonist (peonist-ai)", "Peonist (peonist-ai)", "halogen EULA (proprietary; free, including commercial use)",
                  "https://github.com/peonist-ai/halogen-flash-server"}},
    },
    /*supported_modes*/ {"chat"},
    /*required_checkpoints*/ {"main"},
    /*optional_checkpoints*/ {"lookup_table", "draft", "vision_tower", "chat_template", "generation_config", "merges", "tokenizer", "tokenizer_config", "vocab"},
    /*default_capabilities*/ {},
    /*web_display_name*/ "Halogen",
    /*rocm_channels*/   {},
    /*exposes_prometheus_metrics*/ false,
    /*rocm_requires_cwsr_fix*/ true,
    /*version_policy*/  VersionPolicy::Exact,
    /*self_manages_downloads*/ false,
    /*takes_args*/      false,
    /*arg_variants*/    {},
    /*bin_variants*/    {},
    /*config_extra*/    nlohmann::json::object(),
    // The HGN checkpoint is mapped read-only and registered with the GPU in
    // place, so what must fit in the GPU's pool is each model's
    // min_resident_gb, not the checkpoint's size.
    /*streams_model_from_storage*/ true,
    /*containers*/ {
        {"rocm", {
            /*image*/   "ghcr.io/peonist-ai/halogen-flash-server",
            /*devices*/ {"/dev/dri", "/dev/kfd"},
            /*cap_add*/ {},
        }},
    },
};

}  // namespace halogen
}  // namespace backends
}  // namespace lemon
