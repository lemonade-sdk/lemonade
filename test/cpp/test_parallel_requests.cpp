#include "lemon/parallel_requests.h"
#include "lemon/utils/custom_args.h"

#include <cstdlib>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

namespace parallel = lemon::parallel;
using nlohmann::json;

namespace {
int failures = 0;
void check(bool ok, const char* message) {
    if (!ok) {
        std::cerr << "FAIL: " << message << '\n';
        ++failures;
    }
}

template <typename F>
bool throws_invalid(F&& f) {
    try {
        f();
    } catch (const std::invalid_argument&) {
        return true;
    }
    return false;
}

json slots(std::initializer_list<int> contexts) {
    json out = json::array();
    int id = 0;
    for (int n : contexts) out.push_back({{"id", id++}, {"n_ctx", n}});
    return out;
}

void option() {
    check(parallel::requested(json()) == 0, "unset means the backend default");
    check(parallel::requested(0) == 0, "0 means the backend default");
    check(parallel::requested(4) == 4, "a count within range is taken");
    check(parallel::requested(parallel::kMaxRequests) == parallel::kMaxRequests, "the maximum is allowed");
    check(throws_invalid([] { parallel::requested(parallel::kMaxRequests + 1); }), "above the maximum is refused");
    check(throws_invalid([] { parallel::requested(-1); }), "a negative count is refused");
    check(throws_invalid([] { parallel::requested("4"); }), "a string is refused");
    check(throws_invalid([] { parallel::requested(2.5); }), "a fraction is refused");
    check(parallel::recipe_supported("llamacpp") && parallel::recipe_supported("gufo") &&
              parallel::recipe_supported("loom"),
          "llama.cpp, gufo and Loom provide parallel requests");
    check(!parallel::recipe_supported("vllm") && !parallel::recipe_supported("flm"),
          "other recipes do not take the option");
}

void legacy_pin() {
    using parallel::drop_legacy_parallel_pin;
    check(drop_legacy_parallel_pin("--parallel 1") == "", "the saved pin alone is dropped");
    check(drop_legacy_parallel_pin("-ub 2048 --parallel 1") == "-ub 2048", "the saved pin is dropped");
    check(drop_legacy_parallel_pin("-np 1 --temp 0.7") == "--temp 0.7", "-np 1 is dropped");
    check(drop_legacy_parallel_pin("--parallel=1 --temp 0.7") == "--temp 0.7", "--parallel=1 is dropped");
    check(drop_legacy_parallel_pin("-np=1") == "", "-np=1 is dropped");
    check(drop_legacy_parallel_pin("--parallel 2") == "--parallel 2", "another count stays a conflict");
    check(drop_legacy_parallel_pin("-np 4 --temp 0.7") == "-np 4 --temp 0.7", "another -np stays a conflict");
    check(drop_legacy_parallel_pin("--parallel") == "--parallel", "a flag without a value is kept");
    check(drop_legacy_parallel_pin("--threads 1") == "--threads 1", "other flags with 1 are kept");
    check(drop_legacy_parallel_pin("") == "", "empty args stay empty");

    const std::string spaced = "--chat-template-kwargs  '{\"enable_thinking\": false}'   --temp 1";
    check(drop_legacy_parallel_pin(spaced) == spaced, "args without the pin come back byte for byte");

    const std::string shell_quoted = "--chat-template-kwargs '{\"name\":\"O'\"'\"'Brien\"}'";
    check(drop_legacy_parallel_pin("--parallel 1 " + shell_quoted) == shell_quoted,
          "concatenated shell quotes stay as written when the pin is dropped");
    check(lemon::utils::parse_custom_args(drop_legacy_parallel_pin(shell_quoted + " -np 1")) ==
              std::vector<std::string>({"--chat-template-kwargs", "{\"name\":\"O'Brien\"}"}),
          "the JSON still parses with O'Brien in it");
    check(drop_legacy_parallel_pin("--temp  0.7 --parallel 1 --top-k 40") == "--temp  0.7 --top-k 40",
          "only the pin and its separator are cut");
    check(drop_legacy_parallel_pin("--parallel 1 -np 1 --temp 1") == "--temp 1", "two pins are both cut");
    check(drop_legacy_parallel_pin("\"--parallel=1\" --temp 1") == "--temp 1", "a quoted pin is cut");

    const std::string quoted = "--parallel 1 --system-prompt-file \"/a b/p.txt\" --temp 1";
    const std::string cleaned = drop_legacy_parallel_pin(quoted);
    check(lemon::utils::parse_custom_args(cleaned) ==
              std::vector<std::string>({"--system-prompt-file", "/a b/p.txt", "--temp", "1"}),
          "quoted values survive when the pin is dropped");
}

void contexts() {
    check(parallel::total_llama_context(32768, 0) == 32768, "one request keeps ctx_size");
    check(parallel::total_llama_context(32768, 1) == 32768, "one request keeps ctx_size");
    check(parallel::total_llama_context(32768, 4) == 131072, "llama-server gets ctx_size for every slot");
    check(throws_invalid([] { parallel::total_llama_context(0, 4); }), "an unresolved ctx_size is refused");
    check(throws_invalid([] { parallel::total_llama_context(1 << 30, 4); }), "an overflowing total is refused");

    check(parallel::per_request_auto_context(-2, 4) == -2, "the not-auto sentinel passes through");
    check(parallel::per_request_auto_context(100000, 1) == 100000, "one request keeps the auto budget");
    check(parallel::per_request_auto_context(131072, 4) == 32768, "the auto budget is shared equally");
    check(parallel::per_request_auto_context(100000, 3) == 33280, "a share is aligned down to 512 tokens");
    check(throws_invalid([] { parallel::per_request_auto_context(1500, 4); }), "a share under 512 tokens is refused");
}

void verification() {
    check(parallel::llama_slots_problem(slots({8192, 8192}), 2, 8192).empty(), "matching slots pass");
    check(parallel::llama_slots_problem(slots({8448, 8448}), 2, 8192).empty(), "padded slots pass");
    check(!parallel::llama_slots_problem(slots({8192}), 2, 8192).empty(), "too few slots fail");
    check(!parallel::llama_slots_problem(slots({4096, 4096}), 2, 8192).empty(), "small slots fail");
    check(!parallel::llama_slots_problem(json(), 2, 8192).empty(), "no slot list fails");
    check(!parallel::llama_slots_problem(json::array({{{"id", 0}}, {{"id", 1}}}), 2, 8192).empty(),
          "slots without n_ctx fail");

    check(parallel::gufo_props_problem({{"total_slots", 3}}, 3).empty(), "gufo sessions pass");
    check(!parallel::gufo_props_problem({{"total_slots", 1}}, 3).empty(), "too few gufo sessions fail");
    check(!parallel::gufo_props_problem(json::object(), 3).empty(), "unreported gufo sessions fail");
}

void reports() {
    const std::vector<std::string> separate = {"llama-server", "-m", "x.gguf", "--ctx-size", "16384",
                                               "--parallel", "2", "--no-kv-unified"};
    json r = parallel::llama_report(slots({8192, 8192}), separate, 8192).to_json();
    check(r == json({{"requests", 2}, {"context_tokens", 8192}, {"kv", "per_request"}, {"verified", true}}),
          "llama.cpp separate slots report per-request context");

    r = parallel::llama_report(slots({8192}), {"llama-server", "--parallel", "1"}, 8192).to_json();
    check(r.value("requests", 0) == 1 && r.value("kv", "") == "per_request", "one slot is per request");

    r = parallel::llama_report(json(), {"llama-server", "-np", "4", "-kvu"}, 32768).to_json();
    check(r.value("requests", 0) == 4 && r.value("kv", "") == "shared" &&
              r.value("on_overflow", "") == "error" && r.value("verified", true) == false,
          "a unified buffer is shared and fails on overflow");

    r = parallel::llama_report(json(), {"llama-server", "--parallel=4"}, 8192).to_json();
    check(r.value("kv", "") == "per_request", "an explicit count without -kvu has separate caches");

    r = parallel::llama_report(json(), {"llama-server", "-np", "2", "--no-kv-unified", "-kvu"}, 8192).to_json();
    check(r.value("kv", "") == "shared" && r.value("on_overflow", "") == "error",
          "the last KV-mode flag wins (unified)");
    r = parallel::llama_report(json(), {"llama-server", "-np", "2", "-kvu", "-no-kvu"}, 8192).to_json();
    check(r.value("kv", "") == "per_request", "the last KV-mode flag wins (separate)");

    r = parallel::llama_report(json(), {"llama-server", "-c", "8192"}, 8192).to_json();
    check(!r.contains("requests") && r.value("kv", "") == "shared",
          "llama-server's automatic slot count shares one buffer");

    r = parallel::gufo_report({{"total_slots", 4}}, {"gufo"}, 65536).to_json();
    check(r == json({{"requests", 4}, {"context_tokens", 65536}, {"kv", "per_request"}, {"verified", true}}),
          "gufo sessions each reserve a full context");
    r = parallel::gufo_report({{"total_slots", 4}, {"max_prompt_tokens", 20000}}, {"gufo"}, 65536).to_json();
    check(r.value("kv", "") == "shared" && r.value("on_overflow", "") == "queue",
          "gufo sessions that share state wait for room");
    r = parallel::gufo_report(json(), {"gufo", "serve", "llm"}, 65536).to_json();
    check(r.value("requests", 0) == 1 && r.value("verified", true) == false,
          "gufo's default is one unverified session");
    check(!r.contains("kv") && !r.contains("on_overflow"),
          "an unverified gufo report does not guess the allocation mode");
    r = parallel::gufo_report(json(), {"gufo", "serve", "llm", "--sessions", "4"}, 65536).to_json();
    check(r.value("requests", 0) == 4 && r.value("verified", true) == false,
          "unread gufo sessions come from the launch arguments");
    check(!r.contains("kv"), "the launch-argument fallback keeps no kv claim");

    r = parallel::loom_report(3, 32768).to_json();
    check(r == json({{"requests", 3}, {"context_tokens", 32768}, {"kv", "shared"}, {"verified", false}}),
          "Loom rows share an elastic pool");
    r = parallel::loom_report(0, 32768).to_json();
    check(r == json({{"context_tokens", 32768}, {"verified", false}}), "default Loom reports only its context");

    r = parallel::vllm_report({"vllm", "serve", "--max-num-seqs", "16"}, 40960).to_json();
    check(r == json({{"requests", 16}, {"context_tokens", 40960}, {"kv", "paged"}, {"on_overflow", "queue"},
                     {"verified", false}}),
          "vLLM reports its batch limit");
    r = parallel::vllm_report({"vllm", "serve"}, 40960).to_json();
    check(!r.contains("requests") && r.value("kv", "") == "paged", "vLLM's default batch limit is not guessed");

    check(parallel::Report{}.to_json().empty(), "an empty report is an empty object");
}

void launch_arguments() {
    check(parallel::gufo_session_args(0, {"--sessions", "4"}).empty(), "0 keeps gufo_args' sessions");
    check(parallel::gufo_session_args(1, {}) == std::vector<std::string>({"--sessions", "1"}),
          "one gufo session is applied");
    check(throws_invalid([] { parallel::gufo_session_args(1, {"--sessions", "4"}); }),
          "one session conflicts with gufo_args --sessions");
    check(parallel::gufo_session_args(3, {"--temp", "0.7"}) == std::vector<std::string>({"--sessions", "3"}),
          "gufo gets --sessions");
    check(throws_invalid([] { parallel::gufo_session_args(3, {"-j", "2"}); }), "gufo_args -j conflicts");
    check(throws_invalid([] { parallel::gufo_session_args(3, {"--sessions=2"}); }), "gufo_args --sessions conflicts");

    const json deployment = parallel::loom_deployment("qwen", "/b/card.json", "fast", 3, {});
    check(deployment == json({{"name", "qwen"},
                              {"model", {{"path", "/b/card.json"}, {"preset", "fast"}}},
                              {"definition", {{"kind", "text"}, {"max_sessions", 3}, {"rows", 3}}}}),
          "Loom deployment references the card with that many rows");
    check(!parallel::loom_deployment("qwen", "/b/card.json", "", 2, {})["model"].contains("preset"),
          "no preset is named when the card has none");
    check(throws_invalid([] { parallel::loom_deployment("q", "/c", "", 2, {"--pool_backing=fixed"}); }),
          "a fixed pool is refused");
    check(throws_invalid([] { parallel::loom_deployment("q", "/c", "", 2, {"--pool_backing", "fixed"}); }),
          "a fixed pool is refused in two tokens");

    const std::vector<std::string> argv = {"--model=/b/card.json", "--listen=127.0.0.1:9000",
                                           "--device=amdgpu://", "--preset=fast",
                                           "--pool_backing=fixed", "--preload", "--memory_bytes=1"};
    check(parallel::loom_deployment_args(argv, "/tmp/d/deployment.json") ==
              std::vector<std::string>({"--model=/tmp/d/deployment.json", "--listen=127.0.0.1:9000",
                                        "--device=amdgpu://", "--preload", "--memory_bytes=1",
                                        "--pool_backing=elastic"}),
          "Loom runs the deployment on an elastic pool");
}
}  // namespace

int main() {
    option();
    legacy_pin();
    contexts();
    verification();
    reports();
    launch_arguments();
    if (failures == 0) std::cout << "Parallel request assertions passed\n";
    return failures == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
}
