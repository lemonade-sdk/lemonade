#include "lemon/routing_policy.h"
#include "routing_internal.h"

#include <cstddef>
#include <stdexcept>
#include <string>
#include <vector>

namespace lemon {
namespace routing_internal {

namespace {

using ojson = nlohmann::ordered_json;

// The parts of route_policy.schema.json that no classifier type or condition
// family owns. route_policy_schema() fills classifier.properties.type,
// classifier.allOf and the leaf keys of match_expr from the registries.
constexpr const char* kSkeleton = R"json({
  "$schema": "https://json-schema.org/draft/2020-12/schema",
  "$id": "https://lemonade-sdk.github.io/schemas/route_policy.schema.json",
  "title": "Lemonade route policy (collection.router)",
  "description": "The routing block embedded in a collection.router collection JSON. Distributed and invoked exactly like collection.omni: point the OpenAI `model` field at the collection name and recipe:collection.router flips the server into engine mode. Generic engine; trust is a consumer. Vocabulary mirrors vLLM Semantic Router for migration.",
  "type": "object",
  "required": ["version", "recipe", "routing"],
  "properties": {
    "version": {
      "description": "Schema major version this document targets. This file defines version \"1\"; a server validates a policy against the schema matching its major version and rejects unknown majors with a clear message rather than a per-key error. Required so parsers never have to guess.",
      "const": "1"
    },
    "model_name": { "type": "string" },
    "recipe": { "const": "collection.router" },
    "components": {
      "description": "Lean local form: names of already-registered models (candidates AND classifier models). The full models[] manifest is only needed for Hugging Face redistribution.",
      "type": "array",
      "items": { "type": "string" }
    },
    "models": {
      "description": "Embedded component definitions for HF redistribution only; omitted when authoring locally.",
      "type": "array"
    },
    "routing": { "$ref": "#/$defs/routing" }
  },
  "$defs": {
    "routing": {
      "type": "object",
      "required": ["candidates", "default_model"],
      "properties": {
        "candidates": {
          "description": "Explicit routing-target set (analog of vLLM SR providers.models). default_model and every rule.route_to must be a member.",
          "type": "array",
          "minItems": 1,
          "items": { "type": "string" }
        },
        "default_model": {
          "description": "Fail-open target; must be a member of candidates.",
          "type": "string"
        },
        "router": { "$ref": "#/$defs/router_sugar" },
        "classifiers": { "type": "array", "items": { "$ref": "#/$defs/classifier" } },
        "rules": { "type": "array", "items": { "$ref": "#/$defs/rule" } }
      },
      "allOf": [
        { "anyOf": [{ "required": ["router"] }, { "required": ["rules"] }] },
        {
          "if": { "required": ["router"] },
          "then": {
            "not": { "anyOf": [{ "required": ["rules"] }, { "required": ["classifiers"] }] }
          }
        }
      ],
      "additionalProperties": false
    },
    "router_sugar": {
      "description": "Zero-config L0 sugar. `llm` (L0(a)) desugars at load into one `llm` classifier (labels = candidates) + identity rules (label X -> route_to X). `cost_select` (L0(b)) desugars the same way into one `cost` classifier instead, ranking candidates by cost_input_per_million + cost_output_per_million and falling open to default_model when no candidate has cost data. Both desugarings are pure, deterministic engine logic and are frozen for v1: their expansion must stay behavior-equivalent so existing policies keep routing identically across server versions.",
      "type": "object",
      "required": ["type"],
      "properties": {
        "type": { "enum": ["llm", "cost_select"] },
        "model": { "type": "string", "minLength": 1 },
        "prompt": { "type": "string", "minLength": 1 }
      },
      "additionalProperties": false,
      "allOf": [
        {
          "if": { "required": ["type"], "properties": { "type": { "const": "llm" } } },
          "then": { "required": ["model", "prompt"] }
        },
        {
          "if": { "required": ["type"], "properties": { "type": { "const": "cost_select" } } },
          "then": { "not": { "anyOf": [{ "required": ["model"] }, { "required": ["prompt"] }] } }
        }
      ]
    },
    "classifier": {
      "type": "object",
      "required": ["id", "type"],
      "properties": {
        "id": { "type": "string" },
        "type": {},
        "model": { "type": "string" },
        "prompt": { "type": "string" },
        "labels": {
          "description": "classifier output labels; dangling condition `label` refs are rejected. Entries are unique, not blank, and free of control characters, matching what POST /v1/classify enforces on a request's `labels`. How many a zero_shot model accepts is its token window's call, not a schema limit.",
          "type": "array",
          "uniqueItems": true,
          "items": {
            "type": "string",
            "minLength": 1,
            "pattern": "^[^\\u0000-\\u001F\\u007F]*[^\\u0000-\\u0020\\u007F][^\\u0000-\\u001F\\u007F]*$"
          }
        },
        "default_label": { "description": "Used when a condition omits `label`.", "type": "string" },
        "on_error": {
          "description": "Behavior when the classifier fails to evaluate. match_true = fail-closed authoring. Frozen v1 default when omitted: match_false (fail-open).",
          "enum": ["match_true", "match_false"],
          "default": "match_false"
        },
        "on_truncation": {
          "description": "Behavior when the backend cut the input text to fit its token window. Accepted on the model-backed types, classifier, zero_shot and systemone; each reads a token window it can overflow and reports the cut, or says nothing when it cannot tell. What the cut discards differs: zero_shot keeps the head and the tail of the text, a fixed-label classifier keeps the head and drops the end. Scoring cut text succeeds, so on_error alone cannot reach that case. fail turns the cut into an evaluation failure, so on_error then applies \u2014 pair it with on_error: match_true for a rule whose miss would be a leak rather than a wrong model. Frozen v1 default when omitted: score (use the scores anyway).",
          "enum": ["score", "fail"],
          "default": "score"
        }
      },
      "additionalProperties": false,
      "allOf": []
    },
    "rule": {
      "type": "object",
      "required": ["id", "match", "route_to"],
      "properties": {
        "id": {
          "description": "Safe rule token surfaced in the x-lemonade-route header when matched.",
          "type": "string",
          "pattern": "^[A-Za-z0-9._-]+$"
        },
        "match": { "$ref": "#/$defs/match_expr" },
        "route_to": {
          "description": "Must name a candidate. The local/private/cloud route category is derived from the chosen component's recipe.",
          "type": "string"
        },
        "outputs": {
          "description": "Engine-opaque pass-through bag, copied verbatim into the Decision (trust puts verdict here).",
          "type": "object"
        }
      },
      "additionalProperties": false
    },
    "match_expr": {
      "description": "Nested any/all/not over leaf conditions; first-match-wins across rules. vLLM SR's flat single-operator form is the subset.",
      "type": "object",
      "minProperties": 1,
      "properties": {
        "any": { "type": "array", "items": { "$ref": "#/$defs/match_expr" } },
        "all": { "type": "array", "items": { "$ref": "#/$defs/match_expr" } },
        "not": { "$ref": "#/$defs/match_expr" },
        "classifier": { "type": "string" },
        "label": { "type": "string" },
        "min_score": {
          "description": "Frozen v1 semantics: inclusive lower bound (score >= min_score). When neither min_score nor max_score is given, the band defaults to min_score: 0.5.",
          "type": "number",
          "minimum": 0,
          "maximum": 1
        },
        "max_score": {
          "description": "Frozen v1 semantics: inclusive upper bound (score <= max_score).",
          "type": "number",
          "minimum": 0,
          "maximum": 1
        }
      },
      "additionalProperties": false
    }
  }
})json";

constexpr std::size_t kLineWidth = 100;

void insert_new(ojson& into, const ojson& from, const std::string& where) {
    for (auto it = from.begin(); it != from.end(); ++it) {
        if (into.contains(it.key())) {
            throw std::logic_error(where + " already has '" + it.key() + "'");
        }
        into[it.key()] = it.value();
    }
}

ojson type_is(const std::string& type) {
    return ojson{{"required", {"type"}}, {"properties", {{"type", {{"const", type}}}}}};
}

std::string flat(const ojson& value) {
    if (!value.is_structured()) return value.dump();
    if (value.empty()) return value.is_object() ? "{}" : "[]";
    std::string out = value.is_object() ? "{ " : "[";
    bool first = true;
    for (auto it = value.begin(); it != value.end(); ++it) {
        if (!first) out += ", ";
        first = false;
        if (value.is_object()) out += ojson(it.key()).dump() + ": ";
        out += flat(it.value());
    }
    return out + (value.is_object() ? " }" : "]");
}

// One line when the value fits in kLineWidth, else one line for each member.
void write(const ojson& value, std::size_t indent, std::size_t used, std::string& out) {
    const std::string one_line = flat(value);
    if (!value.is_structured() || indent + used + one_line.size() <= kLineWidth) {
        out += one_line;
        return;
    }
    const bool is_object = value.is_object();
    out += is_object ? "{\n" : "[\n";
    std::size_t i = 0;
    for (auto it = value.begin(); it != value.end(); ++it, ++i) {
        out += std::string(indent + 2, ' ');
        std::string prefix;
        if (is_object) prefix = ojson(it.key()).dump() + ": ";
        out += prefix;
        write(it.value(), indent + 2, prefix.size(), out);
        out += i + 1 < value.size() ? ",\n" : "\n";
    }
    out += std::string(indent, ' ') + (is_object ? "}" : "]");
}

} // namespace

