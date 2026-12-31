#include "lemon/streaming_proxy.h"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <iostream>
#include <sstream>
#include <stdexcept>
#include <string_view>

#include <curl/curl.h>
#include <lemon/utils/aixlog.hpp>

namespace lemon {

nlohmann::ordered_json StreamingProxy::error_event_schema() {
    return nlohmann::ordered_json::parse(R"({
        "type": "object",
        "title": "Error event",
        "description": "Sent in place of the rest of the stream when the backend fails after the stream has started. No `[DONE]` follows it.",
        "x-no-example": "Only a backend that fails mid-stream sends it.",
        "required": ["error"],
        "properties": {
            "error": {
                "type": ["object", "string"],
                "description": "The backend's error, as an object or, when the backend sent one, a string.",
                "properties": {
                    "message": {"type": "string", "description": "What failed."},
                    "type": {"type": "string", "description": "The error's type, such as `backend_error`."},
                    "status_code": {"type": "integer", "description": "The status the backend answered with, or `502` when it closed the stream without a response."}
                }
            }
        }
    })");
}

namespace {

// Backends sometimes send null or malformed fields; a bad one is skipped so it does not hide its siblings.
bool read_count(const nlohmann::json& obj, const char* key, int& out) {
    auto it = obj.find(key);
    if (it == obj.end() || !it->is_number()) return false;
    out = it->get<int>();
    return true;
}

bool read_number(const nlohmann::json& obj, const char* key, double& out) {
    auto it = obj.find(key);
    if (it == obj.end() || !it->is_number()) return false;
    out = it->get<double>();
    return true;
}

bool has_output_text(const nlohmann::json& chunk) {
    if (chunk.contains("choices") && chunk["choices"].is_array() && !chunk["choices"].empty()) {
        const auto& choice = chunk["choices"][0];
        if (!choice.is_object()) return false;
        const auto& delta = choice.contains("delta") && choice["delta"].is_object() ? choice["delta"] : choice;
        for (const char* key : {"content", "reasoning_content", "text"}) {
            if (delta.contains(key) && delta[key].is_string() && !delta[key].get_ref<const std::string&>().empty()) {
                return true;
            }
        }
        return delta.contains("tool_calls") && delta["tool_calls"].is_array() && !delta["tool_calls"].empty();
    }
    if (!chunk.contains("type") || !chunk["type"].is_string()) return false;
    const auto& type = chunk["type"].get_ref<const std::string&>();
    if (type == "response.function_call_arguments.delta") return true;
    if (type != "response.output_text.delta" && type != "response.reasoning_text.delta" &&
        type != "response.reasoning_summary_text.delta") {
        return false;
    }
    if (!chunk.contains("delta")) return false;
    const auto& delta = chunk["delta"];
    const nlohmann::json* text = delta.is_object() && delta.contains("text") ? &delta["text"] : &delta;
    return text->is_string() && !text->get_ref<const std::string&>().empty();
}

void extract_telemetry_from_chunk(const nlohmann::json& chunk, StreamingProxy::TelemetryData& telemetry) {
    if (has_output_text(chunk)) {
        ++telemetry.output_chunks;
    }

    nlohmann::json usage;
    if (chunk.contains("usage")) {
        usage = chunk["usage"];
    } else if (chunk.contains("response") && chunk["response"].is_object() && chunk["response"].contains("usage")) {
        usage = chunk["response"]["usage"];
    }

    if (usage.is_object()) {
        if (read_count(usage, "prompt_tokens", telemetry.input_tokens) ||
            read_count(usage, "input_tokens", telemetry.input_tokens)) {
            telemetry.prompt_tokens = telemetry.input_tokens;
            telemetry.input_reported = true;
            telemetry.tokens_reported = true;
        }
        if (read_count(usage, "completion_tokens", telemetry.output_tokens) ||
            read_count(usage, "output_tokens", telemetry.output_tokens)) {
            telemetry.output_reported = true;
            telemetry.tokens_reported = true;
        }
        read_number(usage, "prefill_duration_ttft", telemetry.time_to_first_token);
        read_number(usage, "decoding_speed_tps", telemetry.tokens_per_second);
        for (const char* details : {"prompt_tokens_details", "input_tokens_details"}) {
            if (usage.contains(details) && usage[details].is_object() &&
                read_count(usage[details], "cached_tokens", telemetry.cache_tokens)) {
                break;
            }
        }
    }

    nlohmann::json timings;
    if (chunk.contains("timings")) {
        timings = chunk["timings"];
    } else if (chunk.contains("response") && chunk["response"].is_object() && chunk["response"].contains("timings")) {
        timings = chunk["response"]["timings"];
    }

    if (timings.is_object()) {
        if (read_count(timings, "prompt_n", telemetry.input_tokens)) {
            telemetry.input_reported = true;
            telemetry.tokens_reported = true;
        }
        if (read_count(timings, "predicted_n", telemetry.output_tokens)) {
            telemetry.output_reported = true;
            telemetry.tokens_reported = true;
        }
        double prompt_ms = 0.0;
        if (read_number(timings, "prompt_ms", prompt_ms)) {
            telemetry.time_to_first_token = prompt_ms / 1000.0;
        }
        read_number(timings, "predicted_per_second", telemetry.tokens_per_second);
        read_count(timings, "cache_n", telemetry.cache_tokens);
    }
}

struct Field {
    std::string_view name;
    std::string_view value;
};

// Everything before the first colon names the field and the rest is its value,
// minus the optional single space that may follow the colon. A line with no
// colon is a field name carrying an empty value.
Field parse_field(std::string_view line) {
    const auto colon = line.find(':');
    if (colon == std::string_view::npos) {
        return {line, {}};
    }
    std::string_view value = line.substr(colon + 1);
    if (!value.empty() && value.front() == ' ') {
        value.remove_prefix(1);
    }
    return {line.substr(0, colon), value};
}

std::string lower_copy(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return s;
}

bool is_gpu_hang_or_compute_error(const std::string& message) {
    const std::string lowered = lower_copy(message);
    return lowered.find("compute error") != std::string::npos ||
           lowered.find("gpu hang") != std::string::npos;
}

} // namespace


