// Unit tests for the Lemonade Router policy parser (#2383).
//
// Covers JSON -> RoutePolicy parsing, component canonicalization, validation
// errors, and schema/parser key parity against route_policy.schema.json.

#include "fake_classifier_services.h"
#include "lemon/routing_policy.h"
#include "lemon/routing_policy_parser.h"
#include "routing/routing_internal.h"

#include <algorithm>
#include <cstdio>
#include <fstream>
#include <map>
#include <optional>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

#ifndef ROUTING_FIXTURE_DIR
#define ROUTING_FIXTURE_DIR "test/cpp/fixtures/routing"
#endif

#ifndef ROUTING_SCHEMA_FILE
#define ROUTING_SCHEMA_FILE "src/cpp/resources/schemas/route_policy.schema.json"
#endif

using lemon::Decision;
using lemon::RouteContext;
using lemon::RoutePolicy;
using lemon::RoutingPolicyEngine;
using lemon::RoutingPolicyParseOptions;
using lemon::json;

static int g_failures = 0;

static void check(const char* name, bool ok) {
    std::printf("[%s] %s\n", ok ? "PASS" : "FAIL", name);
    if (!ok) ++g_failures;
}

static json load_json_file(const std::string& path) {
    std::ifstream in(path);
    if (!in) {
        throw std::runtime_error("could not open " + path);
    }
    std::stringstream ss;
    ss << in.rdbuf();
    return json::parse(ss.str());
}

static json fixture(const std::string& name) {
    return load_json_file(std::string(ROUTING_FIXTURE_DIR) + "/" + name);
}

static RouteContext request(const std::string& input) {
    RouteContext ctx;
    ctx.input = input;
    ctx.params.chars = input.size();
    return ctx;
}

static bool throws_with(const json& doc, const std::string& expected) {
    try {
        lemon::parse_route_policy_collection(doc);
    } catch (const std::invalid_argument& e) {
        return std::string(e.what()).find(expected) != std::string::npos;
    } catch (...) {
        return false;
    }
    return false;
}

static bool throws_with_options(const json& doc, const RoutingPolicyParseOptions& options,
                                const std::string& expected) {
    try {
        lemon::parse_route_policy_collection(doc, options);
    } catch (const std::invalid_argument& e) {
        return std::string(e.what()).find(expected) != std::string::npos;
    } catch (...) {
        return false;
    }
    return false;
}

static bool parses_ok(const json& doc, const RoutingPolicyParseOptions& options) {
    try {
        lemon::parse_route_policy_collection(doc, options);
        return true;
    } catch (...) {
        return false;
    }
}

static std::set<std::string> schema_property_keys(const json& node) {
    std::set<std::string> keys;
    for (const auto& [key, _] : node.items()) {
        keys.insert(key);
    }
    return keys;
}

static void check_keys(const char* name,
                       const std::set<std::string>& actual,
                       const std::set<std::string>& expected) {
    if (actual == expected) {
        check(name, true);
        return;
    }
    std::printf("[FAIL] %s\n", name);
    std::printf("  parser keys:");
    for (const auto& key : actual) std::printf(" %s", key.c_str());
    std::printf("\n  schema keys:");
    for (const auto& key : expected) std::printf(" %s", key.c_str());
    std::printf("\n");
    ++g_failures;
}

static void test_parse_keywords_fixture_and_route() {
    json doc = fixture("l1_keywords.json");
    RoutePolicy policy = lemon::parse_route_policy_collection(doc);
    check("parser reads candidates", policy.candidates.size() == 2);
    check("parser reads default_model", policy.default_model == "Qwen3-8B-GGUF");
    check("parser reads rules", policy.rules.size() == 2);

    lemon::testing::FakeClassifierServices fake;
    RoutingPolicyEngine engine(std::move(policy), fake.make());

    Decision code = engine.route(request("please fix this stack trace"), false);
    check("parsed deterministic rule routes matching request",
          code.route_to == "vllm.qwen3-32b" && code.matched_rule == "code-to-big");

    Decision plain = engine.route(request("hello"), false);
    check("parsed policy falls open to default",
          plain.route_to == "Qwen3-8B-GGUF" && plain.default_used);
}

static void test_component_resolver_canonicalizes_policy() {
    json doc = fixture("l1_keywords.json");
    RoutingPolicyParseOptions options;
    options.resolve_component = [](const std::string& name) -> std::optional<std::string> {
        if (name == "Qwen3-8B-GGUF") return "builtin.Qwen3-8B-GGUF";
        if (name == "vllm.qwen3-32b") return "user.vllm.qwen3-32b";
        return std::nullopt;
    };

    RoutePolicy policy = lemon::parse_route_policy_collection(doc, options);
    check("resolver canonicalizes candidates",
          policy.candidates[0] == "builtin.Qwen3-8B-GGUF" &&
          policy.candidates[1] == "user.vllm.qwen3-32b");
    check("resolver canonicalizes default_model",
          policy.default_model == "builtin.Qwen3-8B-GGUF");
    check("resolver canonicalizes route_to",
          policy.rules[0].route_to == "user.vllm.qwen3-32b");
}

