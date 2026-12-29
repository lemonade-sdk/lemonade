#pragma once

#include "lemon/backends/backend_registry.h"

#include "lemon/wrapped_server.h"
#include "lemon/backends/backend_utils.h"
#include "lemon/backends/llamacpp/llamacpp_rulehead.h"
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>

namespace lemon {
namespace backends {

class LlamaCppServer : public WrappedServer, public IEmbeddingsServer, public IRerankingServer,
                       public IClassificationServer, public ISystemOneServer,
                       public ISlotsServer, public ITokenizerServer {
public:
    static InstallParams get_install_params(const std::string& backend, const std::string& version);


    LlamaCppServer(const std::string& log_level,
                   ModelManager* model_manager,
                   BackendManager* backend_manager);

    void load(const std::string& model_name,
             const ModelInfo& model_info,
             const RecipeOptions& options,
             bool do_not_upgrade = false) override;

    // ICompletionServer implementation
    json chat_completion(const json& request) override;
    json completion(const json& request) override;
    json responses(const json& request) override;

    void forward_streaming_request(const std::string& endpoint,
                                   const std::string& request_body,
                                   httplib::DataSink& sink,
                                   bool sse = true,
                                   long timeout_seconds = utils::HttpClient::kNoTimeout,
                                   TelemetryCallback telemetry_callback = nullptr) override;

    // IEmbeddingsServer implementation
    json embeddings(const json& request) override;

    // IRerankingServer implementation
    json reranking(const json& request) override;

    // IClassificationServer implementation
    json classify(const json& request) override;

    nlohmann::ordered_json systemone(const nlohmann::ordered_json& request) override;

    // ISlotsServer implementation
    json get_slots() override;
    json slots_action(int slot_id, const std::string& action, const json& request_body) override;

    // ITokenizerServer implementation
    json tokenize(const json& request) override;

private:
    // Checks that llama-server started `requests` slots of `ctx_size` tokens
    // (when more than one was asked for) and records what /health reports.
    void report_parallel_requests(int requests, int ctx_size);

    // llama-server echoes the local .gguf path it was launched with (`-m <path>`)
    // in the OpenAI `model` field. Rewrite it to the client-facing model id so
    // responses don't leak absolute filesystem paths (and usernames).
    json normalize_response_model(json response, const json& request) const;

    json unsupported_decision_request(const std::string& operation) const;
    nlohmann::ordered_json forward_systemone(const nlohmann::ordered_json& body);
    // /v1/systemone for both systemone() and classify(): the `laya` cut check,
    // then llama-server, then `truncated` on each answer.
    nlohmann::ordered_json decide(const nlohmann::ordered_json& body);
    // The error to return when a `laya` model would cut an option or a question
    // of `body`, or they cannot be counted; empty when it reads them whole.
    std::optional<json> laya_cut_error(const nlohmann::ordered_json& body);

    json classify_with_rule_head(const json& request);

    std::shared_ptr<const llamacpp::RuleHead> rule_head_;
    struct RuleHeadCounts {
        size_t specials = 0;  // special tokens around an empty input
        size_t lead = 0;      // how many of them come before the input
        size_t elision = 0;   // tokens in the elision marker
        bool one_call = false;  // the special tokens wrap any input the same way
    };
    // Fixed for a loaded model, so counted once by the first rule-head request.
    // Clients repeat their label sets, so the tokens of a label block are kept too.
    std::mutex rule_head_counts_mutex_;
    std::optional<RuleHeadCounts> rule_head_counts_;
    std::unordered_map<std::string, json> rule_head_label_tokens_;
    bool decision_model_ = false;
    std::string decision_type_;
    int64_t decision_max_head_tokens_ = 0;
    int encoder_max_input_tokens_ = 0;
};

namespace llamacpp {
// Factory for the llamacpp backend (constructs the server class — lemond only).
std::unique_ptr<WrappedServer> create(const BackendContext& ctx);
const BackendSpec* spec();
const BackendOps* ops();
constexpr uint32_t capabilities() { return capability_mask_of<LlamaCppServer>(); }
}  // namespace llamacpp
}  // namespace backends
}  // namespace lemon
