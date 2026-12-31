#pragma once

#include <lemon/utils/cancel_token.h>
#include <lemon/utils/http_security_policy.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <iomanip>
#include <iostream>
#include <map>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

namespace lemon {
namespace utils {

struct RangeChunk;

struct HttpResponse {
    int status_code = 0;
    std::string body;
    // Response headers, names lowercased.
    std::map<std::string, std::string> headers;

    // Transport status from libcurl. For non-streaming callers this remains
    // CURLE_OK/0 because transport errors are thrown. Streaming callers need the
    // original code so they can distinguish a clean [DONE] from an interrupted
    // backend connection that happened after HTTP headers were received.
    int curl_code = 0;
    std::string curl_error;
};

struct MultipartField {
    std::string name;
    std::string data;
    std::string filename;       // empty for text fields
    std::string content_type;   // empty for text fields
};

// Result of a download operation with detailed error information
struct DownloadResult {
    bool success = false;
    bool cancelled = false;           // True if download was cancelled by user
    std::string error_message;
    std::string curl_error;           // CURL error string if applicable
    int curl_code = 0;                // CURL error code
    long http_code = 0;               // HTTP response code
    size_t bytes_downloaded = 0;      // Bytes downloaded in this attempt
    size_t total_bytes = 0;           // Total file size (if known)
    bool can_resume = false;          // Whether partial download can be resumed
    bool disk_full = false;            // True if download failed due to insufficient disk space
    bool permanent = false;            // Non-recoverable failure (e.g. unsupported protocol, malformed URL); do not retry
};

class HttpClientException : public std::runtime_error {
public:
    HttpClientException(int curl_code, const std::string& message)
        : std::runtime_error(message), curl_code_(curl_code) {}
    int curl_code() const noexcept { return curl_code_; }
private:
    int curl_code_ = 0;
};

class HttpClientCancellationException : public HttpClientException {
public:
    HttpClientCancellationException(int curl_code, const std::string& message)
        : HttpClientException(curl_code, message) {}
};

// The cancellation state lives in utils/cancel_token.h, where the model
// transfer path can name it without naming HTTP.
using RequestCancelToken = CancelToken;

// Progress callback returns bool: true = continue, false = cancel download
using ProgressCallback = std::function<bool(size_t downloaded, size_t total)>;
using StreamCallback = std::function<bool(const char* data, size_t length)>;

struct StreamRequestOptions {
    long total_timeout_ms = 0;
    long connection_timeout_ms = 0;
    bool direct_connection = false;
};

// Download configuration options
struct DownloadOptions {
    static constexpr int kDefaultNoProgressTimeoutSeconds = 600;
    int max_retries = 5;              // Maximum retry attempts
    int initial_retry_delay_ms = 1000; // Initial delay between retries (doubles each time)
    int max_retry_delay_ms = 60000;   // Maximum delay between retries (1 minute)
    bool resume_partial = true;       // Resume partial downloads if possible
    int low_speed_limit = 0;       // Minimum bytes/sec before timeout (disabled — 0 = no limit)
    long low_speed_time = 0;       // Seconds below low_speed_limit before timeout (disabled)
    int connect_timeout = 30;         // Connection timeout in seconds
    int no_progress_timeout = 0;       // 0 uses the legacy value or 600s; -1 disables it
    bool range_retry_on_zero_byte_retry = true; // Retry empty failed attempts with Range: 0-
    bool force_initial_range_request = false;   // Force Range: 0- even on the first attempt
    bool retry_forbidden = false;     // Retry HTTP 403 too, for hosts that 403 a valid file transiently
    // Above 1, a server that honours Range is fetched over this many
    // connections at once. The partial file still only grows in order.
    int connections = 1;

    // Optional content verification. expected_hash accepts plain hex or
    // prefixed values like "sha256:<hex>", "sha1:<hex>", or
    // "git-sha1:<hex>". git-sha1 verifies the Git blob object id, i.e.
    // SHA1("blob <size>\0" + file bytes), which is what Hugging Face uses
    // for non-LFS file ETags. SHA256 is used for LFS objects and release assets.
    std::string expected_hash;
    std::string expected_hash_algorithm;
};

class HttpClient {
public:
    // A request argument of 0 selects the automatic control-plane default.
    // A caller doing inference opts out of an overall duration limit explicitly.
    static constexpr long kNoTimeout = -1;
    static constexpr long kDefaultRequestTimeoutSeconds = 600;
    static constexpr long kDefaultInferenceInactivityTimeoutSeconds = 1800;

