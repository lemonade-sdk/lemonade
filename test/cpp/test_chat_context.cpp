#include "lemon/chat_context.h"

#include <algorithm>
#include <cstdlib>
#include <iostream>
#include <string>
#include <vector>
#include <utility>

using lemon::chat_context::Response;
using lemon::chat_context::Stream;
using nlohmann::json;

namespace {
int failures = 0;
void check(bool ok, const char* message) {
    if (!ok) {
        std::cerr << "FAIL: " << message << '\n';
        ++failures;
    }
}

json choice(const std::string& id, const json& finish = nullptr) {
    return {{"id", id}, {"object", "chat.completion.chunk"},
            {"choices", json::array({{{"index", 0}, {"delta", json::object()}, {"finish_reason", finish}}})}};
}
json usage(const std::string& id, int total, int cached) {
    return {{"id", id}, {"object", "chat.completion.chunk"}, {"choices", json::array()},
            {"usage", {{"prompt_tokens", total}, {"completion_tokens", 5},
                       {"prompt_tokens_details", {{"cached_tokens", cached}}}}}};
}
json native(int slot, int prompt, int evaluated, int cached, int retained) {
    return {{"index", 0}, {"stop", true}, {"id_slot", slot}, {"tokens_evaluated", prompt},
            {"tokens_cached", retained}, {"timings", {{"prompt_n", evaluated}, {"cache_n", cached}}},
            {"prompt", "private debug text"}};
}
std::string frame(const json& payload, const std::string& newline = "\n") {
    return "data: " + payload.dump() + newline + newline;
}
std::vector<json> frames(const std::string& text) {
    std::vector<json> result;
    std::string data;
    bool has_data = false;
    std::size_t start = 0;
    while (start < text.size()) {
        const auto end = text.find_first_of("\r\n", start);
        if (end == std::string::npos) break;
        const auto line = text.substr(start, end - start);
        start = end + 1;
        if (text[end] == '\r' && start < text.size() && text[start] == '\n') ++start;

        if (line.empty()) {
            if (has_data && data != "[DONE]") {
                const auto parsed = json::parse(data, nullptr, false);
                check(!parsed.is_discarded(), "complete SSE data event contains valid JSON");
                if (!parsed.is_discarded()) result.push_back(parsed);
            }
            data.clear();
            has_data = false;
        } else if (line == "data" || line.rfind("data:", 0) == 0) {
            if (has_data) data += '\n';
            has_data = true;
            const auto offset = line.size() > 5 && line[5] == ' ' ? 6u : 5u;
            if (line.size() > offset) data += line.substr(offset);
        }
    }
    check(!has_data, "SSE data event has a blank-line terminator");
    return result;
}

struct Harness {
    json request;
    Response response;
    std::string output;
    Stream stream;
    Harness(const std::string& recipe, int capacity, json body = json::object())
        : request(std::move(body)), response(request, recipe, capacity, true),
          stream(response, [this](const char* data, std::size_t length) {
              output.append(data, length);
              return true;
          }) {}
    void send(const std::string& data, std::size_t split = 1) {
        for (std::size_t i = 0; i < data.size(); i += split) {
            check(stream.write(data.data() + i, std::min(split, data.size() - i)), "stream write");
        }
    }
};

void capacities() {
    check(lemon::chat_context::llama_capacity({{"default_generation_settings", {{"n_ctx", 131072}}}}) == 131072,
          "llama actual per-slot capacity");
    const json models = {{"data", json::array({{{"id", "other"}, {"context_length", 1}},
                                              {{"id", "a"}, {"context_length", 262144}, {"max_model_len", 65536}}})}};
    check(lemon::chat_context::model_capacity(models, "a", "context_length") == 262144 &&
          lemon::chat_context::model_capacity(models, "a", "max_model_len") == 65536 &&
          lemon::chat_context::model_capacity(models, "missing", "context_length") == 0,
          "capacity follows selected loaded model and exact reported field");
    check(lemon::chat_context::llama_capacity({{"default_generation_settings", {{"n_ctx", -1}}}}) == 0 &&
          lemon::chat_context::llama_capacity({{"default_generation_settings", {{"n_ctx", 1.5}}}}) == 0,
          "invalid capacity is omitted");
}

void nonstreaming() {
    json request = json::object();
    Response llama(request, "llamacpp", 131072, false);
    check(request["verbose"] == true && request["response_fields"].size() == 6,
          "request minimal llama debug fields");
    auto payload = choice("llama", "stop");
    payload["__verbose"] = native(2, 28341, 341, 28000, 28390);
    payload["usage"] = usage("llama", 28341, 28000)["usage"];
    const auto original_usage = payload["usage"];
    check(llama.observe(payload) && llama.attach(payload) && !payload.contains("__verbose"),
          "strip only internal debug data");
    const json expected = {{"slot_id", 2}, {"last_prompt_tokens", 28341}, {"evaluated_prompt_tokens", 341},
        {"cached_prompt_tokens", 28000}, {"uncached_prompt_tokens", 341}, {"capacity_tokens", 131072},
        {"retained_context_tokens", 28390}};
    check(payload["x_lemonade_context"] == expected && payload["usage"] == original_usage,
          "native slot result and usage remain distinct");

    json debug_request = {{"verbose", true}, {"response_fields", json::array({"prompt"})}};
    const auto original = debug_request;
    Response debug(debug_request, "llamacpp", 0, false);
    auto debug_payload = choice("debug", "stop");
    debug_payload["__verbose"] = {{"prompt", "explicitly requested"}};
    debug.observe(debug_payload);
    check(!debug.attach(debug_payload) && debug_request == original && debug_payload.contains("__verbose"),
          "explicit debug request is preserved");

    json other_request = json::object();
    Response other(other_request, "other", 0, false);
    auto other_payload = choice("other", "stop");
    other_payload["usage"] = {{"prompt_tokens", 100}, {"prompt_tokens_details", {{"cached_tokens", 90}}}};
    other_payload["timings"] = {{"prompt_n", 99}, {"cache_n", 0}};
    other.observe(other_payload);
    check(other.attach(other_payload) && other_payload["x_lemonade_context"] == json({
        {"last_prompt_tokens", 100}, {"cached_prompt_tokens", 90}, {"uncached_prompt_tokens", 10}}),
        "generic usage has no invented slot, timing or capacity");

    Response invalid(other_request, "other", 0, false);
    auto bad = choice("bad", "length");
    bad["usage"] = {{"prompt_tokens", "10"}, {"prompt_tokens_details", {{"cached_tokens", -3}}}};
    invalid.observe(bad);
    check(!invalid.attach(bad), "malformed usage is not reported");

    Response multi(other_request, "other", 100, false);
    auto multiple = choice("multi", "stop");
    multiple["choices"].push_back({{"index", 1}, {"finish_reason", "stop"}});
    multi.observe(multiple);
    check(!multi.attach(multiple), "multi-choice response is ambiguous");
}

void streaming() {
    Harness loom("loom", 262144);
    Harness gufo("gufo", 65536, {{"stream_options", {{"include_usage", true}}}});
    Harness llama("llamacpp", 131072);
    check(loom.request["stream_options"]["include_usage"] == true && loom.response.hides_usage() &&
          !gufo.response.hides_usage(), "force usage only internally when needed");
    auto delta = choice("llama");
    delta["choices"][0]["delta"] = {{"content", "last delta"}};
    delta["__verbose"] = native(0, 100, 1, 99, 104);
    llama.send(frame(delta, "\r\n"));
    check(llama.output.find("last delta") != std::string::npos &&
          llama.output.find("__verbose") == std::string::npos &&
          llama.output.find("x_lemonade_context") == std::string::npos,
          "native final-result delta relays content immediately without private envelope");
    llama.send(frame(choice("llama", "length"), "\r\n"));
    loom.send(frame(choice("loom", "stop"), "\r"));
    auto gufo_terminal = choice("gufo", "tool_calls");
    gufo_terminal["timings"] = {{"prompt_n", 3}, {"cache_n", 7}};
    gufo.send(frame(gufo_terminal), 11);
    check(loom.output.empty() && gufo.output.empty() && llama.output.find("length") == std::string::npos,
          "only final choice waits for subsequent usage");
    auto gufo_usage = usage("gufo", 10, 7);
    gufo_usage["usage"]["gufo"] = {{"prefill_tokens", 3}};
    gufo.send(frame(gufo_usage));
    loom.send(frame(usage("loom", 500, 400), "\r"), 17);
    llama.send(frame(usage("llama", 100, 99), "\r\n"));
    for (auto* h : {&loom, &gufo, &llama}) {
        h->send("data: [DONE]\n\n");
        check(h->stream.finish(), "stream finish");
    }
    const auto l = frames(loom.output);
    const auto g = frames(gufo.output);
    const auto a = frames(llama.output);
    check(l.size() == 1 && l[0].value("x_lemonade_context", json()) == json({
        {"last_prompt_tokens", 500}, {"cached_prompt_tokens", 400}, {"uncached_prompt_tokens", 100},
        {"capacity_tokens", 262144}}), "Loom late usage and no invented evaluation/slot");
    check(g.size() == 2 && g[0]["x_lemonade_context"]["evaluated_prompt_tokens"] == 3 &&
          g[0]["x_lemonade_context"]["last_prompt_tokens"] == 10 && g[1] == gufo_usage,
          "Gufo final choice and requested usage-only event unchanged");
    check(a.size() == 2 && a[1]["x_lemonade_context"]["slot_id"] == 0 &&
          a[1]["x_lemonade_context"]["retained_context_tokens"] == 104 &&
          a[1]["x_lemonade_context"]["last_prompt_tokens"] == 100,
          "independent streams retain own IDs, slot and counters");

    // When the native envelope is on the terminal itself, stripping and
    // later attaching must not corrupt the SSE framing or the JSON payload.
    Harness native_final("llamacpp", 2048);
    auto native_terminal = choice("native", "stop");
    native_terminal["__verbose"] = native(3, 100, 2, 98, 102);
    native_final.send(frame(native_terminal) + frame(usage("native", 100, 98)) + "data: [DONE]\n\n");
    native_final.stream.finish();
    const auto n = frames(native_final.output);
    check(n.size() == 1 && n[0]["x_lemonade_context"]["slot_id"] == 3 &&
          native_final.output.find("__verbose") == std::string::npos,
          "native terminal can be rewritten twice safely");
    check(n.size() == 1 && native_final.output == frame(n.front()) + "data: [DONE]\n\n",
          "rewritten native terminal preserves exact SSE framing");

    Harness gufo_timings("gufo", 4096);
    auto timing_terminal = choice("timing", "stop");
    timing_terminal["timings"] = {{"prompt_n", 2}, {"cache_n", 8}};
    gufo_timings.send(frame(timing_terminal) + "data: [DONE]\n\n");
    gufo_timings.stream.finish();
    const auto t = frames(gufo_timings.output);
    check(t.size() == 1 && t[0]["x_lemonade_context"]["last_prompt_tokens"] == 10 &&
          t[0]["x_lemonade_context"]["evaluated_prompt_tokens"] == 2,
          "Gufo timing fallback when usage is absent");
    check(t.size() == 1 && gufo_timings.output == frame(t.front()) + "data: [DONE]\n\n",
          "rewritten Gufo terminal preserves exact SSE framing");

    Harness multiline("other", 0);
    multiline.send("event: message\r\ndata: {\"id\":\"multi\",\r\ndata: \"choices\":[{\"index\":0,\"finish_reason\":\"stop\"}]}\r\n\r\n");
    multiline.send(frame(usage("multi", 10, 5)) + "data: [DONE]\n\n");
    multiline.stream.finish();
    const auto ml = frames(multiline.output);
    check(ml.size() == 2 && ml[0]["x_lemonade_context"]["last_prompt_tokens"] == 10 &&
          multiline.output.find("event: message\r\n") == 0,
          "valid multiline SSE JSON preserves the non-data event fields");

    Harness vllm("vllm", 8192);
    vllm.send(frame(choice("v", "stop")) + frame(usage("v", 20, 0)) + "data: [DONE]\n\n", 7);
    vllm.stream.finish();
    auto v = frames(vllm.output);
    check(v.size() == 2 && v[0]["x_lemonade_context"]["cached_prompt_tokens"] == 0 &&
          v[0]["x_lemonade_context"]["last_prompt_tokens"] == 20 &&
          !vllm.request.contains("stream_options"), "preserve vLLM's existing usage policy and real zero");

    Harness unknown("other", 0);
    const auto terminal = frame(choice("u", "stop"));
    unknown.send(terminal + "data: [DONE]\n\n");
    unknown.stream.finish();
    check(unknown.output == terminal + "data: [DONE]\n\n" && !unknown.request.contains("stream_options"),
          "unknown backend without telemetry remains byte-for-byte unchanged");

    Harness mismatched("loom", 1024);
    mismatched.send(frame(choice("right", "stop")) + frame(usage("wrong", 300, 200)) + "data: [DONE]\n\n");
    mismatched.stream.finish();
    auto m = frames(mismatched.output);
    check(m.size() == 1 && m[0]["x_lemonade_context"] == json({{"capacity_tokens", 1024}}),
          "unrelated usage cannot contaminate terminal choice");

    Harness error("loom", 1024);
    const auto err = frame({{"error", {{"message", "backend failed"}}}});
    error.send(frame(choice("e", "stop")) + err);
    error.stream.finish();
    check(error.output.find("x_lemonade_context") == std::string::npos &&
          error.output.find("[DONE]") == std::string::npos && error.output.find(err) != std::string::npos,
          "error passes through without synthetic successful completion");

    Harness multi("loom", 1024, {{"n", 2}});
    multi.send(terminal);
    multi.stream.finish();
    check(!multi.response.enabled() && multi.output == terminal && !multi.request.contains("stream_options"),
          "multi-choice request is not altered");

    Harness comments("loom", 1024);
    comments.send(frame(choice("c", "stop")));
    comments.send(": heartbeat\r\n\r\n");
    check(comments.output == ": heartbeat\r\n\r\n", "heartbeat flows while terminal is held");
    comments.send(frame(usage("c", 5, 0)) + "data: [DONE]\n\n");
    comments.stream.finish();

    Harness incomplete("other", 0);
    const auto cut = frame(choice("cut")) + "data: {\"id\":\"cut\"";
    incomplete.send(cut);
    incomplete.stream.finish();
    check(incomplete.output == cut, "unterminated SSE stays unterminated");
}

void stream_buffer_limits() {
    constexpr auto limit = Stream::kMaxBufferedSseBytes;
    const std::string block(64 * 1024, 'x');
    Harness line("loom", 1024);
    bool ok = true;
    for (std::size_t i = 0; i < limit; i += block.size()) {
        ok = ok && line.stream.write(block.data(), block.size());
    }
    check(ok && !line.stream.write("x", 1), "fragmented unfinished line exceeds limit");
    check(!line.stream.write("\n\n", 2) && !line.stream.finish() && line.output.empty(),
          "oversized line failure is sticky and emits no partial frame");

    Harness pending("loom", 1024);
    const std::string comment = ":" + std::string(block.size() - 2, 'x') + "\n";
    ok = true;
    for (std::size_t i = 0; i < limit; i += comment.size()) {
        ok = ok && pending.stream.write(comment.data(), comment.size());
    }
    check(ok && !pending.stream.write("\n", 1), "unfinished event exceeds limit");
    check(!pending.stream.finish() && pending.output.empty(),
          "oversized event is never forwarded");

    Harness bulk("other", 0);
    std::string complete;
    while (complete.size() <= limit) complete += comment + "\n";
    check(bulk.stream.write(complete.data(), complete.size()) && bulk.stream.finish() &&
          bulk.output == complete, "one large write of complete events is not capped as a whole");

    json request = json::object();
    Response response(request, "loom", 1024, true);
    Stream disconnected(response, [](const char*, std::size_t) { return false; });
    const auto terminal = frame(choice("disconnect", "stop"));
    const std::string done = "data: [DONE]\n\n";
    check(disconnected.write(terminal.data(), terminal.size()) &&
          !disconnected.write(done.data(), done.size()) && !disconnected.finish(),
          "failed write while releasing held final choice propagates to proxy");
}
} // namespace

int main() {
    capacities();
    nonstreaming();
    streaming();
    stream_buffer_limits();
    if (failures == 0) std::cout << "Chat context assertions passed\n";
    return failures == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
}
