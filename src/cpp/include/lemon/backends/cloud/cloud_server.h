#pragma once

#include "lemon/backends/backend_registry.h"
#include "lemon/cloud_provider_registry.h"
#include "lemon/model_manager_types.h"
#include "lemon/server_capabilities.h"
#include "lemon/utils/http_client.h"

#include <cstdint>
#include <map>
#include <memory>
#include <nlohmann/json.hpp>
#include <string>
#include <utility>
#include <vector>

namespace lemon::backends {

struct ConfiguredBackendEntry;

namespace cloud {

inline constexpr const char* kAnthropicVersion = "2023-06-01";

std::vector<ModelInfo> discover_models(
    const std::string& provider,
    const std::string& api_key,
    const std::string& base_url,
    bool allow_insecure_http = false,
    const CloudProviderRegistry::AuthHeader& auth_header = {},
    const std::string& wire_format = "openai");

std::vector<ModelInfo> discover_provider_models(
    const CloudProviderRegistry& registry,
    const std::string& provider);

std::map<std::string, std::string> upstream_headers(
    const CloudProviderRegistry::AuthHeader& auth_header,
    const std::string& api_key,
    const std::string& wire_format);

utils::HttpSecurityPolicy discovery_policy(const std::string& base_url,
                                           bool allow_insecure_http);

std::string upstream_url(const std::string& base_url,
                         const std::string& endpoint);

std::pair<int64_t, int64_t> parse_cloud_limits(const nlohmann::json& m,
                                               bool include_input_budget = true);

std::vector<std::string> parse_cloud_reasoning_efforts(const nlohmann::json& m);

std::pair<std::vector<std::string>, std::vector<std::string>> parse_cloud_modalities(const nlohmann::json& m);

bool parse_cloud_temperature(const nlohmann::json& m);

std::map<std::string, nlohmann::json> parse_model_info_index(const nlohmann::json& body);

ModelInfo build_discovered_model(const std::string& provider,
                                 const nlohmann::json& listing,
                                 const nlohmann::json* model_info);

std::pair<double, double> parse_cloud_cost(const nlohmann::json& m);

std::shared_ptr<const ConfiguredBackendEntry> configured_entry();
std::unique_ptr<WrappedServer> create(const BackendContext& ctx);
const BackendSpec* spec();
const BackendOps* ops();
constexpr uint32_t capabilities() { return 0u; }

}
}
