#pragma once

#include <string>

#include "lemon/wrapped_server.h"

namespace lemon {
namespace backends {

// A backend whose child serves the OpenAI API under the name it was started
// with (--served-model-name). The child answers 404 to any other name, and
// clients may use the public ID (without the "user." prefix), so every
// request is renamed to the canonical model name before it is forwarded.
class OpenAIProxyServer : public WrappedServer {
public:
    using WrappedServer::WrappedServer;

    json chat_completion(const json& request) override;
    json completion(const json& request) override;
    json responses(const json& request) override;

    void forward_streaming_request(const std::string& endpoint,
                                   const std::string& request_body,
                                   httplib::DataSink& sink,
                                   bool sse = true,
                                   long timeout_seconds = utils::HttpClient::kNoTimeout,
                                   TelemetryCallback telemetry_callback = nullptr) override;

protected:
    virtual json prepare_completion_request(const json& request) { return request; }
    // Whether SSE completion streams ask the child for a final usage chunk.
    virtual bool stream_usage() const { return false; }

    json with_served_model_name(const json& request) const;
};

}  // namespace backends
}  // namespace lemon
