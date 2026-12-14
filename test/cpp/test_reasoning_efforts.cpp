#include "lemon/reasoning_efforts.h"
#include "lemon/backends/gufo/reasoning_efforts.h"

#include <cstdlib>
#include <iostream>

using namespace lemon::reasoning;
using nlohmann::json;
namespace gufo = lemon::backends::gufo;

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

    expect(gufo::fallback_efforts("qwen4exp", false) == EffortLevels{"none", "low", "medium", "xhigh"},
           "Gufo Flash-Next native effort set");
    expect(gufo::fallback_efforts("qwen35", false).empty(), "older Qwen is not assumed to be Qwen3.8");
    const std::string guard = "reasoning_effort not in ('xhigh', 'medium', 'low')";
    const std::string diagnostic = "supported types are xhigh (default), medium, and low.";
    expect(!gufo::is_qwen38_template(guard) && !gufo::is_qwen38_template(diagnostic),
           "partial template matches stay binary");
    expect(gufo::fallback_efforts("qwen35", gufo::is_qwen38_template(guard + " " + diagnostic)) ==
               EffortLevels{"none", "low", "medium", "xhigh"},
           "Gufo Qwen3.8 template selects its formatter's distinct levels");
    expect(gufo::fallback_efforts("deepseek4", false) == EffortLevels{"none", "low", "high", "max"},
           "Gufo DeepSeek native effort set");
    expect(gufo::fallback_efforts("inkling2_loop", false) == EffortLevels{"none", "minimal", "low", "medium", "high", "xhigh"},
           "Gufo Inkling native effort set");
    expect(gufo::fallback_efforts("unknown", true).empty(), "unknown Gufo model stays binary");
    if (failures == 0) std::cout << "Reasoning effort capability tests passed\n";
    return failures ? EXIT_FAILURE : EXIT_SUCCESS;
}
