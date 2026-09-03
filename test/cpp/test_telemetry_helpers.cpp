#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <httplib.h>
#include <map>
#include <string>
#include <thread>
#include <vector>
#include "lemon/backends/backend_descriptor_registry.h"
#include "lemon/backends/vllm/vllm_server.h"
#include "lemon/prometheus_metrics.h"
#include "lemon/runtime_config.h"
#include "lemon/server/router_dispatch.h"
#include "lemon/streaming_proxy.h"
#include "lemon/utils/aixlog.hpp"
#include "lemon/utils/conversation_fingerprint.h"
#include "lemon/wrapped_server.h"
#include "telemetry.h"

namespace lemon::telemetry {
    std::string standardize_thinking(const std::string& text);
    std::string hex_to_bytes(const std::string& hex);
}

static int g_failures = 0;

static void check_eq(const char* name, const std::string& actual, const std::string& expected) {
    bool ok = (actual == expected);
    std::printf("[%s] %s\n", ok ? "PASS" : "FAIL", name);
    if (!ok) {
        std::printf("      Expected: \"%s\"\n", expected.c_str());
        std::printf("      Actual:   \"%s\"\n", actual.c_str());
        ++g_failures;
    }
}

static void check_bool(const char* name, bool actual, bool expected) {
    bool ok = (actual == expected);
    std::printf("[%s] %s\n", ok ? "PASS" : "FAIL", name);
    if (!ok) {
        std::printf("      Expected: %s\n", expected ? "true" : "false");
        std::printf("      Actual:   %s\n", actual ? "true" : "false");
        ++g_failures;
    }
}

static void check_double(const char* name, const std::map<std::string, nlohmann::json>& m, const std::string& key, double expected) {
    auto it = m.find(key);
    bool ok = (it != m.end() && (it->second.is_number() || it->second.is_number_integer()) && std::abs(it->second.get<double>() - expected) < 1e-6);
    std::printf("[%s] %s (key: %s)\n", ok ? "PASS" : "FAIL", name, key.c_str());
    if (!ok) {
        if (it == m.end()) {
            std::printf("      Key not found in map!\n");
        } else {
            std::printf("      Expected: %f\n", expected);
            std::printf("      Actual:   %s\n", it->second.dump().c_str());
        }
        ++g_failures;
    }
}

static void check_map_empty(const char* name, const std::map<std::string, nlohmann::json>& m) {
    bool ok = m.empty();
    std::printf("[%s] %s (expected empty)\n", ok ? "PASS" : "FAIL", name);
    if (!ok) {
        std::printf("      Actual size: %zu\n", m.size());
        ++g_failures;
    }
}


static void test_route_span_attributes() {
    using lemon::telemetry::route_span_attributes;

    check_bool("route attributes: empty payload emits nothing",
               route_span_attributes("").empty(), true);
    check_bool("route attributes: malformed JSON emits nothing",
               route_span_attributes("{not json").empty(), true);
    check_bool("route attributes: non-object payload emits nothing",
               route_span_attributes("[1,2,3]").empty(), true);

    auto attrs = route_span_attributes(
        R"({"collection":"user.RouterKit","to":"Qwen3-8B-GGUF",)"
        R"("matched_rule":"code-remote","default_used":false,)"
        R"("cost_tier":"free","cost_input_per_million":0.15})");

    check_eq("route attributes: collection is namespaced under llm.route",
             attrs.count("llm.route.collection") ? attrs.at("llm.route.collection").get<std::string>() : "<missing>",
             "user.RouterKit");
    check_eq("route attributes: selected candidate",
             attrs.count("llm.route.to") ? attrs.at("llm.route.to").get<std::string>() : "<missing>",
             "Qwen3-8B-GGUF");
    check_eq("route attributes: matched rule",
             attrs.count("llm.route.matched_rule") ? attrs.at("llm.route.matched_rule").get<std::string>() : "<missing>",
             "code-remote");
    check_bool("route attributes: default_used keeps its false value",
               attrs.count("llm.route.default_used") && attrs.at("llm.route.default_used") == false, true);
    check_eq("route attributes: flattened cost_tier",
             attrs.count("llm.route.cost_tier") ? attrs.at("llm.route.cost_tier").get<std::string>() : "<missing>",
             "free");
    check_bool("route attributes: flattened per-million price stays numeric",
               attrs.count("llm.route.cost_input_per_million") &&
                   attrs.at("llm.route.cost_input_per_million").is_number() &&
                   attrs.at("llm.route.cost_input_per_million").get<double>() == 0.15, true);

    // A span attribute is a scalar, so a nested member is skipped rather than
    // stringified into something no backend can filter on.
    auto nested = route_span_attributes(R"({"to":"m","trace":[{"rule":"r"}],"outputs":{"a":1}})");
    check_bool("route attributes: nested array is skipped", nested.count("llm.route.trace") == 0, true);
    check_bool("route attributes: nested object is skipped", nested.count("llm.route.outputs") == 0, true);
    check_bool("route attributes: scalars alongside nested members still emit",
               nested.count("llm.route.to") == 1, true);
}

static void test_route_span_payload_flattens_estimated_cost() {
    lemon::RouterDispatchResult result;
    result.requested_model = "user.RouterKit";
    result.selected_model = "Qwen3-8B-GGUF";
    result.decision.route_to = "Qwen3-8B-GGUF";
    result.decision.matched_rule = "code-remote";
    result.decision.default_used = false;
    result.decision.outputs = nlohmann::json{
        {"estimated_cost",
         {{"cost_tier", "low"}, {"cost_input_per_million", 0.15}, {"to", "shadowed"},
          {"breakdown", {{"input", 1}}}}}};

    const nlohmann::json payload = lemon::route_span_payload(result);
    check_eq("route payload: decision's own to is kept",
             payload.value("to", std::string("<missing>")), "Qwen3-8B-GGUF");
    check_eq("route payload: cost_tier flattened from estimated_cost",
             payload.value("cost_tier", std::string("<missing>")), "low");
    check_bool("route payload: price flattened from estimated_cost",
               payload.contains("cost_input_per_million") &&
                   payload.at("cost_input_per_million") == 0.15, true);
    check_bool("route payload: nested cost member is skipped", payload.contains("breakdown"), false);
    check_bool("route payload: no estimated_cost emits only the decision",
               lemon::route_span_payload(lemon::RouterDispatchResult{}).size() == 4, true);
}

static void test_backend_metric_sample_labels() {
    const std::map<std::string, std::string> lemonade_labels = {
        {"device", "gpu"}, {"model_name", "M"}, {"recipe", "llamacpp"}};

    check_eq("backend sample: a backend label Lemonade also sets becomes exported_<name>",
             lemon::rewrite_backend_metric_sample(
                 "avalon:memory_bytes{tier=\"disk\",device=\"ROCm0\",kind=\"dense_weights\"} 43867958784",
                 lemonade_labels, "llamacpp"),
             "lemonade_llamacpp_avalon_memory_bytes{tier=\"disk\",exported_device=\"ROCm0\","
             "kind=\"dense_weights\",device=\"gpu\",model_name=\"M\",recipe=\"llamacpp\"} 43867958784");

    check_eq("backend sample: labels without a collision are unchanged",
             lemon::rewrite_backend_metric_sample("llamacpp:prompt_tokens_total{slot=\"0\"} 10", lemonade_labels, "llamacpp"),
             "lemonade_llamacpp_prompt_tokens_total{slot=\"0\",device=\"gpu\",model_name=\"M\","
             "recipe=\"llamacpp\"} 10");

    check_eq("backend sample: a sample without labels gets Lemonade's",
             lemon::rewrite_backend_metric_sample("llamacpp:requests_processing 1", lemonade_labels, "llamacpp"),
             "lemonade_llamacpp_requests_processing{device=\"gpu\",model_name=\"M\",recipe=\"llamacpp\"} 1");

    check_eq("backend sample: a label value that mentions a label name is not renamed",
             lemon::rewrite_backend_metric_sample(
                 "x{note=\"a,device=\\\"b\\\"\",device=\"c\"} 1", lemonade_labels, "llamacpp"),
             "lemonade_llamacpp_x{note=\"a,device=\\\"b\\\"\",exported_device=\"c\",device=\"gpu\","
             "model_name=\"M\",recipe=\"llamacpp\"} 1");

    check_eq("backend sample: blanks after = still let a colliding label be renamed",
             lemon::rewrite_backend_metric_sample("x{device= \"a\",kind=\t\"b\"} 1", lemonade_labels, "llamacpp"),
             "lemonade_llamacpp_x{exported_device=\"a\",kind=\"b\",device=\"gpu\",model_name=\"M\","
             "recipe=\"llamacpp\"} 1");

    check_eq("backend sample: an exported_ name that also collides gains another prefix",
             lemon::rewrite_backend_metric_sample(
                 "x{device=\"a\",exported_device=\"b\"} 1", lemonade_labels, "llamacpp"),
             "lemonade_llamacpp_x{exported_exported_device=\"a\",exported_device=\"b\",device=\"gpu\","
             "model_name=\"M\",recipe=\"llamacpp\"} 1");
}

