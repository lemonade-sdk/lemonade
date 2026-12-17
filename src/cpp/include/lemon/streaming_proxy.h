#pragma once

#include "utils/aixlog.hpp"
#include "utils/cancel_token.h"
#include "utils/http_client.h"

#include <functional>
#include <iomanip>
#include <string>

#include <httplib.h>
#include <nlohmann/json.hpp>

namespace lemon {

using json = nlohmann::json;

class StreamingProxy {
public:
    struct TelemetryData {
        int input_tokens = 0;
        int output_tokens = 0;
        // usage.prompt_tokens / usage.input_tokens as reported (includes cached
        // tokens). -1 = not reported; llama.cpp timings then leave input_tokens
        // holding only the processed count.
        int prompt_tokens = -1;
        // Prompt tokens served from the backend's prefix cache. -1 = the
        // backend did not report cache usage (0 is a real cold-prefill value).
        int cache_tokens = -1;
        double time_to_first_token = 0.0;
        double tokens_per_second = 0.0;
        bool tokens_reported = false;
        bool input_reported = false;
        bool output_reported = false;
        // Content-bearing chunks relayed; the output estimate when a client disconnects mid-stream.
        int output_chunks = 0;
        bool client_disconnected = false;
        std::string error_message = "";
        std::string model_name = "";

        void print() const {
            if (input_tokens > 0 || output_tokens > 0) {
                LOG(INFO, "Telemetry") << "Inference completed: model=" << model_name
                                       << ", tokens=" << (input_tokens + output_tokens)
                                       << " (in=" << input_tokens << ", out=" << output_tokens << ")"
                                       << ", ttft=" << std::fixed << std::setprecision(3) << time_to_first_token << "s"
                                       << ", tps=" << std::fixed << std::setprecision(2) << tokens_per_second << std::endl;

                LOG(DEBUG, "Telemetry") << "=== Telemetry ===\n"
                                        << "Model:         " << model_name << "\n"
                                        << "Input tokens:  " << input_tokens << "\n"
                                        << "Output tokens: " << output_tokens << "\n"
                                        << "TTFT (s):      " << std::fixed << std::setprecision(3) << time_to_first_token << "\n"
                                        << "TPS:           " << std::fixed << std::setprecision(2) << tokens_per_second << "\n"
                                        << "=================" << std::endl;
            }
        }
    };

    static nlohmann::ordered_json error_event_schema();

    // How much of a backend's error is kept for logs and the client's error event.
    static constexpr size_t kMaxErrorBodyBytes = 64 * 1024;

    static void forward_sse_stream(
        const std::string& backend_url,
        const std::string& request_body,
        httplib::DataSink& sink,
        std::function<void(const TelemetryData&)> on_complete = nullptr,
        long timeout_seconds = utils::HttpClient::kNoTimeout,
        std::function<void()> on_chunk = nullptr,
        long heartbeat_interval_ms = 1000,
        const lemon::utils::CancelToken& cancel = {}
    );

    static void forward_byte_stream(
        const std::string& backend_url,
        const std::string& request_body,
        httplib::DataSink& sink,
        long timeout_seconds = utils::HttpClient::kNoTimeout,
        std::function<void()> on_chunk = nullptr,
        const lemon::utils::CancelToken& cancel = {},
        const std::map<std::string, std::string>& headers = {}
    );

    // Splits on all three SSE line terminators (LF, CRLF, CR). A trailing CR is
    // held back until the next chunk disambiguates it from a split CRLF, so the
    // final line of a CR-terminated stream needs end_of_stream to be dispatched.
    static void process_sse_lines(std::string& line_buffer, std::function<void(const std::string&)> line_callback,
                                  bool end_of_stream = false);

    static TelemetryData parse_telemetry(const std::string& buffer);

    // Extract telemetry from a complete (non-streaming) response body or a
    // single SSE chunk payload: OpenAI usage (chat and Responses field names,
    // cached-token details) and llama.cpp timings.
    static TelemetryData extract_telemetry(const nlohmann::json& payload);

    // Fold one SSE chunk into a running stream's telemetry (usage, timings, output chunk count).
    static void accumulate_telemetry(const nlohmann::json& chunk, TelemetryData& telemetry);

    // Usage counts for the inference span; a count the backend did not report is left out.
    static nlohmann::json usage_payload(const TelemetryData& telemetry);

    static void accumulate_responses_delta(const nlohmann::json& parsed, std::string& accumulated_text);

private:
};

// Relays an SSE stream to `out` without the usage-only chunks (usage set,
// choices empty or absent) that stream_options.include_usage adds. Used when
// Lemonade sets include_usage itself, so the client sees the stream it asked for.
class UsageChunkFilter {
public:
    explicit UsageChunkFilter(httplib::DataSink& out);
    UsageChunkFilter(const UsageChunkFilter&) = delete;
    UsageChunkFilter& operator=(const UsageChunkFilter&) = delete;

    httplib::DataSink& sink() { return sink_; }
    // Relays a trailing line that has no terminator.
    void finish();

    static bool is_usage_only_line(const std::string& line);

private:
    bool drain(bool end_of_stream);

    httplib::DataSink& out_;
    httplib::DataSink sink_;
    std::string buffer_;
    bool drop_blank_line_ = false;
};

} // namespace lemon
