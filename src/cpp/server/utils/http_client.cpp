#include <lemon/utils/http_client.h>
#include <lemon/utils/path_utils.h>
#include <lemon/utils/safe_fs.h>
#include <lemon/utils/aixlog.hpp>
#include <curl/curl.h>
#include <iomanip>
#include <sstream>
#include <stdexcept>
#include <iostream>
#include <limits>
#include <map>
#include <thread>
#include <chrono>
#include <filesystem>
#include <algorithm>
#include <cctype>
#include <condition_variable>
#include <cstdio>
#include <fstream>
#include <memory>
#include <mutex>
#include <optional>
#include <string_view>
#include <vector>
#include <openssl/evp.h>

namespace fs = std::filesystem;

namespace lemon {
namespace utils {

std::atomic<bool> g_download_cancelled{false};

std::atomic<int64_t> HttpClient::download_rate_limit_bytes_per_second_{0};
std::atomic<long> HttpClient::inference_io_idle_timeout_seconds_{
    HttpClient::kDefaultInferenceInactivityTimeoutSeconds};
std::atomic<long> HttpClient::legacy_global_timeout_seconds_{0};

std::atomic<int> HttpClient::download_connections_{1};

// Serializes transfers so concurrent downloads cannot exceed the cap in aggregate.
static std::mutex g_download_gate;

namespace {

// Bounds the TCP handshake so an unroutable host cannot hold a worker for the
// full request timeout.
constexpr long kConnectTimeoutSeconds = 30;

// Only the previously global-dependent default inherits the legacy override.
// Explicit deadlines and unlimited inference retain their own semantics.
long effective_timeout(long timeout_seconds) {
    if (timeout_seconds == HttpClient::kNoTimeout) {
        return 0;
    }
    return timeout_seconds > 0 ? timeout_seconds
                               : HttpClient::legacy_timeout_or_default(HttpClient::kDefaultRequestTimeoutSeconds);
}

static std::string trim_copy(const std::string& value) {
    const auto first = value.find_first_not_of(" \t\r\n\"'");
    if (first == std::string::npos) {
        return "";
    }
    const auto last = value.find_last_not_of(" \t\r\n\"'");
    return value.substr(first, last - first + 1);
}

static std::string lower_copy(std::string value) {
    std::transform(value.begin(), value.end(), value.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    return value;
}

static size_t curl_off_to_size(curl_off_t value) {
    return value > 0 ? static_cast<size_t>(value) : 0;
}

static bool is_hex_digest(const std::string& value, size_t expected_len) {
    if (value.size() != expected_len) {
        return false;
    }
    return std::all_of(value.begin(), value.end(), [](unsigned char c) {
        return std::isxdigit(c) != 0;
    });
}

struct ExpectedHash {
    std::string algorithm;
    std::string value;

    bool present() const { return !algorithm.empty() && !value.empty(); }
};

struct HashCheckResult {
    bool ok = false;
    std::string actual;
    std::string error;
};

static ExpectedHash parse_expected_hash(const DownloadOptions& options) {
    std::string algorithm = lower_copy(trim_copy(options.expected_hash_algorithm));
    std::string value = lower_copy(trim_copy(options.expected_hash));

    const auto colon = value.find(':');
    if (colon != std::string::npos) {
        const std::string prefix = lower_copy(trim_copy(value.substr(0, colon)));
        if (!prefix.empty() && algorithm.empty()) {
            algorithm = prefix;
        }
        value = trim_copy(value.substr(colon + 1));
    }

    if (algorithm == "sha-256") algorithm = "sha256";
    if (algorithm == "sha-1") algorithm = "sha1";
    if (algorithm == "gitsha1" || algorithm == "git-sha") algorithm = "git-sha1";

    if (!algorithm.empty() &&
        algorithm != "sha256" &&
        algorithm != "sha1" &&
        algorithm != "git-sha1") {
        return {};
    }

    if (algorithm.empty()) {
        if (is_hex_digest(value, 64)) {
            algorithm = "sha256";
        } else if (is_hex_digest(value, 40)) {
            algorithm = "sha1";
        }
    }

    if ((algorithm == "sha256" && !is_hex_digest(value, 64)) ||
        ((algorithm == "sha1" || algorithm == "git-sha1") && !is_hex_digest(value, 40))) {
        return {};
    }

    return {algorithm, value};
}


static std::string bytes_to_hex(const unsigned char* bytes, size_t len) {
    std::ostringstream oss;
    oss << std::hex << std::setfill('0');
    for (size_t i = 0; i < len; ++i) {
        oss << std::setw(2) << static_cast<unsigned int>(bytes[i]);
    }
    return oss.str();
}

static HashCheckResult digest_file_with_library(const fs::path& path,
                                                const ExpectedHash& expected,
                                                const std::string& git_blob_prefix,
                                                const CancelToken& cancel) {
    HashCheckResult result;

    const EVP_MD* md =
        (expected.algorithm == "sha256") ? EVP_sha256() :
        (expected.algorithm == "sha1" || expected.algorithm == "git-sha1") ? EVP_sha1() :
        nullptr;

    if (!md) {
        result.error = "unsupported hash algorithm: " + expected.algorithm;
        return result;
    }

    std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)> ctx(
        EVP_MD_CTX_new(), &EVP_MD_CTX_free);
    if (!ctx || EVP_DigestInit_ex(ctx.get(), md, nullptr) != 1) {
        result.error = "failed to initialize OpenSSL digest context";
        return result;
    }

    if (!git_blob_prefix.empty() &&
        EVP_DigestUpdate(ctx.get(), git_blob_prefix.data(), git_blob_prefix.size()) != 1) {
        result.error = "failed to hash Git blob prefix with OpenSSL";
        return result;
    }

    std::unique_ptr<std::FILE, decltype(&std::fclose)> file(open_private_file(path, "rb"),
                                                            &std::fclose);
    if (!file) {
        result.error = "failed to open file for hash verification";
        return result;
    }

    constexpr size_t buffer_size = 1024 * 1024;
    std::vector<unsigned char> buffer(buffer_size);
    for (;;) {
        if (cancel.cancelled()) {
            throw HttpClientCancellationException(CURLE_ABORTED_BY_CALLBACK, "Download cancelled");
        }
        const size_t count = std::fread(buffer.data(), 1, buffer.size(), file.get());
        if (count > 0 && EVP_DigestUpdate(ctx.get(), buffer.data(), count) != 1) {
            result.error = "failed while hashing file with OpenSSL";
            return result;
        }
        if (count < buffer.size()) {
            break;
        }
    }
    if (std::ferror(file.get())) {
        result.error = "failed while reading file for hash verification";
        return result;
    }

    unsigned char digest[EVP_MAX_MD_SIZE] = {};
    unsigned int digest_len = 0;
    if (EVP_DigestFinal_ex(ctx.get(), digest, &digest_len) != 1) {
        result.error = "failed to finalize OpenSSL digest";
        return result;
    }

    result.actual = bytes_to_hex(digest, static_cast<size_t>(digest_len));
    result.ok = (lower_copy(result.actual) == expected.value);
    return result;
}

static HashCheckResult calculate_file_hash(const fs::path& path, const ExpectedHash& expected,
                                           const CancelToken& cancel) {
    HashCheckResult result;
    if (!expected.present()) {
        result.ok = true;
        return result;
    }

    std::string git_blob_prefix;
    if (expected.algorithm == "git-sha1") {
        std::error_code ec;
        const auto size = fs::file_size(path, ec);
        if (ec) {
            result.error = "failed to get file size for git-sha1 verification: " + ec.message();
            return result;
        }
        git_blob_prefix = "blob " + std::to_string(size) + std::string(1, '\0');
    }

    result = digest_file_with_library(path, expected, git_blob_prefix, cancel);
    if (!result.ok && result.error.empty()) {
        result.error = "hash mismatch: expected " + expected.algorithm + ":" + expected.value +
                       ", got " + expected.algorithm + ":" + result.actual;
    }
    return result;
}

static HashCheckResult verify_file_hash(const fs::path& path, const ExpectedHash& expected,
                                        const CancelToken& cancel) {
    auto result = calculate_file_hash(path, expected, cancel);
    if (!expected.present() || result.ok) {
        return result;
    }
    LOG(ERROR, "Download") << "Content verification failed for " << path.string()
                            << ": " << result.error << std::endl;
    return result;
}

} // namespace

// Callback for writing response data to string
static size_t write_callback(void* contents, size_t size, size_t nmemb, void* userp) {
    size_t total_size = size * nmemb;
    std::string* str = static_cast<std::string*>(userp);
    str->append(static_cast<char*>(contents), total_size);
    return total_size;
}

// Collects response headers into HttpResponse::headers, lowercasing names so
// lookups do not depend on the casing a given provider happens to send.
static size_t response_header_callback(char* buffer, size_t size, size_t nitems,
                                       void* userdata) {
    const size_t total = size * nitems;
    auto* headers = static_cast<std::map<std::string, std::string>*>(userdata);
    if (!headers) {
        return total;
    }

    std::string line(buffer, total);
    const size_t colon = line.find(':');
    if (colon == std::string::npos) {
        // Status line, or the blank line ending a header block. A redirect or
        // an informational 1xx starts a fresh block, so drop what came before.
        if (line.rfind("HTTP/", 0) == 0) {
            headers->clear();
        }
        return total;
    }

    std::string name = line.substr(0, colon);
    for (auto& c : name) c = std::tolower(static_cast<unsigned char>(c));

    std::string value = line.substr(colon + 1);
    const size_t first = value.find_first_not_of(" \t");
    const size_t last = value.find_last_not_of(" \t\r\n");
    value = (first == std::string::npos) ? std::string()
                                         : value.substr(first, last - first + 1);

    (*headers)[name] = value;
    return total;
}

struct ProgressData;

// Bytes [first, last] fetched into memory instead of the file. download_attempt
// fills in where they came from after redirects, whether the caller's
// credentials are still owed there, the file's total size, and whether a
// failure is worth retrying.
struct RangeChunk {
    // Reused across chunks so a worker keeps its connection alive.
    CURL* curl = nullptr;
    size_t first = 0;
    size_t last = 0;
    std::string buffer;
    std::atomic<size_t>* received = nullptr;
    std::string url;
    bool credentials_live = false;
    size_t total = 0;
    bool transient = false;
};

// Where downloaded bytes land, and whether the current response is a hop
// whose body must never reach the file.
struct DownloadSink {
    FILE* file = nullptr;
    RangeChunk* chunk = nullptr;
    ProgressData* prog = nullptr;
};

// Lowercased scheme://host[:port] with the default port made explicit; the
// comparison behind "same origin" when a redirect decides credentials.
static std::string url_origin(const std::string& url) {
    const size_t scheme_end = url.find("://");
    if (scheme_end == std::string::npos) {
        return "";
    }
    std::string scheme = url.substr(0, scheme_end);
    std::transform(scheme.begin(), scheme.end(), scheme.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });

