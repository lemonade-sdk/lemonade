#include "lemon/anthropic_conversion.h"

#include <algorithm>
#include <cstdio>
#include <map>
#include <nlohmann/json.hpp>
#include <string>
#include <utility>
#include <vector>

using json = nlohmann::json;
using lemon::anthropic::OpenAiToAnthropicStreamAdapter;
using lemon::anthropic::extract_reasoning_block;
using lemon::anthropic::populate_anthropic_content_blocks;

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

static std::vector<RecordedEvent> run_stream(const std::vector<std::string>& chunks,
                                             const std::vector<std::string>& warnings = {}) {
    std::vector<RecordedEvent> events;
    OpenAiToAnthropicStreamAdapter adapter(
        "Qwen3-30B-A3B",
        warnings,
        "msg_fallback",
        [&events](const std::string& event, const json& data) {
            events.push_back({event, data});
            return true;
        });

    for (const auto& chunk : chunks) {
        if (!adapter.feed(chunk.data(), chunk.size())) {
            break;
        }
    }
    adapter.finish([]() {});
    return events;
}

static void test_reasoning_then_text_stream(TestResult& r) {
    const auto events = run_stream({
        "data: {\"id\":\"chatcmpl-1\",\"choices\":[{\"delta\":{\"reasoning_content\":\"Step 1. \"}}]}\n\n",
        "data: {\"choices\":[{\"delta\":{\"reasoning_content\":\"Step 2.\"}}]}\n\n",
        "data: {\"choices\":[{\"delta\":{\"content\":\"Answer.\"},\"finish_reason\":\"stop\"}],\"usage\":{\"prompt_tokens\":10,\"completion_tokens\":5}}\n\n",
        "data: [DONE]\n\n",
    });

    r.check(events.size() == 11, "reasoning+text emits 11 SSE events");
    if (events.size() != 11) {
        return;
    }
    r.check(events[0].event == "message_start", "event 0 is message_start");
    r.check(events[1].event == "content_block_start" &&
                events[1].data.value("index", -1) == 0 &&
                events[1].data["content_block"].value("type", "") == "thinking" &&
                events[1].data["content_block"].value("signature", "<missing>") == "",
            "thinking block opens at index 0 with an empty signature");
    r.check(events[2].event == "content_block_delta" &&
                events[2].data.value("index", -1) == 0 &&
                events[2].data["delta"].value("type", "") == "thinking_delta" &&
                events[2].data["delta"].value("thinking", "") == "Step 1. ",
            "first thinking_delta carries reasoning_content");
    r.check(events[3].data["delta"].value("thinking", "") == "Step 2.",
            "second thinking_delta carries continuation");
    r.check(events[4].event == "content_block_delta" &&
                events[4].data.value("index", -1) == 0 &&
                events[4].data["delta"].value("type", "") == "signature_delta",
            "signature_delta emitted before stopping thinking block");
    r.check(events[5].event == "content_block_stop" &&
                events[5].data.value("index", -1) == 0,
            "thinking block stops at index 0");
    r.check(events[6].event == "content_block_start" &&
                events[6].data.value("index", -1) == 1 &&
                events[6].data["content_block"].value("type", "") == "text",
            "text block opens at sequential index 1");
    r.check(events[7].event == "content_block_delta" &&
                events[7].data.value("index", -1) == 1 &&
                events[7].data["delta"].value("text", "") == "Answer.",
            "text_delta carries content at index 1");
    r.check(events[8].event == "content_block_stop" &&
                events[8].data.value("index", -1) == 1,
            "text block stops at index 1");
    r.check(events[9].event == "message_delta" &&
                events[9].data["delta"].value("stop_reason", "") == "end_turn" &&
                events[9].data["usage"].value("input_tokens", 0) == 10 &&
                events[9].data["usage"].value("output_tokens", 0) == 5,
            "message_delta has end_turn and usage");
    r.check(events[10].event == "message_stop", "event 10 is message_stop");
}

