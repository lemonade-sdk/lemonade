#include <lemon/wrapped_server.h>
#include <lemon/runtime_config.h>
#include <lemon/backends/backend_utils.h>
#include <lemon/utils/container_manager.h>
#include <lemon/utils/process_manager.h>
#include <lemon/utils/url_utils.h>
#include <lemon/utils/http_client.h>
#include <lemon/streaming_proxy.h>
#include <lemon/error_types.h>
#include <httplib.h>
#include <algorithm>
#include <cctype>
#include <thread>
#include <chrono>
#include <iostream>
#include <cstdlib>
#include <lemon/utils/aixlog.hpp>

namespace lemon {

json WrappedServer::read_reasoning_metadata(const std::string& path) const {
    try {
        const auto response = utils::HttpClient::get(
            get_base_url() + path, {}, 2, utils::HttpSecurityPolicy::TrustedLoopback,
            2 * 1024 * 1024, {}, false);
        if (response.status_code == 200) return json::parse(response.body, nullptr, false);
    } catch (const std::exception& error) {
        LOG(DEBUG, "WrappedServer") << "Reasoning metadata unavailable: " << error.what() << std::endl;
    }
    return json();
}

static thread_local utils::RequestCancelToken t_request_cancel_ctx{};

WrappedServer::RequestCancelScope::RequestCancelScope(const utils::RequestCancelToken& token)
    : prev_token_(t_request_cancel_ctx) {
    // A nested scope that carries no checker must not drop an outer
    // connection-liveness checker: Router::chat_completion() wraps the handler
    // scope, and replacing the whole token here would lose mid-request
    // disconnect detection for non-streaming chat.
    t_request_cancel_ctx = {
        token.flag,
        token.should_cancel ? token.should_cancel : prev_token_.should_cancel};
}

WrappedServer::RequestCancelScope::~RequestCancelScope() {
    t_request_cancel_ctx = prev_token_;
}

utils::RequestCancelToken WrappedServer::current_request_cancel_context() {
    return t_request_cancel_ctx;
}

namespace {

// Each diagnostic container lookup delays the next readiness probe.
constexpr int kContainerDiagnosticTimeoutSeconds = 5;

std::string lower_copy(std::string value) {
    std::transform(value.begin(), value.end(), value.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    return value;
}

long get_env_long(const char* name, long fallback, long min_value) {
    const char* raw = std::getenv(name);
    if (!raw || raw[0] == '\0') {
        return fallback;
    }

    try {
        long value = std::stol(raw);
        return value < min_value ? min_value : value;
    } catch (...) {
        return fallback;
    }
}

bool get_env_bool(const char* name, bool fallback) {
    const char* raw = std::getenv(name);
    if (!raw || raw[0] == '\0') {
        return fallback;
    }

    const std::string value = lower_copy(raw);
    if (value == "0" || value == "false" || value == "off" || value == "no") {
        return false;
    }
    if (value == "1" || value == "true" || value == "on" || value == "yes") {
        return true;
    }
    return fallback;
}

bool backend_watchdog_enabled() {
    return get_env_bool("LEMONADE_BACKEND_WATCHDOG", true);
}

std::string normalize_endpoint(std::string endpoint) {
    if (endpoint.empty()) {
        return endpoint;
    }
    if (endpoint[0] != '/') {
        endpoint.insert(endpoint.begin(), '/');
    }
    return endpoint;
}

bool is_backend_connection_failure(const std::string& message) {
    const std::string lowered = lower_copy(message);
    return lowered.find("server returned nothing") != std::string::npos ||
           lowered.find("empty reply") != std::string::npos ||
           lowered.find("failed to connect") != std::string::npos ||
           lowered.find("couldn't connect") != std::string::npos ||
           lowered.find("could not connect") != std::string::npos ||
           lowered.find("connection refused") != std::string::npos ||
           lowered.find("connection reset") != std::string::npos ||
           lowered.find("failure when receiving data") != std::string::npos ||
           lowered.find("transfer closed") != std::string::npos ||
           lowered.find("partial file") != std::string::npos ||
           lowered.find("stream before done") != std::string::npos;
}

bool is_gpu_hang_or_compute_error(const std::string& message) {
    const std::string lowered = lower_copy(message);
    return lowered.find("compute error") != std::string::npos ||
           lowered.find("gpu hang") != std::string::npos;
}

bool is_context_window_error(const std::string& message) {
    const std::string lowered = lower_copy(message);
    return lowered.find("exceeds the available context size") != std::string::npos ||
           lowered.find("context length exceeded") != std::string::npos;
}

std::string extract_backend_error_message(const json& backend_response) {
    if (backend_response.is_object() && backend_response.contains("error")) {
        const auto& error = backend_response["error"];
        if (error.is_string()) {
            return error.get<std::string>();
        }
        if (error.is_object() && error.contains("message") && error["message"].is_string()) {
            return error["message"].get<std::string>();
        }
        return error.dump();
    }
    if (backend_response.is_string()) {
        return backend_response.get<std::string>();
    }
    return backend_response.dump();
}

json create_backend_error_response(const std::string& server_name, int status_code,
                                   const json& backend_response) {
    std::string message = extract_backend_error_message(backend_response);
    if (message.empty()) {
        message = server_name + " request failed";
    }

    json error = {
        {"message", message},
        {"type", status_code >= 400 && status_code < 500
            ? "invalid_request_error"
            : ErrorType::BACKEND_ERROR},
        {"status_code", status_code},
        {"details", {
            {"backend", server_name},
            {"response", backend_response}
        }}
    };

    if (backend_response.is_object() && backend_response.contains("error") &&
        backend_response["error"].is_object()) {
        const auto& backend_error = backend_response["error"];
        if (backend_error.contains("type") && backend_error["type"].is_string()) {
            error["type"] = backend_error["type"];
        }
        if (backend_error.contains("code")) {
            error["code"] = backend_error["code"];
        }
    }

    if (is_context_window_error(message)) {
        error["type"] = "invalid_request_error";
        error["code"] = "context_length_exceeded";
    }

    return {{"error", error}};
}

} // namespace

WrappedServer::~WrappedServer() {
    stop_server();
}

WrappedServer::BackendRequestScope::BackendRequestScope(WrappedServer& server, BackendRequestKind kind)
    : server_(server), kind_(kind) {
    server_.begin_backend_request(kind_);
}

WrappedServer::BackendRequestScope::~BackendRequestScope() {
    server_.end_backend_request(kind_);
}

int WrappedServer::get_process_id() const {
    std::lock_guard<std::mutex> lock(process_mutex_);
    return process_ ? process_->handle().pid : 0;
}

std::vector<std::string> WrappedServer::get_launch_command() const {
    std::lock_guard<std::mutex> lock(process_mutex_);
    return process_ ? process_->command_line() : std::vector<std::string>{};
}

WrappedServer::ProcessInfo WrappedServer::get_process_info() const {
    std::lock_guard<std::mutex> lock(process_mutex_);
    if (!process_) {
        return {};
    }
    return {process_->handle().pid, process_->command_line(), process_->in_container()};
}

int WrappedServer::get_backend_port() const {
    std::lock_guard<std::mutex> lock(process_mutex_);
    return port_;
}

std::string WrappedServer::get_base_url() const {
    std::lock_guard<std::mutex> lock(process_mutex_);
    return "http://" + utils::bracket_host_if_ipv6(host_) + ":" + std::to_string(port_);
}

std::unique_ptr<ServerProcess> WrappedServer::take_process() {
    std::lock_guard<std::mutex> lock(process_mutex_);
    port_ = 0;
    host_ = "127.0.0.1";
    return std::move(process_);
}

bool WrappedServer::process_running() const {
    std::lock_guard<std::mutex> lock(process_mutex_);
    return process_ && process_->running();
}

bool WrappedServer::is_backend_alive() const {
    if (watchdog_triggered_.load(std::memory_order_acquire)) {
        return false;
    }
    return process_running();
}

std::string WrappedServer::get_backend_health_state() const {
    if (watchdog_triggered_.load(std::memory_order_acquire)) {
        return "watchdog_reset";
    }
    {
        std::lock_guard<std::mutex> lock(process_mutex_);
        if (!process_) {
            return "stopped";
        }
        if (!process_->running()) {
            return "exited";
        }
    }
    if (active_backend_requests_.load(std::memory_order_acquire) > 0) {
        return "busy";
    }
    return "ready";
}

std::string WrappedServer::get_watchdog_reset_reason() const {
    std::lock_guard<std::mutex> lock(watchdog_mutex_);
    return watchdog_reset_reason_;
}

json WrappedServer::create_watchdog_reset_response() const {
    const std::string reason = get_watchdog_reset_reason();
    json details = {
        {"backend", server_name_},
        {"code", "backend_watchdog_reset"},
        {"retryable", true}
    };
    if (!reason.empty()) {
        details["reason"] = reason;
    }

    return ErrorResponse::create(
        server_name_ + " was unresponsive and has been reset by the backend watchdog. The model will be reloaded automatically on retry.",
        ErrorType::BACKEND_ERROR,
        details
    );
}

void WrappedServer::note_backend_activity() {
    {
        std::lock_guard<std::mutex> lock(watchdog_mutex_);
        last_backend_activity_ = std::chrono::steady_clock::now();
    }
    watchdog_cv_.notify_all();
}

void WrappedServer::begin_backend_request(BackendRequestKind kind) {
    active_backend_requests_.fetch_add(1, std::memory_order_acq_rel);
    if (kind == BackendRequestKind::Streaming) {
        active_streaming_requests_.fetch_add(1, std::memory_order_acq_rel);
    } else {
        active_non_streaming_requests_.fetch_add(1, std::memory_order_acq_rel);
    }
    note_backend_activity();
}

void WrappedServer::end_backend_request(BackendRequestKind kind) {
    note_backend_activity();

    int previous = active_backend_requests_.fetch_sub(1, std::memory_order_acq_rel);
    if (previous <= 1) {
        active_backend_requests_.store(0, std::memory_order_release);
    }

    if (kind == BackendRequestKind::Streaming) {
        previous = active_streaming_requests_.fetch_sub(1, std::memory_order_acq_rel);
        if (previous <= 1) {
            active_streaming_requests_.store(0, std::memory_order_release);
            set_streaming(false);
        }
    } else {
        previous = active_non_streaming_requests_.fetch_sub(1, std::memory_order_acq_rel);
        if (previous <= 1) {
            active_non_streaming_requests_.store(0, std::memory_order_release);
        }
    }

    watchdog_cv_.notify_all();
}

void WrappedServer::set_watchdog_health_endpoint(const std::string& endpoint) {
    std::lock_guard<std::mutex> lock(watchdog_mutex_);
    watchdog_policy_.health_endpoint = normalize_endpoint(endpoint);
}

void WrappedServer::configure_backend_watchdog(const BackendWatchdogPolicy& policy) {
    std::lock_guard<std::mutex> lock(watchdog_mutex_);
    watchdog_policy_ = policy;
    watchdog_policy_.health_endpoint = normalize_endpoint(watchdog_policy_.health_endpoint);
}

void WrappedServer::start_backend_watchdog(const std::string& health_endpoint) {
    BackendWatchdogPolicy policy;
    policy.health_endpoint = health_endpoint;
    start_backend_watchdog(policy);
}

void WrappedServer::start_backend_watchdog(const BackendWatchdogPolicy& policy) {
    BackendWatchdogPolicy effective_policy = policy;
    effective_policy.health_endpoint = normalize_endpoint(effective_policy.health_endpoint);

    {
        std::lock_guard<std::mutex> lock(watchdog_mutex_);
        watchdog_policy_ = effective_policy;
    }

    if (!backend_watchdog_enabled() || !effective_policy.enabled) {
        LOG(INFO, "BackendWatchdog") << server_name_ << " watchdog disabled" << std::endl;
        return;
    }

    bool expected = false;
    if (!watchdog_running_.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
        // Idempotent start: keep the existing thread and just publish the new
        // policy. Do not reset active counters or watchdog state while requests
        // may already be in flight.
        watchdog_cv_.notify_all();
        return;
    }

    watchdog_triggered_.store(false, std::memory_order_release);
    watchdog_stop_requested_.store(false, std::memory_order_release);
    active_backend_requests_.store(0, std::memory_order_release);
    active_streaming_requests_.store(0, std::memory_order_release);
    active_non_streaming_requests_.store(0, std::memory_order_release);
    {
        std::lock_guard<std::mutex> lock(watchdog_mutex_);
        watchdog_reset_reason_.clear();
        last_backend_activity_ = std::chrono::steady_clock::now();
    }

    watchdog_thread_ = std::thread(&WrappedServer::backend_watchdog_loop, this);

    LOG(INFO, "BackendWatchdog") << "Started watchdog for " << server_name_
                                  << " using " << get_base_url() << effective_policy.health_endpoint
                                  << " (streaming=" << (effective_policy.monitor_streaming_requests ? "on" : "off")
                                  << ", non_streaming=on)" << std::endl;
}

void WrappedServer::stop_backend_watchdog() {
    if (!watchdog_running_.load(std::memory_order_acquire)) {
        active_backend_requests_.store(0, std::memory_order_release);
        active_streaming_requests_.store(0, std::memory_order_release);
        active_non_streaming_requests_.store(0, std::memory_order_release);
        return;
    }

    watchdog_stop_requested_.store(true, std::memory_order_release);
    watchdog_cv_.notify_all();

    if (watchdog_thread_.joinable()) {
        watchdog_thread_.join();
    }

    watchdog_running_.store(false, std::memory_order_release);
    active_backend_requests_.store(0, std::memory_order_release);
    active_streaming_requests_.store(0, std::memory_order_release);
    active_non_streaming_requests_.store(0, std::memory_order_release);
}

bool WrappedServer::has_backend_process_exited() const {
    // A process check rather than an HTTP probe, so it applies to idle,
    // streaming and long-running non-streaming requests alike. It detects a
    // crashed or zombie child without killing slow work such as image generation.
    std::lock_guard<std::mutex> lock(process_mutex_);
    return process_ && !process_->running();
}

std::function<ServerPresence()> WrappedServer::presence_probe() const {
    std::lock_guard<std::mutex> lock(process_mutex_);
    return process_ ? process_->presence_probe() : std::function<ServerPresence()>();
}

std::string WrappedServer::presence_suffix(const std::function<ServerPresence()>& probe) {
    return probe ? " (" + probe().detail + ")" : std::string();
}

std::string WrappedServer::backend_lost_reason(const std::string& error,
                                               const std::string& during) const {
    if (has_backend_process_exited()) {
        return "backend process exited during " + during + presence_suffix(presence_probe());
    }
    const auto probe = presence_probe();
    if (is_backend_connection_failure(error)) {
        return "backend connection failed during " + during + ": " + error +
               presence_suffix(probe);
    }
    // Other errors, such as a timeout reaching the address of a container
    // that is gone, are what one slow or failed request also produces. Only a
    // look at the server itself tells them apart, and only a container
    // backend's `run` client can be alive while its server is not.
    if (!probe) {
        return "";
    }
    const ServerPresence presence = probe();
    if (presence.state == ServerPresence::State::Present) {
        return "";
    }
    if (presence.state == ServerPresence::State::Unknown) {
        // The tool cannot say; whether the server still answers decides.
        std::string health_endpoint;
        {
            std::lock_guard<std::mutex> lock(watchdog_mutex_);
            health_endpoint = watchdog_policy_.health_endpoint;
        }
        if (!health_endpoint.empty() &&
            utils::HttpClient::is_reachable(get_base_url() + health_endpoint, 2,
                                            utils::HttpSecurityPolicy::TrustedLoopback)) {
            return "";
        }
    }
    return "backend lost during " + during + ": " + error + " (" + presence.detail + ")";
}

void WrappedServer::start_server(std::unique_ptr<ServerProcess> process,
                                 const ServerCommand& command, long timeout_seconds) {
    ServerCommand launch = command;
    if (descriptor_ && descriptor_->common_gpu_visibility) {
        const std::string& recipe = descriptor_->recipe;
        const std::string backend = recipe_options_.get_option(recipe + "_backend");
        const std::string device = recipe_options_.get_option(recipe + "_device");
        const std::string runtime = backend.rfind("cuda", 0) == 0 ? "cuda" : backend;
        backends::BackendUtils::apply_accelerator_device_env_vars(
            launch.env, server_name_, runtime, device);
    }
    const std::string host = process->start(launch);
    std::unique_ptr<ServerProcess> previous;
    {
        std::lock_guard<std::mutex> lock(process_mutex_);
        previous = std::move(process_);
        process_ = std::move(process);
        port_ = command.port;
        host_ = host;
    }
    if (previous) {
        previous->stop();
    }

    if (!wait_for_ready(command.ready_endpoint, timeout_seconds)) {
        stop_server();
        throw std::runtime_error(server_name_ + " failed to start");
    }
    start_backend_watchdog(command.ready_endpoint);
}

void WrappedServer::stop_server() {
    // Concurrent recovery callers must wait for both the watchdog join and
    // process termination, not merely for the process handle to be moved out.
    std::lock_guard<std::mutex> stop_lock(stop_server_mutex_);
    stop_backend_watchdog();
    // The watchdog may itself need process_stop_mutex_. Only acquire it after
    // joining, and keep it until the detached process is fully stopped.
    std::lock_guard<std::mutex> process_stop_lock(process_stop_mutex_);
    if (auto process = take_process()) {
        process->stop();
    }
}

void WrappedServer::request_backend_reset_from_watchdog(const std::string& reason) {
    if (watchdog_triggered_.exchange(true, std::memory_order_acq_rel)) {
        return;
    }

    {
        std::lock_guard<std::mutex> lock(watchdog_mutex_);
        watchdog_reset_reason_ = reason;
    }

    // Also serialize resets initiated by request threads with stop_server().
    std::lock_guard<std::mutex> process_stop_lock(process_stop_mutex_);
    // take_process() moves the process out under process_mutex_, so a
    // concurrent unload() cannot stop it a second time, and /health stops
    // reporting its PID and port before the stop below finishes.
    if (auto process = take_process()) {
        LOG(ERROR, "BackendWatchdog") << server_name_ << " backend marked unavailable: "
                                      << reason << "; stopping backend process PID "
                                      << process->handle().pid << std::endl;
        process->stop();
    } else {
        LOG(ERROR, "BackendWatchdog") << server_name_ << " backend marked unavailable: "
                                      << reason << "; no process to stop" << std::endl;
    }

    watchdog_cv_.notify_all();
}

void WrappedServer::backend_watchdog_loop() {
    const auto grace = std::chrono::seconds(
        get_env_long("LEMONADE_BACKEND_WATCHDOG_GRACE_SECONDS", 90, 10));
    const auto poll = std::chrono::seconds(
        get_env_long("LEMONADE_BACKEND_WATCHDOG_POLL_SECONDS", 5, 1));
    const int probe_timeout_seconds = static_cast<int>(
        get_env_long("LEMONADE_BACKEND_WATCHDOG_PROBE_TIMEOUT_SECONDS", 2, 1));
    const int max_failures = static_cast<int>(
        get_env_long("LEMONADE_BACKEND_WATCHDOG_MAX_FAILURES", 3, 1));
    // 0 turns idle probing off.
    const auto idle_probe_interval = std::chrono::seconds(
        get_env_long("LEMONADE_BACKEND_WATCHDOG_IDLE_PROBE_SECONDS", 10, 0));

    int consecutive_failures = 0;
    int idle_failures = 0;
    auto last_idle_probe = std::chrono::steady_clock::now();
    std::chrono::steady_clock::time_point idle_probe_activity;
    {
        std::lock_guard<std::mutex> lock(watchdog_mutex_);
        idle_probe_activity = last_backend_activity_;
    }

    while (!watchdog_stop_requested_.load(std::memory_order_acquire)) {
        std::unique_lock<std::mutex> lock(watchdog_mutex_);
        watchdog_cv_.wait_for(lock, poll, [this]() {
            return watchdog_stop_requested_.load(std::memory_order_acquire);
        });

        if (watchdog_stop_requested_.load(std::memory_order_acquire) ||
            watchdog_triggered_.load(std::memory_order_acquire)) {
            break;
        }

        // Always detect child-process exit/zombie state, even when there is no
        // active request or when the active request is non-streaming. This is a
        // cheap process-handle/PID check, not an HTTP /health probe, so long
        // non-streaming work such as image generation is not killed just because
        // it takes a long time. If the backend has crashed, mark it unavailable
        // so the router can lazily reload/retry recoverable calls.
        if (has_backend_process_exited()) {
            lock.unlock();
            // For a container, say what became of it: with --rm it is usually
            // gone, and an error from the tool itself points at the tool.
            request_backend_reset_from_watchdog("backend process exited while watchdog was active" +
                                                presence_suffix(presence_probe()));
            break;
        }

        const int active = active_backend_requests_.load(std::memory_order_acquire);
        if (active <= 0) {
            consecutive_failures = 0;

            // A container's `run` client can outlive its container, so the
            // process check above does not show that the server is still
            // there. Without a request to notice, the next one would fail
            // instead. Probe such a backend while idle too, at a slower pace.
            // A native backend's process is the server, so it is left alone.
            const BackendWatchdogPolicy policy = watchdog_policy_;
            const auto now = std::chrono::steady_clock::now();
            if (idle_probe_interval.count() <= 0 || !policy.enabled ||
                policy.health_endpoint.empty() || now - last_idle_probe < idle_probe_interval) {
                continue;
            }
            last_idle_probe = now;
            // Traffic since the last probe, even a request that has already
            // finished, shows the backend answered: start counting afresh.
            const auto activity = last_backend_activity_;
            if (activity != idle_probe_activity) {
                idle_failures = 0;
                idle_probe_activity = activity;
            }
            lock.unlock();

            const auto probe = presence_probe();
            // is_busy() also covers a request the router holds before it
            // reaches the backend and a maintenance downsize, which can keep
            // the backend from answering without anything being wrong.
            if (!probe || is_busy()) {
                idle_failures = 0;
                continue;
            }
            const bool reachable = utils::HttpClient::is_reachable(
                get_base_url() + policy.health_endpoint,
                probe_timeout_seconds,
                utils::HttpSecurityPolicy::TrustedLoopback);
            // Both the health check and inspect can block. Discard a stale
            // failure even if the request has already finished.
            const auto no_longer_idle = [this, activity]() {
                if (active_backend_requests_.load(std::memory_order_acquire) > 0 || is_busy()) {
                    return true;
                }
                std::lock_guard<std::mutex> activity_lock(watchdog_mutex_);
                return last_backend_activity_ != activity;
            };
            if (reachable || no_longer_idle()) {
                idle_failures = 0;
                continue;
            }

            const ServerPresence presence = probe();
            if (no_longer_idle()) {
                idle_failures = 0;
                continue;
            }
            ++idle_failures;
            LOG(WARNING, "BackendWatchdog") << server_name_ << " idle health probe failed "
                                             << idle_failures << "/" << max_failures << " ("
                                             << presence.detail << ")" << std::endl;
            if (watchdog_stop_requested_.load(std::memory_order_acquire) ||
                watchdog_triggered_.load(std::memory_order_acquire)) {
                break;
            }
            // A container that is known to be gone will not come back.
            if (idle_failures >= max_failures || presence.state == ServerPresence::State::Gone) {
                request_backend_reset_from_watchdog(
                    "health endpoint did not respond while idle (" + presence.detail + ")");
                break;
            }
            continue;
        }
        idle_failures = 0;

        const BackendWatchdogPolicy policy = watchdog_policy_;
        const bool has_streaming = active_streaming_requests_.load(std::memory_order_acquire) > 0;
        const bool has_non_streaming = active_non_streaming_requests_.load(std::memory_order_acquire) > 0;
        const bool should_monitor =
            (has_streaming && policy.monitor_streaming_requests) ||
            has_non_streaming;

        if (!policy.enabled || policy.health_endpoint.empty() || !should_monitor) {
            consecutive_failures = 0;
            continue;
        }

        const auto last_activity = last_backend_activity_;
        const auto idle_for = std::chrono::steady_clock::now() - last_activity;
        if (idle_for < grace) {
            consecutive_failures = 0;
            continue;
        }

        const std::string health_url = get_base_url() + policy.health_endpoint;
        lock.unlock();

        if (!process_running()) {
            request_backend_reset_from_watchdog("backend process exited during an active request");
            break;
        }

        const bool reachable = utils::HttpClient::is_reachable(
            health_url,
            probe_timeout_seconds,
            utils::HttpSecurityPolicy::TrustedLoopback);
        if (reachable) {
            consecutive_failures = 0;
            note_backend_activity();
            continue;
        }

        ++consecutive_failures;
        LOG(WARNING, "BackendWatchdog") << server_name_ << " health probe failed "
                                         << consecutive_failures << "/" << max_failures
                                         << " after "
                                         << std::chrono::duration_cast<std::chrono::seconds>(idle_for).count()
                                         << "s without observable progress"
                                         << std::endl;

        if (consecutive_failures >= max_failures) {
            request_backend_reset_from_watchdog(
                "health endpoint did not respond after " + std::to_string(max_failures) +
                " consecutive probes while a request was active" +
                presence_suffix(presence_probe()));
            break;
        }
    }
}

int WrappedServer::choose_port() {
    const int chosen_port = utils::ProcessManager::find_free_port(8001);
    if (chosen_port < 0) {
        throw std::runtime_error("Failed to find free port for " + server_name_);
    }
    {
        std::lock_guard<std::mutex> lock(process_mutex_);
        port_ = chosen_port;
    }
    LOG(DEBUG, "WrappedServer") << server_name_ << " will use port: " << chosen_port << std::endl;
    return chosen_port;
}

bool WrappedServer::wait_for_ready(const std::string& endpoint, long timeout_seconds) {
    constexpr long poll_interval_ms = 100;
    const std::string normalized_endpoint = normalize_endpoint(endpoint);
    std::string health_url = get_base_url() + normalized_endpoint;

    // Startup has a separate deadline, not an inference deadline.
    if (timeout_seconds <= 0) {
        timeout_seconds = kDefaultStartupTimeoutSeconds;
    }
    // The automatic policy preserves larger legacy values; an explicit
    // backend_startup_timeout_seconds takes precedence.
    if (auto* config = RuntimeConfig::global()) {
        timeout_seconds = config->backend_startup_timeout_seconds(timeout_seconds);
    }

    std::cout << "Waiting for " + server_name_ + " to be ready at " << health_url
              << " (timeout: " << timeout_seconds << "s)..." << std::endl;
    LOG(DEBUG, "WrappedServer") << "Waiting for " + server_name_ + " to be ready at " << health_url
                                << "..." << std::endl;

    std::string container_name;
    bool track_address = false;
    {
        std::lock_guard<std::mutex> lock(process_mutex_);
        if (const auto* container = dynamic_cast<const ContainerProcess*>(process_.get())) {
            container_name = container->name();
            // Rootless Podman is probed through a port published on 127.0.0.1,
            // where the container's own address says nothing about the probe.
            track_address = is_debug() && host_ != "127.0.0.1";
        }
    }
    std::string last_probe;

    // Compare elapsed seconds rather than adding a potentially large legacy
    // timeout to a steady_clock time point (which can overflow).
    const auto started = std::chrono::steady_clock::now();
    auto last_log = started;

    while (std::chrono::duration_cast<std::chrono::seconds>(
               std::chrono::steady_clock::now() - started).count() < timeout_seconds) {
        if (load_cancel_ && load_cancel_->load()) {
            LOG(WARNING, "WrappedServer") << server_name_ << " load cancelled" << std::endl;
            return false;
        }

        if (!process_running()) {
            LOG(ERROR, "WrappedServer") << server_name_ << " process has terminated" << std::endl;
            LOG(ERROR, "WrappedServer") << "This usually means:" << std::endl;
            LOG(ERROR, "WrappedServer") << "  - Missing required drivers or dependencies" << std::endl;
            LOG(ERROR, "WrappedServer") << "  - Incompatible model file" << std::endl;
            LOG(ERROR, "WrappedServer") << "  - Try running the server manually to see the actual error" << std::endl;
            return false;
        }

        // Try health endpoint
        if (utils::HttpClient::is_reachable(
                health_url, 1, utils::HttpSecurityPolicy::TrustedLoopback, false, last_probe)) {
            LOG(INFO, "WrappedServer") << server_name_ << " is ready at " << get_base_url() << std::endl;
            return true;
        }

        std::this_thread::sleep_for(std::chrono::milliseconds(poll_interval_ms));

        const auto now = std::chrono::steady_clock::now();
        if (now - last_log >= std::chrono::seconds(10)) {
            std::string container_note;
            if (track_address) {
                try {
                    container_note = "; " + container_name + " network address now: " +
                                     utils::ContainerManager::global().describe_address(
                                         container_name, kContainerDiagnosticTimeoutSeconds);
                } catch (const std::exception& e) {
                    container_note = "; " + container_name + " address lookup failed: " + e.what();
                }
            }
            LOG(DEBUG, "WrappedServer") << "Still waiting for " + server_name_ + "... last probe of "
                                        << health_url << ": " << last_probe << container_note
                                        << std::endl;
            last_log = now;
        }
    }

    LOG(ERROR, "WrappedServer") << server_name_ + " failed to start within timeout" << std::endl;
    // start_server() stops the container next, which removes it.
    if (!container_name.empty()) {
        std::string state;
        try {
            state = utils::ContainerManager::global().describe(container_name,
                                                               kContainerDiagnosticTimeoutSeconds);
        } catch (const std::exception& e) {
            state = std::string("lookup failed: ") + e.what();
        }
        LOG(ERROR, "WrappedServer") << container_name << " at timeout: " << state << std::endl;
    }
    return false;
}

json WrappedServer::read_context_metadata(const std::string& endpoint) const {
    try {
        const auto response = utils::HttpClient::get(
            get_base_url() + endpoint, {}, 5, utils::HttpSecurityPolicy::TrustedLoopback);
        if (response.status_code == 200) return json::parse(response.body, nullptr, false);
    } catch (const std::exception&) {
        LOG(DEBUG, "WrappedServer") << "Optional context metadata unavailable" << std::endl;
    }
    return json();
}

json WrappedServer::forward_get_request(const std::string& endpoint, long timeout_seconds) {
    if (!is_backend_alive()) {
        if (was_watchdog_triggered() || has_backend_process_exited()) {
            if (!was_watchdog_triggered()) {
                request_backend_reset_from_watchdog("backend process exited before request");
            }
            return create_watchdog_reset_response();
        }
        return ErrorResponse::from_exception(ModelNotLoadedException(server_name_));
    }

    BackendRequestScope request_scope(*this, BackendRequestKind::NonStreaming);

    std::string url = get_base_url() + endpoint;
    std::map<std::string, std::string> headers;

    try {
        auto response = utils::HttpClient::get(url, headers, timeout_seconds,
                                               utils::HttpSecurityPolicy::TrustedLoopback);
        note_backend_activity();

        if (response.status_code == 200) {
            return json::parse(response.body);
        }

        json error_details;
        try {
            error_details = json::parse(response.body);
        } catch (...) {
            error_details = response.body;
        }

        return create_backend_error_response(server_name_, response.status_code, error_details);
    } catch (const std::exception& e) {
        const std::string lost_reason =
            was_watchdog_triggered() ? std::string() : backend_lost_reason(e.what(), "request");
        if (was_watchdog_triggered() || !lost_reason.empty()) {
            if (!lost_reason.empty()) {
                request_backend_reset_from_watchdog(lost_reason);
            }
            return create_watchdog_reset_response();
        }
        return ErrorResponse::from_exception(NetworkException(e.what()));
    }
}

template <typename Json>
Json WrappedServer::forward_body(const std::string& endpoint,
                                 const std::string& body,
                                 long timeout_seconds) {
    if (!is_backend_alive()) {
        if (was_watchdog_triggered() || has_backend_process_exited()) {
            if (!was_watchdog_triggered()) {
                request_backend_reset_from_watchdog("backend process exited before request");
            }
            return create_watchdog_reset_response();
        }
        return ErrorResponse::from_exception(ModelNotLoadedException(server_name_));
    }

    BackendRequestScope request_scope(*this, BackendRequestKind::NonStreaming);

    std::string url = get_base_url() + endpoint;
    std::map<std::string, std::string> headers = {{"Content-Type", "application/json"}};

    auto cancel_token = current_request_cancel_context();
    if (cancel_token.cancelled()) {
        LOG(WARNING, "WrappedServer") << "Client request already cancelled before forwarding non-streaming request; aborting." << std::endl;
        return ErrorResponse::create("Request cancelled by client", ErrorType::INVALID_REQUEST);
    }

    try {
        auto response = utils::HttpClient::post(
            url,
            body,
            headers,
            timeout_seconds,
            utils::HttpSecurityPolicy::TrustedLoopback,
            cancel_token);
        note_backend_activity();

        if (response.status_code == 200) {
            return Json::parse(response.body);
        } else {
            // Try to parse error response from backend
            json error_details;
            try {
                error_details = json::parse(response.body);
            } catch (...) {
                error_details = response.body;
            }

            return create_backend_error_response(
                server_name_,
                response.status_code,
                error_details
            );
        }
    } catch (const utils::HttpClientCancellationException& e) {
        LOG(WARNING, "WrappedServer") << "Non-streaming request aborted due to client disconnect: " << e.what() << std::endl;
        return ErrorResponse::create("Request cancelled by client", ErrorType::INVALID_REQUEST);
    } catch (const std::exception& e) {
        const std::string lost_reason =
            was_watchdog_triggered() ? std::string() : backend_lost_reason(e.what(), "request");
        if (was_watchdog_triggered() || !lost_reason.empty()) {
            if (!lost_reason.empty()) {
                request_backend_reset_from_watchdog(lost_reason);
            }
            return create_watchdog_reset_response();
        }
        return ErrorResponse::from_exception(NetworkException(e.what()));
    }
}

json WrappedServer::forward_request(const std::string& endpoint,
                                     const json& request,
                                     long timeout_seconds) {
    return forward_body<json>(endpoint, request.dump(), timeout_seconds);
}

nlohmann::ordered_json WrappedServer::forward_ordered_request(
    const std::string& endpoint,
    const nlohmann::ordered_json& request,
    long timeout_seconds) {
    return forward_body<nlohmann::ordered_json>(endpoint, request.dump(), timeout_seconds);
}

json WrappedServer::forward_multipart_request(const std::string& endpoint,
                                               const std::vector<utils::MultipartField>& fields,
                                               long timeout_seconds) {
    if (!is_backend_alive()) {
        if (was_watchdog_triggered() || has_backend_process_exited()) {
            if (!was_watchdog_triggered()) {
                request_backend_reset_from_watchdog("backend process exited before request");
            }
            return create_watchdog_reset_response();
        }
        return ErrorResponse::from_exception(ModelNotLoadedException(server_name_));
    }

    BackendRequestScope request_scope(*this, BackendRequestKind::NonStreaming);

    std::string url = get_base_url() + endpoint;

    auto cancel_token = current_request_cancel_context();
    if (cancel_token.cancelled()) {
        LOG(WARNING, "WrappedServer") << "Client request already cancelled before forwarding multipart request; aborting." << std::endl;
        return ErrorResponse::create("Request cancelled by client", ErrorType::INVALID_REQUEST);
    }

    try {
        auto response = utils::HttpClient::post_multipart(
            url,
            fields,
            timeout_seconds,
            utils::HttpSecurityPolicy::TrustedLoopback,
            cancel_token);
        note_backend_activity();

        if (response.status_code == 200) {
            return json::parse(response.body);
        } else {
            LOG(ERROR, "WrappedServer") << "Backend returned HTTP " << response.status_code
                      << " for multipart request: " << response.body << std::endl;
            json error_details;
            try {
                error_details = json::parse(response.body);
            } catch (...) {
                error_details = response.body;
            }

            return ErrorResponse::create(
                server_name_ + " request failed",
                ErrorType::BACKEND_ERROR,
                {
                    {"status_code", response.status_code},
                    {"response", error_details}
                }
            );
        }
    } catch (const utils::HttpClientCancellationException& e) {
        LOG(WARNING, "WrappedServer") << "Multipart request aborted due to client disconnect: " << e.what() << std::endl;
        return ErrorResponse::create("Request cancelled by client", ErrorType::INVALID_REQUEST);
    } catch (const std::exception& e) {
        const std::string lost_reason =
            was_watchdog_triggered() ? std::string() : backend_lost_reason(e.what(), "request");
        if (was_watchdog_triggered() || !lost_reason.empty()) {
            if (!lost_reason.empty()) {
                request_backend_reset_from_watchdog(lost_reason);
            }
            return create_watchdog_reset_response();
        }
        return ErrorResponse::from_exception(NetworkException(e.what()));
    }
}

void WrappedServer::forward_streaming_request(const std::string& endpoint,
                                              const std::string& request_body,
                                              httplib::DataSink& sink,
                                              bool sse,
                                              long timeout_seconds,
                                              TelemetryCallback telemetry_callback) {
    if (!is_backend_alive()) {
        if (was_watchdog_triggered() || has_backend_process_exited()) {
            if (!was_watchdog_triggered()) {
                request_backend_reset_from_watchdog("backend process exited before streaming request");
            }
            throw BackendStreamRetryableReset(get_watchdog_reset_reason());
        }

        json error = ErrorResponse::from_exception(ModelNotLoadedException(server_name_));
        std::string error_msg = "data: " + error.dump() + "\n\n";
        sink.write(error_msg.c_str(), error_msg.size());
        sink.done();
        return;
    }

    BackendRequestScope request_scope(*this, BackendRequestKind::Streaming);

    std::string url = get_base_url() + endpoint;
    bool streamed_any_bytes = false;
    auto mark_stream_progress = [this, &streamed_any_bytes]() {
        if (!streamed_any_bytes) {
            set_streaming(true);
        }
        streamed_any_bytes = true;
        note_backend_activity();
    };

    const auto cancel = current_request_cancel_context();
    try {
        if (sse) {
            // Use StreamingProxy to forward the SSE stream with telemetry callback
            // Inference has no fixed total deadline; cancellation remains active.
            StreamingProxy::forward_sse_stream(url, request_body, sink,
                [telemetry_callback](const StreamingProxy::TelemetryData& telemetry) {
                    if (telemetry_callback) {
                        telemetry_callback(telemetry);
                    }
                },
                timeout_seconds,
                mark_stream_progress,
                1000,
                cancel
            );
        } else {
            StreamingProxy::forward_byte_stream(url, request_body, sink, timeout_seconds,
                mark_stream_progress,
                cancel
            );
        }
    } catch (const std::exception& e) {
        // Log the error but don't crash the server
        LOG(ERROR, "WrappedServer") << "Streaming request failed: " << e.what() << std::endl;

        std::string lost_reason;
        if (!was_watchdog_triggered()) {
            lost_reason = !has_backend_process_exited() && is_gpu_hang_or_compute_error(e.what())
                ? "gpu hang or compute error during streaming request"
                : backend_lost_reason(e.what(), "streaming request");
        }
        const bool backend_reset = was_watchdog_triggered() || !lost_reason.empty();
        bool will_retry = backend_reset && !streamed_any_bytes;

        if (telemetry_callback && !will_retry) {
            StreamingProxy::TelemetryData error_telemetry;
            error_telemetry.error_message = e.what();
            telemetry_callback(error_telemetry);
        }

        // Try to send error to client if possible
        try {
            json error;
            if (backend_reset) {
                if (!lost_reason.empty()) {
                    request_backend_reset_from_watchdog(lost_reason);
                }

                // If the backend died before the client received any stream bytes,
                // let the router reload and replay the streaming request once. Once
                // bytes have reached the client, replaying could duplicate tokens or
                // corrupt the SSE protocol, so we only reload for the next request.
                if (!streamed_any_bytes) {
                    throw BackendStreamRetryableReset(get_watchdog_reset_reason());
                }

                error = create_watchdog_reset_response();
            } else {
                error = ErrorResponse::create(std::string(e.what()), "streaming_error");
            }
            std::string error_msg = "data: " + error.dump() + "\n\n";
            sink.write(error_msg.c_str(), error_msg.size());
            sink.done();
        } catch (const BackendStreamRetryableReset&) {
            throw;
        } catch (...) {
            // Sink might be closed, ignore
        }
    }
}

} // namespace lemon
