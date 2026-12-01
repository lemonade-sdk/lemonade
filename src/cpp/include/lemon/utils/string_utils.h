#pragma once

#include <initializer_list>
#include <string>
#include <string_view>

namespace lemon::utils {

/// The hole `fill` replaces in a message pattern.
inline constexpr std::string_view kPlaceholder = "{}";

/// Replaces each `{}` in `pattern` with the next value, in order. Values beyond the
/// last hole are dropped; holes beyond the last value stay as written.
inline std::string fill(std::string_view pattern, std::initializer_list<std::string_view> values) {
    std::string result;
    result.reserve(pattern.size());
    size_t pos = 0;
    for (const auto value : values) {
        const auto hole = pattern.find(kPlaceholder, pos);
        if (hole == std::string_view::npos) break;
        result.append(pattern.substr(pos, hole - pos));
        result.append(value);
        pos = hole + kPlaceholder.size();
    }
    result.append(pattern.substr(pos));
    return result;
}

}  // namespace lemon::utils