    // Legacy compatibility for automatic HTTP and download timeouts. Never
    // apply the legacy setting to an explicit call-site deadline or kNoTimeout.
    static void set_legacy_global_timeout_seconds(long seconds) {
        legacy_global_timeout_seconds_.store(seconds, std::memory_order_relaxed);
    }
    static long legacy_global_timeout_seconds() {
        return legacy_global_timeout_seconds_.load(std::memory_order_relaxed);
    }
    static long legacy_timeout_or_default(long fallback) {
        const long legacy = legacy_global_timeout_seconds();
        return legacy > 0 ? legacy : fallback;
    }

    // A no-total-timeout inference request retains an independent idle guard.
    // The value is captured per request, so runtime changes affect new calls.
    // 0 disables only the idle guard; cancellation and connect timeout remain.
    static void set_inference_io_idle_timeout_seconds(long seconds) {
        inference_io_idle_timeout_seconds_.store(seconds, std::memory_order_relaxed);
    }
    static long inference_io_idle_timeout_seconds() {
        return inference_io_idle_timeout_seconds_.load(std::memory_order_relaxed);
    }

    // Global cap; when set, downloads are also serialized so concurrent
    // transfers cannot exceed it in aggregate.
    static void set_download_rate_limit(int64_t bytes_per_second) {
        download_rate_limit_bytes_per_second_ = bytes_per_second;
    }

    static int64_t get_download_rate_limit() {
        return download_rate_limit_bytes_per_second_.load();
    }

    static void set_download_connections(int connections) {
        download_connections_ = connections;
    }

    static int get_download_connections() {
        return download_connections_.load();
    }

    // max_body_bytes > 0 aborts and throws once the response grows past it.
    // follow_redirects=false pins the request to its original host.
    static HttpResponse get(const std::string& url,
                           const std::map<std::string, std::string>& headers = {},
                           long timeout_seconds = 0,
                           HttpSecurityPolicy policy = HttpSecurityPolicy::ExternalHttpsOnly,
                           size_t max_body_bytes = 0,
                           const RequestCancelToken& cancel = {},
                           bool follow_redirects = true);

    // Simple POST request. Redirects are never followed.
    // 0 uses the automatic request timeout; kNoTimeout disables the total limit.
    static HttpResponse post(
        const std::string& url,
        const std::string& body,
        const std::map<std::string, std::string>& headers = {},
        long timeout_seconds = 300,
        HttpSecurityPolicy policy = HttpSecurityPolicy::ExternalHttpsOnly,
        const RequestCancelToken& cancel = {});

    // Multipart form data POST request. Redirects are never followed.
    static HttpResponse post_multipart(
        const std::string& url,
        const std::vector<MultipartField>& fields,
        long timeout_seconds = 300,
        HttpSecurityPolicy policy = HttpSecurityPolicy::ExternalHttpsOnly,
        const RequestCancelToken& cancel = {});

    // Streaming POST request (calls callback for each chunk as it arrives).
    // on_status fires once, before the first chunk is delivered, so callers can
    // divert an error body instead of forwarding it as payload bytes. Redirects
    // are never followed.
    //
    // out_response_headers, when non-null, is filled with the response headers
    // (names lowercased) before on_status fires, so a caller deciding what to
    // send downstream can see them without waiting for the transfer to finish.
    //
    // This is an upstream inactivity limit, never a total duration limit.
    // 0 selects the automatic request timeout; kNoTimeout uses the inference idle guard.
    // An explicit total deadline is opt-in through options.total_timeout_ms.
    static HttpResponse post_stream(
        const std::string& url,
        const std::string& body,
        StreamCallback stream_callback,
        const std::map<std::string, std::string>& headers = {},
        long timeout_seconds = 300,
        std::function<void(int status_code)> on_status = nullptr,
        HttpSecurityPolicy policy = HttpSecurityPolicy::ExternalHttpsOnly,
        std::function<bool()> should_cancel = nullptr,
        std::map<std::string, std::string>* out_response_headers = nullptr,
        const StreamRequestOptions& options = {});

    // Download file to disk with automatic retry and resume support
    // Verifies a file against an expected digest using the same algorithm
    // parsing and digests as download_file, so a transfer that does not go over
    // HTTP can still honour a manifest hash. Returns true when the file matches
    // or nothing was expected; `error` describes a mismatch or a malformed
    // expectation. A read failure is not proof of a mismatched digest.
    static bool verify_file_digest(const std::string& path,
                                   const std::string& algorithm,
                                   const std::string& value,
                                   std::string& error,
                                   const CancelToken& cancel = {},
                                   bool* mismatch = nullptr);

