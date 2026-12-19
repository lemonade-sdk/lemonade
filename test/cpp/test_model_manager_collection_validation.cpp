// Tests for ModelManager collection registration validation relevant to
// collection.router policy loading (#2383).

#include "lemon/model_manager.h"
#include "lemon/routing_policy.h"
#include "lemon/models/alias_manager.h"
#include "lemon/models/artifact_store.h"
#include "lemon/models/change_notifier.h"
#include "lemon/models/ingest_collections.h"
#include "lemon/models/model_errors.h"
#include "lemon/models/store.h"
#include "support/test_state_isolation.h"

#include <filesystem>
#include <fstream>

#include <cstdio>
#include <map>
#include <optional>
#include <string>

using lemon::ModelInfo;
using lemon::ModelManager;
using lemon::ModelManagerConfig;
using lemon::json;
using lemon::models::BackendAvailability;
using lemon::models::RecipeAvailability;

// The machine these tests mean: plenty of RAM, and no NPU. Registering a ryzenai
// model then stays filtered wherever the suite runs, NPU hosts included.
static BackendAvailability machine_without_npu() {
    BackendAvailability availability;
    availability.system_ram_gb = 64.0;
    availability.largest_mem_pool_gb = 48.0;
    availability.processor = "Declared for the test";
    availability.recipes["ryzenai-llm"] =
        RecipeAvailability{"the test machine has no NPU", "", false};
    return availability;
}

static int g_failures = 0;

static void check(const char* name, bool ok) {
    std::printf("[%s] %s\n", ok ? "PASS" : "FAIL", name);
    if (!ok) ++g_failures;
}

static json component_def(const std::string& name) {
    return json{
        {"model_name", name},
        {"recipe", "llamacpp"},
        {"checkpoint", "example/" + name + ":Q4_K_M"},
    };
}

static json valid_router_collection() {
    return json{
        {"model_name", "user.RouterKit"},
        {"version", "1"},
        {"recipe", "collection.router"},
        {"components", {"local", "remote", "pii-detector"}},
        {"models", {
            component_def("local"),
            component_def("remote"),
            component_def("pii-detector"),
        }},
        {"routing", {
            {"candidates", {"local", "remote"}},
            {"default_model", "local"},
            {"classifiers", {{
                {"id", "pii"},
                {"type", "classifier"},
                {"model", "pii-detector"},
                {"labels", {"PII", "NO_PII"}},
                {"default_label", "PII"},
                {"on_error", "match_true"},
            }}},
            {"rules", {{
                {"id", "private-local"},
                {"match", {{"classifier", "pii"}, {"min_score", 0.5}}},
                {"route_to", "local"},
                {"outputs", {{"verdict", "warn"}}},
            }, {
                {"id", "code-remote"},
                {"match", {{"keywords_any", {"def ", "stack trace"}}}},
                {"route_to", "remote"},
            }}},
        }},
    };
}

static bool error_contains(const std::optional<std::string>& error,
                           const std::string& needle) {
    return error.has_value() && error->find(needle) != std::string::npos;
}

static void test_accepts_valid_router_policy(ModelManager& manager) {
    json doc = valid_router_collection();
    auto err = manager.validate_collection_request("user.RouterKit", doc);
    check("valid collection.router request passes validation", !err.has_value());
}

static void test_rejects_bad_routing(ModelManager& manager) {
    json doc = valid_router_collection();
    doc["routing"]["rules"][0]["route_to"] = "missing";
    auto err = manager.validate_collection_request("user.RouterKit", doc);
    check("invalid route_to in routing is rejected",
          error_contains(err, "Invalid collection.router routing policy") &&
          error_contains(err, "not declared in collection.components"));

    json bad_band = valid_router_collection();
    bad_band["routing"]["rules"][0]["match"]["min_score"] = 0.9;
    bad_band["routing"]["rules"][0]["match"]["max_score"] = 0.1;
    err = manager.validate_collection_request("user.RouterKit", bad_band);
    check("invalid score band is rejected",
          error_contains(err, "min_score greater than max_score"));

    json bad_regex = valid_router_collection();
    bad_regex["routing"]["rules"][1]["match"] = {{"regex", "(a+)+"}};
    err = manager.validate_collection_request("user.RouterKit", bad_regex);
    check("compile-time leaf validation rejects catastrophic regex",
          error_contains(err, "catastrophic backtracking"));
}

// Build a minimal router whose single classifier of `type` is backed by the
// given inline model definition. `local` is the only candidate.
static json router_with_classifier(const std::string& type,
                                   const json& classifier_model_def) {
    const std::string cmodel = classifier_model_def.value("model_name", "clf");
    json classifier = {{"id", "clf"}, {"type", type}, {"model", cmodel}};
    json match;
    if (type == "semantic_similarity") {
        classifier["reference_phrases"] = {{"coding", {"write code"}}};
        match = {{"classifier", "clf"}, {"label", "coding"}, {"min_score", 0.5}};
    } else {
        classifier["labels"] = {"A", "B"};
        classifier["default_label"] = "A";
        match = {{"classifier", "clf"}, {"min_score", 0.5}};
    }
    return json{
        {"model_name", "user.RouterKit"},
        {"version", "1"},
        {"recipe", "collection.router"},
        {"components", {"local", cmodel}},
        {"models", {component_def("local"), classifier_model_def}},
        {"routing", {
            {"candidates", {"local"}},
            {"default_model", "local"},
            {"classifiers", {classifier}},
            {"rules", {{
                {"id", "r"},
                {"match", match},
                {"route_to", "local"},
            }}},
        }},
    };
}