static void test_validation_errors_are_clear() {
    json unknown_version = fixture("l1_keywords.json");
    unknown_version["version"] = "2";
    check("unknown schema major rejected clearly",
          throws_with(unknown_version, "Unsupported collection.router schema major"));

    json bad_route = fixture("l1_keywords.json");
    bad_route["routing"]["rules"][0]["route_to"] = "missing-model";
    check("unknown route_to component rejected",
          throws_with(bad_route, "not declared in collection.components"));

    json dangling_classifier = fixture("l2_semantic.json");
    dangling_classifier["routing"]["rules"][0]["match"]["classifier"] = "missing";
    check("dangling classifier reference rejected",
          throws_with(dangling_classifier, "unknown classifier"));

    json bad_band = fixture("l3_classifier.json");
    bad_band["routing"]["rules"][0]["match"]["any"][0]["min_score"] = 0.9;
    bad_band["routing"]["rules"][0]["match"]["any"][0]["max_score"] = 0.1;
    check("malformed score band rejected",
          throws_with(bad_band, "min_score greater than max_score"));

    json unsafe_rule_id = fixture("l1_keywords.json");
    unsafe_rule_id["routing"]["rules"][0]["id"] = "bad rule\r\nx-header";
    check("unsafe rule id rejected",
          throws_with(unsafe_rule_id, "must match [A-Za-z0-9._-]"));

    json negative_total_chars = fixture("l1_keywords.json");
    negative_total_chars["routing"]["rules"][1]["match"] = json{{"min_total_chars", -1}};
    check("negative min_total_chars rejected",
          throws_with(negative_total_chars, "must be a non-negative integer"));

    json fractional_total_chars = fixture("l1_keywords.json");
    fractional_total_chars["routing"]["rules"][1]["match"] = json{{"max_total_chars", 1.5}};
    check("non-integer max_total_chars rejected",
          throws_with(fractional_total_chars, "must be a non-negative integer"));

    // validate_leaf (the parser/registration path) has its own copy of the
    // non-negative-integer check that build_turns/build_chars (the engine
    // factory path, tested in test_routing_policy_deterministic.cpp) also
    // enforces -- covering it here locks the path an author's policy
    // actually goes through, not just the engine-internal one.
    json negative_turns = fixture("l1_keywords.json");
    negative_turns["routing"]["rules"][1]["match"] = json{{"min_turns", -1}};
    check("negative min_turns rejected at the parser/registration path",
          throws_with(negative_turns, "must be a non-negative integer"));

    json huge_turns = fixture("l1_keywords.json");
    huge_turns["routing"]["rules"][1]["match"] =
        json::parse(R"({"min_turns": 3, "max_turns": 9223372036854775808})");
    bool huge_turns_parse = true;
    try {
        lemon::parse_route_policy_collection(huge_turns);
    } catch (...) {
        huge_turns_parse = false;
    }
    check("max_turns above LLONG_MAX parses", huge_turns_parse);

    json bad_turn_band = fixture("l1_keywords.json");
    bad_turn_band["routing"]["rules"][1]["match"] =
        json{{"min_turns", 5}, {"max_turns", 1}};
    check("min_turns greater than max_turns rejected",
          throws_with(bad_turn_band, "min_turns greater than max_turns"));

    json bad_metadata_gte = fixture("l1_metadata.json");
    bad_metadata_gte["routing"]["rules"][0]["match"] =
        json{{"metadata", {{"key", "k"}, {"gte", "not-a-number"}}}};
    check("non-numeric metadata gte bound rejected at the parser path",
          throws_with(bad_metadata_gte, "must be a number"));

    json router_plus_rules = fixture("l0a_llm_router.json");
    router_plus_rules["routing"]["rules"] = json::array({json{
        {"id", "r0"},
        {"match", {{"keywords_any", {"x"}}}},
        {"route_to", "Qwen3-8B-GGUF"}}});
    check("routing.router combined with explicit rules rejected",
          throws_with(router_plus_rules, "cannot be combined"));
}

// #2405: routing.router desugars at load time into one `llm` classifier plus
// identity rules. Uses a NON-identity resolver to pin the canonicalization
// contract: classifier labels stay the AUTHORED candidate names (that is the
// vocabulary the router LLM replies with), while route_to is resolved to
// canonical component IDs like any hand-written rule.
static void test_router_sugar_desugars_and_canonicalizes() {
    json doc = fixture("l0a_llm_router.json");
    RoutingPolicyParseOptions options;
    options.resolve_component = [](const std::string& name) -> std::optional<std::string> {
        return "builtin." + name;
    };

    RoutePolicy policy = lemon::parse_route_policy_collection(doc, options);
    check("router sugar parses successfully", policy.classifiers.size() == 1);
    check("router sugar synthesizes the __router llm classifier",
          policy.classifiers.count("__router") == 1 &&
              policy.classifiers.at("__router")->type() == "llm");

    const auto& labels = policy.classifiers.at("__router")->labels();
    check("classifier labels keep authored candidate names",
          labels.size() == 2 && labels[0] == "Qwen3-8B-GGUF" &&
              labels[1] == "Qwen3.5-35B-A3B-GGUF");

    check("one identity rule per candidate, route_to canonicalized",
          policy.rules.size() == 2 &&
              policy.rules[0].route_to == "builtin.Qwen3-8B-GGUF" &&
              policy.rules[1].route_to == "builtin.Qwen3.5-35B-A3B-GGUF");

    // End to end through the engine: the LLM replies with the AUTHORED name,
    // the decision routes to the CANONICAL id, and the trace identifies the
    // tested label. This is the regression the review called out: canonical
    // labels would make this reply unmatchable and silently fall to default.
    lemon::testing::FakeClassifierServices fake;
    fake.set_chat_reply("builtin.Qwen3-1.7B-GGUF",
        "{\"model\": \"Qwen3.5-35B-A3B-GGUF\", \"rationale\": \"Hard reasoning\"}");
    RoutingPolicyEngine engine(std::move(policy), fake.make());
    Decision decision = engine.route(request("prove this theorem"), true);
    check("authored reply routes to canonical candidate",
          decision.route_to == "builtin.Qwen3.5-35B-A3B-GGUF" && !decision.default_used);

    bool winning_label_traced = false;
    for (const auto& entry : decision.trace) {
        if (entry.condition == "classifier:__router" && entry.result &&
            entry.label == "Qwen3.5-35B-A3B-GGUF") {
            winning_label_traced = true;
        }
    }
    check("trace identifies the tested label for the winning rule", winning_label_traced);
}

