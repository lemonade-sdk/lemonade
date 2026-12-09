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
#include <system_error>
#include <vector>

namespace lemon {
namespace utils {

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
    bool ranges_unsupported = false;   // Origin ignored Range; caller should use the single-stream path
    int max_parts_used = 1;            // Peak concurrent connections during the transfer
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

constexpr int kDefaultParallelParts = 16;

// Download configuration options
struct DownloadOptions {
    int max_retries = 5;              // Maximum retry attempts
    int initial_retry_delay_ms = 1000; // Initial delay between retries (doubles each time)
    int max_retry_delay_ms = 60000;   // Maximum delay between retries (1 minute)
    bool resume_partial = true;       // Resume partial downloads if possible
    int low_speed_limit = 0;       // Minimum bytes/sec before timeout (disabled — 0 = no limit)
    int low_speed_time = 0;        // Seconds below low_speed_limit before timeout (disabled)
    int connect_timeout = 30;         // Connection timeout in seconds
    int no_progress_timeout = 0;       // Seconds without byte progress before aborting; 0 uses the default timeout
    bool range_retry_on_zero_byte_retry = true; // Retry empty failed attempts with Range: 0-
    bool force_initial_range_request = false;   // Force Range: 0- even on the first attempt
    bool retry_forbidden = false;     // Retry HTTP 403 too, for hosts that 403 a valid file transiently

    // Optional content verification. expected_hash accepts plain hex or
    // prefixed values like "sha256:<hex>", "sha1:<hex>", or
    // "git-sha1:<hex>". git-sha1 verifies the Git blob object id, i.e.
    // SHA1("blob <size>\0" + file bytes), which is what Hugging Face uses
    // for non-LFS file ETags. SHA256 is used for LFS objects and release assets.
    std::string expected_hash;
    std::string expected_hash_algorithm;

    // 1 keeps the single-stream transfer. Parallelism is skipped (not failed)
    // when the origin ignores Range, the size is unknown, the file is too small
    // to split, or a rate limit is configured.
    int parallel_parts = 1;
    size_t parallel_min_bytes_per_part = 32ull * 1024 * 1024;

    // Bytes fetched over one connection before trying several, which are kept only
    // if they turn out faster. 0 opens several from the start.
    size_t parallel_probe_bytes = 8ull * 1024 * 1024;

    // Skips the HEAD probe when non-zero.
    size_t expected_total_bytes = 0;
};

class HttpClient {
public:
    // curl reads CURLOPT_TIMEOUT 0 as "no timeout", which collides with the
    // 0-means-default convention every request method here uses. A caller that
    // genuinely wants to block indefinitely passes this instead.
    static constexpr long kNoTimeout = -1;

    static void set_default_timeout(long timeout_seconds) {
        default_timeout_seconds_ = timeout_seconds;
    }

    static long get_default_timeout() {
        return default_timeout_seconds_;
    }

    // Global cap; when set, downloads are also serialized so concurrent
    // transfers cannot exceed it in aggregate.
    static void set_download_rate_limit(int64_t bytes_per_second) {
        download_rate_limit_bytes_per_second_ = bytes_per_second;
    }

    static int64_t get_download_rate_limit() {
        return download_rate_limit_bytes_per_second_.load();
    }

    // Simple GET request. timeout_seconds=0 (default) uses default_timeout_seconds_.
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
    // timeout_seconds=0 uses default_timeout_seconds_, as in get(); pass
    // kNoTimeout to opt out deliberately.
    static HttpResponse post(
        const std::string& url,
        const std::string& body,
        const std::map<std::string, std::string>& headers = {},
        long timeout_seconds = 300,
        HttpSecurityPolicy policy = HttpSecurityPolicy::ExternalHttpsOnly,
        const RequestCancelToken& cancel = {});

    // Multipart form data POST request. Redirects are never followed.
    // timeout_seconds=0 uses default_timeout_seconds_.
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
    // timeout_seconds bounds upstream silence. A total deadline is opt-in
    // through options.total_timeout_ms. Zero silence timeout uses the default.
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
    // expectation.
    static bool verify_file_digest(const std::string& path,
                                   const std::string& algorithm,
                                   const std::string& value,
                                   std::string& error);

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

private:
    static std::atomic<long> default_timeout_seconds_;
    static std::atomic<int64_t> download_rate_limit_bytes_per_second_;

    // Downloads one file over concurrent ranged connections.
    static DownloadResult download_parallel(const std::string& url,
                                            const std::string& partial_path,
                                            size_t total_size,
                                            int parts,
                                            ProgressCallback callback,
                                            const std::map<std::string, std::string>& headers,
                                            const DownloadOptions& options,
                                            HttpSecurityPolicy policy,
                                            const CancelToken& cancel);

    // Single download attempt, may resume from offset
    static DownloadResult download_attempt(const std::string& url,
                                           const std::string& output_path,
                                           size_t resume_from,
                                           ProgressCallback callback,
                                           const std::map<std::string, std::string>& headers,
                                           const DownloadOptions& options,
                                           bool initial_range_request,
                                           HttpSecurityPolicy policy,
                                           const CancelToken& cancel);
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

// Bytes of an unfinished download that have actually arrived, given the path the file
// will have once it is finished. A parallel download pre-sizes its file, so the size on
// disk does not answer this.
size_t partial_bytes_on_disk(const std::string& output_path);

// Where the progress of an unfinished parallel download is recorded.
std::string part_journal_path(const std::string& partial_path);

// Removes an unfinished download's staged file, then its journal. The journal stays
// when the staged file cannot go: without it a pre-sized file reads as finished.
bool remove_staged_download(const std::string& partial_path, std::error_code& ec);

// Global flag: set from signal handler to cancel in-progress model downloads.
// Checked by the libcurl progress callback during transfer.
extern std::atomic<bool> g_download_cancelled;

} // namespace utils
} // namespace lemon