// The inline type resolver must mirror registration's normalization, not just
// read explicit labels: a label-less definition still picks up legacy flags and
// the backend's default labels.
static void test_inline_capability_matches_registration(ModelManager& manager) {
    // Label-less sd-cpp -> IMAGE at registration, so it cannot be a classifier.
    json sd_clf = router_with_classifier(
        "classifier",
        json{{"model_name", "img"}, {"recipe", "sd-cpp"}, {"checkpoint", "example/img"}});
    auto err = manager.validate_collection_request("user.RouterKit", sd_clf);
    check("label-less sd-cpp rejected as classifier (backend default label 'image')",
          error_contains(err, "cannot serve as a classifier"));

    // Legacy `embedding: true` -> EMBEDDING, valid for semantic_similarity.
    json emb_sem = router_with_classifier(
        "semantic_similarity",
        json{{"model_name", "emb"}, {"recipe", "llamacpp"},
             {"checkpoint", "example/emb:Q4_K_M"}, {"embedding", true}});
    err = manager.validate_collection_request("user.RouterKit", emb_sem);
    check("legacy embedding:true accepted for semantic_similarity", !err.has_value());

    json inferred_emb_sem = router_with_classifier(
        "semantic_similarity",
        json{{"model_name", "retriever"}, {"recipe", "llamacpp"},
             {"checkpoint", "example/some-embed-model:Q4_K_M"}});
    err = manager.validate_collection_request("user.RouterKit", inferred_emb_sem);
    check("embedding checkpoint name is inferred for semantic_similarity",
          !err.has_value());

    // Label-less regular llamacpp still defaults to LLM, valid as a classifier.
    json llm_clf = router_with_classifier(
        "classifier",
        json{{"model_name", "reg"}, {"recipe", "llamacpp"},
             {"checkpoint", "example/reg:Q4_K_M"}});
    err = manager.validate_collection_request("user.RouterKit", llm_clf);
    check("label-less llamacpp still defaults to LLM (valid classifier)", !err.has_value());
}

// A zero-shot model and a fixed-label one share CLASSIFICATION, but each refuses
// the other's /classify body, so only the `zero-shot` label tells them apart.
static void test_zero_shot_label_selects_classifier_type(ModelManager& manager) {
    auto onnx_def = [](const char* name, json labels) {
        return json{{"model_name", name}, {"recipe", "onnxruntime"},
                    {"checkpoint", std::string("example/") + name}, {"labels", labels}};
    };
    const json zero_shot_def = onnx_def("zs", {"classification", "zero-shot"});
    const json fixed_def = onnx_def("fixed", {"classification"});

    check("inline zero-shot model accepted as zero_shot",
          !manager.validate_collection_request(
              "user.RouterKit", router_with_classifier("zero_shot", zero_shot_def)).has_value());
    check("inline zero-shot model rejected as classifier",
          error_contains(manager.validate_collection_request(
                             "user.RouterKit", router_with_classifier("classifier", zero_shot_def)),
                         "use type 'zero_shot'"));
    check("inline fixed-label model rejected as zero_shot",
          error_contains(manager.validate_collection_request(
                             "user.RouterKit", router_with_classifier("zero_shot", fixed_def)),
                         "is not a zero-shot model"));

    manager.register_user_model(
        "user.ZsRegistered",
        json{{"model_name", "user.ZsRegistered"}, {"recipe", "onnxruntime"},
             {"checkpoint", "example/zs-registered"},
             {"labels", {"classification", "zero-shot"}}}, "", /*allow_backend_args=*/true);
    // The inline definition omits the label: a registered model keeps its own.
    json registered = router_with_classifier(
        "classifier", onnx_def("user.ZsRegistered", {"classification"}));
    check("registered zero-shot model rejected as classifier",
          error_contains(manager.validate_collection_request("user.RouterKit", registered),
                         "use type 'zero_shot'"));

    const json decision_def = {{"model_name", "decision"}, {"recipe", "llamacpp"},
                               {"checkpoint", "example/decision:Q8_0"},
                               {"labels", {"classification", "systemone"}}};
    check("llamacpp decision model accepted as zero_shot",
          !manager.validate_collection_request(
              "user.RouterKit", router_with_classifier("zero_shot", decision_def)).has_value());
    check("llamacpp decision model rejected as classifier",
          error_contains(manager.validate_collection_request(
                             "user.RouterKit", router_with_classifier("classifier", decision_def)),
                         "use type 'zero_shot'"));
}

