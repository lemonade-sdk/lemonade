#pragma once

#include <atomic>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <queue>
#include <string>
#include <thread>
#include <unordered_map>

#include <nlohmann/json.hpp>

#include "log_stream.h"
#include "realtime_session.h"

// libwebsockets opaque types. The real <libwebsockets.h> header is only
// included by websocket_server.cpp: a libwebsockets built against GnuTLS
// typedefs SSL/SSL_CTX/BIO/X509 to GnuTLS types, which collides with the
// OpenSSL types cpp-httplib pulls in. No translation unit may see both.
struct lws;
struct lws_context;
struct lws_vhost;

namespace lemon {

using json = nlohmann::json;

// Forward declaration
class Router;

/**
 * Per-session data allocated by libwebsockets for each connection.
 * Must be a POD type — libwebsockets uses malloc/free, not new/delete.
 */
struct PerSessionData {
    char connection_id[32];
    bool authenticated;
};

/**
 * Shared WebSocket server for realtime audio transcription and log streaming.
 * Multiplexes /realtime (OpenAI Realtime API) and /logs/stream endpoints.
 */
class WebSocketServer {
public:
    WebSocketServer(Router* router, const std::string& host, int requested_port);
    ~WebSocketServer();

    // Non-copyable
    WebSocketServer(const WebSocketServer&) = delete;
    WebSocketServer& operator=(const WebSocketServer&) = delete;

    /**
     * Start the WebSocket server.
     * Binds to an OS-assigned port (port 0).
     * @return true if started successfully
     */
    bool start();

    /**
     * Stop the WebSocket server.
     */
    void stop();

    /**
     * Check if the server is running.
     */
    bool is_running() const { return running_.load(); }

    /**
     * Get the server port.
     * Only valid after start() returns true.
     */
    int get_port() const { return port_; }

    /**
     * Adopt an already-accepted TCP socket carrying an HTTP WebSocket
     * upgrade request (bytes unconsumed). Used by the main HTTP server to
     * upgrade /realtime and /logs/stream connections on its own port.
     * Thread-safe; ownership of the socket transfers on success.
     */
    bool adopt_socket(intptr_t fd);

    // libwebsockets callback (public — referenced by file-scope protocols array).
    // The reason is passed as int so this header needs no libwebsockets types.
    static int ws_callback(struct lws* wsi, int reason,
                           void* user, void* in, size_t len);

    /**
     * Broadcast a completed trace span to all authorized subscribers.
     */
    void broadcast_span(const json& span);

    /**
     * Check if there are any active WebSocket clients subscribed to spans.
     */
    bool has_span_listeners();

    /**
     * Check if a path corresponds to a valid WebSocket upgrade endpoint.
     */
    static bool is_websocket_path(const std::string& path);
private:
    enum class ConnectionKind {
        invalid,
        realtime,
        logs,
        spans,
    };

    struct ConnectionState {
        ConnectionKind kind = ConnectionKind::invalid;
        std::string realtime_session_id;
        std::string log_subscriber_id;
        std::string authenticated_token;
        std::string authenticated_token_hash;
        std::string client_session_id;
        bool authenticated = false;
    };

    int port_;
    std::string host_;
    std::string api_key_;
    std::string admin_api_key_;
    std::unique_ptr<RealtimeSessionManager> session_manager_;
    struct lws_context* context_{nullptr};
    struct lws_vhost* vhost_{nullptr};
    std::thread service_thread_;
    std::atomic<bool> running_{false};
    std::atomic<bool> writable_dispatch_pending_{false};
    std::mutex context_mutex_;

    // Sockets handed over by the HTTP server, adopted on the service thread
    std::queue<intptr_t> pending_adoptions_;
    std::mutex adoption_mutex_;

    // Pending authenticated tokens captured during handshake prior to session establishment
    std::unordered_map<struct lws*, std::string> pending_authenticated_tokens_;
    std::unordered_map<std::string, ConnectionState> connection_states_;
    // Map connection IDs to lws wsi pointers for sending
    std::unordered_map<std::string, struct lws*> connection_websockets_;
    // Per-connection outbound message queues (deferred write pattern)
    std::unordered_map<std::string, std::queue<std::string>> message_queues_;
    // Per-connection inbound reassembly buffers (libwebsockets may fragment frames)
    std::unordered_map<std::string, std::string> receive_buffers_;
    std::mutex connections_mutex_;
    bool telemetry_listener_registered_{false};

    // Handle new WebSocket connection
    void handle_connection(const std::string& connection_id, struct lws* wsi, const std::string& initial_token = "", bool initial_authenticated = false);

    // Handle incoming WebSocket message
    void handle_message(const std::string& connection_id, const std::string& msg);

    // Handle WebSocket connection close
    void handle_close(const std::string& connection_id);

    // Handle writable callback — flush message queue
    void handle_writable(const std::string& connection_id, struct lws* wsi);

    bool authenticate_connection(struct lws* wsi, std::string& out_token, bool& out_authenticated) const;
    static std::optional<std::string> get_header(struct lws* wsi, int token);
    static std::optional<std::string> get_protocol_credential(struct lws* wsi);
    static std::optional<std::string> get_url_arg(struct lws* wsi, const char* name);
    static std::string get_request_path(struct lws* wsi);
    std::string strip_bearer_prefix(const std::string& token) const;
    std::string extract_token_from_wsi(struct lws* wsi) const;
    static ConnectionKind classify_path(const std::string& path);

    // Send JSON message to WebSocket by connection ID
    void send_json(const std::string& connection_id, const json& msg);

    void handle_log_subscribe(const std::string& connection_id,
                              std::optional<uint64_t> after_seq);
    void handle_realtime_connection(const std::string& connection_id,
                                    struct lws* wsi);
    void schedule_pending_writes();
    void update_telemetry_listener_registration();
    void drain_pending_adoptions();

    // Service loop run in background thread
    void service_loop();
};

bool is_websocket_endpoint(const std::string& path);

} // namespace lemon