static void test_classifier_capability_validation() {
    using lemon::ModelType;

    {
        json doc = fixture("l3_classifier.json");
        RoutingPolicyParseOptions options;
        options.get_model_type = [](const std::string& name) -> std::optional<ModelType> {
            if (name == "pii-detector-small") return ModelType::CLASSIFICATION;
            return ModelType::LLM;
        };
        check("classifier accepts CLASSIFICATION and LLM model types", parses_ok(doc, options));
    }
    {
        json doc = fixture("l3_classifier.json");
        RoutingPolicyParseOptions options;
        options.get_model_type = [](const std::string& name) -> std::optional<ModelType> {
            if (name == "pii-detector-small") return ModelType::EMBEDDING;
            return ModelType::LLM;
        };
        check("classifier rejects a model typed EMBEDDING",
              throws_with_options(doc, options, "cannot serve as a classifier"));
    }
    {
        json doc = fixture("l3_classifier.json");
        doc["routing"]["classifiers"][0]["type"] = "zero_shot";
        RoutingPolicyParseOptions options;
        options.get_model_type = [](const std::string& name) -> std::optional<ModelType> {
            if (name == "pii-detector-small") return ModelType::CLASSIFICATION;
            return ModelType::LLM;
        };
        check("zero_shot accepts a CLASSIFICATION model type", parses_ok(doc, options));
    }
    {
        // Unlike `classifier`, zero_shot has no LLM-as-classifier fallback.
        json doc = fixture("l3_classifier.json");
        doc["routing"]["classifiers"][0]["type"] = "zero_shot";
        RoutingPolicyParseOptions options;
        options.get_model_type = [](const std::string&) -> std::optional<ModelType> {
            return ModelType::LLM;
        };
        check("zero_shot rejects a model typed LLM",
              throws_with_options(doc, options, "cannot serve zero_shot"));
    }
    {
        auto systemone_doc = [] {
            json doc = fixture("l3_classifier.json");
            json& pii = doc["routing"]["classifiers"][0];
            pii["type"] = "systemone";
            pii.erase("labels");
            pii["default_label"] = "true";
            pii["question"] = {{"type", "noul"},
                               {"instructions", "Does the message contain personal data?"}};
            return doc;
        };
        RoutingPolicyParseOptions classification;
        classification.get_model_type = [](const std::string& name) -> std::optional<ModelType> {
            if (name == "pii-detector-small") return ModelType::CLASSIFICATION;
            return ModelType::LLM;
        };
        check("systemone accepts a CLASSIFICATION model type",
              parses_ok(systemone_doc(), classification));

        RoutingPolicyParseOptions llm;
        llm.get_model_type = [](const std::string&) -> std::optional<ModelType> {
            return ModelType::LLM;
        };
        check("systemone rejects a model typed LLM",
              throws_with_options(systemone_doc(), llm, "cannot serve systemone"));

        RoutingPolicyParseOptions onnx = classification;
        onnx.serves_systemone = [](const std::string&) { return false; };
        check("systemone rejects a classification model that does not serve /v1/systemone",
              throws_with_options(systemone_doc(), onnx, "is not a SystemOne decision model"));

        RoutingPolicyParseOptions decision = classification;
        decision.serves_systemone = [](const std::string& name) {
            return name == "pii-detector-small";
        };
        check("systemone accepts a model that serves /v1/systemone",
              parses_ok(systemone_doc(), decision));

        RoutingPolicyParseOptions loadable = decision;
        loadable.load_refusal = [](const std::string&) { return std::string(); };
        check("systemone accepts a decision model its backend would load",
              parses_ok(systemone_doc(), loadable));

        RoutingPolicyParseOptions refused = decision;
        refused.load_refusal = [](const std::string& name) {
            return name == "pii-detector-small" ? std::string("decision type 'decision2'")
                                                : std::string();
        };
        check("systemone rejects a decision model its backend refuses to load",
              throws_with_options(systemone_doc(), refused,
                                  "cannot be loaded: decision type 'decision2'"));
    }
    {
        auto doc_of = [&](const char* type) {
            json doc = fixture("l3_classifier.json");
            doc["routing"]["classifiers"][0]["type"] = type;
            return doc;
        };
        RoutingPolicyParseOptions fixed_label;
        fixed_label.get_model_type = [](const std::string& name) -> std::optional<ModelType> {
            if (name == "pii-detector-small") return ModelType::CLASSIFICATION;
            return ModelType::LLM;
        };
        fixed_label.serves_zero_shot = [](const std::string&) { return false; };
        RoutingPolicyParseOptions zero_shot = fixed_label;
        zero_shot.serves_zero_shot = [](const std::string& name) {
            return name == "pii-detector-small";
        };

        check("zero_shot accepts a model labelled zero-shot",
              parses_ok(doc_of("zero_shot"), zero_shot));
        check("zero_shot rejects a fixed-label classification model",
              throws_with_options(doc_of("zero_shot"), fixed_label, "is not a zero-shot model"));
        check("classifier accepts a fixed-label classification model",
              parses_ok(doc_of("classifier"), fixed_label));
        check("classifier rejects a model labelled zero-shot",
              throws_with_options(doc_of("classifier"), zero_shot, "use type 'zero_shot'"));
    }
    {
        json doc = fixture("l2_semantic.json");
        RoutingPolicyParseOptions options;
        options.get_model_type = [](const std::string&) -> std::optional<ModelType> {
            return ModelType::EMBEDDING;
        };
        check("semantic_similarity accepts an EMBEDDING model type", parses_ok(doc, options));
    }
    {
        json doc = fixture("l2_semantic.json");
        RoutingPolicyParseOptions options;
        options.get_model_type = [](const std::string&) -> std::optional<ModelType> {
            return ModelType::LLM;
        };
        check("semantic_similarity rejects a model typed LLM",
              throws_with_options(doc, options, "cannot serve semantic_similarity"));
    }
    {
        json doc = fixture("l3_classifier.json");
        RoutingPolicyParseOptions options;
        options.get_model_type = [](const std::string&) -> std::optional<ModelType> {
            return std::nullopt;
        };
        check("unresolvable model type is rejected, not silently accepted",
              throws_with_options(doc, options, "unresolvable type"));
    }
}

// Regression pair from PR review (fl0rianr): an inline collection component
// that isn't registered yet must have its type derived from its own inline
// definition (e.g. declared `labels`), not defaulted to a fixed type — a
// fixed-default fallback both rejects valid configs and accepts invalid ones,
// depending on which type it defaults to. This exercises the parser's side of
// that contract: as long as the resolver reports the inline definition's real
// type instead of guessing, both directions behave correctly.
static void test_inline_component_type_regression_pair() {
    using lemon::ModelType;

    json semantic_doc = fixture("l2_semantic.json");
    semantic_doc["components"] = json::array({"Qwen3-8B-GGUF", "vllm.qwen3-32b", "inline-embedder"});
    semantic_doc["routing"]["classifiers"][0]["model"] = "inline-embedder";
    {
        RoutingPolicyParseOptions options;
        options.get_model_type = [](const std::string& name) -> std::optional<ModelType> {
            if (name == "inline-embedder") return ModelType::EMBEDDING;
            return ModelType::LLM;
        };
        check("inline semantic_similarity + inline embedding definition passes",
              parses_ok(semantic_doc, options));
    }

    json classifier_doc = fixture("l3_classifier.json");
    classifier_doc["components"] = json::array(
        {"Qwen3-8B-GGUF", "vllm.qwen3-32b", "inline-embedder", "jailbreak-detector-small"});
    classifier_doc["routing"]["classifiers"][0]["model"] = "inline-embedder";
    {
        RoutingPolicyParseOptions options;
        options.get_model_type = [](const std::string& name) -> std::optional<ModelType> {
            if (name == "inline-embedder") return ModelType::EMBEDDING;
            return ModelType::LLM;
        };
        check("inline classifier + that same inline embedding definition fails",
              throws_with_options(classifier_doc, options, "cannot serve as a classifier"));
    }
}