static void test_inferred_deployment_labels(ModelManager& manager) {
    manager.register_user_model(
        "user.zembed-1-Q4_K_M-GGUF",
        json{{"recipe", "llamacpp"},
             {"checkpoint", "example/plain-checkpoint:Q4_K_M"}},
        "", /*allow_backend_args=*/true);
    const auto embedding = manager.get_model_info("user.zembed-1-Q4_K_M-GGUF");
    check("embedding name is registered in embedding mode",
          embedding.type == lemon::ModelType::EMBEDDING &&
          lemon::has_label(embedding.labels, "embeddings") &&
          !lemon::has_label(embedding.labels, "chat"));

    manager.register_user_model(
        "user.CheckpointOnly",
        json{{"recipe", "llamacpp"},
             {"checkpoints", json{{"main", "example/my-reranker-v2:Q8_0"}}}},
        "", /*allow_backend_args=*/true);
    const auto reranking = manager.get_model_info("user.CheckpointOnly");
    check("main checkpoint name is registered in reranking mode",
          reranking.type == lemon::ModelType::RERANKING &&
          lemon::has_label(reranking.labels, "reranking") &&
          !lemon::has_label(reranking.labels, "chat"));

    manager.register_user_model(
        "user.embed-chat",
        json{{"recipe", "llamacpp"},
             {"checkpoint", "example/embed-chat:Q4_K_M"},
             {"labels", {"chat"}}},
        "", /*allow_backend_args=*/true);
    const auto explicit_chat = manager.get_model_info("user.embed-chat");
    check("explicit deployment mode takes precedence over name inference",
          explicit_chat.type == lemon::ModelType::LLM &&
          lemon::has_label(explicit_chat.labels, "chat") &&
          !lemon::has_label(explicit_chat.labels, "embeddings"));

    // A name matching two modes must fall back to the default (chat), not
    // register the illegal embeddings+reranking pair.
    manager.register_user_model(
        "user.both-modes",
        json{{"recipe", "llamacpp"},
             {"checkpoint", "example/embed-and-rerank:Q4_K_M"}},
        "", /*allow_backend_args=*/true);
    const auto both_modes = manager.get_model_info("user.both-modes");
    check("name matching two modes falls back to the default mode",
          both_modes.type == lemon::ModelType::LLM &&
          !lemon::has_label(both_modes.labels, "embeddings") &&
          !lemon::has_label(both_modes.labels, "reranking"));

    // Inference reads the checkpoint the loader would use: checkpoints.main
    // wins over a conflicting checkpoint field.
    manager.register_user_model(
        "user.main-preferred",
        json{{"recipe", "llamacpp"},
             {"checkpoint", "example/plain-thing:Q4_K_M"},
             {"checkpoints", json{{"main", "example/nomic-embed:Q4_K_M"}}}},
        "", /*allow_backend_args=*/true);
    const auto main_preferred = manager.get_model_info("user.main-preferred");
    check("checkpoints.main is read over a conflicting checkpoint field",
          main_preferred.type == lemon::ModelType::EMBEDDING &&
          lemon::has_label(main_preferred.labels, "embeddings"));

    // A remote collection manifest can carry "checkpoint": null beside a
    // valid checkpoints.main; value() throws on null, so the legacy field
    // must be read null-safely. The main checkpoint drives inference.
    manager.register_user_model(
        "user.null-checkpoint",
        json{{"recipe", "llamacpp"},
             {"checkpoint", nullptr},           // non-string: must not throw
             {"checkpoints", json{{"main", "example/nomic-embed-main:Q4_K_M"}}}},
        "", /*allow_backend_args=*/true);
    const auto null_checkpoint = manager.get_model_info("user.null-checkpoint");
    check("null checkpoint beside valid main registers without throwing",
          null_checkpoint.type == lemon::ModelType::EMBEDDING &&
          lemon::has_label(null_checkpoint.labels, "embeddings"));

    // The loader keeps an empty string main as empty - the legacy checkpoint
    // field must not resurrect a checkpoint the model never loads, even when
    // its name would infer a label.
    manager.register_user_model(
        "user.empty-main",
        json{{"recipe", "llamacpp"},
             {"checkpoint", "example/embed-thing:Q4_K_M"},
             {"checkpoints", json{{"main", ""}}}},
        "", /*allow_backend_args=*/true);
    const auto empty_main = manager.get_model_info("user.empty-main");
    check("empty string main does not fall back to the legacy checkpoint name",
          empty_main.type == lemon::ModelType::LLM &&
          !lemon::has_label(empty_main.labels, "embeddings"));
}

