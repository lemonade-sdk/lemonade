// httplib first: it includes winsock2.h, which must precede windows.h.
#include <httplib.h>

#include "openai_api.h"

#include "bundle.h"
#include "chat_frontend.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <functional>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <random>
#include <stdexcept>
#include <thread>

namespace amica_engine {

namespace {

using ordered_json = nlohmann::ordered_json;

constexpr std::size_t kDefaultMaxNewTokens = 256;

void log(const std::string& message) {
    std::cerr << "[amica-engine] " << message << "\n";
    std::cerr.flush();
}

double milliseconds_since(std::chrono::steady_clock::time_point start) {
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
}

std::string dump(const ordered_json& value) {
    return value.dump(-1, ' ', false, ordered_json::error_handler_t::replace);
}

class RequestError : public std::runtime_error {
public:
    explicit RequestError(const std::string& message, int status = 400)
        : std::runtime_error(message), status(status) {}
    int status;
};

std::string random_id(const char* prefix) {
    static std::mutex mutex;
    static std::mt19937_64 random(std::random_device{}());
    std::lock_guard<std::mutex> lock(mutex);
    char text[40];
    std::snprintf(text, sizeof(text), "%016llx%016llx", static_cast<unsigned long long>(random()),
                  static_cast<unsigned long long>(random()));
    return prefix + std::string(text);
}

// Turns token IDs into text deltas: each delta is the growth of the decoded
// text, held back while the text ends in an incomplete UTF-8 sequence so a
// multi-byte character is never split across deltas.
class TextStream {
public:
    explicit TextStream(const Tokenizer& tokenizer) : tokenizer_(&tokenizer) {}

    std::string push(std::int64_t token) {
        ids_.push_back(token);
        const std::string text = tokenizer_->decode(ids_);
        static const std::string kReplacement = "\xEF\xBF\xBD";
        if (text.size() >= kReplacement.size() &&
            text.compare(text.size() - kReplacement.size(), kReplacement.size(), kReplacement) == 0) {
            return "";
        }
        return advance(text);
    }

    std::string finish() { return ids_.empty() ? "" : advance(tokenizer_->decode(ids_)); }

private:
    std::string advance(const std::string& text) {
        std::string delta = text.size() > text_.size() ? text.substr(text_.size()) : "";
        text_ = text;
        return delta;
    }