    const size_t host_start = scheme_end + 3;
    const size_t path_start = url.find_first_of("/?#", host_start);
    std::string authority = url.substr(host_start,
                                       path_start == std::string::npos ? std::string::npos
                                                                       : path_start - host_start);
    const size_t at = authority.rfind('@');
    if (at != std::string::npos) {
        authority = authority.substr(at + 1);
    }

    std::string host;
    std::string port;
    if (!authority.empty() && authority[0] == '[') {
        const size_t close = authority.find(']');
        host = authority.substr(0, close == std::string::npos ? std::string::npos : close + 1);
        const std::string rest = close == std::string::npos ? "" : authority.substr(close + 1);
        if (!rest.empty() && rest[0] == ':') {
            port = rest.substr(1);
        }
    } else {
        const size_t colon = authority.rfind(':');
        host = colon == std::string::npos ? authority : authority.substr(0, colon);
        port = colon == std::string::npos ? "" : authority.substr(colon + 1);
    }
    std::transform(host.begin(), host.end(), host.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    if (port.empty()) {
        port = (scheme == "https") ? "443" : "80";
    }
    return scheme + "://" + host + ":" + port;
}

static bool is_redirect_status(long status) {
    return status == 301 || status == 302 || status == 303 || status == 307 || status == 308;
}

// The schemes a policy lets a redirect land on. Following hops by hand means
// nobody else enforces this, so an unlisted scheme fails the transfer.
static bool redirect_target_allowed(HttpSecurityPolicy policy, const std::string& url) {
    const std::string origin = url_origin(url);
    if (origin.empty()) {
        return false;
    }
    if (origin.rfind("https://", 0) == 0) {
        return true;
    }
    return policy == HttpSecurityPolicy::AllowInsecureHttp && origin.rfind("http://", 0) == 0;
}

struct ResponseProgress {
    const RequestCancelToken* cancel = nullptr;
    const std::function<bool()>* should_cancel = nullptr;
    long inactivity_seconds = 0;
    curl_off_t received_bytes = 0;
    curl_off_t uploaded_bytes = 0;
    std::chrono::steady_clock::time_point last_received = std::chrono::steady_clock::now();
    bool timed_out = false;
};

static int response_progress_callback(void* clientp, curl_off_t, curl_off_t dlnow,
                                      curl_off_t, curl_off_t ulnow) {
    auto* data = static_cast<ResponseProgress*>(clientp);
    if (!data) return 0;

    try {
        if ((data->cancel && data->cancel->cancelled()) ||
            (data->should_cancel && *data->should_cancel && (*data->should_cancel)())) {
            return 1;
        }
    } catch (...) {
        // A cancellation callback must never throw through libcurl.
        return 1;
    }

    const auto now = std::chrono::steady_clock::now();
    if (dlnow > data->received_bytes || ulnow > data->uploaded_bytes) {
        data->received_bytes = dlnow;
        data->uploaded_bytes = ulnow;
        data->last_received = now;
    }
    if (data->inactivity_seconds > 0 &&
        std::chrono::duration_cast<std::chrono::seconds>(now - data->last_received).count() >=
            data->inactivity_seconds) {
        data->timed_out = true;
        return 1;
    }
    return 0;
}

struct ResponseHeaderData {
    std::map<std::string, std::string>* headers;
    ResponseProgress* progress;
};

static size_t response_activity_header_callback(
    char* buffer, size_t size, size_t nitems, void* userdata) {
    auto* data = static_cast<ResponseHeaderData*>(userdata);
    data->progress->last_received = std::chrono::steady_clock::now();
    return response_header_callback(buffer, size, nitems, data->headers);
}

static void enable_response_progress(CURL* curl, ResponseProgress& progress) {
    curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, response_progress_callback);
    curl_easy_setopt(curl, CURLOPT_XFERINFODATA, &progress);
    curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
}

namespace {

bool same_ignore_case(std::string_view text, std::string_view expected) {
    return text.size() == expected.size() &&
           std::equal(text.begin(), text.end(), expected.begin(),
                      [](unsigned char a, unsigned char b) {
                          return std::tolower(a) == std::tolower(b);
                      });
}

// The offset `bytes 400-999/1000` starts its body at. `bytes */1000` serves no
// range and has no offset.
bool content_range_offset(const std::string& value, curl_off_t& offset) {
    size_t pos = value.find_first_not_of(" \t");
    if (pos == std::string::npos) return false;
    size_t unit_end = pos;
    while (unit_end < value.size() && std::isalpha(static_cast<unsigned char>(value[unit_end]))) {
        ++unit_end;
    }
    if (!same_ignore_case(std::string_view(value).substr(pos, unit_end - pos), "bytes")) {
        return false;
    }
    pos = value.find_first_not_of(" \t", unit_end);
    if (pos == std::string::npos || value[pos] == '*') return false;

    curl_off_t first = 0;
    const size_t digits_begin = pos;
    size_t digits = pos;
    for (; digits < value.size() && std::isdigit(static_cast<unsigned char>(value[digits]));
         ++digits) {
        const curl_off_t numeral = value[digits] - '0';
        if (first > (std::numeric_limits<curl_off_t>::max() - numeral) / 10) return false;
        first = first * 10 + numeral;
    }
    if (digits == digits_begin || digits >= value.size() || value[digits] != '-') return false;
    offset = first;
    return true;
}

// The total `bytes 400-999/1000` names; `bytes 400-999/*` has none.
bool content_range_total(const std::string& value, curl_off_t& total) {
    const size_t slash = value.find('/');
    if (slash == std::string::npos) return false;
    curl_off_t parsed = 0;
    size_t pos = slash + 1;
    for (; pos < value.size() && std::isdigit(static_cast<unsigned char>(value[pos])); ++pos) {
        const curl_off_t numeral = value[pos] - '0';
        if (parsed > (std::numeric_limits<curl_off_t>::max() - numeral) / 10) return false;
        parsed = parsed * 10 + numeral;
    }
    if (pos == slash + 1) return false;
    total = parsed;
    return true;
}

}  // namespace

struct ProgressData {
    ProgressCallback callback;
    const CancelToken* cancel = nullptr;
    bool redirecting_body = false;
    bool cancelled = false;
    bool stalled = false;
    long stalled_after = 0;
    bool expect_partial_response = false;
    bool range_ignored = false;
    // A resumed transfer accepts a body from the one offset it asked for.
    curl_off_t requested_offset = 0;
    bool range_offset_matches = false;
    bool range_mismatch = false;
    curl_off_t range_total = 0;
    long current_response_code = 0;
    long no_progress_timeout = 0;
    long legacy_first_byte_timeout = 0;
    bool waiting_for_first_byte = false;
    curl_off_t last_downloaded = 0;
    std::chrono::steady_clock::time_point last_progress_time = std::chrono::steady_clock::now();
};

// Callback for writing to file
static size_t write_file_callback(void* ptr, size_t size, size_t nmemb, void* stream) {
    auto* sink = static_cast<DownloadSink*>(stream);
    if (sink->prog != nullptr && (sink->prog->range_ignored || sink->prog->range_mismatch)) {
        return 0;
    }
    if (sink->prog != nullptr && sink->prog->redirecting_body) {
        return size * nmemb;
    }
    if (sink->chunk != nullptr) {
        RangeChunk& chunk = *sink->chunk;
        const size_t bytes = size * nmemb;
        if (chunk.buffer.size() + bytes > chunk.last - chunk.first + 1) {
            return 0;
        }
        chunk.buffer.append(static_cast<const char*>(ptr), bytes);
        if (chunk.received != nullptr) {
            chunk.received->fetch_add(bytes);
        }
        return bytes;
    }
    size_t written = fwrite(ptr, size, nmemb, sink->file);
    return written;
}


static fs::path get_disk_space_probe_path(const fs::path& output_path) {
    fs::path probe_path = output_path.parent_path();
    if (!probe_path.empty()) {
        return probe_path;
    }

    std::error_code ec;
    fs::path current_path = fs::current_path(ec);
    if (!ec && !current_path.empty()) {
        return current_path;
    }

    return fs::path(".");
}

static size_t header_callback(char* buffer, size_t size, size_t nitems, void* userdata) {
    const size_t total = size * nitems;
    ProgressData* data = static_cast<ProgressData*>(userdata);
    if (!data || total == 0) {
        return total;
    }

    std::string line(buffer, total);

    if (line.rfind("HTTP/", 0) == 0) {
        data->waiting_for_first_byte = false;
        data->current_response_code = 0;
        data->last_progress_time = std::chrono::steady_clock::now();

        std::istringstream iss(line);
        std::string http_version;
        long status_code = 0;
        iss >> http_version >> status_code;
        data->current_response_code = status_code;
        data->redirecting_body = status_code >= 300 && status_code < 400 && status_code != 304;
        // Through an HTTP CONNECT proxy libcurl hands over `200 Connection established` before
        // the origin speaks, and a verdict carried past this line rejects a good 206.
        data->range_ignored = data->expect_partial_response && status_code >= 200 &&
                              status_code < 300 && status_code != 206;
        data->range_offset_matches = false;
        data->range_mismatch = false;
        data->range_total = 0;
        return total;
    }

    if (data->expect_partial_response) {
        const size_t colon = line.find(':');
        if (colon != std::string::npos &&
            same_ignore_case(std::string_view(line.data(), colon), "content-range")) {
            curl_off_t offset = 0;
            data->range_offset_matches = content_range_offset(line.substr(colon + 1), offset) &&
                                         offset == data->requested_offset;
            content_range_total(line.substr(colon + 1), data->range_total);
        }
    }

    if (line == "\r\n" || line == "\n") {
        // Settled from the headers, before a body byte can land.
        data->range_mismatch = data->expect_partial_response &&
                               data->current_response_code == 206 && !data->range_offset_matches;

        const bool response_can_have_body =
            data->current_response_code >= 200 &&
            data->current_response_code < 300 &&
            data->current_response_code != 204 &&
            data->current_response_code != 304;

        if (response_can_have_body) {
            data->waiting_for_first_byte = data->legacy_first_byte_timeout > 0;
            data->last_progress_time = std::chrono::steady_clock::now();
        }
    }

    return total;
}

static int progress_callback(void* clientp, curl_off_t dltotal, curl_off_t dlnow,
                             curl_off_t ultotal, curl_off_t ulnow) {
    (void)ultotal;
    (void)ulnow;

    if (g_download_cancelled.load()) {
        return 1;  // Abort transfer
    }

    ProgressData* data = static_cast<ProgressData*>(clientp);
    if (!data) return 0;

    if (data->cancelled) {
        return 1;
    }

    if (data->cancel != nullptr && data->cancel->cancelled()) {
        data->cancelled = true;
        return 1;
    }

    if (data->callback &&
        !data->callback(curl_off_to_size(dlnow), curl_off_to_size(dltotal))) {
        data->cancelled = true;
        return 1;
    }

    const auto now = std::chrono::steady_clock::now();
    if (dlnow > data->last_downloaded) {
        data->waiting_for_first_byte = false;
        data->last_downloaded = dlnow;
        data->last_progress_time = now;
    } else if (data->no_progress_timeout > 0) {
        const auto idle_seconds = std::chrono::duration_cast<std::chrono::seconds>(
            now - data->last_progress_time).count();

        const long stall_timeout = data->waiting_for_first_byte
            ? data->legacy_first_byte_timeout : data->no_progress_timeout;

        if (idle_seconds >= stall_timeout) {
            data->stalled = true;
            data->stalled_after = stall_timeout;
            return 1;
        }
    }

    return 0;
}

namespace {
// Applies scheme and redirect restrictions for a trust boundary. Redirect
// behavior is supplied separately so extending policy enforcement to POST
// paths does not silently change their existing no-redirect semantics.
// Returns false if any security-relevant option fails to apply, allowing each
// caller to fail closed instead of issuing an unrestricted request.
bool apply_http_security_policy(
    CURL* curl,
    HttpSecurityPolicy policy,
    bool follow_redirects) {
    auto set = [curl](CURLoption option, auto value) {
        return curl_easy_setopt(curl, option, value) == CURLE_OK;
    };

    const auto set_proto = [&](CURLoption opt_str, CURLoption opt_bit, const char* str_val, long bit_val) {
        if (set(opt_str, str_val)) {
            return true;
        }
        return set(opt_bit, bit_val);
    };

    const auto apply_protocols = [&](const char* protocols,
                                     const char* redirect_protocols) {
        std::string_view p(protocols);
        std::string_view r(redirect_protocols);
        bool p_has_https = (p.find("https") != std::string_view::npos || p.find("HTTPS") != std::string_view::npos);
        bool p_has_http = (p.find("http,") != std::string_view::npos || p.find("HTTP,") != std::string_view::npos ||
                           p.find(",http") != std::string_view::npos || p.find(",HTTP") != std::string_view::npos ||
                           p == "http" || p == "HTTP");
        bool r_has_https = (r.find("https") != std::string_view::npos || r.find("HTTPS") != std::string_view::npos);
        bool r_has_http = (r.find("http,") != std::string_view::npos || r.find("HTTP,") != std::string_view::npos ||
                           r.find(",http") != std::string_view::npos || r.find(",HTTP") != std::string_view::npos ||
                           r == "http" || r == "HTTP");

        long proto_mask = (p_has_https ? 2L : 0L) | (p_has_http ? 1L : 0L);
        long redir_mask = (r_has_https ? 2L : 0L) | (r_has_http ? 1L : 0L);

        if (!set(CURLOPT_FOLLOWLOCATION, follow_redirects ? 1L : 0L) ||
            !set_proto(CURLOPT_PROTOCOLS_STR, CURLOPT_PROTOCOLS, protocols, proto_mask)) {
            return false;
        }
        if (!follow_redirects) {
            return true;
        }
        return set(CURLOPT_MAXREDIRS, 5L) &&
               set_proto(CURLOPT_REDIR_PROTOCOLS_STR, CURLOPT_REDIR_PROTOCOLS, redirect_protocols, redir_mask);
    };

#ifdef _WIN32
    // Schannel (the Windows TLS backend) checks certificate revocation by
    // default and hard-fails when no CRL/OCSP endpoint is reachable, which is
    // the common case for internal/private CAs. Best-effort still checks
    // revocation when the info is available; it only stops treating an
    // absent CRL/OCSP responder as fatal.
    if (!set(CURLOPT_SSL_OPTIONS, static_cast<long>(CURLSSLOPT_REVOKE_BEST_EFFORT))) {
        return false;
    }
#endif

    switch (policy) {
        case HttpSecurityPolicy::TrustedLoopback:
            // Managed loopback backends are plain HTTP and must never redirect.
            return set(CURLOPT_FOLLOWLOCATION, 0L) &&
                   set_proto(CURLOPT_PROTOCOLS_STR, CURLOPT_PROTOCOLS, "HTTP", 1L /* CURLPROTO_HTTP */);
        case HttpSecurityPolicy::AllowInsecureHttp:
            return apply_protocols("HTTP,HTTPS", "HTTP,HTTPS");
        case HttpSecurityPolicy::ExternalHttpsOnly:
        default:
            return apply_protocols("HTTPS", "HTTPS");
    }
}
} // namespace

namespace {

// Returning short of the chunk size is how libcurl is told to abort a transfer.
struct BodySink {
    std::string data;
    size_t max_bytes = 0;
    bool refused = false;
};

static size_t bounded_write_callback(void* contents, size_t size, size_t nmemb, void* userp) {
    const size_t incoming = size * nmemb;
    auto* sink = static_cast<BodySink*>(userp);
    if (sink->max_bytes != 0 && sink->data.size() + incoming > sink->max_bytes) {
        sink->refused = true;
        return 0;
    }
    sink->data.append(static_cast<char*>(contents), incoming);
    return incoming;
}

HttpResponse perform_request(const std::string& url,
                             const std::map<std::string, std::string>& headers,
                             long timeout_seconds,
                             HttpSecurityPolicy policy,
                             bool headers_only,
                             size_t max_body_bytes,
                             const CancelToken& cancel,
                             bool follow_redirects) {
    CURL* curl = curl_easy_init();
    if (!curl) {
        throw std::runtime_error("Failed to initialize CURL");
    }

    HttpResponse response;
    BodySink body;
    body.max_bytes = max_body_bytes;

    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, bounded_write_callback);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &body);
    curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, response_header_callback);
    curl_easy_setopt(curl, CURLOPT_HEADERDATA, &response.headers);
    curl_easy_setopt(curl, CURLOPT_NOBODY, headers_only ? 1L : 0L);
    if (!apply_http_security_policy(curl, policy, follow_redirects)) {
        curl_easy_cleanup(curl);
        throw std::runtime_error("Failed to apply HTTP security policy");
    }
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, effective_timeout(timeout_seconds));
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, kConnectTimeoutSeconds);
    curl_easy_setopt(curl, CURLOPT_USERAGENT, "lemon.cpp/1.0");

    ResponseProgress progress;
    progress.cancel = &cancel;
    if (cancel.flag != nullptr || cancel.should_cancel != nullptr) {
        enable_response_progress(curl, progress);
    }

    // Add custom headers
    struct curl_slist* header_list = nullptr;
    for (const auto& header : headers) {
        std::string header_str = header.first + ": " + header.second;
        header_list = curl_slist_append(header_list, header_str.c_str());
    }
    if (header_list) {
        curl_easy_setopt(curl, CURLOPT_HTTPHEADER, header_list);
    }

    CURLcode res = curl_easy_perform(curl);

    if (body.refused) {
        curl_slist_free_all(header_list);
        curl_easy_cleanup(curl);
        throw std::runtime_error("response body is larger than " +
                                 std::to_string(max_body_bytes) + " bytes");
    }

    if (res != CURLE_OK) {
        std::string error = "CURL error: " + std::string(curl_easy_strerror(res));
        curl_slist_free_all(header_list);
        curl_easy_cleanup(curl);
        if (res == CURLE_ABORTED_BY_CALLBACK) {
            throw HttpClientCancellationException(res, error);
        }
        throw std::runtime_error(error);
    }

    long response_code;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &response_code);
    response.status_code = static_cast<int>(response_code);
    response.body = body.data;

    curl_slist_free_all(header_list);
    curl_easy_cleanup(curl);

    return response;
}

}  // namespace