// A chat-indicator label (reasoning/vision/…) must not promote a non-chat
// backend to LLM. The backend's deployment capability wins, at both the model
// type (which drives runtime routing) and collection.router validation.
static void test_backend_capability_over_chat_indicator(ModelManager& manager) {
    // onnxruntime is a classification backend: reasoning:true stays CLASSIFICATION,
    // so run_classifier routes to /classify, not the (unsupported) chat path.
    manager.register_user_model(
        "user.GuardX",
        json{{"model_name", "user.GuardX"}, {"recipe", "onnxruntime"},
             {"checkpoint", "example/guard"}, {"reasoning", true}}, "", /*allow_backend_args=*/true);
    check("onnxruntime + reasoning:true is CLASSIFICATION, not LLM",
          manager.get_model_info("user.GuardX").type == lemon::ModelType::CLASSIFICATION);

    // sd-cpp is an image backend: vision:true stays IMAGE, not LLM.
    manager.register_user_model(
        "user.ImgX",
        json{{"model_name", "user.ImgX"}, {"recipe", "sd-cpp"},
             {"checkpoint", "example/img"}, {"vision", true}}, "", /*allow_backend_args=*/true);
    check("sd-cpp + vision:true is IMAGE, not LLM",
          manager.get_model_info("user.ImgX").type == lemon::ModelType::IMAGE);

    // …and the same models used as router classifiers resolve accordingly:
    // onnxruntime is accepted (CLASSIFICATION), sd-cpp is rejected (IMAGE).
    json onnx_reason = router_with_classifier(
        "classifier",
        json{{"model_name", "guard"}, {"recipe", "onnxruntime"},
             {"checkpoint", "example/guard"}, {"reasoning", true}});
    check("onnxruntime + reasoning:true accepted as classifier (CLASSIFICATION)",
          !manager.validate_collection_request("user.RouterKit", onnx_reason).has_value());

    json sd_vision = router_with_classifier(
        "classifier",
        json{{"model_name", "img"}, {"recipe", "sd-cpp"},
             {"checkpoint", "example/img"}, {"vision", true}});
    check("sd-cpp + vision:true rejected as classifier (still IMAGE)",
          error_contains(manager.validate_collection_request("user.RouterKit", sd_vision),
                         "cannot serve as a classifier"));

    // kokoro only does TTS but has no explicit labels; its default label must
    // still keep a label-less kokoro model out of the classifier path.
    json kokoro_clf = router_with_classifier(
        "classifier",
        json{{"model_name", "voice"}, {"recipe", "kokoro"}, {"checkpoint", "example/voice"}});
    check("label-less kokoro rejected as classifier (default label 'tts')",
          error_contains(manager.validate_collection_request("user.RouterKit", kokoro_clf),
                         "cannot serve as a classifier"));

    // The inverse: llamacpp serves /v1/classify only for SystemOne decision
    // models, so a `classification` label without `systemone` names a mode it
    // cannot serve. Registration refuses it rather than registering a model that
    // would fail when run_classifier reached Router::classify().
    bool rejected = false;
    try {
        manager.register_user_model(
            "user.LlamaClf",
            json{{"model_name", "user.LlamaClf"}, {"recipe", "llamacpp"},
                 {"checkpoint", "example/x:Q4_K_M"}, {"labels", {"classification"}}}, "", /*allow_backend_args=*/true);
    } catch (const lemon::InvalidModelDefinitionError&) {
        rejected = true;
    }
    check("llamacpp + labels:[classification] rejected at registration", rejected);
    check("rejected registration persists nothing",
          !manager.model_exists("user.LlamaClf"));

    // Collection import refuses the same definition up front, so validation and
    // registration cannot disagree about whether the import is legal.
    json llama_clf_label = router_with_classifier(
        "classifier",
        json{{"model_name", "xclf"}, {"recipe", "llamacpp"},
             {"checkpoint", "example/xclf:Q4_K_M"}, {"labels", {"classification"}}});
    check("llamacpp + labels:[classification] rejected as an inline component",
          error_contains(manager.validate_collection_request("user.RouterKit", llama_clf_label),
                         "cannot serve"));

    // llamacpp serves chat and embeddings, but llama-server is spawned for one
    // of them, so a model claiming both would advertise /embeddings while loaded
    // for chat. Both mode claims are servable here — it is having two that is
    // refused.
    bool two_modes_rejected = false;
    try {
        manager.register_user_model(
            "user.LlamaBoth",
            json{{"model_name", "user.LlamaBoth"}, {"recipe", "llamacpp"},
                 {"checkpoint", "example/y:Q4_K_M"}, {"labels", {"chat", "embeddings"}}}, "", /*allow_backend_args=*/true);
    } catch (const lemon::InvalidModelDefinitionError&) {
        two_modes_rejected = true;
    }
    check("llamacpp + labels:[chat, embeddings] rejected at registration",
          two_modes_rejected);
    check("rejected two-mode registration persists nothing",
          !manager.model_exists("user.LlamaBoth"));

    // The legacy capability flags are the same claim by another spelling, so the
    // rule cannot be sidestepped by writing `embedding: true` beside `chat`.
    bool flag_rejected = false;
    try {
        manager.register_user_model(
            "user.LlamaFlag",
            json{{"model_name", "user.LlamaFlag"}, {"recipe", "llamacpp"},
                 {"checkpoint", "example/z:Q4_K_M"}, {"labels", {"chat"}},
                 {"embedding", true}}, "", /*allow_backend_args=*/true);
    } catch (const lemon::InvalidModelDefinitionError&) {
        flag_rejected = true;
    }
    check("llamacpp + labels:[chat] + embedding:true rejected at registration",
          flag_rejected);

    // An LLM used as a router classifier needs no label of its own: the plain
    // chat model is a valid classifier.
    json llama_clf_bare = router_with_classifier(
        "classifier",
        json{{"model_name", "xclf2"}, {"recipe", "llamacpp"},
             {"checkpoint", "example/xclf2:Q4_K_M"}});
    check("label-less llamacpp accepted as classifier via LLM chat path",
          !manager.validate_collection_request("user.RouterKit", llama_clf_bare).has_value());

    auto systemone_router = [](const json& classifier_model_def) {
        json doc = router_with_classifier("systemone", classifier_model_def);
        json& clf = doc["routing"]["classifiers"][0];
        clf.erase("labels");
        clf["default_label"] = "true";
        clf["question"] = {{"type", "noul"}, {"instructions", "Is the message urgent?"}};
        return doc;
    };
    check("onnxruntime classifier rejected as systemone",
          error_contains(manager.validate_collection_request(
                             "user.RouterKit",
                             systemone_router(json{{"model_name", "onnxclf"},
                                                   {"recipe", "onnxruntime"},
                                                   {"checkpoint", "example/onnxclf"},
                                                   {"labels", {"classification"}}})),
                         "is not a SystemOne decision model"));
    check("onnxruntime classifier labelled systemone rejected as systemone",
          error_contains(manager.validate_collection_request(
                             "user.RouterKit",
                             systemone_router(json{{"model_name", "onnxs1"},
                                                   {"recipe", "onnxruntime"},
                                                   {"checkpoint", "example/onnxs1"},
                                                   {"labels", {"classification", "systemone"}}})),
                         "is not a SystemOne decision model"));
    check("llamacpp decision model accepted as systemone",
          !manager.validate_collection_request(
               "user.RouterKit",
               systemone_router(json{{"model_name", "decider"},
                                     {"recipe", "llamacpp"},
                                     {"checkpoint", "example/decider:Q8_0"},
                                     {"labels", {"classification", "systemone"}}}))
               .has_value());
}