void StreamingProxy::forward_sse_stream(
    const std::string& backend_url,
    const std::string& request_body,
    httplib::DataSink& sink,
    std::function<void(const TelemetryData&)> on_complete,
    long timeout_seconds,
    std::function<void()> on_chunk,
    long heartbeat_interval_ms,
    const lemon::utils::CancelToken& cancel) {

    TelemetryData telemetry;
    try {
        auto req_json = json::parse(request_body);
        if (req_json.contains("model") && req_json["model"].is_string()) {
            telemetry.model_name = req_json["model"].get<std::string>();
        }
    } catch (...) {}
    std::string line_buffer;
    bool stream_error = false;
    bool has_done_marker = false;
    double time_to_first_token = 0.0;
    const auto start_time = std::chrono::steady_clock::now();
    auto last_activity_time = start_time;

    int backend_status = 200;
    std::string error_body;
    static constexpr size_t max_error_body = kMaxErrorBodyBytes;

    // Chunk boundaries are arbitrary, so whether the stream carried any event
    // at all is decided per reassembled line rather than per received chunk. An
    // event only counts once its blank-line terminator arrives: a data field cut
    // off before that is discarded by the client, so it delivered nothing.
    bool has_data_event = false;
    bool has_pending_data_field = false;
    bool pending_done_marker = false;
    bool forwarded_error_event = false;

    auto process_line = [&telemetry, &has_data_event, &has_pending_data_field, &time_to_first_token,
                         &start_time, &forwarded_error_event, &has_done_marker,
                         &pending_done_marker](const std::string& line) {
        if (line.empty()) {
            has_data_event = has_data_event || has_pending_data_field;
            has_done_marker = has_done_marker || pending_done_marker;
            has_pending_data_field = false;
            pending_done_marker = false;
            return;
        }

        if (line.front() == ':') {
            // SSE comment, such as the heartbeat.
            return;
        }

        const Field field = parse_field(line);
        if (field.name == "data") {
            // DONE must be an entire SSE event, not a transport substring.
            pending_done_marker = !has_pending_data_field && field.value == "[DONE]";
            has_pending_data_field = true;
        } else if (field.name == "ChatCompletionChunk") {
            // Not SSE, so there is no blank-line terminator to wait for.
            has_data_event = true;
        } else {
            return;
        }

        if (!field.value.empty() && field.value != "[DONE]") {
            try {
                auto chunk = json::parse(field.value.begin(), field.value.end());
                const int chunks_before = telemetry.output_chunks;
                extract_telemetry_from_chunk(chunk, telemetry);
                // Status events such as Responses-API "response.created" arrive before any token.
                if (chunks_before == 0 && telemetry.output_chunks > 0) {
                    time_to_first_token = std::chrono::duration<double>(
                        std::chrono::steady_clock::now() - start_time).count();
                }
                if (chunk.is_object() && chunk.contains("error") && !chunk["error"].is_null()) {
                    forwarded_error_event = true;
                }
            } catch (...) {}
        }
    };

    const std::function<bool()> should_cancel = (cancel.flag || cancel.should_cancel)
        ? std::function<bool()>([&cancel]() { return cancel.cancelled(); })
        : std::function<bool()>{};

    utils::HttpResponse result = utils::HttpClient::post_stream(
        backend_url,
        request_body,
        [&sink, &line_buffer, &last_activity_time, &on_chunk, &process_line,
         &backend_status, &error_body](const char* data, size_t length) {
            last_activity_time = std::chrono::steady_clock::now();

            if (backend_status != 200) {
                if (error_body.size() < max_error_body) {
                    error_body.append(data, std::min(length, max_error_body - error_body.size()));
                }
                return true;
            }

            if (on_chunk) {
                on_chunk();
            }

            line_buffer.append(data, length);
            process_sse_lines(line_buffer, process_line);

            if (!sink.write(data, length)) {
                return false;
            }

            return true;
        },
        {},
        timeout_seconds,
        [&backend_status](int status) { backend_status = status; },
        utils::HttpSecurityPolicy::TrustedLoopback,
        [&sink, &last_activity_time, &backend_status, &should_cancel, heartbeat_interval_ms]() {
            if (should_cancel && should_cancel()) {
                return true;
            }
            if (sink.is_writable && !sink.is_writable()) {
                return true;
            }

            if (heartbeat_interval_ms > 0 && backend_status == 200) {
                const auto now = std::chrono::steady_clock::now();
                const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                    now - last_activity_time).count();
                if (elapsed >= heartbeat_interval_ms) {
                    static constexpr const char* heartbeat = ": ping\n\n";
                    if (!sink.write(heartbeat, std::strlen(heartbeat))) {
                        return true;
                    }
                    last_activity_time = now;
                }
            }

            return false;
        }
    );

    // A CR held back as a possible split CRLF terminates its line once no more
    // bytes can arrive, so the last event of a CR-terminated stream still counts.
    process_sse_lines(line_buffer, process_line, true);

    const bool transport_interrupted =
        result.curl_code == CURLE_PARTIAL_FILE || result.curl_code == CURLE_RECV_ERROR;
    const bool request_cancelled = cancel.cancelled() && !transport_interrupted;
    const bool client_disconnected = !request_cancelled &&
        (result.curl_code == CURLE_WRITE_ERROR ||
         result.curl_code == CURLE_ABORTED_BY_CALLBACK);

    if (result.curl_code != CURLE_OK) {
        if (request_cancelled) {
            stream_error = true;
            LOG(INFO, "StreamingProxy") << "SSE stream cancelled" << std::endl;
            telemetry.error_message = "Request cancelled during stream";
            telemetry.client_disconnected = true;
        } else if (client_disconnected && forwarded_error_event) {
            // Gateways that translate the stream stop it themselves once they have
            // relayed the backend's error, so the client did not go away.
            stream_error = true;
            LOG(ERROR, "StreamingProxy") << "Backend reported an error during SSE stream" << std::endl;
            telemetry.error_message = "Backend reported an error during stream";
        } else if (client_disconnected) {
            stream_error = true;
            LOG(WARNING, "StreamingProxy") << "Client disconnected during SSE stream (CURL error: " << result.curl_error << ")" << std::endl;
            telemetry.error_message = "Client disconnected during stream";
            telemetry.client_disconnected = true;
        } else if (transport_interrupted) {
            if (!has_done_marker) {
                // This is the important crash path: HTTP headers may have been sent and
                // some bytes may even have reached the client, but the SSE protocol never
                // completed. Do not synthesize [DONE], because that hides backend crashes
                // from the router and leaves stale loaded-model state behind.
                throw std::runtime_error(
                    "backend connection failed during SSE stream before DONE: CURL error: " +
                    result.curl_error);
            }
        } else {
            stream_error = true;
            LOG(ERROR, "StreamingProxy") << "SSE stream failed: CURL error: " << result.curl_error << std::endl;
            telemetry.error_message = "SSE stream failed: CURL error: " + result.curl_error;
        }
    }

    if (!request_cancelled && !client_disconnected &&
        (result.status_code != 200 || backend_status != 200)) {
        const int status = backend_status != 200 ? backend_status : result.status_code;
        LOG(ERROR, "StreamingProxy") << "Backend returned error: " << status
                                     << (error_body.empty() ? "" : ": " + error_body) << std::endl;
        telemetry.error_message = "Backend returned error status code: " + std::to_string(status);

        if (is_gpu_hang_or_compute_error(error_body)) {
            throw std::runtime_error("backend compute error / GPU hang during streaming: " + error_body);
        }

        stream_error = true;

        // The response is already committed as 200 text/event-stream, so an
        // unframed error body is dropped by every spec-compliant client parser.
        // No [DONE] follows, matching OpenAI's behavior for in-stream errors.
        json payload;
        try {
            payload = json::parse(error_body);
        } catch (...) {
            payload = nullptr;
        }
        if (!payload.is_object() || !payload.contains("error")) {
            std::string message = error_body.empty()
                ? "backend returned HTTP " + std::to_string(status)
                : error_body;
            payload = json{{"error", {{"message", message},
                                      {"type", "backend_error"},
                                      {"status_code", status}}}};
        } else if (payload["error"].is_object() && !payload["error"].contains("status_code")) {
            // A backend's own error object carries no transport status, so
            // adapters downstream would have to guess one.
            payload["error"]["status_code"] = status;
        }
        const std::string event = "data: " + payload.dump() + "\n\n";
        sink.write(event.data(), event.size());
    }

    // A backend that closed a 200 event-stream without ever emitting a data
    // event produced no response at all. Synthesizing [DONE] below would report
    // that failure to the client as an empty but successful completion.
    if (!stream_error && !has_data_event) {
        static constexpr const char* empty_stream_message =
            "Backend closed the stream without producing a response";
        LOG(ERROR, "StreamingProxy") << empty_stream_message << std::endl;
        telemetry.error_message = empty_stream_message;
        stream_error = true;

        const json payload{{"error", {{"message", empty_stream_message},
                                      {"type", "backend_error"},
                                      {"status_code", 502}}}};
        const std::string event = "data: " + payload.dump() + "\n\n";
        sink.write(event.data(), event.size());
    }

    if (!stream_error) {
        // Ensure [DONE] marker is sent only for clean transports. If the transport
        // was interrupted before [DONE], the block above throws and recovery is
        // handled by WrappedServer/Router instead of pretending success.
        if (!has_done_marker) {
            LOG(WARNING, "StreamingProxy") << "WARNING: Backend did not send [DONE] marker, adding it" << std::endl;
            const char* done_marker = "data: [DONE]\n\n";
            if (!sink.write(done_marker, strlen(done_marker))) {
                // The downstream may still be holding the final choice until
                // this marker arrives. Do not record that failed write as success.
                telemetry.error_message = "Client disconnected during stream";
                telemetry.client_disconnected = true;
                sink.done();
                if (on_complete) on_complete(telemetry);
                return;
            }
        }

        sink.done();

        LOG(INFO, "Server") << "Streaming completed - 200 OK" << std::endl;

        if (!line_buffer.empty()) {
            // Whatever is left is an unterminated final line: the end-of-stream
            // pass above already consumed every CR and LF.
            process_line(line_buffer);
        }

        if (telemetry.time_to_first_token <= 0.0) {
            telemetry.time_to_first_token = time_to_first_token;
        }
        if (telemetry.tokens_per_second <= 0.0 && telemetry.output_tokens > 0) {
            double total_duration = std::chrono::duration<double>(
                std::chrono::steady_clock::now() - start_time).count();
            double decode_duration = total_duration - telemetry.time_to_first_token;
            if (decode_duration > 0.0) {
                telemetry.tokens_per_second = telemetry.output_tokens / decode_duration;
            }
        }
        telemetry.print();

        if (on_complete) {
            on_complete(telemetry);
        }
    } else {
        sink.done();
        if (on_complete) {
            on_complete(telemetry);
        }
    }
}

