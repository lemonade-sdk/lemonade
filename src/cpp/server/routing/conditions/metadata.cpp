#include "lemon/routing_policy.h"
#include "lemon/routing_policy_parser.h"
#include "../routing_internal.h"

#include <cmath>
#include <cstddef>
#include <locale>
#include <optional>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <utility>

namespace lemon {

using namespace routing_internal;

namespace {

bool is_ascii_ws(char c) {
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

// Frozen v1: a metadata value is "present" only if it carries at least one
// non-whitespace character. A missing, empty, or whitespace-only value is
// treated as absent (matches only exists:false), keeping exists consistent with
// the comma-split token model used by equals/any.
bool is_blank(const std::string& s) {
    for (char c : s) {
        if (!is_ascii_ws(c)) return false;
    }
    return true;
}

// Frozen v1 metadata decode: split on comma, trim ASCII whitespace from each
// token, drop empties. Scalar and comma-encoded list values decode uniformly.
std::set<std::string> decode_metadata_tokens(const std::string& value) {
    std::set<std::string> tokens;
    std::size_t start = 0;
    while (true) {
        std::size_t comma = value.find(',', start);
        std::size_t end = (comma == std::string::npos) ? value.size() : comma;
        std::size_t a = start;
        std::size_t b = end;
        while (a < b && is_ascii_ws(value[a])) ++a;
        while (b > a && is_ascii_ws(value[b - 1])) --b;
        if (b > a) {
            tokens.insert(value.substr(a, b - a));
        }
        if (comma == std::string::npos) break;
        start = comma + 1;
    }
    return tokens;
}

// Parse a metadata value as a number for the gte/lte comparators. The grammar
// is checked by hand because strtod accepts hex floats and "inf"/"nan". The
// conversion uses the classic locale because stod is LC_NUMERIC-sensitive: a
// comma-decimal locale would truncate "3.5" to 3.0. A malformed value is "no
// number here", so the comparator fails instead of throwing from evaluate().
std::optional<double> parse_metadata_number(const std::string& s) {
    std::size_t a = 0;
    std::size_t b = s.size();
    while (a < b && is_ascii_ws(s[a])) ++a;
    while (b > a && is_ascii_ws(s[b - 1])) --b;
    if (a == b) {
        return std::nullopt;
    }

    std::size_t i = a;
    if (s[i] == '+' || s[i] == '-') ++i;
    std::size_t digits_before = 0;
    while (i < b && s[i] >= '0' && s[i] <= '9') { ++i; ++digits_before; }
    std::size_t digits_after = 0;
    if (i < b && s[i] == '.') {
        ++i;
        while (i < b && s[i] >= '0' && s[i] <= '9') { ++i; ++digits_after; }
    }
    if (digits_before == 0 && digits_after == 0) {
        return std::nullopt;  // just a sign and/or a dot, no actual digits
    }
    if (i < b && (s[i] == 'e' || s[i] == 'E')) {
        ++i;
        if (i < b && (s[i] == '+' || s[i] == '-')) ++i;
        std::size_t exponent_digits = 0;
        while (i < b && s[i] >= '0' && s[i] <= '9') { ++i; ++exponent_digits; }
        if (exponent_digits == 0) {
            return std::nullopt;  // "e" with no exponent digits
        }
    }
    if (i != b) {
        return std::nullopt;  // trailing junk, e.g. hex's "x" or stray letters
    }

    std::istringstream iss(s.substr(a, b - a));
    iss.imbue(std::locale::classic());
    double value = 0.0;
    iss >> value;
    if (iss.fail() || !iss.eof() || !std::isfinite(value)) {
        return std::nullopt;
    }
    return value;
}

// metadata — match a caller-supplied metadata key via exactly one comparator.
// Frozen v1: case-sensitive; a missing/empty value matches only exists:false.
// gte/lte read the value as a caller-precomputed number (e.g. a harness's own
// tool_error_streak count) — a missing or non-numeric value never matches,
// same "absent counts as no match" posture as equals/any.
class MetadataCondition final : public Condition {
public:
    enum class Comparator { Equals, Any, Exists, Gte, Lte };

    MetadataCondition(std::string key, Comparator cmp, std::string equals_value,
                      std::set<std::string> any_tokens, bool exists_expected,
                      double threshold = 0.0)
        : key_(std::move(key)), cmp_(cmp), equals_value_(std::move(equals_value)),
          any_tokens_(std::move(any_tokens)), exists_expected_(exists_expected),
          threshold_(threshold) {}

    bool evaluate(EvalContext& ctx) const override {
        auto it = ctx.request.metadata.find(key_);
        const bool present = it != ctx.request.metadata.end() && !is_blank(it->second);
        bool result = false;
        switch (cmp_) {
            case Comparator::Exists:
                result = (present == exists_expected_);
                break;
            case Comparator::Equals:
                result = present && it->second == equals_value_;
                break;
            case Comparator::Any:
                if (present) {
                    for (const auto& token : decode_metadata_tokens(it->second)) {
                        if (any_tokens_.count(token) != 0) {
                            result = true;
                            break;
                        }
                    }
                }
                break;
            case Comparator::Gte:
            case Comparator::Lte:
                if (present) {
                    std::optional<double> value = parse_metadata_number(it->second);
                    if (value.has_value()) {
                        result = cmp_ == Comparator::Gte ? (*value >= threshold_)
                                                          : (*value <= threshold_);
                    }
                }
                break;
        }
        trace_leaf(ctx, "metadata", result);
        return result;
    }

private:
    std::string key_;
    Comparator cmp_;
    std::string equals_value_;
    std::set<std::string> any_tokens_;
    bool exists_expected_;
    double threshold_;
};

ConditionPtr build_metadata(const json& spec) {
    if (!spec.is_object()) {
        throw std::invalid_argument("metadata requires an object");
    }
    if (!spec.contains("key") || !spec["key"].is_string() ||
        spec["key"].get<std::string>().empty()) {
        throw std::invalid_argument("metadata requires a non-empty string 'key'");
    }
    const std::string key = spec["key"].get<std::string>();

    const int comparators = static_cast<int>(spec.contains("equals")) +
                            static_cast<int>(spec.contains("any")) +
                            static_cast<int>(spec.contains("exists")) +
                            static_cast<int>(spec.contains("gte")) +
                            static_cast<int>(spec.contains("lte"));
    if (comparators != 1) {
        throw std::invalid_argument(
            "metadata requires exactly one comparator (equals/any/exists/gte/lte)");
    }

    if (spec.contains("equals")) {
        if (!spec["equals"].is_string()) {
            throw std::invalid_argument("metadata 'equals' must be a string");
        }
        return std::make_shared<MetadataCondition>(
            key, MetadataCondition::Comparator::Equals, spec["equals"].get<std::string>(),
            std::set<std::string>{}, false);
    }
    if (spec.contains("any")) {
        const json& arr = spec["any"];
        if (!arr.is_array() || arr.empty()) {
            throw std::invalid_argument(
                "metadata 'any' must be a non-empty array of strings");
        }
        std::set<std::string> tokens;
        for (const auto& item : arr) {
            if (!item.is_string() || item.get<std::string>().empty()) {
                throw std::invalid_argument(
                    "metadata 'any' items must be non-empty strings");
            }
            tokens.insert(item.get<std::string>());
        }
        return std::make_shared<MetadataCondition>(
            key, MetadataCondition::Comparator::Any, std::string{}, std::move(tokens),
            false);
    }
    if (spec.contains("gte") || spec.contains("lte")) {
        const bool is_gte = spec.contains("gte");
        const json& value = spec[is_gte ? "gte" : "lte"];
        if (!value.is_number()) {
            throw std::invalid_argument(
                std::string("metadata '") + (is_gte ? "gte" : "lte") + "' must be a number");
        }
        if (!std::isfinite(value.get<double>())) {
            throw std::invalid_argument(
                std::string("metadata '") + (is_gte ? "gte" : "lte") +
                "' must be a finite number");
        }
        return std::make_shared<MetadataCondition>(
            key, is_gte ? MetadataCondition::Comparator::Gte : MetadataCondition::Comparator::Lte,
            std::string{}, std::set<std::string>{}, false, value.get<double>());
    }
    if (!spec["exists"].is_boolean()) {
        throw std::invalid_argument("metadata 'exists' must be a boolean");
    }
    return std::make_shared<MetadataCondition>(
        key, MetadataCondition::Comparator::Exists, std::string{},
        std::set<std::string>{}, spec["exists"].get<bool>());
}

void validate_metadata_match(const json& spec, const std::string& path) {
    reject_unknown_keys(spec, routing_metadata_match_keys(), path);
    required_string(spec, "key", path);
    const int comparators = static_cast<int>(spec.contains("equals")) +
                            static_cast<int>(spec.contains("any")) +
                            static_cast<int>(spec.contains("exists")) +
                            static_cast<int>(spec.contains("gte")) +
                            static_cast<int>(spec.contains("lte"));
    if (comparators != 1) {
        throw std::invalid_argument(
            path + " must contain exactly one comparator: equals, any, exists, gte, or lte");
    }
    if (spec.contains("equals") && !spec.at("equals").is_string()) {
        throw std::invalid_argument(path + ".equals must be a string");
    }
    if (spec.contains("any")) {
        validate_string_array(spec.at("any"), path + ".any", true);
    }
    if (spec.contains("exists") && !spec.at("exists").is_boolean()) {
        throw std::invalid_argument(path + ".exists must be a boolean");
    }
    for (const char* op : {"gte", "lte"}) {
        if (!spec.contains(op)) {
            continue;
        }
        if (!spec.at(op).is_number()) {
            throw std::invalid_argument(path + "." + op + " must be a number");
        }
        if (!std::isfinite(spec.at(op).get<double>())) {
            throw std::invalid_argument(path + "." + op + " must be a finite number");
        }
    }
}

} // namespace

const std::set<std::string>& routing_metadata_match_keys() {
    static const std::set<std::string> keys = {"key", "equals", "any", "exists", "gte", "lte"};
    return keys;
}

namespace routing_internal {

ConditionFamily metadata_condition_family() {
    ConditionFamily family;
    family.keys = {"metadata"};
    family.reads = {RouteField::Metadata};
    family.schema = R"json({
      "properties": { "metadata": { "$ref": "#/$defs/metadata_match" } },
      "$defs": {
        "metadata_match": {
          "description": "Deterministic leaf matching a caller-supplied OpenAI `metadata` key (e.g. task_class, consent, or a harness-precomputed signal like tool_error_streak), read verbatim from the request metadata map. Frozen v1 semantics: string comparators (equals/any) are case-sensitive; a value is decoded into a token set by splitting on comma and trimming, so scalar and list-valued metadata match uniformly. A missing, empty, or whitespace-only value counts as absent (matches only `exists: false`, and never satisfies gte/lte). gte/lte parse the value as a number (leading/trailing ASCII whitespace tolerated, otherwise the entire value must be numeric); a non-numeric value never matches. Exactly one comparator (equals / any / exists / gte / lte) must be present. A future comparator ships as a new key, never a redefinition of these.",
          "type": "object",
          "required": ["key"],
          "properties": {
            "key": {
              "description": "The metadata key to read. A missing, empty, or whitespace-only value matches only `exists: false`.",
              "type": "string",
              "minLength": 1
            },
            "equals": {
              "description": "True if the raw metadata value equals this string exactly (case-sensitive).",
              "type": "string"
            },
            "any": {
              "description": "True if the value's comma-decoded token set intersects this list (handles both scalar and comma-encoded list-valued metadata).",
              "type": "array",
              "minItems": 1,
              "items": { "type": "string", "minLength": 1 }
            },
            "exists": {
              "description": "exists:true matches when the key is present and non-empty; exists:false matches when it is absent or empty.",
              "type": "boolean"
            },
            "gte": {
              "description": "True if the metadata value parses as a number >= this threshold. A missing or non-numeric value never matches.",
              "type": "number"
            },
            "lte": {
              "description": "True if the metadata value parses as a number <= this threshold. A missing or non-numeric value never matches.",
              "type": "number"
            }
          },
          "oneOf": [
            { "required": ["equals"] },
            { "required": ["any"] },
            { "required": ["exists"] },
            { "required": ["gte"] },
            { "required": ["lte"] }
          ],
          "additionalProperties": false
        }
      }
    })json";
    family.validate = [](const json& leaf, const std::string& path) {
        if (leaf.contains("metadata")) {
            validate_metadata_match(leaf.at("metadata"), path + ".metadata");
        }
    };
    NamedLeafFactories& factories = family.factories;
    factories["metadata"] = [](const json& leaf) -> ConditionPtr {
        return build_metadata(leaf.at("metadata"));
    };
    return family;
}

} // namespace routing_internal

} // namespace lemon
