#pragma once

#include <map>
#include <optional>
#include <string>
#include <utility>
#include <vector>
#include <nlohmann/json.hpp>
#include "lemon/model_types.h"
#include "lemon/recipe_backend_def.h"
#include "lemon/utils/container_manager.h"

namespace lemon {

// A single declarative configuration knob a backend exposes. The same list
// drives config.json defaults, CLI flag registration, and load-time option
// resolution, so they can never drift apart.
struct BackendOption {
    std::string name;                 // option key, e.g. "vllm_args"
    std::string cli_flag;             // CLI flag, e.g. "--vllm-args" ("" = not a CLI flag)
    nlohmann::json default_value;     // default value when the option is unset
    std::string type_name;            // "ARGS" | "SIZE" | "BACKEND" | "BOOL"
    std::string help;                 // CLI help text
    std::string group;                // CLI help group, e.g. "General Options"
    bool user_configurable = true;    // false = not a preference; clients should show no control
};

// How a backend shares the accelerator.
enum class SlotPolicy {
    Standard,      // counts toward the LRU slots, no device exclusivity (llamacpp, sd-cpp)
    ExclusiveNpu,  // evict ALL npu servers before loading (ryzenai-llm, whispercpp-npu)
    CoexistByType, // one per model type, evicts exclusive-npu peers (flm)
    ExclusiveHost, // shares the machine with no other local model, in either load order (halogen)
    Unmetered      // never counts toward slots, never auto-evicted (cloud)
};

// How an installed backend version is compared against the expected pin.
enum class VersionPolicy {
    Exact,    // installed must match the expected version
    AtLeast   // installed >= expected is acceptable (system-managed packages, e.g. flm)
};

// A container backend's image, and the device nodes and Linux permissions its
// container gets.
struct ContainerPolicy {
    std::string image;
    std::vector<std::string> devices;   // device nodes the container can open, e.g. "/dev/dri"
    std::vector<std::string> cap_add;   // capabilities given back after --cap-drop=all
    std::optional<utils::ContainerUser> user;  // nullopt when the image runs as root
    // Repositories the image was published under before, whose images an
    // older install may still hold.
    std::vector<std::string> former_images;
};

// What one backend is and where it comes from, shown to people choosing among
// backends. The author wrote the engine or fork; the publisher builds the
// artifact Lemonade installs, which is often someone else (llamacpp:rocm is
// ggml-org's code built by lemonade-sdk).
struct BackendAbout {
    std::string description;  // one or two sentences on what the backend is for
    std::string author;
    std::string publisher;
    std::string license;      // SPDX id or license name; "" when upstream declares none
    std::string project_url;  // the author's project, where its license file lives
};

inline const char* slot_policy_to_string(SlotPolicy p) {
    switch (p) {
        case SlotPolicy::Standard:      return "standard";
        case SlotPolicy::ExclusiveNpu:  return "exclusive_npu";
        case SlotPolicy::CoexistByType: return "coexist_by_type";
        case SlotPolicy::ExclusiveHost: return "exclusive_host";
        case SlotPolicy::Unmetered:     return "unmetered";
    }
    return "standard";
}

// Inverse of slot_policy_to_string(); nullopt for unrecognized names.
// The "slot_policy" recipe option (see BackendOption) is a per-load
// relaxation knob, not an identity switch: only the local-sharing policies
// are user-selectable. Identity policies (ExclusiveNpu, Unmetered) describe
// what a backend *is* and stay descriptor-owned.
inline std::optional<SlotPolicy> slot_policy_option_value(const std::string& name) {
    if (name == "standard")        return SlotPolicy::Standard;
    if (name == "coexist_by_type") return SlotPolicy::CoexistByType;
    if (name == "exclusive_host")  return SlotPolicy::ExclusiveHost;
    return std::nullopt;
}

// Plain data declaring *what a backend is*. This is the single object the
// registry, the CLI, /system-info, and the docs all read. Behavior lives in the
// paired WrappedServer subclass (see backend_registry.h for how they bind).
struct BackendDescriptor {
    std::string recipe;             // "vllm"
    std::string display_name;       // "vLLM ROCm"
    std::string binary;             // subprocess to launch/install ("" = none, e.g. cloud)
    std::string config_section;     // config.json section; defaults to recipe (sd-cpp -> "sdcpp")

    DeviceType default_device = DEVICE_GPU;           // default; override effective_device() if variant-dependent
    SlotPolicy slot_policy    = SlotPolicy::Standard; // default; override effective_slot_policy() if variant-dependent
    bool selectable_backend   = false;  // auto-creates "<recipe>_backend" option + "--<recipe>" flag
    bool uses_ctx_size        = false;  // opt in to the shared ctx_size option
    bool dynamic_models       = false;  // true = ops supply models at runtime (cloud, flm), not server_models.json

    std::vector<BackendOption>    options;                       // backend-specific knobs (common ones are automatic)
    std::vector<BackendSupport>   support;                       // which OS / GPU families it runs on ({} = no local gating)

    // One entry per backend named in `support`, keyed by that name.
    // BackendContractsTest fails a support row without one.
    std::map<std::string, BackendAbout> about;