void StreamingProxy::forward_byte_stream(
    const std::string& backend_url,
    const std::string& request_body,
    httplib::DataSink& sink,
    long timeout_seconds,
    std::function<void()> on_chunk,
    const lemon::utils::CancelToken& cancel,
    const std::map<std::string, std::string>& headers) {

    bool stream_error = false;

    // On a non-200 the backend body is an error description, not payload bytes:
    // divert it here instead of the client sink, so it can be reshaped into a
    // JSON error below rather than served as successful media.
    int backend_status = 200;
    std::string error_body;
    static constexpr size_t max_error_body = kMaxErrorBodyBytes;

    const std::function<bool()> should_cancel = (cancel.flag || cancel.should_cancel)
        ? std::function<bool()>([&cancel]() { return cancel.cancelled(); })
        : std::function<bool()>{};

    utils::HttpResponse result = utils::HttpClient::post_stream(
        backend_url,
        request_body,
        [&sink, &on_chunk, &backend_status, &error_body](const char* data, size_t length) {
            if (backend_status != 200) {
                if (error_body.size() < max_error_body) {
                    error_body.append(data, std::min(length, max_error_body - error_body.size()));
                }
                return true;
            }

            if (on_chunk) {
                on_chunk();
            }

            if (!sink.write(data, length)) {
                return false;
            }

            return true;
        },
        headers,
        timeout_seconds,
        [&backend_status](int status) { backend_status = status; },
        utils::HttpSecurityPolicy::TrustedLoopback,
        [&sink, &should_cancel]() {
            return (should_cancel && should_cancel()) ||
                   (sink.is_writable && !sink.is_writable());
        }
    );

    const bool transport_interrupted =
        result.curl_code == CURLE_PARTIAL_FILE || result.curl_code == CURLE_RECV_ERROR;

    if (result.curl_code != CURLE_OK) {
        stream_error = true;
        if (cancel.cancelled() && !transport_interrupted) {
            LOG(INFO, "StreamingProxy") << "Byte stream cancelled" << std::endl;
        } else if (result.curl_code == CURLE_WRITE_ERROR) {
            LOG(WARNING, "StreamingProxy") << "Client disconnected during byte stream (CURL error: " << result.curl_error << ")" << std::endl;
        } else if (transport_interrupted) {
            // Keep byte streams consistent with SSE: an interrupted transport is a
            // backend failure, not a clean stream completion. The caller will mark
            // the backend unavailable and reload after the current response unwinds.
            throw std::runtime_error(
                "backend connection failed during byte stream: CURL error: " +
                result.curl_error);
        } else {
            LOG(ERROR, "StreamingProxy") << "Byte stream failed: CURL error: " << result.curl_error << std::endl;
        }
    }

    if (!cancel.cancelled() && (result.status_code != 200 || backend_status != 200)) {
        const int status = backend_status != 200 ? backend_status : result.status_code;
        LOG(ERROR, "StreamingProxy") << "Backend returned error " << status
                                     << (error_body.empty() ? "" : ": " + error_body) << std::endl;

        if (is_gpu_hang_or_compute_error(error_body)) {
            throw std::runtime_error("backend compute error / GPU hang during byte stream: " + error_body);
        }

        stream_error = true;

        json payload;
        try {
            payload = json::parse(error_body);
        } catch (...) {
            payload = nullptr;
        }
        if (!payload.is_object() || !payload.contains("error")) {
            std::string message = error_body.empty()
                ? "backend returned HTTP " + std::to_string(status)
                : error_body;
            payload = json{{"error", {{"message", message},
                                      {"type", "backend_error"},
                                      {"status_code", status}}}};
        } else if (payload["error"].is_object() && !payload["error"].contains("status_code")) {
            payload["error"]["status_code"] = status;
        }
        const std::string out = payload.dump();
        sink.write(out.data(), out.size());
    }

    if (!stream_error) {
        LOG(INFO, "Server") << "Streaming completed - 200 OK" << std::endl;
    }
    sink.done();
}

