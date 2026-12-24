#include <algorithm>
#include <iostream>
#include <map>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#include "lemon/anthropic_conversion.h"
#include "lemon/anthropic_error.h"
#include "lemon/anthropic_relay_headers.h"
#include "lemon/backends/cloud/cloud_server.h"
#include "lemon/cloud_provider_registry.h"
#include "lemon/model_manager.h"
#include "lemon/router.h"
#include "lemon/server/api_route.h"
#include "lemon/server/gateway_conversion.h"
#include "lemon/server/openai_args.h"
#include "lemon/server/shared_args.h"
#include "lemon/utils/http_client.h"
#include "lemon/utils/session_utils.h"

namespace lemon {
namespace {

const RouteError kProviderNoBaseUrl{
    500, "", "`model` is a cloud model whose `--wire-format anthropic` provider has no base URL"};
const RouteError kProviderNoApiKey{
    401, "", "`model` is a cloud model whose `--wire-format anthropic` provider has no API key"};
const RouteError kProviderInsecureHttp{
    400, "",
    "`model` is a cloud model whose `--wire-format anthropic` provider has an `http://` base "
    "URL and was not installed with `--allow-insecure-http`"};
const RouteError kCloudModelNoCheckpoint{
    500, "", "`model` is a `--wire-format anthropic` cloud model with no `checkpoint`"};
const RouteError kCloudRequestFailed{
    502, "",
    "Without `stream`, the relayed cloud request fails or the provider answers with an error; "
    "the provider's own status and body replace this one when it answers"};

using json = nlohmann::json;
using ordered_json = nlohmann::ordered_json;

const RouteArg kMessages{"messages", ArgIn::JsonBody, {{"type", "array"}}, true, Support::Available,
                         "Conversation so far, as `user` and `assistant` messages. `content` is a string or "
                         "an array of `text`, `image` (base64 source), `tool_use` and `tool_result` blocks."};
const RouteArg kSystem{"system", ArgIn::JsonBody, {{"type", json::array({"string", "array"})}}, false, Support::Available,
                       "System prompt, as a string or an array of `text` blocks."};
const RouteArg kMaxTokens{"max_tokens", ArgIn::JsonBody, {{"type", "integer"}}, false, Support::Available,
                          "Upper bound on generated tokens."};
const RouteArg kStopSequences{"stop_sequences", ArgIn::JsonBody, {{"type", json::array({"array", "string"})}}, false,
                              Support::Available, "Sequences where generation stops."};
const RouteArg kTools{"tools", ArgIn::JsonBody, {{"type", "array"}}, false, Support::Available,
                      "Tools the model may call, each with a `name`, `description` and `input_schema`."};
const RouteArg kToolChoice{"tool_choice", ArgIn::JsonBody, {{"type", "object"}}, false, Support::Available,
                           "`{\"type\": \"auto\"}`, `any`, `none`, or `tool` with a `name`."};
const RouteArg kOutputConfig{"output_config", ArgIn::JsonBody, {{"type", "object"}}, false, Support::Available,
                             "`format` of type `json_schema` (with a `schema`) or `json_object` constrains the "
                             "reply."};
const RouteArg kThinking{"thinking", ArgIn::JsonBody, {{"type", "object"}}, false, Support::NotAvailable,
                         "Not applied to local models: reasoning models think regardless. Qwen3 models "
                         "skip their reasoning when the prompt ends with `/no_think`."};
const RouteArg kMetadata{"metadata", ArgIn::JsonBody, {{"type", "object"}}, false, Support::NotAvailable,
                         "Ignored for local models, with a warning."};
const RouteArg kContextManagement{"context_management", ArgIn::JsonBody, {{"type", "object"}}, false, Support::NotAvailable,
                                  "Ignored for local models, with a warning."};
const RouteArg kBeta{"beta", ArgIn::Query, {{"type", "string"}}, false, Support::Available,
                     "Accepted for Anthropic SDK compatibility. Values other than `true` add a warning; "
                     "`true` is passed on to providers that are relayed."};

void add_warning(std::vector<std::string>& warnings, const std::string& warning) {
    if (std::find(warnings.begin(), warnings.end(), warning) == warnings.end()) {
        warnings.push_back(warning);
    }
}

std::string join_strings(const std::vector<std::string>& parts, const char* sep = "\n") {
    std::ostringstream os;
    for (size_t i = 0; i < parts.size(); ++i) {
        if (i > 0) os << sep;
        os << parts[i];
    }
    return os.str();
}

std::string join_text_blocks(const json& value, std::vector<std::string>& warnings, const std::string& field_name) {
    if (value.is_string()) {
        return value.get<std::string>();
    }

    if (!value.is_array()) {
        add_warning(warnings, "Ignored non-string/non-array '" + field_name + "' field");
        return "";
    }

    std::vector<std::string> parts;
    for (const auto& block : value) {
        if (!block.is_object()) {
            add_warning(warnings, "Ignored non-object block in '" + field_name + "'");
            continue;
        }

        std::string type = block.value("type", "");
        if (type == "text" && block.contains("text") && block["text"].is_string()) {
            parts.push_back(block["text"].get<std::string>());
            continue;
        }

        add_warning(warnings, "Ignored unsupported '" + field_name + "' block type: " + type);
    }

    return join_strings(parts);
}

std::string stringify_anthropic_tool_result_content(const json& content,
                                                           std::vector<std::string>& warnings) {
    if (content.is_string()) {
        return content.get<std::string>();
    }

    if (content.is_array()) {
        std::vector<std::string> parts;
        for (const auto& block : content) {
            if (!block.is_object()) {
                add_warning(warnings, "Ignored non-object block in tool_result.content");
                continue;
            }

            std::string type = block.value("type", "");
            if (type == "text" && block.contains("text") && block["text"].is_string()) {
                parts.push_back(block["text"].get<std::string>());
                continue;
            }

            add_warning(warnings, "Ignored unsupported block type in tool_result.content: " + type);
        }

        return join_strings(parts);
    }

    if (content.is_object()) {
        return content.dump();
    }

    add_warning(warnings, "Ignored unsupported type for tool_result.content");
    return "";
}

json parse_openai_tool_arguments(const json& tool_call, std::vector<std::string>& warnings) {
    if (!tool_call.is_object() || !tool_call.contains("function") || !tool_call["function"].is_object()) {
        return json::object();
    }

    const auto& fn = tool_call["function"];
    if (!fn.contains("arguments")) {
        return json::object();
    }

    if (fn["arguments"].is_object()) {
        return fn["arguments"];
    }

    if (fn["arguments"].is_string()) {
        const std::string args_str = fn["arguments"].get<std::string>();
        if (args_str.empty()) {
            return json::object();
        }

        try {
            auto parsed = json::parse(args_str);
            if (parsed.is_object()) {
                return parsed;
            }
            add_warning(warnings, "Tool arguments were not an object; wrapped as _value");
            return json{{"_value", parsed}};
        } catch (...) {
            add_warning(warnings, "Failed to parse tool arguments as JSON; wrapped as _raw");
            return json{{"_raw", args_str}};
        }
    }

    add_warning(warnings, "Tool arguments had unsupported type; using empty object");
    return json::object();
}

bool set_anthropic_backend_error_response(const json& response, httplib::Response& res) {
    if (!response.contains("error")) {
        return false;
    }

    const auto& error = response["error"];
    std::cerr << "[OllamaApi] Backend returned error: " << error.dump() << std::endl;

    const int status = anthropic::backend_error_http_status(error);
    res.status = status;
    res.set_content(anthropic::build_anthropic_error(error, status).dump(), "application/json");
    return true;
}

// Everything needed to relay one /v1/messages request to a provider that
// speaks the Anthropic Messages wire format natively.
struct AnthropicUpstream {
    std::string url;
    std::map<std::string, std::string> headers;
    utils::HttpSecurityPolicy policy = utils::HttpSecurityPolicy::ExternalHttpsOnly;
    std::string body;
};

// `claimed` separates "this model isn't relayed, fall through to conversion"
// from "it is relayed but the provider is unusable" — the latter must report
// its own error instead of failing further down as a misleading local-model
// load failure.
struct AnthropicUpstreamMatch {
    bool claimed = false;
    std::optional<AnthropicUpstream> upstream;
    const RouteError* error = nullptr;
    std::string error_message;
};

using anthropic::is_forwardable_request_header;
using anthropic::is_forwardable_response_header;

AnthropicUpstreamMatch resolve_anthropic_upstream(ModelManager* model_manager,
                                                         const std::string& model,
                                                         const RouteRequest& req) {
    AnthropicUpstreamMatch match;
    if (model_manager == nullptr) return match;
    CloudProviderRegistry* registry = model_manager->cloud_registry();
    if (registry == nullptr) return match;

    ModelInfo info;
    try {
        if (!model_manager->model_exists(model)) return match;
        info = model_manager->get_model_info(model);
    } catch (const std::exception&) {
        return match;
    }
    if (info.recipe != "cloud" || info.cloud_provider.empty()) return match;
    if (registry->wire_format_for(info.cloud_provider) != "anthropic") return match;

    match.claimed = true;
    auto fail = [&match](const RouteError& error, std::string message) {
        match.error = &error;
        match.error_message = std::move(message);
        return match;
    };

    const std::string base_url = registry->base_url_for(info.cloud_provider);
    if (base_url.empty()) {
        return fail(kProviderNoBaseUrl, "provider '" + info.cloud_provider +
                         "' has no base URL configured");
    }
    const std::string api_key = registry->resolve_key(info.cloud_provider);
    if (api_key.empty()) {
        return fail(kProviderNoApiKey, "no API key for provider '" + info.cloud_provider + "'; set " +
                         CloudProviderRegistry::env_var_name(info.cloud_provider) +
                         " or POST /v1/cloud/auth");
    }
    const bool allow_insecure_http =
        registry->allow_insecure_http_for(info.cloud_provider);
    if (CloudProviderRegistry::is_http_base_url(base_url) && !allow_insecure_http) {
        return fail(kProviderInsecureHttp, "provider '" + info.cloud_provider +
                         "' uses an http:// base URL; re-install it with "
                         "--allow-insecure-http to send the API key in plaintext");
    }

    // CloudServer::load() rejects this for the OpenAI-shaped endpoints; without
    // the same check here a hand-authored registry entry would relay an empty
    // model id and surface an opaque provider 400 instead.
    if (info.checkpoint().empty()) {
        return fail(kCloudModelNoCheckpoint, "cloud model '" + model + "' is missing the 'checkpoint' "
                         "field (provider's upstream model id)");
    }

    // The body passes through byte-for-byte apart from "model", which must name
    // the provider's own id rather than lemonade's "<provider>.<id>" public one.
    json forwarded = req.body;
    forwarded[gateway::kModel.name] = info.checkpoint();

    const auto auth_header = registry->auth_header_for(info.cloud_provider);
    AnthropicUpstream upstream;
    upstream.url = backends::CloudServer::upstream_url(base_url, "/messages");
    // The Anthropic API reads `beta` from the query string, so it has to be
    // reattached to the upstream URL rather than folded into a header.
    if (req.value(kBeta, std::string()) == "true") {
        upstream.url += "?beta=true";
    }
    upstream.headers = backends::CloudServer::upstream_headers(auth_header, api_key,
                                                               "anthropic");
    upstream.headers["Content-Type"] = "application/json";
    // The first client value replaces whatever default upstream_headers() set;
    // a repeat of the same name is joined, since a client may send
    // anthropic-beta as several headers rather than one comma-separated value.
    std::set<std::string> from_client;
    for (const auto& [name, value] : req.http.headers) {
        std::string lower = name;
        for (auto& c : lower) c = std::tolower(static_cast<unsigned char>(c));
        if (!is_forwardable_request_header(lower)) continue;
        if (from_client.insert(lower).second) {
            upstream.headers[lower] = value;
        } else {
            upstream.headers[lower] += "," + value;
        }
    }
    session::apply_forwardable_session(upstream.headers);
    upstream.policy = backends::CloudServer::discovery_policy(base_url, allow_insecure_http);
    upstream.body = forwarded.dump();
    match.upstream = std::move(upstream);
    return match;
}

void relay_response_headers(const std::map<std::string, std::string>& upstream,
                                   httplib::Response& res) {
    for (const auto& [name, value] : upstream) {
        if (is_forwardable_response_header(name)) {
            res.set_header(name, value);
        }
    }
}

void forward_anthropic_upstream(AnthropicUpstream upstream,
                                       bool stream,
                                       const std::string& model,
                                       RouteRequest& req,
                                       httplib::Response& res) {
    if (!stream) {
        try {
            auto cancel = cancel_on_disconnect(req);
            auto response = utils::HttpClient::post(
                upstream.url, upstream.body, upstream.headers,
                utils::HttpClient::kNoTimeout, upstream.policy,
                WrappedServer::current_request_cancel_context());
            res.status = response.status_code;
            relay_response_headers(response.headers, res);
            res.set_content(response.body, "application/json");
        } catch (const std::exception& e) {
            write_anthropic_error(
                res, kCloudRequestFailed, "cloud request for '" + model + "' failed: " + e.what());
        }
        return;
    }

    // Everything below runs inside the content provider, after the status line
    // is already on the wire. That costs the real status on a non-200 (relayed
    // as an SSE error frame instead) but keeps every blocking wait somewhere
    // sink.is_writable can observe the peer, so a client that disappears cannot
    // strand the upstream transfer.
    ApiRoute::stream_response(
        req, res,
        [upstream = std::move(upstream), model](const std::string&, httplib::DataSink& sink) {
            // Both ends speak Anthropic SSE, so a 200 relays unparsed. A
            // non-200 body is not SSE, so it is diverted and re-emitted as an
            // error event rather than written into the event stream.
            constexpr size_t max_error_body = 64 * 1024;
            int upstream_status = 200;
            std::string error_body;
            std::map<std::string, std::string> response_headers;
            auto emit_error = [&sink, &model](int status, const std::string& message) {
                write_sse_event(sink, "error", anthropic::build_anthropic_error(
                    json{{"message", "cloud request for '" + model + "' " + message}},
                    status));
            };

            try {
                auto result = utils::HttpClient::post_stream(
                    upstream.url, upstream.body,
                    [&](const char* data, size_t length) {
                        if (upstream_status != 200) {
                            if (error_body.size() < max_error_body) {
                                error_body.append(
                                    data,
                                    std::min(length, max_error_body - error_body.size()));
                            }
                            return true;
                        }
                        return sink.write(data, length);
                    },
                    upstream.headers, utils::HttpClient::kNoTimeout,
                    [&upstream_status](int status) { upstream_status = status; },
                    upstream.policy,
                    [&sink]() { return sink.is_writable && !sink.is_writable(); },
                    &response_headers);
                // on_status never fires when the body is empty, so fall back to
                // the code curl always records after the transfer.
                const int status =
                    upstream_status != 200 ? upstream_status : result.status_code;
                if (status != 200) {
                    emit_error(status, "failed with status " + std::to_string(status) +
                                       (error_body.empty() ? "" : ": " + error_body));
                } else if (result.curl_code != 0 && sink.is_writable && sink.is_writable()) {
                    emit_error(502, "stream ended early: " + result.curl_error);
                }
            } catch (const std::exception& e) {
                emit_error(502, std::string("failed: ") + e.what());
            }
            sink.done();
        });
}

json convert_anthropic_to_openai_chat(ServerContext& ctx, const RouteRequest& req,
                                     std::vector<std::string>& warnings) {
    json openai_req;

    std::string model = canonical_model_name(ctx, req.value(gateway::kModel, ""));
    openai_req[model_loading::kModel.name] = model;

    json messages = json::array();

    if (req.has(kSystem)) {
        std::string system_text = join_text_blocks(req.arg(kSystem), warnings, "system");
        if (!system_text.empty()) {
            messages.push_back({{"role", "system"}, {"content", system_text}});
        }
    }

    if (req.has(kMessages) && req.arg(kMessages).is_array()) {
        for (const auto& msg : req.arg(kMessages)) {
            if (!msg.is_object()) {
                add_warning(warnings, "Ignored non-object item in 'messages'");
                continue;
            }

            std::string role = msg.value("role", "user");
            if (role != "user" && role != "assistant" && role != "system") {
                add_warning(warnings, "Unsupported role '" + role + "' mapped to 'user'");
                role = "user";
            }

            if (role == "system") {
                add_warning(warnings, "Ignored 'system' role in messages; use top-level system field");
                continue;
            }

            if (msg.contains("content") && msg["content"].is_string()) {
                messages.push_back({
                    {"role", role},
                    {"content", msg["content"]}
                });
                continue;
            }

            json content_parts = json::array();
            std::vector<std::string> text_parts;
            std::vector<std::string> reasoning_parts;
            bool has_non_text = false;
            json assistant_tool_calls = json::array();
            std::vector<json> tool_result_messages;

            if (msg.contains("content") && msg["content"].is_array()) {
                for (const auto& block : msg["content"]) {
                    if (!block.is_object()) {
                        add_warning(warnings, "Ignored non-object message content block");
                        continue;
                    }

                    std::string type = block.value("type", "");
                    if (type == "text" && block.contains("text") && block["text"].is_string()) {
                        const std::string text = block["text"].get<std::string>();
                        content_parts.push_back({{"type", "text"}, {"text", text}});
                        text_parts.push_back(text);
                        continue;
                    }

                    if (type == "thinking") {
                        if (role != "assistant") {
                            add_warning(warnings, "Ignored thinking block outside assistant role");
                            continue;
                        }
                        if (block.contains("thinking") && block["thinking"].is_string()) {
                            const std::string thinking = block["thinking"].get<std::string>();
                            if (!thinking.empty()) {
                                reasoning_parts.push_back(thinking);
                            }
                        }
                        continue;
                    }

                    if (type == "redacted_thinking") {
                        if (role != "assistant") {
                            add_warning(warnings, "Ignored redacted_thinking block outside assistant role");
                        }
                        continue;
                    }

                    if (type == "image" && block.contains("source") && block["source"].is_object()) {
                        const auto& source = block["source"];
                        std::string source_type = source.value("type", "");
                        std::string media_type = source.value("media_type", "");
                        std::string data = source.value("data", "");

                        if (source_type == "base64" && !media_type.empty() && !data.empty()) {
                            has_non_text = true;
                            content_parts.push_back({
                                {"type", "image_url"},
                                {"image_url", {{"url", "data:" + media_type + ";base64," + data}}}
                            });
                            continue;
                        }

                        add_warning(warnings, "Ignored image block with unsupported source format");
                        continue;
                    }

                    if (type == "tool_use") {
                        if (role != "assistant") {
                            add_warning(warnings, "Ignored tool_use block outside assistant role");
                            continue;
                        }

                        std::string tool_name = block.value("name", "");
                        if (tool_name.empty()) {
                            add_warning(warnings, "Ignored tool_use block missing name");
                            continue;
                        }

                        std::string tool_id = block.value("id", anthropic_message_id());
                        json input_obj = json::object();
                        if (block.contains("input")) {
                            if (block["input"].is_object()) {
                                input_obj = block["input"];
                            } else {
                                add_warning(warnings, "tool_use.input was not an object; wrapped as _value");
                                input_obj = json{{"_value", block["input"]}};
                            }
                        }

                        assistant_tool_calls.push_back({
                            {"id", tool_id},
                            {"type", "function"},
                            {"function", {
                                {"name", tool_name},
                                {"arguments", input_obj.dump()}
                            }}
                        });
                        continue;
                    }

                    if (type == "tool_result") {
                        if (role != "user") {
                            add_warning(warnings, "Ignored tool_result block outside user role");
                            continue;
                        }

                        std::string tool_use_id = block.value("tool_use_id", "");
                        if (tool_use_id.empty()) {
                            add_warning(warnings, "Ignored tool_result block missing tool_use_id");
                            continue;
                        }

                        std::string tool_content = block.contains("content")
                            ? stringify_anthropic_tool_result_content(block["content"], warnings)
                            : std::string();

                        tool_result_messages.push_back({
                            {"role", "tool"},
                            {"tool_call_id", tool_use_id},
                            {"content", tool_content}
                        });
                        continue;
                    }

                    add_warning(warnings, "Ignored unsupported message content block type: " + type);
                }
            } else if (msg.contains("content")) {
                add_warning(warnings, "Ignored message content with unsupported type");
            }

            json openai_msg;
            openai_msg["role"] = role;

            if (!content_parts.empty()) {
                if (!has_non_text) {
                    openai_msg["content"] = join_strings(text_parts);
                } else {
                    openai_msg["content"] = content_parts;
                }
            } else {
                openai_msg["content"] = "";
            }

            if (!assistant_tool_calls.empty()) {
                openai_msg["tool_calls"] = assistant_tool_calls;
            }
            if (!reasoning_parts.empty()) {
                openai_msg["reasoning_content"] = join_strings(reasoning_parts);
            }

            bool has_content = !content_parts.empty();
            bool has_tool_calls = !assistant_tool_calls.empty();
            bool has_reasoning = !reasoning_parts.empty();

            // Anthropic puts tool_result blocks first in a user turn, before any
            // text. The OpenAI tool messages must come right after the assistant
            // tool_calls they answer, so emit them before the user text.
            for (const auto& tool_msg : tool_result_messages) {
                messages.push_back(tool_msg);
            }

            bool is_tool_result_only = (role == "user" && !has_content && !has_tool_calls && !tool_result_messages.empty());
            if (!is_tool_result_only && (role == "assistant" || has_content || has_tool_calls || has_reasoning)) {
                messages.push_back(openai_msg);
            }
        }
    }

    openai_req[openai::chat::kMessages.name] = messages;

    if (req.has(kMaxTokens)) {
        openai_req[openai::chat::kMaxCompletionTokens.name] = req.arg(kMaxTokens);
    }
    if (req.has(generation::kTemperature)) {
        openai_req[generation::kTemperature.name] = req.arg(generation::kTemperature);
    }
    if (req.has(generation::kTopP)) {
        openai_req[generation::kTopP.name] = req.arg(generation::kTopP);
    }
    if (req.has(generation::kTopK)) {
        openai_req[generation::kTopK.name] = req.arg(generation::kTopK);
    }

    if (req.has(kStopSequences)) {
        openai_req[openai::text::kStop.name] = req.arg(kStopSequences);
    }

    if (req.has(kTools) && req.arg(kTools).is_array()) {
        json openai_tools = json::array();
        for (const auto& tool : req.arg(kTools)) {
            if (!tool.is_object() || !tool.contains("name") || !tool["name"].is_string()) {
                add_warning(warnings, "Ignored invalid tool definition in 'tools'");
                continue;
            }

            json parameters = json::object();
            if (tool.contains("input_schema") && tool["input_schema"].is_object()) {
                parameters = tool["input_schema"];
            }

            openai_tools.push_back({
                {"type", "function"},
                {"function", {
                    {"name", tool["name"]},
                    {"description", tool.value("description", "")},
                    {"parameters", parameters}
                }}
            });
        }

        if (!openai_tools.empty()) {
            openai_req[generation::kTools.name] = openai_tools;
        }
    }

    if (req.has(kToolChoice) && req.arg(kToolChoice).is_object()) {
        const auto& tc = req.arg(kToolChoice);
        std::string type = tc.value("type", "auto");
        if (type == "auto") {
            openai_req[openai::chat::kToolChoice.name] = "auto";
        } else if (type == "any") {
            openai_req[openai::chat::kToolChoice.name] = "required";
        } else if (type == "none") {
            openai_req[openai::chat::kToolChoice.name] = "none";
        } else if (type == "tool") {
            std::string name = tc.value("name", "");
            if (name.empty()) {
                add_warning(warnings, "Ignored tool_choice.type=tool without name");
            } else {
                openai_req[openai::chat::kToolChoice.name] = {
                    {"type", "function"},
                    {"function", {{"name", name}}}
                };
            }
        } else {
            add_warning(warnings, "Ignored unsupported tool_choice.type: " + type);
        }
    }

    if (req.has(kOutputConfig) && req.arg(kOutputConfig).is_object()) {
        const auto& output_config = req.arg(kOutputConfig);
        if (output_config.contains("format") && output_config["format"].is_object()) {
            const auto& format = output_config["format"];
            std::string type = format.value("type", "");

            if (type == "json_schema" && format.contains("schema") && format["schema"].is_object()) {
                openai_req[openai::chat::kResponseFormat.name] = {
                    {"type", "json_schema"},
                    {"json_schema", {
                        {"name", "response"},
                        {"schema", format["schema"]}
                    }}
                };
            } else if (type == "json_object") {
                openai_req[openai::chat::kResponseFormat.name] = { {"type", "json_object"} };
            } else {
                add_warning(warnings, "Ignored unsupported output_config.format type: " + type);
            }
        }
    }

    if (req.has(kThinking) && req.arg(kThinking).is_object()) {
        std::string thinking_type = req.arg(kThinking).value("type", "");
        if (thinking_type == "enabled") {
            openai_req[openai::chat::kEnableThinking.name] = true;
        } else if (thinking_type == "disabled") {
            openai_req[openai::chat::kEnableThinking.name] = false;
        } else {
            add_warning(warnings, "Ignored unsupported thinking.type: " + thinking_type);
        }
    }

    if (req.has(kMetadata)) {
        add_warning(warnings, "Ignored 'metadata' field");
    }
    if (req.has(kContextManagement)) {
        add_warning(warnings, "Ignored 'context_management' field");
    }

    openai_req[common::kStream.name] = req.value(common::kStream, false);

    return openai_req;
}

json convert_openai_chat_to_anthropic(const json& openai_response,
                                      const std::string& model,
                                      const std::vector<std::string>& warnings) {
    std::vector<std::string> mutable_warnings = warnings;
    std::string response_text;
    json openai_message = json::object();
    json content_blocks = json::array();
    std::string stop_reason = "end_turn";
    std::string response_id = openai_response.value("id", anthropic_message_id());

    if (openai_response.contains("choices") && openai_response["choices"].is_array() &&
        !openai_response["choices"].empty()) {
        const auto& choice = openai_response["choices"][0];
        stop_reason = anthropic_stop_reason(choice);

        if (choice.contains("message") && choice["message"].is_object()) {
            openai_message = choice["message"];
            const auto& message = openai_message;
            if (message.contains("content") && message["content"].is_string()) {
                response_text = message["content"].get<std::string>();
            } else if (message.contains("content") && message["content"].is_array()) {
                std::vector<std::string> text_blocks;
                for (const auto& block : message["content"]) {
                    if (block.is_object() && block.value("type", "") == "text" &&
                        block.contains("text") && block["text"].is_string()) {
                        text_blocks.push_back(block["text"].get<std::string>());
                    }
                }
                response_text = join_strings(text_blocks);
            }

            if (message.contains("tool_calls") && message["tool_calls"].is_array()) {
                for (const auto& tool_call : message["tool_calls"]) {
                    if (!tool_call.is_object()) {
                        continue;
                    }

                    std::string tool_id = tool_call.value("id", anthropic_message_id());
                    std::string tool_name;
                    if (tool_call.contains("function") && tool_call["function"].is_object()) {
                        tool_name = tool_call["function"].value("name", "");
                    }
                    if (tool_name.empty()) {
                        add_warning(mutable_warnings, "Encountered tool_call without function name");
                        continue;
                    }

                    content_blocks.push_back({
                        {"type", "tool_use"},
                        {"id", tool_id},
                        {"name", tool_name},
                        {"input", parse_openai_tool_arguments(tool_call, mutable_warnings)}
                    });
                }
            }
        }
    }

    anthropic::populate_anthropic_content_blocks(openai_message, response_text, content_blocks);

    if (stop_reason == "end_turn") {
        for (const auto& block : content_blocks) {
            if (block.is_object() && block.value("type", "") == "tool_use") {
                stop_reason = "tool_use";
                break;
            }
        }
    }

    int input_tokens = 0;
    int output_tokens = 0;
    if (openai_response.contains("usage") && openai_response["usage"].is_object()) {
        const auto& usage = openai_response["usage"];
        input_tokens = usage.value("prompt_tokens", 0);
        output_tokens = usage.value("completion_tokens", 0);
    }

    json anthropic_res = {
        {"id", response_id},
        {"type", "message"},
        {"role", "assistant"},
        {"model", model},
        {"content", content_blocks},
        {"stop_reason", stop_reason},
        {"stop_sequence", nullptr},
        {"usage", {
            {"input_tokens", input_tokens},
            {"output_tokens", output_tokens}
        }}
    };

    if (!mutable_warnings.empty()) {
        anthropic_res["warnings"] = mutable_warnings;
    }

    return anthropic_res;
}

class MessagesRoute : public ApiRoute {
public:
    using ApiRoute::ApiRoute;

