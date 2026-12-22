#include "lemon/routing_policy.h"

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <locale>
#include <regex>
#include <set>
#include <sstream>
#include <stdexcept>
#include <utility>
#include <vector>

namespace lemon {

namespace {

// ---------------------------------------------------------------------------
// Deterministic leaf conditions (#2380)
//
// Pure CPU, no model, no tokenizer. Each implements one frozen v1 op exactly as
// pinned in route_policy.schema.json. Config is validated when the condition is
// built (the factory throws std::invalid_argument on malformed leaves); evaluate()
// never throws, so the engine's fail-open contract holds.
// ---------------------------------------------------------------------------

void trace_leaf(EvalContext& ctx, const char* name, bool result) {
    if (ctx.want_trace) {
        ctx.trace.push_back(TraceEntry{name, std::nullopt, result});
    }
}

// Frozen v1: case-insensitivity is an ASCII-only fold (locale-independent, no
// Unicode/ICU dependency). Bytes outside A-Z are left untouched.
std::string ascii_lower(std::string s) {
    for (char& c : s) {
        if (c >= 'A' && c <= 'Z') {
            c = static_cast<char>(c - 'A' + 'a');
        }
    }
    return s;
}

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

// keywords_any / keywords_all — case-insensitive substring over the input text.
class KeywordsCondition final : public Condition {
public:
    KeywordsCondition(std::vector<std::string> keywords, bool require_all)
        : require_all_(require_all) {
        keywords_lower_.reserve(keywords.size());
        for (auto& k : keywords) {
            keywords_lower_.push_back(ascii_lower(std::move(k)));
        }
    }

    bool evaluate(EvalContext& ctx) const override {
        // Fold the input at most once per request — it is constant within a
        // request and several keyword leaves may share it.
        if (!ctx.lowered_input.has_value()) {
            ctx.lowered_input = ascii_lower(ctx.request.input);
        }
        const std::string& haystack = *ctx.lowered_input;
        bool result = require_all_;
        for (const auto& needle : keywords_lower_) {
            const bool present = haystack.find(needle) != std::string::npos;
            if (require_all_ && !present) {
                result = false;
                break;
            }
            if (!require_all_ && present) {
                result = true;
                break;
            }
        }
        trace_leaf(ctx, require_all_ ? "keywords_all" : "keywords_any", result);
        return result;
    }

private:
    std::vector<std::string> keywords_lower_;
    bool require_all_;
};

// regex — ECMAScript dialect (std::regex), matched against the input text.
class RegexCondition final : public Condition {
public:
    explicit RegexCondition(const std::string& pattern)
        : regex_(pattern, std::regex::ECMAScript) {}