// on_truncation reaches a case on_error cannot: a score computed from cut text
// succeeds, so only this field can turn it into a failure.
static void test_on_truncation_validation() {
    auto zero_shot_doc = [](const char* on_truncation) {
        json doc = fixture("l3_classifier.json");
        doc["routing"]["classifiers"][0]["type"] = "zero_shot";
        if (on_truncation != nullptr) {
            doc["routing"]["classifiers"][0]["on_truncation"] = on_truncation;
        }
        return doc;
    };
    RoutingPolicyParseOptions options;
    options.get_model_type = [](const std::string&) -> std::optional<lemon::ModelType> {
        return lemon::ModelType::CLASSIFICATION;
    };

    check("zero_shot accepts on_truncation fail", parses_ok(zero_shot_doc("fail"), options));
    check("zero_shot accepts on_truncation score", parses_ok(zero_shot_doc("score"), options));
    check("on_truncation is optional", parses_ok(zero_shot_doc(nullptr), options));
    check("on_truncation rejects an unknown value",
          throws_with_options(zero_shot_doc("match_true"), options,
                              "on_truncation must be score or fail"));

    auto classifier_doc = [](const char* on_truncation) {
        json doc = fixture("l3_classifier.json");
        if (on_truncation != nullptr) {
            doc["routing"]["classifiers"][0]["on_truncation"] = on_truncation;
        }
        return doc;
    };
    check("classifier accepts on_truncation fail",
          parses_ok(classifier_doc("fail"), options));
    check("classifier accepts on_truncation score",
          parses_ok(classifier_doc("score"), options));
    check("classifier rejects an unknown on_truncation",
          throws_with_options(classifier_doc("match_true"), options,
                              "on_truncation must be score or fail"));

    RoutingPolicyParseOptions llm_options;
    llm_options.get_model_type = [](const std::string&) -> std::optional<lemon::ModelType> {
        return lemon::ModelType::LLM;
    };
    check("chat-backed classifier rejects on_truncation",
          throws_with_options(classifier_doc("fail"), llm_options,
                              "a chat model reports no truncation"));
    check("chat-backed classifier still parses without on_truncation",
          parses_ok(classifier_doc(nullptr), llm_options));

    // The types that are not model-backed never see a token window, so the
    // option is refused rather than silently inert.
    json wrong_type = fixture("l3_classifier.json");
    wrong_type["routing"]["classifiers"][0]["type"] = "keyword";
    wrong_type["routing"]["classifiers"][0]["on_truncation"] = "fail";
    check("on_truncation is rejected on a type that reads no token window",
          throws_with_options(wrong_type, options,
                              "on_truncation is accepted on the model-backed types"));
}

static void test_schema_parser_key_parity() {
    json schema = load_json_file(ROUTING_SCHEMA_FILE);
    check_keys("root keys match schema",
               lemon::routing_policy_root_keys(),
               schema_property_keys(schema["properties"]));
    check_keys("routing keys match schema",
               lemon::routing_block_keys(),
               schema_property_keys(schema["$defs"]["routing"]["properties"]));
    check_keys("router sugar keys match schema",
               lemon::routing_router_keys(),
               schema_property_keys(schema["$defs"]["router_sugar"]["properties"]));
    check_keys("classifier keys match schema",
               lemon::routing_classifier_keys(),
               schema_property_keys(schema["$defs"]["classifier"]["properties"]));
    check_keys("rule keys match schema",
               lemon::routing_rule_keys(),
               schema_property_keys(schema["$defs"]["rule"]["properties"]));
    check_keys("match expr keys match schema",
               lemon::routing_match_expr_keys(),
               schema_property_keys(schema["$defs"]["match_expr"]["properties"]));
    check_keys("metadata keys match schema",
               lemon::routing_metadata_match_keys(),
               schema_property_keys(schema["$defs"]["metadata_match"]["properties"]));
}

static std::vector<std::string> registry_schema_mismatches(const json& schema) {
    using namespace lemon::routing_internal;
    std::vector<std::string> problems;
    const json& classifier = schema["$defs"]["classifier"];
    std::set<std::string> enum_types;
    for (const auto& t : classifier["properties"]["type"]["enum"]) {
        enum_types.insert(t.get<std::string>());
    }
    std::set<std::string> blocks;
    std::set<std::string> schema_window;
    for (const auto& rule : classifier.value("allOf", json::array())) {
        const json& when = rule.value("if", json::object());
        if (when.contains("properties") && when["properties"].contains("type") &&
            when["properties"]["type"].contains("const")) {
            blocks.insert(when["properties"]["type"]["const"].get<std::string>());
        }
        if (when.value("required", json::array()) == json::array({"on_truncation"})) {
            for (const auto& t : rule["then"]["properties"]["type"]["enum"]) {
                schema_window.insert(t.get<std::string>());
            }
        }
    }
    std::set<std::string> registry;
    std::set<std::string> registry_window;
    for (const auto& d : classifier_types()) {
        registry.insert(d.type);
        if (d.reads_token_window) registry_window.insert(d.type);
        if (!enum_types.count(d.type)) problems.push_back(d.type + ": not in the schema type enum");
        if (!blocks.count(d.type)) problems.push_back(d.type + ": no if/then block in the schema");
    }
    const auto& reserved = reserved_classifier_types();
    for (const auto& t : enum_types) {
        const bool is_reserved = std::find(reserved.begin(), reserved.end(), t) != reserved.end();
        if (!registry.count(t) && !is_reserved) {
            problems.push_back(t + ": in the schema enum, but neither registered nor reserved");
        }
        if (registry.count(t) && is_reserved) problems.push_back(t + ": registered and reserved");
    }
    if (registry_window != schema_window) {
        problems.push_back("the types that accept on_truncation differ from the schema");
    }
    return problems;
}