static void test_reasoning_then_tool_calls_only(TestResult& r) {
    const auto events = run_stream({
        "data: {\"id\":\"chatcmpl-2\",\"choices\":[{\"delta\":{\"reasoning_content\":\"Need tool.\"}}]}\n\n",
        "data: {\"choices\":[{\"delta\":{\"tool_calls\":[{\"index\":0,\"id\":\"call_1\",\"function\":{\"name\":\"read_file\",\"arguments\":\"{\\\"path\\\":\\\"a.py\\\"}\"}}]}}]}\n\n",
        "data: {\"choices\":[{\"delta\":{},\"finish_reason\":\"tool_calls\"}]}\n\n",
    });

    r.check(events.size() == 10, "reasoning+tool_use emits 10 SSE events");
    if (events.size() != 10) {
        return;
    }
    r.check(events[1].data["content_block"].value("type", "") == "thinking" &&
                events[1].data.value("index", -1) == 0,
            "thinking opens at index 0 before tool_use");
    r.check(events[3].data["delta"].value("type", "") == "signature_delta" &&
                events[4].event == "content_block_stop" &&
                events[4].data.value("index", -1) == 0,
            "thinking closes cleanly before tool_use starts");
    r.check(events[5].event == "content_block_start" &&
                events[5].data.value("index", -1) == 1 &&
                events[5].data["content_block"].value("type", "") == "tool_use" &&
                events[5].data["content_block"].value("name", "") == "read_file",
            "tool_use opens at sequential index 1 with no dummy text block");
    r.check(events[6].event == "content_block_delta" &&
                events[6].data.value("index", -1) == 1 &&
                events[6].data["delta"].value("type", "") == "input_json_delta",
            "input_json_delta targets index 1");
    r.check(events[8].event == "message_delta" &&
                events[8].data["delta"].value("stop_reason", "") == "tool_use",
            "stop_reason maps to tool_use");
}

static void test_whitespace_only_reasoning_is_suppressed(TestResult& r) {
    const auto events = run_stream({
        "data: {\"id\":\"chatcmpl-3\",\"choices\":[{\"delta\":{\"reasoning_content\":\"\\n\\n\"}}]}\n\n",
        "data: {\"choices\":[{\"delta\":{\"content\":\"Paris\"},\"finish_reason\":\"stop\"}]}\n\n",
    });

    bool saw_thinking = false;
    int text_index = -1;
    for (const auto& ev : events) {
        if (ev.event == "content_block_start" &&
            ev.data["content_block"].value("type", "") == "thinking") {
            saw_thinking = true;
        }
        if (ev.event == "content_block_start" &&
            ev.data["content_block"].value("type", "") == "text") {
            text_index = ev.data.value("index", -1);
        }
    }
    r.check(!saw_thinking, "whitespace-only /no_think reasoning does not open thinking block");
    r.check(text_index == 0, "text block remains at index 0 when whitespace reasoning suppressed");
}

static void test_classic_text_and_tool_indices(TestResult& r) {
    const auto events = run_stream({
        "data: {\"id\":\"chatcmpl-4\",\"choices\":[{\"delta\":{\"content\":\"Checking\"}}]}\n\n",
        "data: {\"choices\":[{\"delta\":{\"tool_calls\":[{\"index\":0,\"id\":\"call_2\",\"function\":{\"name\":\"ls\",\"arguments\":\"{}\"}}]},\"finish_reason\":\"tool_calls\"}]}\n\n",
    });

    int text_index = -1;
    int tool_index = -1;
    for (const auto& ev : events) {
        if (ev.event == "content_block_start") {
            if (ev.data["content_block"].value("type", "") == "text") {
                text_index = ev.data.value("index", -1);
            } else if (ev.data["content_block"].value("type", "") == "tool_use") {
                tool_index = ev.data.value("index", -1);
            }
        }
    }
    r.check(text_index == 0 && tool_index == 1,
            "classic text+tool_use keeps indices 0 and 1");
}