// What #2748 actually promises is that the REST of the policy keeps working,
// not merely that parsing did not abort. Evaluate the parsed policy with no
// classifier backend wired up -- the runtime situation on a host missing the
// hardware -- and assert the unrelated keyword rule still routes while the
// classifier rule falls back through its on_error (match_false by default).
static void check_unrelated_rules_survive(const char* label,
                                          const lemon::ModelInfo& info) {
    if (info.route_policy == nullptr) {
        check(label, false);
        return;
    }
    lemon::RoutingPolicyEngine engine(*info.route_policy, lemon::ClassifierServices{});

    lemon::RouteContext code;
    code.input = "def foo(): pass";
    code.params.chars = code.input.size();
    const lemon::Decision code_decision = engine.route(code, /*want_trace=*/false);

    lemon::RouteContext plain;
    plain.input = "hello there";
    plain.params.chars = plain.input.size();
    const lemon::Decision plain_decision = engine.route(plain, /*want_trace=*/false);

    check(label,
          code_decision.route_to == "remote" &&
          code_decision.matched_rule == "code-remote" &&
          !code_decision.default_used &&
          plain_decision.route_to == "local" &&
          plain_decision.default_used);
}

// #2748: a classifier needing unavailable hardware (ryzenai-llm) must not
// drop the whole policy -- only that classifier fails, at evaluate() time,
// via its own on_error. Registered standalone since register_user_model
// doesn't auto-register a collection's inline `models[]`.
static void test_filtered_classifier_component_does_not_drop_policy(ModelManager& manager) {
    manager.register_user_model(
        "user.npu-clf",
        json{{"model_name", "user.npu-clf"}, {"recipe", "ryzenai-llm"},
             {"checkpoint", "example/npu-clf"}}, "", /*allow_backend_args=*/true);
    check("npu-clf is hardware-filtered (test machine has no NPU)",
          !manager.model_exists("user.npu-clf"));

    json doc = {
        {"model_name", "user.RouterFiltered"},
        {"version", "1"},
        {"recipe", "collection.router"},
        {"components", {"local", "remote", "user.npu-clf"}},
        {"routing", {
            {"candidates", {"local", "remote"}},
            {"default_model", "local"},
            {"classifiers", {{
                {"id", "clf"},
                {"type", "classifier"},
                {"model", "user.npu-clf"},
                {"labels", {"A", "B"}},
                {"default_label", "A"},
            }}},
            {"rules", {{
                {"id", "clf-rule"},
                {"match", {{"classifier", "clf"}, {"min_score", 0.5}}},
                {"route_to", "local"},
            }, {
                {"id", "code-remote"},
                {"match", {{"keywords_any", {"def ", "stack trace"}}}},
                {"route_to", "remote"},
            }}},
        }},
    };

    manager.register_user_model("user.RouterFiltered", doc, "", /*allow_backend_args=*/true);

    auto info = manager.get_model_info("user.RouterFiltered");
    check("router policy still parses when a classifier component is "
          "hardware-filtered (#2748)",
          info.route_policy != nullptr);
    check_unrelated_rules_survive(
        "deterministic rule still routes and the filtered classifier's rule "
        "falls back, with the component named canonically (#2748)",
        info);
}