void StreamingProxy::accumulate_telemetry(const nlohmann::json& chunk, TelemetryData& telemetry) {
    extract_telemetry_from_chunk(chunk, telemetry);
}

nlohmann::json StreamingProxy::usage_payload(const TelemetryData& telemetry) {
    nlohmann::json usage = nlohmann::json::object();
    if (telemetry.input_reported) {
        usage["prompt_tokens"] = telemetry.input_tokens;
        // llama.cpp timings count only newly processed prompt tokens; usage.prompt_tokens includes the cache.
        usage["prompt_tokens_total"] = telemetry.prompt_tokens >= 0
            ? telemetry.prompt_tokens
            : telemetry.input_tokens + std::max(telemetry.cache_tokens, 0);
    }
    if (telemetry.output_reported) {
        usage["completion_tokens"] = telemetry.output_tokens;
    }
    if (telemetry.cache_tokens >= 0) {
        usage["cached_tokens"] = telemetry.cache_tokens;
    }
    return usage;
}

StreamingProxy::TelemetryData StreamingProxy::extract_telemetry(const nlohmann::json& payload) {
    TelemetryData telemetry;
    extract_telemetry_from_chunk(payload, telemetry);
    return telemetry;
}

StreamingProxy::TelemetryData StreamingProxy::parse_telemetry(const std::string& buffer) {
    TelemetryData telemetry;

    std::istringstream stream(buffer);
    std::string line;
    json last_chunk_with_usage;

    while (std::getline(stream, line)) {
        const Field field = parse_field(line);
        if (field.name != "data" && field.name != "ChatCompletionChunk") {
            continue;
        }

        if (!field.value.empty() && field.value != "[DONE]") {
            try {
                auto chunk = json::parse(field.value.begin(), field.value.end());
                bool has_usage = chunk.contains("usage") || chunk.contains("timings");
                if (!has_usage && chunk.contains("response") && chunk["response"].is_object()) {
                    has_usage = chunk["response"].contains("usage") || chunk["response"].contains("timings");
                }
                if (has_usage) {
                    last_chunk_with_usage = chunk;
                }
            } catch (...) {}
        }
    }

    if (!last_chunk_with_usage.empty()) {
        try {
            extract_telemetry_from_chunk(last_chunk_with_usage, telemetry);
        } catch (const std::exception& e) {
            LOG(ERROR, "StreamingProxy") << "Error parsing telemetry: " << e.what() << std::endl;
        }
    }

    return telemetry;
}