HttpResponse HttpClient::get(const std::string& url,
                             const std::map<std::string, std::string>& headers,
                             long timeout_seconds,
                             HttpSecurityPolicy policy,
                             size_t max_body_bytes,
                             const CancelToken& cancel,
                             bool follow_redirects) {
    return perform_request(url, headers, timeout_seconds, policy, false,
                           max_body_bytes, cancel, follow_redirects);
}

HttpResponse HttpClient::post(const std::string& url,
                              const std::string& body,
                              const std::map<std::string, std::string>& headers,
                              long timeout_seconds,
                              HttpSecurityPolicy policy,
                              const RequestCancelToken& cancel) {
    CURL* curl = curl_easy_init();
    if (!curl) {
        throw std::runtime_error("Failed to initialize CURL");
    }

    HttpResponse response;
    std::string response_body;

    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_POSTFIELDS, body.data());
    curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE_LARGE, static_cast<curl_off_t>(body.size()));
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, write_callback);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &response_body);
    curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, response_header_callback);
    curl_easy_setopt(curl, CURLOPT_HEADERDATA, &response.headers);
    if (!apply_http_security_policy(curl, policy, false)) {
        curl_easy_cleanup(curl);
        throw std::runtime_error("Failed to apply HTTP security policy");
    }
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, effective_timeout(timeout_seconds));
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, kConnectTimeoutSeconds);
    curl_easy_setopt(curl, CURLOPT_USERAGENT, "lemon.cpp/1.0");
    ResponseProgress progress;
    progress.cancel = &cancel;
    progress.inactivity_seconds = timeout_seconds == kNoTimeout
        ? inference_io_idle_timeout_seconds() : 0;
    ResponseHeaderData header_data{&response.headers, &progress};
    curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, response_activity_header_callback);
    curl_easy_setopt(curl, CURLOPT_HEADERDATA, &header_data);
    if (progress.inactivity_seconds > 0 || cancel.flag || cancel.should_cancel) {
        enable_response_progress(curl, progress);
    }

    // Add custom headers
    bool has_content_type = false;
    for (const auto& header : headers) {
        std::string key = header.first;
        for (auto& c : key) c = std::tolower(static_cast<unsigned char>(c));
        if (key == "content-type") {
            has_content_type = true;
            break;
        }
    }

    struct curl_slist* header_list = nullptr;
    if (!has_content_type) {
        header_list = curl_slist_append(header_list, "Content-Type: application/json");
    }
    for (const auto& header : headers) {
        std::string header_str = header.first + ": " + header.second;
        header_list = curl_slist_append(header_list, header_str.c_str());
    }
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, header_list);

    CURLcode res = curl_easy_perform(curl);
    if (progress.timed_out) {
        res = CURLE_OPERATION_TIMEDOUT;
    }

    if (res != CURLE_OK) {
        std::string error = "CURL error: " + std::string(curl_easy_strerror(res));
        curl_slist_free_all(header_list);
        curl_easy_cleanup(curl);
        if (res == CURLE_ABORTED_BY_CALLBACK) {
            throw HttpClientCancellationException(res, error);
        }
        throw HttpClientException(res, error);
    }

    long response_code;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &response_code);
    response.status_code = static_cast<int>(response_code);
    response.body = response_body;

    curl_slist_free_all(header_list);
    curl_easy_cleanup(curl);

    return response;
}

