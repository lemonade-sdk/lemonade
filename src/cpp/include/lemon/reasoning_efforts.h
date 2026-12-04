#pragma once

#include <algorithm>
#include <optional>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

namespace lemon::reasoning {

using EffortLevels = std::vector<std::string>;

// Treat the backend's values as opaque identifiers, not a fixed UI enum. Keep
// their order, discard malformed entries and avoid duplicate menu options.
inline EffortLevels parse_levels(const nlohmann::json& values) {
    EffortLevels result;
    if (!values.is_array()) return result;
    for (const auto& value : values) {
        if (!value.is_string()) continue;
        const auto level = value.get<std::string>();
        if (level.empty() || level.size() > 64 ||
            !std::all_of(level.begin(), level.end(), [](char c) {
                return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                       (c >= '0' && c <= '9') || c == '_' || c == '-';
            })) continue;
        if (std::find(result.begin(), result.end(), level) == result.end()) {
            result.push_back(level);
        }
    }
    return result;
}

inline EffortLevels from_llamacpp_props(const nlohmann::json& props) {
    if (!props.is_object()) return {};
    const auto caps = props.find("chat_template_caps");
    if (caps == props.end() || !caps->is_object()) return {};
    const auto levels = caps->find("reasoning_effort_levels");
    if (levels == caps->end()) return {};
    auto result = parse_levels(*levels);
    // llama.cpp accepts reasoning_effort=none independently of the template
    // enumeration. Do not invent granular options on older backends.
    if (!result.empty() && std::find(result.begin(), result.end(), "none") == result.end() &&
        std::find(result.begin(), result.end(), "off") == result.end()) {
        result.insert(result.begin(), "none");
    }
    return result;
}

// Loom exposes native levels in the served model's /v1/models row. An explicit
// empty list is different from missing metadata (needed for the GUFO fallback).
inline std::optional<EffortLevels> from_models(const nlohmann::json& models,
                                               const std::string& model_id) {
    if (!models.is_object()) return std::nullopt;
    const auto data = models.find("data");
    if (data == models.end() || !data->is_array()) return std::nullopt;
    for (const auto& model : *data) {
        if (!model.is_object()) continue;
        const auto id = model.find("id");
        if (id == model.end() || !id->is_string() || *id != model_id) continue;
        const auto levels = model.find("supported_reasoning_levels");
        if (levels != model.end() && levels->is_array()) return parse_levels(*levels);
        return std::nullopt;
    }
    return std::nullopt;
}

// GUFO v0.37.0 compiles model-specific formatters instead of evaluating GGUF
// Jinja. These are the distinct native levels, without redundant aliases:
// https://github.com/gufo-org/gufo/tree/v0.37.0/src/families/qwen/text
// https://github.com/gufo-org/gufo/tree/v0.37.0/docs/models
// Unknown formatters stay on the existing binary thinking control.
inline EffortLevels gufo_fallback(const std::string& architecture, bool qwen38_template) {
    if (architecture == "deepseek4") return {"none", "low", "high", "max"};
    if (architecture == "inkling2_loop") return {"none", "minimal", "low", "medium", "high", "xhigh"};
    if (architecture == "qwen4exp" ||
        (qwen38_template && (architecture == "qwen35" || architecture == "qwen38" ||
                            architecture == "qwen" || architecture == "qwen2"))) {
        return {"none", "low", "medium", "xhigh"};
    }
    return {};
}

} // namespace lemon::reasoning
