#pragma once

#include <nlohmann/json.hpp>

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <utility>
#include <vector>

namespace lemon::chat_context {

using nlohmann::json;

// Limits of a loaded backend instance, not the available space in a shared KV pool.
std::int64_t llama_capacity(const json& props);
std::int64_t model_capacity(const json& models, const std::string& model_id,
                            const char* field);

// Each inference attempt owns its own accumulator, including on watchdog retry.
// Only standard usage or known backend-native measurements are accepted.
class Response {
public:
    Response(json& request, const std::string& recipe, std::int64_t capacity, bool streaming);

    bool enabled() const { return enabled_; }
    bool hides_usage() const { return hide_usage_; }
    bool hides_verbose() const { return hide_verbose_; }
    bool observe(json& payload); // strips only internally requested debug fields
    bool attach(json& terminal) const;
    bool matches(const json& payload) const;

    static bool is_terminal(const json& payload);
    static bool is_usage_only(const json& payload);

private:
    bool enabled_ = false;
    bool llama_ = false;
    bool gufo_ = false;
    bool hide_usage_ = false;
    bool hide_verbose_ = false;
    bool invalid_ = false;
    std::int64_t capacity_ = 0;
    std::string id_;
    std::int64_t usage_prompt_ = -1;
    std::int64_t usage_cache_ = -1;
    std::int64_t native_prompt_ = -1;
    std::int64_t timing_cache_ = -1;
    std::int64_t timing_evaluated_ = -1;
    std::int64_t gufo_evaluated_ = -1;
    std::int64_t slot_ = -1;
    std::int64_t retained_ = -1;
};

// Reassembles SSE events across arbitrary transport chunks. Only the terminal
// choice is held briefly to consume a subsequent usage-only event. All other
// events retain their framing; no extra completion or DONE is synthesized.
class Stream {
public:
    using Write = std::function<bool(const char*, std::size_t)>;
    // Bound a single unfinished line or event, not the total stream length.
    static constexpr std::size_t kMaxBufferedSseBytes = 16 * 1024 * 1024;
    Stream(Response& response, Write write);
    bool write(const char* data, std::size_t length);
    bool finish();

private:
    struct Event {
        std::string raw;
        std::string data;
        std::size_t data_begin = std::string::npos;
        std::size_t data_end = 0;
        std::vector<std::pair<std::size_t, std::size_t>> extra_data_lines;
        bool comments_only = true;
        void replace_data(const json& payload);
    };

    bool drain(bool end_of_stream);
    bool line(const std::string& raw, std::size_t content_size);
    bool event(Event event);
    bool flush_terminal(bool with_context);
    bool emit(const std::string& raw);

    Response& response_;
    Write write_;
    std::string buffer_;
    std::size_t scan_offset_ = 0;
    Event event_;
    Event terminal_;
    json terminal_payload_;
    bool failed_ = false;
};

} // namespace lemon::chat_context
