#pragma once

#include "lemon/routing_policy.h"

#include <cstddef>
#include <map>
#include <string>

namespace lemon {

// Translate an inbound chat/completions, completions, or responses body into a
// backend-agnostic RouteContext the routing engine can evaluate.
RouteContext build_route_context(const json& request_json, const std::string& model_name);

// The context of a request whose latest user turn is `prompt`, `turns` deep, with
// the given request features. POST /v1/routing/validate routes this instead of a
// real body. A field a condition reads (routing_internal::RouteField) must be set
// here too, or no /v1/routing/validate call can test that condition.
RouteContext route_context_for_prompt(const std::string& prompt, bool has_tools,
                                      bool has_images, std::size_t turns,
                                      std::map<std::string, std::string> metadata);

} // namespace lemon