static void test_classifier_registry_matches_schema() {
    const json schema = load_json_file(ROUTING_SCHEMA_FILE);
    const std::vector<std::string> problems = registry_schema_mismatches(schema);
    check("classifier registry matches the schema", problems.empty());
    for (const auto& p : problems) std::printf("  %s\n", p.c_str());

    // The comparison itself must notice drift in each list it reads.
    json missing_type = schema;
    auto& types = missing_type["$defs"]["classifier"]["properties"]["type"]["enum"];
    const auto cost_type = std::find(types.begin(), types.end(), json("cost"));
    check("schema lists the cost classifier type", cost_type != types.end());
    if (cost_type != types.end()) types.erase(cost_type);
    json extra_type = schema;
    extra_type["$defs"]["classifier"]["properties"]["type"]["enum"].push_back("not_a_type");
    json window = schema;
    for (auto& rule : window["$defs"]["classifier"]["allOf"]) {
        if (rule["if"].value("required", json::array()) == json::array({"on_truncation"})) {
            rule["then"]["properties"]["type"]["enum"].push_back("llm");
        }
    }
    check("a type missing from the schema enum is reported",
          !registry_schema_mismatches(missing_type).empty());
    check("an unknown type in the schema enum is reported",
          !registry_schema_mismatches(extra_type).empty());
    check("a different on_truncation type list is reported",
          !registry_schema_mismatches(window).empty());
}

// collect_policy_helper_models is the residency seam: it must return exactly the
// backend models a policy's classifiers keep resident (the routing-helper set),
// as the sorted, de-duplicated union across classifiers — and must exclude the
// user-facing candidates, which load as Standard residency when selected.
static void test_collect_policy_helper_models() {
    // Two same-type classifiers (pii + jailbreak): both models are helpers, and
    // the candidates (Qwen3-8B-GGUF, vllm.qwen3-32b) must NOT appear.
    {
        RoutePolicy policy = lemon::parse_route_policy_collection(fixture("l3_classifier.json"));
        std::vector<std::string> helpers = lemon::collect_policy_helper_models(policy);
        check("classifier policy helpers are the sorted classifier-model union",
              helpers == std::vector<std::string>{"jailbreak-detector-small",
                                                  "pii-detector-small"});
    }

    // semantic_similarity: the embedding model is the sole helper.
    {
        RoutePolicy policy = lemon::parse_route_policy_collection(fixture("l2_semantic.json"));
        std::vector<std::string> helpers = lemon::collect_policy_helper_models(policy);
        check("semantic policy helper is the embedding model",
              helpers == std::vector<std::string>{"nomic-embed-text-v1.5-GGUF"});
    }

    // routing.router sugar: the router LLM is the helper; the identity-rule
    // candidates it can select are not.
    {
        RoutePolicy policy = lemon::parse_route_policy_collection(fixture("l0a_llm_router.json"));
        std::vector<std::string> helpers = lemon::collect_policy_helper_models(policy);
        check("llm-router policy helper is the router model only",
              helpers == std::vector<std::string>{"Qwen3-1.7B-GGUF"});
    }

    // Deterministic-only policy: no classifiers, so no helpers to keep resident.
    {
        RoutePolicy policy = lemon::parse_route_policy_collection(fixture("l1_keywords.json"));
        check("deterministic policy needs no helpers",
              lemon::collect_policy_helper_models(policy).empty());
    }
}

static void test_router_only_keys_are_root_keys_and_read_back() {
    std::map<std::string, json> extras;
    for (const auto& key : lemon::route_policy_only_keys()) {
        check(("the parser accepts the router key " + key).c_str(),
              lemon::routing_policy_root_keys().count(key) == 1);
        extras[key] = json::object();
    }
    const json fields = lemon::route_policy_fields_from_extras(extras);
    for (const auto& key : lemon::route_policy_only_keys()) {
        check(("a stored row reads back the router key " + key).c_str(),
              fields.contains(key));
    }
}