    RouteSpec spec() const override {
        RouteSpec s;
        s.id = "anthropic.messages";
        s.methods = {"POST"};
        s.paths = {"/v1/messages"};
        s.prefixes = Prefixes::Root;
        s.summary = "Generate the next assistant message";
        s.description =
            "Generates the next assistant message for a conversation in the Anthropic Messages "
            "format.";
        s.notes = {
            "Lemonade runs the request as an OpenAI chat completion and converts both ways. Some "
            "values it cannot convert, such as an unsupported content block type or `metadata`, "
            "are ignored and reported in the `X-Lemonade-Warning` header (joined with ` | `) and "
            "in a `warnings` array. Unknown fields are ignored "
            "without a warning. A "
            "cloud provider registered with `--wire-format anthropic` is relayed unconverted, so "
            "nothing is dropped; see [Cloud "
            "Offload](../guide/configuration/cloud.md#providers-that-speak-the-anthropic-messages-format).",
            "Errors use Anthropic's shape, `{\"type\": \"error\", \"error\": {\"type\", "
            "\"message\"}}`.",
        };
        s.args = {
            gateway::kModel, kMessages, kSystem, kMaxTokens, generation::kTemperature,
            generation::kTopP, generation::kTopK, kStopSequences, common::kStream, kTools,
            kToolChoice, kOutputConfig, kThinking, kMetadata, kContextManagement,
            model_loading::kCtxSize, kBeta
        };

        RouteResponse message;
        message.format = ResponseFormat::Json;
        message.schema = ordered_json::parse(R"({
            "type": "object",
            "required": ["id", "type", "role", "model", "content", "stop_reason", "usage"],
            "properties": {
                "id": {"type": "string", "description": "The message's ID."},
                "type": {"const": "message", "description": "Always `message`."},
                "role": {"const": "assistant", "description": "Always `assistant`."},
                "model": {"type": "string", "description": "The model that generated the message."},
                "content": {"type": "array", "description": "The message's content blocks.", "items": {
                    "type": "object",
                    "required": ["type"],
                    "properties": {
                        "type": {"type": "string", "description": "`text`, `thinking` or `tool_use`. A relayed provider can add its own block types, such as `redacted_thinking`."},
                        "text": {"type": "string", "description": "In a `text` block: the text."},
                        "thinking": {"type": "string", "description": "In a `thinking` block: the reasoning text."},
                        "signature": {"type": "string", "description": "In a `thinking` block: the signature (empty for converted local responses)."},
                        "id": {"type": "string", "description": "In a `tool_use` block: the tool call's ID."},
                        "name": {"type": "string", "description": "In a `tool_use` block: the tool's name."},
                        "input": {"type": "object", "description": "In a `tool_use` block: the call's arguments."}
                    }
                }},
                "stop_reason": {"type": "string", "description": "`end_turn`, `max_tokens` or `tool_use`."},
                "stop_sequence": {"type": ["string", "null"], "description": "The stop sequence that ended the message; always `null` for local models."},
                "usage": {
                    "type": "object",
                    "description": "Token counts.",
                    "properties": {
                        "input_tokens": {"type": "integer", "description": "Prompt tokens."},
                        "output_tokens": {"type": "integer", "description": "Generated tokens."}
                    }
                },
                "warnings": {"type": "array", "items": {"type": "string"}, "description": "What Lemonade ignored or changed while converting; present only when there is something to report."}
            }
        })");