HttpResponse HttpClient::post_multipart(const std::string& url,
                                         const std::vector<MultipartField>& fields,
                                         long timeout_seconds,
                                         HttpSecurityPolicy policy,
                                         const RequestCancelToken& cancel) {
    CURL* curl = curl_easy_init();
    if (!curl) {
        throw std::runtime_error("Failed to initialize CURL");
    }

    HttpResponse response;
    std::string response_body;

    curl_mime* mime = curl_mime_init(curl);

    for (const auto& field : fields) {
        curl_mimepart* part = curl_mime_addpart(mime);
        curl_mime_name(part, field.name.c_str());
        curl_mime_data(part, field.data.c_str(), field.data.size());
        if (!field.filename.empty()) {
            curl_mime_filename(part, field.filename.c_str());
        }
        if (!field.content_type.empty()) {
            curl_mime_type(part, field.content_type.c_str());
        }
    }

    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_MIMEPOST, mime);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, write_callback);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &response_body);
    curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, response_header_callback);
    curl_easy_setopt(curl, CURLOPT_HEADERDATA, &response.headers);
    if (!apply_http_security_policy(curl, policy, false)) {
        curl_mime_free(mime);
        curl_easy_cleanup(curl);
        throw std::runtime_error("Failed to apply HTTP security policy");
    }
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, effective_timeout(timeout_seconds));
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, kConnectTimeoutSeconds);
    curl_easy_setopt(curl, CURLOPT_USERAGENT, "lemon.cpp/1.0");
    ResponseProgress progress;
    progress.cancel = &cancel;
    progress.inactivity_seconds = timeout_seconds == kNoTimeout
        ? inference_io_idle_timeout_seconds() : 0;
    ResponseHeaderData header_data{&response.headers, &progress};
    curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, response_activity_header_callback);
    curl_easy_setopt(curl, CURLOPT_HEADERDATA, &header_data);
    if (progress.inactivity_seconds > 0 || cancel.flag || cancel.should_cancel) {
        enable_response_progress(curl, progress);
    }

    CURLcode res = curl_easy_perform(curl);
    if (progress.timed_out) {
        res = CURLE_OPERATION_TIMEDOUT;
    }

    if (res != CURLE_OK) {
        std::string error = "CURL error: " + std::string(curl_easy_strerror(res));
        curl_mime_free(mime);
        curl_easy_cleanup(curl);
        if (res == CURLE_ABORTED_BY_CALLBACK) {
            throw HttpClientCancellationException(res, error);
        }
        throw HttpClientException(res, error);
    }

    long response_code;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &response_code);
    response.status_code = static_cast<int>(response_code);
    response.body = response_body;

    curl_mime_free(mime);
    curl_easy_cleanup(curl);

    return response;
}

// Helper struct to pass stream callback through C interface
struct StreamCallbackData {
    StreamCallback* callback;
    std::string* buffer;
    CURL* curl = nullptr;
    std::function<void(int)>* on_status = nullptr;
    bool status_reported = false;
    bool callback_stopped = false;
};

// Static C-style callback function
static size_t stream_write_callback(char* ptr, size_t size, size_t nmemb, void* userdata) {
    try {
        StreamCallbackData* data = static_cast<StreamCallbackData*>(userdata);
        size_t total_size = size * nmemb;

        if (!data || !data->callback || !*(data->callback)) {
            LOG(ERROR, "HttpClient") << "Callback data is null!" << std::endl;
            return 0;
        }

        if (!data->status_reported && data->on_status && *(data->on_status) && data->curl) {
            long code = 0;
            curl_easy_getinfo(data->curl, CURLINFO_RESPONSE_CODE, &code);
            (*(data->on_status))(static_cast<int>(code));
            data->status_reported = true;
        }

        if (!(*(data->callback))(ptr, total_size)) {
            data->callback_stopped = true;
            return 0; // Signal error to stop transfer
        }

        return total_size;
    } catch (const std::exception& e) {
        LOG(ERROR, "HttpClient") << "Exception in stream callback: " << e.what() << std::endl;
        return 0;
    } catch (...) {
        LOG(ERROR, "HttpClient") << "Unknown exception in stream callback" << std::endl;
        return 0;
    }
}

HttpResponse HttpClient::post_stream(const std::string& url,
                                     const std::string& body,
                                     StreamCallback stream_callback,
                                     const std::map<std::string, std::string>& headers,
                                     long timeout_seconds,
                                     std::function<void(int)> on_status,
                                     HttpSecurityPolicy policy,
                                     std::function<bool()> should_cancel,
                                     std::map<std::string, std::string>* out_response_headers,
                                     const StreamRequestOptions& options) {
    CURL* curl = curl_easy_init();
    if (!curl) {
        throw std::runtime_error("Failed to initialize CURL");
    }

    HttpResponse response;

    // Create callback data
    StreamCallbackData callback_data;
    callback_data.callback = &stream_callback;
    callback_data.buffer = nullptr;
    callback_data.curl = curl;
    callback_data.on_status = &on_status;

    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_POSTFIELDS, body.data());
    curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE_LARGE, static_cast<curl_off_t>(body.size()));
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, stream_write_callback);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &callback_data);
    if (out_response_headers) {
        curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, response_header_callback);
        curl_easy_setopt(curl, CURLOPT_HEADERDATA, out_response_headers);
    }
    if (!apply_http_security_policy(curl, policy, false)) {
        curl_easy_cleanup(curl);
        throw std::runtime_error("Failed to apply HTTP security policy");
    }
    // An idle deadline is not a total generation deadline. Count received
    // upstream bytes, not average throughput or downstream SSE heartbeats.
    ResponseProgress progress;
    progress.should_cancel = &should_cancel;
    progress.inactivity_seconds = timeout_seconds == kNoTimeout
        ? inference_io_idle_timeout_seconds() : effective_timeout(timeout_seconds);
    ResponseHeaderData header_data{out_response_headers, &progress};
    curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, response_activity_header_callback);
    curl_easy_setopt(curl, CURLOPT_HEADERDATA, &header_data);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, kConnectTimeoutSeconds);
    if (options.total_timeout_ms > 0)
        curl_easy_setopt(curl, CURLOPT_TIMEOUT_MS, options.total_timeout_ms);
    if (options.connection_timeout_ms > 0)
        curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT_MS, options.connection_timeout_ms);
    if (options.direct_connection) curl_easy_setopt(curl, CURLOPT_PROXY, "");
    curl_easy_setopt(curl, CURLOPT_USERAGENT, "lemon.cpp/1.0");
    enable_response_progress(curl, progress);

    // Add custom headers
    bool has_content_type = false;
    for (const auto& header : headers) {
        std::string key = header.first;
        for (auto& c : key) c = std::tolower(static_cast<unsigned char>(c));
        if (key == "content-type") {
            has_content_type = true;
            break;
        }
    }

    struct curl_slist* header_list = nullptr;
    if (!has_content_type) {
        header_list = curl_slist_append(header_list, "Content-Type: application/json");
    }
    for (const auto& header : headers) {
        std::string header_str = header.first + ": " + header.second;
        header_list = curl_slist_append(header_list, header_str.c_str());
    }
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, header_list);

    CURLcode res = curl_easy_perform(curl);
    if (progress.timed_out) {
        res = CURLE_OPERATION_TIMEDOUT;
    }

    // Get response code before checking for errors
    long response_code;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &response_code);
    response.status_code = static_cast<int>(response_code);
    response.curl_code = static_cast<int>(res);
    response.curl_error = (res == CURLE_OK) ? std::string() : std::string(curl_easy_strerror(res));

    // For streaming, preserve transport codes that the stream layer needs
    // to classify. CURLE_ABORTED_BY_CALLBACK is the expected result when the
    // downstream cancellation predicate fires before the backend emits data.
    if (res != CURLE_OK &&
        !(res == CURLE_OPERATION_TIMEDOUT && options.total_timeout_ms > 0) &&
        res != CURLE_PARTIAL_FILE &&
        res != CURLE_RECV_ERROR &&
        res != CURLE_WRITE_ERROR &&
        res != CURLE_ABORTED_BY_CALLBACK) {
        std::string error = "CURL error: " + response.curl_error;
        LOG(ERROR, "HttpClient") << "" << error << std::endl;
        curl_slist_free_all(header_list);
        curl_easy_cleanup(curl);
        throw std::runtime_error(error);
    }

    // Log if we got a non-OK CURL code but continue so the stream layer can make
    // the protocol-aware decision.
    if (res != CURLE_OK && !(options.total_timeout_ms > 0 && callback_data.callback_stopped)) {
        LOG(WARNING, "HttpClient") << "Stream ended with: " << response.curl_error
                  << " (response code: " << response_code << ")" << std::endl;
    }

    curl_slist_free_all(header_list);
    curl_easy_cleanup(curl);

    return response;
}

