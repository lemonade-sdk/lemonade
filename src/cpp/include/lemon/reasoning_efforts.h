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

// An explicit empty list in /v1/models is authoritative. Only missing or
// malformed metadata permits a backend-specific fallback.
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

} // namespace lemon::reasoning