// #2748 follow-up: `components` lists the canonical id, classifier
// references the bare name -- the opposite pairing from the test above.
static void test_filtered_classifier_bare_name_resolves_through_alias(ModelManager& manager) {
    manager.register_user_model(
        "user.npu-clf2",
        json{{"model_name", "user.npu-clf2"}, {"recipe", "ryzenai-llm"},
             {"checkpoint", "example/npu-clf2"}}, "", /*allow_backend_args=*/true);
    check("npu-clf2 is hardware-filtered (test machine has no NPU)",
          !manager.model_exists("user.npu-clf2"));

    json doc = {
        {"model_name", "user.RouterFilteredBare"},
        {"version", "1"},
        {"recipe", "collection.router"},
        {"components", {"local", "remote", "user.npu-clf2"}},
        {"routing", {
            {"candidates", {"local", "remote"}},
            {"default_model", "local"},
            {"classifiers", {{
                {"id", "clf"},
                {"type", "classifier"},
                {"model", "npu-clf2"},
                {"labels", {"A", "B"}},
                {"default_label", "A"},
            }}},
            {"rules", {{
                {"id", "clf-rule"},
                {"match", {{"classifier", "clf"}, {"min_score", 0.5}}},
                {"route_to", "local"},
            }, {
                {"id", "code-remote"},
                {"match", {{"keywords_any", {"def ", "stack trace"}}}},
                {"route_to", "remote"},
            }}},
        }},
    };

    manager.register_user_model("user.RouterFilteredBare", doc, "", /*allow_backend_args=*/true);

    auto info = manager.get_model_info("user.RouterFilteredBare");
    check("router policy still parses when the classifier references the "
          "filtered component by its bare name (#2748)",
          info.route_policy != nullptr);
    check_unrelated_rules_survive(
        "deterministic rule still routes and the filtered classifier's rule "
        "falls back, via the bare-name alias (#2748)",
        info);
}

// #2748 follow-up: builtin.<X> is a distinct alias form from the bare name,
// added only by compute_model_alias_maps()'s builtin.<X> pass. Uses a real
// builtin (ryzenai-llm, which the declared machine cannot run) so no
// registration is needed to test it.
static void test_filtered_classifier_builtin_prefixed_alias_resolves(ModelManager& manager) {
    check("Qwen2.5-0.5B-Instruct-NPU is hardware-filtered (test machine has no NPU)",
          !manager.model_exists("Qwen2.5-0.5B-Instruct-NPU"));

    json doc = {
        {"model_name", "user.RouterFilteredBuiltin"},
        {"version", "1"},
        {"recipe", "collection.router"},
        {"components", {"local", "remote", "Qwen2.5-0.5B-Instruct-NPU"}},
        {"routing", {
            {"candidates", {"local", "remote"}},
            {"default_model", "local"},
            {"classifiers", {{
                {"id", "clf"},
                {"type", "classifier"},
                {"model", "builtin.Qwen2.5-0.5B-Instruct-NPU"},
                {"labels", {"A", "B"}},
                {"default_label", "A"},
            }}},
            {"rules", {{
                {"id", "clf-rule"},
                {"match", {{"classifier", "clf"}, {"min_score", 0.5}}},
                {"route_to", "local"},
            }, {
                {"id", "code-remote"},
                {"match", {{"keywords_any", {"def ", "stack trace"}}}},
                {"route_to", "remote"},
            }}},
        }},
    };

    manager.register_user_model("user.RouterFilteredBuiltin", doc, "", /*allow_backend_args=*/true);

    auto info2 = manager.get_model_info("user.RouterFilteredBuiltin");
    check("router policy still parses when the classifier references a "
          "filtered builtin via its builtin.<X> alias (#2748)",
          info2.route_policy != nullptr);
    check_unrelated_rules_survive(
        "deterministic rule still routes and the filtered classifier's rule "
        "falls back, via the builtin.<X> alias (#2748)",
        info2);
}

static void test_register_preserves_routing(ModelManager& manager) {
    json doc = valid_router_collection();
    manager.register_user_model("user.RouterKit", doc, "", /*allow_backend_args=*/true);
    auto info = manager.get_model_info("user.RouterKit");
    auto it = info.extras.find("routing");
    check("registered router collection preserves routing in ModelInfo extras",
          it != info.extras.end() && it->second == doc["routing"]);
}

