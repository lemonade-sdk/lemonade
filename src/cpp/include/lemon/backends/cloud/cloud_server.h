#pragma once

#include "lemon/backends/backend_registry.h"

#include "lemon/cloud_provider_registry.h"
#include "lemon/model_manager_types.h"
#include "lemon/utils/http_client.h"
#include "lemon/wrapped_server.h"
#include <map>
#include <string>
#include <vector>

namespace lemon {

namespace backends {

/**
 * CloudServer offloads inference to a remote OpenAI-compatible provider
 * (Fireworks, OpenAI, Together, Groq, OpenRouter, DeepInfra, etc.) instead
 * of running a local subprocess.
 *
 * Credentials live SERVER-SIDE in CloudProviderRegistry. Resolution priority:
 *   1. LEMONADE_<PROVIDER_UPPER>_API_KEY env var (operator-provisioned)
 *   2. In-memory runtime key set via POST /v1/cloud/auth (ephemeral, dies on
 *      restart; never persisted to disk)
 *   3. None — CloudServer returns a clean 401-shape error
 *
 * Base URL lives in the registry's persisted per-provider record (config.json
 * field "cloud_providers"). Setting LEMONADE_<PROVIDER_UPPER>_BASE_URL has no
 * effect — the URL is registered once via /v1/install.
 *
 * Provider selection: recipe="cloud" + the per-model "cloud_provider" field.
 * The Router constructs CloudServer for cloud recipes, with the provider name
 * fixed by the model's registration. Discovery is server-driven now: at cache
 * build time ModelManager enumerates one listing catalog per installed
 * provider, and again whenever a new key is supplied or a provider is
 * installed.
 *
 * Scope: chat-only (chat/completions and completions on OpenAI v1). Other
 * modalities — embeddings, audio, reranking, image — are intentionally not
 * served. discover_models() filters its result to chat-capable ids so the
 * router never sees a cloud model it cannot dispatch.
 *
 * Wire format: OpenAI v1 — chat/completions, completions, models. Auth header
 * name/prefix is configurable per provider (default Authorization: Bearer),
 * to support gateways that front an OpenAI-shaped API with a differently
 * named key header. Streaming via SSE. Providers registered with a non-openai
 * wire_format are rejected here and relayed from /v1/messages instead.
 */
class CloudServer : public WrappedServer {
public:
    CloudServer(const std::string& provider,
                const std::string& log_level,
                ModelManager* model_manager,
                BackendManager* backend_manager,
                CloudProviderRegistry* registry);

    ~CloudServer() override;

    void load(const std::string& model_name,
              const ModelInfo& model_info,
              const RecipeOptions& options,
              bool do_not_upgrade = false) override;

    void unload() override;

    bool is_backend_alive() const override;
    std::string get_backend_health_state() const override;

    json chat_completion(const json& request) override;
    json completion(const json& request) override;
    json responses(const json& request) override;

    void forward_streaming_request(const std::string& endpoint,
                                   const std::string& request_body,
                                   httplib::DataSink& sink,
                                   bool sse = true,
                                   long timeout_seconds = utils::HttpClient::kNoTimeout,
                                   TelemetryCallback telemetry_callback = nullptr) override;

    /// What a listing says beyond the models it returns. `key_rejected` is a
    /// 401 only: a 403 is also how a gateway answers a route it does not
    /// serve, or a key that may chat but not list.
    struct ListingVerdict {
        bool key_rejected = false;
        std::vector<std::string> non_chat_ids;
    };

    /// Fetch the list of models accessible to this API key from the
    /// provider's /v1/models endpoint. Returns ModelInfos with name,
    /// checkpoint, recipe, cloud_provider, type (inferred from id),
    /// labels, downloaded=true. Empty on any failure (network, auth,
    /// parse) — failures are logged but never thrown so cache build
    /// can continue with other providers.
    /// `auth_header` is expected to come from CloudProviderRegistry, which
    /// validates both fields on the way in — that is what keeps a configured
    /// value from injecting extra lines into the outgoing request.
    /// `listing_optional` is for a caller that has other models to offer: a
    /// missing /models endpoint is then logged quietly instead of warned about.
    static std::vector<ModelInfo> discover_models(
        const std::string& provider,
        const std::string& api_key,
        const std::string& base_url,
        bool allow_insecure_http = false,
        const CloudProviderRegistry::AuthHeader& auth_header = {},
        const std::string& wire_format = "openai",
        bool listing_optional = false,
        ListingVerdict* verdict = nullptr);

    /// One installed provider's listing: resolves its key and applies the
    /// credential and plaintext-endpoint policy first, so every caller of a
    /// listing enforces the same rules, then runs append_declared_models().
    /// Empty when the provider is ruled out or rejects the key; never throws.
    static std::vector<ModelInfo> discover_provider_models(
        const CloudProviderRegistry& registry,
        const std::string& provider);

    /// Registers the models an operator named by hand, which is all a provider
    /// without a /models endpoint can offer. A listed model always wins: it
    /// carries the provider's own metadata, while a declared one has only its
    /// declared labels and what its checkpoint suggests. An entry that
    /// validate_declared_models() would refuse is skipped, as is one whose
    /// public name a listed model already holds or that the provider itself
    /// lists as something other than a chat model.
    static void append_declared_models(
        const std::string& provider,
        const std::vector<CloudProviderRegistry::DeclaredModel>& declared,
        std::vector<ModelInfo>& models,
        const std::vector<std::string>& non_chat_ids = {});