// Each classifier entry checked against a model of each kind, and the exact parser
// message. "<accepted>" means the policy parses. Clients can match the text, and a
// check whose resolver is not configured is skipped.
static void test_classifier_model_check_messages_are_stable() {
    using lemon::ModelType;
    struct Facts {
        ModelType type;
        bool zero_shot;
        bool systemone;
    };
    const std::map<std::string, Facts> models = {
        {"chat", {ModelType::LLM, false, false}},
        {"clf", {ModelType::CLASSIFICATION, false, false}},
        {"zs", {ModelType::CLASSIFICATION, true, false}},
        {"dm", {ModelType::CLASSIFICATION, true, true}},
        {"emb", {ModelType::EMBEDDING, false, false}},
        {"broken", {ModelType::CLASSIFICATION, true, false}},
    };
    RoutingPolicyParseOptions resolvers;
    resolvers.get_model_type = [&models](const std::string& name) -> std::optional<ModelType> {
        auto it = models.find(name);
        if (it == models.end()) return std::nullopt;
        return it->second.type;
    };
    resolvers.serves_zero_shot = [&models](const std::string& name) {
        auto it = models.find(name);
        return it != models.end() && it->second.zero_shot;
    };
    resolvers.serves_systemone = [&models](const std::string& name) {
        auto it = models.find(name);
        return it != models.end() && it->second.systemone;
    };
    resolvers.load_refusal = [](const std::string& name) -> std::string {
        return name == "broken" ? "it needs a GPU" : "";
    };

    const json cases = json::parse(R"json([
        ["classifier + chat model", {"id": "c", "type": "classifier", "model": "chat", "labels": ["a"]}, true, "<accepted>"],
        ["classifier + classification model", {"id": "c", "type": "classifier", "model": "clf", "labels": ["a"]}, true, "<accepted>"],
        ["classifier + embedding model", {"id": "c", "type": "classifier", "model": "emb", "labels": ["a"]}, true, "routing.classifiers[0].model 'emb' has type 'embedding', which cannot serve as a classifier (needs an LLM or classification model)"],
        ["classifier + chat model + on_truncation", {"id": "c", "type": "classifier", "model": "chat", "labels": ["a"], "on_truncation": "fail"}, true, "routing.classifiers[0].on_truncation needs a classification model; 'chat' is an LLM, and a chat model reports no truncation"],
        ["classifier + zero-shot model", {"id": "c", "type": "classifier", "model": "zs", "labels": ["a"]}, true, "routing.classifiers[0].model 'zs' is a zero-shot model, which needs its labels with every request; use type 'zero_shot'"],
        ["classifier + decision model", {"id": "c", "type": "classifier", "model": "dm", "labels": ["a"]}, true, "routing.classifiers[0].model 'dm' is a zero-shot model, which needs its labels with every request; use type 'zero_shot'"],
        ["zero_shot + zero-shot model", {"id": "c", "type": "zero_shot", "model": "zs", "labels": ["a"]}, true, "<accepted>"],
        ["zero_shot + decision model", {"id": "c", "type": "zero_shot", "model": "dm", "labels": ["a"]}, true, "<accepted>"],
        ["zero_shot + chat model", {"id": "c", "type": "zero_shot", "model": "chat", "labels": ["a"]}, true, "routing.classifiers[0].model 'chat' has type 'llm', which cannot serve zero_shot (needs a classification model)"],
        ["zero_shot + fixed-label classifier", {"id": "c", "type": "zero_shot", "model": "clf", "labels": ["a"]}, true, "routing.classifiers[0].model 'clf' is not a zero-shot model (needs the 'zero-shot' label); a fixed-label classifier refuses per-request labels, so use type 'classifier'"],
        ["zero_shot + embedding model", {"id": "c", "type": "zero_shot", "model": "emb", "labels": ["a"]}, true, "routing.classifiers[0].model 'emb' has type 'embedding', which cannot serve zero_shot (needs a classification model)"],
        ["systemone + decision model", {"id": "c", "type": "systemone", "model": "dm", "question": {"type": "noul", "instructions": "q"}}, true, "<accepted>"],
        ["systemone + chat model", {"id": "c", "type": "systemone", "model": "chat", "question": {"type": "noul", "instructions": "q"}}, true, "routing.classifiers[0].model 'chat' has type 'llm', which cannot serve systemone (needs a classification model)"],
        ["systemone + zero-shot model", {"id": "c", "type": "systemone", "model": "zs", "question": {"type": "noul", "instructions": "q"}}, true, "routing.classifiers[0].model 'zs' is not a SystemOne decision model (needs the 'systemone' label on a backend that answers /v1/systemone, such as llamacpp)"],
        ["semantic_similarity + embedding model", {"id": "c", "type": "semantic_similarity", "model": "emb", "reference_phrases": {"x": ["y"]}}, true, "<accepted>"],
        ["semantic_similarity + chat model", {"id": "c", "type": "semantic_similarity", "model": "chat", "reference_phrases": {"x": ["y"]}}, true, "routing.classifiers[0].model 'chat' has type 'llm', which cannot serve semantic_similarity (needs an embedding model)"],
        ["llm + chat model", {"id": "c", "type": "llm", "model": "chat", "prompt": "p", "labels": ["a"]}, true, "<accepted>"],
        ["llm + embedding model", {"id": "c", "type": "llm", "model": "emb", "prompt": "p", "labels": ["a"]}, true, "<accepted>"],
        ["cost, no model", {"id": "c", "type": "cost", "labels": ["chat"]}, true, "<accepted>"],
        ["unresolvable model type", {"id": "c", "type": "zero_shot", "model": "ghost", "labels": ["a"]}, true, "routing.classifiers[0].model 'ghost' has an unresolvable type; cannot validate it as a 'zero_shot'"],
        ["model that cannot load", {"id": "c", "type": "zero_shot", "model": "broken", "labels": ["a"]}, true, "routing.classifiers[0].model 'broken' cannot be loaded: it needs a GPU"],
        ["on_truncation on llm", {"id": "c", "type": "llm", "model": "chat", "prompt": "p", "labels": ["a"], "on_truncation": "fail"}, true, "routing.classifiers[0].on_truncation is accepted on the model-backed types ('classifier', 'zero_shot' and 'systemone'), not 'llm', which reads no token window it can overflow"],
        ["on_truncation on unknown type", {"id": "c", "type": "nope", "model": "chat", "on_truncation": "fail"}, true, "routing.classifiers[0].on_truncation is accepted on the model-backed types ('classifier', 'zero_shot' and 'systemone'), not 'nope', which reads no token window it can overflow"],
        ["bad on_truncation value", {"id": "c", "type": "zero_shot", "model": "zs", "labels": ["a"], "on_truncation": "maybe"}, true, "routing.classifiers[0].on_truncation must be score or fail"],
        ["no resolvers: zero_shot + chat model", {"id": "c", "type": "zero_shot", "model": "chat", "labels": ["a"]}, false, "<accepted>"],
        ["no resolvers: systemone + chat model", {"id": "c", "type": "systemone", "model": "chat", "question": {"type": "noul", "instructions": "q"}}, false, "<accepted>"],
        ["no resolvers: classifier + embedding model", {"id": "c", "type": "classifier", "model": "emb", "labels": ["a"]}, false, "<accepted>"]
    ])json");
    for (const auto& c : cases) {
        const std::string name = c[0].get<std::string>();
        const std::string expected = c[3].get<std::string>();
        json doc = {
            {"version", "1"},
            {"recipe", "collection.router"},
            {"components", {"chat", "clf", "zs", "dm", "emb", "ghost", "broken"}},
            {"routing", {
                {"candidates", {"chat"}},
                {"default_model", "chat"},
                {"classifiers", json::array({c[1]})},
                {"rules", {{{"id", "r"}, {"match", {{"keywords_any", {"x"}}}}, {"route_to", "chat"}}}},
            }},
        };
        std::string actual = "<accepted>";
        try {
            lemon::parse_route_policy_collection(
                doc, c[2].get<bool>() ? resolvers : RoutingPolicyParseOptions{});
        } catch (const std::exception& e) {
            actual = e.what();
        }
        check(("model check message: " + name).c_str(), actual == expected);
        if (actual != expected) {
            std::printf("    expected: %s\n    actual:   %s\n", expected.c_str(), actual.c_str());
        }
    }
}

