#pragma once

#include "lemon/reasoning_efforts.h"

namespace lemon::backends::gufo {

inline bool needs_qwen_template(const std::string& architecture) {
    return architecture == "qwen35" || architecture == "qwen38" ||
           architecture == "qwen" || architecture == "qwen2";
}

inline bool is_qwen38_template(const std::string& lower_template) {
    return lower_template.find("reasoning_effort not in ('xhigh', 'medium', 'low')") != std::string::npos &&
           lower_template.find("supported types are xhigh (default), medium, and low") != std::string::npos;
}

// GUFO v0.40.0 compiles model-specific formatters instead of evaluating GGUF
// Jinja. These are the distinct native levels, without redundant aliases:
// https://github.com/gufo-org/gufo/tree/v0.40.0/src/families/qwen/text
// https://github.com/gufo-org/gufo/tree/v0.40.0/docs/models
// Unknown formatters stay on the existing binary thinking control.
inline reasoning::EffortLevels fallback_efforts(const std::string& architecture, bool qwen38_template) {
    if (architecture == "deepseek4") return {"none", "low", "high", "max"};
    if (architecture == "inkling2_loop") return {"none", "minimal", "low", "medium", "high", "xhigh"};
    if (architecture == "qwen4exp" ||
        (qwen38_template && needs_qwen_template(architecture))) {
        return {"none", "low", "medium", "xhigh"};
    }
    return {};
}

} // namespace lemon::backends::gufo