static void test_backend_metric_prefix() {
    const std::map<std::string, std::string> lemonade_labels = {{"model_name", "M"}};

    check_eq("backend sample: the prefix names the metric and is stripped from the backend's name",
             lemon::rewrite_backend_metric_sample("vllm:num_requests_waiting{engine=\"0\"} 3", lemonade_labels,
                                                  "vllm"),
             "lemonade_vllm_num_requests_waiting{engine=\"0\",model_name=\"M\"} 3");

    bool unchanged = true;
    for (const std::string recipe : {"llamacpp", "gufo", "llamacpp-hrx", "rocmfpx"}) {
        const auto* desc = lemon::backends::descriptor_for(recipe);
        if (desc == nullptr || !desc->exposes_prometheus_metrics || desc->prometheus_metrics_prefix != "llamacpp") {
            std::printf("      %s no longer exports lemonade_llamacpp_* metrics\n", recipe.c_str());
            unchanged = false;
        }
    }
    check_bool("backend metrics: backends scraped before the prefix existed keep the lemonade_llamacpp_ names",
               unchanged, true);
}

int main() {
    using lemon::telemetry::hex_to_bytes;
    using lemon::telemetry::standardize_thinking;

    std::printf("=== RUNNING TELEMETRY HELPERS C++ TESTS ===\n");

    test_route_span_attributes();
    test_route_span_payload_flattens_estimated_cost();

    // --- hex_to_bytes tests ---
    check_eq("hex_to_bytes: empty string", hex_to_bytes(""), "");
    check_eq("hex_to_bytes: basic lowercase", hex_to_bytes("48656c6c6f"), "Hello");
    check_eq("hex_to_bytes: case insensitive mixed", hex_to_bytes("48656C6C6f"), "Hello");
    check_eq("hex_to_bytes: numbers only", hex_to_bytes("313233"), "123");

    // --- standardize_thinking tests ---
    check_eq("standardize_thinking: no tags", standardize_thinking("Hello world"), "Hello world");

    // Replacing start tags
    check_eq("standardize_thinking: start tag <|think|>", standardize_thinking("<|think|>hello"), "<think>hello");
    check_eq("standardize_thinking: start tag <thought>", standardize_thinking("<thought>hello"), "<think>hello");

    // Replacing end tags
    check_eq("standardize_thinking: end tag </|think|>", standardize_thinking("hello</|think|>"), "hello</think>");
    check_eq("standardize_thinking: end tag </think|>", standardize_thinking("hello</think|>"), "hello</think>");
    check_eq("standardize_thinking: end tag </thought>", standardize_thinking("hello</thought>"), "hello</think>");

    // Collapsing duplicate start tags
    check_eq("standardize_thinking: duplicate start consecutive", standardize_thinking("<think><think>hello"), "<think>hello");
    check_eq("standardize_thinking: duplicate start newline", standardize_thinking("<think>\n<think>hello"), "<think>hello");
    check_eq("standardize_thinking: duplicate start spaces", standardize_thinking("<think>  <think>hello"), "<think>hello");

    // Collapsing duplicate end tags
    check_eq("standardize_thinking: duplicate end consecutive", standardize_thinking("hello</think></think>"), "hello</think>");
    check_eq("standardize_thinking: duplicate end newline", standardize_thinking("hello</think>\n</think>"), "hello</think>");
    check_eq("standardize_thinking: duplicate end spaces", standardize_thinking("hello</think>  </think>"), "hello</think>");
    check_eq("standardize_thinking: duplicate end mixed converted", standardize_thinking("hello</think>\n</think|>"), "hello</think>");

    // Transition tags
    check_eq("standardize_thinking: transition <turn|>", standardize_thinking("<think>thinking<turn|>"), "<think>thinking</think>\n<turn|>");
    check_eq("standardize_thinking: transition <|turn>", standardize_thinking("<think>thinking<|turn>"), "<think>thinking</think>\n<|turn>");
    check_eq("standardize_thinking: transition <turn|> already closed", standardize_thinking("<think>thinking</think><turn|>"), "<think>thinking</think><turn|>");

    // Complex mixed scenario
    check_eq("standardize_thinking: complex mixed start/end/duplicate",
             standardize_thinking("<|think|><think>thinking</think>\n</think|>"),
             "<think>thinking</think>");

    check_eq("standardize_thinking: complex transition replacement",
             standardize_thinking("<thought>thinking<|turn>"),
             "<think>thinking</think>\n<|turn>");

    std::printf("===========================================\n");

    // --- parse_vllm_metrics_text tests ---
    {
        // 1. Empty body
        auto res = lemon::backends::parse_vllm_metrics_text("");
        check_map_empty("parse_vllm_metrics_text: empty body", res);
    }
    {
        // 2. Gauges without labels
        std::string prometheus_data =
            "# HELP vllm:kv_cache_usage_perc KV-cache usage. 1 means 100 percent usage.\n"
            "# TYPE vllm:kv_cache_usage_perc gauge\n"
            "vllm:kv_cache_usage_perc 0.45\n"
            "vllm:num_requests_waiting 5\n"
            "vllm:num_requests_running 2\n";
        auto res = lemon::backends::parse_vllm_metrics_text(prometheus_data);
        check_double("parse_vllm_metrics_text: kv_cache_usage_perc", res, "llm.vllm.gpu_cache_usage_factor", 0.45);
        check_double("parse_vllm_metrics_text: num_requests_waiting", res, "llm.vllm.num_requests_waiting", 5.0);
        check_double("parse_vllm_metrics_text: num_requests_running", res, "llm.vllm.num_requests_running", 2.0);
    }
    {
        // 3. Labeled gauges in the order vLLM 0.20 exports them
        std::string prometheus_data =
            "vllm:num_requests_running{engine=\"0\",model_name=\"some_model\"} 3.0\n"
            "vllm:num_requests_waiting{engine=\"0\",model_name=\"some_model\"} 12.0\n"
            "vllm:num_requests_waiting_by_reason{engine=\"0\",model_name=\"some_model\",reason=\"capacity\"} 12.0\n"
            "vllm:num_requests_waiting_by_reason{engine=\"0\",model_name=\"some_model\",reason=\"deferred\"} 0.0\n"
            "vllm:kv_cache_usage_perc{engine=\"0\",model_name=\"some_model\"} 0.75\n";
        auto res = lemon::backends::parse_vllm_metrics_text(prometheus_data);
        check_double("parse_vllm_metrics_text labeled: num_requests_running", res, "llm.vllm.num_requests_running", 3.0);
        check_double("parse_vllm_metrics_text labeled: num_requests_waiting ignores waiting_by_reason", res, "llm.vllm.num_requests_waiting", 12.0);
        check_double("parse_vllm_metrics_text labeled: kv_cache_usage_perc", res, "llm.vllm.gpu_cache_usage_factor", 0.75);
    }
    {
        // 4. Malformed input
        std::string prometheus_data =
            "vllm:kv_cache_usage_perc\n"
            "vllm:num_requests_waiting abc\n"
            "vllm:num_requests_running 1.5 2.5\n";
        auto res = lemon::backends::parse_vllm_metrics_text(prometheus_data);
        check_double("parse_vllm_metrics_text malformed: num_requests_running last space", res, "llm.vllm.num_requests_running", 2.5);

        auto it_gpu = res.find("llm.vllm.gpu_cache_usage_factor");
        bool gpu_missing = (it_gpu == res.end());
        std::printf("[%s] parse_vllm_metrics_text malformed: kv_cache_usage_perc is skipped\n", gpu_missing ? "PASS" : "FAIL");
        if (!gpu_missing) ++g_failures;

        auto it_wait = res.find("llm.vllm.num_requests_waiting");
        bool wait_missing = (it_wait == res.end());
        std::printf("[%s] parse_vllm_metrics_text malformed: num_requests_waiting (abc) is skipped\n", wait_missing ? "PASS" : "FAIL");
        if (!wait_missing) ++g_failures;
    }

    // --- parse_telemetry tests ---
    std::printf("===========================================\n");
    {
        auto check_int = [](const char* name, int actual, int expected) {
            bool ok = (actual == expected);
            std::printf("[%s] %s\n", ok ? "PASS" : "FAIL", name);
            if (!ok) {
                std::printf("      Expected: %d\n", expected);
                std::printf("      Actual:   %d\n", actual);
                ++g_failures;
            }
        };

        auto check_double_val = [](const char* name, double actual, double expected) {
            bool ok = (std::abs(actual - expected) < 1e-6);
            std::printf("[%s] %s\n", ok ? "PASS" : "FAIL", name);
            if (!ok) {
                std::printf("      Expected: %f\n", expected);
                std::printf("      Actual:   %f\n", actual);
                ++g_failures;
            }
        };

        // 1. Root level usage
        {
            std::string buffer = "data: {\"usage\": {\"prompt_tokens\": 10, \"completion_tokens\": 20}}\n";
            auto tel = lemon::StreamingProxy::parse_telemetry(buffer);
            check_int("parse_telemetry: root usage prompt_tokens", tel.input_tokens, 10);
            check_int("parse_telemetry: root usage completion_tokens", tel.output_tokens, 20);
            check_int("parse_telemetry: usage sets prompt_tokens field", tel.prompt_tokens, 10);
            check_int("parse_telemetry: cache_tokens -1 when unreported", tel.cache_tokens, -1);
        }

        // 1a. extract_telemetry on complete response bodies (non-streaming)
        {
            nlohmann::json chat_body = nlohmann::json::parse(
                "{\"usage\": {\"prompt_tokens\": 59, \"completion_tokens\": 3, "
                "\"prompt_tokens_details\": {\"cached_tokens\": 33}}, "
                "\"timings\": {\"prompt_n\": 19, \"predicted_n\": 3, \"prompt_ms\": 100.0, "
                "\"predicted_per_second\": 50.0, \"cache_n\": 40}}");
            auto tel = lemon::StreamingProxy::extract_telemetry(chat_body);
            check_int("extract_telemetry: timings override input", tel.input_tokens, 19);
            check_int("extract_telemetry: usage prompt preserved", tel.prompt_tokens, 59);
            check_int("extract_telemetry: timings cache_n wins", tel.cache_tokens, 40);
            check_int("extract_telemetry: output from timings", tel.output_tokens, 3);
        }
        {
            nlohmann::json responses_body = nlohmann::json::parse(
                "{\"usage\": {\"input_tokens\": 30, \"output_tokens\": 40, "
                "\"input_tokens_details\": {\"cached_tokens\": 12}}}");
            auto tel = lemon::StreamingProxy::extract_telemetry(responses_body);
            check_int("extract_telemetry: responses input_tokens", tel.input_tokens, 30);
            check_int("extract_telemetry: responses prompt from input", tel.prompt_tokens, 30);
            check_int("extract_telemetry: responses cached via input_tokens_details", tel.cache_tokens, 12);
            check_int("extract_telemetry: responses output_tokens", tel.output_tokens, 40);
            check_bool("extract_telemetry: responses usage sets tokens_reported", tel.tokens_reported, true);
        }
        {
            nlohmann::json responses_body = nlohmann::json::parse(
                "{\"object\": \"response\", \"error\": null, \"output\": []}");
            auto tel = lemon::StreamingProxy::extract_telemetry(responses_body);
            check_bool("extract_telemetry: responses without usage leaves tokens_reported false",
                       tel.tokens_reported, false);
        }

        // 1a'. accumulate_telemetry across a stream: content chunks counted, usage flags reporting
        {
            lemon::StreamingProxy::TelemetryData tel;
            lemon::StreamingProxy::accumulate_telemetry(nlohmann::json::parse(
                "{\"choices\": [{\"delta\": {\"content\": \"Hel\"}}]}"), tel);
            lemon::StreamingProxy::accumulate_telemetry(nlohmann::json::parse(
                "{\"choices\": [{\"delta\": {\"content\": \"lo\"}}]}"), tel);
            lemon::StreamingProxy::accumulate_telemetry(nlohmann::json::parse(
                "{\"choices\": [{\"delta\": {}, \"finish_reason\": \"stop\"}]}"), tel);
            check_int("accumulate_telemetry: counts content chunks", tel.output_chunks, 2);
            check_bool("accumulate_telemetry: no usage yet", tel.tokens_reported, false);
            lemon::StreamingProxy::accumulate_telemetry(nlohmann::json::parse(
                "{\"choices\": [], \"usage\": {\"prompt_tokens\": 7, \"completion_tokens\": 2}}"), tel);
            check_bool("accumulate_telemetry: usage marks tokens reported", tel.tokens_reported, true);
            check_int("accumulate_telemetry: usage output tokens", tel.output_tokens, 2);
        }
        {
            lemon::StreamingProxy::TelemetryData tel;
            lemon::StreamingProxy::accumulate_telemetry(nlohmann::json::parse(
                "{\"type\": \"response.output_text.delta\", \"delta\": \"Hi\"}"), tel);
            lemon::StreamingProxy::accumulate_telemetry(nlohmann::json::parse(
                "{\"type\": \"response.completed\", \"response\": {\"usage\": {\"input_tokens\": 9, \"output_tokens\": 4}}}"), tel);
            check_int("accumulate_telemetry: responses delta counted", tel.output_chunks, 1);
            check_bool("accumulate_telemetry: responses usage reported", tel.tokens_reported, true);
            check_int("accumulate_telemetry: responses input tokens", tel.input_tokens, 9);
        }
        {
            lemon::StreamingProxy::TelemetryData tel;
            lemon::StreamingProxy::accumulate_telemetry(nlohmann::json::parse(
                "{\"choices\": [], \"usage\": {\"prompt_tokens\": 7}}"), tel);
            auto usage = lemon::StreamingProxy::usage_payload(tel);
            check_int("usage_payload: reported input kept", usage.value("prompt_tokens", -1), 7);
            check_bool("usage_payload: unreported output left out", usage.contains("completion_tokens"), false);
        }
        {
            lemon::StreamingProxy::TelemetryData tel;
            lemon::StreamingProxy::accumulate_telemetry(nlohmann::json::parse(
                "{\"timings\": {\"prompt_n\": 5, \"predicted_n\": 0}}"), tel);
            auto usage = lemon::StreamingProxy::usage_payload(tel);
            check_int("usage_payload: reported zero output kept", usage.value("completion_tokens", -1), 0);
            check_bool("usage_payload: nothing reported is empty",
                       lemon::StreamingProxy::usage_payload(lemon::StreamingProxy::TelemetryData{}).empty(), true);
        }
        {
            lemon::StreamingProxy::TelemetryData tel;
            lemon::StreamingProxy::accumulate_telemetry(nlohmann::json::parse(
                "{\"choices\": [{\"delta\": {\"tool_calls\": [{\"index\": 0, \"function\": {\"arguments\": \"{\\\"q\\\"\"}}]}}]}"), tel);
            check_int("accumulate_telemetry: tool call chunks count as output", tel.output_chunks, 1);
        }
        {
            lemon::StreamingProxy::TelemetryData tel;
            lemon::StreamingProxy::accumulate_telemetry(nlohmann::json::parse(
                "{\"type\": \"response.output_item.added\", \"item\": {\"type\": \"function_call\"}}"), tel);
            lemon::StreamingProxy::accumulate_telemetry(nlohmann::json::parse(
                "{\"type\": \"response.function_call_arguments.delta\", \"delta\": \"{\\\"q\\\"\"}"), tel);
            lemon::StreamingProxy::accumulate_telemetry(nlohmann::json::parse(
                "{\"type\": \"response.function_call_arguments.delta\", \"delta\": \":1}\"}"), tel);
            check_int("accumulate_telemetry: responses function call argument deltas count as output",
                      tel.output_chunks, 2);
        }
        {
            lemon::StreamingProxy::TelemetryData tel;
            lemon::StreamingProxy::accumulate_telemetry(nlohmann::json::parse(
                R"({"type": "response.reasoning_text.delta", "delta": "thinking"})"), tel);
            lemon::StreamingProxy::accumulate_telemetry(nlohmann::json::parse(
                R"({"type": "response.reasoning_text.delta", "delta": ""})"), tel);
            lemon::StreamingProxy::accumulate_telemetry(nlohmann::json::parse(
                R"({"type": "response.reasoning_summary_text.delta", "delta": "plan"})"), tel);
            lemon::StreamingProxy::accumulate_telemetry(nlohmann::json::parse(
                R"({"type": "response.in_progress"})"), tel);
            check_int("accumulate_telemetry: non-empty responses reasoning deltas count as output",
                      tel.output_chunks, 2);
        }
        {
            lemon::StreamingProxy::TelemetryData tel;
            lemon::StreamingProxy::accumulate_telemetry(nlohmann::json::parse(
                R"({"type": "response.output_text.delta", "delta": {"text": " world"}})"), tel);
            lemon::StreamingProxy::accumulate_telemetry(nlohmann::json::parse(
                R"({"type": "response.output_text.delta", "delta": {"text": ""}})"), tel);
            lemon::StreamingProxy::accumulate_telemetry(nlohmann::json::parse(
                R"({"type": null, "delta": "x"})"), tel);
            check_int("accumulate_telemetry: object-form responses text deltas count as output",
                      tel.output_chunks, 1);
        }
        // A null or malformed count is skipped without hiding the counts next to it.
        {
            auto tel = lemon::StreamingProxy::extract_telemetry(nlohmann::json::parse(
                R"({"usage": {"prompt_tokens": null, "completion_tokens": 2}})"));
            check_bool("extract_telemetry: null input count not reported", tel.input_reported, false);
            check_bool("extract_telemetry: sibling output count reported", tel.output_reported, true);
            check_int("extract_telemetry: sibling output count kept", tel.output_tokens, 2);
            auto usage = lemon::StreamingProxy::usage_payload(tel);
            check_bool("usage_payload: null input count left out", usage.contains("prompt_tokens"), false);
        }
        {
            auto tel = lemon::StreamingProxy::extract_telemetry(nlohmann::json::parse(
                R"({"usage": {"prompt_tokens": "7", "input_tokens": 5, "output_tokens": 0}})"));
            check_int("extract_telemetry: falls back to a valid input_tokens", tel.input_tokens, 5);
            check_int("extract_telemetry: reported zero output kept", tel.output_tokens, 0);
            check_bool("extract_telemetry: reported zero output flagged", tel.output_reported, true);
        }
        {
            auto tel = lemon::StreamingProxy::extract_telemetry(nlohmann::json::parse(
                R"({"timings": {"prompt_n": null, "predicted_n": 4, "prompt_ms": null, "cache_n": 0}})"));
            check_bool("extract_telemetry: null prompt_n not reported", tel.input_reported, false);
            check_int("extract_telemetry: predicted_n kept beside a null prompt_n", tel.output_tokens, 4);
            check_int("extract_telemetry: reported zero cache kept", tel.cache_tokens, 0);
        }
        {
            auto tel = lemon::StreamingProxy::extract_telemetry(nlohmann::json::parse(
                R"({"timings": {"cache_n": 32}})"));
            auto usage = lemon::StreamingProxy::usage_payload(tel);
            check_int("usage_payload: cache count reported alone is kept", usage.value("cached_tokens", -1), 32);
            check_bool("usage_payload: cache alone adds no input count", usage.contains("prompt_tokens"), false);
        }
        // UsageChunkFilter: drops the usage-only chunk Lemonade asked for, relays everything else.
        {
            std::string relayed;
            bool done = false;
            httplib::DataSink out;
            out.write = [&relayed](const char* d, size_t n) { relayed.append(d, n); return true; };
            out.is_writable = []() { return true; };
            out.done = [&done]() { done = true; };
            lemon::UsageChunkFilter filter(out);
            const std::string content = "data: {\"choices\":[{\"delta\":{\"content\":\"Hi\"}}]}\n\n";
            const std::string usage = "data: {\"choices\":[],\"usage\":{\"prompt_tokens\":7,\"completion_tokens\":2}}\r\n\r\n";
            const std::string final_with_usage =
                "data: {\"choices\":[{\"delta\":{},\"finish_reason\":\"stop\"}],\"usage\":{\"completion_tokens\":2}}\n\n";
            const std::string stream = ": ping\n\n" + content + usage + final_with_usage + "data: [DONE]\n\n";
            // Split mid-line to cover chunk boundaries.
            filter.sink().write(stream.data(), 20);
            filter.sink().write(stream.data() + 20, stream.size() - 20);
            filter.sink().done();
            check_eq("UsageChunkFilter: only the usage-only chunk is removed", relayed,
                     ": ping\n\n" + content + final_with_usage + "data: [DONE]\n\n");
            check_bool("UsageChunkFilter: done is passed through", done, true);
        }
        {
            std::string relayed;
            httplib::DataSink out;
            out.write = [&](const char* data, size_t len) { relayed.append(data, len); return true; };
            out.done = []() {};
            lemon::UsageChunkFilter filter(out);
            const std::string stream =
                "data: {\"choices\":[{\"delta\":{\"content\":\"Hi\"}}]}\r\r"
                "data: {\"choices\":[],\"usage\":{\"prompt_tokens\":7}}\r\r"
                "data: [DONE]\r\r";
            for (char c : stream) filter.sink().write(&c, 1);
            filter.sink().done();
            check_eq("UsageChunkFilter: CR-only framing drops just the usage-only chunk", relayed,
                     "data: {\"choices\":[{\"delta\":{\"content\":\"Hi\"}}]}\n\ndata: [DONE]\n\n");
        }
        {
            using lemon::UsageChunkFilter;
            check_bool("UsageChunkFilter: usage without choices is usage-only",
                       UsageChunkFilter::is_usage_only_line(
                           "data: {\"object\":\"chat.completion.chunk\",\"usage\":{\"prompt_tokens\":36}}"),
                       true);
            check_bool("UsageChunkFilter: content chunk with usage null is kept",
                       UsageChunkFilter::is_usage_only_line(
                           "data: {\"choices\":[{\"index\":0,\"delta\":{\"content\":\"Hi\"}}],\"usage\":null}"),
                       false);
            check_bool("UsageChunkFilter: usage on a chunk with text is kept",
                       UsageChunkFilter::is_usage_only_line(
                           "data: {\"choices\":[{\"index\":0,\"text\":\" and\",\"finish_reason\":null}],"
                           "\"usage\":{\"completion_tokens\":6}}"),
                       false);
            check_bool("UsageChunkFilter: content chunk without usage is kept",
                       UsageChunkFilter::is_usage_only_line(
                           "data: {\"choices\":[{\"index\":0,\"delta\":{\"content\":\"Hi\"}}]}"),
                       false);
        }
        {
            auto tel = lemon::StreamingProxy::extract_telemetry(nlohmann::json::parse(
                "{\"usage\": {\"prompt_tokens\": 17, \"completion_tokens\": 1, "
                "\"prefill_duration_ttft\": 0.368, \"decoding_speed_tps\": 60.86}}"));
            check_bool("extract_telemetry: FLM non-streaming TTFT", std::abs(tel.time_to_first_token - 0.368) < 1e-9, true);
            check_bool("extract_telemetry: FLM non-streaming decode speed", std::abs(tel.tokens_per_second - 60.86) < 1e-9, true);
        }

        // 1b. Cached tokens from usage.prompt_tokens_details (OpenAI-wire)
        {
            std::string buffer = "data: {\"usage\": {\"prompt_tokens\": 10, \"completion_tokens\": 20, \"prompt_tokens_details\": {\"cached_tokens\": 8}}}\n";
            auto tel = lemon::StreamingProxy::parse_telemetry(buffer);
            check_int("parse_telemetry: usage cached_tokens", tel.cache_tokens, 8);
        }
        {
            std::string buffer = "data: {\"usage\": {\"prompt_tokens\": 10, \"prompt_tokens_details\": {\"cached_tokens\": 0}}}\n";
            auto tel = lemon::StreamingProxy::parse_telemetry(buffer);
            check_int("parse_telemetry: usage cached_tokens zero is reported, not -1", tel.cache_tokens, 0);
        }

        // 1c. Responses API usage shape: input_tokens_details.cached_tokens
        {
            std::string buffer = "data: {\"response\": {\"usage\": {\"input_tokens\": 30, \"output_tokens\": 40, \"input_tokens_details\": {\"cached_tokens\": 12}}}}\n";
            auto tel = lemon::StreamingProxy::parse_telemetry(buffer);
            check_int("parse_telemetry: responses input_tokens_details cached_tokens", tel.cache_tokens, 12);
            check_int("parse_telemetry: responses input_tokens alongside details", tel.input_tokens, 30);
        }
        {
            std::string buffer = "data: {\"usage\": {\"input_tokens\": 30, \"input_tokens_details\": {\"cached_tokens\": 7}, \"prompt_tokens_details\": {\"cached_tokens\": 9}}}\n";
            auto tel = lemon::StreamingProxy::parse_telemetry(buffer);
            check_int("parse_telemetry: prompt_tokens_details wins over input_tokens_details", tel.cache_tokens, 9);
        }

        // 2. Nested usage under response (OpenAI keys)
        {
            std::string buffer = "data: {\"response\": {\"usage\": {\"prompt_tokens\": 30, \"completion_tokens\": 40, \"prefill_duration_ttft\": 0.15, \"decoding_speed_tps\": 45.2}}}\n";
            auto tel = lemon::StreamingProxy::parse_telemetry(buffer);
            check_int("parse_telemetry: nested usage prompt_tokens", tel.input_tokens, 30);
            check_int("parse_telemetry: nested usage completion_tokens", tel.output_tokens, 40);
            check_double_val("parse_telemetry: nested usage prefill_duration_ttft", tel.time_to_first_token, 0.15);
            check_double_val("parse_telemetry: nested usage decoding_speed_tps", tel.tokens_per_second, 45.2);
        }

        // 2b. Nested usage under response (Responses API keys)
        {
            std::string buffer = "data: {\"response\": {\"usage\": {\"input_tokens\": 35, \"output_tokens\": 45, \"prefill_duration_ttft\": 0.18, \"decoding_speed_tps\": 50.0}}}\n";
            auto tel = lemon::StreamingProxy::parse_telemetry(buffer);
            check_int("parse_telemetry: nested usage input_tokens", tel.input_tokens, 35);
            check_int("parse_telemetry: nested usage output_tokens", tel.output_tokens, 45);
            check_double_val("parse_telemetry: nested usage input prefill_duration_ttft", tel.time_to_first_token, 0.18);
            check_double_val("parse_telemetry: nested usage input decoding_speed_tps", tel.tokens_per_second, 50.0);
        }

        // 3. Root level timings
        {
            std::string buffer = "data: {\"timings\": {\"prompt_n\": 50, \"predicted_n\": 60, \"prompt_ms\": 1500.0, \"predicted_per_second\": 25.5, \"cache_n\": 45}}\n";
            auto tel = lemon::StreamingProxy::parse_telemetry(buffer);
            check_int("parse_telemetry: root timings prompt_tokens", tel.input_tokens, 50);
            check_int("parse_telemetry: root timings completion_tokens", tel.output_tokens, 60);
            check_double_val("parse_telemetry: root timings prompt_ms", tel.time_to_first_token, 1.5);
            check_double_val("parse_telemetry: root timings predicted_per_second", tel.tokens_per_second, 25.5);
            check_int("parse_telemetry: root timings cache_n", tel.cache_tokens, 45);
        }

        // 4. Nested timings under response
        {
            std::string buffer = "data: {\"response\": {\"timings\": {\"prompt_n\": 70, \"predicted_n\": 80, \"prompt_ms\": 2000.0, \"predicted_per_second\": 30.0}}}\n";
            auto tel = lemon::StreamingProxy::parse_telemetry(buffer);
            check_int("parse_telemetry: nested timings prompt_tokens", tel.input_tokens, 70);
            check_int("parse_telemetry: nested timings completion_tokens", tel.output_tokens, 80);
            check_double_val("parse_telemetry: nested timings prompt_ms", tel.time_to_first_token, 2.0);
            check_double_val("parse_telemetry: nested timings predicted_per_second", tel.tokens_per_second, 30.0);
        }
    }

    // --- conversation_fingerprint tests ---
    std::printf("===========================================\n");
    {
        auto check_bool = [](const char* name, bool ok) {
            std::printf("[%s] %s\n", ok ? "PASS" : "FAIL", name);
            if (!ok) ++g_failures;
        };
        using lemon::utils::conversation_fingerprint;

        nlohmann::json turn1 = {{"messages", nlohmann::json::array({
            {{"role", "system"}, {"content", "You are helpful."}},
            {{"role", "user"}, {"content", "Refactor my parser"}}
        })}};
        nlohmann::json turn2 = {{"messages", nlohmann::json::array({
            {{"role", "system"}, {"content", "You are helpful."}},
            {{"role", "user"}, {"content", "Refactor my parser"}},
            {{"role", "assistant"}, {"content", "Done."}},
            {{"role", "user"}, {"content", "now add tests"}}
        })}};
        check_bool("conversation_fingerprint: stable across appended turns",
                   conversation_fingerprint(turn1) == conversation_fingerprint(turn2));

        nlohmann::json other = {{"messages", nlohmann::json::array({
            {{"role", "system"}, {"content", "You are helpful."}},
            {{"role", "user"}, {"content", "Write a poem"}}
        })}};
        check_bool("conversation_fingerprint: differs for different first user message",
                   conversation_fingerprint(turn1) != conversation_fingerprint(other));

        nlohmann::json no_system = {{"messages", nlohmann::json::array({
            {{"role", "user"}, {"content", "Refactor my parser"}}
        })}};
        check_bool("conversation_fingerprint: system prompt participates",
                   conversation_fingerprint(turn1) != conversation_fingerprint(no_system));

        nlohmann::json parts = {{"messages", nlohmann::json::array({
            {{"role", "system"}, {"content", "You are helpful."}},
            {{"role", "user"}, {"content", nlohmann::json::array({
                {{"type", "text"}, {"text", "Refactor my parser"}}
            })}}
        })}};
        check_bool("conversation_fingerprint: content-part form matches plain string form",
                   conversation_fingerprint(turn1) == conversation_fingerprint(parts));

        nlohmann::json prompt_a = {{"prompt", "complete this"}};
        nlohmann::json prompt_b = {{"prompt", "complete that"}};
        check_bool("conversation_fingerprint: legacy prompt form distinguishes inputs",
                   conversation_fingerprint(prompt_a) != conversation_fingerprint(prompt_b));
    }

    // --- accumulate_responses_delta tests ---
    std::printf("===========================================\n");
    {
        // a) Verify that chunk type "response.output_text.delta" with string delta contributes to accumulated_text.
        {
            std::string acc = "";
            nlohmann::json chunk = {
                {"type", "response.output_text.delta"},
                {"delta", "hello"}
            };
            lemon::StreamingProxy::accumulate_responses_delta(chunk, acc);
            check_eq("accumulate_responses_delta: type output_text.delta + string delta", acc, "hello");
        }

        // b) Verify that chunk type "response.output_text.delta" with object delta (text field) contributes to accumulated_text.
        {
            std::string acc = "";
            nlohmann::json chunk = {
                {"type", "response.output_text.delta"},
                {"delta", {{"text", " world"}}}
            };
            lemon::StreamingProxy::accumulate_responses_delta(chunk, acc);
            check_eq("accumulate_responses_delta: type output_text.delta + object delta", acc, " world");
        }

        // c) Verify that a non-text event (e.g., type == "response.audio.delta" or type == "response.tool.delta") does NOT contribute to accumulated_text.
        {
            std::string acc = "";
            nlohmann::json audio_chunk = {
                {"type", "response.audio.delta"},
                {"delta", "audio_data"}
            };
            lemon::StreamingProxy::accumulate_responses_delta(audio_chunk, acc);
            check_eq("accumulate_responses_delta: non-text type response.audio.delta (string)", acc, "");

            nlohmann::json tool_chunk = {
                {"type", "response.tool.delta"},
                {"delta", {{"text", "tool_data"}}}
            };
            lemon::StreamingProxy::accumulate_responses_delta(tool_chunk, acc);
            check_eq("accumulate_responses_delta: non-text type response.tool.delta (object)", acc, "");
        }

        // d) Verify that chunks without 'type' (fallback/OpenAI chat completion chunks) still contribute to accumulated_text.
        {
            std::string acc = "";
            nlohmann::json chunk_no_type_string = {
                {"delta", "fallback string"}
            };
            lemon::StreamingProxy::accumulate_responses_delta(chunk_no_type_string, acc);
            check_eq("accumulate_responses_delta: no type + string delta", acc, "fallback string");

            acc = "";
            nlohmann::json chunk_no_type_obj = {
                {"delta", {{"text", "fallback object"}}}
            };
            lemon::StreamingProxy::accumulate_responses_delta(chunk_no_type_obj, acc);
            check_eq("accumulate_responses_delta: no type + object delta", acc, "fallback object");

            acc = "";
            nlohmann::json chunk_openai = {
                {"choices", nlohmann::json::array({{{"delta", {{"content", "OpenAI content"}}}}})}
            };
            lemon::StreamingProxy::accumulate_responses_delta(chunk_openai, acc);
            check_eq("accumulate_responses_delta: no type + choices array delta", acc, "OpenAI content");
        }
    }

    // --- Client disconnect telemetry error handling tests ---
    std::printf("===========================================\n");
    {
#ifdef _WIN32
        _putenv("NO_PROXY=*");
        _putenv("no_proxy=*");
#else
        setenv("NO_PROXY", "*", 1);
        setenv("no_proxy", "*", 1);
#endif
        httplib::Server svr;
        svr.Post("/stream", [](const httplib::Request& req, httplib::Response& res) {
            res.set_chunked_content_provider(
                "text/event-stream",
                [](size_t offset, httplib::DataSink& sink) {
                    sink.write("data: hello\n\n", 13);
                    std::this_thread::sleep_for(std::chrono::milliseconds(50));
                    sink.write("data: [DONE]\n\n", 14);
                    sink.done();
                    return true;
                }
            );
        });

        int port = svr.bind_to_any_port("127.0.0.1");
        if (port < 0) {
            std::printf("[FAIL] Failed to bind httplib::Server to any port\n");
            ++g_failures;
        } else {
            std::thread server_thread([&svr]() {
                svr.listen_after_bind();
            });
            svr.wait_until_ready();

            httplib::DataSink sink;
            sink.write = [](const char* data, size_t len) {
                // Abort the stream by returning false
                return false;
            };
            sink.done = []() {};

            bool callback_called = false;
            std::string error_msg = "";

            std::string backend_url = "http://127.0.0.1:" + std::to_string(port) + "/stream";

            lemon::StreamingProxy::forward_sse_stream(
                backend_url,
                "{}",
                sink,
                [&callback_called, &error_msg](const lemon::StreamingProxy::TelemetryData& tel) {
                    callback_called = true;
                    error_msg = tel.error_message;
                },
                5 // 5 seconds timeout
            );

            svr.stop();
            if (server_thread.joinable()) {
                server_thread.join();
            }

            if (callback_called) {
                std::printf("[PASS] forward_sse_stream abort: callback was called\n");
            } else {
                std::printf("[FAIL] forward_sse_stream abort: callback was NOT called\n");
                ++g_failures;
            }

            check_eq("Client disconnected error message check", error_msg, "Client disconnected during stream");
        }
    }

    // TTFT stops at the first output text, not at a leading status event (Responses API).
    {
        httplib::Server svr;
        svr.Post("/stream", [](const httplib::Request&, httplib::Response& res) {
            // End the HTTP response with a zero-length chunk, independently of
            // connection keep-alive and the inference inactivity timeout.
            res.set_chunked_content_provider("text/event-stream", [](size_t, httplib::DataSink& sink) {
                const std::string created = "data: {\"type\":\"response.created\"}\n\n";
                const std::string delta = "data: {\"type\":\"response.output_text.delta\",\"delta\":\"Hi\"}\n\n";
                const std::string done = "data: [DONE]\n\n";
                sink.write(created.data(), created.size());
                std::this_thread::sleep_for(std::chrono::milliseconds(300));
                sink.write(delta.data(), delta.size());
                sink.write(done.data(), done.size());
                sink.done();
                return true;
            });
        });
        int port = svr.bind_to_any_port("127.0.0.1");
        std::thread server_thread([&svr]() { svr.listen_after_bind(); });
        svr.wait_until_ready();

        httplib::DataSink sink;
        sink.write = [](const char*, size_t) { return true; };
        sink.done = []() {};
        double ttft = -1;
        std::string error_msg;
        lemon::StreamingProxy::forward_sse_stream(
            "http://127.0.0.1:" + std::to_string(port) + "/stream", "{}", sink,
            [&ttft, &error_msg](const lemon::StreamingProxy::TelemetryData& tel) {
                ttft = tel.time_to_first_token;
                error_msg = tel.error_message;
            }, 5);
        svr.stop();
        server_thread.join();
        check_eq("forward_sse_stream: TTFT stream completes without error", error_msg, "");
        check_bool("forward_sse_stream: TTFT waits for first output text", ttft >= 0.25, true);
    }

    // --- InferenceSpan session ID resolution tests ---
    std::printf("===========================================\n");
    {
        nlohmann::json test_cfg_json = {
            {"config_version", 2},
            {"port", 13305},
            {"host", "localhost"},
            {"telemetry", {
                {"enabled", false},
                {"max_attribute_length", 20},
                {"otlp", {
                    {"semantics", {"openinference", "otel_genai"}}
                }}
            }}
        };
        lemon::RuntimeConfig test_cfg(test_cfg_json);
        lemon::RuntimeConfig::set_global(&test_cfg);

        auto get_span_attr = [](const nlohmann::json& span, const std::string& attr_key) -> std::string {
            if (span.contains("attributes") && span["attributes"].is_array()) {
                for (const auto& attr : span["attributes"]) {
                    if (attr.value("key", "") == attr_key) {
                        if (attr.contains("value") && attr["value"].contains("stringValue")) {
                            return attr["value"]["stringValue"].get<std::string>();
                        }
                    }
                }
            }
            return "";
        };

        nlohmann::json last_span;
        lemon::telemetry::register_span_listener([&last_span](const nlohmann::json& span) {
            last_span = span;
        });

        // 1. Body session_id present, header present -> body wins
        lemon::telemetry::g_incoming_client_id = "hdr_client";
        lemon::telemetry::g_incoming_session_id = "hdr_session_123";
        auto span1 = lemon::telemetry::TelemetryTracker::start_span("LLM", "chat.completions", "test-model", {{"session_id", "body_session_456"}});
        span1->end_with_success(nlohmann::json::object(), "response text");
        check_eq("InferenceSpan session: body wins over header (session.id)", get_span_attr(last_span, "session.id"), "body_session_456");
        check_eq("InferenceSpan session: body wins over header (gen_ai)", get_span_attr(last_span, "gen_ai.conversation.id"), "body_session_456");

        // 2. Body session_id explicitly empty, header present -> body wins (empty session.id, no header fallback)
        auto span1_empty = lemon::telemetry::TelemetryTracker::start_span("LLM", "chat.completions", "test-model", {{"session_id", ""}});
        span1_empty->end_with_success(nlohmann::json::object(), "response text");
        check_eq("InferenceSpan session: explicit empty body wins over header (session.id)", get_span_attr(last_span, "session.id"), "");
        check_eq("InferenceSpan session: explicit empty body wins over header (gen_ai)", get_span_attr(last_span, "gen_ai.conversation.id"), "");

        // 3. Body session_id absent, header present -> header used
        lemon::telemetry::g_incoming_client_id = "";
        lemon::telemetry::g_incoming_session_id = "hdr_session_789";
        auto span2 = lemon::telemetry::TelemetryTracker::start_span("LLM", "chat.completions", "test-model", nlohmann::json::object());
        span2->end_with_success(nlohmann::json::object(), "response text");
        check_eq("InferenceSpan session: header fallback (session.id)", get_span_attr(last_span, "session.id"), "hdr_session_789");
        check_eq("InferenceSpan session: header fallback (gen_ai)", get_span_attr(last_span, "gen_ai.conversation.id"), "hdr_session_789");

        // 4. Namespaced header session (<client>/<session>) with long client preserves session ID
        lemon::telemetry::g_incoming_client_id = "opencode-cli-desktop-extra-long";
        lemon::telemetry::g_incoming_session_id = "sess-xyz";
        auto span3 = lemon::telemetry::TelemetryTracker::start_span("LLM", "chat.completions", "test-model", nlohmann::json::object());
        span3->end_with_success(nlohmann::json::object(), "response text");
        check_eq("InferenceSpan session: namespaced preserves session ID (session.id)", get_span_attr(last_span, "session.id"), "opencode-cl/sess-xyz");
        check_eq("InferenceSpan session: namespaced preserves session ID (gen_ai)", get_span_attr(last_span, "gen_ai.conversation.id"), "opencode-cl/sess-xyz");

        // 5. Neither body nor header present -> omitted from attributes
        lemon::telemetry::g_incoming_client_id = "";
        lemon::telemetry::g_incoming_session_id = "";
        auto span4 = lemon::telemetry::TelemetryTracker::start_span("LLM", "chat.completions", "test-model", nlohmann::json::object());
        span4->end_with_success(nlohmann::json::object(), "response text");
        check_eq("InferenceSpan session: omitted when absent (session.id)", get_span_attr(last_span, "session.id"), "");
        check_eq("InferenceSpan session: omitted when absent (gen_ai)", get_span_attr(last_span, "gen_ai.conversation.id"), "");

        // 6. Tool calls output messages, max_attribute_length truncation with valid JSON, and fallback output.value
        std::vector<lemon::telemetry::ToolCall> sample_tool_calls = {
            {"call_abc123", "bash", "{\"command\": \"git branch --all -vv\"}"}
        };
        auto span5 = lemon::telemetry::TelemetryTracker::start_span("LLM", "chat.completions", "test-model", nlohmann::json::object());
        span5->end_with_success(nlohmann::json::object(), "", sample_tool_calls);
        check_eq("InferenceSpan tool calls: openinference role", get_span_attr(last_span, "llm.output_messages.0.message.role"), "assistant");
        check_eq("InferenceSpan tool calls: openinference tool id", get_span_attr(last_span, "llm.output_messages.0.message.tool_calls.0.tool_call.id"), "call_abc123");
        check_eq("InferenceSpan tool calls: openinference function name", get_span_attr(last_span, "llm.output_messages.0.message.tool_calls.0.tool_call.function.name"), "bash");
        std::string args_str = get_span_attr(last_span, "llm.output_messages.0.message.tool_calls.0.tool_call.function.arguments");
        nlohmann::json parsed_args = nlohmann::json::parse(args_str, nullptr, false);
        check_bool("InferenceSpan tool calls: function args is valid JSON", parsed_args.is_discarded(), false);
        check_bool("InferenceSpan tool calls: function args has _truncated flag", parsed_args.value("_truncated", false), true);
        check_eq("InferenceSpan tool calls: openinference fallback output.value truncated", get_span_attr(last_span, "output.value"), "[{\"fu... [TRUNCATED]");

        // 7. hide_thinking preserves stripped output in output_messages content
        nlohmann::json test_cfg_thinking_json = {
            {"config_version", 2},
            {"port", 13305},
            {"host", "localhost"},
            {"telemetry", {
                {"enabled", false},
                {"hide_outputs", false},
                {"hide_thinking", true},
                {"otlp", {
                    {"semantics", {"openinference", "otel_genai"}}
                }}
            }}
        };
        lemon::RuntimeConfig test_cfg_thinking(test_cfg_thinking_json);
        lemon::RuntimeConfig::set_global(&test_cfg_thinking);

        auto span6 = lemon::telemetry::TelemetryTracker::start_span("LLM", "chat.completions", "test-model", nlohmann::json::object());
        span6->end_with_success(nlohmann::json::object(), "<think>internal reasoning</think>visible reply");
        check_eq("InferenceSpan hide_thinking: openinference content stripped", get_span_attr(last_span, "llm.output_messages.0.message.content"), "visible reply");
        check_eq("InferenceSpan hide_thinking: gen_ai content stripped", get_span_attr(last_span, "gen_ai.output.messages.0.content"), "visible reply");

        // 8. hide_outputs suppresses tool-call attributes and redacts output content
        nlohmann::json test_cfg_hide_out_json = {
            {"config_version", 2},
            {"port", 13305},
            {"host", "localhost"},
            {"telemetry", {
                {"enabled", false},
                {"hide_outputs", true},
                {"otlp", {
                    {"semantics", {"openinference", "otel_genai"}}
                }}
            }}
        };
        lemon::RuntimeConfig test_cfg_hide_out(test_cfg_hide_out_json);
        lemon::RuntimeConfig::set_global(&test_cfg_hide_out);

        auto span7 = lemon::telemetry::TelemetryTracker::start_span("LLM", "chat.completions", "test-model", nlohmann::json::object());
        span7->end_with_success(nlohmann::json::object(), "sensitive text", sample_tool_calls);
        check_eq("InferenceSpan hide_outputs: output.value redacted", get_span_attr(last_span, "output.value"), "[REDACTED]");
        check_eq("InferenceSpan hide_outputs: openinference content redacted", get_span_attr(last_span, "llm.output_messages.0.message.content"), "[REDACTED]");
        check_eq("InferenceSpan hide_outputs: openinference tool id suppressed", get_span_attr(last_span, "llm.output_messages.0.message.tool_calls.0.tool_call.id"), "");
        check_eq("InferenceSpan hide_outputs: openinference function name suppressed", get_span_attr(last_span, "llm.output_messages.0.message.tool_calls.0.tool_call.function.name"), "");
        // 9. Unicode boundary and strict max_attribute_length bounds
        std::vector<lemon::telemetry::ToolCall> unicode_tool_calls = {
            {"call_uni", "search", "{\"query\": \"日本語テスト🚀 emoji and characters\"}"}
        };
        for (int bound : {0, 1, 2, 10, 18, 30, 50, 100}) {
            nlohmann::json test_cfg_bound_json = {
                {"config_version", 2},
                {"port", 13305},
                {"host", "localhost"},
                {"telemetry", {
                    {"enabled", false},
                    {"max_attribute_length", bound},
                    {"otlp", {
                        {"semantics", {"openinference"}}
                    }}
                }}
            };
            lemon::RuntimeConfig test_cfg_bound(test_cfg_bound_json);
            lemon::RuntimeConfig::set_global(&test_cfg_bound);

            auto span_bound = lemon::telemetry::TelemetryTracker::start_span("LLM", "chat.completions", "test-model", nlohmann::json::object());
            span_bound->end_with_success(nlohmann::json::object(), "", unicode_tool_calls);
            std::string bound_args = get_span_attr(last_span, "llm.output_messages.0.message.tool_calls.0.tool_call.function.arguments");
            check_bool("InferenceSpan unicode args length <= max_len", bound_args.size() <= static_cast<size_t>(bound), true);
            if (!bound_args.empty()) {
                nlohmann::json p = nlohmann::json::parse(bound_args, nullptr, false);
                check_bool("InferenceSpan unicode args valid JSON", p.is_discarded(), false);
            }
            lemon::RuntimeConfig::set_global(nullptr);
        }

        // Clean up
        lemon::telemetry::unregister_span_listener();
        lemon::RuntimeConfig::set_global(nullptr);
        lemon::telemetry::flush();
        lemon::telemetry::shutdown();

        // Rejected OTEL_EXPORTER_OTLP_HEADERS entries must not log credential text
        {
            const char* prev_env = std::getenv("OTEL_EXPORTER_OTLP_HEADERS");
            std::string saved_env = prev_env ? prev_env : "";
            bool had_prev_env = prev_env != nullptr;
            const std::string malformed_env =
                "=Bearer secret-empty-key,"
                "Authorization: Bearer secret-missing-eq,"
                "Authorization: Bearer secret-bad-key=val,"
                "Content-Type=application/json,"
                "X-Ok=good";
#ifdef _WIN32
            _putenv_s("OTEL_EXPORTER_OTLP_HEADERS", malformed_env.c_str());
#else
            setenv("OTEL_EXPORTER_OTLP_HEADERS", malformed_env.c_str(), 1);
#endif
            std::vector<std::string> warnings;
            AixLog::Log::init({std::make_shared<AixLog::SinkCallback>(
                AixLog::Severity::warning,
                [&warnings](const AixLog::Metadata&, const std::string& message) {
                    warnings.push_back(message);
                })});

            nlohmann::json env_cfg_json = {
                {"config_version", 2},
                {"port", 13305},
                {"host", "localhost"},
                {"telemetry", {
                    {"enabled", true},
                    {"otlp", {
                        {"endpoint", "http://127.0.0.1:1/v1/traces"},
                        {"protocol", "http/json"}
                    }}
                }}
            };
            lemon::RuntimeConfig env_cfg(env_cfg_json);
            lemon::RuntimeConfig::set_global(&env_cfg);
            auto env_span = lemon::telemetry::TelemetryTracker::start_span(
                "LLM", "chat.completions", "test-model", nlohmann::json::object());
            if (env_span) {
                env_span->end_with_success(nlohmann::json::object(), "ok", {});
            }
            lemon::RuntimeConfig::set_global(nullptr);
            AixLog::Log::init();
#ifdef _WIN32
            _putenv_s("OTEL_EXPORTER_OTLP_HEADERS", had_prev_env ? saved_env.c_str() : "");
#else
            if (had_prev_env) {
                setenv("OTEL_EXPORTER_OTLP_HEADERS", saved_env.c_str(), 1);
            } else {
                unsetenv("OTEL_EXPORTER_OTLP_HEADERS");
            }
#endif
            std::string all_warnings;
            for (const auto& w : warnings) {
                all_warnings += w;
                all_warnings += "\n";
            }
            check_bool("OTLP env warnings do not leak empty-key entry value",
                       all_warnings.find("secret-empty-key") == std::string::npos, true);
            check_bool("OTLP env warnings do not leak missing-'=' entry value",
                       all_warnings.find("secret-missing-eq") == std::string::npos, true);
            check_bool("OTLP env warnings do not leak invalid-key text",
                       all_warnings.find("secret-bad-key") == std::string::npos, true);
            check_bool("OTLP env warnings report entry 1, 2, 3 and Content-Type",
                       all_warnings.find("entry 1") != std::string::npos &&
                           all_warnings.find("entry 2") != std::string::npos &&
                           all_warnings.find("entry 3") != std::string::npos &&
                           all_warnings.find("Content-Type") != std::string::npos,
                       true);
        }
    }

    // --- Telemetry::to_json — timing field rendering ---
    // A non-positive timing value means the upstream omitted the timing
    // field; it is rendered as JSON null (same convention as cache_tokens).
    {
        lemon::Telemetry unmeasured;  // defaults: 0.0 / 0.0
        check_bool("to_json: unmeasured ttft renders null",
                   unmeasured.to_json()["time_to_first_token"].is_null(), true);
        check_bool("to_json: unmeasured tps renders null",
                   unmeasured.to_json()["tokens_per_second"].is_null(), true);

        lemon::Telemetry negative;
        negative.time_to_first_token = -1.0;
        negative.tokens_per_second = -2.0;
        check_bool("to_json: negative values render null",
                   negative.to_json()["time_to_first_token"].is_null()
                       && negative.to_json()["tokens_per_second"].is_null(), true);

        lemon::Telemetry measured;
        measured.time_to_first_token = 0.25;
        measured.tokens_per_second = 40.0;
        check_bool("to_json: measured values render numbers",
                   measured.to_json()["time_to_first_token"].is_number()
                       && std::abs(measured.to_json()["time_to_first_token"].get<double>() - 0.25) <= 1e-9
                       && measured.to_json()["tokens_per_second"].is_number()
                       && std::abs(measured.to_json()["tokens_per_second"].get<double>() - 40.0) <= 1e-9, true);

        // reset() returns the record to the fresh (unmeasured) state.
        measured.reset();
        check_bool("to_json: reset record renders null again",
                   measured.to_json()["time_to_first_token"].is_null()
                       && measured.to_json()["tokens_per_second"].is_null(), true);
    }

    test_backend_metric_sample_labels();
    test_backend_metric_prefix();

    std::printf("===========================================\n");
    if (g_failures > 0) {
        std::printf("Tests finished: %d FAILURE(S)\n", g_failures);
        return 1;
    } else {
        std::printf("All C++ telemetry helper tests PASSED.\n");
        return 0;
    }
}
