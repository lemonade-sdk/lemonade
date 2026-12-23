// Proves each backend descriptor's declared `supported_modes` matches the
// capability interfaces its server class actually implements. A descriptor that
// advertises a mode with no code behind it would register models that fail at
// inference time with an unsupported-capability error.

#include "backend_capabilities_generated.h"
#include "lemon/backends/backend_descriptor_registry.h"
#include "lemon/model_types.h"
#include "lemon/npu_model_variants.h"
#include "lemon/server_capabilities.h"

#include <algorithm>
#include <cstdio>
#include <fstream>
#include <map>
#include <nlohmann/json.hpp>
#include <set>
#include <string>
#include <vector>

using lemon::ModelType;
using lemon::deployment_mode_of;

namespace {

int failures = 0;

void check(const std::string& what, bool ok) {
    std::printf("%s %s\n", ok ? "PASS" : "FAIL", what.c_str());
    if (!ok) ++failures;
}

// Each capability interface that names a deployment mode, and the label it maps
// to. ICompletionServer is deliberately absent: WrappedServer inherits it and
// gives every backend an "unsupported capability" default, so `chat` cannot be
// derived from the type system. It is checked separately below.
const std::vector<std::pair<uint32_t, std::string>> kModeInterfaces = {
    {lemon::CAP_EMBEDDINGS, "embeddings"},
    {lemon::CAP_RERANKING, "reranking"},
    {lemon::CAP_TRANSCRIPTION, "transcription"},
    {lemon::CAP_TTS, "tts"},
    {lemon::CAP_CLASSIFICATION, "classification"},
    {lemon::CAP_IMAGE, "image"},
    {lemon::CAP_AUDIO_GENERATION, "audio-generation"},
    {lemon::CAP_MODEL_3D, "3d"},
};

// Capabilities that name no deployment mode, so kModeInterfaces omits them by
// design rather than by oversight. Streaming transcription is a transport
// detail of the transcription mode, not a mode of its own.
constexpr uint32_t kNonModeCapabilities = lemon::CAP_STREAMING_TRANSCRIPTION |
                                          lemon::CAP_UPSCALE;

// Serving one of these means a single fixed modality, which rules out chat.
// Transcription is absent because a backend can serve it alongside chat. Defined
// by subtraction so a newly added media capability is exclusive until someone
// deliberately lists it as chat-compatible.
constexpr uint32_t kChatCompatible = lemon::CAP_EMBEDDINGS | lemon::CAP_RERANKING |
                                     lemon::CAP_TRANSCRIPTION |
                                     lemon::CAP_STREAMING_TRANSCRIPTION;
constexpr uint32_t kExclusiveModalities = lemon::CAP_ALL & ~kChatCompatible;

std::string join(const std::vector<std::string>& items) {
    std::string out;
    for (const auto& item : items) {
        if (!out.empty()) out += ", ";
        out += item;
    }
    return out.empty() ? "(none)" : out;
}


void check_sd_catalog(const nlohmann::json& models) {
    using Catalog = std::map<std::string, std::string>;
    auto resolve = [&](const std::string& family, int klein_steps) {
        auto selected = models;
        lemon::select_npu_variants(selected, family);
        Catalog result;
        for (const auto& [name, entry] : selected.items()) {
            if (entry.value("recipe", "") != "ryzenai-sd") continue;
            result[name] = entry.at("checkpoint").get<std::string>();
            check(name + " has no unresolved variants", !entry.contains("npu_variants"));
        }
        check("GPU models unchanged", selected.at("SD-Turbo") == models.at("SD-Turbo"));
        if (klein_steps) {
            const auto& defaults = selected.at("FLUX.2-Klein-NPU").at("image_defaults");
            check(family + " FLUX.2 defaults", defaults.at("steps") == klein_steps &&
                  defaults.at("cfg_scale") == 0 && defaults.at("width") == 1024 &&
                  defaults.at("height") == 1024);
        }
        return result;
    };
    check("STX/KRK SD packages", resolve("XDNA2", 20) == Catalog{
        {"SD-Turbo-NPU", "amd/sd-turbo-amdnpu-onnx"},
        {"SDXL-Turbo-NPU", "amd/sdxl-turbo-amdnpu-onnx"},
        {"SDXL-Base-NPU", "amd/sdxl-base-amdnpu-onnx"},
        {"FLUX.1-Schnell-NPU", "amd/FLUX.1-schnell-amdnpu-onnx"},
        {"FLUX.2-Klein-NPU", "amd/FLUX.2-klein-amdnpu-onnx"},
    });
    check("Medusa SD packages", resolve("XDNA3", 4) == Catalog{
        {"SDXL-Turbo-NPU", "amd/sdxl-turbo_m1.0_npu"},
        {"SDXL-Base-NPU", "amd/sdxl-base_m1.0_npu"},
        {"FLUX.1-Schnell-NPU", "amd/FLUX.1-schnell_m1.0_npu"},
        {"FLUX.2-Klein-NPU", "amd/FLUX.2-klein-4B_m1.0_npu"},
        {"SD-1.5-NPU", "amd/stable-diffusion-1.5_m1.0_npu"},
        {"SSD-1B-NPU", "amd/SSD-1B_m1.0_npu"},
        {"DreamShaper-XL-Lightning-NPU", "amd/dreamshaper-xl-lightning_m1.0_npu"},
        {"Segmind-Vega-NPU", "amd/segmind-vega_m1.0_npu"},
        {"Playground-v2.5-NPU", "amd/playground-v2.5-1024px-aesthetic_m1.0_npu"},
    });
    check("unrecognized NPU cannot fall back to STX", resolve("", 0).empty());
}

void check_server_model_registry() {
    std::ifstream input(SERVER_MODELS_JSON_PATH);
    if (!input.good()) {
        check("server_models.json is readable", false);
        return;
    }

    const nlohmann::json models = nlohmann::json::parse(input, nullptr, false);
    if (!models.is_object()) {
        check("server_models.json is a JSON object", false);
        return;
    }

    const int failures_before = failures;
    for (const auto& [name, entry] : models.items()) {
        if (!entry.is_object()) {
            check(name + ": registry entry is an object", false);
            continue;
        }

        std::vector<std::string> labels;
        bool labels_valid = entry.contains("labels") && entry["labels"].is_array();
        if (labels_valid) {
            for (const auto& label : entry["labels"]) {
                if (!label.is_string()) {
                    labels_valid = false;
                    continue;
                }
                labels.push_back(label.get<std::string>());
            }
        }
        if (!labels_valid) {
            check(name + ": labels are a string array", false);
        }

        ModelType resolved = ModelType::LLM;
        const bool has_mode = lemon::find_deployment_mode(labels, resolved);
        if (!has_mode) {
            check(name + ": declares a deployment mode", false);
        }

        std::set<ModelType> declared_modes;
        for (const auto& label : labels) {
            ModelType mode = ModelType::LLM;
            if (deployment_mode_of(label, mode)) {
                declared_modes.insert(mode);
            }
        }
        if (has_mode && declared_modes.size() != 1) {
            check(name + ": deployment mode is unambiguous", false);
        }

        const std::string recipe = entry.value("recipe", std::string());
        const std::string illegal =
            lemon::backends::illegal_deployment_labels(labels, recipe);
        if (!illegal.empty()) {
            check(name + ": " + illegal, false);
        }
    }

    if (failures == failures_before) {
        check("server_models.json matches the deployment-mode/backend contract", true);
        check_sd_catalog(models);
    }
}

} // namespace

