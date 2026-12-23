# Routing Spec

- [Summary](#summary)
- [Scope](#scope)
- [Architecture](#architecture)
- [Policy Lifecycle](#policy-lifecycle)
- [Parser](#parser)
- [Engine](#engine)
- [Classifier Types](#classifier-types)
- [Condition Families](#condition-families)
- [Classifier Services](#classifier-services)
- [Route Context](#route-context)
- [Dispatch](#dispatch)
- [Decision Output](#decision-output)
- [Validate Endpoint](#validate-endpoint)
- [Helper Models](#helper-models)
- [Fail-Open Rules](#fail-open-rules)
- [Concurrency](#concurrency)
- [Source Layout](#source-layout)
- [Generated Schema](#generated-schema)
- [Extension Recipes](#extension-recipes)
- [Tests](#tests)

## Summary

This spec defines how lemond turns a `collection.router` policy into a model choice for each request: how the policy is checked, parsed, compiled and stored, and how a request is evaluated against it.

The goals that decide the design:

- **Extension is local.** A new classifier type or a new condition family is one `.cpp` file, one registry line and one CMake line. Its parser check, build function and schema part live in that file.
- **One source of truth.** The C++ registries produce `route_policy.schema.json`. CI fails when the committed file differs.
- **Compile once.** A policy is parsed and compiled when the model store is built, not on each request.
- **Fail open.** A routing failure sends the request to `default_model` or to the requested model. It never fails the request, except for a residency conflict.

## Scope

This section lists what the design covers.

- **Covered.** The policy parser, the routing engine, the classifier type and condition registries, the classifier and cost services, the route context, dispatch from the text routes, the decision on the response, `POST /v1/routing/validate`, helper-model reconciliation, and the generated policy schema.
- **Not covered: model management.** Which models exist, name resolution and the model store are in the [Model Management Spec](model-management.md). Its [Routing Boundary](model-management.md#routing-boundary) states the split.
- **Not covered: the model runtime.** `Router` (`src/cpp/server/router.cpp`) loads, evicts and runs models. This spec covers only the calls that routing makes into it.
- **Not covered: policy semantics for authors.** What each condition and classifier type means is in [Router Policies](../router-policy.md) and in the field descriptions of `route_policy.schema.json`.
- **Tests.** See [Tests](#tests).

## Architecture

This section shows the two paths through the routing code: a policy that is registered, and a request that is routed.

```mermaid
%%{init: {"flowchart": {"curve": "linear"}}}%%
flowchart TD
  subgraph Registration
    P(["POST /v1/pull"]) --> IC["IngestCollections::validate<br/>load_route_policy(Registration)"]
    IC --> UM["user_models.json"]
    UM --> SB["Model store build<br/>ModelComposition::run: load_route_policy(StoreBuild)"]
    SB --> MI["ModelInfo<br/>route_policy, route_engine"]
    SB --> HM["StoreSnapshot::helper_models"]
    HM --> RC["Router::reconcile_routing_helpers"]
  end
  subgraph Request
    C(["chat/completions, completions, responses"]) --> D["router_dispatch()"]
    MI --> D
    D --> RX["build_route_context()"]
    RX --> E["RoutingPolicyEngine::route()"]
    E --> CS["ClassifierServices / CostServices"]
    CS --> RT["Router: embeddings, classify,<br/>systemone, chat_completion"]
    E --> DC["Decision"]
    DC --> O["x_lemonade_route, x-lemonade-route"]
  end
  V(["POST /v1/routing/validate"]) --> PR["parse_route_policy_collection()"]
  PR --> E
```

## Policy Lifecycle

This section lists each point where a policy is parsed or compiled. The parser is [`parse_route_policy_collection()`](#parser); compiling is the [`RoutingPolicyEngine`](#engine) constructor.

| When | Caller | Parse options | Compiles | Result kept |
| --- | --- | --- | --- | --- |
| `POST /v1/pull` of a `collection.router` | `IngestCollections::validate()` through `load_route_policy(..., PolicyCheck::Registration)` | live store names, then the request's inline `models[]` | yes, to refuse a rule that cannot compile | none: an error refuses the pull with `Invalid collection.router routing policy: <reason>` |
| Model store build | `ModelComposition::run()` in `models/composition.cpp`, through `load_route_policy(..., PolicyCheck::StoreBuild)` | the composed model set, then pre-filter facts for components that this host cannot run | yes | `ModelInfo::route_policy` and `ModelInfo::route_engine`, both `shared_ptr<const>` |
| A routed request | `router_dispatch()` | not parsed | only when `route_engine` is null | none |
| `POST /v1/routing/validate` | `RoutingValidateRoute::handle()` | identity component resolver, no model checks | yes | none |

1. A policy that fails the store-build parse leaves `route_policy` null. The store logs `Failed to parse routing policy for '<name>'`, and dispatch [fails open](#fail-open-rules).
2. A policy that parses but does not compile leaves `route_engine` null. Dispatch compiles it again on each request, so the reason is logged on each request.
3. A re-pull of a collection whose registry entry is unchanged, in the published registry and in `user_models.json` on disk, does not rewrite the file; ingest logs `Collection unchanged: <name>`. A re-pull with an inline `models` array always rewrites the row.
4. The policy root keys that a stored row keeps are `version` and `routing`, from `route_policy_only_keys()` in `model_types.h`. `route_policy_document_from_row()` rebuilds the document from them, plus `recipe` and `components`.

## Parser

This section defines `parse_route_policy_collection()` (`src/cpp/server/routing_policy_parser.cpp`, `lemon/routing_policy_parser.h`).

1. It refuses every key outside the key sets of `routing_policy_parser.h`. The leaf condition keys come from the [condition registry](#condition-families).
2. It desugars `routing.router` (`llm` or `cost_select`) into one classifier and one rule for each candidate, with rule ids `__route_0`, `__route_1`, and so on.
3. It checks each classifier entry through its [type descriptor](#classifier-types): the common keys, then the type's own model check.
4. It checks each leaf through the families of the [condition registry](#condition-families), in registry order. With two bad keys, the first family in that order gives the message.
5. It builds one classifier object for each entry through `make_classifiers()` (`routing/classifier_factory.cpp`) and keeps them in `RoutePolicy::classifiers`, by id.
6. It throws `std::invalid_argument` with a message that names the path, for example `routing.rules[0].match.min_turns must be a non-negative integer`.

`RoutingPolicyParseOptions` binds the parser to the model store. Each member is optional; an unset member skips its check.

| Member | Answers |
| --- | --- |
| `resolve_component` | the model name that a component name resolves to |
| `get_model_type` | the `ModelType` of a resolved component |
| `serves_zero_shot` | whether a component takes its labels from each request |
| `serves_systemone` | whether a component answers `/v1/systemone` |
| `load_refusal` | why a component's backend would refuse to load it, or `""` |
| `require_declared_components` | whether each model the policy names must be in `components` (default `true`) |

`make_routing_parse_options()` (`models/routing_parse_options.cpp`) builds these members from an ordered list of lookups, so the registration and store-build callers in [Policy Lifecycle](#policy-lifecycle) differ only in their lookups.

## Engine

This section defines `RoutingPolicyEngine` (`src/cpp/server/routing/engine.cpp`, `lemon/routing_policy.h`).

1. The constructor compiles each rule's `match` into an immutable `Condition` tree through `compile_match_expr()` (`routing/match_compile.cpp`). The tree's depth limit is `kMaxMatchExprDepth`. A leaf becomes a classifier band condition, the [condition family](#condition-families) conditions of its keys, or both; the conditions of one leaf are joined by `all`.
2. `route()` evaluates the rules in order. The first rule whose tree is true gives the `Decision`. When no rule is true, the `Decision` routes to `default_model` with `default_used = true`.
3. Each call to `route()` has its own `EvalContext`: the request, the services, a memo of classifier scores by classifier id, the trace, and a lower-case copy of the input. A classifier runs at most one time for each request.
4. `route()` sets `turn_count` to 1 when the context has 0.
5. After the decision, `attach_estimated_cost()` adds `outputs.estimated_cost` from `CostServices::cost_of()` when the candidate has cost data and the rule's `outputs` has no such key.

## Classifier Types

This section defines the classifier type registry (`routing/classifier_registry.cpp`). Each type is one `ClassifierTypeDescriptor`, made in its own file in `routing/classifiers/`.

| Member | Use |
| --- | --- |
| `type` | the value of `classifiers[].type` |
| `create` | builds the classifier object from the entry and the common fields (`id`, `type`, `on_error`, `on_truncation`) |
| `reads_token_window` | whether `on_truncation` applies to the type |
| `check_model` | throws when the bound model cannot serve the type; the parser calls it with the facts from `RoutingPolicyParseOptions` |
| `schema` | the type's part of the policy schema: `then`, and optional `properties` and `rules` |

| Type | File | Model call |
| --- | --- | --- |
| `semantic_similarity` | `classifiers/semantic_similarity.cpp` | `embed` |
| `classifier` | `classifiers/model.cpp` | `run_classifier` |
| `zero_shot` | `classifiers/zero_shot.cpp` | `run_zero_shot_classifier` |
| `systemone` | `classifiers/systemone.cpp` | `run_systemone` |
| `llm` | `classifiers/llm.cpp` | `chat` |
| `cost` | `classifiers/cost.cpp` | none: it reads `CostServices` |

1. The order of `classifier_types()` is the order of the schema's `type` enum and `allOf` list. The schema lock hashes that order.
2. `reserved_classifier_types()` lists the type names that the schema accepts and `make_classifier()` refuses: `pii_detection`, `prompt_safety`, `language_detection`, `domain_classification`, `complexity`, `sentiment`.

## Condition Families

This section defines the condition registry (`routing/condition_registry.cpp`). Each family is one `ConditionFamily`, made in its own file in `routing/conditions/`.

| Member | Use |
| --- | --- |
| `keys` | the leaf keys of the family |
| `reads` | the `RouteField` values that the family's conditions read |
| `validate` | the parser check of the family's keys |
| `factories` | one build function for each key |
| `schema` | the family's part of the policy schema: `properties` of `match_expr`, and optional `$defs` |

| Family | File | Keys | Reads |
| --- | --- | --- | --- |
| keywords | `conditions/keywords.cpp` | `keywords_any`, `keywords_all` | `Input` |
| regex | `conditions/regex.cpp` | `regex` | `Input` |
| chars | `conditions/chars.cpp` | `min_chars`, `max_chars`, `min_total_chars`, `max_total_chars` | `Chars`, `TotalChars` |
| turns | `conditions/turns.cpp` | `min_turns`, `max_turns` | `TurnCount` |
| request_features | `conditions/request_features.cpp` | `has_tools`, `has_images` | `HasTools`, `HasImages` |
| metadata | `conditions/metadata.cpp` | `metadata` | `Metadata` |

1. Each key belongs to exactly one family.
2. `condition_families()` lists the families in the order in which the parser checks a leaf.
3. `make_deterministic_leaf_factories()` joins the families' `factories` into the table that the engine uses.

## Classifier Services

This section defines how a classifier reaches a model. The engine sees only `ClassifierServices` and `CostServices` (`lemon/routing_policy.h`), so the engine has no dependency on `Router`.

| `ClassifierServices` member | Request it makes | `Router` call |
| --- | --- | --- |
| `embed` | embeddings of the input | `Router::embeddings` |
| `run_classifier` | a fixed-label text classification | `Router::classify` |
| `run_zero_shot_classifier` | a zero-shot classification with the entry's labels | `Router::classify` |
| `run_systemone` | one System One question | `Router::systemone` |
| `chat` | a chat completion with the entry's prompt | `Router::chat_completion` |

1. `make_router_classifier_services()` (`routing_classifier_services_router.cpp`) binds these members to `Router`. Before each call, it loads the classifier model through `ModelLoader::ensure_loaded(..., LoadPurpose::RoutingDependency)`.
2. `make_router_cost_services()` binds `CostServices::cost_of()` to the candidate's `ModelInfo`: the typed per-million prices, or `cost_tier`, `cost_input_per_million`, `cost_output_per_million` and `latency_ms_hint` in its extras.
3. Tests replace both with fakes (`test/cpp/fake_classifier_services.h`).

## Route Context

This section defines `RouteContext`, the request data that the engine reads (`lemon/routing_policy.h`, `src/cpp/server/route_context.cpp`).

| Field | `RouteField` | From a request (`build_route_context()`) | From `/v1/routing/validate` (`route_context_for_prompt()`) |
| --- | --- | --- | --- |
| `input` | `Input` | the text of the last user message, the prompt, or the last user item of a Responses `input` | `prompt` |
| `params.chars` | `Chars` | UTF-8 bytes of `input` | UTF-8 bytes of `prompt` |
| `params.total_chars` | `TotalChars` | UTF-8 bytes of all text parts of all roles | UTF-8 bytes of `prompt` |
| `params.turn_count` | `TurnCount` | the count of `role: "user"` messages or items, at least 1 | `turns`, at least 1 |
| `params.has_tools` | `HasTools` | a non-empty `tools` array | `has_tools` |
| `params.has_images` | `HasImages` | an `image_url` or `input_image` part | `has_images` |
| `metadata` | `Metadata` | the string values of the request's `metadata` object | `metadata` |
| `params.expected_output_tokens` | none | `max_tokens`, `max_completion_tokens` or `max_output_tokens` | not set |

Each field that a condition family lists in `reads` must be set by both functions. `RoutingClassifierServicesTest` checks this for each family.

## Dispatch

This section defines `router_dispatch()` (`src/cpp/server/routes/router/router_dispatch.cpp`). The routes `POST /v1/chat/completions`, `POST /v1/completions` and `POST /v1/responses` call it before they load a model. No other route calls it.

1. `router_collection_info()` returns the `ModelInfo` of the requested model when its recipe is `collection.router`. For any other model, dispatch does nothing.
2. It takes `ModelInfo::route_engine`, or compiles `route_policy` when the engine is null.
3. It builds the services, then the [route context](#route-context) from the request body.
4. It calls `RoutingPolicyEngine::route()`, with the trace when the request has `route_trace: true`.
5. It sets the body's `model` to `Decision::route_to`, removes `route_trace` from the body, and records the decision through `Router::note_route_decision()` and the telemetry span.
6. The route then loads and runs the selected candidate as for a direct request.

## Decision Output

This section defines what the client receives (`src/cpp/server/route_decision_response.cpp`).

| Output | Content |
| --- | --- |
| Header `x-lemonade-route` | the matched rule id, or `default` |
| Body field `x_lemonade_route` (non-streaming) | `route_to`, `matched_rule`, `default_used`, `outputs`, and `trace` when requested |
| Streaming | `RouteDecisionSseSink` adds `x_lemonade_route` to the first SSE event |

The decision object follows `src/cpp/resources/schemas/decision.schema.json`. Each trace entry has `condition` and `result`, and optional `score`, `label`, `rationale`, `error` and `truncated`.

## Validate Endpoint

This section defines `POST /v1/routing/validate` (`src/cpp/server/routes/router/routing_validate.cpp`). It routes one simulated request against a policy that is not registered.

| Argument | Type | Default |
| --- | --- | --- |
| `policy` | object, required | — |
| `prompt` | string | `""` |
| `has_images` | boolean | `false` |
| `has_tools` | boolean | `false` |
| `turns` | integer, minimum 0 | 1; a value of 0 counts as 1 |
| `metadata` | object of strings | empty |

1. The parser accepts each component name as it is written, and makes no model checks. The policy must still be internally consistent.
2. The route leases the policy's helper models through `Router::lease_transient_routing_helpers()` for the call.
3. The response has `decision`, with the trace, and `normalized_policy`, which is the policy with `routing.router` desugared.
4. A policy that does not parse or compile gives `400` with `Invalid routing policy: <reason>`. A residency conflict while a helper loads gives `409`.

## Helper Models

This section defines the lifetime of a classifier model. A helper model is a model that a classifier entry names; candidates are not helpers.

1. A helper loads on its first use, through `ModelLoader::ensure_loaded(..., LoadPurpose::RoutingDependency)`, with `ResidencyClass::RoutingHelper`.
2. The parser fills `RoutePolicy::helper_models` through `collect_policy_helper_models()`. Each store build collects the helper models of all policies into `StoreSnapshot::helper_models` (`models/store_builder.cpp`).
3. When the model set changes, `Server` passes that set to `Router::reconcile_routing_helpers()`. The router evicts each loaded routing helper that no policy and no validation lease names, unless the user pinned it.
4. `/v1/routing/validate` holds a `RoutingHelperLease` on its policy's helpers for the duration of the call.

## Fail-Open Rules

This section lists what happens when a step fails. Each row is a separate case.

| Failure | Result |
| --- | --- |
| A classifier call throws | its `on_error` value: `match_false` (default) or `match_true` |
| The backend cut the classifier input to fit its token window | the score is used (`on_truncation: score`, default), or the cut is a classifier failure and `on_error` applies (`on_truncation: fail`) |
| A condition throws during `route()` | the decision is `default_model`, and the engine logs a warning |
| The stored policy failed to parse | the request keeps its requested model, and dispatch logs `has no parsed routing policy` |
| The policy does not compile, or dispatch throws | the request keeps its requested model, and dispatch logs the reason |
| `RouterResidencyConflictException` | not caught: the route answers `409` |
| No candidate has cost data (`cost` classifier) | no label wins, and the request goes to `default_model` |

## Concurrency

This section states how concurrent requests share the routing state.

1. `ModelInfo::route_policy` and `ModelInfo::route_engine` are `shared_ptr<const>`. A store rebuild publishes new pointers; a request keeps the pointers it read.
2. A `RoutingPolicyEngine` is immutable after its constructor. Many requests call `route()` at the same time.
3. Per-request state is in `EvalContext`, on the caller's stack.
4. A classifier object is shared by all requests of its policy. Its mutable state is guarded: the `semantic_similarity` reference-embedding cache by a mutex, and the failure and truncation counters of `classifier`, `zero_shot` and `systemone` by atomics, and the once-per-candidate cost warning by a mutex.

## Source Layout

This section lists the routing files. Paths are under `src/cpp/`.

| Path | Content |
| --- | --- |
| `include/lemon/routing_policy.h` | `RoutePolicy`, `Rule`, `MatchExpr`, `Classifier`, `Condition`, `ClassifierServices`, `CostServices`, `RouteContext`, `EvalContext`, `Decision`, `RoutingPolicyEngine` |
| `include/lemon/routing_policy_parser.h` | `parse_route_policy_collection()`, `RoutingPolicyParseOptions`, the key sets |
| `include/lemon/route_context.h` | `build_route_context()`, `route_context_for_prompt()` |
| `include/lemon/route_decision_response.h` | the decision header, body and SSE helpers |
| `include/lemon/routing_classifier_services.h` | `make_router_classifier_services()`, `make_router_cost_services()` |
| `include/lemon/models/routing_parse_options.h` | `load_route_policy()`, `PolicyCheck`, `make_routing_parse_options()` |
| `server/routing_policy_parser.cpp` | the parser |
| `server/routing/routing_internal.h` | the registry types and shared helpers; included only by routing files and their tests |
| `server/routing/engine.cpp` | `RoutingPolicyEngine` |
| `server/routing/match_compile.cpp` | `compile_match_expr()`, `all`, `any`, `not` |
| `server/routing/classifier_band.cpp` | the classifier band condition, `make_leaf_factory()` |
| `server/routing/classifier_factory.cpp` | `make_classifier()` |
| `server/routing/classifier_registry.cpp` | `classifier_types()`, `reserved_classifier_types()` |
| `server/routing/classifier_support.cpp` | helpers shared by classifier types |
| `server/routing/classifiers/*.cpp` | one file for each classifier type |
| `server/routing/condition_registry.cpp` | `condition_families()`, `make_deterministic_leaf_factories()` |
| `server/routing/condition_support.cpp` | helpers shared by condition families |
| `server/routing/conditions/*.cpp` | one file for each condition family |
| `server/routing/json_checks.cpp` | JSON check helpers shared by the parser and the families |
| `server/routing/policy_schema.cpp` | the schema skeleton, `route_policy_schema()` |
| `server/route_context.cpp` | the route context builders |
| `server/routing_classifier_services.cpp`, `server/routing_classifier_services_router.cpp` | the services and their `Router` binding |
| `server/route_decision_response.cpp` | the decision output |
| `server/routes/router/router_dispatch.cpp` | `router_dispatch()` |
| `server/routes/router/routing_validate.cpp` | `POST /v1/routing/validate` |

The engine sources are the CMake list `LEMON_ROUTING_ENGINE_SOURCES`. They do not depend on the parser, so a test can link the engine alone.

## Generated Schema

This section defines how `src/cpp/resources/schemas/route_policy.schema.json` is produced.

1. `route_policy_schema()` (`routing/policy_schema.cpp`) parses the skeleton and adds each classifier type's and each condition family's `schema` part, in registry order.
2. It generates the classifier `type` enum and its description from `classifier_types()` and `reserved_classifier_types()`, and the `on_truncation` type list from `reads_token_window`.
3. `route_policy_schema_text()` writes the file text: a value that fits in 100 characters is on one line; a longer value has one line for each member.
4. `RoutingPolicySchemaTest` (`test/cpp/test_routing_policy_schema.cpp`) fails when the committed file differs from the generated text.

To change the schema:

1. Edit the `schema` member of the descriptor, or the skeleton.
2. Run `test_routing_policy_schema --write`.
3. Run `python test/test_schema_lock.py --update`.

## Extension Recipes

This section lists the files that each kind of extension changes.

| Extension | Files |
| --- | --- |
| A classifier type that uses an existing service | 1. a new `routing/classifiers/<type>.cpp` with its class and descriptor<br/>2. one declaration in `routing_internal.h`<br/>3. one line in `classifier_types()`<br/>4. one line in `LEMON_ROUTING_ENGINE_SOURCES`<br/>5. the regenerated schema and lock |
| A classifier type that needs a new model call | the above, plus a `ClassifierServices` member and its binding in `make_router_classifier_services()` |
| A condition that reads an existing route field | 1. a new `routing/conditions/<family>.cpp`, or new keys in an existing family<br/>2. for a new family: one declaration, one line in `condition_families()`, one CMake line<br/>3. the regenerated schema and lock |
| A condition that reads a new request field | the above, plus the field in `RouteContext`, both builders in `route_context.cpp`, and a `RouteField` value |

## Tests

This section lists the tests of the routing code. Each C++ test has the `cpp-ci` label, except `RouteDecisionResponseTest`.

| Test | Covers |
| --- | --- |
| `RoutingPolicyParserTest` | the parser messages, the key sets against the schema, the classifier registry against the schema, the condition leaf messages, the family consistency |
| `RoutingPolicySchemaTest` | the committed schema against the generated schema |
| `RoutingPolicyEngineTest`, `RoutingPolicyEvaluatorTest` | compiling and evaluating rules |
| `RoutingPolicyDeterministicTest` | the condition families |
| `RoutingPolicySemanticTest`, `RoutingPolicyLlmRouterTest`, `RoutingPolicyCostRouterTest` | the model-backed classifier types, with fake services |
| `RoutingPolicyRegistryTest`, `RoutingPolicyContractTest` | the classifier registry and the cross-field rules |
| `RoutingClassifierServicesTest` | the services, the route context builders, the `reads` of each family |
| `RouteDecisionResponseTest` | the decision header, body and SSE output |
| `RoutingHelperReconcileTest` | helper-model reconciliation |
| `RoutingConformanceCorpusTest` | the golden decisions in `test/conformance/routing/` |
| `test/test_routing_fixtures.py`, `test/test_schema_lock.py` | the schema fixtures and the schema lock |
| `test/server_router.py` | the routes against a live server |
