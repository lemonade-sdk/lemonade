#pragma once

#include "lemon/backends/backend_registry.h"
#include "lemon/server_capabilities.h"

#include <cstdint>
#include <map>
#include <memory>
#include <nlohmann/json.hpp>
#include <string>

namespace lemon::backends {

struct ConfiguredBackendEntry;

std::map<std::string, nlohmann::json> parse_vllm_metrics_text(const std::string& body);

namespace vllm {

std::shared_ptr<const ConfiguredBackendEntry> configured_entry();
std::unique_ptr<WrappedServer> create(const BackendContext& ctx);
const BackendSpec* spec();
const BackendOps* ops();
constexpr uint32_t capabilities() { return 0u; }

}
}