DownloadResult HttpClient::download_attempt(const std::string& url,
                                            const std::string& output_path,
                                            size_t resume_from,
                                            ProgressCallback callback,
                                            const std::map<std::string, std::string>& headers,
                                            const DownloadOptions& options,
                                            bool initial_range_request,
                                            HttpSecurityPolicy policy,
                                            const CancelToken& cancel,
                                            RangeChunk* chunk) {
    DownloadResult result;

    const bool borrowed_curl = chunk != nullptr && chunk->curl != nullptr;
    CURL* curl = borrowed_curl ? chunk->curl : curl_easy_init();
    if (!curl) {
        result.error_message = "Failed to initialize CURL";
        return result;
    }
    if (borrowed_curl) {
        curl_easy_reset(curl);
    }
    const auto release_curl = [&] {
        if (!borrowed_curl) curl_easy_cleanup(curl);
    };

    fs::path output_path_fs = path_from_utf8(output_path);
    FILE* fp = nullptr;
    if (chunk == nullptr) {
        fp = open_private_file(output_path_fs, (resume_from > 0) ? "ab" : "wb");
        if (!fp) {
            result.error_message = "Failed to open file for writing: " + output_path;
            release_curl();
            return result;
        }
    }

    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, write_file_callback);
    if (!apply_http_security_policy(curl, policy, true)) {
        result.error_message = "Failed to apply HTTP security policy";
        if (fp) fclose(fp);
        release_curl();
        return result;
    }
    // Redirect hops are walked one request at a time. libcurl would re-send the
    // request's custom headers to any host a Location names; the repository's
    // credentials are only owed to the origin that produced them, so each hop
    // is chosen here and the header list is cut at a cross-origin boundary.
    const bool follow_hops = policy != HttpSecurityPolicy::TrustedLoopback;
    if (follow_hops) {
        curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 0L);
    }
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 0L);
    curl_easy_setopt(curl, CURLOPT_USERAGENT, "lemon.cpp/1.0");
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, static_cast<long>(options.connect_timeout));
    curl_easy_setopt(curl, CURLOPT_LOW_SPEED_LIMIT, static_cast<long>(options.low_speed_limit));
    curl_easy_setopt(curl, CURLOPT_LOW_SPEED_TIME, static_cast<long>(options.low_speed_time));

    const int64_t rate_limit = download_rate_limit_bytes_per_second_.load();
    if (rate_limit > 0) {
        curl_easy_setopt(curl, CURLOPT_MAX_RECV_SPEED_LARGE, static_cast<curl_off_t>(rate_limit));
    }

    if (initial_range_request && resume_from == 0) {
        curl_easy_setopt(curl, CURLOPT_RANGE, "0-");
    }

    // Only the automatic download policy used to inherit global_timeout.
    // Explicit per-download limits (including -1 = disabled) are unchanged.
    const long legacy = legacy_global_timeout_seconds();
    const long no_progress_timeout = options.no_progress_timeout < 0
        ? 0L : (options.no_progress_timeout > 0 ? options.no_progress_timeout
            : (legacy > 0 ? legacy : DownloadOptions::kDefaultNoProgressTimeoutSeconds));
    auto prog_data = std::make_unique<ProgressData>();
    prog_data->callback = callback;
    prog_data->cancel = &cancel;
    prog_data->no_progress_timeout = no_progress_timeout;
    if (options.no_progress_timeout == 0 && legacy > 0) {
        // The old default also allowed 5x global_timeout after response headers
        // until the first body byte. Do not silently shorten that grace period.
        const long limit = (std::numeric_limits<long>::max)();
        const long grace = legacy > limit / 5 ? limit : legacy * 5;
        prog_data->legacy_first_byte_timeout = (std::max)(no_progress_timeout, grace);
    }
    prog_data->last_progress_time = std::chrono::steady_clock::now();
    DownloadSink sink;
    sink.file = fp;
    sink.chunk = chunk;
    sink.prog = prog_data.get();
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &sink);
    curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, header_callback);
    curl_easy_setopt(curl, CURLOPT_HEADERDATA, prog_data.get());
    curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, progress_callback);
    curl_easy_setopt(curl, CURLOPT_XFERINFODATA, prog_data.get());
    curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);

    struct curl_slist* range_list = nullptr;
    if (chunk != nullptr) {
        prog_data->expect_partial_response = true;
        prog_data->requested_offset = static_cast<curl_off_t>(chunk->first);
        const std::string range = "Range: bytes=" + std::to_string(chunk->first) + "-" +
                                  std::to_string(chunk->last);
        range_list = curl_slist_append(range_list, range.c_str());
    } else if (resume_from > 0) {
        prog_data->expect_partial_response = true;
        prog_data->requested_offset = static_cast<curl_off_t>(resume_from);
        const std::string range = "Range: bytes=" + std::to_string(resume_from) + "-";
        range_list = curl_slist_append(range_list, range.c_str());
    }
    const auto request_list = [&](bool with_credentials) {
        struct curl_slist* list = nullptr;
        if (with_credentials) {
            for (const auto& header : headers) {
                std::string header_str = header.first + ": " + header.second;
                list = curl_slist_append(list, header_str.c_str());
            }
        }
        for (struct curl_slist* node = range_list; node != nullptr; node = node->next) {
            list = curl_slist_append(list, node->data);
        }
        return list;
    };

    const std::string auth_origin = url_origin(url);
    bool credentials_live = !headers.empty();
    struct curl_slist* header_list = request_list(credentials_live);
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, header_list);
    const int kMaxRedirectHops = 5;
    int hops = 0;
    std::string current_url = url;
    std::string redirect_error;
    CURLcode res = CURLE_OK;
    for (;;) {
        curl_easy_setopt(curl, CURLOPT_URL, current_url.c_str());
        res = curl_easy_perform(curl);
        if (res != CURLE_OK) {
            break;
        }

        long status = 0;
        curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status);
        if (!follow_hops || !is_redirect_status(status)) {
            break;
        }

        char* location = nullptr;
        curl_easy_getinfo(curl, CURLINFO_REDIRECT_URL, &location);
        const std::string target = (location != nullptr) ? location : "";
        if (target.empty()) {
            redirect_error = "Redirect response without a usable Location";
            break;
        }
        if (!redirect_target_allowed(policy, target)) {
            redirect_error = "Redirect to a disallowed scheme: " + target.substr(0, target.find("://"));
            break;
        }
        if (++hops > kMaxRedirectHops) {
            redirect_error = "Too many redirects";
            break;
        }
        if (credentials_live && url_origin(target) != auth_origin) {
            credentials_live = false;
        }
        current_url = std::move(target);
        curl_slist_free_all(header_list);
        header_list = request_list(credentials_live);
        curl_easy_setopt(curl, CURLOPT_HTTPHEADER, header_list);
    }

    bool was_cancelled = prog_data->cancelled;
    bool was_stalled = prog_data->stalled;

    curl_off_t downloaded = 0;
    curl_off_t total = 0;
    curl_easy_getinfo(curl, CURLINFO_SIZE_DOWNLOAD_T, &downloaded);
    curl_easy_getinfo(curl, CURLINFO_CONTENT_LENGTH_DOWNLOAD_T, &total);

    result.bytes_downloaded = static_cast<size_t>(downloaded);
    result.total_bytes = (total > 0) ? static_cast<size_t>(total) : 0;

    if (fp) fclose(fp);
    curl_slist_free_all(header_list);
    curl_slist_free_all(range_list);
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &result.http_code);

    result.curl_code = static_cast<int>(res);
    result.curl_error = curl_easy_strerror(res);

    release_curl();

    if (was_stalled) {
        size_t current_file_size = 0;
        if (fs::exists(output_path_fs)) {
            current_file_size = fs::file_size(output_path_fs);
        }

        result.cancelled = false;
        result.can_resume = current_file_size > 0;
        if (chunk) chunk->transient = true;
        std::ostringstream oss;
        oss << "Download stalled: no bytes received for "
            << prog_data->stalled_after << " seconds";
        if (current_file_size > 0) {
            oss << "\n  Partial file size: " << (current_file_size / (1024.0 * 1024.0)) << " MB (resumable)";
        }
        result.error_message = oss.str();
        return result;
    }

    // Handle user cancellation
    if (was_cancelled || res == CURLE_ABORTED_BY_CALLBACK) {
        result.cancelled = true;
        result.error_message = "Download cancelled by user";
        result.can_resume = true;  // Partial file can be resumed later
        return result;
    }

    if (!redirect_error.empty()) {
        // A doomed Location does not get better on retry.
        result.permanent = true;
        result.can_resume = false;
        std::ostringstream oss;
        oss << "Download failed: " << redirect_error << " (URL: " << current_url << ")";
        result.error_message = oss.str();
        return result;
    }

    if (prog_data->range_ignored) {
        result.can_resume = false;
        result.error_message = "Server ignored the range request and returned the whole file";
        return result;
    }

    if (prog_data->range_mismatch) {
        result.can_resume = false;
        result.error_message = "Server answered the range request with bytes from another offset";
        return result;
    }

    if (res != CURLE_OK) {
        bool retryable = false;
        bool disk_full = false;
        const fs::path disk_space_probe_path = get_disk_space_probe_path(output_path_fs);
        switch (res) {
            case CURLE_COULDNT_CONNECT:
            case CURLE_COULDNT_RESOLVE_HOST:
            case CURLE_COULDNT_RESOLVE_PROXY:
            case CURLE_OPERATION_TIMEDOUT:
            case CURLE_SEND_ERROR:
            case CURLE_RECV_ERROR:
            case CURLE_GOT_NOTHING:
            case CURLE_PARTIAL_FILE:
            case CURLE_SSL_CONNECT_ERROR:
                retryable = true;
                break;
            // A rejected scheme (e.g. an https-only policy hit on an http URL or
            // a disallowed redirect target) and a malformed URL can never
            // succeed on retry. Fail permanently so the outer loop stops
            // immediately and preserves any existing partial file.
            case CURLE_UNSUPPORTED_PROTOCOL:
            case CURLE_URL_MALFORMAT:
                result.permanent = true;
                retryable = false;
                break;
            case CURLE_WRITE_ERROR: {
                // CURLE_WRITE_ERROR (23) typically means disk full.
                // Check available disk space to confirm.
                std::error_code ec;
                auto si = fs::space(disk_space_probe_path, ec);
                if (!ec && si.available < 1024 * 1024) {  // Less than 1 MB free
                    disk_full = true;
                }
                retryable = false;
                break;
            }
            default:
                retryable = false;
        }

        size_t current_file_size = 0;
        if (fs::exists(output_path_fs)) {
            current_file_size = fs::file_size(output_path_fs);
        }
        result.can_resume = retryable && (current_file_size > 0);
        result.disk_full = disk_full;
        if (chunk) chunk->transient = retryable;

        std::ostringstream oss;
        if (disk_full) {
            oss << "Disk full: not enough space to complete download";
            std::error_code ec;
            auto si = fs::space(disk_space_probe_path, ec);
            if (!ec) {
                oss << " (" << std::fixed << std::setprecision(1)
                    << (si.available / (1024.0 * 1024.0)) << " MB free)";
            }
        } else {
            oss << "Download failed: " << result.curl_error << " (CURL code: " << result.curl_code << ")";
        }
        if (result.bytes_downloaded > 0) {
            oss << "\n  Downloaded " << (result.bytes_downloaded / (1024.0 * 1024.0)) << " MB before failure";
        }
        if (current_file_size > 0) {
            oss << "\n  Partial file size: " << (current_file_size / (1024.0 * 1024.0)) << " MB";
            if (result.can_resume) {
                oss << " (resumable)";
            }
        }
        result.error_message = oss.str();
        return result;
    }

    if (result.http_code >= 400) {
        // HTTP 416 (Range Not Satisfiable) when resuming - verify if file is actually complete
        if (result.http_code == 416 && resume_from > 0 && chunk == nullptr) {
            // Do a HEAD request to get the actual file size
            CURL* head_curl = curl_easy_init();
            if (head_curl) {
                curl_easy_setopt(head_curl, CURLOPT_URL, current_url.c_str());
                curl_easy_setopt(head_curl, CURLOPT_NOBODY, 1L);  // HEAD request
                if (!apply_http_security_policy(head_curl, policy, true)) {
                    curl_easy_cleanup(head_curl);
                    result.error_message = "Resume failed (HTTP 416) - could not apply security policy";
                    result.can_resume = false;
                    return result;
                }
                curl_easy_setopt(head_curl, CURLOPT_FOLLOWLOCATION, 0L);
                curl_easy_setopt(head_curl, CURLOPT_TIMEOUT, 30L);

                // Add headers, but only those still owed to this origin
                struct curl_slist* head_headers = nullptr;
                if (credentials_live) {
                    for (const auto& header : headers) {
                        std::string header_str = header.first + ": " + header.second;
                        head_headers = curl_slist_append(head_headers, header_str.c_str());
                    }
                }
                if (head_headers) {
                    curl_easy_setopt(head_curl, CURLOPT_HTTPHEADER, head_headers);
                }

                CURLcode head_res = curl_easy_perform(head_curl);

                if (head_res == CURLE_OK) {
                    curl_off_t remote_size = 0;
                    curl_easy_getinfo(head_curl, CURLINFO_CONTENT_LENGTH_DOWNLOAD_T, &remote_size);

                    curl_slist_free_all(head_headers);
                    curl_easy_cleanup(head_curl);

                    if (remote_size > 0 && static_cast<size_t>(remote_size) <= resume_from) {
                        // Local file is >= remote size, file is complete
                        LOG(INFO, "Download") << " File verified complete (local: "
                                  << (resume_from / (1024.0 * 1024.0)) << " MB, remote: "
                                  << (remote_size / (1024.0 * 1024.0)) << " MB)" << std::endl;
                        result.success = true;
                        result.bytes_downloaded = 0;
                        return result;
                    } else {
                        // Local file is smaller than remote, or size unknown - corrupted or needs restart
                        std::ostringstream oss;
                        oss << "Resume failed - local file (" << (resume_from / (1024.0 * 1024.0))
                            << " MB) doesn't match remote size (" << (remote_size / (1024.0 * 1024.0)) << " MB)";
                        result.error_message = oss.str();
                        result.can_resume = false;  // Force fresh download
                        return result;
                    }
                }

                curl_slist_free_all(head_headers);
                curl_easy_cleanup(head_curl);
            }

            // HEAD request failed, treat 416 as needing restart
            result.error_message = "Resume failed (HTTP 416) - could not verify file size";
            result.can_resume = false;
            return result;
        }

        std::ostringstream oss;
        oss << "HTTP error " << result.http_code << " for URL: " << url;
        result.error_message = oss.str();
        result.can_resume = false;
        if (chunk) chunk->transient = result.http_code == 408 || result.http_code >= 500;
        return result;
    }

    if (chunk != nullptr) {
        chunk->url = current_url;
        chunk->credentials_live = credentials_live;
        chunk->total = static_cast<size_t>(prog_data->range_total);
        if (result.http_code != 206 || chunk->total <= chunk->first ||
            chunk->buffer.size() != (std::min)(chunk->last, chunk->total - 1) - chunk->first + 1) {
            result.error_message = "Server answered the range request incompletely";
            return result;
        }
    }

    result.success = true;
    return result;
}

