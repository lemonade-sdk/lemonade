#pragma once

#include <nlohmann/json.hpp>

#include <cstdint>
#include <string>
#include <vector>

// Concurrent requests to one loaded model: the parallel_requests load option,
// how each backend provides it, and what /health reports about it.
namespace lemon::parallel {

using nlohmann::json;

inline constexpr const char* kOption = "parallel_requests";
inline constexpr int kMaxRequests = 8;

// The load option. Unset or 0 keeps the backend's default (one request at a
// time for llama.cpp, gufo and Loom). Throws std::invalid_argument otherwise.
int requested(const json& value);

// drop a fixed --parallel 1 pin if more slots are requested
std::string drop_legacy_parallel_pin(const std::string& llamacpp_args);

// The recipes that can provide parallel_requests.
bool recipe_supported(const std::string& recipe);

// Lemonade's ctx_size is the context of one request. llama-server sizes
// --ctx-size for all of its slots together.
int total_llama_context(int per_request, int requests);

// Auto-tune budgets the whole KV cache. Each request gets an equal share,
// aligned down to 512 tokens. Values <= 0 (auto-tune sentinels) pass through.
std::int64_t per_request_auto_context(std::int64_t total, int requests);

// Empty when llama-server's /slots lists exactly `requests` slots of at least
// `context` tokens each; otherwise why not.
std::string llama_slots_problem(const json& slots, int requests, std::int64_t context);

// Empty when gufo's /props reports `requests` sessions; otherwise why not.
std::string gufo_props_problem(const json& props, int requests);

// What /health reports about concurrent requests for one loaded model.
struct Report {
    int requests = 0;                 // requests that compute at once; 0 = unknown
    std::int64_t context_tokens = 0;  // context each request may use; 0 = unknown
    // per_request: each request has its own reserved context.
    // shared: one pool that may not hold every request at full context.
    // paged: continuous batching over a paged cache (vLLM).
    std::string kv;
    // What a shared or paged pool does when it is full: "queue" (the request
    // waits) or "error" (the request fails). Empty when not applicable or unknown.
    std::string on_overflow;
    // requests and context_tokens read back from the running backend. kv and
    // on_overflow always follow from the launch arguments.
    bool verified = false;

    // An empty object when nothing is known.
    json to_json() const;
};

// llama.cpp: slots and their context from /slots (null when unavailable), the
// KV layout from the launch arguments.
Report llama_report(const json& slots, const std::vector<std::string>& launch_args,
                    std::int64_t context_tokens);
// gufo: sessions from /props (null when unavailable), else from the launch arguments.
Report gufo_report(const json& props, const std::vector<std::string>& launch_args,
                   std::int64_t context_tokens);
// Loom: rows of an elastic pool, as deployed by Lemonade (0 = the card's own setting).
Report loom_report(int requests, std::int64_t context_tokens);
// vLLM: continuous batching; --max-num-seqs when the launch arguments set it.
Report vllm_report(const std::vector<std::string>& launch_args, std::int64_t context_tokens);

// gufo: the arguments that start `requests` sessions (none for 0). Throws when
// gufo_args already sets the session count.
std::vector<std::string> gufo_session_args(int requests, const std::vector<std::string>& custom);

// Loom: a deployment that references the bundle's card and preset and runs
// `requests` sessions on an elastic pool. Throws when loom_args asks for a
// fixed pool.
json loom_deployment(const std::string& name, const std::string& card_path,
                     const std::string& preset, int requests,
                     const std::vector<std::string>& custom);
// loom-serve arguments for that deployment: --model points at it, the preset
// moves into it, and the pool backing becomes elastic.
std::vector<std::string> loom_deployment_args(const std::vector<std::string>& argv,
                                              const std::string& deployment_path);

}  // namespace lemon::parallel
