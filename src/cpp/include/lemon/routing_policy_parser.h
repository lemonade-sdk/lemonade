#pragma once

#include "lemon/model_types.h"
#include "lemon/routing_policy.h"

#include <functional>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <vector>

namespace lemon {

// Resolves a component name from collection JSON into the name the engine should
// route to. Server integration can bind this to ModelManager::resolve_model_name;
// pure parser tests use the identity resolver.
using RoutingComponentResolver =
    std::function<std::optional<std::string>(const std::string& component)>;

// Looks up a resolved component's deployment ModelType. Server integration
// binds this to the model registry (ModelInfo::type); pure parser tests leave
// it unset, which skips the capability check entirely (matching prior
// behavior — this option is additive and opt-in).
//
// Returns nullopt when the type genuinely cannot be established (e.g. an
// inline collection component with no matching `models[]` definition to fall
// back on) — the parser treats that as a hard error rather than guessing a
// type, since guessing wrong is worse than not checking at all: it can both
// reject valid configs and silently accept invalid ones.
using RoutingModelTypeResolver =
    std::function<std::optional<ModelType>(const std::string& resolved_model)>;

// Whether a resolved component takes its labels from each request. The
// CLASSIFICATION type alone does not tell: fixed-label classifiers have it too,
// and each kind refuses the other's /classify body. Unset skips the check.
using RoutingZeroShotResolver = std::function<bool(const std::string& resolved_model)>;

// Whether a resolved component answers /v1/systemone. A CLASSIFICATION type
// alone does not tell: ONNX classifiers have it too. Unset skips the check.
using RoutingSystemOneResolver = std::function<bool(const std::string& resolved_model)>;

// Why a resolved component's backend would refuse to load it, or "" when it
// would load it. Unset skips the check.
using RoutingLoadRefusalResolver = std::function<std::string(const std::string& resolved_model)>;

struct RoutingPolicyParseOptions {
    RoutingComponentResolver resolve_component;
    RoutingModelTypeResolver get_model_type;
    RoutingZeroShotResolver serves_zero_shot;
    RoutingSystemOneResolver serves_systemone;
    RoutingLoadRefusalResolver load_refusal;
    bool require_declared_components = true;
};

// Parser key registries. The parser rejects any key outside these sets; the
// schema-parity test compares them to route_policy.schema.json so parser and
// schema vocabulary cannot drift silently.
const std::set<std::string>& routing_policy_root_keys();
const std::set<std::string>& routing_block_keys();
const std::set<std::string>& routing_router_keys();
const std::set<std::string>& routing_classifier_keys();
const std::set<std::string>& routing_rule_keys();
const std::set<std::string>& routing_match_expr_keys();
const std::set<std::string>& routing_metadata_match_keys();

// The policy root keys a registered row keeps in its extras, copied as stored. `recipe` and `components` live in their own row fields.
json route_policy_fields_from_extras(const std::map<std::string, json>& extras);

// The options POST /v1/routing/validate parses with. The policy is not attached to
// a registered model, so any component name is accepted as-is;
// require_declared_components keeps its default, so the document must still be
// internally consistent, as registration requires.
RoutingPolicyParseOptions routing_validate_parse_options();

// Parse a full collection.router document into engine-ready policy state.
// Throws std::invalid_argument with a user-facing message on validation errors.
//
// When `out_normalized_routing` is non-null, it receives the core-form
// `routing` object actually parsed downstream — i.e. with `router` desugared
// into `classifiers` + `rules` when that sugar was used, or the
// as-authored `routing` object unchanged otherwise. Callers that need to show
// a caller-facing representation of what actually ran (e.g. matching a
// synthesized `__route_N` rule id back to a rule) can use this instead of the
// raw input, which may still contain `routing.router` and no `routing.rules`.
RoutePolicy parse_route_policy_collection(
    const json& collection_json,
    const RoutingPolicyParseOptions& options = RoutingPolicyParseOptions{},
    json* out_normalized_routing = nullptr);

} // namespace lemon