namespace {

constexpr size_t kParallelChunkBytes = 16 * 1024 * 1024;

bool disk_is_full(const fs::path& path) {
    std::error_code ec;
    const auto si = fs::space(get_disk_space_probe_path(path), ec);
    return !ec && si.available < 1024 * 1024;
}

bool promote_partial(const fs::path& partial_path, const fs::path& output_path,
                     DownloadResult& result) {
    std::error_code ec;
    fs::rename(partial_path, output_path, ec);
    if (!ec) {
        return true;
    }
    // A copy that lands means the download is complete; a leftover .partial
    // only earns a warning.
    std::error_code copy_ec;
    fs::copy_file(partial_path, output_path, fs::copy_options::overwrite_existing, copy_ec);
    if (copy_ec) {
        result.success = false;
        result.error_message = "Download succeeded but failed to rename file: " + copy_ec.message();
        return false;
    }
    std::error_code remove_ec;
    fs::remove(partial_path, remove_ec);
    if (remove_ec) {
        LOG(WARNING, "Download")
            << "Downloaded file is complete but the partial could not be removed: "
            << path_to_utf8(partial_path) << " (" << remove_ec.message() << ")" << std::endl;
    }
    return true;
}

}  // namespace

// Fetches the rest of the file over several connections and appends chunks to
// the partial file strictly in order, so the partial file is always a prefix
// of the real one and the single-connection loop can resume from it. Returns
// false when the caller should carry on with that loop.
bool HttpClient::download_parallel(const std::string& url,
                                   const std::string& partial_path,
                                   size_t prefix,
                                   const ProgressCallback& callback,
                                   const std::map<std::string, std::string>& headers,
                                   const DownloadOptions& options,
                                   HttpSecurityPolicy policy,
                                   const CancelToken& cancel,
                                   DownloadResult& result) {
    const size_t chunk_bytes = kParallelChunkBytes;
    RangeChunk probe;
    probe.first = prefix;
    probe.last = prefix + chunk_bytes - 1;
    probe.buffer.reserve(chunk_bytes);
    const DownloadResult probed =
        download_attempt(url, "", prefix, nullptr, headers, options, false, policy, cancel, &probe);
    if (probed.cancelled) {
        result = probed;
        return true;
    }
    if (!probed.success) {
        LOG(INFO, "Download") << "Parallel download unavailable (" << probed.error_message
                              << "); using one connection" << std::endl;
        return false;
    }
    const size_t total = probe.total;
    const fs::path partial_fs = path_from_utf8(partial_path);
    FILE* fp = open_private_file(partial_fs, prefix > 0 ? "ab" : "wb");
    if (!fp) {
        return false;
    }

    size_t committed = prefix;
    bool write_failed = false;
    const auto commit = [&](const std::string& data) {
        if (fwrite(data.data(), 1, data.size(), fp) != data.size() || fflush(fp) != 0) {
            write_failed = true;
            return false;
        }
        committed += data.size();
        return true;
    };

    const size_t base = prefix + probe.buffer.size();
    const size_t chunk_count = (total - base + chunk_bytes - 1) / chunk_bytes;
    const size_t window = 2 * static_cast<size_t>(options.connections);
    const size_t worker_count = (std::min)(static_cast<size_t>(options.connections), chunk_count);

    std::atomic<bool> stop{false};
    const CancelToken worker_cancel{&stop, nullptr};
    std::mutex mu;
    std::condition_variable cv;
    size_t next_chunk = 0;
    size_t commit_chunk = 0;
    std::map<size_t, std::string> ready;
    std::string failure;
    std::string target = probe.url;
    bool target_credentials = probe.credentials_live;
    std::atomic<size_t> buffered{0};

    const auto fail = [&](const std::string& why) {
        std::lock_guard<std::mutex> lock(mu);
        if (failure.empty()) failure = why;
        cv.notify_all();
    };

    const auto worker = [&]() {
        const std::map<std::string, std::string> no_headers;
        std::unique_ptr<CURL, decltype(&curl_easy_cleanup)> handle(curl_easy_init(),
                                                                   &curl_easy_cleanup);
        for (;;) {
            size_t index = 0;
            {
                std::unique_lock<std::mutex> lock(mu);
                cv.wait(lock, [&] {
                    return stop.load() || !failure.empty() || next_chunk >= chunk_count ||
                           next_chunk < commit_chunk + window;
                });
                if (stop.load() || !failure.empty() || next_chunk >= chunk_count) return;
                index = next_chunk++;
            }
            RangeChunk piece;
            piece.first = base + index * chunk_bytes;
            piece.last = (std::min)(piece.first + chunk_bytes, total) - 1;
            piece.buffer.reserve(piece.last - piece.first + 1);
            piece.received = &buffered;
            piece.curl = handle.get();
            int delay_ms = options.initial_retry_delay_ms;
            bool resolved_again = false;
            for (int attempt = 0;; ++attempt) {
                std::string from;
                bool with_credentials = false;
                {
                    std::lock_guard<std::mutex> lock(mu);
                    from = target;
                    with_credentials = target_credentials;
                }
                buffered.fetch_sub(piece.buffer.size());
                piece.buffer.clear();
                piece.transient = false;
                const DownloadResult got =
                    download_attempt(from, "", piece.first, nullptr,
                                     with_credentials ? headers : no_headers, options, false,
                                     policy, worker_cancel, &piece);
                if (got.success && piece.total == total) {
                    std::lock_guard<std::mutex> lock(mu);
                    target = piece.url;
                    target_credentials = piece.credentials_live;
                    ready.emplace(index, std::move(piece.buffer));
                    cv.notify_all();
                    break;
                }
                if (stop.load()) return;
                // Signed CDN URLs expire; the origin hands out a fresh one.
                if (!resolved_again &&
                    (got.http_code == 401 || got.http_code == 403 || got.http_code == 410)) {
                    resolved_again = true;
                    std::lock_guard<std::mutex> lock(mu);
                    target = url;
                    target_credentials = true;
                    continue;
                }
                if (!piece.transient || attempt >= options.max_retries) {
                    fail(got.success ? "file size changed during download" : got.error_message);
                    return;
                }
                std::unique_lock<std::mutex> lock(mu);
                if (cv.wait_for(lock, std::chrono::milliseconds(delay_ms),
                                [&] { return stop.load() || !failure.empty(); })) {
                    return;
                }
                delay_ms = (std::min)(delay_ms * 2, options.max_retry_delay_ms);
            }
        }
    };

    std::vector<std::thread> pool;
    bool user_cancelled = false;
    if (commit(probe.buffer)) {
        if (chunk_count > 0) {
            LOG(INFO, "Download") << "Downloading over " << worker_count << " connections"
                                  << std::endl;
        }
        for (size_t i = 0; i < worker_count; ++i) {
            pool.emplace_back(worker);
        }
    }

    while (!write_failed && commit_chunk < chunk_count) {
        if (g_download_cancelled.load() || cancel.cancelled() ||
            (callback && !callback(committed + buffered.load(), total))) {
            user_cancelled = true;
            break;
        }
        std::string data;
        {
            std::unique_lock<std::mutex> lock(mu);
            cv.wait_for(lock, std::chrono::milliseconds(200),
                        [&] { return !failure.empty() || ready.count(commit_chunk) != 0; });
            auto it = ready.find(commit_chunk);
            if (it == ready.end()) {
                if (!failure.empty()) break;
                continue;
            }
            data = std::move(it->second);
            ready.erase(it);
        }
        buffered.fetch_sub(data.size());
        if (!commit(data)) break;
        {
            std::lock_guard<std::mutex> lock(mu);
            ++commit_chunk;
        }
        cv.notify_all();
    }

    {
        std::lock_guard<std::mutex> lock(mu);
        stop = true;
    }
    cv.notify_all();
    for (auto& thread : pool) {
        thread.join();
    }
    fclose(fp);

    result.bytes_downloaded = committed - prefix;
    result.total_bytes = total;
    if (user_cancelled) {
        result.cancelled = true;
        result.can_resume = true;
        result.error_message = "Download cancelled by user";
        return true;
    }
    if (write_failed) {
        if (!disk_is_full(partial_fs)) return false;
        result.disk_full = true;
        result.error_message = "Disk full: not enough space to complete download";
        return true;
    }
    if (committed < total) {
        LOG(WARNING, "Download") << "Parallel download stopped (" << failure
                                 << "); continuing on one connection" << std::endl;
        return false;
    }
    if (callback) callback(committed, total);
    result.success = true;
    return true;
}

