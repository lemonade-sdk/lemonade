#include "configured_cloud_flm_loom_runtime_internal.h"

#include "lemon/audio_types.h"
#include "lemon/backend_manager.h"
#include "lemon/backends/cloud/cloud_server.h"
#include "lemon/backends/fastflowlm/fastflowlm_models.h"
#include "lemon/backends/fastflowlm/fastflowlm_server.h"
#include "lemon/backends/fastflowlm/flm_arg_resolver.h"
#include "lemon/backends/fastflowlm/flm_output_log.h"
#include "lemon/backends/loom/loom_bundle.h"
#include "lemon/backends/systemone_classify.h"
#include "lemon/chat_context.h"
#include "lemon/error_types.h"
#include "lemon/model_manager.h"
#include "lemon/parallel_requests.h"
#include "lemon/reasoning_efforts.h"
#include "lemon/runtime_config.h"
#include "lemon/utils/aixlog.hpp"
#include "lemon/utils/audio_mime.h"
#include "lemon/utils/http_client.h"
#include "lemon/utils/json_utils.h"
#include "lemon/utils/process_manager.h"
#include "lemon/utils/session_utils.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstring>
#include <curl/curl.h>
#include <filesystem>
#include <iostream>
#include <stdexcept>
#include <string_view>
#include <thread>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#else
#include <sys/wait.h>
#endif