ojson route_policy_schema() {
    ojson schema = ojson::parse(kSkeleton);
    ojson& defs = schema["$defs"];
    ojson& classifier = defs["classifier"];

    std::vector<std::string> names;
    ojson type_specific = ojson::object();
    ojson all_of = ojson::array();
    ojson extra_rules = ojson::array();
    ojson token_window_types = ojson::array();
    std::string v1_list;
    for (const auto& descriptor : classifier_types()) {
        const ojson part = ojson::parse(descriptor.schema);
        names.push_back(descriptor.type);
        v1_list += (v1_list.empty() ? "" : ", ") + descriptor.type;
        if (part.contains("properties")) {
            insert_new(type_specific, part.at("properties"), "classifier.properties");
        }
        all_of.push_back(ojson{{"if", type_is(descriptor.type)}, {"then", part.at("then")}});
        if (part.contains("rules")) {
            for (const auto& rule : part.at("rules")) extra_rules.push_back(rule);
        }
        if (descriptor.reads_token_window) token_window_types.push_back(descriptor.type);
    }
    for (const auto& name : reserved_classifier_types()) names.push_back(name);

    ojson properties = ojson::object();
    for (auto it = classifier["properties"].begin(); it != classifier["properties"].end(); ++it) {
        if (it.key() == "on_error") insert_new(properties, type_specific, "classifier.properties");
        properties[it.key()] = it.value();
    }
    properties["type"] = ojson{
        {"description", "v1: " + v1_list +
                            ". Reserved vLLM-SR presets ship post-v1 as thin presets over "
                            "`classifier`."},
        {"enum", names}};
    classifier["properties"] = properties;

    for (const auto& rule : extra_rules) all_of.push_back(rule);
    all_of.push_back(ojson{
        {"if", {{"required", {"on_truncation"}}}},
        {"then", {{"properties", {{"type", {{"enum", token_window_types}}}}}}}});
    classifier["allOf"] = all_of;

    ojson& leaf_keys = defs["match_expr"]["properties"];
    for (const auto& family : condition_families()) {
        const ojson part = ojson::parse(family.schema);
        insert_new(leaf_keys, part.at("properties"), "match_expr.properties");
        if (part.contains("$defs")) insert_new(defs, part.at("$defs"), "$defs");
    }
    return schema;
}

std::string route_policy_schema_text() {
    std::string out;
    write(route_policy_schema(), 0, 0, out);
    return out + "\n";
}

} // namespace routing_internal
} // namespace lemon