    bool evaluate(EvalContext& ctx) const override {
        // Even a well-formed pattern can take pathologically long on a very large
        // input. The load-time reject_catastrophic_regex check cannot bound that,
        // so cap the input fed to the engine: an input above the cap is treated as
        // a non-match (fail-safe) rather than risking a hung worker thread.
        constexpr std::size_t kRegexMaxInputBytes = 1u << 20;  // 1 MiB
        if (ctx.request.input.size() > kRegexMaxInputBytes) {
            trace_leaf(ctx, "regex", false);
            return false;
        }

        bool result = false;
        try {
            result = std::regex_search(ctx.request.input, regex_);
        } catch (const std::regex_error&) {
            // Catastrophic backtracking / stack overflow: fail the leaf rather
            // than let an exception escape evaluate(). std::regex's step limit is
            // implementation-defined (MSVC throws error_complexity here; libstdc++
            // / libc++ may not), so this is defense-in-depth behind the load-time
            // reject_catastrophic_regex check, not the primary guard.
            result = false;
        }
        trace_leaf(ctx, "regex", result);
        return result;
    }

private:
    std::regex regex_;
};

// Reject regex patterns prone to catastrophic backtracking (ReDoS) at policy
// load: an unbounded quantifier applied to a group that itself contains an
// unbounded quantifier — the (a+)+, (a*)*, (.*)+, (\d+){2,} family. std::regex
// is a backtracking engine with no portable step limit, and the matched input
// is untrusted end-user text, so a careless policy pattern is a denial-of-service
// vector. This catches the common nested-quantifier shapes before they reach the
// hot path; it is a mitigation, not a proof of linear time — alternation-overlap
// ReDoS such as (a|a)+ is not detected. A hard linear-time guarantee would need a
// non-backtracking engine (RE2), which — being a different dialect — would ship
// as a separately named op, never a redefinition of this ECMAScript one.
void reject_catastrophic_regex(const std::string& pattern) {
    struct GroupState {
        bool has_unbounded = false;  // an unbounded quantifier appears inside
    };
    std::vector<GroupState> stack;
    bool prev_closed_group = false;       // previous token closed a group
    bool closed_group_unbounded = false;  // ...and that group held an unbounded quantifier

    for (std::size_t i = 0; i < pattern.size(); ++i) {
        const char c = pattern[i];
        if (c == '\\') {  // escaped metacharacter — consume the next char literally
            ++i;
            prev_closed_group = false;
            continue;
        }
        if (c == '[') {  // character class — quantifier metacharacters are literal inside
            ++i;
            if (i < pattern.size() && pattern[i] == '^') ++i;
            if (i < pattern.size() && pattern[i] == ']') ++i;  // leading ] is literal
            while (i < pattern.size() && pattern[i] != ']') {
                if (pattern[i] == '\\') ++i;
                ++i;
            }
            prev_closed_group = false;
            continue;
        }
        if (c == '(') {
            stack.push_back(GroupState{});
            prev_closed_group = false;
            continue;
        }
        if (c == ')') {
            closed_group_unbounded = !stack.empty() && stack.back().has_unbounded;
            if (!stack.empty()) stack.pop_back();
            // A wrapper group must not hide its child's unbounded quantifier: an
            // unbounded inner group makes the enclosing group unbounded too, so a
            // later quantifier on the wrapper (e.g. ((a+))+) is still caught.
            if (closed_group_unbounded && !stack.empty()) {
                stack.back().has_unbounded = true;
            }
            prev_closed_group = true;
            continue;
        }

        bool unbounded_quant = false;
        if (c == '*' || c == '+') {
            unbounded_quant = true;
        } else if (c == '{') {  // {m,} is unbounded; {m} and {m,n} are bounded
            std::size_t j = i + 1;
            std::string inner;
            while (j < pattern.size() && pattern[j] != '}') inner += pattern[j++];
            const std::size_t comma = inner.find(',');
            if (comma != std::string::npos && comma + 1 >= inner.size()) {
                unbounded_quant = true;
            }
            i = j;  // advance past the brace expression (loop's ++i steps over '}')
        }

        if (unbounded_quant) {
            if (prev_closed_group && closed_group_unbounded) {
                throw std::invalid_argument(
                    "regex pattern is prone to catastrophic backtracking (nested "
                    "unbounded quantifier such as (X+)+); rewrite to avoid the nesting");
            }
            if (!stack.empty()) stack.back().has_unbounded = true;
        }
        prev_closed_group = false;
    }
}

// min_chars / max_chars — inclusive bound on routing-input length in UTF-8
// bytes — and min_total_chars / max_total_chars, the same bound over every text
// part the request carries.
class CharsCondition final : public Condition {
public:
    enum class Bound { Min, Max };
    enum class Source { Input, Total };

    CharsCondition(std::size_t threshold, Bound bound, Source source = Source::Input)
        : threshold_(threshold), bound_(bound), source_(source) {}

    bool evaluate(EvalContext& ctx) const override {
        const std::size_t n = source_ == Source::Input ? ctx.request.params.chars
                                                       : ctx.request.params.total_chars;
        const bool result =
            bound_ == Bound::Min ? (n >= threshold_) : (n <= threshold_);
        trace_leaf(ctx, op_name(), result);
        return result;
    }

private:
    const char* op_name() const {
        if (source_ == Source::Input) {
            return bound_ == Bound::Min ? "min_chars" : "max_chars";
        }
        return bound_ == Bound::Min ? "min_total_chars" : "max_total_chars";
    }

    std::size_t threshold_;
    Bound bound_;
    Source source_;
};

// min_turns / max_turns — inclusive bound on conversation depth
// (params.turn_count: user-role turns in messages/input, harness-agnostic).
class TurnCountCondition final : public Condition {
public:
    enum class Bound { Min, Max };

    TurnCountCondition(std::size_t threshold, Bound bound)
        : threshold_(threshold), bound_(bound) {}

    bool evaluate(EvalContext& ctx) const override {
        const std::size_t n = ctx.request.params.turn_count;
        const bool result =
            bound_ == Bound::Min ? (n >= threshold_) : (n <= threshold_);
        trace_leaf(ctx, bound_ == Bound::Min ? "min_turns" : "max_turns", result);
        return result;
    }

private:
    std::size_t threshold_;
    Bound bound_;
};

// has_tools / has_images — boolean request feature equals the authored value.
class BoolFeatureCondition final : public Condition {
public:
    enum class Feature { Tools, Images };

    BoolFeatureCondition(Feature feature, bool expected)
        : feature_(feature), expected_(expected) {}