        RouteResponse stream;
        stream.format = ResponseFormat::EventStream;
        stream.schema = ordered_json::parse(R"({
            "type": "object",
            "required": ["type"],
            "properties": {
                "type": {"type": "string", "description": "Matches the event's name: `message_start`, `content_block_start`, `content_block_delta`, `content_block_stop`, `message_delta`, `message_stop` or `error`. A `ping` can be sent while content is buffered, during prompt processing, or by a relayed provider."},
                "message": {"type": "object", "description": "In `message_start`: the message, with empty `content` and zero `usage`."},
                "index": {"type": "integer", "description": "In `content_block_start`, `content_block_delta` and `content_block_stop`: the block's position in the message's `content`."},
                "content_block": {"type": "object", "description": "In `content_block_start`: the block, with empty `text`, `thinking` or `input`."},
                "delta": {"type": "object", "description": "In `content_block_delta`: `text_delta` text, `thinking_delta` reasoning, `signature_delta` signature or `input_json_delta` partial JSON. In `message_delta`: the `stop_reason` and `stop_sequence`."},
                "usage": {"type": "object", "description": "In `message_delta`: token counts. Both are `0` when the backend's stream carries no usage, as with llama.cpp."},
                "warnings": {"type": "array", "items": {"type": "string"}, "description": "In `message_delta`: what Lemonade ignored while converting; present only when there is something to report."},
                "error": {"type": "object", "description": "In `error`, sent when the backend or provider fails after the stream started: the error's `type` and `message`."}
            }
        })");