void StreamingProxy::process_sse_lines(std::string& line_buffer, std::function<void(const std::string&)> line_callback,
                                       bool end_of_stream) {
    size_t pos;
    while ((pos = line_buffer.find_first_of("\r\n")) != std::string::npos) {
        size_t terminator_length = 1;
        if (line_buffer[pos] == '\r') {
            if (pos + 1 == line_buffer.size()) {
                // The LF of a CRLF split across chunks may still be in flight,
                // and consuming the CR now would invent a blank line that
                // terminates the event early.
                if (!end_of_stream) {
                    return;
                }
            } else if (line_buffer[pos + 1] == '\n') {
                terminator_length = 2;
            }
        }
        std::string line = line_buffer.substr(0, pos);
        line_buffer.erase(0, pos + terminator_length);
        line_callback(line);
    }
}

UsageChunkFilter::UsageChunkFilter(httplib::DataSink& out) : out_(out) {
    sink_.write = [this](const char* data, size_t length) {
        buffer_.append(data, length);
        return drain(false);
    };
    sink_.is_writable = [this]() { return !out_.is_writable || out_.is_writable(); };
    sink_.done = [this]() {
        finish();
        if (out_.done) out_.done();
    };
    sink_.done_with_trailer = [this](const httplib::Headers& trailer) {
        finish();
        if (out_.done_with_trailer) {
            out_.done_with_trailer(trailer);
        } else if (out_.done) {
            out_.done();
        }
    };
}