    const Tokenizer* tokenizer_;
    std::vector<std::int64_t> ids_;
    std::string text_;
};

struct Delta {
    std::string field;  // "content", "reasoning_content" or "tool_call"
    std::string text;   // a tool call's arguments, as JSON
    std::string name;   // a tool call's function
};

void append(std::vector<Delta>& deltas, std::vector<Delta> more) {
    deltas.insert(deltas.end(), std::make_move_iterator(more.begin()), std::make_move_iterator(more.end()));
}

const char* const kWhitespace = " \t\r\n";
const std::string kToolCallOpen = "<tool_call>";
const std::string kToolCallClose = "</tool_call>";

bool is_space(char c) {
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

std::string trimmed(const std::string& text) {
    const std::size_t begin = text.find_first_not_of(kWhitespace);
    if (begin == std::string::npos) return "";
    return text.substr(begin, text.find_last_not_of(kWhitespace) - begin + 1);
}

const ordered_json& member(const ordered_json& value, const std::string& key) {
    static const ordered_json none;
    if (!value.is_object()) return none;
    const auto it = value.find(key);
    return it == value.end() ? none : *it;
}

// The JSON Schema type the request's tools give a function's parameter, or ""
// when they give none.
std::string parameter_type(const ordered_json& tools, const std::string& function, const std::string& parameter) {
    for (const auto& tool : tools) {
        const ordered_json& spec = member(tool, "function");
        const ordered_json& name = member(spec, "name");
        if (!name.is_string() || name.get_ref<const std::string&>() != function) continue;
        const ordered_json& type = member(member(member(member(spec, "parameters"), "properties"), parameter), "type");
        if (type.is_string()) return type.get<std::string>();
        if (type.is_array()) {
            for (const auto& option : type) {
                if (option.is_string() && option != "null") return option.get<std::string>();
            }
        }
        return "";
    }
    return "";
}

// XML-style calls write every parameter as text; it stays a string unless the
// schema gives the parameter another type.
ordered_json parameter_value(std::string text, const std::string& type) {
    if (!text.empty() && text.front() == '\n') text.erase(0, 1);
    if (!text.empty() && text.back() == '\n') text.pop_back();
    if (type.empty() || type == "string") return text;
    ordered_json value = ordered_json::parse(text, nullptr, false);
    return value.is_discarded() ? ordered_json(text) : value;
}

struct Element {
    std::string name;
    std::string body;
};

// The `<open NAME>body close` elements of Qwen3-Coder (<function=NAME>) and
// ATEM (<atem:invoke name="NAME">) calls. An unclosed element runs to the end.
std::vector<Element> elements(const std::string& text, const std::string& open, const std::string& close) {
    std::vector<Element> result;
    std::size_t at = text.find(open);
    while (at != std::string::npos) {
        const std::size_t name = at + open.size();
        const std::size_t body = text.find('>', name);
        if (body == std::string::npos) break;
        const std::size_t end = text.find(close, body + 1);
        Element element{text.substr(name, body - name),
                        text.substr(body + 1, (end == std::string::npos ? text.size() : end) - body - 1)};
        if (!element.name.empty() && element.name.back() == '"') element.name.pop_back();
        result.push_back(std::move(element));
        at = end == std::string::npos ? end : text.find(open, end + close.size());
    }
    return result;
}

// Reads tool calls from a call's text: the JSON arguments of the function a
// message is addressed to (Harmony), a {"name", "arguments"} object (Qwen's
// <tool_call>), or Qwen3-Coder or ATEM XML. Unreadable text addressed to a
// function is passed on as its arguments.
std::vector<Delta> parse_calls(const std::string& function, const std::string& text, const ordered_json& tools) {
    std::vector<Delta> calls;
    const auto add = [&](const std::string& name, const ordered_json& arguments) {
        calls.push_back({"tool_call", arguments.is_string() ? arguments.get<std::string>() : dump(arguments), name});
    };
    const auto add_xml = [&](const std::string& open, const std::string& close, const std::string& parameter_open,
                             const std::string& parameter_close) {
        for (const auto& call : elements(text, open, close)) {
            ordered_json arguments = ordered_json::object();
            for (const auto& parameter : elements(call.body, parameter_open, parameter_close)) {
                arguments[parameter.name] =
                    parameter_value(parameter.body, parameter_type(tools, call.name, parameter.name));
            }
            add(call.name, arguments);
        }
    };
    const std::string body = trimmed(text);
    if (body.find("<function=") != std::string::npos) {
        add_xml("<function=", "</function>", "<parameter=", "</parameter>");
    } else if (body.find("<atem:invoke") != std::string::npos) {
        add_xml("<atem:invoke name=\"", "</atem:invoke>", "<atem:parameter name=\"", "</atem:parameter>");
    } else {
        const ordered_json value = ordered_json::parse(body, nullptr, false);
        if (!function.empty()) {
            add(function, value.is_discarded() ? ordered_json(body) : value);
        } else if (member(value, "name").is_string()) {
            const ordered_json& arguments =
                member(value, "arguments").is_null() ? member(value, "parameters") : member(value, "arguments");
            add(value["name"].get<std::string>(), arguments.is_null() ? ordered_json::object() : arguments);
        }
    }
    if (calls.empty() && !function.empty()) add(function, body);
    return calls;
}

// Splits Qwen-style <tool_call>...</tool_call> blocks out of the answer. The
// whitespace around a block is dropped, so trailing whitespace, and text that
// could begin an opening tag, wait for the text after it.
class ToolCallText {
public:
    explicit ToolCallText(const ordered_json& tools) : tools_(tools) {}

    std::vector<Delta> push(const std::string& text) {
        held_ += text;
        std::vector<Delta> deltas;
        while (true) {
            if (in_call_) {
                const std::size_t close = held_.find(kToolCallClose);
                if (close == std::string::npos) return deltas;
                append(deltas, call(held_.substr(0, close), kToolCallClose));
                held_.erase(0, close + kToolCallClose.size());
                in_call_ = false;
                after_call_ = true;
            }
            if (after_call_) {
                held_.erase(0, std::min(held_.find_first_not_of(kWhitespace), held_.size()));
                if (held_.empty()) return deltas;
                after_call_ = false;
            }
            const std::size_t open = held_.find(kToolCallOpen);
            if (open == std::string::npos) break;
            std::size_t end = open;
            while (end > 0 && is_space(held_[end - 1])) --end;
            answer(deltas, held_.substr(0, end));
            held_.erase(0, open + kToolCallOpen.size());
            in_call_ = true;
        }
        std::size_t end = held_.size();
        for (std::size_t n = std::min(held_.size(), kToolCallOpen.size() - 1); n > 0; --n) {
            if (held_.compare(held_.size() - n, n, kToolCallOpen, 0, n) == 0) {
                end -= n;
                break;
            }
        }
        while (end > 0 && is_space(held_[end - 1])) --end;
        answer(deltas, held_.substr(0, end));
        held_.erase(0, end);
        return deltas;
    }

    std::vector<Delta> finish() {
        std::vector<Delta> deltas;
        if (in_call_) {
            deltas = call(held_, "");
        } else {
            answer(deltas, held_);
        }
        held_.clear();
        in_call_ = false;
        return deltas;
    }

private:
    static void answer(std::vector<Delta>& deltas, const std::string& text) {
        if (!text.empty()) deltas.push_back({"content", text});
    }

    std::vector<Delta> call(const std::string& body, const std::string& close) const {
        std::vector<Delta> calls = parse_calls("", body, tools_);
        if (calls.empty()) calls.push_back({"content", kToolCallOpen + body + close});
        return calls;
    }

    const ordered_json& tools_;
    std::string held_;
    bool in_call_ = false;
    bool after_call_ = false;
};

class ReplyStream {
public:
    // With tools, <tool_call> blocks in the answer are tool calls.
    ReplyStream(const Tokenizer& tokenizer, const std::set<std::int64_t>& stop_ids, const ordered_json& tools)
        : tokenizer_(tokenizer), stop_ids_(stop_ids), text_(tokenizer) {
        if (!tools.empty()) tool_text_.emplace(tools);
    }
    virtual ~ReplyStream() = default;

    std::vector<Delta> push(std::int64_t token) {
        if (stop_ids_.count(token)) {
            stopped_ = true;
            return {};
        }
        return next(token);
    }

    std::vector<Delta> finish() {
        std::vector<Delta> deltas = flush();
        if (tool_text_) append(deltas, tool_text_->finish());
        return deltas;
    }

    bool stopped() const { return stopped_; }

protected:
    virtual std::vector<Delta> next(std::int64_t token) { return emit("content", text_.push(token)); }

    // Emits the text held for the current part of the reply.
    virtual std::vector<Delta> flush() { return emit("content", text_.finish()); }

    std::vector<Delta> emit(const std::string& field, const std::string& text) {
        if (field == "content" && tool_text_) return tool_text_->push(text);
        if (text.empty()) return {};
        return {{field, text}};
    }

    const Tokenizer& tokenizer_;
    std::set<std::int64_t> stop_ids_;
    TextStream text_;
    bool stopped_ = false;
    std::optional<ToolCallText> tool_text_;
};

// A Harmony or Muse Glimmer reply is a series of messages, each a header and a
// body. The header names the message's channel (Harmony) or recipient (Muse
// Glimmer) after a marker:
//   Harmony:      <|channel|>analysis<|message|>...<|end|><|start|>assistant<|channel|>final<|message|>...
//   Muse Glimmer: to=self<|message|>...<|eom|><|start|>assistant to=user<|message|>...
// Messages named `answer` are the answer; every other message is reasoning.
// When the request has tools, a message addressed to a function is a call with
// the body as its arguments:
//   Harmony:      <|start|>assistant to=functions.NAME<|channel|>commentary json<|message|>{...}<|call|>
//   Muse Glimmer: <|start|>assistant to=NAME<|message|><atem:function_calls>...<|eot|>
// Control tokens never reach the client.
class MessageReplyStream : public ReplyStream {
public:
    MessageReplyStream(const Tokenizer& tokenizer, const std::set<std::int64_t>& stop_ids, const ordered_json& tools,
                       std::string marker, std::string answer, std::string function_prefix)
        : ReplyStream(tokenizer, stop_ids, ordered_json()),
          tools_(tools),
          marker_(std::move(marker)),
          answer_(std::move(answer)),
          function_prefix_(std::move(function_prefix)) {
        for (const char* name : {"<|start|>", "<|channel|>", "<|constrain|>", "<|message|>", "<|end|>", "<|call|>",
                                 "<|return|>", "<|eom|>", "<|eot|>"}) {
            const auto ids = tokenizer.encode(name);
            if (ids.size() == 1) control_[ids[0]] = name;
        }
    }

protected:
    std::vector<Delta> next(std::int64_t token) override {
        const auto control = control_.find(token);
        if (control == control_.end()) {
            if (field_.empty()) {
                header_.push_back(token);
            } else if (!function_.empty()) {
                body_.push_back(token);
            } else {
                return emit(field_, text_.push(token));
            }
            return {};
        }

        std::vector<Delta> deltas = flush();
        field_.clear();
        if (control->second == "<|message|>") {
            const std::string header = tokenizer_.decode(header_);
            const std::size_t marker = header.rfind(marker_);
            const std::string rest = marker == std::string::npos ? header : header.substr(marker + marker_.size());
            const std::size_t begin = rest.find_first_not_of(" \t\r\n");
            const std::string name =
                begin == std::string::npos ? "" : rest.substr(begin, rest.find_first_of(" \t\r\n", begin) - begin);
            field_ = name == answer_ ? "content" : "reasoning_content";
            function_ = called_function(header);
            text_ = TextStream(tokenizer_);
            header_.clear();
        } else {
            header_.push_back(token);
        }
        return deltas;
    }

    std::vector<Delta> flush() override {
        if (!function_.empty()) {
            std::vector<Delta> calls = parse_calls(function_, tokenizer_.decode(body_), tools_);
            function_.clear();
            body_.clear();
            return calls;
        }
        if (field_.empty()) return {};
        return emit(field_, text_.finish());
    }

private:
    std::string called_function(const std::string& header) const {
        const std::size_t to = header.rfind("to=");
        if (tools_.empty() || to == std::string::npos) return "";
        const std::size_t begin = to + 3;
        const std::string recipient = header.substr(begin, header.find_first_of(" \t\r\n<", begin) - begin);
        if (recipient == answer_ || recipient == "self" || recipient.size() <= function_prefix_.size() ||
            recipient.compare(0, function_prefix_.size(), function_prefix_) != 0) {
            return "";
        }
        return recipient.substr(function_prefix_.size());
    }

    const ordered_json& tools_;
    std::string marker_;
    std::string answer_;
    std::string function_prefix_;
    std::map<std::int64_t, std::string> control_;
    std::vector<std::int64_t> header_;
    std::string field_;
    std::string function_;
    std::vector<std::int64_t> body_;
};

// Qwen-style reasoning: text between <think> and </think> is reasoning and the
// rest is the answer. Chat templates often open <think> at the end of the
// prompt, so the reply can begin inside it. As llama.cpp's reasoning parser
// does, whitespace at the edges of each part is dropped; trailing whitespace
// is held back until more text follows it.
class ThinkReplyStream : public ReplyStream {
public:
    ThinkReplyStream(const Tokenizer& tokenizer, const std::set<std::int64_t>& stop_ids, const ordered_json& tools,
                     std::int64_t open, std::int64_t close, bool in_reasoning)
        : ReplyStream(tokenizer, stop_ids, tools), open_(open), close_(close) {
        begin(in_reasoning ? "reasoning_content" : "content");
    }

protected:
    std::vector<Delta> next(std::int64_t token) override {
        if (token != open_ && token != close_) return trim(text_.push(token));
        std::vector<Delta> deltas = flush();
        begin(token == open_ ? "reasoning_content" : "content");
        return deltas;
    }

    std::vector<Delta> flush() override {
        std::vector<Delta> deltas = trim(text_.finish());
        pending_.clear();
        return deltas;
    }

private:
    void begin(const std::string& field) {
        field_ = field;
        text_ = TextStream(tokenizer_);
        started_ = false;
        pending_.clear();
    }

    std::vector<Delta> trim(std::string delta) {
        static const char* kWhitespace = " \t\r\n";
        if (!started_) {
            const std::size_t first = delta.find_first_not_of(kWhitespace);
            if (first == std::string::npos) return {};
            delta.erase(0, first);
            started_ = true;
        }
        const std::size_t last = delta.find_last_not_of(kWhitespace);
        if (last == std::string::npos) {
            pending_ += delta;
            return {};
        }
        std::string text = pending_ + delta.substr(0, last + 1);
        pending_ = delta.substr(last + 1);
        return emit(field_, text);
    }

    std::int64_t open_;
    std::int64_t close_;
    std::string field_;
    bool started_ = false;
    std::string pending_;
};

std::string message_text(const ordered_json& content) {
    if (content.is_null()) return "";
    if (content.is_string()) return content.get<std::string>();
    if (content.is_array()) {
        std::string text;
        for (const auto& part : content) {
            if (part.is_object() && (part.value("type", "") == "text" || part.value("type", "") == "input_text")) {
                const ordered_json value = part.value("text", ordered_json(""));
                text += value.is_string() ? value.get<std::string>() : value.dump();
            } else if (part.is_string()) {
                text += part.get<std::string>();
            } else {
                throw RequestError("Only text message content is supported by AMICA");
            }
        }
        return text;
    }
    throw RequestError("Message content must be a string or a list of text parts");
}

// OpenAI sends a call's arguments as JSON text; chat templates read them as an
// object.
ordered_json template_tool_calls(const ordered_json& calls) {
    ordered_json result = ordered_json::array();
    for (ordered_json call : calls) {
        if (!member(call, "function").is_object()) throw RequestError("Each tool call must have a function");
        ordered_json& arguments = call["function"]["arguments"];
        if (arguments.is_null() || (arguments.is_string() && trimmed(arguments.get<std::string>()).empty())) {
            arguments = ordered_json::object();
        } else if (arguments.is_string()) {
            arguments = ordered_json::parse(arguments.get<std::string>(), nullptr, false);
        }
        if (!arguments.is_object()) throw RequestError("A tool call's arguments must be a JSON object");
        result.push_back(std::move(call));
    }
    return result;
}

std::vector<ChatMessage> chat_messages(const ordered_json& body) {
    const ordered_json messages = body.value("messages", ordered_json());
    if (!messages.is_array() || messages.empty()) {
        throw RequestError("'messages' must be a non-empty array");
    }
    std::vector<ChatMessage> result;
    bool has_user = false;
    for (const auto& message : messages) {
        if (!message.is_object()) throw RequestError("Each message must be an object");
        std::string role = message.value("role", ordered_json()).is_string() ? message.at("role").get<std::string>() : "";
        if (role == "developer") role = "system";
        if (role != "system" && role != "user" && role != "assistant" && role != "tool") continue;
        has_user = has_user || role == "user";
        ChatMessage item{role, message_text(message.value("content", ordered_json()))};
        if (role == "assistant") {
            const ordered_json& calls = member(message, "tool_calls");
            if (calls.is_array() && !calls.empty()) item.fields["tool_calls"] = template_tool_calls(calls);
            const ordered_json& reasoning = member(message, "reasoning_content");
            if (reasoning.is_string() && !reasoning.get_ref<const std::string&>().empty()) {
                item.fields["reasoning_content"] = reasoning;
                // Harmony templates read it as `thinking`, and reject it beside content.
                if (item.content.empty()) item.fields["thinking"] = reasoning;
            }
        } else if (role == "tool") {
            for (const char* key : {"tool_call_id", "name"}) {
                if (member(message, key).is_string()) item.fields[key] = member(message, key);
            }
        }
        result.push_back(std::move(item));
    }
    if (!has_user) throw RequestError("The conversation must contain a user message");
    return result;
}

// The tools a chat template describes to the model, or null when there are
// none or tool_choice is "none". Other tool_choice values are not enforced.
ordered_json request_tools(const ordered_json& body) {
    const ordered_json& tools = member(body, "tools");
    if (tools.is_null() || member(body, "tool_choice") == "none") return ordered_json();
    if (!tools.is_array()) throw RequestError("'tools' must be an array");
    for (const auto& tool : tools) {
        const ordered_json& type = member(tool, "type");
        if ((!type.is_null() && type != "function") || !member(member(tool, "function"), "name").is_string()) {
            throw RequestError("Each tool must be a function with a name");
        }
    }
    return tools.empty() ? ordered_json() : tools;
}

std::optional<long long> requested_max_tokens(const ordered_json& body) {
    for (const char* key : {"max_completion_tokens", "max_tokens"}) {
        const ordered_json value = body.value(key, ordered_json());
        if (value.is_null()) continue;
        if (!value.is_number_integer()) throw RequestError(std::string("'") + key + "' must be an integer");
        return value.get<long long>();
    }
    return std::nullopt;
}

bool truthy(const ordered_json& value) {
    if (value.is_null()) return false;
    if (value.is_boolean()) return value.get<bool>();
    if (value.is_number()) return value.get<double>() != 0.0;
    if (value.is_string()) return !value.get<std::string>().empty();
    return !value.empty();
}

struct Request {
    std::vector<std::int64_t> prompt;
    std::size_t max_new_tokens;
    bool chat;
    ordered_json tools;
};

ordered_json tool_call(const Delta& delta) {
    return {{"id", random_id("call_")},
            {"type", "function"},
            {"function", {{"name", delta.name}, {"arguments", delta.text}}}};
}

struct Outcome {
    std::string finish_reason;
    ordered_json usage;
    ordered_json timings;
};

class Api {
public:
    Api(std::string model_name, const Bundle& bundle, const ChatFrontend& frontend, Generator& generator)
        : model_name_(std::move(model_name)), bundle_(bundle), frontend_(frontend), generator_(generator) {}

    void health(const httplib::Request&, httplib::Response& res) {
        res.set_content(R"({"status":"ok"})", "application/json");
    }

    void models(const httplib::Request&, httplib::Response& res) {
        const ordered_json body = {
            {"object", "list"},
            {"data", ordered_json::array({{{"id", model_name_}, {"object", "model"}, {"owned_by", "amica"}}})}};
        res.set_content(dump(body), "application/json");
    }

    void chat_completion(const httplib::Request& req, httplib::Response& res) {
        handle(res, [&] {
            const ordered_json body = parse_body(req);
            const auto messages = chat_messages(body);
            const ordered_json tools = request_tools(body);
            const auto prompt = fit_messages(messages, tools);
            const Request request{prompt, token_budget(prompt.size(), requested_max_tokens(body)), true, tools};
            const std::string id = random_id("chatcmpl-");
            const auto created = static_cast<long long>(std::time(nullptr));
            const auto chunk = [this, id, created](const ordered_json& delta, const ordered_json& finish_reason) {
                return ordered_json{{"id", id},
                                    {"object", "chat.completion.chunk"},
                                    {"created", created},
                                    {"model", model_name_},
                                    {"choices", ordered_json::array({{{"index", 0},
                                                                      {"delta", delta},
                                                                      {"finish_reason", finish_reason}}})}};
            };
            if (truthy(body.value("stream", ordered_json()))) {
                stream(res, request,
                       [chunk, first = true, calls = 0](const Delta* delta, const ordered_json& finish) mutable {
                           ordered_json fields = ordered_json::object();
                           if (delta) {
                               if (delta->field == "tool_call") {
                                   ordered_json call = {{"index", calls++}};
                                   call.update(tool_call(*delta));
                                   fields["tool_calls"] = ordered_json::array({call});
                               } else {
                                   fields[delta->field] = delta->text;
                               }
                               if (first) {
                                   fields["role"] = "assistant";
                                   first = false;
                               }
                           }
                           return chunk(fields, finish);
                       });
                return;
            }
            std::map<std::string, std::string> fields;
            ordered_json tool_calls = ordered_json::array();
            const Outcome outcome = run(request, [&](const Delta& delta) {
                if (delta.field == "tool_call") {
                    tool_calls.push_back(tool_call(delta));
                } else {
                    fields[delta.field] += delta.text;
                }
                return true;
            });
            ordered_json message = {{"role", "assistant"}, {"content", fields["content"]}};
            if (!fields["reasoning_content"].empty()) message["reasoning_content"] = fields["reasoning_content"];
            if (!tool_calls.empty()) {
                if (fields["content"].empty()) message["content"] = nullptr;
                message["tool_calls"] = tool_calls;
            }
            ordered_json response = {{"id", id},
                                     {"object", "chat.completion"},
                                     {"created", created},
                                     {"model", model_name_},
                                     {"choices", ordered_json::array({{{"index", 0},
                                                                       {"message", message},
                                                                       {"finish_reason", outcome.finish_reason}}})}};
            response["usage"] = outcome.usage;
            response["timings"] = outcome.timings;
            res.set_content(dump(response), "application/json");
        });
    }

    void completion(const httplib::Request& req, httplib::Response& res) {
        handle(res, [&] {
            const ordered_json body = parse_body(req);
            ordered_json prompt_value = body.value("prompt", ordered_json());
            if (prompt_value.is_array() && prompt_value.size() == 1) prompt_value = prompt_value[0];
            if (!prompt_value.is_string() || prompt_value.get<std::string>().empty()) {
                throw RequestError("'prompt' must be a non-empty string");
            }
            const auto prompt = frontend_.encode_text(prompt_value.get<std::string>());
            if (prompt.size() > bundle_.max_prompt_tokens()) {
                throw RequestError(prompt_too_long(prompt.size()));
            }
            const Request request{prompt, token_budget(prompt.size(), requested_max_tokens(body)), false};
            const std::string id = random_id("cmpl-");
            const auto created = static_cast<long long>(std::time(nullptr));
            const auto chunk = [this, id, created](const std::string& text, const ordered_json& finish_reason) {
                return ordered_json{
                    {"id", id},
                    {"object", "text_completion"},
                    {"created", created},
                    {"model", model_name_},
                    {"choices",
                     ordered_json::array({{{"index", 0}, {"text", text}, {"finish_reason", finish_reason}}})}};
            };
            if (truthy(body.value("stream", ordered_json()))) {
                stream(res, request, [chunk](const Delta* delta, const ordered_json& finish) {
                    return chunk(delta ? delta->text : "", finish);
                });
                return;
            }
            std::string text;
            const Outcome outcome = run(request, [&](const Delta& delta) {
                text += delta.text;
                return true;
            });
            ordered_json response = chunk(text, outcome.finish_reason);
            response["usage"] = outcome.usage;
            response["timings"] = outcome.timings;
            res.set_content(dump(response), "application/json");
        });
    }

private:
    using ChunkBuilder = std::function<ordered_json(const Delta*, const ordered_json&)>;

    template <typename Body>
    void handle(httplib::Response& res, Body body) {
        try {
            body();
        } catch (const RequestError& error) {
            send_error(res, error.what(), error.status);
        } catch (const ordered_json::exception& error) {
            send_error(res, std::string("Invalid request: ") + error.what(), 400);
        } catch (const std::exception& error) {
            log(std::string("request failed: ") + error.what());
            send_error(res, error.what(), 500);
        }
    }

    static void send_error(httplib::Response& res, const std::string& message, int status) {
        const ordered_json body = {
            {"error", {{"message", message}, {"type", status < 500 ? "invalid_request_error" : "server_error"}}}};
        res.status = status;
        res.set_content(dump(body), "application/json");
    }

    static ordered_json parse_body(const httplib::Request& req) {
        ordered_json body;
        try {
            body = req.body.empty() ? ordered_json::object() : ordered_json::parse(req.body);
        } catch (const ordered_json::parse_error& error) {
            throw RequestError(std::string("Invalid JSON: ") + error.what());
        }
        if (!body.is_object()) throw RequestError("The request body must be a JSON object");
        return body;
    }

    std::string prompt_too_long(std::size_t tokens) const {
        return "The prompt is " + std::to_string(tokens) + " tokens, but this AMICA bundle accepts at most " +
               std::to_string(bundle_.max_prompt_tokens()) + " prompt tokens";
    }

    std::vector<std::int64_t> encode_messages(const std::vector<ChatMessage>& messages,
                                              const ordered_json& tools) const {
        if (bundle_.chat_template()) return frontend_.encode_messages(messages, tools);
        std::string text;
        for (std::size_t i = 0; i < messages.size(); ++i) {
            text += (i ? "\n" : "") + messages[i].content;
        }
        return frontend_.encode_text(text);
    }

    // Tokenizes the conversation, dropping the oldest turns until it fits
    // prefill. A turn runs up to the next user message, so the conversation
    // still opens with a user message and no tool result loses its call.
    std::vector<std::int64_t> fit_messages(std::vector<ChatMessage> messages, const ordered_json& tools) const {
        while (true) {
            auto ids = encode_messages(messages, tools);
            if (ids.size() <= bundle_.max_prompt_tokens()) return ids;
            const auto first = std::find_if(messages.begin(), messages.end(),
                                            [](const ChatMessage& message) { return message.role != "system"; });
            const auto next =
                first == messages.end() ? first
                                        : std::find_if(first + 1, messages.end(),
                                                       [](const ChatMessage& message) { return message.role == "user"; });
            if (next == messages.end()) throw RequestError(prompt_too_long(ids.size()));
            messages.erase(first, next);
        }
    }

    std::size_t token_budget(std::size_t prompt_tokens, std::optional<long long> requested) const {
        const auto capacity = bundle_.context_capacity();
        if (capacity && *capacity <= prompt_tokens) {
            throw RequestError("The prompt fills this AMICA bundle's " + std::to_string(*capacity) +
                               "-token context");
        }
        const std::size_t limit = capacity ? *capacity - prompt_tokens : kDefaultMaxNewTokens;
        if (!requested) return limit;
        if (*requested < 1) throw RequestError("max_tokens must be at least 1");
        return std::min(static_cast<std::size_t>(*requested), limit);
    }

    Outcome run(const Request& request, const std::function<bool(const Delta&)>& on_delta) {
        const std::set<std::int64_t>& stop_ids = request.chat ? frontend_.chat_stop_ids() : frontend_.eos_ids();
        const Tokenizer& tokenizer = frontend_.tokenizer();
        std::unique_ptr<ReplyStream> reply;
        const auto open = tokenizer.encode("<think>");
        const auto close = tokenizer.encode("</think>");
        if (request.chat && frontend_.harmony()) {
            reply = std::make_unique<MessageReplyStream>(tokenizer, stop_ids, request.tools, "<|channel|>", "final",
                                                         "functions.");
        } else if (request.chat && frontend_.muse_glimmer()) {
            reply = std::make_unique<MessageReplyStream>(tokenizer, stop_ids, request.tools, "to=", "user", "");
        } else if (request.chat && open.size() == 1 && close.size() == 1) {
            // The reply starts in reasoning when the prompt ends with an open <think>.
            bool in_reasoning = false;
            for (auto it = request.prompt.rbegin(); it != request.prompt.rend(); ++it) {
                if (*it == open[0]) in_reasoning = true;
                if (*it == open[0] || *it == close[0] ||
                    tokenizer.decode({*it}).find_first_not_of(" \t\r\n") != std::string::npos) {
                    break;
                }
            }
            reply = std::make_unique<ThinkReplyStream>(tokenizer, stop_ids, request.tools, open[0], close[0],
                                                       in_reasoning);
        } else {
            reply = std::make_unique<ReplyStream>(tokenizer, stop_ids, request.tools);
        }
        std::size_t calls = 0;
        const auto deliver = [&](const Delta& delta) {
            calls += delta.field == "tool_call";
            return on_delta(delta);
        };
        const auto started = std::chrono::steady_clock::now();
        Generation generation;
        {
            std::lock_guard<std::mutex> lock(generation_mutex_);
            try {
                generation = generator_.generate(request.prompt, request.max_new_tokens, stop_ids,
                                                 [&](std::int64_t token) {
                                                     bool keep = true;
                                                     for (const auto& delta : reply->push(token)) {
                                                         keep = deliver(delta) && keep;
                                                     }
                                                     return keep;
                                                 });
            } catch (const std::exception& error) {
                if (generator_.device_removed()) {
                    log("the GPU device was removed; exiting so Lemonade reloads the model");
                    // Leave time for the error response to reach the client.
                    std::thread([] {
                        std::this_thread::sleep_for(std::chrono::milliseconds(500));
                        std::_Exit(3);
                    }).detach();
                }
                throw RequestError(std::string("amica-engine: ") + error.what(), 500);
            }
        }
        for (const auto& delta : reply->finish()) deliver(delta);

        Outcome outcome;
        outcome.finish_reason = calls ? "tool_calls" : reply->stopped() ? "stop" : "length";
        const std::size_t completion_tokens = generation.ids.size();
        outcome.usage = {{"prompt_tokens", request.prompt.size()},
                         {"completion_tokens", completion_tokens},
                         {"total_tokens", request.prompt.size() + completion_tokens}};
        outcome.timings = {{"prompt_n", request.prompt.size()},
                           {"prompt_ms", generation.ttft_ms},
                           {"predicted_n", completion_tokens},
                           {"predicted_ms", generation.decode_ms}};
        if (generation.tokens_per_second > 0.0) {
            outcome.timings["predicted_per_second"] = generation.tokens_per_second;
        }
        char line[256];
        std::snprintf(line, sizeof(line),
                      "prompt_tokens=%zu generated_tokens=%zu finish=%s ttft_ms=%.1f tps=%.1f request_ms=%.0f",
                      request.prompt.size(), completion_tokens, outcome.finish_reason.c_str(), generation.ttft_ms,
                      generation.tokens_per_second, milliseconds_since(started));
        log(line);
        return outcome;
    }

    void stream(httplib::Response& res, const Request& request, ChunkBuilder chunk) {
        res.set_header("Cache-Control", "no-cache");
        res.set_chunked_content_provider(
            "text/event-stream", [this, request, chunk](std::size_t, httplib::DataSink& sink) mutable {
                const auto send = [&](const std::string& data) {
                    const std::string event = "data: " + data + "\n\n";
                    return sink.is_writable() && sink.write(event.data(), event.size());
                };
                try {
                    const Outcome outcome = run(request, [&](const Delta& delta) {
                        return send(dump(chunk(&delta, ordered_json())));
                    });
                    ordered_json final = chunk(nullptr, outcome.finish_reason);
                    final["usage"] = outcome.usage;
                    final["timings"] = outcome.timings;
                    send(dump(final));
                    send("[DONE]");
                } catch (const std::exception& error) {
                    send(dump(ordered_json{{"error", {{"message", error.what()}}}}));
                }
                sink.done();
                return true;
            });
    }

    std::string model_name_;
    const Bundle& bundle_;
    const ChatFrontend& frontend_;
    Generator& generator_;
    std::mutex generation_mutex_;
};

}  // namespace

int serve(const std::string& host, int port, const std::string& model_name, const Bundle& bundle,
          const ChatFrontend& frontend, Generator& generator) {
    Api api(model_name, bundle, frontend, generator);
    httplib::Server server;
    server.Get("/health", [&](const httplib::Request& req, httplib::Response& res) { api.health(req, res); });
    server.Get(R"(/(?:v1/)?models)",
               [&](const httplib::Request& req, httplib::Response& res) { api.models(req, res); });
    server.Post(R"(/(?:v1/)?chat/completions)",
                [&](const httplib::Request& req, httplib::Response& res) { api.chat_completion(req, res); });
    server.Post(R"(/(?:v1/)?completions)",
                [&](const httplib::Request& req, httplib::Response& res) { api.completion(req, res); });
    server.set_error_handler([](const httplib::Request&, httplib::Response& res) {
        if (res.status == 404 && res.body.empty()) {
            res.set_content(R"({"error":{"message":"Not found"}})", "application/json");
        }
    });
    server.set_logger([](const httplib::Request& req, const httplib::Response& res) {
        if (req.path != "/health") log(req.method + " " + req.path + " " + std::to_string(res.status));
    });
    if (!server.bind_to_port(host, port)) {
        log("cannot listen on " + host + ":" + std::to_string(port));
        return 1;
    }
    log("listening on http://" + host + ":" + std::to_string(port));
    server.listen_after_bind();
    return 0;
}

}  // namespace amica_engine