    /// The checks that need to know how an entry becomes a model: a checkpoint
    /// the chat-only filter would drop from a listing, labels that name a mode
    /// the cloud backend does not serve, and two checkpoints that clean up to
    /// one public name ("foo" and "accounts/acme/models/foo"), of which only
    /// the first would be reachable. Returns "" when the list is usable.
    static std::string validate_declared_models(
        const std::string& provider,
        const std::vector<CloudProviderRegistry::DeclaredModel>& declared);

    /// Strict gateways reject any call that omits this, discovery included, so
    /// relay and discovery must send the same value.
    static constexpr const char* kAnthropicVersion = "2023-06-01";

    /// Outbound headers for a request to `provider`: the configured auth
    /// header, plus anything the wire format mandates.
    static std::map<std::string, std::string> upstream_headers(
        const CloudProviderRegistry::AuthHeader& auth_header,
        const std::string& api_key,
        const std::string& wire_format);

    /// Trust boundary for a discovery request. The AllowInsecureHttp opt-in
    /// only applies to plaintext http:// providers; an https:// provider stays
    /// HTTPS-only even if allow_insecure_http is stale or accidentally set, so
    /// a redirect can never downgrade the Bearer-carrying request to http.
    static utils::HttpSecurityPolicy discovery_policy(const std::string& base_url,
                                                      bool allow_insecure_http);

    /// Joins a provider base URL with a local endpoint path. The "/v1" the
    /// router puts on an endpoint is lemonade's own, not the provider's: a
    /// gateway may serve the OpenAI shape at a base with no version segment.
    static std::string upstream_url(const std::string& base_url,
                                    const std::string& endpoint);

    /// Parse context window and completion token limits from a provider's model
    /// JSON entry. Returns {max_context_window, max_output_tokens}.
    /// `include_input_budget`=false skips the max_input_tokens budget tier;
    /// see build_discovered_model() for how the two sources combine.
    static std::pair<int64_t, int64_t> parse_cloud_limits(const nlohmann::json& m,
                                                          bool include_input_budget = true);

    /// Parse the reasoning effort tiers a provider reports for a model,
    /// normalised to lowercase ("none", "minimal", "low", "medium", "high",
    /// "xhigh", "max", "ultra"). Reads OpenRouter-style reasoning.supported_efforts
    /// and supported_efforts, plus LiteLLM-style reasoning_effort_levels and
    /// supports_<tier>_reasoning_effort flags. Empty when the provider reports none.
    static std::vector<std::string> parse_cloud_reasoning_efforts(const nlohmann::json& m);

    /// Parse input/output modalities from a provider's model JSON entry.
    /// Reads architecture.input_modalities/output_modalities (OpenRouter),
    /// modalities.input/output, and top-level input_modalities/output_modalities.
    /// Returns {input, output}; each is empty when the provider doesn't report it.
    static std::pair<std::vector<std::string>, std::vector<std::string>> parse_cloud_modalities(const nlohmann::json& m);

    /// Whether the provider reports the model accepts a "temperature" parameter
    /// (supported_parameters / supported_openai_params containing "temperature").
    static bool parse_cloud_temperature(const nlohmann::json& m);

    /// Parse a /v1/model/info response into a map from model_name to the
    /// model_info object. Accepts the OpenAI-style envelope {"data": [...]}
    /// and a bare top-level array. Returns an empty map on any shape mismatch.
    static std::map<std::string, nlohmann::json> parse_model_info_index(const nlohmann::json& body);

    /// Build one discovered model from a /v1/models listing entry, optionally
    /// enriched from the provider's /v1/model/info entry for the same model.
    /// `declared_labels` join the capabilities the two sources report, so a
    /// declared `vision` also gives the model its image input.
    static ModelInfo build_discovered_model(const std::string& provider,
                                            const nlohmann::json& listing,
                                            const nlohmann::json* model_info,
                                            const std::vector<std::string>& declared_labels = {});

    /// Parse a provider's model pricing as USD per 1M tokens. Returns {input, output};
    /// a component is -1 when the provider does not report it in USD.
    static std::pair<double, double> parse_cloud_cost(const nlohmann::json& m);

private:
    struct ResolvedCreds {
        std::string api_key;
        std::string base_url;
        CloudProviderRegistry::AuthHeader auth_header;
        bool insecure_http_blocked = false;
        utils::HttpSecurityPolicy policy =
            utils::HttpSecurityPolicy::ExternalHttpsOnly;
    };

    // Looks up creds from the registry. Returns empty fields when the
    // provider is unauthenticated or the registry is missing — callers
    // surface that as a clean 401-shape error.
    ResolvedCreds resolve_creds() const;

    json post_with_auth(const std::string& path, const json& request,
                        const ResolvedCreds& creds,
                        long timeout_seconds = utils::HttpClient::kNoTimeout);
    json rewrite_model_field(const json& request) const;
    // When true, the endpoints implemented here are unreachable for this
    // provider — it is served from /v1/messages instead.
    bool wire_format_mismatch() const;
    std::string wire_format_message() const;
    json wire_format_error() const;
    json missing_creds_error() const;
    std::string missing_creds_sse() const;
    json insecure_http_error() const;
    std::string insecure_http_sse() const;

    std::string provider_;       // e.g., "fireworks", "openai", "groq"
    std::string upstream_model_; // provider's model id (from ModelInfo.checkpoint())
    CloudProviderRegistry* registry_ = nullptr;  // Not owned
    bool loaded_ = false;
};

namespace cloud {
// Factory for the cloud backend (constructs the server class — lemond only).
std::unique_ptr<WrappedServer> create(const BackendContext& ctx);
const BackendSpec* spec();
const BackendOps* ops();
constexpr uint32_t capabilities() { return capability_mask_of<CloudServer>(); }
}  // namespace cloud
}  // namespace backends
}  // namespace lemon
