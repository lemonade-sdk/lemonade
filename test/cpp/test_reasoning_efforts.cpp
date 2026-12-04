#include "lemon/reasoning_efforts.h"
#include "lemon/gguf_capabilities.h"

#include <cstdlib>
#include <iostream>

using namespace lemon::reasoning;
using nlohmann::json;

namespace {
int failures = 0;
void expect(bool condition, const char* message) {
    if (!condition) {
        std::cerr << "FAIL: " << message << '\n';
        ++failures;
    }
}
} // namespace

int main() {
    const json props = {{"chat_template_caps", {{"reasoning_effort_levels",
        {"low", "medium", "xhigh", "low", 3, nullptr, "", "bad level"}}}}};
    expect(from_llamacpp_props(props) == EffortLevels{"none", "low", "medium", "xhigh"},
           "llama.cpp native levels, order, deduplication and off");
    expect(from_llamacpp_props(json::object()).empty(), "older llama.cpp stays binary");
    expect(from_llamacpp_props({{"chat_template_caps", nullptr}}).empty(), "malformed capabilities");
    expect(from_llamacpp_props({{"chat_template_caps", {{"reasoning_effort_levels", "high"}}}}).empty(),
           "invalid level metadata stays binary");

    const json models = {{"data", json::array({
        {{"id", "other"}, {"supported_reasoning_levels", {"none", "max"}}},
        {{"id", "served"}, {"supported_reasoning_levels", {"low", "high", "custom-level"}}},
        {{"id", "binary"}, {"supported_reasoning_levels", json::array()}},
        {{"id", "old"}},
        {{"id", 7}}
    })}};
    expect(from_models(models, "served") == EffortLevels{"low", "high", "custom-level"},
           "Loom/Gufo uses only the served model's advertised levels");
    expect(!from_models(models, "missing"), "unknown model id");
    expect(!from_models(models, "old"), "metadata not advertised");
    expect(from_models(models, "binary") == EffortLevels{}, "explicit empty metadata is authoritative");
    expect(!from_models(nullptr, "served"), "unavailable backend metadata");

    expect(gufo_fallback("qwen4exp", false) == EffortLevels{"none", "low", "medium", "xhigh"},
           "Gufo Flash-Next native effort set");
    expect(gufo_fallback("qwen35", false).empty(), "older Qwen is not assumed to be Qwen3.8");
    lemon::GgufCapabilities caps;
    lemon::inspect_gguf_string("general.name", "reasoning_effort not in ('xhigh', 'medium', 'low') "
                              "Supported types are xhigh (default), medium, and low.", caps);
    expect(!caps.qwen38_reasoning_template, "model name cannot supply a template capability");
    lemon::inspect_gguf_string("tokenizer.chat_template", "reasoning_effort not in ('xhigh', 'medium', 'low') "
                              "Supported types are xhigh (default), medium, and low.", caps);
    expect(gufo_fallback("qwen35", caps.qwen38_reasoning_template) == EffortLevels{"none", "low", "medium", "xhigh"},
           "Gufo Qwen3.8 template selects its formatter's distinct levels");
    expect(gufo_fallback("deepseek4", false) == EffortLevels{"none", "low", "high", "max"},
           "Gufo DeepSeek native effort set");
    expect(gufo_fallback("inkling2_loop", false) == EffortLevels{"none", "minimal", "low", "medium", "high", "xhigh"},
           "Gufo Inkling native effort set");
    expect(gufo_fallback("unknown", true).empty(), "unknown Gufo model stays binary");
    if (failures == 0) std::cout << "Reasoning effort capability tests passed\n";
    return failures ? EXIT_FAILURE : EXIT_SUCCESS;
}