    // A cancelled token stops the transfer between attempts and on the next
    // progress tick; the partial file survives for a later resume.
    static DownloadResult download_file(const std::string& url,
                                        const std::string& output_path,
                                        ProgressCallback callback = nullptr,
                                        const std::map<std::string, std::string>& headers = {},
                                        const DownloadOptions& options = DownloadOptions(),
                                        HttpSecurityPolicy policy = HttpSecurityPolicy::ExternalHttpsOnly,
                                        const CancelToken& cancel = CancelToken());

    // Check if URL is reachable. Redirects are never followed; with accept_redirect,
    // a 3xx answer also counts as reachable.
    static bool is_reachable(
        const std::string& url,
        int timeout_seconds = 5,
        HttpSecurityPolicy policy = HttpSecurityPolicy::ExternalHttpsOnly,
        bool accept_redirect = false);
    // As above; `outcome` describes the attempt: the libcurl error, or the HTTP status.
    static bool is_reachable(
        const std::string& url,
        int timeout_seconds,
        HttpSecurityPolicy policy,
        bool accept_redirect,
        std::string& outcome);

private:
    static std::atomic<int64_t> download_rate_limit_bytes_per_second_;
    static std::atomic<long> inference_io_idle_timeout_seconds_;
    static std::atomic<long> legacy_global_timeout_seconds_;
    static std::atomic<int> download_connections_;

    // Single download attempt, may resume from offset
    static DownloadResult download_attempt(const std::string& url,
                                           const std::string& output_path,
                                           size_t resume_from,
                                           ProgressCallback callback,
                                           const std::map<std::string, std::string>& headers,
                                           const DownloadOptions& options,
                                           bool initial_range_request,
                                           HttpSecurityPolicy policy,
                                           const CancelToken& cancel,
                                           RangeChunk* chunk = nullptr);

    // Parallel range download into output_path from `prefix` on. Returns false
    // when the caller should continue on one connection; otherwise `result`
    // holds the outcome.
    static bool download_parallel(const std::string& url,
                                  const std::string& output_path,
                                  size_t prefix,
                                  const ProgressCallback& callback,
                                  const std::map<std::string, std::string>& headers,
                                  const DownloadOptions& options,
                                  HttpSecurityPolicy policy,
                                  const CancelToken& cancel,
                                  DownloadResult& result);
};

// Creates a throttled progress callback that prints at most once per second.
// The resume_offset is added to show total progress when resuming.
// Always returns true (never cancels) - for console output only.
inline ProgressCallback create_throttled_progress_callback(size_t resume_offset = 0) {
    auto last_print_time = std::make_shared<std::chrono::steady_clock::time_point>(
        std::chrono::steady_clock::now());
    auto printed_final = std::make_shared<bool>(false);
    auto offset = std::make_shared<size_t>(resume_offset);

    return [last_print_time, printed_final, offset](size_t current, size_t total) -> bool {
        size_t adjusted_current = current + *offset;
        size_t adjusted_total = total + *offset;

        if (adjusted_total > 0) {
            auto now = std::chrono::steady_clock::now();
            auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                now - *last_print_time);

            bool is_complete = (adjusted_current >= adjusted_total);

            if (is_complete && *printed_final) {
                return true;  // Continue (already printed final)
            }

            if (elapsed.count() >= 1000 || (is_complete && !*printed_final)) {
                int percent = is_complete ? 100 : static_cast<int>((adjusted_current * 100) / adjusted_total);
                double mb_current = adjusted_current / (1024.0 * 1024.0);
                double mb_total = adjusted_total / (1024.0 * 1024.0);
                std::cout << "  Progress: " << percent << "% ("
                         << std::fixed << std::setprecision(1)
                         << mb_current << "/" << mb_total << " MB)" << std::endl;
                *last_print_time = now;

                if (is_complete) {
                    *printed_final = true;
                }
            }
        }
        return true;  // Always continue (console callback never cancels)
    };
}

// Global flag: set from signal handler to cancel in-progress model downloads.
// Checked by the libcurl progress callback during transfer.
extern std::atomic<bool> g_download_cancelled;

} // namespace utils
} // namespace lemon
