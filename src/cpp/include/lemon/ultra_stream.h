#pragma once

#include "lemon/ultra_thinking.h"
#include <httplib.h>
#include <ctime>

namespace lemon::ultra {

// Assemble a native backend SSE completion. Private invocations omit the
// emit callback: neither worker reasoning nor internal tool calls are sent to
// the outer client's stream. The transport is still streaming (silence rather
// than a total wall-time deadline). All state belongs to this invocation.
template <class Forward>
json collect_completion(json request, Forward&& forward,
                        const std::function<bool()>& writable = {},
                        const std::function<void(json)>& emit_delta = {},
                        const std::function<void()>& heartbeat = {}) {
    request["stream"] = true;
    request["stream_options"] = {{"include_usage", true}};
    json message = {{"role", "assistant"}, {"content", ""}};
    json usage = nullptr, timings = nullptr, response_metadata = json::object();
    std::map<int, json> calls;
    std::string finish, buffer, parse_error;
    bool done = false;
    std::int64_t output_chunks = 0, first_output_ms = -1, last_output_ms = -1;
    const auto started = std::chrono::steady_clock::now();
    auto process = [&](std::string line) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty() || line.front() == ':') return;
        if (line.rfind("data:", 0) != 0) return;
        auto data = line.substr(5);
        const auto first = data.find_first_not_of(" \t");
        if (first == std::string::npos) return;
        data.erase(0, first);
        if (data == "[DONE]") { done = true; return; }
        const auto chunk = json::parse(data);
        if (chunk.contains("error") && !chunk["error"].is_null()) {
            const auto& error = chunk["error"];
            throw std::runtime_error(error.is_object() ? error.value("message", "Ultra completion stream failed") : error.dump());
        }
        for (const char* key : {"id", "created", "system_fingerprint"}) {
            if (chunk.contains(key) && !chunk[key].is_null()) response_metadata[key] = chunk[key];
        }
        if (chunk.contains("usage") && chunk["usage"].is_object()) usage = chunk["usage"];
        if (chunk.contains("timings") && chunk["timings"].is_object()) timings = chunk["timings"];
        if (!chunk.contains("choices") || !chunk["choices"].is_array() || chunk["choices"].empty()) return;
        if (chunk["choices"].size() != 1) throw std::runtime_error("Ultra completion stream contains multiple choices");
        const auto& choice = chunk["choices"][0];
        if (choice.contains("finish_reason") && choice["finish_reason"].is_string()) finish = choice["finish_reason"].get<std::string>();
        const auto d = choice.value("delta", json::object());
        if (!d.is_object()) return;
        json visible = json::object();
        bool output = false;
        for (const char* key : {"content", "reasoning_content"}) {
            if (d.contains(key) && d[key].is_string() && !d[key].get_ref<const std::string&>().empty()) {
                const auto& text = d[key].get_ref<const std::string&>();
                auto& target = message[key];
                if (target.is_null()) target = "";
                target.get_ref<std::string&>().append(text);
                if (emit_delta) visible[key] = text;
                output = true;
            }
        }
        if (emit_delta && !visible.empty()) emit_delta(std::move(visible));
        if (d.contains("tool_calls") && d["tool_calls"].is_array()) {
            for (const auto& tc : d["tool_calls"]) {
                if (!tc.contains("index") || !tc["index"].is_number_integer() || tc["index"] < 0 || tc["index"] > std::numeric_limits<int>::max()) {
                    throw std::runtime_error("Malformed final tool call index");
                }
                const int index = tc["index"].get<int>();
                auto& call = calls[index];
                if (call.is_null()) call = {{"id", ""}, {"type", "function"}, {"function", {{"name", ""}, {"arguments", ""}}}};
                if (tc.contains("id") && tc["id"].is_string()) {
                    if (!call["id"].get_ref<const std::string&>().empty() && call["id"] != tc["id"]) throw std::runtime_error("Conflicting final tool call IDs");
                    call["id"] = tc["id"];
                }
                if (tc.contains("function") && tc["function"].is_object()) {
                    for (const char* field : {"name", "arguments"}) {
                        if (tc["function"].contains(field) && tc["function"][field].is_string()) {
                            auto& target = call["function"][field].get_ref<std::string&>();
                            const auto& fragment = tc["function"][field].get_ref<const std::string&>();
                            target += fragment;
                            if (!fragment.empty()) output = true;
                        }
                    }
                }
            }
        }
        if (output) {
            ++output_chunks;
            last_output_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - started).count();
            if (first_output_ms < 0) first_output_ms = last_output_ms;
        }
    };
    httplib::DataSink inner;
    inner.is_writable = [&] { return parse_error.empty() && (!writable || writable()); };
    inner.done = [] {};
    inner.write = [&](const char* data, std::size_t size) {
        if (!parse_error.empty()) return false;
        try {
            buffer.append(data, size);
            std::size_t newline;
            while ((newline = buffer.find('\n')) != std::string::npos) {
                auto line = buffer.substr(0, newline);
                buffer.erase(0, newline + 1);
                if (!line.empty() && line.front() == ':') {
                    if (heartbeat) heartbeat();
                } else process(std::move(line));
            }
            return true;
        } catch (const std::exception& e) { parse_error = e.what(); return false; }
    };
    forward(request.dump(), inner);
    if (!parse_error.empty()) throw std::runtime_error(parse_error);
    if (!buffer.empty()) process(buffer);
    if (!done || finish.empty()) throw std::runtime_error("Incomplete Ultra SSE transport");
    if (!calls.empty()) {
        message["tool_calls"] = json::array();
        std::set<std::string> ids;
        for (const auto& entry : calls) {
            const auto& call = entry.second;
            const auto id = call.value("id", "");
            const auto& fn = call.at("function");
            // Arguments may be invalid JSON. Run handles private tool errors
            // and validates final client calls; do not turn a recoverable model
            // mistake or a length-limited dispatch into a transport error.
            if (finish != "length" && (id.empty() || !ids.insert(id).second || fn.value("name", "").empty())) {
                throw std::runtime_error("Incomplete Ultra tool call");
            }
            message["tool_calls"].push_back(call);
        }
    }
    json response = {{"object", "chat.completion"}, {"model", request.value("model", "")},
        {"choices", json::array({{{"index", 0}, {"message", message}, {"finish_reason", finish}}})}};
    response.update(response_metadata);
    if (!usage.is_null()) response["usage"] = usage;
    if (!timings.is_null()) response["timings"] = timings;
    response["x_lemonade_private_stream"] = {{"output_chunks", output_chunks}};
    if (first_output_ms >= 0) {
        response["x_lemonade_private_stream"]["first_output_ms"] = first_output_ms;
        response["x_lemonade_private_stream"]["last_output_ms"] = last_output_ms;
    }
    return response;
}