bool HttpClient::verify_file_digest(const std::string& path,
                                    const std::string& algorithm,
                                    const std::string& value,
                                    std::string& error,
                                    const CancelToken& cancel,
                                    bool* mismatch) {
    if (mismatch) *mismatch = false;
    DownloadOptions options;
    options.expected_hash_algorithm = algorithm;
    options.expected_hash = value;

    const ExpectedHash expected = parse_expected_hash(options);
    if (!expected.present()) {
        if (options.expected_hash.empty()) {
            return true;
        }
        error = "Invalid or unsupported expected hash: " + options.expected_hash;
        return false;
    }

    const HashCheckResult result = verify_file_hash(path_from_utf8(path), expected, cancel);
    if (!result.ok) {
        if (mismatch) *mismatch = !result.actual.empty();
        error = result.error.empty() ? "content does not match the expected hash" : result.error;
        return false;
    }
    return true;
}

DownloadResult HttpClient::download_file(const std::string& url,
                                         const std::string& output_path,
                                         ProgressCallback callback,
                                         const std::map<std::string, std::string>& headers,
                                         const DownloadOptions& options,
                                         HttpSecurityPolicy policy,
                                         const CancelToken& cancel) try {
    DownloadResult final_result;
    int retry_delay_ms = options.initial_retry_delay_ms;
    const ExpectedHash expected_hash = parse_expected_hash(options);

    if (!options.expected_hash.empty() && !expected_hash.present()) {
        final_result.success = false;
        final_result.error_message = "Invalid or unsupported expected hash: " + options.expected_hash;
        return final_result;
    }

    // Use .partial extension for in-progress downloads
    std::string partial_path = output_path + ".partial";
    fs::path output_path_fs = path_from_utf8(output_path);
    fs::path partial_path_fs = path_from_utf8(partial_path);

    // A partial is only worth keeping when a later call may resume it; otherwise a
    // failed or cancelled multi-GB download would stay on disk.
    struct DiscardPartialOnExit {
        const fs::path& path;
        bool active;
        ~DiscardPartialOnExit() {
            if (active) {
                std::error_code ec;
                fs::remove(path, ec);
            }
        }
    } discard_partial_on_exit{partial_path_fs, !options.resume_partial};

    // If a verified final file exists next to a stale .partial file, trust the
    // verified final file and remove the stale partial.
    if (expected_hash.present() && fs::exists(output_path_fs) && fs::exists(partial_path_fs)) {
        auto hash_result = verify_file_hash(output_path_fs, expected_hash, cancel);
        if (hash_result.ok) {
            std::error_code remove_partial_ec;
            fs::remove(partial_path_fs, remove_partial_ec);
            final_result.success = true;
            final_result.bytes_downloaded = 0;
            LOG(INFO, "Download") << "File already exists and hash verified; removed stale partial: "
                                  << output_path << std::endl;
            return final_result;
        }

        std::error_code remove_output_ec;
        fs::remove(output_path_fs, remove_output_ec);
        if (remove_output_ec) {
            final_result.success = false;
            final_result.error_message = "Existing file failed verification and could not be removed: "
                                       + remove_output_ec.message();
            return final_result;
        }
    }

    // Check if final file already exists and is complete. When the caller
    // provided a content hash, the final path is only trusted if the hash
    // matches; otherwise remove it and force a fresh download.
    if (fs::exists(output_path_fs) && !fs::exists(partial_path_fs)) {
        if (expected_hash.present()) {
            auto hash_result = verify_file_hash(output_path_fs, expected_hash, cancel);
            if (hash_result.ok) {
                final_result.success = true;
                final_result.bytes_downloaded = 0;
                LOG(INFO, "Download") << "File already exists and hash verified: "
                                      << output_path << std::endl;
                return final_result;
            }

            LOG(WARNING, "Download") << "Existing file failed verification; removing for fresh download: "
                                     << output_path << std::endl;
            std::error_code remove_ec;
            fs::remove(output_path_fs, remove_ec);
            if (remove_ec) {
                final_result.success = false;
                final_result.error_message = "Existing file failed verification and could not be removed: "
                                           + remove_ec.message();
                return final_result;
            }
        } else {
            // Final file exists with no partial - consider it complete when no
            // stronger source-of-truth hash is available.
            final_result.success = true;
            final_result.bytes_downloaded = 0;
            LOG(INFO, "Download") << "File already exists: " << output_path << std::endl;
            return final_result;
        }
    }

    // Check for existing partial file to resume
    size_t resume_offset = 0;
    if (options.resume_partial && fs::exists(partial_path_fs)) {
        resume_offset = fs::file_size(partial_path_fs);
        if (resume_offset > 0) {
            LOG(INFO, "Download") << " Found partial file ("
                      << std::fixed << std::setprecision(1)
                      << (resume_offset / (1024.0 * 1024.0))
                      << " MB), resuming..." << std::endl;
        }
    }

    // A rate cap serializes downloads through one connection; parallel ranges would defeat it.
    if (options.connections > 1 && download_rate_limit_bytes_per_second_.load() == 0) {
        DownloadResult parallel;
        if (download_parallel(url, partial_path, resume_offset, callback, headers, options, policy,
                              cancel, parallel)) {
            if (parallel.cancelled) {
                LOG(INFO, "Download") << " Cancelled by user" << std::endl;
                return parallel;
            }
            if (parallel.disk_full) {
                LOG(ERROR, "HttpClient") << "[Download] " << parallel.error_message << std::endl;
                return parallel;
            }
            const HashCheckResult hash_result = expected_hash.present()
                ? verify_file_hash(partial_path_fs, expected_hash, cancel)
                : HashCheckResult{true, "", ""};
            if (hash_result.ok) {
                if (expected_hash.present()) {
                    LOG(INFO, "Download") << "Hash verified for " << output_path << std::endl;
                }
                promote_partial(partial_path_fs, output_path_fs, parallel);
                return parallel;
            }
            LOG(ERROR, "HttpClient") << "[Download] Download content verification failed for "
                                     << output_path << "; retrying from scratch" << std::endl;
            std::error_code remove_ec;
            fs::remove(partial_path_fs, remove_ec);
        }
        std::error_code size_ec;
        const auto partial_size = fs::file_size(partial_path_fs, size_ec);
        resume_offset = size_ec ? 0 : static_cast<size_t>(partial_size);
    }

    for (int attempt = 0; attempt <= options.max_retries; ++attempt) {
        if (cancel.cancelled()) {
            final_result.cancelled = true;
            final_result.can_resume = true;
            final_result.error_message = "Download cancelled by user";
            return final_result;
        }

        if (attempt > 0) {
            LOG(INFO, "Download") << " Retry " << attempt << "/" << options.max_retries
                      << " after " << (retry_delay_ms / 1000.0) << "s..." << std::endl;
            std::this_thread::sleep_for(std::chrono::milliseconds(retry_delay_ms));

            // Exponential backoff (parentheses avoid Windows min/max macro)
            retry_delay_ms = (std::min)(retry_delay_ms * 2, options.max_retry_delay_ms);

            if (options.resume_partial && fs::exists(partial_path_fs)) {
                size_t new_offset = fs::file_size(partial_path_fs);
                if (new_offset > resume_offset) {
                    resume_offset = new_offset;
                    LOG(INFO, "Download") << "Resuming from "
                              << std::fixed << std::setprecision(1)
                              << (resume_offset / (1024.0 * 1024.0)) << " MB" << std::endl;
                }
            }
        }

        ProgressCallback adjusted_callback = nullptr;
        if (callback) {
            adjusted_callback = [callback, resume_offset](size_t current, size_t total) -> bool {
                if (total > 0) {
                    return callback(resume_offset + current, resume_offset + total);
                }
                return callback(resume_offset + current, 0);
            };
        }

        const bool retrying_without_partial = (attempt > 0 && resume_offset == 0);
        const bool initial_range_request =
            options.force_initial_range_request ||
            (retrying_without_partial && options.range_retry_on_zero_byte_retry);

        {
            // Released between attempts so retry backoff does not stall other downloads.
            const int64_t rate_limit = download_rate_limit_bytes_per_second_.load();
            std::optional<std::lock_guard<std::mutex>> gate;
            if (rate_limit > 0) {
                gate.emplace(g_download_gate);
            }
            final_result = download_attempt(url, partial_path, resume_offset,
                                            adjusted_callback, headers, options,
                                            initial_range_request, policy, cancel);
        }

        // If cancelled by user, return immediately without retrying
        if (final_result.cancelled) {
            LOG(INFO, "Download") << " Cancelled by user" << std::endl;
            return final_result;
        }

        // If disk is full, fail immediately — retrying will just waste bandwidth
        if (final_result.disk_full) {
            LOG(ERROR, "HttpClient") << "[Download] " << final_result.error_message << std::endl;
            return final_result;
        }

        if (final_result.success) {
            if (expected_hash.present()) {
                auto hash_result = verify_file_hash(partial_path_fs, expected_hash, cancel);
                if (!hash_result.ok) {
                    final_result.success = false;
                    final_result.can_resume = false;
                    final_result.error_message = "Download content verification failed for " + output_path +
                                                 ": " + hash_result.error;
                    std::error_code remove_ec;
                    fs::remove(partial_path_fs, remove_ec);
                    resume_offset = 0;

                    if (attempt < options.max_retries) {
                        LOG(ERROR, "HttpClient") << "[Download] " << final_result.error_message
                                                  << "; retrying from scratch" << std::endl;
                        continue;
                    }

                    break;
                }
                LOG(INFO, "Download") << "Hash verified for " << output_path << std::endl;
            }

            promote_partial(partial_path_fs, output_path_fs, final_result);
            return final_result;
        }

        // A permanent transport failure (unsupported protocol, malformed URL)
        // can never succeed on retry. Stop immediately and leave any partial
        // file in place rather than removing it on each doomed attempt.
        if (final_result.permanent) {
            LOG(ERROR, "HttpClient") << "[Download] " << final_result.error_message << std::endl;
            break;
        }

        // Don't retry permanent HTTP failures (4xx client errors).
        // 408 Request Timeout and 429 Too Many Requests are transient and still retried.
        bool is_permanent_4xx = (final_result.http_code >= 400 && final_result.http_code < 500
                                 && final_result.http_code != 408
                                 && final_result.http_code != 429
                                 && !(options.retry_forbidden && final_result.http_code == 403));
        if (is_permanent_4xx) {
            LOG(ERROR, "HttpClient") << "[Download] " << final_result.error_message << std::endl;
            if (fs::exists(partial_path_fs)) {
                fs::remove(partial_path_fs);
            }
            break;
        }

        if (!final_result.can_resume && attempt < options.max_retries) {
            LOG(ERROR, "HttpClient") << "\n[Download] Error (attempt " << (attempt + 1) << "): "
                      << final_result.error_message << std::endl;

            if (fs::exists(partial_path_fs)) {
                LOG(WARNING, "HttpClient") << "[Download] Removing incomplete file for fresh retry..." << std::endl;
                fs::remove(partial_path_fs);
            }
            resume_offset = 0;
        } else if (final_result.can_resume) {
            LOG(WARNING, "HttpClient") << "\n[Download] Connection interrupted (attempt " << (attempt + 1) << "): "
                      << final_result.curl_error << std::endl;
        } else {
            break;
        }
    }

    std::ostringstream oss;
    oss << "Download failed after " << (options.max_retries + 1) << " attempts.\n";
    oss << "Last error: " << final_result.error_message;

    if (options.resume_partial && fs::exists(partial_path_fs)) {
        size_t partial_size = fs::file_size(partial_path_fs);
        if (partial_size > 0) {
            oss << "\n\nPartial file preserved: " << partial_path;
            oss << "\nPartial size: " << std::fixed << std::setprecision(1)
                << (partial_size / (1024.0 * 1024.0)) << " MB";
            oss << "\n\nRun the command again to resume from where it left off.";
        }
    }

    final_result.error_message = oss.str();
    return final_result;
} catch (const HttpClientCancellationException& error) {
    DownloadResult result;
    result.cancelled = true;
    result.error_message = error.what();
    if (options.resume_partial) {
        std::error_code ec;
        const auto size = fs::file_size(path_from_utf8(output_path + ".partial"), ec);
        result.can_resume = !ec && size > 0;
    }
    return result;
}

