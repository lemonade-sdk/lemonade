#include "lemon/chat_context.h"

#include <algorithm>
#include <limits>
#include <utility>

namespace lemon::chat_context {
namespace {

const json& field(const json& object, const char* key) {
    static const json missing;
    if (!object.is_object()) return missing;
    const auto it = object.find(key);
    return it == object.end() ? missing : *it;
}

std::int64_t count(const json& object, const char* key) {
    const auto& value = field(object, key);
    if (value.is_number_unsigned()) {
        const auto n = value.get<std::uint64_t>();
        if (n > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) return -1;
        return static_cast<std::int64_t>(n);
    }
    if (!value.is_number_integer()) return -1;
    const auto n = value.get<std::int64_t>();
    return n >= 0 ? n : -1;
}

void take(std::int64_t& target, const json& object, const char* key) {
    const auto n = count(object, key);
    if (n >= 0) target = n;
}

void put(json& result, const char* key, std::int64_t n) {
    if (n >= 0) result[key] = n;
}

bool single_choice(const json& payload) {
    const auto& choices = field(payload, "choices");
    return choices.is_array() && choices.size() == 1 && count(choices[0], "index") == 0;
}

bool has_error(const json& payload) {
    return !field(payload, "error").is_null();
}

} // namespace

std::int64_t llama_capacity(const json& props) {
    const auto n = count(field(props, "default_generation_settings"), "n_ctx");
    return !has_error(props) && n > 0 ? n : 0;
}

std::int64_t model_capacity(const json& models, const std::string& model_id, const char* key) {
    const auto& data = field(models, "data");
    if (has_error(models) || !data.is_array() || model_id.empty()) return 0;
    for (const auto& model : data) {
        if (field(model, "id") == model_id) {
            const auto n = count(model, key);
            return n > 0 ? n : 0;
        }
    }
    return 0;
}

Response::Response(json& request, const std::string& recipe, std::int64_t capacity, bool streaming)
    : llama_(recipe == "llamacpp" || recipe == "llamacpp-hrx"), gufo_(recipe == "gufo"),
      capacity_(capacity) {
    if (!request.is_object()) return;
    for (const char* key : {"n", "n_cmpl"}) {
        if (request.contains(key) && count(request, key) != 1) return;
    }
    enabled_ = true;

    // Native llama-server final results contain request-owned slot telemetry.
    // Preserve explicit debug and field-selection requests; otherwise ask for
    // just the counters and remove our private __verbose envelope downstream.
    if (llama_ && !request.contains("response_fields") &&
        (!request.contains("verbose") || field(request, "verbose") == false)) {
        request["verbose"] = true;
        request["response_fields"] = json::array({
            "index", "stop", "id_slot", "tokens_evaluated", "tokens_cached", "timings"
        });
        hide_verbose_ = true;
    }

    // Known streaming contracts support include_usage. vLLM already enables
    // it in its own wrapper. Cloud also injects it for the OpenAI wire. Other
    // backends must not receive new arguments they may reject. Do not repair
    // malformed client options.
    if (!streaming || !(llama_ || gufo_ || recipe == "loom" || recipe == "cloud")) return;
    if (request.contains("stream_options") && !request["stream_options"].is_object()) return;
    auto& options = request["stream_options"];
    if (options.is_null()) options = json::object();
    if (options.contains("include_usage") && !options["include_usage"].is_boolean()) return;
    if (field(options, "include_usage") == true) return;
    options["include_usage"] = true;
    hide_usage_ = true;
}

bool Response::is_terminal(const json& payload) {
    return !has_error(payload) && single_choice(payload) &&
           field(payload["choices"][0], "finish_reason").is_string();
}

bool Response::is_usage_only(const json& payload) {
    const auto& choices = field(payload, "choices");
    return !has_error(payload) && field(payload, "usage").is_object() &&
           (!payload.contains("choices") || (choices.is_array() && choices.empty()));
}

bool Response::matches(const json& payload) const {
    return enabled_ && !invalid_ && !id_.empty() && field(payload, "id") == id_;
}

bool Response::observe(json& payload) {
    if (!enabled_ || !payload.is_object()) return false;
    const auto& choices = field(payload, "choices");
    const auto& id = field(payload, "id");
    if (has_error(payload)) invalid_ = true;
    if (choices.is_array() && !choices.empty()) {
        if (!single_choice(payload) || !id.is_string() || id.get_ref<const std::string&>().empty()) {
            invalid_ = true;
        } else if (id_.empty()) {
            id_ = id.get<std::string>();
        } else if (id != id_) {
            invalid_ = true;
        }
    }

    const auto& native = field(payload, "__verbose");
    const bool native_final = llama_ && single_choice(payload) && field(native, "stop") == true &&
                              count(native, "index") == 0;
    if (matches(payload)) {
        if (native_final) {
            take(slot_, native, "id_slot");
            take(native_prompt_, native, "tokens_evaluated");
            // Logical retained positions, not physical KV cache occupancy.
            take(retained_, native, "tokens_cached");
            take(timing_evaluated_, field(native, "timings"), "prompt_n");
            take(timing_cache_, field(native, "timings"), "cache_n");
        }
        if (is_terminal(payload) || is_usage_only(payload)) {
            const auto& usage = field(payload, "usage");
            take(usage_prompt_, usage, "prompt_tokens");
            if (gufo_) {
                take(usage_cache_, usage, "cached_tokens");
                take(gufo_evaluated_, field(usage, "gufo"), "prefill_tokens");
            }
            take(usage_cache_, field(usage, "prompt_tokens_details"), "cached_tokens");
            if (llama_ || gufo_) {
                take(timing_evaluated_, field(payload, "timings"), "prompt_n");
                take(timing_cache_, field(payload, "timings"), "cache_n");
            }
        }
    }

    return hide_verbose_ && payload.erase("__verbose") != 0;
}

bool Response::attach(json& terminal) const {
    if (!matches(terminal) || !is_terminal(terminal)) return false;
    const auto cache = usage_cache_ >= 0 ? usage_cache_ : timing_cache_;
    const auto evaluated = gufo_evaluated_ >= 0 ? gufo_evaluated_ : timing_evaluated_;
    auto total = usage_prompt_ >= 0 ? usage_prompt_ : native_prompt_;
    // Native prompt_n/cache_n are explicitly disjoint on llama.cpp and Gufo.
    if (total < 0 && evaluated >= 0 && cache >= 0 &&
        evaluated <= std::numeric_limits<std::int64_t>::max() - cache) {
        total = evaluated + cache;
    }
    json context = json::object();
    put(context, "last_prompt_tokens", total);
    put(context, "evaluated_prompt_tokens", evaluated);
    if (cache >= 0 && (total < 0 || cache <= total)) {
        put(context, "cached_prompt_tokens", cache);
        if (total >= 0) put(context, "uncached_prompt_tokens", total - cache);
    }
    put(context, "slot_id", slot_);
    put(context, "retained_context_tokens", retained_);
    if (capacity_ > 0) context["capacity_tokens"] = capacity_;
    if (context.empty()) return false;
    terminal["x_lemonade_context"] = std::move(context);
    return true;
}

Stream::Stream(Response& response, Write write)
    : response_(response), write_(std::move(write)) {}

void Stream::Event::replace_data(const json& payload) {
    for (auto it = extra_data_lines.rbegin(); it != extra_data_lines.rend(); ++it) {
        raw.erase(it->first, it->second);
    }
    extra_data_lines.clear();
    const std::string replacement = "data: " + payload.dump();
    raw.replace(data_begin, data_end - data_begin, replacement);
    data_end = data_begin + replacement.size();
}

bool Stream::emit(const std::string& raw) {
    if (failed_) return false;
    if (!raw.empty() && !write_(raw.data(), raw.size())) failed_ = true;
    return !failed_;
}

bool Stream::flush_terminal(bool with_context) {
    if (terminal_.raw.empty()) return !failed_;
    if (with_context && response_.attach(terminal_payload_)) terminal_.replace_data(terminal_payload_);
    const bool ok = emit(terminal_.raw);
    terminal_ = {};
    terminal_payload_ = nullptr;
    return ok;
}

bool Stream::event(Event frame) {
    // Keep heartbeat comments flowing even when the final choice awaits usage.
    if (frame.comments_only) return emit(frame.raw);
    if (frame.data_begin == std::string::npos) {
        return flush_terminal(true) && emit(frame.raw);
    }
    if (frame.data == "[DONE]") return flush_terminal(true) && emit(frame.raw);
    auto payload = json::parse(frame.data, nullptr, false);
    if (payload.is_discarded() || !payload.is_object()) {
        // Never leak internally requested debug output on malformed events.
        if (response_.hides_verbose() && frame.data.find("\"__verbose\"") != std::string::npos) {
            return flush_terminal(false);
        }
        return flush_terminal(true) && emit(frame.raw);
    }

    const bool usage_only = Response::is_usage_only(payload);
    const bool changed = response_.observe(payload);
    if (changed) frame.replace_data(payload);

    if (!terminal_.raw.empty()) {
        // The usage event may be absent, malformed, or from a different ID.
        // Only a matching ID can contribute to the held choice's telemetry.
        if (!flush_terminal(!has_error(payload))) return false;
    }
    if (usage_only && response_.hides_usage()) return true;
    if (Response::is_terminal(payload) && response_.matches(payload)) {
        terminal_ = std::move(frame);
        terminal_payload_ = std::move(payload);
        return true;
    }
    return emit(frame.raw);
}

bool Stream::line(const std::string& raw, std::size_t content_size) {
    if (raw.size() > kMaxBufferedSseBytes - event_.raw.size()) {
        failed_ = true;
        return false;
    }
    const std::string content = raw.substr(0, content_size);
    // A few legacy backends send line-delimited non-SSE chunks. Do not hold
    // their whole response waiting for a blank SSE event delimiter.
    if (event_.raw.empty() && content.rfind("ChatCompletionChunk:", 0) == 0) {
        return flush_terminal(true) && emit(raw);
    }
    if (content.empty()) {
        event_.raw += raw;
        Event frame = std::move(event_);
        event_ = {};
        return event(std::move(frame));
    }
    if (content.front() != ':') event_.comments_only = false;
    if (content == "data" || content.rfind("data:", 0) == 0) {
        const auto start = content.size() > 5 && content[5] == ' ' ? 6u : 5u;
        if (event_.data_begin != std::string::npos) {
            event_.extra_data_lines.emplace_back(event_.raw.size(), raw.size());
            event_.data += '\n';
        } else {
            event_.data_begin = event_.raw.size();
            event_.data_end = event_.data_begin + content_size;
        }
        if (content.size() > start) event_.data += content.substr(start);
    }
    event_.raw += raw;
    return true;
}

bool Stream::drain(bool end_of_stream) {
    std::size_t cursor = 0;
    // Revisit only a possibly split CRLF, not the entire unfinished line.
    std::size_t search = scan_offset_;
    while (true) {
        const auto pos = buffer_.find_first_of("\r\n", search);
        if (pos == std::string::npos) {
            search = buffer_.size();
            break;
        }
        if (buffer_[pos] == '\r' && pos + 1 == buffer_.size() && !end_of_stream) {
            search = pos;
            break;
        }
        const auto end = pos + 1 + (buffer_[pos] == '\r' && pos + 1 < buffer_.size() && buffer_[pos + 1] == '\n');
        if (!line(buffer_.substr(cursor, end - cursor), pos - cursor)) return false;
        cursor = end;
        search = cursor;
    }
    buffer_.erase(0, cursor);
    scan_offset_ = search - cursor;
    return !failed_;
}

bool Stream::write(const char* data, std::size_t length) {
    if (failed_) return false;
    if (!response_.enabled()) return write_(data, length);
    // Drain in bounded pieces so a large transport write containing many
    // small, complete events remains valid without an oversized allocation.
    while (length > 0) {
        const auto room = kMaxBufferedSseBytes - buffer_.size();
        if (room == 0) {
            failed_ = true;
            return false;
        }
        const auto size = std::min(length, room);
        buffer_.append(data, size);
        if (!drain(false)) return false;
        data += size;
        length -= size;
    }
    return true;
}

bool Stream::finish() {
    if (failed_ || !drain(true) || !flush_terminal(true)) return false;
    // An unterminated SSE event is not a completion. Preserve the transport
    // bytes, except for any private debug envelope, and never add a delimiter.
    std::string rest = std::move(event_.raw) + std::move(buffer_);
    event_ = {};
    buffer_.clear();
    scan_offset_ = 0;
    if (response_.hides_verbose() && rest.find("\"__verbose\"") != std::string::npos) return true;
    return emit(rest);
}

} // namespace lemon::chat_context