namespace lemon::backends::runtime {
namespace {

const std::string k_driver_install_url = "https://lemonade-server.ai/driver_install.html";
constexpr long k_loom_bundle_timeout_seconds = 3600;

struct ResolvedCloudCreds {
    std::string api_key;
    std::string base_url;
    CloudProviderRegistry::AuthHeader auth_header;
    bool insecure_http_blocked = false;
    utils::HttpSecurityPolicy policy = utils::HttpSecurityPolicy::ExternalHttpsOnly;
};

ResolvedCloudCreds resolve_cloud_creds(const CloudState& state) {
    ResolvedCloudCreds creds;
    if (state.registry == nullptr) return creds;
    creds.api_key = state.registry->resolve_key(state.provider);
    creds.base_url = state.registry->base_url_for(state.provider);
    creds.auth_header = state.registry->auth_header_for(state.provider);
    while (!creds.base_url.empty() && creds.base_url.back() == '/') creds.base_url.pop_back();
    const bool allow_insecure_http = state.registry->allow_insecure_http_for(state.provider);
    creds.policy = cloud::discovery_policy(creds.base_url, allow_insecure_http);
    if (!creds.api_key.empty() &&
        CloudProviderRegistry::is_http_base_url(creds.base_url) &&
        !allow_insecure_http) {
        creds.insecure_http_blocked = true;
    }
    return creds;
}

bool cloud_wire_format_mismatch(const CloudState& state) {
    return state.registry != nullptr && state.registry->wire_format_for(state.provider) != "openai";
}

std::string cloud_wire_format_message(const CloudState& state) {
    const std::string wf = state.registry->wire_format_for(state.provider);
    return "Cloud provider '" + state.provider + "' speaks the '" + wf +
           "' wire format, which this endpoint does not serve. Send " + wf +
           "-shaped requests to POST /v1/messages instead.";
}

json cloud_wire_format_error(const CloudState& state) {
    return ErrorResponse::create(
        cloud_wire_format_message(state),
        ErrorType::UNSUPPORTED_OPERATION,
        {{"provider", state.provider},
         {"wire_format", state.registry->wire_format_for(state.provider)}});
}

json cloud_missing_creds_error(const CloudState& state) {
    const std::string env_name = CloudProviderRegistry::env_var_name(state.provider);
    const bool installed = state.registry != nullptr && state.registry->is_installed(state.provider);
    const std::string msg = !installed
        ? "Cloud provider '" + state.provider + "' is not installed. POST /v1/install with {\"backend\":\"cloud\",\"provider\":\"" +
              state.provider + "\",\"base_url\":\"https://...\"} first."
        : "No API key for cloud provider '" + state.provider + "'. Set the " + env_name +
              " env var or POST /v1/cloud/auth with {\"provider\":\"" + state.provider + "\",\"api_key\":\"...\"}.";
    return ErrorResponse::create(msg, ErrorType::BACKEND_ERROR, {{"provider", state.provider}});
}

std::string cloud_missing_creds_sse(const CloudState& state) {
    const std::string env_name = CloudProviderRegistry::env_var_name(state.provider);
    const bool installed = state.registry != nullptr && state.registry->is_installed(state.provider);
    const std::string msg = !installed
        ? "Cloud provider '" + state.provider + "' is not installed."
        : "No API key for cloud provider '" + state.provider + "'. Set " + env_name + " or POST /v1/cloud/auth.";
    json err = {{"error", {{"message", msg}, {"type", "backend_error"}, {"provider", state.provider}}}};
    return "data: " + err.dump() + "\n\n";
}

json cloud_insecure_http_error(const CloudState& state) {
    const std::string msg =
        "Cloud provider '" + state.provider + "' uses http:// with an API key. "
        "Reinstall or re-authenticate with allow_insecure_http=true to opt in.";
    return ErrorResponse::create(msg, ErrorType::BACKEND_ERROR,
                                 {{"provider", state.provider}, {"code", "insecure_http_requires_opt_in"}});
}

std::string cloud_insecure_http_sse(const CloudState& state) {
    const std::string msg =
        "Cloud provider '" + state.provider + "' uses http:// with an API key. "
        "Reinstall or re-authenticate with allow_insecure_http=true to opt in.";
    json err = {{"error", {{"message", msg}, {"type", "backend_error"},
                           {"provider", state.provider}, {"code", "insecure_http_requires_opt_in"}}}};
    return "data: " + err.dump() + "\n\n";
}

json rewrite_cloud_model(const CloudState& state, const json& request) {
    json modified = request;
    modified["model"] = state.upstream_model;
    utils::JsonUtils::add_legacy_max_tokens_alias(modified);
    return modified;
}

bool flm_serves_text(ModelType type) {
    return type != ModelType::TRANSCRIPTION && type != ModelType::EMBEDDING && type != ModelType::CLASSIFICATION;
}

json flm_unsupported_decision(const std::string& operation, const std::string& model_name) {
    return ErrorResponse::from_exception(UnsupportedOperationException(
        operation, "FLM model '" + model_name + "', which is not a d3 decision model"));
}

nlohmann::ordered_json flm_decide(const FlmBridge& bridge, const nlohmann::ordered_json& body) {
    nlohmann::ordered_json response = bridge.forward_ordered("/v1/systemone", body, utils::HttpClient::kNoTimeout);
    if (response.contains("error")) return response;
    if (const auto refusal = systemone::context_length_refusal(json(response))) {
        return nlohmann::ordered_json(*refusal);
    }
    systemone::set_answers_truncated(response, false);
    return response;
}

void flm_pull_checkpoint(const std::string& flm_path, const std::string& checkpoint,
                         bool do_not_upgrade, RegistryId source, bool debug) {
    LOG(INFO, "FastFlowLM") << "Pulling model with FLM: " << checkpoint << std::endl;
    if (flm_path.empty()) throw std::runtime_error("FLM not found");
    const std::vector<std::string> args = fastflowlm::flm_pull_arguments(checkpoint, do_not_upgrade, source);
    LOG(INFO, "ProcessManager") << "Starting process: \"" << flm_path << "\"";
    for (const auto& arg : args) LOG(INFO, "ProcessManager") << " \"" << arg << "\"";
    LOG(INFO, "ProcessManager") << std::endl;

    auto handle = utils::ProcessManager::start_process(flm_path, args, "", debug);
    const int timeout_seconds = 300;
    LOG(INFO, "FastFlowLM") << "Waiting for model download to complete..." << std::endl;
    bool completed = false;
    int exit_code = -1;

#ifdef _WIN32
    const DWORD wait_result = WaitForSingleObject(handle.handle, timeout_seconds * 1000);
    if (wait_result == WAIT_OBJECT_0) {
        DWORD win_exit_code = 0;
        GetExitCodeProcess(handle.handle, &win_exit_code);
        exit_code = static_cast<int>(win_exit_code);
        completed = true;
    }
#else
    for (int i = 0; i < timeout_seconds * 10; ++i) {
        int status = 0;
        const pid_t result = waitpid(handle.pid, &status, WNOHANG);
        if (result > 0) {
            exit_code = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
            completed = true;
            break;
        } else if (result < 0) {
            completed = true;
            exit_code = -1;
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        if (i % 50 == 0 && i > 0) {
            LOG(INFO, "FastFlowLM") << "Still downloading... (" << (i / 10) << "s elapsed)" << std::endl;
        }
    }
#endif
    if (!completed) {
        utils::ProcessManager::stop_process(handle);
        throw std::runtime_error("FLM pull timed out after " + std::to_string(timeout_seconds) + " seconds");
    }
    if (exit_code != 0) {
        LOG(ERROR, "FastFlowLM") << "FLM pull failed with exit code: " << exit_code << std::endl;
        throw std::runtime_error("FLM pull failed with exit code: " + std::to_string(exit_code));
    }
    LOG(INFO, "FastFlowLM") << "Model pull completed successfully" << std::endl;
}

json get_loopback_json(int port, const std::string& path) {
    const auto response = utils::HttpClient::get("http://127.0.0.1:" + std::to_string(port) + path,
                                                 {}, 5, utils::HttpSecurityPolicy::TrustedLoopback);
    if (response.status_code != 200) return json();
    return json::parse(response.body, nullptr, false);
}

}

void cloud_load(CloudState& state, const std::string& model_name, const ModelInfo& model_info) {
    LOG(INFO, "Cloud") << "Loading cloud model: " << model_name << std::endl;
    if (model_info.cloud_provider.empty()) {
        throw std::runtime_error(
            "Cloud model '" + model_name + "' is missing the 'cloud_provider' field in its registry entry");
    }
    if (model_info.checkpoint().empty()) {
        throw std::runtime_error(
            "Cloud model '" + model_name + "' is missing the 'checkpoint' field (provider's upstream model id)");
    }
    if (state.provider.empty()) state.provider = model_info.cloud_provider;
    state.upstream_model = model_info.checkpoint();
    LOG(INFO, "Cloud") << "Cloud provider: " << state.provider
                       << ", upstream model: " << state.upstream_model << std::endl;
    state.loaded = true;
}

void cloud_unload(CloudState& state, const std::string& model_name) {
    if (state.loaded) {
        LOG(INFO, "Cloud") << "Unloading cloud model: " << model_name << std::endl;
    }
    state.loaded = false;
}

json cloud_completion(const CloudState& state, const std::string& server_name, const std::string& path,
                      const json& request, const utils::RequestCancelToken& cancel) {
    if (cloud_wire_format_mismatch(state)) return cloud_wire_format_error(state);
    if (!state.loaded) return ErrorResponse::from_exception(ModelNotLoadedException(server_name));
    const auto creds = resolve_cloud_creds(state);
    if (creds.insecure_http_blocked) return cloud_insecure_http_error(state);
    if (creds.api_key.empty() || creds.base_url.empty()) return cloud_missing_creds_error(state);

    const json modified = rewrite_cloud_model(state, request);
    const std::string url = cloud::upstream_url(creds.base_url, path);
    auto headers = cloud::upstream_headers(creds.auth_header, creds.api_key, "openai");
    session::apply_forwardable_session(headers);

    if (cancel.cancelled()) {
        LOG(WARNING, "CloudServer") << "Client request already cancelled before forwarding cloud request; aborting." << std::endl;
        return ErrorResponse::create("Request cancelled by client", ErrorType::INVALID_REQUEST);
    }

    try {
        const auto response = utils::HttpClient::post(url, modified.dump(), headers, utils::HttpClient::kNoTimeout, creds.policy, cancel);
        if (response.status_code == 200) return json::parse(response.body);
        json error_details;
        try { error_details = json::parse(response.body); } catch (...) { error_details = response.body; }
        return ErrorResponse::create("cloud (" + state.provider + ") request failed", ErrorType::BACKEND_ERROR,
                                     {{"status_code", response.status_code}, {"response", error_details}});
    } catch (const utils::HttpClientCancellationException& e) {
        LOG(WARNING, "CloudServer") << "Cloud request aborted due to client disconnect: " << e.what() << std::endl;
        return ErrorResponse::create("Request cancelled by client", ErrorType::INVALID_REQUEST);
    } catch (const std::exception& e) {
        return ErrorResponse::from_exception(NetworkException(e.what()));
    }
}

json cloud_responses(const CloudState& state) {
    return ErrorResponse::from_exception(UnsupportedOperationException("Responses API", "cloud (" + state.provider + ")"));
}

void cloud_stream(const CloudState& state, const std::string& endpoint, const std::string& request_body,
                  httplib::DataSink& sink, bool sse, long timeout_seconds,
                  WrappedServer::TelemetryCallback telemetry_callback) {
    auto error_telemetry = [](const std::string& message) {
        StreamingProxy::TelemetryData telemetry;
        telemetry.error_message = message;
        return telemetry;
    };
    auto sse_error = [](const std::string& message, const std::string& type, const json& extra = json::object()) {
        json err = {{"error", {{"message", message}, {"type", type}}}};
        for (const auto& [k, v] : extra.items()) err["error"][k] = v;
        return "data: " + err.dump() + "\n\n";
    };

    if (!state.loaded) {
        const std::string error_msg = sse_error("Cloud model not loaded", "model_not_loaded");
        sink.write(error_msg.c_str(), error_msg.size());
        sink.done();
        if (telemetry_callback) telemetry_callback(error_telemetry("Cloud model not loaded"));
        return;
    }

    if (cloud_wire_format_mismatch(state)) {
        const std::string message = cloud_wire_format_message(state);
        const std::string error_msg = sse_error(
            message, ErrorType::UNSUPPORTED_OPERATION,
            {{"provider", state.provider}, {"wire_format", state.registry->wire_format_for(state.provider)}});
        sink.write(error_msg.c_str(), error_msg.size());
        sink.done();
        if (telemetry_callback) telemetry_callback(error_telemetry(message));
        return;
    }

    std::string suffix = endpoint;
    const std::string v1_prefix = "/v1";
    if (suffix.rfind(v1_prefix, 0) == 0) suffix = suffix.substr(v1_prefix.size());

    std::string forwarded_body = request_body;
    bool injected_usage = false;
    try {
        json req = json::parse(request_body);
        req["model"] = state.upstream_model;
        utils::JsonUtils::add_legacy_max_tokens_alias(req);
        if (sse && (suffix == "/chat/completions" || suffix == "/completions")) {
            json& stream_options = req["stream_options"];
            if (!stream_options.is_object()) stream_options = json::object();
            if (!stream_options.value("include_usage", false)) {
                stream_options["include_usage"] = true;
                injected_usage = true;
            }
        }
        forwarded_body = req.dump();
    } catch (const json::exception&) {
    }

    const auto creds = resolve_cloud_creds(state);
    if (creds.insecure_http_blocked) {
        const std::string error_msg = cloud_insecure_http_sse(state);
        sink.write(error_msg.c_str(), error_msg.size());
        sink.done();
        return;
    }
    if (creds.api_key.empty() || creds.base_url.empty()) {
        const std::string error_msg = cloud_missing_creds_sse(state);
        sink.write(error_msg.c_str(), error_msg.size());
        sink.done();
        if (telemetry_callback) telemetry_callback(error_telemetry("Missing API credentials"));
        return;
    }

    const std::string url = cloud::upstream_url(creds.base_url, endpoint);
    auto headers = cloud::upstream_headers(creds.auth_header, creds.api_key, "openai");
    session::apply_forwardable_session(headers);

    try {
        if (sse) {
            std::string body_buffer;
            bool has_done_marker = false;
            bool streaming_mode = false;
            bool first_chunk = true;
            StreamingProxy::TelemetryData telemetry;
            double time_to_first_token = 0.0;
            const auto start_time = std::chrono::steady_clock::now();
            std::string sse_line_buffer;

            auto process_cloud_line = [&](const std::string& line) {
                std::string json_str;
                if (line.find("data: ") == 0) json_str = line.substr(6);
                if (!json_str.empty() && json_str != "[DONE]") {
                    try {
                        const int chunks_before = telemetry.output_chunks;
                        StreamingProxy::accumulate_telemetry(json::parse(json_str), telemetry);
                        if (chunks_before == 0 && telemetry.output_chunks > 0) {
                            time_to_first_token = std::chrono::duration<double>(
                                std::chrono::steady_clock::now() - start_time).count();
                        }
                    } catch (...) {}
                }
            };

            auto is_usage_only_frame = [](const std::string& line) {
                if (line.rfind("data: ", 0) != 0) return false;
                const std::string json_str = line.substr(6);
                if (json_str == "[DONE]") return false;
                try {
                    const auto chunk = json::parse(json_str);
                    if (!chunk.is_object() || !chunk.contains("usage") || chunk["usage"].is_null()) return false;
                    if (!chunk.contains("choices")) return true;
                    return chunk["choices"].is_array() && chunk["choices"].empty();
                } catch (...) {
                    return false;
                }
            };

            const auto result = utils::HttpClient::post_stream(
                url, forwarded_body,
                [&](const char* data, size_t length) -> bool {
                    if (length == 0) return true;
                    if (first_chunk) {
                        first_chunk = false;
                        size_t i = 0;
                        while (i < length && std::isspace(static_cast<unsigned char>(data[i]))) ++i;
                        if (i < length && (data[i] == 'd' || data[i] == ':')) streaming_mode = true;
                    }
                    if (streaming_mode) {
                        if (std::string_view(data, length).find("[DONE]") != std::string_view::npos) {
                            has_done_marker = true;
                        }
                        if (!injected_usage) {
                            sse_line_buffer.append(data, length);
                            StreamingProxy::process_sse_lines(sse_line_buffer, process_cloud_line);
                            return sink.write(data, length);
                        }
                        bool client_ok = true;
                        sse_line_buffer.append(data, length);
                        StreamingProxy::process_sse_lines(sse_line_buffer, [&](const std::string& line) {
                            process_cloud_line(line);
                            if (is_usage_only_frame(line)) return;
                            const std::string out = line + "\n";
                            if (!sink.write(out.data(), out.size())) client_ok = false;
                        });
                        return client_ok;
                    }
                    body_buffer.append(data, length);
                    return true;
                },
                headers, timeout_seconds, nullptr, creds.policy,
                [&sink]() { return sink.is_writable && !sink.is_writable(); });

            if (result.curl_code != CURLE_OK) {
                if (result.curl_code == CURLE_WRITE_ERROR || result.curl_code == CURLE_ABORTED_BY_CALLBACK) {
                    LOG(WARNING, "Cloud") << "Client disconnected during stream: CURL error: " << result.curl_error << std::endl;
                    if (telemetry_callback) {
                        telemetry.error_message = "Client disconnected during stream";
                        telemetry.client_disconnected = true;
                        telemetry_callback(telemetry);
                    }
                    return;
                } else if (result.curl_code == CURLE_PARTIAL_FILE || result.curl_code == CURLE_RECV_ERROR) {
                    if (!has_done_marker) {
                        throw std::runtime_error("backend connection failed during SSE stream before DONE: CURL error: " + result.curl_error);
                    }
                } else {
                    throw std::runtime_error("SSE stream failed: CURL error: " + result.curl_error);
                }
            }

            if (result.status_code != 200) {
                LOG(ERROR, "Cloud") << "Provider returned status " << result.status_code
                                    << ", body: " << body_buffer.substr(0, 200) << std::endl;
                const std::string error_msg = sse_error(
                    "cloud (" + state.provider + ") request failed", "backend_error",
                    {{"status_code", result.status_code}});
                sink.write(error_msg.c_str(), error_msg.size());
                sink.done();
                if (telemetry_callback) {
                    telemetry_callback(error_telemetry(
                        "cloud (" + state.provider + ") request failed with status " + std::to_string(result.status_code)));
                }
                return;
            }

            if (injected_usage && !sse_line_buffer.empty()) {
                process_cloud_line(sse_line_buffer);
                if (!is_usage_only_frame(sse_line_buffer)) {
                    sink.write(sse_line_buffer.data(), sse_line_buffer.size());
                }
                sse_line_buffer.clear();
            }
            if (!body_buffer.empty()) sink.write(body_buffer.data(), body_buffer.size());
            if (!has_done_marker) {
                const char* done_marker = "data: [DONE]\n\n";
                sink.write(done_marker, std::strlen(done_marker));
            }
            sink.done();

            if (telemetry_callback) {
                if (telemetry.output_tokens > 0 && time_to_first_token > 0.0) {
                    const double duration = std::chrono::duration<double>(std::chrono::steady_clock::now() - start_time).count();
                    const double generation_duration = duration - time_to_first_token;
                    if (generation_duration > 0.0) {
                        telemetry.tokens_per_second = telemetry.output_tokens / generation_duration;
                    }
                }
                telemetry.time_to_first_token = time_to_first_token;
                telemetry_callback(telemetry);
            }
        } else {
            const utils::HttpResponse result = utils::HttpClient::post_stream(
                url, forwarded_body,
                [&sink](const char* data, size_t length) { return sink.write(data, length); },
                headers, timeout_seconds, nullptr, creds.policy,
                [&sink]() { return sink.is_writable && !sink.is_writable(); });
            if (result.curl_code != CURLE_OK) {
                if (result.curl_code == CURLE_WRITE_ERROR || result.curl_code == CURLE_ABORTED_BY_CALLBACK) {
                    LOG(WARNING, "Cloud") << "Client disconnected during stream: CURL error: " << result.curl_error << std::endl;
                    if (telemetry_callback) {
                        auto telemetry = error_telemetry("Client disconnected during stream");
                        telemetry.client_disconnected = true;
                        telemetry_callback(telemetry);
                    }
                    return;
                }
                throw std::runtime_error("Request failed: CURL error: " + result.curl_error);
            }
            if (result.status_code != 200) {
                LOG(ERROR, "Cloud") << "Provider returned status " << result.status_code << std::endl;
                if (telemetry_callback) telemetry_callback(error_telemetry("status_code " + std::to_string(result.status_code)));
            } else if (telemetry_callback) {
                telemetry_callback(StreamingProxy::TelemetryData{});
            }
            sink.done();
        }
    } catch (const std::exception& e) {
        LOG(ERROR, "Cloud") << "Streaming request failed: " << e.what() << std::endl;
        if (telemetry_callback) telemetry_callback(error_telemetry(e.what()));
        try {
            const std::string error_msg = sse_error(e.what(), "streaming_error");
            sink.write(error_msg.c_str(), error_msg.size());
            sink.done();
        } catch (...) {}
    }
}

PreparedProfileLaunch prepare_flm_launch(const ProfileLaunchRequest& req, ModelType model_type, bool do_not_upgrade) {
    LOG(INFO, "FastFlowLM") << "Loading model: " << req.model_name << std::endl;
    const int ctx_size = req.options.get_option("ctx_size");
    const std::string flm_args = req.options.get_option("flm_args");
    const FLMArgResolution flm_arg_resolution = resolve_flm_args(flm_args, ctx_size);
    std::cout << "[FastFlowLM] Options: ctx_size=" << ctx_size << std::endl;

    if (fastflowlm::find_flm_in_path().empty()) {
        req.backend_manager->install_backend(req.spec.recipe, "npu");
    }

    if (!fastflowlm::flm_runtime_matches()) {
        throw std::runtime_error("Update FastFlowLM before running the selected build.");
    }
    const std::string flm_path = fastflowlm::find_flm_executable();
    if (!flm_path.empty()) {
        LOG(INFO, "FastFlowLM") << "Found flm at: " << flm_path << std::endl;
    } else {
        LOG(ERROR, "FastFlowLM") << "flm not found in PATH or install dir" << std::endl;
    }
    std::string validate_error;
    if (!fastflowlm::run_flm_validate(flm_path, validate_error)) {
        throw std::runtime_error("FLM NPU validation failed: " + validate_error +
            "\nVisit " + k_driver_install_url + " for driver installation instructions.");
    }

    const auto installed = fastflowlm::flm_installed_checkpoints();
    if (!do_not_upgrade ||
        std::find(installed.begin(), installed.end(), req.model_info.checkpoint()) == installed.end()) {
        if (req.model_manager == nullptr) {
            throw std::runtime_error("Model manager is unavailable while resolving the download source for: " +
                                     req.model_info.checkpoint());
        }
        const RegistryId source = req.model_manager->download_source_for(req.model_info);
        flm_pull_checkpoint(flm_path, req.model_info.checkpoint(), do_not_upgrade, source,
                            req.log_level == "debug" || req.log_level == "trace");
    }

    const int port = req.choose_port();
    auto args = build_flm_serve_args(model_type, req.model_info.checkpoint(), ctx_size, port, flm_arg_resolution);
    LOG(INFO, "FastFlowLM") << "Starting flm-server..." << std::endl;
    LOG(INFO, "ProcessManager") << "Starting process: \"" << flm_path << "\"";
    for (const auto& arg : args) LOG(INFO, "ProcessManager") << " \"" << arg << "\"";
    LOG(INFO, "ProcessManager") << std::endl;

    PreparedProfileLaunch prepared;
    prepared.backend = "npu";
    prepared.plan.command.program = flm_path;
    prepared.plan.command.args = std::move(args);
    prepared.plan.command.port = port;
    prepared.plan.command.ready_endpoint = model_type == ModelType::CLASSIFICATION ? "/v1/systemone/models" : "/api/tags";
    const bool inherit_output = req.log_level == "info" || req.log_level == "debug" || req.log_level == "trace";
    prepared.plan.output = {inherit_output, true, FlmOutputClassifier{}};
    prepared.plan.readiness_timeout_seconds = WrappedServer::kDefaultStartupTimeoutSeconds;
    prepared.plan.watchdog_enabled = true;
    return prepared;
}

void log_flm_start_failure() {
    LOG(ERROR, "FastFlowLM") << "Troubleshooting tips:" << std::endl;
    LOG(ERROR, "FastFlowLM") << "  1. Check if FLM is installed correctly: flm --version" << std::endl;
    LOG(ERROR, "FastFlowLM") << "  2. Try running: flm serve <model> --ctx-len 8192 --port 8001" << std::endl;
    LOG(ERROR, "FastFlowLM") << "  3. Check NPU drivers are installed (Windows only)" << std::endl;
}

json flm_chat_completion(const FlmBridge& bridge, const json& request) {
    if (!flm_serves_text(bridge.model_type)) {
        return ErrorResponse::from_exception(
            UnsupportedOperationException("Chat completion", "FLM " + model_type_to_string(bridge.model_type) + " model"));
    }
    json modified = request;
    modified["model"] = bridge.checkpoint;
    return bridge.forward_post("/v1/chat/completions", modified, utils::HttpClient::kNoTimeout);
}

json flm_completion(const FlmBridge& bridge, const json& request) {
    if (!flm_serves_text(bridge.model_type)) {
        return ErrorResponse::from_exception(
            UnsupportedOperationException("Text completion", "FLM " + model_type_to_string(bridge.model_type) + " model"));
    }
    json modified = request;
    modified["model"] = bridge.checkpoint;
    return bridge.forward_post("/v1/completions", modified, utils::HttpClient::kNoTimeout);
}

json flm_embeddings(const FlmBridge& bridge, const json& request) {
    if (bridge.model_type == ModelType::TRANSCRIPTION || bridge.model_type == ModelType::CLASSIFICATION) {
        return ErrorResponse::from_exception(
            UnsupportedOperationException("Embeddings", "FLM " + model_type_to_string(bridge.model_type) + " model"));
    }
    json modified = request;
    modified["model"] = bridge.checkpoint;
    return bridge.forward_post("/v1/embeddings", modified, utils::HttpClient::kNoTimeout);
}

json flm_responses() {
    return ErrorResponse::from_exception(UnsupportedOperationException("Responses API", "flm"));
}

json flm_audio_transcriptions(const FlmBridge& bridge, const json& request) {
    if (bridge.model_type != ModelType::TRANSCRIPTION) {
        return ErrorResponse::from_exception(
            UnsupportedOperationException("Audio transcription", "FLM " + model_type_to_string(bridge.model_type) + " model"));
    }
    const std::string requested_format = request.value("response_format", audio::ResponseFormat::JSON);
    if (requested_format == audio::ResponseFormat::SRT || requested_format == audio::ResponseFormat::VTT) {
        return ErrorResponse::from_exception(
            UnsupportedOperationException("response_format '" + requested_format + "'", "FLM transcription models"));
    }
    try {
        if (!request.contains("file_data")) throw std::runtime_error("Missing 'file_data' in request");
        const std::string audio_data = request["file_data"].get<std::string>();
        const std::string filename = request.value("filename", "audio.wav");
        const std::filesystem::path filepath(filename);
        const std::string content_type = utils::audio_mime_for_extension(filepath.extension().string());

        std::vector<utils::MultipartField> fields;
        fields.push_back({"file", audio_data, filepath.filename().string(), content_type});
        fields.push_back({"model", bridge.checkpoint, "", ""});
        if (request.contains("language")) fields.push_back({"language", request["language"].get<std::string>(), "", ""});
        if (request.contains("prompt")) fields.push_back({"prompt", request["prompt"].get<std::string>(), "", ""});
        if (request.contains("response_format") && requested_format != audio::ResponseFormat::TEXT) {
            fields.push_back({"response_format", requested_format, "", ""});
        }
        if (request.contains("temperature")) {
            fields.push_back({"temperature", std::to_string(request["temperature"].get<double>()), "", ""});
        }
        return bridge.forward_multipart("/v1/audio/transcriptions", fields, utils::HttpClient::kNoTimeout);
    } catch (const std::exception& e) {
        return json{{"error", {{"message", std::string("Transcription failed: ") + e.what()},
                               {"type", "audio_processing_error"}}}};
    }
}

json flm_classify(const FlmBridge& bridge, const json& request) {
    if (bridge.model_type != ModelType::CLASSIFICATION) {
        return flm_unsupported_decision("Classification", bridge.model_name);
    }
    const json text = request.contains("text") ? request["text"] : request.value("input", json());
    if (!text.is_string()) {
        return systemone::invalid_decision_request("Missing 'input' (or 'text') string in classify request");
    }
    if (!request.contains("labels") || request["labels"].is_null()) {
        return systemone::invalid_decision_request(
            "this model scores a label list supplied per request; include a \"labels\" array in the request body");
    }
    nlohmann::ordered_json body;
    try {
        body = systemone::build_classify_request(text.get<std::string>(), request["labels"]);
    } catch (const std::invalid_argument& e) {
        return systemone::invalid_decision_request(e.what());
    }
    const json response(flm_decide(bridge, body));
    if (response.contains("error")) return response;
    const int top_k = request.contains("top_k") && request["top_k"].is_number_integer()
        ? request["top_k"].get<int>() : 0;
    try {
        return systemone::classify_response(response, request["labels"], top_k);
    } catch (const std::exception& e) {
        return ErrorResponse::create(e.what(), ErrorType::BACKEND_ERROR);
    }
}

nlohmann::ordered_json flm_systemone(const FlmBridge& bridge, const nlohmann::ordered_json& request) {
    if (bridge.model_type != ModelType::CLASSIFICATION) {
        return flm_unsupported_decision("SystemOne", bridge.model_name);
    }
    nlohmann::ordered_json response = flm_decide(bridge, request);
    if (response.is_object() && response.contains("model")) {
        response["model"] = request.value("model", bridge.model_name);
    }
    return response;
}

void flm_stream(const FlmBridge& bridge, const std::string& endpoint, const std::string& request_body,
                httplib::DataSink& sink, bool sse, long timeout_seconds,
                WrappedServer::TelemetryCallback telemetry_callback) {
    if (!flm_serves_text(bridge.model_type)) {
        const std::string error_msg = "data: {\"error\":{\"message\":\"Streaming not supported for FLM " +
            model_type_to_string(bridge.model_type) + " model\",\"type\":\"unsupported_operation\"}}\n\n";
        sink.write(error_msg.c_str(), error_msg.size());
        sink.done();
        return;
    }
    try {
        json request = json::parse(request_body);
        request["model"] = bridge.checkpoint;
        bool injected_usage = false;
        auto* config = RuntimeConfig::global();
        if (sse && config && config->telemetry_usage_log_enabled() &&
            (endpoint == "/v1/chat/completions" || endpoint == "/v1/completions")) {
            json& stream_options = request["stream_options"];
            if (!stream_options.is_object()) stream_options = json::object();
            if (!stream_options.value("include_usage", false)) {
                stream_options["include_usage"] = true;
                injected_usage = true;
            }
        }
        const std::string modified_body = request.dump();
        if (!injected_usage) {
            bridge.forward_stream(endpoint, modified_body, sink, sse, timeout_seconds, std::move(telemetry_callback));
            return;
        }
        UsageChunkFilter filter(sink);
        bridge.forward_stream(endpoint, modified_body, filter.sink(), sse, timeout_seconds, std::move(telemetry_callback));
        filter.finish();
    } catch (const json::exception&) {
        bridge.forward_stream(endpoint, request_body, sink, sse, timeout_seconds, std::move(telemetry_callback));
    }
}

PreparedProfileLaunch prepare_loom_launch(const ProfileLaunchRequest& req, loom::bundle_ops::LoomLaunch& launch) {
    req.set_device(DEVICE_GPU);
    PreparedProfileLaunch prepared;
    loom::bundle_ops::prepare_bundle_for_load(
        req.model_name, req.model_info, req.options, req.model_manager, req.backend_manager,
        req.load_cancel_flag, req.choose_port, launch, prepared.plan.command);
    prepared.backend = launch.backend;
    prepared.temp_dir = launch.deployment_dir;
    const bool inherit_output = (req.log_level == "info") || (req.log_level == "debug") || (req.log_level == "trace");
    prepared.plan.output = {inherit_output, false};
    prepared.plan.readiness_timeout_seconds = WrappedServer::kDefaultStartupTimeoutSeconds;
    prepared.plan.watchdog_enabled = true;
    return prepared;
}

std::string diagnose_loom_startup_failure(const ServerCommand& command) {
    constexpr int k_probe_seconds = 15;
    std::vector<std::string> lines;
    try {
        utils::ProcessManager::run_process_with_output(
            command.program, command.args,
            [&lines](const std::string& line) {
                lines.push_back(line);
                return true;
            },
            "", k_probe_seconds);
    } catch (const std::exception& error) {
        LOG(WARNING, "Loom") << "Could not re-run loom-serve to diagnose its startup failure: "
                             << error.what() << std::endl;
        return "";
    }
    return loom::startup_failure_detail(lines);
}

LoomLoadedMetadata wait_for_loom_bundle(const std::string& model_name, const loom::bundle_ops::LoomLaunch& launch,
                                        int port,
                                        const std::function<bool()>& load_cancelled,
                                        const std::function<bool()>& is_alive,
                                        const std::function<void()>& stop_server) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(k_loom_bundle_timeout_seconds);
    while (std::chrono::steady_clock::now() < deadline) {
        if (load_cancelled()) {
            stop_server();
            throw std::runtime_error("Load of " + model_name + " was cancelled");
        }
        if (!is_alive()) {
            stop_server();
            throw std::runtime_error("loom-serve exited while preparing " + model_name);
        }
        const json models = get_loopback_json(port, "/v1/models");
        const loom::ReadinessState state = loom::parse_readiness(
            models, get_loopback_json(port, "/v1/status"), launch.served_model_id);
        if (state.state == loom::Readiness::Ready) {
            LoomLoadedMetadata loaded;
            const auto deployed = chat_context::model_capacity(models, launch.served_model_id, "context_length");
            loaded.context_capacity = deployed > 0 ? deployed : launch.context_capacity;
            loaded.reasoning_levels = reasoning::from_models(models, launch.served_model_id)
                                          .value_or(std::vector<std::string>{});
            loaded.parallel = parallel::loom_report(launch.parallel_requests, loaded.context_capacity).to_json();
            LOG(INFO, "Loom") << model_name << " is ready" << std::endl;
            return loaded;
        }
        if (state.state == loom::Readiness::Failed) {
            stop_server();
            throw std::runtime_error("loom-serve could not prepare " + model_name + ": " + state.error);
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
    }
    stop_server();
    throw std::runtime_error("loom-serve did not prepare " + model_name + " in time");
}

json loom_chat_completion(const std::string& served_model_id, const std::string& model_name,
                          const json& request,
                          const std::function<json(const std::string&, const json&, long)>& forward_post) {
    return loom::normalize_chat_response(
        forward_post("/v1/chat/completions", loom::prepare_chat_request(request, served_model_id), utils::HttpClient::kNoTimeout),
        request, model_name);
}

void loom_stream(const std::string& served_model_id, const std::string& endpoint,
                 const std::string& request_body, httplib::DataSink& sink, bool sse,
                 long timeout_seconds, WrappedServer::TelemetryCallback telemetry_callback,
                 const std::function<void(const std::string&, const std::string&, httplib::DataSink&, bool, long, WrappedServer::TelemetryCallback)>& forward_stream) {
    std::string body = request_body;
    if (endpoint.find("chat/completions") != std::string::npos) {
        const json parsed = json::parse(request_body, nullptr, false);
        if (!parsed.is_discarded()) body = loom::prepare_chat_request(parsed, served_model_id).dump();
    }
    forward_stream(endpoint, body, sink, sse, timeout_seconds, std::move(telemetry_callback));
}

}
