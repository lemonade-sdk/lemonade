#include "lemon/anthropic_conversion.h"

#include <cstdio>
#include <string>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

using json = nlohmann::json;
using lemon::anthropic::OpenAiToAnthropicStreamAdapter;

struct RecordedEvent {
    std::string event;
    json data;
};

struct TestResult {
    int passed = 0;
    int failed = 0;

    void check(bool condition, const std::string& name) {
        printf("[%s] %s\n", condition ? "PASS" : "FAIL", name.c_str());
        if (condition) {
            ++passed;
        } else {
            ++failed;
        }
    }
};

static void test_comment_becomes_ping_event(TestResult& r) {
    std::vector<RecordedEvent> events;
    OpenAiToAnthropicStreamAdapter adapter("model", {}, "msg", [&events](const std::string& event, const json& data) {
        events.push_back({event, data});
        return true;
    });

    // The streaming proxy's prefill heartbeat is an SSE comment. Anthropic
    // clients watch for ping events, not comments (issue #4327).
    const std::string heartbeat = ": ping\n\n";
    const bool accepted = adapter.feed(heartbeat.data(), heartbeat.size());

    r.check(accepted && events.size() == 1 && events[0].event == "ping" &&
                events[0].data.value("type", "") == "ping",
            "SSE comment heartbeat is re-emitted as a ping event");
}

static void test_split_comment_frame(TestResult& r) {
    std::vector<RecordedEvent> events;
    OpenAiToAnthropicStreamAdapter adapter("model", {}, "msg", [&events](const std::string& event, const json& data) {
        events.push_back({event, data});
        return true;
    });

    r.check(adapter.feed(": pi", 4), "partial comment line is buffered");
    r.check(events.empty(), "no ping before the comment line completes");
    r.check(adapter.feed("ng\n\n", 4), "completed comment line is accepted");
    r.check(events.size() == 1 && events[0].event == "ping",
            "split comment frame yields exactly one ping event");
}

static void test_ping_does_not_disturb_stream(TestResult& r) {
    std::vector<RecordedEvent> events;
    OpenAiToAnthropicStreamAdapter adapter("model", {}, "msg", [&events](const std::string& event, const json& data) {
        events.push_back({event, data});
        return true;
    });

    const std::string heartbeat = ": ping\n\n";
    const std::string chunk =
        "data: {\"choices\":[{\"delta\":{\"content\":\"Hi\"},\"finish_reason\":\"stop\"}]}\n\n";

    adapter.feed(heartbeat.data(), heartbeat.size());
    adapter.feed(chunk.data(), chunk.size());
    adapter.feed(heartbeat.data(), heartbeat.size());
    adapter.finish([]() {});

    bool saw_message_start = false;
    bool saw_text_delta = false;
    int ping_count = 0;
    for (const auto& ev : events) {
        saw_message_start |= ev.event == "message_start";
        saw_text_delta |= ev.event == "content_block_delta" &&
                          ev.data.value("delta", json::object()).value("text", "") == "Hi";
        ping_count += ev.event == "ping";
    }

    r.check(ping_count == 2, "each heartbeat comment produces one ping");
    r.check(saw_message_start && saw_text_delta,
            "content stream is unaffected by interleaved pings");
    r.check(!events.empty() && events.back().event == "message_stop",
            "stream still ends with message_stop after pings");
}

static void test_write_failure_stops_on_ping(TestResult& r) {
    int writes = 0;
    OpenAiToAnthropicStreamAdapter adapter("model", {}, "msg", [&writes](const std::string&, const json&) {
        ++writes;
        return false; // client disconnected
    });

    const std::string heartbeat = ": ping\n\n";
    r.check(!adapter.feed(heartbeat.data(), heartbeat.size()),
            "failed write on a heartbeat stops the adapter");
    adapter.finish([]() {});
    r.check(writes == 1, "exactly one write was attempted after disconnect");
}

int main() {
    TestResult r;
    printf("=== Anthropic Stream Keepalive Unit Tests ===\n\n");

    test_comment_becomes_ping_event(r);
    test_split_comment_frame(r);
    test_ping_does_not_disturb_stream(r);
    test_write_failure_stops_on_ping(r);

    printf("\n%d/%d tests passed\n", r.passed, r.passed + r.failed);
    return r.failed == 0 ? 0 : 1;
}