static void test_tool_calls_only_no_reasoning(TestResult& r) {
    const auto events = run_stream({
        "data: {\"id\":\"chatcmpl-6\",\"choices\":[{\"delta\":{\"tool_calls\":[{\"index\":0,\"id\":\"call_3\",\"function\":{\"name\":\"get_weather\",\"arguments\":\"{\\\"city\\\":\\\"Paris\\\"}\"}}]}}]}\n\n",
        "data: {\"choices\":[{\"delta\":{},\"finish_reason\":\"tool_calls\"}]}\n\n",
    });

    int tool_start_index = -1;
    int json_delta_index = -1;
    int tool_stop_index = -1;
    bool saw_text = false;
    std::string stop_reason;
    for (const auto& ev : events) {
        if (ev.event == "content_block_start") {
            const std::string type = ev.data["content_block"].value("type", "");
            if (type == "tool_use") {
                tool_start_index = ev.data.value("index", -1);
            } else if (type == "text") {
                saw_text = true;
            }
        } else if (ev.event == "content_block_delta") {
            const std::string type = ev.data["delta"].value("type", "");
            if (type == "input_json_delta") {
                json_delta_index = ev.data.value("index", -1);
            } else if (type == "text_delta") {
                saw_text = true;
            }
        } else if (ev.event == "content_block_stop") {
            tool_stop_index = ev.data.value("index", -1);
        } else if (ev.event == "message_delta") {
            stop_reason = ev.data["delta"].value("stop_reason", "");
        }
    }
    r.check(tool_start_index == 0, "tool-only stream opens tool_use at index 0");
    r.check(json_delta_index == 0, "tool-only input_json_delta targets index 0");
    r.check(tool_stop_index == 0, "tool-only content_block_stop is at index 0");
    r.check(!saw_text, "tool-only stream emits no text block");
    r.check(stop_reason == "tool_use", "tool-only stop_reason maps to tool_use");
}

static void test_error_chunk_aborts_closing_frames(TestResult& r) {
    const auto events = run_stream({
        "data: {\"id\":\"chatcmpl-5\",\"choices\":[{\"delta\":{\"reasoning_content\":\"Hmm\"}}]}\n\n",
        "data: {\"error\":{\"message\":\"context overflow\",\"status_code\":400}}\n\n",
    });

    r.check(!events.empty() && events.back().event == "error" &&
                events.back().data["error"].value("type", "") == "invalid_request_error",
            "mid-stream error terminates with Anthropic error and no message_stop");
}

static void test_non_streaming_reasoning_helpers(TestResult& r) {
    r.check(extract_reasoning_block(json{{"reasoning_content", "\n\n"}}).is_null(),
            "whitespace-only reasoning_content yields null block");

    json tool_only = json::array({
        {{"type", "tool_use"}, {"id", "call_1"}, {"name", "ping"}, {"input", json::object()}},
    });
    populate_anthropic_content_blocks(
        json{{"reasoning_content", "Plan call"}}, "", tool_only);
    r.check(tool_only.size() == 2 &&
                tool_only[0].value("type", "") == "thinking" &&
                tool_only[0].value("thinking", "") == "Plan call" &&
                tool_only[1].value("type", "") == "tool_use",
            "non-streaming prepends thinking block before tool_use without dummy text");

    json empty_blocks = json::array();
    populate_anthropic_content_blocks(
        json{{"reasoning_content", "Thought"}}, "Final", empty_blocks);
    r.check(empty_blocks.size() == 2 &&
                empty_blocks[0].value("type", "") == "thinking" &&
                empty_blocks[1].value("type", "") == "text" &&
                empty_blocks[1].value("text", "") == "Final",
            "non-streaming emits thinking followed by text");
}

static std::string sse_frame(const char* body) {
    return std::string("data: ") + body + "\n\n";
}