void UsageChunkFilter::finish() {
    drain(true);
    if (buffer_.empty()) return;
    std::string rest;
    rest.swap(buffer_);
    if (!is_usage_only_line(rest)) out_.write(rest.data(), rest.size());
}

// Lines are re-emitted with LF, which SSE treats the same as CR or CRLF.
bool UsageChunkFilter::drain(bool end_of_stream) {
    bool ok = true;
    StreamingProxy::process_sse_lines(buffer_, [&](const std::string& line) {
        if (!ok) return;
        if (line.empty() && drop_blank_line_) {
            drop_blank_line_ = false;
            return;
        }
        drop_blank_line_ = false;
        if (is_usage_only_line(line)) {
            drop_blank_line_ = true;
            return;
        }
        std::string out = line + "\n";
        ok = out_.write(out.data(), out.size());
    }, end_of_stream);
    return ok;
}

bool UsageChunkFilter::is_usage_only_line(const std::string& line) {
    if (line.rfind("data:", 0) != 0) return false;
    size_t start = line.find_first_not_of(' ', 5);
    if (start == std::string::npos) return false;
    try {
        auto chunk = json::parse(line.begin() + start, line.end());
        if (!chunk.is_object() || !chunk.contains("usage") || chunk["usage"].is_null()) return false;
        if (!chunk.contains("choices")) return true;
        return chunk["choices"].is_array() && chunk["choices"].empty();
    } catch (...) {
        return false;
    }
}