    bool evaluate(EvalContext& ctx) const override {
        const bool actual = feature_ == Feature::Tools ? ctx.request.params.has_tools
                                                       : ctx.request.params.has_images;
        const bool result = actual == expected_;
        trace_leaf(ctx, feature_ == Feature::Tools ? "has_tools" : "has_images", result);
        return result;
    }

private:
    Feature feature_;
    bool expected_;
};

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

// -- factory-side validation helpers ----------------------------------------

ConditionPtr build_keywords(const json& arr, bool require_all, const char* op) {
    if (!arr.is_array() || arr.empty()) {
        throw std::invalid_argument(std::string(op) +
                                    " requires a non-empty array of strings");
    }
    std::vector<std::string> keywords;
    keywords.reserve(arr.size());
    for (const auto& item : arr) {
        if (!item.is_string() || item.get<std::string>().empty()) {
            throw std::invalid_argument(std::string(op) +
                                        " items must be non-empty strings");
        }
        keywords.push_back(item.get<std::string>());
    }
    return std::make_shared<KeywordsCondition>(std::move(keywords), require_all);
}

// Parsed JSON stores non-negative integers as unsigned, and one above LLONG_MAX
// would wrap negative as long long, so bounds are read as unsigned.
std::size_t non_negative_bound(const json& value, const char* op) {
    const bool non_negative = value.is_number_unsigned() ||
                              (value.is_number_integer() && value.get<long long>() >= 0);
    if (!non_negative) {
        throw std::invalid_argument(std::string(op) +
                                    " requires a non-negative integer");
    }
    return static_cast<std::size_t>(value.get<std::uint64_t>());
}

ConditionPtr build_chars(const json& value, CharsCondition::Bound bound,
                         CharsCondition::Source source, const char* op) {
    return std::make_shared<CharsCondition>(non_negative_bound(value, op), bound, source);
}

ConditionPtr build_turns(const json& value, TurnCountCondition::Bound bound, const char* op) {
    return std::make_shared<TurnCountCondition>(non_negative_bound(value, op), bound);
}

ConditionPtr build_bool_feature(const json& value, BoolFeatureCondition::Feature feature,
                                const char* op) {
    if (!value.is_boolean()) {
        throw std::invalid_argument(std::string(op) + " requires a boolean");
    }
    return std::make_shared<BoolFeatureCondition>(feature, value.get<bool>());
}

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

} // namespace

NamedLeafFactories make_deterministic_leaf_factories() {
    NamedLeafFactories factories;

    factories["keywords_any"] = [](const json& leaf) -> ConditionPtr {
        return build_keywords(leaf.at("keywords_any"), /*require_all=*/false, "keywords_any");
    };
    factories["keywords_all"] = [](const json& leaf) -> ConditionPtr {
        return build_keywords(leaf.at("keywords_all"), /*require_all=*/true, "keywords_all");
    };
    factories["regex"] = [](const json& leaf) -> ConditionPtr {
        const json& value = leaf.at("regex");
        if (!value.is_string()) {
            throw std::invalid_argument("regex requires a string pattern");
        }
        const std::string pattern = value.get<std::string>();
        if (pattern.empty()) {
            throw std::invalid_argument(
                "regex pattern must be non-empty (an empty pattern matches everything)");
        }
        reject_catastrophic_regex(pattern);
        try {
            return std::make_shared<RegexCondition>(pattern);
        } catch (const std::regex_error& e) {
            throw std::invalid_argument(
                std::string("regex pattern is not valid ECMAScript: ") + e.what());
        }
    };
    factories["min_chars"] = [](const json& leaf) -> ConditionPtr {
        return build_chars(leaf.at("min_chars"), CharsCondition::Bound::Min,
                           CharsCondition::Source::Input, "min_chars");
    };
    factories["max_chars"] = [](const json& leaf) -> ConditionPtr {
        return build_chars(leaf.at("max_chars"), CharsCondition::Bound::Max,
                           CharsCondition::Source::Input, "max_chars");
    };
    factories["min_total_chars"] = [](const json& leaf) -> ConditionPtr {
        return build_chars(leaf.at("min_total_chars"), CharsCondition::Bound::Min,
                           CharsCondition::Source::Total, "min_total_chars");
    };
    factories["max_total_chars"] = [](const json& leaf) -> ConditionPtr {
        return build_chars(leaf.at("max_total_chars"), CharsCondition::Bound::Max,
                           CharsCondition::Source::Total, "max_total_chars");
    };
    factories["min_turns"] = [](const json& leaf) -> ConditionPtr {
        return build_turns(leaf.at("min_turns"), TurnCountCondition::Bound::Min, "min_turns");
    };
    factories["max_turns"] = [](const json& leaf) -> ConditionPtr {
        return build_turns(leaf.at("max_turns"), TurnCountCondition::Bound::Max, "max_turns");
    };
    factories["has_tools"] = [](const json& leaf) -> ConditionPtr {
        return build_bool_feature(leaf.at("has_tools"), BoolFeatureCondition::Feature::Tools,
                                  "has_tools");
    };
    factories["has_images"] = [](const json& leaf) -> ConditionPtr {
        return build_bool_feature(leaf.at("has_images"), BoolFeatureCondition::Feature::Images,
                                  "has_images");
    };
    factories["metadata"] = [](const json& leaf) -> ConditionPtr {
        return build_metadata(leaf.at("metadata"));
    };

    return factories;
}

} // namespace lemon
