#include "lemon/routing_policy.h"
#include "lemon/error_types.h"
#include "routing_internal.h"

#include <cstddef>
#include <utility>
#include <lemon/utils/aixlog.hpp>

namespace lemon {

using namespace routing_internal;

namespace {

// Best-effort: cost_of is caller-injected and must never make route() throw,
// so any exception here is logged and swallowed rather than propagated. Also
// leaves an author-set outputs["estimated_cost"] alone rather than clobbering it.
// WARNING for a throwing candidate is emitted at most once per process to avoid
// hot-path log spam when one model persistently fails cost lookup.
void attach_estimated_cost(Decision& decision, const CostServices& cost_services) {
    if (!cost_services.cost_of || decision.outputs.contains("estimated_cost")) {
        return;
    }
    CostInfo info;
    try {
        info = cost_services.cost_of(decision.route_to);
    } catch (const std::exception& e) {
        log_cost_of_failure_once(decision.route_to, e.what());
        return;
    } catch (...) {
        log_cost_of_failure_once(decision.route_to, "unknown exception");
        return;
    }
    json estimated = info.to_json();
    if (!estimated.empty()) {
        decision.outputs["estimated_cost"] = std::move(estimated);
    }
}

} // namespace

RoutingPolicyEngine::RoutingPolicyEngine(RoutePolicy policy, ClassifierServices services,
                                         CostServices cost_services)
    : policy_(std::move(policy)),
      services_(std::move(services)),
      cost_services_(std::move(cost_services)) {
    // Compile every rule's match expression once, at construction, so route()
    // does pure tree-walking on immutable state. Classifier leaves resolve
    // against policy_.classifiers; deterministic leaf types (keywords/regex/
    // min_chars/has_*/metadata) plug in via make_deterministic_leaf_factories().
    LeafFactory leaf_factory =
        make_leaf_factory(policy_.classifiers, make_deterministic_leaf_factories());
    compiled_rules_.reserve(policy_.rules.size());
    for (const auto& rule : policy_.rules) {
        compiled_rules_.push_back(compile_match_expr(rule.match, leaf_factory));
    }
}

Decision RoutingPolicyEngine::route(const RouteContext& ctx, bool want_trace) const {
    return route(ctx, want_trace, services_, cost_services_);
}

Decision RoutingPolicyEngine::route(const RouteContext& ctx, bool want_trace,
                                    const ClassifierServices& services,
                                    const CostServices& cost_services) const {
    // Any request reaching the engine is at least one turn. build_route_context
    // floors that, but route() is also callable with a context built by hand,
    // and a zero left there would make min_turns: 1 fail and max_turns: 1 match.
    // The floor cannot live on the field's default: build_route_context counts
    // user turns by incrementing it, so a non-zero default would overcount by
    // one on every request. Copy only when the floor actually applies.
    RouteContext floored;
    const RouteContext* request = &ctx;
    if (ctx.params.turn_count == 0) {
        floored = ctx;
        floored.params.turn_count = 1;
        request = &floored;
    }

    EvalContext eval{*request, services, want_trace, {}, {}, {}, cost_services};

    // First match wins. This catch is a last-resort guard that fails open to
    // default_model; see ClassifierBandCondition::score_for for classifier errors.
    try {
        for (std::size_t i = 0; i < compiled_rules_.size(); ++i) {
            if (compiled_rules_[i]->evaluate(eval)) {
                Decision decision(policy_.rules[i], want_trace, std::move(eval.trace));
                attach_estimated_cost(decision, cost_services);
                return decision;
            }
        }
    } catch (const RouterResidencyConflictException&) {
        throw;
    } catch (const std::exception& e) {
        LOG(WARNING, "Routing") << "Routing policy evaluation threw; failing open to '"
                                << policy_.default_model << "': " << e.what() << std::endl;
    } catch (...) {
        LOG(WARNING, "Routing") << "Routing policy evaluation threw an unknown exception; "
                                << "failing open to '" << policy_.default_model << "'"
                                << std::endl;
    }

    Decision decision(policy_.default_model, want_trace, std::move(eval.trace));
    attach_estimated_cost(decision, cost_services);
    return decision;
}

} // namespace lemon