// Each condition leaf and the exact message it gets, from the parser or from the
// build of its condition. "<accepted>" means the policy parses and compiles. Clients
// can match the text, and a leaf with two bad keys reports the first family's.
static void test_condition_leaf_messages_are_stable() {
    const json cases = json::parse(R"json([
        ["keywords_any not an array", {"keywords_any": "x"}, "routing.rules[0].match.keywords_any must be a non-empty array"],
        ["keywords_any empty", {"keywords_any": []}, "routing.rules[0].match.keywords_any must be a non-empty array"],
        ["keywords_any empty string", {"keywords_any": [""]}, "routing.rules[0].match.keywords_any[0] must be a non-empty string"],
        ["keywords_all not strings", {"keywords_all": [1]}, "routing.rules[0].match.keywords_all[0] must be a non-empty string"],
        ["keywords_any valid", {"keywords_any": ["def "]}, "<accepted>"],
        ["regex not a string", {"regex": 5}, "routing.rules[0].match.regex must be a non-empty string"],
        ["regex empty", {"regex": ""}, "routing.rules[0].match.regex must be a non-empty string"],
        ["regex invalid ECMAScript", {"regex": "("}, "regex pattern is not valid ECMAScript: *"],
        ["regex catastrophic", {"regex": "(a+)+$"}, "regex pattern is prone to catastrophic backtracking (nested unbounded quantifier such as (X+)+); rewrite to avoid the nesting"],
        ["regex valid", {"regex": "\\bssn\\b"}, "<accepted>"],
        ["min_chars negative", {"min_chars": -1}, "routing.rules[0].match.min_chars must be a non-negative integer"],
        ["max_chars fraction", {"max_chars": 1.5}, "routing.rules[0].match.max_chars must be a non-negative integer"],
        ["min_total_chars string", {"min_total_chars": "3"}, "routing.rules[0].match.min_total_chars must be a non-negative integer"],
        ["max_total_chars boolean", {"max_total_chars": true}, "routing.rules[0].match.max_total_chars must be a non-negative integer"],
        ["min_chars above max_chars", {"min_chars": 9, "max_chars": 2}, "<accepted>"],
        ["min_turns negative", {"min_turns": -1}, "routing.rules[0].match.min_turns must be a non-negative integer"],
        ["max_turns string", {"max_turns": "x"}, "routing.rules[0].match.max_turns must be a non-negative integer"],
        ["min_turns above max_turns", {"min_turns": 5, "max_turns": 2}, "routing.rules[0].match has min_turns greater than max_turns"],
        ["min_turns valid", {"min_turns": 3}, "<accepted>"],
        ["has_tools string", {"has_tools": "yes"}, "routing.rules[0].match.has_tools must be a boolean"],
        ["has_images number", {"has_images": 1}, "routing.rules[0].match.has_images must be a boolean"],
        ["metadata not an object", {"metadata": "x"}, "routing.rules[0].match.metadata must be an object"],
        ["metadata unknown key", {"metadata": {"key": "k", "equals": "v", "foo": 1}}, "routing.rules[0].match.metadata contains unknown key 'foo'"],
        ["metadata no key", {"metadata": {"equals": "v"}}, "routing.rules[0].match.metadata is missing required key 'key'"],
        ["metadata no comparator", {"metadata": {"key": "k"}}, "routing.rules[0].match.metadata must contain exactly one comparator: equals, any, exists, gte, or lte"],
        ["metadata two comparators", {"metadata": {"key": "k", "equals": "v", "exists": true}}, "routing.rules[0].match.metadata must contain exactly one comparator: equals, any, exists, gte, or lte"],
        ["metadata equals number", {"metadata": {"key": "k", "equals": 5}}, "routing.rules[0].match.metadata.equals must be a string"],
        ["metadata any empty", {"metadata": {"key": "k", "any": []}}, "routing.rules[0].match.metadata.any must be a non-empty array"],
        ["metadata any empty string", {"metadata": {"key": "k", "any": [""]}}, "routing.rules[0].match.metadata.any[0] must be a non-empty string"],
        ["metadata exists string", {"metadata": {"key": "k", "exists": "y"}}, "routing.rules[0].match.metadata.exists must be a boolean"],
        ["metadata gte string", {"metadata": {"key": "k", "gte": "1"}}, "routing.rules[0].match.metadata.gte must be a number"],
        ["metadata valid", {"metadata": {"key": "k", "gte": 2}}, "<accepted>"],
        ["unknown leaf key", {"nope": 1}, "routing.rules[0].match contains unknown key 'nope'"],
        ["empty leaf", {}, "routing.rules[0].match must contain at least one leaf condition"],
        ["label without classifier", {"label": "x"}, "routing.rules[0].match.label requires a classifier condition"],
        ["two bad keys: regex and min_chars", {"regex": "", "min_chars": -1}, "routing.rules[0].match.regex must be a non-empty string"],
        ["two bad keys: min_chars and max_chars", {"min_chars": -1, "max_chars": -2}, "routing.rules[0].match.min_chars must be a non-negative integer"],
        ["two bad keys: has_tools and metadata", {"has_tools": "yes", "metadata": "x"}, "routing.rules[0].match.has_tools must be a boolean"],
        ["two conditions in one leaf", {"min_chars": 5, "has_tools": true}, "<accepted>"]
    ])json");
    for (const auto& c : cases) {
        const std::string name = c[0].get<std::string>();
        const std::string expected = c[2].get<std::string>();
        const json doc = {
            {"version", "1"},
            {"recipe", "collection.router"},
            {"components", {"small", "big"}},
            {"routing", {
                {"candidates", {"small", "big"}},
                {"default_model", "small"},
                {"rules", {{{"id", "r"}, {"match", c[1]}, {"route_to", "big"}}}},
            }},
        };
        std::string actual = "<accepted>";
        try {
            RoutePolicy policy = lemon::parse_route_policy_collection(doc);
            RoutingPolicyEngine engine(std::move(policy), lemon::ClassifierServices{});
        } catch (const std::exception& e) {
            actual = e.what();
        }
        // A trailing '*' matches a prefix: the rest is the standard library's own
        // regex error text, which differs between MSVC, libstdc++ and libc++.
        const bool prefix = expected.back() == '*';
        const bool same = prefix ? actual.rfind(expected.substr(0, expected.size() - 1), 0) == 0
                                 : actual == expected;
        check(("condition leaf message: " + name).c_str(), same);
        if (!same) {
            std::printf("    expected: %s\n    actual:   %s\n", expected.c_str(), actual.c_str());
        }
    }
}