        s.responses = {message, stream};

        RouteExample message_example;
        message_example.name = "non-streaming";
        message_example.format = ResponseFormat::Json;
        message_example.args = ordered_json::parse(R"({
            "model": "Qwen3-0.6B-GGUF",
            "max_tokens": 64,
            "temperature": 0,
            "messages": [{"role": "user", "content": "What is the capital of France? /no_think"}]
        })");

        RouteExample stream_example;
        stream_example.name = "streaming";
        stream_example.format = ResponseFormat::EventStream;
        stream_example.args = ordered_json::parse(R"({
            "model": "Qwen3-0.6B-GGUF",
            "max_tokens": 64,
            "temperature": 0,
            "messages": [{"role": "user", "content": "What is the capital of France? /no_think"}],
            "stream": true
        })");

        s.examples = {message_example, stream_example};
        s.errors = join_errors({{kBodyNotJson, kArgMissing, kArgInvalid}, gateway_load_errors(),
                                {kProviderNoBaseUrl, kProviderNoApiKey, kProviderInsecureHttp,
                                 kCloudModelNoCheckpoint, kCloudRequestFailed, kBackendError,
                                 ApiRoute::kUnexpectedException}});
        s.error_format = ErrorFormat::Anthropic;
        s.request_format = RequestFormat::Json;
        return s;
    }

    void handle(RouteRequest& req, httplib::Response& res) override {
        try {
            std::vector<std::string> warnings;

            std::string model = canonical_model_name(ctx_, req.arg(gateway::kModel).get<std::string>());

            if (req.has(kBeta)) {
                std::string beta_value = req.arg(kBeta).get<std::string>();
                if (beta_value != "true") {
                    add_warning(warnings, "Ignored unsupported beta query value: " + beta_value);
                }
            }

            auto emit_warning_header = [&res, &warnings]() {
                if (warnings.empty()) return;
                const std::string joined = join_strings(warnings, " | ");
                res.set_header("X-Lemonade-Warning", joined);
                std::cerr << "[OllamaApi] Anthropic compatibility warnings: " << joined << std::endl;
            };

            // Relaying verbatim keeps thinking blocks, tool use, and cache control
            // intact. No router slot is taken — there is no local resource to hold.
            auto match = resolve_anthropic_upstream(ctx_.model_manager, model, req);
            if (match.claimed) {
                emit_warning_header();
                if (!match.upstream) {
                    write_anthropic_error(res, *match.error, match.error_message);
                    return;
                }
                forward_anthropic_upstream(std::move(*match.upstream),
                                           req.value(common::kStream, false), model, req, res);
                return;
            }

            auto openai_req = convert_anthropic_to_openai_chat(ctx_, req, warnings);

            if (!gateway_ensure_loaded(*ctx_.model_loader, model,
                                       gateway_load_options(nullptr, req.arg(model_loading::kCtxSize)),
                                       ErrorFormat::Anthropic, res)) {
                return;
            }

            bool stream = openai_req.value(common::kStream.name, false);
            emit_warning_header();

            if (stream) {
                openai_req[common::kStream.name] = true;
                req.body = openai_req;
                Router* router = ctx_.router;
                stream_response(req, res, [router, model, warnings](const std::string& openai_body,
                                                                    httplib::DataSink& sink) {
                    stream_openai_sse_to_anthropic_sse(openai_body, sink, model, warnings,
                        [router](const std::string& body, httplib::DataSink& s) {
                            router->chat_completion_stream(body, s);
                        });
                });
                return;
            }

            openai_req[common::kStream.name] = false;
            auto openai_response = ctx_.router->chat_completion(openai_req);
            if (set_anthropic_backend_error_response(openai_response, res)) {
                return;
            }

            auto anthropic_response = convert_openai_chat_to_anthropic(openai_response, model, warnings);
            res.set_content(anthropic_response.dump(), "application/json");

        } catch (const std::exception& e) {
            std::cerr << "[OllamaApi] Error in /v1/messages: " << e.what() << std::endl;
            write_anthropic_error(res, ApiRoute::kUnexpectedException, e.what());
        }
    }
};

} // namespace

std::unique_ptr<ApiRoute> make_anthropic_messages_route(ServerContext& ctx) {
    return std::make_unique<MessagesRoute>(ctx);
}

} // namespace lemon
