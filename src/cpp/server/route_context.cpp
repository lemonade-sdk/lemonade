#include "lemon/route_context.h"

#include <string>
#include <utility>

namespace lemon {
namespace {

// Concatenate the text of an OpenAI message `content` field (string or an array
// of typed parts), joining multiple text parts with newlines.
std::string collect_text_from_content(const json& content) {
    if (content.is_string()) {
        return content.get<std::string>();
    }
    std::string text;
    if (content.is_array()) {
        for (const auto& part : content) {
            if (!part.is_object()) continue;
            const std::string type = part.value("type", std::string());
            // chat/completions uses "text"; the Responses API uses "input_text".
            if ((type == "text" || type == "input_text") &&
                part.contains("text") && part["text"].is_string()) {
                if (!text.empty()) text += "\n";
                text += part["text"].get<std::string>();
            }
        }
    }
    return text;
}

// True if an OpenAI message `content` array carries an image part.
bool content_has_image(const json& content) {
    if (!content.is_array()) return false;
    for (const auto& part : content) {
        if (!part.is_object()) continue;
        const std::string type = part.value("type", std::string());
        // chat/completions uses "image_url"; the Responses API uses "input_image".
        if (type == "image_url" || type == "input_image") {
            return true;
        }
    }
    return false;
}

} // namespace

RouteContext build_route_context(const json& request_json, const std::string& model_name) {
    RouteContext ctx;
    ctx.params.model = model_name;

    auto append_line = [&ctx](const std::string& text) {
        if (!ctx.input.empty()) ctx.input += "\n";
        ctx.input += text;
    };

    if (request_json.contains("tools") && request_json["tools"].is_array() &&
        !request_json["tools"].empty()) {
        ctx.params.has_tools = true;
    }

    // Prefer `max_tokens` (also the alias target for `max_completion_tokens`
    // elsewhere in the server, see JsonUtils::add_legacy_max_tokens_alias);
    // fall back to `max_completion_tokens` directly since this function reads
    // the caller's raw body, upstream of that aliasing. `max_output_tokens` is
    // /v1/responses' own name for the same limit. A non-positive or
    // non-integer value is treated the same as absent.
    for (const char* key : {"max_tokens", "max_completion_tokens", "max_output_tokens"}) {
        if (request_json.contains(key) && request_json[key].is_number_integer() &&
            request_json[key].get<long long>() > 0) {
            ctx.params.expected_output_tokens =
                static_cast<std::size_t>(request_json[key].get<long long>());
            break;
        }
    }

    if (request_json.contains("messages") && request_json["messages"].is_array()) {
        const auto& messages = request_json["messages"];
        // One forward pass counts user turns, detects images, and totals every
        // role's text (the `total_chars` proxy for prefill size) together,
        // rather than three separate walks that could drift apart. Totalling
        // cannot ride along with an image scan that stops at the first hit, so
        // has_images is latched instead of breaking out.
        for (const auto& msg : messages) {
            if (!msg.is_object()) continue;
            if (msg.value("role", std::string()) == "user") {
                ++ctx.params.turn_count;
            }
            if (!msg.contains("content")) continue;
            const auto& content = msg["content"];
            if (!ctx.params.has_images && content_has_image(content)) {
                ctx.params.has_images = true;
            }
            ctx.params.total_chars += collect_text_from_content(content).size();
        }
        for (int i = static_cast<int>(messages.size()) - 1; i >= 0; --i) {
            const auto& msg = messages[i];
            if (msg.is_object() && msg.value("role", std::string()) == "user" &&
                msg.contains("content")) {
                ctx.input = collect_text_from_content(msg["content"]);
                break;
            }
        }
    } else if (request_json.contains("prompt")) {
        const auto& prompt = request_json["prompt"];
        // Legacy completions has no multi-turn concept: the whole prompt is one turn.
        ctx.params.turn_count = 1;
        if (prompt.is_string()) {
            ctx.input = prompt.get<std::string>();
        } else if (prompt.is_array()) {
            for (const auto& part : prompt) {
                if (part.is_string()) {
                    append_line(part.get<std::string>());
                }
            }
        }
        // Legacy completions carry no history, so every text byte in the
        // request is already the routing input.
        ctx.params.total_chars = ctx.input.size();
    } else if (request_json.contains("input")) {
        const auto& input = request_json["input"];
        if (input.is_string()) {
            ctx.input = input.get<std::string>();
            ctx.params.turn_count = 1;
            ctx.params.total_chars = ctx.input.size();
        } else if (input.is_array()) {
            // One forward pass counts user turns, detects images anywhere in the
            // input (mirroring how the chat path scans every message), and
            // totals every item's text — role-tagged or bare, which is more
            // than the routing input takes — rather than separate walks.
            for (const auto& item : input) {
                if (item.is_object() && item.value("role", std::string()) == "user") {
                    ++ctx.params.turn_count;
                }
                if (item.is_string()) {
                    ctx.params.total_chars += item.get<std::string>().size();
                    continue;
                }
                if (!item.is_object()) continue;
                const json content =
                    item.contains("content") ? item["content"] : json::array({item});
                if (!ctx.params.has_images && content_has_image(content)) {
                    ctx.params.has_images = true;
                }
                ctx.params.total_chars += collect_text_from_content(content).size();
            }
            // Prefer the last user message's content, matching the chat path, so
            // earlier assistant/developer/system turns can't skew routing.
            bool found_user = false;
            for (int i = static_cast<int>(input.size()) - 1; i >= 0; --i) {
                const auto& item = input[i];
                if (item.is_object() &&
                    item.value("role", std::string()) == "user" &&
                    item.contains("content")) {
                    ctx.input = collect_text_from_content(item["content"]);
                    found_user = true;
                    break;
                }
            }
            // Fallback for role-less inputs (plain strings or bare content
            // parts): concatenate their text in order.
            if (!found_user) {
                for (const auto& item : input) {
                    if (item.is_string()) {
                        append_line(item.get<std::string>());
                    } else if (item.is_object() && !item.contains("role")) {
                        const json content = item.contains("content")
                                                 ? item["content"]
                                                 : json::array({item});
                        std::string part_text = collect_text_from_content(content);
                        if (!part_text.empty()) {
                            append_line(part_text);
                        }
                    }
                }
            }
        }
    }

    // Any request that reaches the engine is at least one turn — including
    // one with no messages/prompt/input field at all, or an empty
    // messages/input array — so min_turns/max_turns' "at least 1" invariant
    // holds unconditionally rather than only on the branches that happened
    // to set turn_count already.
    if (ctx.params.turn_count == 0) {
        ctx.params.turn_count = 1;
    }

    ctx.params.chars = ctx.input.size();

    if (request_json.contains("metadata") && request_json["metadata"].is_object()) {
        for (auto it = request_json["metadata"].begin();
             it != request_json["metadata"].end(); ++it) {
            if (it.value().is_string()) {
                ctx.metadata[it.key()] = it.value().get<std::string>();
            }
        }
    }

    return ctx;
}

RouteContext route_context_for_prompt(const std::string& prompt, bool has_tools,
                                      bool has_images, std::size_t turns,
                                      std::map<std::string, std::string> metadata) {
    RouteContext ctx;
    ctx.input = prompt;
    ctx.params.chars = prompt.size();
    // A single message with no history: the whole request is the prompt.
    ctx.params.total_chars = prompt.size();
    ctx.params.has_images = has_images;
    ctx.params.has_tools = has_tools;
    ctx.params.turn_count = turns;
    ctx.metadata = std::move(metadata);
    return ctx;
}

} // namespace lemon