static void check_content_lifecycle(TestResult& r, const std::vector<RecordedEvent>& events) {
    int next_index = 0;
    int open_index = -1;
    bool valid = true;
    for (const auto& ev : events) {
        const int idx = ev.data.value("index", -1);
        if (ev.event == "content_block_start") {
            valid &= open_index == -1 && idx == next_index;
            open_index = next_index++;
        } else if (ev.event == "content_block_delta" || ev.event == "content_block_stop") {
            valid &= open_index >= 0 && idx == open_index;
            if (ev.event == "content_block_stop") {
                open_index = -1;
            }
        } else if (ev.event == "message_delta" || ev.event == "message_stop") {
            valid &= open_index == -1;
        }
    }
    r.check(valid && next_index > 0 && open_index == -1,
            "content blocks are contiguous and never overlap or receive deltas after closing");
    r.check(!events.empty() && events.back().event == "message_stop", "stream ends with message_stop");
}

static void test_empty_tool_calls_preserve_reasoning(TestResult& r) {
    const auto events = run_stream({
        sse_frame(R"({"choices":[{"delta":{"reasoning_content":"first "}}]})"),
        sse_frame(R"({"choices":[{"delta":{"tool_calls":[]}}]})"),
        sse_frame(R"({"choices":[{"delta":{"tool_calls":[null,{"index":-1}]}}]})"),
        sse_frame(R"({"choices":[{"delta":{"reasoning_content":"second"}}]})"),
        sse_frame(R"({"choices":[{"delta":{"content":"answer"},"finish_reason":"stop"}]})"),
    });
    check_content_lifecycle(r, events);
    std::string reasoning;
    int thinking_blocks = 0;
    for (const auto& ev : events) {
        if (ev.event == "content_block_start" && ev.data["content_block"].value("type", "") == "thinking") {
            ++thinking_blocks;
        }
        if (ev.event == "content_block_delta" && ev.data["delta"].value("type", "") == "thinking_delta") {
            reasoning += ev.data["delta"].value("thinking", "");
        }
    }
    r.check(thinking_blocks == 1 && reasoning == "first second", "empty and ignored tool deltas preserve thinking");
}

static void test_text_reopens_and_fragmented_tools(TestResult& r) {
    const auto events = run_stream({
        sse_frame(R"({"choices":[{"delta":{"content":"before"}}]})"),
        sse_frame(R"({"choices":[{"delta":{"tool_calls":[]}}]})"),
        sse_frame(R"({"choices":[{"delta":{"content":" more"}}]})"),
        sse_frame(R"({"choices":[{"delta":{"tool_calls":[{"index":3,"id":"a","function":{"name":"one","arguments":"{\"a\":"}},{"index":1,"id":"b","function":{"name":"two","arguments":"{\"b\":"}}]}}]})"),
        sse_frame(R"({"choices":[{"delta":{"content":"after"}}]})"),
        sse_frame(R"({"choices":[{"delta":{"tool_calls":[{"index":1,"function":{"arguments":"2}"}},{"index":3,"function":{"arguments":"1}"}}]}}]})"),
        sse_frame(R"({"choices":[{"delta":{"content":"again"}}]})"),
        sse_frame(R"({"choices":[{"delta":{"reasoning_content":"late"}}]})"),
        sse_frame(R"({"choices":[{"delta":{"content":"final"},"finish_reason":"tool_calls"}]})"),
    });
    check_content_lifecycle(r, events);
    std::map<int, std::string> text;
    std::map<int, std::string> arguments;
    std::map<int, std::string> tool_names;
    std::map<int, std::string> reasoning;
    for (const auto& ev : events) {
        const int idx = ev.data.value("index", -1);
        if (ev.event == "content_block_start" && ev.data["content_block"].value("type", "") == "tool_use") {
            tool_names[idx] = ev.data["content_block"].value("name", "");
        } else if (ev.event == "content_block_delta") {
            const auto& delta = ev.data["delta"];
            if (delta.value("type", "") == "text_delta") {
                text[idx] += delta.value("text", "");
            } else if (delta.value("type", "") == "input_json_delta") {
                arguments[idx] += delta.value("partial_json", "");
            } else if (delta.value("type", "") == "thinking_delta") {
                reasoning[idx] += delta.value("thinking", "");
            }
        }
    }
    r.check(text == std::map<int, std::string>{{0, "before more"}, {3, "after"}, {4, "again"}, {6, "final"}},
            "text remains open on empty tools and reopens after genuine tool deltas");
    r.check(tool_names == std::map<int, std::string>{{1, "one"}, {2, "two"}} &&
                arguments == std::map<int, std::string>{{1, "{\"a\":1}"}, {2, "{\"b\":2}"}},
            "interleaved tool argument fragments remain attached to their own blocks");
    r.check(reasoning == std::map<int, std::string>{{5, "late"}},
            "reasoning after tool calls is preserved in content order");
}