static void test_collection_registration_rejection_is_atomic() {
    namespace fs = std::filesystem;
    using namespace lemon::models;
    const auto root = lemon::test::make_scratch_dir("collection-atomic-registration");
    const auto file = root / "user_models.json";
    AliasManager aliases;
    ModelStore store(aliases);
    RegistryDocuments registries(json::object(), file.string());
    ModelChangeNotifier notifier;
    ModelIngest::Deps deps{nullptr, {}, {}, &registries, &store, &notifier, {}};
    ModelIngest ingest(deps);
    IngestCollections collections(deps, ingest);

    // Keep the scan's published model set while an admin adds the second row.
    json admin = component_def("AtomicB");
    admin["recipe_options"] = {{"llamacpp_args", "--threads 2"}};
    ingest.register_user_model("user.AtomicB", admin, "", true);
    const json before = *registries.pin().user;
    bool rejected = false;
    try {
        collections.register_components(json::array({"AtomicA", "AtomicB"}),
            json::array({component_def("AtomicA"), component_def("AtomicB")}),
            "", false);
    } catch (const lemon::BackendArgsAuthorizationError&) {
        rejected = true;
    }
    check("collection rejects changing concurrently registered backend args", rejected);
    check("rejected component batch preserves every registry row",
          *registries.pin().user == before);
    std::ifstream input(file);
    json disk;
    input >> disk;
    input.close();
    check("rejected component batch preserves disk registry", disk == before);
    fs::remove_all(root);
}

static void test_collection_parent_rejection_is_atomic(bool existing, bool register_only) {
    using namespace lemon::models;
    const auto root = lemon::test::make_scratch_dir("collection-parent-atomic");
    const auto file = root / "user_models.json";
    AliasManager aliases;
    ModelStore store(aliases);
    RegistryDocuments registries(json::object(), file.string());
    ModelChangeNotifier notifier;
    int options_saved = 0;
    ModelIngest ingest({nullptr, {}, {}, &registries, &store, &notifier,
        [&](ModelInfo&, bool) { ++options_saved; }});
    if (existing) {
        ingest.register_user_model("user.AtomicParent",
            {{"recipe", "collection.omni"}, {"components", {"Original"}}}, "", true);
    }
    {
        std::map<std::string, ModelInfo> rows;
        if (existing) {
            ModelInfo parent;
            parent.model_name = "user.AtomicParent";
            parent.recipe = "collection.omni";
            parent.components = {"Original"};
            rows.emplace(parent.model_name, parent);
        }
        ModelStore::Build build(store);
        build.commit(std::move(rows), nullptr, {});
    }
    json admin = component_def("AtomicB");
    admin["recipe_options"] = {{"llamacpp_args", "--threads 2"}};
    ingest.register_user_model("user.AtomicB", admin, "", true);
    const json before = *registries.pin().user;
    std::ifstream before_file(file);
    const std::string before_bytes{std::istreambuf_iterator<char>(before_file), {}};
    before_file.close();
    const json doc = {{"recipe", "collection.omni"},
        {"components", {"AtomicA", "AtomicB"}},
        {"models", {component_def("AtomicA"), component_def("AtomicB")}}};
    bool rejected = false;
    try {
        if (register_only) {
            ingest.register_model("user.AtomicParent", doc, true, true, false);
        } else {
            ingest.pull("user.AtomicParent", doc, true, nullptr, {}, false);
        }
    } catch (const lemon::BackendArgsAuthorizationError&) {
        rejected = true;
    }
    check(register_only ? "registration phase rejects component backend-args drift"
                        : "download phase rejects component backend-args drift", rejected);
    check(existing ? "rejection preserves existing parent and untouched components"
                   : "rejection leaves new parent and components absent",
          *registries.pin().user == before);
    std::ifstream after_file(file);
    const std::string after_bytes{std::istreambuf_iterator<char>(after_file), {}};
    after_file.close();
    check("rejected collection leaves registry bytes and options unchanged",
          after_bytes == before_bytes && options_saved == 0);
}

static void test_regular_inline_registration_preserves_local_components() {
    using namespace lemon::models;
    const auto root = lemon::test::make_scratch_dir("collection-regular-inline");
    AliasManager aliases;
    ModelStore store(aliases);
    RegistryDocuments registries(json::object(), (root / "user_models.json").string());
    ModelChangeNotifier notifier;
    ModelIngest ingest({nullptr, {}, {}, &registries, &store, &notifier, {}});
    json local = component_def("LocalB");
    local["recipe_options"] = {{"llamacpp_args", "--threads 2"}};
    ingest.register_user_model("user.LocalB", local, "", true);
    const json local_before = registries.pin().user->at("LocalB");
    {
        ModelInfo info;
        info.model_name = "user.LocalB";
        info.recipe = "llamacpp";
        ModelStore::Build build(store);
        build.commit({{info.model_name, info}}, nullptr, {});
    }
    const json doc = {{"recipe", "collection.omni"}, {"source", "modelscope"},
        {"components", {"NewA", "LocalB"}},
        {"models", {component_def("NewA"), component_def("LocalB")}}};
    ingest.register_model("user.RegularInline", doc, true, true, false);
    const auto saved = registries.pin().user;
    check("regular inline collection registers parent and unknown component",
        saved->contains("NewA") && saved->at("RegularInline").at("components") ==
            json::array({"user.NewA", "user.LocalB"}));
    check("regular inline import preserves known local backend arguments",
        saved->at("LocalB") == local_before);
    check("inline component inherits parent registry provenance",
        saved->at("NewA").at("source") == "modelscope");
}

