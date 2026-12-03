#include "backend_definition_resources.h"
#include "lemon/backends/backend_utils.h"
#include "lemon/backends/cloud/cloud_server.h"
#include "lemon/backends/configured/backend_definition_store.h"
#include "lemon/backends/configured/configured_backend_entry.h"
#include "lemon/cloud_provider_registry.h"
#include "lemon/utils/aixlog.hpp"
#include "lemon/utils/http_client.h"
#include "lemon/wrapped_server.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <limits>
#include <map>
#include <string>
#include <utility>
#include <vector>

namespace lemon::backends::cloud {
namespace {

bool id_contains(const std::string& id, const std::string& needle) {
    return id.find(needle) != std::string::npos;
}

ModelType infer_type(const std::string& id) {
    if (id_contains(id, "flux") || id_contains(id, "stable-diffusion") ||
        id_contains(id, "sdxl") || id_contains(id, "sd-") ||
        id_contains(id, "dall-e") || id_contains(id, "gpt-image") ||
        id_contains(id, "chatgpt-image") || id_contains(id, "sora")) {
        return ModelType::IMAGE;
    }
    if (id_contains(id, "tts")) return ModelType::TTS;
    if (id_contains(id, "whisper") || id_contains(id, "transcribe") ||
        id_contains(id, "realtime") || id_contains(id, "audio")) {
        return ModelType::TRANSCRIPTION;
    }
    if (id_contains(id, "rerank")) return ModelType::RERANKING;
    if (id_contains(id, "embed") || id_contains(id, "bge-") ||
        id_contains(id, "nomic-") || id_contains(id, "moderation")) {
        return ModelType::EMBEDDING;
    }
    return ModelType::LLM;
}

bool is_chat_model(const json& m) {
    if (!m.is_object() || !m.contains("id") || !m["id"].is_string()) return false;
    if (m.contains("kind") && m["kind"].is_string()) {
        const std::string kind = m["kind"].get<std::string>();
        if (kind == "FLUMINA_BASE_MODEL" ||
            kind.find("IMAGE") != std::string::npos ||
            kind.find("AUDIO") != std::string::npos ||
            kind.find("VIDEO") != std::string::npos ||
            kind.find("EMBED") != std::string::npos) {
            return false;
        }
    }
    if (m.contains("supports_chat") && m["supports_chat"].is_boolean()) {
        return m["supports_chat"].get<bool>();
    }
    if (m.contains("capabilities") && m["capabilities"].is_array()) {
        for (const auto& cap : m["capabilities"]) {
            if (!cap.is_string()) continue;
            const std::string s = cap.get<std::string>();
            if (s == "chat" || s == "chat.completions" || s == "completion") return true;
        }
        return false;
    }
    if (m.contains("architecture") && m["architecture"].is_object()) {
        const auto& arch = m["architecture"];
        if (arch.contains("modality") && arch["modality"].is_string()) {
            return arch["modality"].get<std::string>().find("->text") != std::string::npos;
        }
    }
    if (m.contains("type") && m["type"].is_string()) {
        const std::string t = m["type"].get<std::string>();
        if (t == "chat" || t == "language" || t == "code") return true;
        if (t == "image" || t == "embedding" || t == "rerank" ||
            t == "moderation" || t == "audio") return false;
    }
    return infer_type(m["id"].get<std::string>()) == ModelType::LLM;
}

std::vector<std::string> chat_labels() {
    return {"cloud", "chat"};
}

std::vector<std::string> capability_labels(const json& m) {
    std::vector<std::string> labels;
    if (!m.is_object()) return labels;

    auto flag = [&](const char* key) -> bool {
        return m.contains(key) && m[key].is_boolean() && m[key].get<bool>();
    };
    auto array_has = [](const json& arr, const char* needle) -> bool {
        if (!arr.is_array()) return false;
        for (const auto& e : arr) {
            if (e.is_string() && e.get<std::string>() == needle) return true;
        }
        return false;
    };

    bool vision = flag("supports_image_input") || flag("supports_vision") ||
                  flag("vision") ||
                  array_has(m.value("modalities", json::array()), "image") ||
                  array_has(m.value("input_modalities", json::array()), "image");
    if (!vision && m.contains("architecture") && m["architecture"].is_object()) {
        vision = array_has(m["architecture"].value("input_modalities", json::array()), "image");
    }

    const json params = m.value("supported_parameters", json::array());
    const json caps = m.value("capabilities", json::array());
    bool tools = flag("supports_tools") || flag("function_calling") ||
                 flag("supports_function_calling") ||
                 array_has(params, "tools") || array_has(params, "tool_choice") ||
                 array_has(caps, "tools") || array_has(caps, "function_calling") ||
                 array_has(caps, "tool_calling");

    bool reasoning = flag("reasoning") || flag("supports_reasoning") ||
                     array_has(params, "reasoning") ||
                     array_has(params, "include_reasoning");

    const bool has_meta = m.contains("supports_image_input") ||
                          m.contains("supports_vision") || m.contains("vision") ||
                          m.contains("supports_tools") ||
                          m.contains("function_calling") ||
                          m.contains("architecture") || m.contains("capabilities") ||
                          m.contains("supported_parameters") ||
                          m.contains("modalities") || m.contains("input_modalities");
    if (!has_meta && m.contains("id") && m["id"].is_string()) {
        std::string id = m["id"].get<std::string>();
        std::transform(id.begin(), id.end(), id.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        if (id_contains(id, "gpt-4o") || id_contains(id, "gpt-4.1") ||
            id_contains(id, "gpt-5") || id_contains(id, "-vl") ||
            id_contains(id, "vision") || id_contains(id, "llava") ||
            id_contains(id, "pixtral")) {
            vision = true;
        }
        if (id_contains(id, "gpt-4") || id_contains(id, "gpt-5") ||
            id_contains(id, "o1") || id_contains(id, "o3") || id_contains(id, "o4")) {
            tools = true;
        }
        if (id_contains(id, "o1") || id_contains(id, "o3") || id_contains(id, "o4") ||
            id_contains(id, "reason") || id_contains(id, "-thinking")) {
            reasoning = true;
        }
    }

    if (vision) labels.push_back("vision");
    if (tools) labels.push_back("tool-calling");
    if (reasoning) labels.push_back("reasoning");
    return labels;
}

std::pair<double, double> parse_cloud_cost(const json& m) {
    std::pair<double, double> cost{-1.0, -1.0};
    if (!m.contains("pricing") || !m["pricing"].is_object()) return cost;
    const auto& p = m["pricing"];
    auto to_num = [](const json& v) -> double {
        if (v.is_number()) return v.get<double>();
        if (v.is_string()) {
            try { return std::stod(v.get<std::string>()); } catch (...) {}
        }
        return -1.0;
    };
    if (p.contains("prompt") || p.contains("completion")) {
        const double in = to_num(p.value("prompt", json(nullptr)));
        const double out = to_num(p.value("completion", json(nullptr)));
        if (in > 0) cost.first = in * 1e6;
        if (out > 0) cost.second = out * 1e6;
    } else if (p.contains("input") || p.contains("output")) {
        const double in = to_num(p.value("input", json(nullptr)));
        const double out = to_num(p.value("output", json(nullptr)));
        if (in > 0) cost.first = in;
        if (out > 0) cost.second = out;
    }
    return cost;
}

std::string build_public_name(const std::string& provider, const std::string& upstream_id) {
    std::string cleaned = upstream_id;
    const std::string accounts_prefix = "accounts/";
    if (cleaned.rfind(accounts_prefix, 0) == 0) {
        const std::string after_accounts = cleaned.substr(accounts_prefix.size());
        const auto slash = after_accounts.find('/');
        if (slash != std::string::npos) {
            const std::string account = after_accounts.substr(0, slash);
            const std::string after_account = after_accounts.substr(slash + 1);
            const std::string models_prefix = "models/";
            if (after_account.rfind(models_prefix, 0) == 0) {
                cleaned = account + "/" + after_account.substr(models_prefix.size());
            }
        }
    }
    const std::string lead_dedup = provider + "/";
    if (cleaned.rfind(lead_dedup, 0) == 0) cleaned = cleaned.substr(lead_dedup.size());
    return provider + "." + cleaned;
}

}

std::pair<int64_t, int64_t> parse_cloud_limits(const json& m) {
    if (!m.is_object()) return {0, 0};

    auto to_int64 = [](const json& v) -> int64_t {
        if (v.is_number_integer() || v.is_number_unsigned()) return v.get<int64_t>();
        if (v.is_number_float()) {
            const double d = v.get<double>();
            if (std::isfinite(d) && d > 0 &&
                d < static_cast<double>(std::numeric_limits<int64_t>::max())) {
                return static_cast<int64_t>(d);
            }
            return 0;
        }
        if (v.is_string()) {
            try {
                const std::string s = v.get<std::string>();
                size_t idx = 0;
                const long long val = std::stoll(s, &idx);
                if (idx == s.size() && val > 0) return static_cast<int64_t>(val);
            } catch (...) {}
        }
        return 0;
    };

    std::vector<const json*> cap_scopes{&m};
    if (const auto top_it = m.find("top_provider"); top_it != m.end() && top_it->is_object()) {
        cap_scopes.push_back(&*top_it);
    }

    auto find_first_positive = [&](const std::vector<const json*>& scopes,
                                   std::initializer_list<const char*> keys) -> int64_t {
        for (const json* scope : scopes) {
            for (const char* key : keys) {
                if (const auto it = scope->find(key); it != scope->end()) {
                    const int64_t val = to_int64(*it);
                    if (val > 0) return val;
                }
            }
        }
        return 0;
    };

    int64_t ctx = find_first_positive(
        cap_scopes, {"context_length", "max_context_length", "context_window", "max_context_window"});
    if (ctx <= 0) ctx = find_first_positive(cap_scopes, {"max_model_len"});
    int64_t max_out = find_first_positive(
        cap_scopes, {"max_completion_tokens", "max_output_tokens", "max_tokens"});

    if (const auto req_it = m.find("per_request_limits"); req_it != m.end() && req_it->is_object()) {
        const int64_t req_out = find_first_positive(
            {&*req_it}, {"completion_tokens", "max_completion_tokens", "max_output_tokens", "max_tokens"});
        if (req_out > 0) max_out = (max_out > 0) ? std::min(max_out, req_out) : req_out;
    }

    return {ctx, max_out};
}

std::map<std::string, std::string> upstream_headers(
    const CloudProviderRegistry::AuthHeader& auth_header,
    const std::string& api_key,
    const std::string& wire_format) {
    std::map<std::string, std::string> headers = {
        {auth_header.name, auth_header.prefix + api_key}
    };
    if (wire_format == "anthropic") headers["anthropic-version"] = kAnthropicVersion;
    return headers;
}

std::string upstream_url(const std::string& base_url, const std::string& endpoint) {
    std::string normalized = base_url;
    while (!normalized.empty() && normalized.back() == '/') normalized.pop_back();
    const std::string v1_prefix = "/v1";
    const bool strip = endpoint.rfind(v1_prefix, 0) == 0 &&
                       (endpoint.size() == v1_prefix.size() || endpoint[v1_prefix.size()] == '/');
    return normalized + (strip ? endpoint.substr(v1_prefix.size()) : endpoint);
}

utils::HttpSecurityPolicy discovery_policy(const std::string& base_url, bool allow_insecure_http) {
    return allow_insecure_http && CloudProviderRegistry::is_http_base_url(base_url)
        ? utils::HttpSecurityPolicy::AllowInsecureHttp
        : utils::HttpSecurityPolicy::ExternalHttpsOnly;
}

std::vector<ModelInfo> discover_provider_models(
    const CloudProviderRegistry& registry, const std::string& provider) {
    const std::string api_key = registry.resolve_key(provider);
    const std::string base_url = registry.base_url_for(provider);
    if (api_key.empty() || base_url.empty()) {
        LOG(INFO, "CloudServer") << "Skipping cloud listing for '" << provider
                                 << "': no API key resolvable (set "
                                 << CloudProviderRegistry::env_var_name(provider)
                                 << " or POST /v1/cloud/auth)" << std::endl;
        return {};
    }
    const bool insecure_allowed = registry.allow_insecure_http_for(provider);
    if (CloudProviderRegistry::is_http_base_url(base_url) && !insecure_allowed) {
        LOG(WARNING, "CloudServer") << "Skipping cloud listing for '" << provider
                                    << "': http:// with API key requires allow_insecure_http=true"
                                    << std::endl;
        return {};
    }
    try {
        return discover_models(provider, api_key, base_url, insecure_allowed,
                               registry.auth_header_for(provider),
                               registry.wire_format_for(provider));
    } catch (const std::exception& e) {
        LOG(WARNING, "CloudServer") << "Cloud listing threw for '" << provider << "': "
                                    << e.what() << std::endl;
        return {};
    }
}

std::vector<ModelInfo> discover_models(const std::string& provider,
                                       const std::string& api_key,
                                       const std::string& base_url,
                                       bool allow_insecure_http,
                                       const CloudProviderRegistry::AuthHeader& auth_header,
                                       const std::string& wire_format) {
    std::vector<ModelInfo> models;
    if (api_key.empty()) return models;
    if (base_url.empty()) {
        LOG(WARNING, "Cloud") << "Skipping discovery for provider '" << provider
                              << "': no base_url configured" << std::endl;
        return models;
    }

    const std::string url = upstream_url(base_url, "/models");
    const auto headers = upstream_headers(auth_header, api_key, wire_format);
    const auto policy = discovery_policy(base_url, allow_insecure_http);

    utils::HttpResponse response;
    try {
        response = utils::HttpClient::get(url, headers, 15, policy);
    } catch (const std::exception& e) {
        LOG(WARNING, "Cloud") << "Model discovery failed for provider '" << provider
                              << "': " << e.what() << std::endl;
        return models;
    }
    if (response.status_code != 200) {
        LOG(WARNING, "Cloud") << "GET " << url << " returned HTTP "
                              << response.status_code
                              << " — no models discovered for provider '" << provider
                              << "'. Body: " << response.body.substr(0, 200) << std::endl;
        return models;
    }

    json body;
    try {
        body = json::parse(response.body);
    } catch (const std::exception& e) {
        LOG(WARNING, "Cloud") << "Failed to parse /v1/models response from provider '"
                              << provider << "': " << e.what() << std::endl;
        return models;
    }

    const json* model_array = nullptr;
    if (body.is_array()) {
        model_array = &body;
    } else if (body.contains("data") && body["data"].is_array()) {
        model_array = &body["data"];
    } else {
        LOG(WARNING, "Cloud") << "/v1/models response from provider '" << provider
                              << "' is neither a JSON array nor an object with a 'data' array"
                              << std::endl;
        return models;
    }

    for (const auto& m : *model_array) {
        if (!is_chat_model(m)) continue;
        const std::string upstream_id = m["id"].get<std::string>();
        ModelInfo info;
        info.model_name = build_public_name(provider, upstream_id);
        info.checkpoints["main"] = upstream_id;
        info.recipe = "cloud";
        info.cloud_provider = provider;
        info.suggested = true;
        info.downloaded = true;
        info.size = 0.0;
        info.type = ModelType::LLM;
        info.device = DEVICE_NONE;
        info.labels = chat_labels();
        for (auto& cap : capability_labels(m)) info.labels.push_back(std::move(cap));
        const auto limits = parse_cloud_limits(m);
        info.max_context_window = limits.first;
        info.max_output_tokens = limits.second;
        const auto cost = parse_cloud_cost(m);
        info.cost_input_per_million = cost.first;
        info.cost_output_per_million = cost.second;
        models.push_back(std::move(info));
    }

    LOG(INFO, "Cloud") << "Discovered " << models.size()
                       << " model(s) from provider '" << provider
                       << "' via " << url << std::endl;
    return models;
}

std::shared_ptr<const ConfiguredBackendEntry> configured_entry() {
    static const auto entry = [] {
        auto result = BackendDefinitionStore().validate({"embedded:cloud.json", k_cloud_definition, DefinitionOrigin::Builtin});
        if (!result.definition) throw DefinitionValidationError(std::move(result.diagnostics));
        return ConfiguredBackendEntry::make(result.definition, TrustedCompatibility::LegacyResponsesSse);
    }();
    return entry;
}

std::unique_ptr<WrappedServer> create(const BackendContext& ctx) { return configured_entry()->factory(ctx); }
const BackendSpec* spec() { return &configured_entry()->spec; }
const BackendOps* ops() { return configured_entry()->ops.get(); }

}