static void test_reasoning_reopens(TestResult& r) {
    const auto events = run_stream({
        sse_frame(R"({"choices":[{"delta":{"reasoning_content":"  "}}]})"),
        sse_frame(R"({"choices":[{"delta":{"content":"preface"}}]})"),
        sse_frame(R"({"choices":[{"delta":{"reasoning_content":"first"}}]})"),
        sse_frame(R"({"choices":[{"delta":{"content":"middle"}}]})"),
        sse_frame(R"({"choices":[{"delta":{"reasoning_content":" \n"}}]})"),
        sse_frame(R"({"choices":[{"delta":{"reasoning_content":"second"}}]})"),
        sse_frame(R"({"choices":[{"delta":{"content":"answer"},"finish_reason":"stop"}]})"),
    });
    check_content_lifecycle(r, events);
    std::map<int, std::string> reasoning;
    int signatures = 0;
    for (const auto& ev : events) {
        if (ev.event == "content_block_delta") {
            const auto& delta = ev.data["delta"];
            if (delta.value("type", "") == "thinking_delta") {
                reasoning[ev.data.value("index", -1)] += delta.value("thinking", "");
            } else if (delta.value("type", "") == "signature_delta") {
                ++signatures;
            }
        }
    }
    r.check(reasoning == std::map<int, std::string>{{1, "first"}, {3, " \nsecond"}} && signatures == 2,
            "thinking reopens, retains its own leading whitespace and closes with a signature");
}

static void test_reasoning_after_tool_call(TestResult& r) {
    const auto events = run_stream({
        sse_frame(R"({"choices":[{"delta":{"reasoning_content":"plan "}}]})"),
        sse_frame(R"({"choices":[{"delta":{"tool_calls":[{"index":0,"id":"call_late","function":{"name":"ping","arguments":"{}"}}]}}]})"),
        sse_frame(R"({"choices":[{"delta":{"reasoning_content":"LATE"}}]})"),
        sse_frame(R"({"choices":[{"delta":{"content":"done"},"finish_reason":"tool_calls"}]})"),
    });
    check_content_lifecycle(r, events);
    std::vector<std::string> block_types;
    std::map<int, std::string> reasoning;
    std::string text;
    for (const auto& ev : events) {
        if (ev.event == "content_block_start") {
            block_types.push_back(ev.data["content_block"].value("type", ""));
        } else if (ev.event == "content_block_delta") {
            const auto& delta = ev.data["delta"];
            if (delta.value("type", "") == "thinking_delta") {
                reasoning[ev.data.value("index", -1)] += delta.value("thinking", "");
            } else if (delta.value("type", "") == "text_delta") {
                text += delta.value("text", "");
            }
        }
    }
    r.check(block_types == std::vector<std::string>{"thinking", "tool_use", "thinking", "text"} &&
                reasoning == std::map<int, std::string>{{0, "plan "}, {2, "LATE"}} && text == "done",
            "reasoning after a tool call reopens an ordered thinking block without losing text");
}

