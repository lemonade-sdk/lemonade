#include "lemon/backends/openai_proxy_server.h"

#include <exception>
#include <utility>

namespace lemon {
namespace backends {

json OpenAIProxyServer::with_served_model_name(const json& request) const {
    json modified = request;
    modified["model"] = get_model_name();
    return modified;
}

json OpenAIProxyServer::chat_completion(const json& request) {
    return forward_request("/v1/chat/completions",
                           prepare_completion_request(with_served_model_name(request)));
}

json OpenAIProxyServer::completion(const json& request) {
    return forward_request("/v1/completions",
                           prepare_completion_request(with_served_model_name(request)));
}

json OpenAIProxyServer::responses(const json& request) {
    return forward_request("/v1/responses", with_served_model_name(request));
}

void OpenAIProxyServer::forward_streaming_request(const std::string& endpoint,
                                                  const std::string& request_body,
                                                  httplib::DataSink& sink,
                                                  bool sse,
                                                  long timeout_seconds,
                                                  TelemetryCallback telemetry_callback) {
    std::string body = request_body;
    try {
        json request = with_served_model_name(json::parse(request_body));
        body = request.dump();
        if (sse && (endpoint == "/v1/chat/completions" || endpoint == "/v1/completions")) {
            request = prepare_completion_request(request);
            if (stream_usage()) {
                json& stream_options = request["stream_options"];
                if (!stream_options.is_object()) {
                    stream_options = json::object();
                }
                stream_options["include_usage"] = true;
            }
            body = request.dump();
        }
    } catch (const std::exception&) {
        // Forward the request as far as it was prepared; the child reports a
        // malformed body itself.
    }
    WrappedServer::forward_streaming_request(endpoint, body, sink, sse, timeout_seconds,
                                             std::move(telemetry_callback));
}

}  // namespace backends
}  // namespace lemon