bool HttpClient::is_reachable(const std::string& url,
                              int timeout_seconds,
                              HttpSecurityPolicy policy,
                              bool accept_redirect) {
    std::string outcome;
    return is_reachable(url, timeout_seconds, policy, accept_redirect, outcome);
}

bool HttpClient::is_reachable(const std::string& url,
                              int timeout_seconds,
                              HttpSecurityPolicy policy,
                              bool accept_redirect,
                              std::string& outcome) {
    CURL* curl = curl_easy_init();
    if (!curl) {
        outcome = "curl_easy_init failed";
        return false;
    }

    std::string response_body;
    char error_buffer[CURL_ERROR_SIZE] = {};

    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, timeout_seconds);
    curl_easy_setopt(curl, CURLOPT_USERAGENT, "lemon.cpp/1.0");
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, write_callback);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &response_body);
    curl_easy_setopt(curl, CURLOPT_ERRORBUFFER, error_buffer);
    if (!apply_http_security_policy(curl, policy, false)) {
        curl_easy_cleanup(curl);
        outcome = "HTTP security policy could not be applied";
        return false;
    }

    CURLcode res = curl_easy_perform(curl);

    if (res != CURLE_OK) {
        curl_easy_cleanup(curl);
        outcome = "curl error " + std::to_string(static_cast<int>(res)) + " (" +
                  curl_easy_strerror(res) + ")";
        if (error_buffer[0] != '\0') {
            outcome += ": " + std::string(error_buffer);
        }
        return false;
    }

    // Check HTTP status code
    long response_code = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &response_code);
    curl_easy_cleanup(curl);
    outcome = "HTTP " + std::to_string(response_code);

    if (accept_redirect && response_code >= 300 && response_code < 400) {
        return true;
    }
    return response_code == 200;
}

} // namespace utils
} // namespace lemon