static void test_deferred_tools_abort(TestResult& r) {
    std::vector<RecordedEvent> events;
    OpenAiToAnthropicStreamAdapter adapter("model", {}, "msg", [&events](const std::string& event, const json& data) {
        events.push_back({event, data});
        return true;
    });
    const auto tools = sse_frame(R"({"choices":[{"delta":{"tool_calls":[{"index":0,"id":"a","function":{"name":"one","arguments":"{}"}},{"index":1,"id":"b","function":{"name":"two","arguments":"{}"}}]}}]})");
    const bool accepted = adapter.feed(tools.data(), tools.size());
    r.check(accepted && std::any_of(events.begin(), events.end(), [](const RecordedEvent& ev) {
                    return ev.event == "content_block_delta" && ev.data.value("index", -1) == 0;
                }) && std::none_of(events.begin(), events.end(), [](const RecordedEvent& ev) {
                    return ev.data.value("index", -1) == 1;
                }),
            "first tool streams immediately; second tool waits for the first to close");
    const auto error = sse_frame(R"({"error":{"message":"backend failed","status_code":500}})");
    const bool continued = adapter.feed(error.data(), error.size());
    adapter.finish([]() {});
    r.check(!continued && !events.empty() && events.back().event == "error" &&
                std::none_of(events.begin(), events.end(), [](const RecordedEvent& ev) {
                    return ev.data.value("index", -1) == 1 || ev.event == "message_stop";
                }),
            "backend error discards deferred blocks without a successful message_stop");

    events.clear();
    OpenAiToAnthropicStreamAdapter disconnected("model", {}, "msg", [&events](const std::string& event, const json& data) {
        events.push_back({event, data});
        return !(event == "content_block_start" && data.value("index", -1) == 1);
    });
    const bool streamed = disconnected.feed(tools.data(), tools.size());
    int completed = 0;
    disconnected.finish([&completed]() { ++completed; });
    r.check(streamed && completed == 1 && !events.empty() &&
                events.back().event == "content_block_start" && events.back().data.value("index", -1) == 1,
            "client disconnect during deferred output stops all further writes");
}

static void test_split_frame_and_null_error(TestResult& r) {
    const auto frame = sse_frame(R"({"id":"split","error":null,"choices":[{"delta":{"reasoning_content":"reason"}}]})");
    const auto last = sse_frame(R"({"choices":[{"delta":{"content":"answer"},"finish_reason":"stop"}]})");
    const auto whole = run_stream({frame, last});
    const auto split = run_stream({frame.substr(0, 3), frame.substr(3, 30), frame.substr(33), last});
    bool equal = whole.size() == split.size();
    for (size_t i = 0; equal && i < whole.size(); ++i) {
        equal = whole[i].event == split[i].event && whole[i].data == split[i].data;
    }
    r.check(equal, "split SSE frame yields identical events");
    check_content_lifecycle(r, split);
    bool saw_reasoning = false;
    bool saw_error = false;
    for (const auto& ev : split) {
        saw_error |= ev.event == "error";
        saw_reasoning |= ev.event == "content_block_delta" &&
                         ev.data["delta"].value("thinking", "") == "reason";
    }
    r.check(saw_reasoning && !saw_error, "null error does not terminate a successful thinking stream");
}

int main() {
    TestResult r;
    printf("=== Anthropic Thinking Stream Unit Tests ===\n\n");

    test_reasoning_then_text_stream(r);
    test_reasoning_then_tool_calls_only(r);
    test_whitespace_only_reasoning_is_suppressed(r);
    test_classic_text_and_tool_indices(r);
    test_tool_calls_only_no_reasoning(r);
    test_empty_tool_calls_preserve_reasoning(r);
    test_text_reopens_and_fragmented_tools(r);
    test_reasoning_reopens(r);
    test_reasoning_after_tool_call(r);
    test_deferred_tools_abort(r);
    test_split_frame_and_null_error(r);
    test_error_chunk_aborts_closing_frames(r);
    test_non_streaming_reasoning_helpers(r);

    printf("\n%d/%d tests passed\n", r.passed, r.passed + r.failed);
    return r.failed == 0 ? 0 : 1;
}
