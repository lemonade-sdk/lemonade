// The /v1/models emission must keep the provider's tri-state temperature
// decision (an explicit "unsupported" is not the same as "not reported") and
// derive the capability flags from the labels. OpenAI-compatible discovery
// clients — including a second lemonade reading the first one's listing —
// consume exactly these fields, so a regression here silently changes what
// they see.

#include "lemon/model_manager.h"
#include "lemon/server/model_json.h"

#include <cstdio>
#include <string>

#include <nlohmann/json.hpp>

using lemon::ModelInfo;
using lemon::ModelJson;
using lemon::ModelManager;
using json = nlohmann::json;

static int g_failures = 0;

static void check(const char* name, bool ok) {
    std::printf("[%s] %s\n", ok ? "PASS" : "FAIL", name);
    if (!ok) ++g_failures;
}

int main() {
    ModelManager manager;
    const ModelJson model_json(&manager, nullptr);

    // No capability signals at all: the block stays absent entirely.
    {
        ModelInfo info;
        info.recipe = "cloud";
        const json out = model_json.to_json("m0", info);
        check("no signals: capabilities omitted", !out.contains("capabilities"));
        check("no signals: modalities omitted",
              !out.contains("input_modalities") && !out.contains("output_modalities"));
    }

    // Labels-only model: flags derived from the labels, temperature absent
    // while the provider reported nothing.
    {
        ModelInfo info;
        info.recipe = "cloud";
        info.labels = {"vision", "tool-calling"};
        const json out = model_json.to_json("m1", info);
        check("labels: capabilities emitted", out.contains("capabilities"));
        check("labels: vision true", out["capabilities"].value("vision", false) == true);
        check("labels: tool_calling true", out["capabilities"].value("tool_calling", false) == true);
        check("labels: reasoning false", out["capabilities"].value("reasoning", true) == false);
        check("labels: temperature omitted when not reported",
              !out["capabilities"].contains("temperature"));
    }

    // Tri-state: an explicit provider "false" survives as temperature:false
    // and alone justifies emitting the block.
    {
        ModelInfo info;
        info.recipe = "cloud";
        info.supports_temperature = false;
        const json out = model_json.to_json("m2", info);
        check("temperature false: block emitted on the decision alone",
              out.contains("capabilities"));
        check("temperature false: emitted as false",
              out["capabilities"].contains("temperature") &&
                  out["capabilities"]["temperature"].is_boolean() &&
                  out["capabilities"]["temperature"].get<bool>() == false);
    }
    {
        ModelInfo info;
        info.recipe = "cloud";
        info.supports_temperature = true;
        const json out = model_json.to_json("m3", info);
        check("temperature true: emitted as true",
              out["capabilities"].contains("temperature") &&
                  out["capabilities"]["temperature"].get<bool>() == true);
    }

    // Effort tiers imply reasoning and carry the tier list.
    {
        ModelInfo info;
        info.recipe = "cloud";
        info.reasoning_effort_levels = {"low", "high"};
        const json out = model_json.to_json("m4", info);
        check("effort tiers: reasoning implied",
              out["capabilities"].value("reasoning", false) == true);
        check("effort tiers: list carried",
              out["capabilities"].contains("effort_tiers") &&
                  out["capabilities"]["effort_tiers"] == json::array({"low", "high"}));
    }

    // Modalities are emitted when reported.
    {
        ModelInfo info;
        info.recipe = "cloud";
        info.input_modalities = {"text", "image"};
        info.output_modalities = {"text"};
        const json out = model_json.to_json("m5", info);
        check("modalities: input list emitted",
              out.contains("input_modalities") &&
                  out["input_modalities"] == json::array({"text", "image"}));
        check("modalities: output list emitted",
              out.contains("output_modalities") &&
                  out["output_modalities"] == json::array({"text"}));
    }

    // An explicitly reported empty modality list is a decision and is
    // emitted as []; an unknown one stays omitted so the reading side's
    // vision-based derivation still fires.
    {
        ModelInfo info;
        info.recipe = "cloud";
        info.input_modalities_reported = true;
        const json out = model_json.to_json("m6", info);
        check("modalities: explicitly empty input list emitted as []",
              out.contains("input_modalities") && out["input_modalities"].is_array() &&
                  out["input_modalities"].empty());
        check("modalities: unknown output list stays omitted",
              !out.contains("output_modalities"));
    }
    {
        ModelInfo info;
        info.recipe = "cloud";
        const json out = model_json.to_json("m7", info);
        check("modalities: unknown lists stay omitted",
              !out.contains("input_modalities") && !out.contains("output_modalities"));
    }

    std::printf("\n=== %s ===\n", g_failures == 0 ? "all passed" : "FAILURES PRESENT");
    return g_failures == 0 ? 0 : 1;
}