// Each condition key belongs to one family, and each family builds exactly the
// keys it validates, so the parser and the engine accept the same keys.
static void test_condition_families_are_consistent() {
    std::map<std::string, int> owners;
    bool factories_match_keys = true;
    for (const auto& family : lemon::routing_internal::condition_families()) {
        std::set<std::string> keys(family.keys.begin(), family.keys.end());
        std::set<std::string> built;
        for (const auto& [key, factory] : family.factories) {
            built.insert(key);
        }
        factories_match_keys = factories_match_keys && keys == built && family.validate;
        for (const auto& key : family.keys) {
            ++owners[key];
        }
    }
    bool one_owner = !owners.empty();
    for (const auto& [key, count] : owners) {
        one_owner = one_owner && count == 1 && lemon::routing_match_expr_keys().count(key) == 1;
    }
    check("each condition key belongs to exactly one family", one_owner);
    check("each family validates and builds the same keys", factories_match_keys);
}

static std::vector<std::string> schema_required(const json& node) {
    std::vector<std::string> keys;
    for (const auto& key : node.value("required", json::array())) keys.push_back(key);
    return keys;
}

// The keys a schema `not` forbids: {"required": [...]} or {"anyOf": [{"required": [...]}]}.
static std::vector<std::string> schema_forbidden(const json& then) {
    std::vector<std::string> keys;
    if (!then.contains("not")) return keys;
    const json& forbidden = then.at("not");
    for (const auto& key : schema_required(forbidden)) keys.push_back(key);
    for (const auto& branch : forbidden.value("anyOf", json::array())) {
        for (const auto& key : schema_required(branch)) keys.push_back(key);
    }
    return keys;
}

static json classifier_doc(const json& classifier) {
    return {
        {"version", "1"},
        {"recipe", "collection.router"},
        {"components", {"chat", "m"}},
        {"routing", {
            {"candidates", {"chat"}},
            {"default_model", "chat"},
            {"classifiers", json::array({classifier})},
            {"rules", {{{"id", "r"}, {"match", {{"keywords_any", {"x"}}}}, {"route_to", "chat"}}}},
        }},
    };
}

// The schema's per-type rules and the parser must agree: removing a key the schema
// requires, or adding a key it forbids, must be refused by the parser too.
static void test_classifier_schema_rules_match_the_parser() {
    const json samples = json::parse(R"json({
        "classifier": {"id": "c", "type": "classifier", "model": "m"},
        "zero_shot": {"id": "c", "type": "zero_shot", "model": "m", "labels": ["a"]},
        "systemone": {"id": "c", "type": "systemone", "model": "m",
                      "question": {"type": "noul", "instructions": "q"}},
        "semantic_similarity": {"id": "c", "type": "semantic_similarity", "model": "m",
                                "reference_phrases": {"x": ["y"]}},
        "llm": {"id": "c", "type": "llm", "model": "m", "prompt": "p", "labels": ["a"]},
        "cost": {"id": "c", "type": "cost", "labels": ["chat"]}
    })json");
    const json values = json::parse(R"json({
        "model": "m", "prompt": "p", "labels": ["chat"], "reference_phrases": {"x": ["y"]},
        "question": {"type": "noul", "instructions": "q"}
    })json");
    const json schema = load_json_file(ROUTING_SCHEMA_FILE);
    const json& classifier_schema = schema["$defs"]["classifier"];
    // The schema forbids these keys and main's parser has always accepted them, so
    // refusing them changes what /v1/pull accepts: a separate PR. When the parser
    // refuses one, its check here fails; remove it from this list.
    const std::set<std::string> known_gaps = {"cost.model", "cost.prompt",
                                              "cost.reference_phrases"};

    std::set<std::string> claimed;
    for (const auto& key : schema_required(classifier_schema)) claimed.insert(key);
    for (const auto& descriptor : lemon::routing_internal::classifier_types()) {
        const std::string& type = descriptor.type;
        const json then = json::parse(descriptor.schema).at("then");
        if (!samples.contains(type)) {
            check(("classifier type " + type + " has a sample in this test").c_str(), false);
            continue;
        }
        const json& sample = samples.at(type);
        check(("the " + type + " sample parses").c_str(),
              parses_ok(classifier_doc(sample), RoutingPolicyParseOptions{}));
        for (const auto& key : schema_required(then)) {
            claimed.insert(key);
            json missing = sample;
            missing.erase(key);
            check(("the parser refuses " + type + " without " + key + ", as the schema does").c_str(),
                  !parses_ok(classifier_doc(missing), RoutingPolicyParseOptions{}));
        }
        for (const auto& key : schema_forbidden(then)) {
            claimed.insert(key);
            json extra = sample;
            extra[key] = values.at(key);
            const bool accepted = parses_ok(classifier_doc(extra), RoutingPolicyParseOptions{});
            if (known_gaps.count(type + "." + key)) {
                check(("known gap: the parser still accepts " + type + " with " + key).c_str(),
                      accepted);
                continue;
            }
            check(("the parser refuses " + type + " with " + key + ", as the schema does").c_str(),
                  !accepted);
        }
        const json properties = then.value("properties", json::object());
        for (const auto& [key, _] : properties.items()) {
            claimed.insert(key);
        }
    }

    // Keys every type reads before it knows its type (ClassifierCommon and
    // parse_default_label). Each other key must be named by some type's schema rule.
    for (const char* key : {"on_error", "on_truncation", "default_label"}) claimed.insert(key);
    for (const auto& key : lemon::routing_classifier_keys()) {
        check(("classifier key " + key + " is used by a type or by every type").c_str(),
              claimed.count(key) == 1);
    }
}

int main() {
    test_classifier_schema_rules_match_the_parser();
    test_condition_families_are_consistent();
    test_condition_leaf_messages_are_stable();
    test_classifier_model_check_messages_are_stable();
    test_router_only_keys_are_root_keys_and_read_back();
    test_parse_keywords_fixture_and_route();
    test_component_resolver_canonicalizes_policy();
    test_validation_errors_are_clear();
    test_router_sugar_desugars_and_canonicalizes();
    test_classifier_capability_validation();
    test_inline_component_type_regression_pair();
    test_on_truncation_validation();
    test_schema_parser_key_parity();
    test_classifier_registry_matches_schema();
    test_collect_policy_helper_models();

    if (g_failures == 0) {
        std::printf("All routing policy parser tests passed.\n");
    } else {
        std::printf("%d routing policy parser test(s) failed.\n", g_failures);
    }
    return g_failures == 0 ? 0 : 1;
}