// Only the request owner thread ever writes the outer SSE sink. Private
// completion calls run concurrently but communicate through futures.
class Stream {
public:
    Stream(httplib::DataSink& sink, std::string model, bool include_usage)
        : sink_(sink), model_(std::move(model)), include_usage_(include_usage),
          id_("chatcmpl-ultra-" + std::to_string(std::time(nullptr)) + "-" + std::to_string(++sequence_)),
          created_(std::time(nullptr)) {}

    bool writable() const { return !sink_.is_writable || sink_.is_writable(); }
    void write(const std::string& data) {
        if (!writable() || !sink_.write(data.data(), data.size())) throw std::runtime_error("Ultra client disconnected");
    }
    json envelope(json choices) const {
        return {{"id", id_}, {"object", "chat.completion.chunk"}, {"created", created_},
                {"model", model_}, {"choices", std::move(choices)}};
    }
    void send(const json& chunk) { write("data: " + chunk.dump() + "\n\n"); }
    void delta(json value, json finish = nullptr) {
        send(envelope(json::array({{{"index", 0}, {"delta", std::move(value)}, {"finish_reason", std::move(finish)}}})));
    }
    void progress(const json& event) {
        if (event.value("event", "") == "heartbeat") { write(": ultra\n\n"); return; }
        auto chunk = envelope(json::array());
        chunk["x_lemonade_ultra"] = event;
        send(chunk);
    }
    void start() { if (!started_) { started_ = true; delta({{"role", "assistant"}}); } }

    // Buffer final tool calls until Run validates their names and IDs, while
    // streaming final content and reasoning natively.
    template <class Forward>
    json native_final(json request, Forward&& forward) {
        start();
        native_ = true;
        auto response = collect_completion(std::move(request), std::forward<Forward>(forward),
            [&] { return writable(); }, [&](json value) { delta(std::move(value)); },
            [&] { write(": ultra\n\n"); });
        response["id"] = id_;
        response["model"] = model_;
        response["created"] = created_;
        return response;
    }

    void finish(const json& response) {
        const auto& choice = choice_of(response);
        const auto& message = choice["message"];
        start();
        if (!native_) {
            // Direct answers that bypass explicit finalization are already
            // complete. Replay only their validated content, not a tool round.
            for (const char* key : {"reasoning_content", "content"}) {
                if (!message.contains(key) || !message[key].is_string()) continue;
                const auto text = message[key].get<std::string>();
                for (std::size_t i = 0; i < text.size();) {
                    std::size_t n = std::min<std::size_t>(16000, text.size() - i);
                    while (i + n < text.size() && (static_cast<unsigned char>(text[i + n]) & 0xc0) == 0x80) --n;
                    delta({{key, text.substr(i, n)}});
                    i += n;
                }
            }
        }
        if (has_calls(message)) {
            auto calls = message["tool_calls"];
            for (std::size_t i = 0; i < calls.size(); ++i) calls[i]["index"] = i;
            delta({{"tool_calls", std::move(calls)}});
        }
        auto terminal = envelope(json::array({{{"index", 0}, {"delta", json::object()}, {"finish_reason", choice.at("finish_reason")}}}));
        terminal["x_lemonade_ultra"] = response.at("x_lemonade_ultra");
        if (native_ && response.contains("timings")) terminal["timings"] = response["timings"];
        send(terminal);
        if (include_usage_ && response.contains("usage")) {
            auto chunk = envelope(json::array());
            chunk["usage"] = response["usage"];
            // The GUI must distinguish aggregate consumption from final prompt occupancy.
            chunk["x_lemonade_ultra"] = response.at("x_lemonade_ultra");
            send(chunk);
        }
        write("data: [DONE]\n\n");
        sink_.done();
    }

private:
    httplib::DataSink& sink_;
    std::string model_;
    bool include_usage_, started_ = false, native_ = false;
    inline static std::atomic<std::uint64_t> sequence_{0};
    std::string id_;
    std::time_t created_;
};

} // namespace lemon::ultra