void StreamingProxy::accumulate_responses_delta(const nlohmann::json& parsed, std::string& accumulated_text) {
    if (parsed.contains("choices") && parsed["choices"].is_array() && !parsed["choices"].empty()) {
        auto choice = parsed["choices"][0];
        if (choice.is_object() && choice.contains("delta")) {
            auto delta = choice["delta"];
            if (delta.is_object() && delta.contains("content") && delta["content"].is_string()) {
                accumulated_text += delta["content"].get<std::string>();
            }
        }
    }
    if (parsed.contains("response") && parsed["response"].is_string()) {
        accumulated_text += parsed["response"].get<std::string>();
    }
    // Supports Responses API type-restricted delta vs. backward compatible fallback.
    if (parsed.contains("delta")) {
        bool should_extract_delta = true;
        if (parsed.contains("type")) {
            should_extract_delta = (parsed["type"] == "response.output_text.delta");
        }
        if (should_extract_delta) {
            if (parsed["delta"].is_string()) {
                accumulated_text += parsed["delta"].get<std::string>();
            } else if (parsed["delta"].is_object() && parsed["delta"].contains("text") && parsed["delta"]["text"].is_string()) {
                accumulated_text += parsed["delta"]["text"].get<std::string>();
            }
        }
    }
}

} // namespace lemon