static void test_registered_collection_pull_does_not_repeat_registration(bool builtin) {
    using namespace lemon::models;
    const auto root = lemon::test::make_scratch_dir("registered-collection-pull");
    AliasManager aliases;
    ModelStore store(aliases);
    RegistryDocuments registries(json::object(), (root / "user_models.json").string());
    ModelChangeNotifier notifier;
    ModelArtifactStore artifacts({[&] { return root.string(); }, {}, {}});
    ModelIngest ingest({&artifacts, {}, {}, &registries, &store, &notifier, {}});
    if (builtin) {
        ModelInfo child;
        child.model_name = "SelectedA";
        child.recipe = "llamacpp";
        child.downloaded = true;
        ModelStore::Build build(store);
        build.commit({{child.model_name, child}}, nullptr, {});
    }
    const json doc = {{"recipe", "collection.omni"},
        {"components", {"user.SelectedA"}},
        {"models", {component_def("SelectedA")}}};
    ingest.register_model("user.SelectedParent", doc, true, true, true);
    json admin = doc;
    admin["recipe_options"] = {{"llamacpp_args", "--threads 2"}};
    ingest.register_user_model("user.SelectedParent", admin, "", true);
    {
        ModelInfo parent;
        parent.model_name = "user.SelectedParent";
        parent.recipe = "collection.omni";
        parent.components = {builtin ? "SelectedA" : "user.SelectedA"};
        parent.downloaded = true;
        ModelInfo child;
        child.model_name = builtin ? "SelectedA" : "user.SelectedA";
        child.recipe = "llamacpp";
        child.downloaded = true;
        ModelStore::Build build(store);
        build.commit({{parent.model_name, parent}, {child.model_name, child}}, nullptr, {});
    }
    const json before = *registries.pin().user;
    int completed = 0;
    ingest.pull("user.SelectedParent", json::object(), true,
        [&](const lemon::DownloadProgress& progress) {
            if (progress.complete) ++completed;
            return true;
        }, {}, false);
    check("registered inline collection pull completes without registration", completed == 1);
    check("registered collection pull preserves admin arguments added after registration",
          *registries.pin().user == before);
}

static void test_registration_preserves_saved_options_across_recipes(ModelManager& manager) {
    const std::string name = "user.SavedRecipeSettings";
    const json args = {{"llamacpp_args", "--threads 2"}};
    manager.register_model(name, {{"recipe", "llamacpp"}}, true, true, true);
    manager.set_options(name, args);

    manager.register_model(name, {{"recipe", "whispercpp"}, {"recipe_options", json::object()}},
                           true, true, false);
    const json options = manager.options(name, json::object());
    check("saved arguments survive a change of recipe", options["saved"].contains("llamacpp_args") &&
          options["saved"]["llamacpp_args"] == args["llamacpp_args"]);
    check("only options for the current recipe are effective",
          !options["resolved_with"].contains("llamacpp_args"));

    manager.register_model(name, {{"recipe", "llamacpp"}, {"recipe_options", {{"ctx_size", 2048}}}},
                           true, true, false);
    const json restored = manager.get_model_info(name).recipe_options.to_json();
    check("returning to the original recipe uses operator arguments and regular settings",
          restored.value("llamacpp_args", "") == "--threads 2" && restored.value("ctx_size", 0) == 2048);
}

int main() {
    test_collection_registration_rejection_is_atomic();
    test_regular_inline_registration_preserves_local_components();
    test_registered_collection_pull_does_not_repeat_registration(false);
    test_registered_collection_pull_does_not_repeat_registration(true);
    for (bool existing : {false, true}) {
        for (bool register_only : {false, true}) {
            test_collection_parent_rejection_is_atomic(existing, register_only);
        }
    }
    ModelManagerConfig config;
    config.availability = [](const std::map<std::string, ModelInfo>&) {
        return machine_without_npu();
    };
    ModelManager manager(config);
    test_registration_preserves_saved_options_across_recipes(manager);
    test_accepts_valid_router_policy(manager);
    test_rejects_bad_routing(manager);
    test_inline_capability_matches_registration(manager);
    test_inferred_deployment_labels(manager);
    test_zero_shot_label_selects_classifier_type(manager);
    test_backend_capability_over_chat_indicator(manager);
    test_filtered_classifier_component_does_not_drop_policy(manager);
    test_filtered_classifier_bare_name_resolves_through_alias(manager);
    test_filtered_classifier_builtin_prefixed_alias_resolves(manager);
    test_register_preserves_routing(manager);

    if (g_failures == 0) {
        std::printf("All model manager collection validation tests passed.\n");
    } else {
        std::printf("%d model manager collection validation test(s) failed.\n", g_failures);
    }
    return g_failures == 0 ? 0 : 1;
}