    // Every deployment mode this backend can serve, most-default first. A model
    // whose labels name no mode falls back to supported_modes[0]; a model whose
    // labels name a mode absent from this list is refused at registration,
    // because the backend would fail the request at inference time.
    //
    // BackendModeContractTest asserts this list matches the capability
    // interfaces the paired server class actually implements.
    std::vector<std::string>      supported_modes{"chat"};

    std::vector<std::string>      required_checkpoints{"main"};  // unconditional files; conditional ones checked in load()
    // Additional accepted roles, including conditionally required files. This is
    // an authoring schema, not a promise of model or quantization compatibility.
    std::vector<std::string>      optional_checkpoints;

    // Non-mode labels stamped onto every model of this recipe. Capabilities
    // describe what a model additionally supports; they never change the mode it
    // deploys in.
    std::vector<std::string>      default_capabilities;

    // Editorial metadata for the generated docs (README support matrix, website).
    std::string web_display_name;   // name used on the docs website ("" = fall back to display_name)

    // ROCm release channels this backend publishes (e.g. {"stable","nightly"}).
    // Empty = the backend has no ROCm channels (its "rocm" build is a single
    // artifact). Drives the rocm-stable/rocm-nightly bin-key collapse and the
    // channel clamp (a requested channel not listed here falls back to the first).
    std::vector<std::string> rocm_channels;

    // True if the backend's subprocess exposes a Prometheus /metrics endpoint
    // that lemond should scrape and re-export (llama-server does).
    bool exposes_prometheus_metrics = false;

    // True if this backend's ROCm build requires the gfx1151 (Strix Halo) kernel
    // CWSR fix. Gates the availability/remediation check for the "rocm" backend.
    bool rocm_requires_cwsr_fix = false;

    // How the installed version is compared against the expected pin. Exact by
    // default; system-managed packages (flm) accept any version >= expected.
    VersionPolicy version_policy = VersionPolicy::Exact;

    // True if the backend pulls its own models on demand (flm self-pulls via its
    // CLI) rather than being pre-downloaded from Hugging Face by the router. Such
    // backends are skipped by the load-time auto-download path.
    bool self_manages_downloads = false;

    // --- config.json per-recipe defaults schema ---
    // The backend's section of config.json is derived from these fields, so a new
    // backend's defaults live in its descriptor instead of a hand-maintained
    // defaults.json block. (selectable_backend additionally emits `backend: "auto"`.)
    bool takes_args = false;                       // emits `args: ""`
    std::vector<std::string> arg_variants;         // each emits `<variant>_args: ""`
    std::vector<std::string> bin_variants;         // each emits `<variant>_bin: "builtin"`
    nlohmann::json config_extra = nlohmann::json::object();  // fixed extras (e.g. prefer_system, image defaults)

    // True if the backend streams the model from storage rather than loading it
    // fully resident (ds4 --ssd-streaming); changes how it is size-filtered (see
    // filter_for_host in model_manager.cpp).
    bool streams_model_from_storage = false;

    // The backends in `support` that run from an OCI image, keyed by backend name.
    std::map<std::string, ContainerPolicy> containers;

    // {mode, capabilities}: a mode from supported_modes this backend serves only
    // for models that also carry one of the capability labels, and the only mode
    // such a model may deploy in. Registration refuses the mode without one.
    std::vector<std::pair<std::string, std::vector<std::string>>> mode_capability_requirements;

    // The common subprocess launcher applies *_device selection via the
    // CUDA/ROCm/Vulkan visibility environment for this native GGML recipe.
    // Engines with native selection (llama.cpp, sd.cpp) keep their own path.
    bool common_gpu_visibility = false;

    // True if the backend's ROCm artifacts ship their own ROCm runtime, so its
    // rocm-stable channel must not install TheRock alongside it.
    bool rocm_bundles_runtime = false;

    // Re-exported backend metrics are named lemonade_<prefix>_<name>. Every backend scraped
    // before this field existed was published as lemonade_llamacpp_*, and dashboards query
    // those names, so the default keeps them.
    std::string prometheus_metrics_prefix = "llamacpp";

    const ContainerPolicy* container_for(const std::string& backend) const {
        auto it = containers.find(backend);
        return it == containers.end() ? nullptr : &it->second;
    }

    // The config.json section name for this backend, falling back to the recipe.
    std::string effective_config_section() const {
        return config_section.empty() ? recipe : config_section;
    }

    // Build this backend's config.json default section from the schema above.
    // Returns an empty object when the backend has no configurable section.
    nlohmann::json config_defaults() const {
        nlohmann::json block = nlohmann::json::object();
        if (selectable_backend) block["backend"] = "auto";
        if (takes_args) block["args"] = "";
        for (const auto& v : arg_variants) block[v + "_args"] = "";
        for (const auto& v : bin_variants) block[v + "_bin"] = "builtin";
        if (config_extra.is_object()) {
            for (auto it = config_extra.begin(); it != config_extra.end(); ++it) {
                block[it.key()] = it.value();
            }
        }
        return block;
    }
};

} // namespace lemon