int main() {
    const auto entries = lemon::backends::all_backend_capabilities();
    check("registry exposes at least one backend", !entries.empty());

    // A capability added to the enum but classified nowhere would otherwise make
    // the mode contract quietly stop covering it.
    uint32_t classified = kNonModeCapabilities;
    for (const auto& [flag, mode] : kModeInterfaces) classified |= flag;
    check("every declared capability is classified as a mode or a non-mode",
          classified == lemon::CAP_ALL);

    for (const auto& entry : entries) {
        const lemon::BackendDescriptor& desc = *entry.descriptor;
        const std::string& recipe = desc.recipe;
        const std::set<std::string> declared(desc.supported_modes.begin(),
                                             desc.supported_modes.end());

        check(recipe + ": declares at least one mode", !desc.supported_modes.empty());
        check(recipe + ": declares no duplicate modes",
              declared.size() == desc.supported_modes.size());

        // Every declared mode must be a label find_deployment_mode() recognizes,
        // since these strings are compared against model labels verbatim.
        for (const auto& mode : desc.supported_modes) {
            ModelType type = ModelType::LLM;
            check(recipe + ": '" + mode + "' is a known deployment-mode label",
                  deployment_mode_of(mode, type));
        }

        // The contract: declared modes and implemented interfaces agree, in both
        // directions, for every mode the type system can see.
        for (const auto& [flag, mode] : kModeInterfaces) {
            const bool implemented = (entry.capabilities & flag) != 0;
            const bool advertised = declared.count(mode) != 0;
            check(recipe + ": '" + mode + "' " +
                      (implemented ? "implemented" : "not implemented") + " and " +
                      (advertised ? "declared" : "not declared") + " agree",
                  implemented == advertised);
        }

        // `chat` is the one mode with no interface of its own. What is still
        // checkable: a backend locked to a fixed non-chat modality must not
        // claim it.
        if (declared.count("chat") != 0) {
            check(recipe + ": declares 'chat' and implements no exclusive modality",
                  (entry.capabilities & kExclusiveModalities) == 0);
        }

        // Every mode has a human-readable name, so a new one cannot reach the
        // generated docs as a blank cell.
        check(recipe + ": default mode has a display name",
              !lemon::backends::modality_display_for(desc).empty());

        // Capability labels are not modes; stamping one must never change the
        // mode a bare model of this recipe resolves to.
        for (const auto& capability : desc.default_capabilities) {
            ModelType type = ModelType::LLM;
            check(recipe + ": capability '" + capability + "' is not a deployment mode",
                  !deployment_mode_of(capability, type));
        }

        std::printf("     %s: modes [%s] capabilities [%s]\n", recipe.c_str(),
                    join(desc.supported_modes).c_str(),
                    join(desc.default_capabilities).c_str());
    }

    const std::set<std::string> upscale_recipes = {"sd-cpp", "thenoise"};
    for (const auto& entry : entries) {
        const bool implements_upscale = (entry.capabilities & lemon::CAP_UPSCALE) != 0;
        const bool expects_upscale = upscale_recipes.count(entry.descriptor->recipe) != 0;
        check(entry.descriptor->recipe + ": upscale capability matches its backend command",
              implements_upscale == expects_upscale);
    }

    check_server_model_registry();

    // Ingest: a label set either describes a model this backend can deploy, or
    // no model at all. Nothing in between, so a model's labels and its resolved
    // ModelType agree by construction rather than by later correction.
    struct IngestCase {
        const char* name;
        std::string recipe;
        std::vector<std::string> labels;
        bool legal;
        std::vector<std::string> expect_present;  // checked only when legal
        ModelType expect_type;                    // checked only when legal
    };

    const std::vector<IngestCase> ingest = {
        // A mode the backend cannot serve. llamacpp answers no /v1/classify, so
        // an LLM-as-classifier must be registered as the chat model it is.
        {"llamacpp + classification", "llamacpp", {"classification"}, false, {}, {}},
        // The mirror image: a fixed-modality backend cannot be talked into chat.
        {"sd-cpp + chat", "sd-cpp", {"chat"}, false, {}, {}},
        // Two modes the backend does serve are still two modes. llama-server is
        // spawned with --embeddings for an embedding model only, so keeping both
        // would advertise /embeddings on a model loaded for chat.
        {"llamacpp + chat + embeddings", "llamacpp", {"chat", "embeddings"},
         false, {}, {}},
        {"llamacpp + embeddings + reranking", "llamacpp", {"embeddings", "reranking"},
         false, {}, {}},
        // One mode per model holds for collections too: they route by their
        // components' labels, not by the collection entry's own.
        {"collection + chat + image", "collection.omni", {"chat", "image"},
         false, {}, {}},
        // A mode the backend does serve is left alone.
        {"llamacpp + embeddings", "llamacpp", {"embeddings"}, true,
         {"embeddings"}, ModelType::EMBEDDING},
        {"llamacpp bare", "llamacpp", {}, true, {"chat"}, ModelType::LLM},
        {"sd-cpp bare", "sd-cpp", {}, true, {"image"}, ModelType::IMAGE},
        // onnxruntime is the backend that does serve classification.
        {"onnxruntime + classification", "onnxruntime", {"classification"}, true,
         {"classification"}, ModelType::CLASSIFICATION},
        // Aliases of one mode are one claim, not two.
        {"llamacpp + embedding alias", "llamacpp", {"embedding", "embeddings"}, true,
         {"embedding", "embeddings"}, ModelType::EMBEDDING},
        // Capability labels ride along with the mode and are not a second one.
        {"whispercpp bare", "whispercpp", {}, true,
         {"transcription", "realtime-transcription"}, ModelType::TRANSCRIPTION},
        {"whispercpp + realtime", "whispercpp",
         {"transcription", "realtime-transcription"}, true,
         {"transcription", "realtime-transcription"}, ModelType::TRANSCRIPTION},
        // Collections have no backend to reject a single mode: routing is the
        // collection's business, so the one declared mode stands.
        {"collection + transcription", "collection.omni", {"transcription"}, true,
         {"transcription"}, ModelType::TRANSCRIPTION},
    };

    for (const auto& c : ingest) {
        const std::string illegal =
            lemon::backends::illegal_deployment_labels(c.labels, c.recipe);
        check(std::string(c.name) + ": " + (c.legal ? "legal" : "refused"),
              illegal.empty() == c.legal);
        if (!c.legal) {
            // The message has to name what to change, since nothing repairs it.
            check(std::string(c.name) + ": names the offending label",
                  illegal.find('\'') != std::string::npos);
            continue;
        }

        std::vector<std::string> labels = c.labels;
        lemon::backends::ensure_deployment_label(labels, c.recipe);
        for (const auto& expected : c.expect_present) {
            check(std::string(c.name) + ": keeps '" + expected + "'",
                  std::find(labels.begin(), labels.end(), expected) != labels.end());
        }
        const ModelType type = lemon::get_model_type_from_labels(labels);
        check(std::string(c.name) + ": deploys as " +
                  lemon::model_type_to_string(c.expect_type),
              type == c.expect_type);

        // The guarantee clients depend on (#3070): anything deploying as an LLM
        // says so with `chat`, so "is this a chat model" is one label test and
        // never an inference from which labels happen to be absent.
        check(std::string(c.name) + ": LLM carries 'chat'",
              (type == ModelType::LLM) ==
                  (std::find(labels.begin(), labels.end(), "chat") != labels.end()));

        // Stamping is idempotent: a stored entry re-read on every cache build
        // must not accumulate labels or change mode on the second pass.
        std::vector<std::string> restamped = labels;
        lemon::backends::ensure_deployment_label(restamped, c.recipe);
        check(std::string(c.name) + ": stamping twice changes nothing",
              restamped == labels);
    }

    // Every backend that serves the Realtime API declares it, so the desktop and
    // web apps can offer the microphone without probing the backend.
    for (const auto& entry : entries) {
        if ((entry.capabilities & lemon::CAP_STREAMING_TRANSCRIPTION) == 0) continue;
        const auto& caps = entry.descriptor->default_capabilities;
        check(entry.descriptor->recipe +
                  ": implements streaming transcription and declares "
                  "'realtime-transcription'",
              std::find(caps.begin(), caps.end(), "realtime-transcription") != caps.end());
    }

    if (failures == 0) {
        std::printf("\nAll backend mode contract checks passed.\n");
        return 0;
    }
    std::printf("\n%d backend mode contract check(s) failed.\n", failures);
    return 1;
}
