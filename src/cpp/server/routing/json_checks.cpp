#include "lemon/routing_policy.h"
#include "routing_internal.h"

#include <cstddef>
#include <set>
#include <stdexcept>
#include <string>

namespace lemon {
namespace routing_internal {

std::string path_index(const std::string& path, std::size_t i) {
    return path + "[" + std::to_string(i) + "]";
}

void require_object(const json& value, const std::string& path) {
    if (!value.is_object()) {
        throw std::invalid_argument(path + " must be an object");
    }
}

void reject_unknown_keys(const json& value,
                         const std::set<std::string>& accepted,
                         const std::string& path) {
    require_object(value, path);
    for (const auto& [key, _] : value.items()) {
        if (accepted.count(key) == 0) {
            throw std::invalid_argument(path + " contains unknown key '" + key + "'");
        }
    }
}

const json& required_field(const json& value,
                           const std::string& key,
                           const std::string& path) {
    if (!value.contains(key)) {
        throw std::invalid_argument(path + " is missing required key '" + key + "'");
    }
    return value.at(key);
}

std::string required_string(const json& value,
                            const std::string& key,
                            const std::string& path) {
    const json& field = required_field(value, key, path);
    if (!field.is_string() || field.get<std::string>().empty()) {
        throw std::invalid_argument(path + "." + key + " must be a non-empty string");
    }
    return field.get<std::string>();
}

} // namespace routing_internal
} // namespace lemon
