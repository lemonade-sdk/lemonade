#include <lemon/utils/http_client.h>
#include <lemon/utils/path_utils.h>
#include <lemon/utils/aixlog.hpp>
#include <curl/curl.h>
#include <iomanip>
#include <sstream>
#include <stdexcept>
#include <iostream>
#include <limits>
#include <thread>
#include <chrono>
#include <filesystem>
#include <algorithm>
#include <cctype>
#include <condition_variable>
#include <cstring>
#include <fstream>
#include <memory>
#include <mutex>
#include <optional>
#include <string_view>
#include <system_error>
#include <vector>
#include <openssl/evp.h>

#ifdef _WIN32
#include <windows.h>
#include <winioctl.h>
#endif

namespace fs = std::filesystem;

namespace lemon {
namespace utils {

std::atomic<bool> g_download_cancelled{false};

// libcurl's implicit global init is not thread-safe; do it once at static init
// before any worker thread can create an easy handle.
namespace {
struct CurlGlobalInit {
    CurlGlobalInit() { curl_global_init(CURL_GLOBAL_DEFAULT); }
};
CurlGlobalInit g_curl_global_init;
}  // namespace

std::atomic<long> HttpClient::default_timeout_seconds_{300};

std::atomic<int64_t> HttpClient::download_rate_limit_bytes_per_second_{0};

// Serializes transfers so concurrent downloads cannot exceed the cap in aggregate.
static std::mutex g_download_gate;

namespace {

// Bounds the TCP handshake so an unroutable host cannot hold a worker for the
// full request timeout.
constexpr long kConnectTimeoutSeconds = 30;

// Resolves the 0-means-default convention shared by every request method.
// Without this, curl reads 0 as "no timeout" and a silent upstream parks the
// calling httplib worker permanently.
long effective_timeout(long timeout_seconds) {
    if (timeout_seconds == HttpClient::kNoTimeout) {
        return 0;
    }
    return timeout_seconds > 0 ? timeout_seconds
                               : HttpClient::get_default_timeout();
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
                                                const std::string& git_blob_prefix) {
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

    std::ifstream file(path, std::ios::binary);
    if (!file.is_open()) {
        result.error = "failed to open file for hash verification";
        return result;
    }

    constexpr size_t buffer_size = 1024 * 1024;
    std::vector<unsigned char> buffer(buffer_size);
    while (file.good()) {
        file.read(reinterpret_cast<char*>(buffer.data()), static_cast<std::streamsize>(buffer.size()));
        const std::streamsize count = file.gcount();
        if (count > 0 &&
            EVP_DigestUpdate(ctx.get(), buffer.data(), static_cast<size_t>(count)) != 1) {
            result.error = "failed while hashing file with OpenSSL";
            return result;
        }
    }
    if (file.bad()) {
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

static HashCheckResult calculate_file_hash(const fs::path& path, const ExpectedHash& expected) {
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

    result = digest_file_with_library(path, expected, git_blob_prefix);
    if (!result.ok && result.error.empty()) {
        result.error = "hash mismatch: expected " + expected.algorithm + ":" + expected.value +
                       ", got " + expected.algorithm + ":" + result.actual;
    }
    return result;
}

static HashCheckResult verify_file_hash(const fs::path& path, const ExpectedHash& expected) {
    auto result = calculate_file_hash(path, expected);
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

// Where downloaded bytes land, and whether the current response is a hop
// whose body must never reach the file.
struct DownloadSink {
    FILE* file = nullptr;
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

static int post_cancel_xferinfo_callback(void* clientp, curl_off_t, curl_off_t, curl_off_t,
                                         curl_off_t) {
    if (!clientp) return 0;
    auto* token = static_cast<const RequestCancelToken*>(clientp);
    try {
        return token->cancelled();
    } catch (...) {
        // Never allow a C++ exception to cross libcurl's C callback boundary.
        // Failing closed is safer than leaving an orphaned upstream request.
        return 1;
    }
}

static int stream_cancel_xferinfo_callback(void* clientp, curl_off_t, curl_off_t,
                                           curl_off_t, curl_off_t) {
    auto* should_cancel = static_cast<std::function<bool()>*>(clientp);
    if (!should_cancel || !*should_cancel) {
        return 0;
    }

    try {
        return (*should_cancel)() ? 1 : 0;
    } catch (...) {
        // Never allow a C++ exception to cross libcurl's C callback boundary.
        // Failing closed is safer than leaving an orphaned upstream request.
        return 1;
    }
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

}  // namespace

struct ProgressData {
    ProgressCallback callback;
    const CancelToken* cancel = nullptr;
    bool redirecting_body = false;
    bool cancelled = false;
    bool stalled = false;
    long stalled_after = 0;
    bool waiting_for_first_byte = false;
    bool expect_partial_response = false;
    bool range_ignored = false;
    // A resumed transfer accepts a body from the one offset it asked for.
    curl_off_t requested_offset = 0;
    bool range_offset_matches = false;
    bool range_mismatch = false;
    long current_response_code = 0;
    int no_progress_timeout = 0;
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
        return total;
    }

    if (data->expect_partial_response) {
        const size_t colon = line.find(':');
        if (colon != std::string::npos &&
            same_ignore_case(std::string_view(line.data(), colon), "content-range")) {
            curl_off_t offset = 0;
            data->range_offset_matches = content_range_offset(line.substr(colon + 1), offset) &&
                                         offset == data->requested_offset;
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
            data->waiting_for_first_byte = true;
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

        const long stall_timeout =
            data->waiting_for_first_byte
                ? static_cast<long>(data->no_progress_timeout) * 5L
                : static_cast<long>(data->no_progress_timeout);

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

    if (cancel.flag != nullptr || cancel.should_cancel != nullptr) {
        curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, post_cancel_xferinfo_callback);
        curl_easy_setopt(curl, CURLOPT_XFERINFODATA, &cancel);
        curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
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

    if (cancel.flag != nullptr || cancel.should_cancel != nullptr) {
        curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, post_cancel_xferinfo_callback);
        curl_easy_setopt(curl, CURLOPT_XFERINFODATA, &cancel);
        curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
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
    if (cancel.flag != nullptr || cancel.should_cancel != nullptr) {
        curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, post_cancel_xferinfo_callback);
        curl_easy_setopt(curl, CURLOPT_XFERINFODATA, &cancel);
        curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
    }
    if (!apply_http_security_policy(curl, policy, false)) {
        curl_mime_free(mime);
        curl_easy_cleanup(curl);
        throw std::runtime_error("Failed to apply HTTP security policy");
    }
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, effective_timeout(timeout_seconds));
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, kConnectTimeoutSeconds);
    curl_easy_setopt(curl, CURLOPT_USERAGENT, "lemon.cpp/1.0");

    CURLcode res = curl_easy_perform(curl);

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
    curl_easy_setopt(curl, CURLOPT_LOW_SPEED_LIMIT, 1L);
    curl_easy_setopt(curl, CURLOPT_LOW_SPEED_TIME, effective_timeout(timeout_seconds));
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, kConnectTimeoutSeconds);
    if (options.total_timeout_ms > 0)
        curl_easy_setopt(curl, CURLOPT_TIMEOUT_MS, options.total_timeout_ms);
    if (options.connection_timeout_ms > 0)
        curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT_MS, options.connection_timeout_ms);
    if (options.direct_connection) curl_easy_setopt(curl, CURLOPT_PROXY, "");
    curl_easy_setopt(curl, CURLOPT_USERAGENT, "lemon.cpp/1.0");

    if (should_cancel) {
        curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, stream_cancel_xferinfo_callback);
        curl_easy_setopt(curl, CURLOPT_XFERINFODATA, &should_cancel);
        curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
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

// Redirect hops are walked one request at a time. libcurl would re-send the
// request's custom headers to any host a Location names; the repository's
// credentials are only owed to the origin that produced them, so each hop
// is chosen here and the header list is cut at a cross-origin boundary.
struct HopResult {
    CURLcode code = CURLE_OK;
    std::string url;
    bool credentials_live = false;
    std::string redirect_error;
};

static HopResult perform_following_hops(CURL* curl,
                                        const std::string& url,
                                        const std::map<std::string, std::string>& headers,
                                        const struct curl_slist* every_hop_headers,
                                        HttpSecurityPolicy policy) {
    const bool follow_hops = policy != HttpSecurityPolicy::TrustedLoopback;
    if (follow_hops) {
        curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 0L);
    }

    const auto request_list = [&](bool with_credentials) {
        struct curl_slist* list = nullptr;
        if (with_credentials) {
            for (const auto& header : headers) {
                std::string header_str = header.first + ": " + header.second;
                list = curl_slist_append(list, header_str.c_str());
            }
        }
        for (const struct curl_slist* node = every_hop_headers; node != nullptr;
             node = node->next) {
            list = curl_slist_append(list, node->data);
        }
        return list;
    };

    HopResult result;
    result.url = url;
    result.credentials_live = !headers.empty();
    const std::string auth_origin = url_origin(url);
    struct curl_slist* header_list = request_list(result.credentials_live);
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, header_list);
    const int kMaxRedirectHops = 5;
    int hops = 0;
    for (;;) {
        curl_easy_setopt(curl, CURLOPT_URL, result.url.c_str());
        result.code = curl_easy_perform(curl);
        if (result.code != CURLE_OK) {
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
            result.redirect_error = "Redirect response without a usable Location";
            break;
        }
        if (!redirect_target_allowed(policy, target)) {
            result.redirect_error =
                "Redirect to a disallowed scheme: " + target.substr(0, target.find("://"));
            break;
        }
        if (++hops > kMaxRedirectHops) {
            result.redirect_error = "Too many redirects";
            break;
        }
        if (result.credentials_live && url_origin(target) != auth_origin) {
            result.credentials_live = false;
        }
        result.url = target;
        curl_slist_free_all(header_list);
        header_list = request_list(result.credentials_live);
        curl_easy_setopt(curl, CURLOPT_HTTPHEADER, header_list);
    }

    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, nullptr);
    curl_slist_free_all(header_list);
    return result;
}

DownloadResult HttpClient::download_attempt(const std::string& url,
                                            const std::string& output_path,
                                            size_t resume_from,
                                            ProgressCallback callback,
                                            const std::map<std::string, std::string>& headers,
                                            const DownloadOptions& options,
                                            bool initial_range_request,
                                            HttpSecurityPolicy policy,
                                            const CancelToken& cancel) {
    DownloadResult result;

    CURL* curl = curl_easy_init();
    if (!curl) {
        result.error_message = "Failed to initialize CURL";
        return result;
    }

    const char* mode = (resume_from > 0) ? "ab" : "wb";
    fs::path output_path_fs = path_from_utf8(output_path);
#ifdef _WIN32
    std::wstring wide_mode = (resume_from > 0) ? L"ab" : L"wb";
    FILE* fp = _wfopen(output_path_fs.c_str(), wide_mode.c_str());
#else
    FILE* fp = fopen(output_path.c_str(), mode);
#endif
    if (!fp) {
        result.error_message = "Failed to open file for writing: " + output_path;
        curl_easy_cleanup(curl);
        return result;
    }

    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, write_file_callback);
    if (!apply_http_security_policy(curl, policy, true)) {
        result.error_message = "Failed to apply HTTP security policy";
        fclose(fp);
        curl_easy_cleanup(curl);
        return result;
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

    const int no_progress_timeout = static_cast<int>(effective_timeout(options.no_progress_timeout));
    auto prog_data = std::make_unique<ProgressData>();
    prog_data->callback = callback;
    prog_data->cancel = &cancel;
    prog_data->no_progress_timeout = no_progress_timeout;
    prog_data->last_progress_time = std::chrono::steady_clock::now();
    DownloadSink sink;
    sink.file = fp;
    sink.prog = prog_data.get();
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &sink);
    curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, header_callback);
    curl_easy_setopt(curl, CURLOPT_HEADERDATA, prog_data.get());
    curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, progress_callback);
    curl_easy_setopt(curl, CURLOPT_XFERINFODATA, prog_data.get());
    curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);

    struct curl_slist* range_list = nullptr;
    if (resume_from > 0) {
        prog_data->expect_partial_response = true;
        prog_data->requested_offset = static_cast<curl_off_t>(resume_from);
        const std::string range = "Range: bytes=" + std::to_string(resume_from) + "-";
        range_list = curl_slist_append(range_list, range.c_str());
    }
    const HopResult hop = perform_following_hops(curl, url, headers, range_list, policy);
    const CURLcode res = hop.code;
    const bool credentials_live = hop.credentials_live;
    const std::string& current_url = hop.url;
    const std::string& redirect_error = hop.redirect_error;

    bool was_cancelled = prog_data->cancelled;
    bool was_stalled = prog_data->stalled;

    curl_off_t downloaded = 0;
    curl_off_t total = 0;
    curl_easy_getinfo(curl, CURLINFO_SIZE_DOWNLOAD_T, &downloaded);
    curl_easy_getinfo(curl, CURLINFO_CONTENT_LENGTH_DOWNLOAD_T, &total);

    result.bytes_downloaded = static_cast<size_t>(downloaded);
    result.total_bytes = (total > 0) ? static_cast<size_t>(total) : 0;

    fclose(fp);
    curl_slist_free_all(range_list);
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &result.http_code);

    result.curl_code = static_cast<int>(res);
    result.curl_error = curl_easy_strerror(res);

    curl_easy_cleanup(curl);

    if (was_stalled) {
        size_t current_file_size = 0;
        if (fs::exists(output_path_fs)) {
            current_file_size = fs::file_size(output_path_fs);
        }

        result.cancelled = false;
        result.can_resume = current_file_size > 0;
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
        if (result.http_code == 416 && resume_from > 0) {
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
        return result;
    }

    result.success = true;
    return result;
}

bool HttpClient::verify_file_digest(const std::string& path,
                                    const std::string& algorithm,
                                    const std::string& value,
                                    std::string& error) {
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

    const HashCheckResult result = verify_file_hash(path_from_utf8(path), expected);
    if (!result.ok) {
        error = result.error.empty() ? "content does not match the expected hash" : result.error;
        return false;
    }
    return true;
}

namespace {

constexpr char kPartJournalMagic[8] = {'L', 'E', 'M', 'P', 'A', 'R', 'T', '4'};
constexpr uint64_t kChunkSize = 256ull * 1024 * 1024;
constexpr int kMaxConcurrency = 32;
constexpr int kInitialConcurrency = 4;
constexpr uint64_t kPartFlushInterval = 4ull * 1024 * 1024;

FILE* open_binary(const fs::path& path, const char* mode) {
#ifdef _WIN32
    return _wfopen(path.c_str(), std::wstring(mode, mode + std::strlen(mode)).c_str());
#else
    return fopen(path.c_str(), mode);
#endif
}

struct FileCloser {
    void operator()(FILE* fp) const { fclose(fp); }
};

struct CurlCloser {
    void operator()(CURL* curl) const { curl_easy_cleanup(curl); }
};

void put_u64_le(std::string& out, uint64_t v) {
    for (int i = 0; i < 8; ++i) out.push_back(static_cast<char>((v >> (8 * i)) & 0xFF));
}

uint64_t get_u64_le(const unsigned char* p) {
    uint64_t v = 0;
    for (int i = 0; i < 8; ++i) v |= static_cast<uint64_t>(p[i]) << (8 * i);
    return v;
}

// The chunk in flight. Every byte before its first span is already on disk and
// every byte after its last one is not.
struct PartJournal {
    uint64_t total = 0;
    std::vector<std::pair<uint64_t, uint64_t>> spans;
    std::vector<uint64_t> offsets;

    uint64_t begin() const { return spans.front().first; }
    uint64_t end() const { return spans.back().second + 1; }
    uint64_t bytes_on_disk() const {
        uint64_t bytes = begin();
        for (uint64_t offset : offsets) bytes += offset;
        return bytes;
    }
};

PartJournal plan_chunk(uint64_t total, uint64_t begin, uint64_t max_bytes, int connections) {
    const uint64_t length = (std::min)(max_bytes, total - begin);
    const uint64_t parts = (std::min)(static_cast<uint64_t>(connections), length);
    const uint64_t span = length / parts;

    PartJournal chunk;
    chunk.total = total;
    for (uint64_t i = 0; i < parts; ++i) {
        const uint64_t start = begin + span * i;
        const uint64_t last = (i + 1 == parts) ? begin + length - 1 : start + span - 1;
        chunk.spans.emplace_back(start, last);
        chunk.offsets.push_back(0);
    }
    return chunk;
}

bool write_part_journal(const std::string& partial_path, const PartJournal& chunk) {
    std::string buf(kPartJournalMagic, sizeof(kPartJournalMagic));
    put_u64_le(buf, chunk.total);
    put_u64_le(buf, static_cast<uint64_t>(chunk.spans.size()));
    for (size_t i = 0; i < chunk.spans.size(); ++i) {
        put_u64_le(buf, chunk.spans[i].first);
        put_u64_le(buf, chunk.spans[i].second);
        put_u64_le(buf, chunk.offsets[i]);
    }

    const fs::path journal = path_from_utf8(part_journal_path(partial_path));
    const fs::path tmp = path_from_utf8(part_journal_path(partial_path) + ".tmp");
    FILE* fp = open_binary(tmp, "wb");
    if (!fp) return false;
    const bool wrote = fwrite(buf.data(), 1, buf.size(), fp) == buf.size();
    const bool closed = fclose(fp) == 0;
    std::error_code ec;
    if (!wrote || !closed || !atomic_replace_file(tmp, journal, ec)) {
        fs::remove(tmp, ec);
        return false;
    }
    return true;
}

bool read_part_journal(const std::string& partial_path, PartJournal& out) {
    constexpr size_t kHeaderBytes = sizeof(kPartJournalMagic) + 16;
    constexpr size_t kMaxJournalBytes = kHeaderBytes + kMaxConcurrency * 24;

    std::ifstream in(path_from_utf8(part_journal_path(partial_path)), std::ios::binary);
    if (!in) return false;
    std::string buf(kMaxJournalBytes + 1, '\0');
    in.read(&buf[0], static_cast<std::streamsize>(buf.size()));
    buf.resize(static_cast<size_t>(in.gcount()));
    if (buf.size() < kHeaderBytes || buf.size() > kMaxJournalBytes) return false;
    if (std::memcmp(buf.data(), kPartJournalMagic, sizeof(kPartJournalMagic)) != 0) return false;

    const auto* p = reinterpret_cast<const unsigned char*>(buf.data()) + sizeof(kPartJournalMagic);
    PartJournal chunk;
    chunk.total = get_u64_le(p);
    const uint64_t parts = get_u64_le(p + 8);
    if (parts == 0 || parts > kMaxConcurrency) return false;
    if (buf.size() != kHeaderBytes + parts * 24) return false;

    for (size_t i = 0; i < parts; ++i) {
        const uint64_t start = get_u64_le(p + 16 + i * 24);
        const uint64_t last = get_u64_le(p + 24 + i * 24);
        const uint64_t done = get_u64_le(p + 32 + i * 24);
        if (last >= chunk.total || start > last || done > last - start + 1) return false;
        if (i > 0 && start != chunk.spans.back().second + 1) return false;
        chunk.spans.emplace_back(start, last);
        chunk.offsets.push_back(done);
    }
    if (chunk.end() - chunk.begin() > kChunkSize) return false;
    out = std::move(chunk);
    return true;
}

// Decides how many connections the next chunk opens. Extra ones only pay when a
// single one leaves bandwidth unused, and neither the host nor the link says so up
// front, so a transfer opens with one connection, tries several, and keeps them only
// if together they were measurably faster.
class ConnectionTuner {
public:
    ConnectionTuner(int cap, uint64_t probe_bytes)
        : cap_(cap),
          start_((std::min)(kInitialConcurrency, cap)),
          parallel_(start_),
          probe_bytes_(probe_bytes),
          phase_(probe_bytes > 0 ? Phase::Single : Phase::Parallel) {}

    void resume_with(int connections) {
        phase_ = connections > 1 ? Phase::Parallel : Phase::Single;
        parallel_ = (std::max)(connections, start_);
    }

    int connections() const {
        if (phase_ == Phase::Single) return 1;
        return phase_ == Phase::Trial ? start_ : parallel_;
    }

    uint64_t chunk_bytes() const {
        if (phase_ == Phase::Parallel || settled_ || probe_bytes_ == 0) return kChunkSize;
        const uint64_t count = static_cast<uint64_t>(connections());
        return probe_bytes_ > kChunkSize / count ? kChunkSize : probe_bytes_ * count;
    }

    void chunk_finished(double bytes_per_second) {
        switch (phase_) {
            case Phase::Single:
                single_bps_ = bytes_per_second;
                if (singles_before_trial_ > 0) {
                    --singles_before_trial_;
                } else {
                    phase_ = Phase::Trial;
                }
                break;
            case Phase::Trial:
                settled_ = true;
                if (bytes_per_second >= kWorthwhileGain * single_bps_) {
                    phase_ = Phase::Parallel;
                    parallel_ = start_;
                    peak_bps_ = bytes_per_second;
                } else {
                    phase_ = Phase::Single;
                    singles_before_trial_ = kSinglesBetweenTrials;
                }
                break;
            case Phase::Parallel:
                peak_bps_ = (std::max)(peak_bps_, bytes_per_second);
                if (bytes_per_second < 0.5 * peak_bps_) {
                    parallel_ = (std::max)(start_, parallel_ - parallel_ / 4);
                } else if (parallel_ < cap_) {
                    ++parallel_;
                }
                break;
        }
    }

private:
    enum class Phase { Single, Trial, Parallel };
    static constexpr double kWorthwhileGain = 1.25;
    static constexpr int kSinglesBetweenTrials = 3;

    int cap_;
    int start_;
    int parallel_;
    uint64_t probe_bytes_;
    Phase phase_;
    bool settled_ = false;
    int singles_before_trial_ = 0;
    double single_bps_ = 0.0;
    double peak_bps_ = 0.0;
};

struct PartContext {
    FILE* fp = nullptr;
    uint64_t expected_start = 0;
    uint64_t expected_last = 0;
    uint64_t expected_total = 0;
    uint64_t remaining = 0;
    uint64_t since_flush = 0;
    long status = 0;
    bool range_matches = false;
    bool range_unusable = false;
    bool write_failed = false;
    std::atomic<uint64_t>* received = nullptr;
    std::atomic<uint64_t>* durable = nullptr;
    const std::atomic<bool>* stop = nullptr;
    long no_progress_timeout = 0;
    curl_off_t last_dlnow = 0;
    std::chrono::steady_clock::time_point last_progress{};
};

// The last byte `bytes 400-999/1000` covers.
bool content_range_last(const std::string& value, uint64_t& last) {
    const auto dash = value.find('-');
    const auto slash = value.find('/', dash == std::string::npos ? 0 : dash);
    if (dash == std::string::npos || slash == std::string::npos) return false;
    const std::string digits = value.substr(dash + 1, slash - dash - 1);
    if (digits.empty() || digits.find_first_not_of("0123456789") != std::string::npos) {
        return false;
    }
    try {
        last = std::stoull(digits);
    } catch (const std::exception&) {
        return false;
    }
    return true;
}

bool content_range_total_matches(const std::string& value, uint64_t expected) {
    const auto slash = value.find('/');
    if (slash == std::string::npos) return false;
    const auto first = value.find_first_not_of(" \t", slash + 1);
    if (first == std::string::npos || value[first] == '*') return false;
    try {
        return std::stoull(value.substr(first)) == expected;
    } catch (const std::exception&) {
        return false;
    }
}

size_t part_header_callback(char* buffer, size_t size, size_t nitems, void* userdata) {
    const size_t total = size * nitems;
    auto* ctx = static_cast<PartContext*>(userdata);
    const std::string line(buffer, total);

    if (line.rfind("HTTP/", 0) == 0) {
        std::istringstream iss(line);
        std::string version;
        ctx->status = 0;
        iss >> version >> ctx->status;
        ctx->range_matches = false;
        ctx->last_progress = std::chrono::steady_clock::now();
        return total;
    }

    const size_t colon = line.find(':');
    if (colon != std::string::npos &&
        same_ignore_case(std::string_view(line.data(), colon), "content-range")) {
        const std::string value = line.substr(colon + 1);
        curl_off_t offset = 0;
        uint64_t last = 0;
        ctx->range_matches = content_range_offset(value, offset) &&
                             static_cast<uint64_t>(offset) == ctx->expected_start &&
                             content_range_last(value, last) && last == ctx->expected_last &&
                             content_range_total_matches(value, ctx->expected_total);
    }
    return total;
}

size_t part_write_callback(void* ptr, size_t size, size_t nmemb, void* userdata) {
    auto* ctx = static_cast<PartContext*>(userdata);
    const size_t bytes = size * nmemb;

    // A redirect or error body is not the file; its status decides what happens next.
    if (ctx->status < 200 || ctx->status >= 300) return bytes;
    if (ctx->status != 206 || !ctx->range_matches) {
        ctx->range_unusable = true;
        return 0;
    }
    if (bytes > ctx->remaining) return 0;

    if (fwrite(ptr, 1, bytes, ctx->fp) != bytes) {
        ctx->write_failed = true;
        return 0;
    }
    ctx->remaining -= bytes;
    ctx->since_flush += bytes;
    ctx->received->fetch_add(bytes);

    if (ctx->since_flush >= kPartFlushInterval || ctx->remaining == 0) {
        if (fflush(ctx->fp) != 0) {
            ctx->write_failed = true;
            return 0;
        }
        ctx->durable->store(ctx->received->load());
        ctx->since_flush = 0;
    }
    return bytes;
}

int part_progress_callback(void* clientp, curl_off_t, curl_off_t dlnow, curl_off_t, curl_off_t) {
    auto* ctx = static_cast<PartContext*>(clientp);
    if (g_download_cancelled.load() || ctx->stop->load()) return 1;

    const auto now = std::chrono::steady_clock::now();
    if (dlnow > ctx->last_dlnow) {
        ctx->last_dlnow = dlnow;
        ctx->last_progress = now;
        return 0;
    }
    const auto idle =
        std::chrono::duration_cast<std::chrono::seconds>(now - ctx->last_progress).count();
    return ctx->no_progress_timeout > 0 && idle >= ctx->no_progress_timeout ? 1 : 0;
}

struct PartOutcome {
    bool success = false;
    bool disk_full = false;
    bool range_unusable = false;
    bool permanent = false;
    long http_code = 0;
    CURLcode curl_code = CURLE_OK;
    std::string error;

    // Nothing the other parts still fetch can rescue the chunk.
    bool decisive() const { return disk_full || range_unusable || permanent; }
};

// Downloads one byte range with retry, continuing from what already reached the disk.
PartOutcome run_part(const std::string& url,
                     const std::string& partial_path,
                     uint64_t total_size,
                     uint64_t start,
                     uint64_t last,
                     std::atomic<uint64_t>& received,
                     std::atomic<uint64_t>& durable,
                     const std::atomic<bool>& stop,
                     const std::map<std::string, std::string>& headers,
                     const DownloadOptions& options,
                     HttpSecurityPolicy policy) {
    const auto stopped = [&stop] { return stop.load() || g_download_cancelled.load(); };

    PartOutcome outcome;
    int retry_delay_ms = options.initial_retry_delay_ms;

    for (int attempt = 0; attempt <= options.max_retries; ++attempt) {
        if (attempt > 0) {
            for (int slept = 0; slept < retry_delay_ms && !stopped(); slept += 100) {
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
            }
            retry_delay_ms = (std::min)(retry_delay_ms * 2, options.max_retry_delay_ms);
        }

        const uint64_t done = received.load();
        if (start + done > last) {
            outcome.success = true;
            return outcome;
        }
        if (stopped()) return outcome;

        std::unique_ptr<FILE, FileCloser> fp(open_binary(path_from_utf8(partial_path), "r+b"));
        if (!fp) {
            outcome.error = "Failed to open " + partial_path;
            return outcome;
        }
        setvbuf(fp.get(), nullptr, _IOFBF, 1 << 20);
#ifdef _WIN32
        const bool seeked = _fseeki64(fp.get(), static_cast<__int64>(start + done), SEEK_SET) == 0;
#else
        const bool seeked = fseeko(fp.get(), static_cast<off_t>(start + done), SEEK_SET) == 0;
#endif
        if (!seeked) {
            outcome.error = "Failed to seek in " + partial_path;
            return outcome;
        }

        std::unique_ptr<CURL, CurlCloser> curl(curl_easy_init());
        if (!curl) {
            outcome.error = "Failed to initialize CURL";
            return outcome;
        }
        if (!apply_http_security_policy(curl.get(), policy, true)) {
            outcome.error = "Failed to apply HTTP security policy";
            return outcome;
        }

        PartContext ctx;
        ctx.fp = fp.get();
        ctx.received = &received;
        ctx.durable = &durable;
        ctx.stop = &stop;
        ctx.expected_start = start + done;
        ctx.expected_last = last;
        ctx.expected_total = total_size;
        ctx.remaining = last - (start + done) + 1;
        ctx.no_progress_timeout = effective_timeout(options.no_progress_timeout);
        ctx.last_progress = std::chrono::steady_clock::now();

        const std::string range = std::to_string(start + done) + "-" + std::to_string(last);
        curl_easy_setopt(curl.get(), CURLOPT_RANGE, range.c_str());
        curl_easy_setopt(curl.get(), CURLOPT_WRITEFUNCTION, part_write_callback);
        curl_easy_setopt(curl.get(), CURLOPT_WRITEDATA, &ctx);
        curl_easy_setopt(curl.get(), CURLOPT_HEADERFUNCTION, part_header_callback);
        curl_easy_setopt(curl.get(), CURLOPT_HEADERDATA, &ctx);
        curl_easy_setopt(curl.get(), CURLOPT_XFERINFOFUNCTION, part_progress_callback);
        curl_easy_setopt(curl.get(), CURLOPT_XFERINFODATA, &ctx);
        curl_easy_setopt(curl.get(), CURLOPT_NOPROGRESS, 0L);
        curl_easy_setopt(curl.get(), CURLOPT_TIMEOUT, 0L);
        curl_easy_setopt(curl.get(), CURLOPT_USERAGENT, "lemon.cpp/1.0");
        curl_easy_setopt(curl.get(), CURLOPT_CONNECTTIMEOUT,
                         static_cast<long>(options.connect_timeout));
        curl_easy_setopt(curl.get(), CURLOPT_LOW_SPEED_LIMIT,
                         static_cast<long>(options.low_speed_limit));
        curl_easy_setopt(curl.get(), CURLOPT_LOW_SPEED_TIME,
                         static_cast<long>(options.low_speed_time));

        const HopResult hop = perform_following_hops(curl.get(), url, headers, nullptr, policy);
        curl_easy_getinfo(curl.get(), CURLINFO_RESPONSE_CODE, &outcome.http_code);
        outcome.curl_code = hop.code;

        if (fflush(fp.get()) != 0 || ctx.write_failed) {
            std::error_code space_ec;
            const auto space =
                fs::space(get_disk_space_probe_path(path_from_utf8(partial_path)), space_ec);
            outcome.disk_full = !space_ec && space.available < 1024 * 1024;
            outcome.error = outcome.disk_full
                                ? "Disk full: not enough space to complete download"
                                : "Failed to write to " + partial_path;
            return outcome;
        }
        durable.store(received.load());

        const bool accepted = outcome.http_code >= 200 && outcome.http_code < 300;
        if (ctx.range_unusable || outcome.http_code == 416 ||
            (hop.code == CURLE_OK && accepted && outcome.http_code != 206)) {
            outcome.range_unusable = true;
            outcome.error = "Origin did not honor the requested range";
            return outcome;
        }
        if (hop.code == CURLE_OK && outcome.http_code == 206 &&
            received.load() == last - start + 1) {
            outcome.success = true;
            return outcome;
        }

        const bool transient_4xx = outcome.http_code == 408 || outcome.http_code == 429 ||
                                   (options.retry_forbidden && outcome.http_code == 403);
        if (!hop.redirect_error.empty()) {
            outcome.error = hop.redirect_error;
            outcome.permanent = true;
        } else if (outcome.http_code >= 400) {
            outcome.error = "HTTP error " + std::to_string(outcome.http_code);
            outcome.permanent = outcome.http_code < 500 && !transient_4xx;
        } else if (hop.code != CURLE_OK) {
            outcome.error = curl_easy_strerror(hop.code);
            outcome.permanent =
                hop.code == CURLE_UNSUPPORTED_PROTOCOL || hop.code == CURLE_URL_MALFORMAT;
        } else {
            outcome.error = "Connection closed before the range was complete";
        }
        if (outcome.permanent) return outcome;
    }

    return outcome;
}

// A finished download that cannot be moved into place stays staged, so a later run
// publishes it instead of fetching it again.
bool publish_staged_file(const fs::path& staged, const fs::path& target, std::error_code& ec) {
    fs::rename(staged, target, ec);
    if (!ec) return true;
    fs::copy_file(staged, target, fs::copy_options::overwrite_existing, ec);
    if (ec) return false;
    std::error_code remove_ec;
    fs::remove(staged, remove_ec);
    return true;
}

// Returns 0 when the origin reports no usable Content-Length.
size_t probe_total_size(const std::string& url,
                        const std::map<std::string, std::string>& headers,
                        HttpSecurityPolicy policy) {
    std::unique_ptr<CURL, CurlCloser> curl(curl_easy_init());
    if (!curl || !apply_http_security_policy(curl.get(), policy, true)) return 0;

    curl_easy_setopt(curl.get(), CURLOPT_NOBODY, 1L);
    curl_easy_setopt(curl.get(), CURLOPT_TIMEOUT, 60L);
    curl_easy_setopt(curl.get(), CURLOPT_CONNECTTIMEOUT, 30L);
    curl_easy_setopt(curl.get(), CURLOPT_USERAGENT, "lemon.cpp/1.0");

    const HopResult hop = perform_following_hops(curl.get(), url, headers, nullptr, policy);
    long http_code = 0;
    curl_off_t length = -1;
    curl_easy_getinfo(curl.get(), CURLINFO_RESPONSE_CODE, &http_code);
    curl_easy_getinfo(curl.get(), CURLINFO_CONTENT_LENGTH_DOWNLOAD_T, &length);
    if (hop.code != CURLE_OK || http_code < 200 || http_code >= 300) return 0;
    return curl_off_to_size(length);
}

// Extends the file to its final size so parts can write at absolute offsets, keeping
// the `keep` bytes it already holds.
bool presize_partial(const fs::path& path, uint64_t keep, uint64_t total, std::string& error) {
    FILE* fp = open_binary(path, keep > 0 ? "r+b" : "wb");
    if (!fp) {
        error = "Failed to create output file: " + path_to_utf8(path);
        return false;
    }
    fclose(fp);

#ifdef _WIN32
    // Without this the extend zero-fills the whole file.
    HANDLE handle = CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (handle != INVALID_HANDLE_VALUE) {
        DWORD returned = 0;
        DeviceIoControl(handle, FSCTL_SET_SPARSE, nullptr, 0, nullptr, 0, &returned, nullptr);
        CloseHandle(handle);
    }
#endif
    std::error_code ec;
    fs::resize_file(path, total, ec);
    if (ec) {
        error = "Failed to preallocate " + path_to_utf8(path) + ": " + ec.message();
        return false;
    }
    return true;
}

}  // namespace

DownloadResult HttpClient::download_parallel(const std::string& url,
                                             const std::string& partial_path,
                                             size_t total_size,
                                             int parts,
                                             ProgressCallback callback,
                                             const std::map<std::string, std::string>& headers,
                                             const DownloadOptions& options,
                                             HttpSecurityPolicy policy,
                                             const CancelToken& cancel) {
    DownloadResult result;
    result.total_bytes = total_size;
    result.can_resume = options.resume_partial;
    const auto report_cancelled = [&result] {
        result.cancelled = true;
        result.error_message = "Download cancelled by user";
        return result;
    };
    if (g_download_cancelled.load() || cancel.cancelled()) return report_cancelled();

    const fs::path partial_fs = path_from_utf8(partial_path);
    const fs::path journal_fs = path_from_utf8(part_journal_path(partial_path));

    std::error_code ec;
    const bool had_journal = fs::exists(journal_fs, ec);
    const auto found_size = fs::file_size(partial_fs, ec);
    const uint64_t on_disk = (ec || !options.resume_partial) ? 0 : found_size;

    ConnectionTuner tuner((std::min)(parts, kMaxConcurrency), options.parallel_probe_bytes);
    PartJournal chunk;
    uint64_t cursor = 0;
    bool resuming = on_disk == total_size && read_part_journal(partial_path, chunk) &&
                    chunk.total == total_size && chunk.spans.size() <= static_cast<size_t>(parts);
    if (resuming) {
        cursor = chunk.begin();
        tuner.resume_with(static_cast<int>(chunk.spans.size()));
    } else {
        // Without a journal the partial is a single-stream prefix, which is as good as
        // any other run of finished bytes.
        cursor = (!had_journal && on_disk < total_size) ? on_disk : 0;
        // The journal has to exist before the file reaches its final size: it is all
        // that tells a pre-sized partial from a finished one.
        if (!write_part_journal(partial_path, plan_chunk(total_size, cursor, kChunkSize, 1))) {
            result.error_message = "Failed to write " + path_to_utf8(journal_fs);
            return result;
        }
        if (!presize_partial(partial_fs, cursor, total_size, result.error_message)) return result;
    }

    while (cursor < total_size) {
        if (!resuming) {
            chunk = plan_chunk(total_size, cursor, tuner.chunk_bytes(), tuner.connections());
        }
        resuming = false;

        const size_t count = chunk.spans.size();
        int opening = 0;
        for (size_t i = 0; i < count; ++i) {
            if (chunk.offsets[i] < chunk.spans[i].second - chunk.spans[i].first + 1) ++opening;
        }
        result.max_parts_used = (std::max)(result.max_parts_used, opening);

        std::vector<std::atomic<uint64_t>> received(count);
        std::vector<std::atomic<uint64_t>> durable(count);
        for (size_t i = 0; i < count; ++i) {
            received[i].store(chunk.offsets[i]);
            durable[i].store(chunk.offsets[i]);
        }
        const auto received_in_chunk = [&received] {
            uint64_t sum = 0;
            for (const auto& r : received) sum += r.load();
            return sum;
        };
        const auto save_journal = [&] {
            for (size_t i = 0; i < count; ++i) chunk.offsets[i] = durable[i].load();
            write_part_journal(partial_path, chunk);
        };
        save_journal();

        std::vector<PartOutcome> outcomes(count);
        std::atomic<bool> stop{false};
        std::mutex finished_mutex;
        std::condition_variable finished_cv;
        size_t finished = 0;
        const auto finish_part = [&](size_t i, PartOutcome outcome) {
            if (outcome.decisive()) stop.store(true);
            std::lock_guard<std::mutex> lock(finished_mutex);
            outcomes[i] = std::move(outcome);
            ++finished;
            finished_cv.notify_one();
        };

        const uint64_t already_received = received_in_chunk();
        const auto chunk_started = std::chrono::steady_clock::now();
        std::vector<std::thread> workers;
        // A callback or cancel predicate that throws must not leave a joinable
        // thread behind: destroying one calls std::terminate.
        struct JoinOnExit {
            std::atomic<bool>& stop;
            std::vector<std::thread>& workers;
            ~JoinOnExit() {
                stop.store(true);
                for (auto& worker : workers) {
                    if (worker.joinable()) worker.join();
                }
            }
        } join_on_exit{stop, workers};
        workers.reserve(count);
        for (size_t i = 0; i < count; ++i) {
            const auto [start, last] = chunk.spans[i];
            try {
                workers.emplace_back([&, i, start = start, last = last] {
                    finish_part(i, run_part(url, partial_path, total_size, start, last,
                                            received[i], durable[i], stop, headers, options,
                                            policy));
                });
            } catch (const std::system_error& e) {
                PartOutcome outcome;
                outcome.error = std::string("Failed to start a download thread: ") + e.what();
                finish_part(i, std::move(outcome));
            }
        }

        bool cancelled = false;
        auto last_journal = chunk_started;
        for (bool all_finished = false; !all_finished;) {
            {
                std::unique_lock<std::mutex> lock(finished_mutex);
                all_finished = finished_cv.wait_for(lock, std::chrono::milliseconds(100),
                                                    [&] { return finished == count; });
            }
            // Only this thread consults the caller, whose callbacks need not be
            // thread-safe.
            if (!cancelled &&
                (g_download_cancelled.load() || cancel.cancelled() ||
                 (callback &&
                  !callback(static_cast<size_t>(cursor + received_in_chunk()), total_size)))) {
                cancelled = true;
                stop.store(true);
            }
            const auto now = std::chrono::steady_clock::now();
            if (now - last_journal >= std::chrono::seconds(2)) {
                save_journal();
                last_journal = now;
            }
        }
        const double seconds = std::chrono::duration<double>(
            std::chrono::steady_clock::now() - chunk_started).count();
        for (auto& worker : workers) worker.join();
        workers.clear();
        save_journal();

        const uint64_t fresh = received_in_chunk() - already_received;
        result.bytes_downloaded += static_cast<size_t>(fresh);

        if (cancelled) return report_cancelled();

        // A part stopped on another's account has no error of its own to report.
        const PartOutcome* failure = nullptr;
        for (const auto& outcome : outcomes) {
            if (outcome.success) continue;
            if (!failure || failure->error.empty() || outcome.decisive()) failure = &outcome;
            if (failure->decisive()) break;
        }
        if (failure) {
            result.http_code = failure->http_code;
            result.curl_code = static_cast<int>(failure->curl_code);
            if (failure->curl_code != CURLE_OK) {
                result.curl_error = curl_easy_strerror(failure->curl_code);
            }
            result.ranges_unsupported = failure->range_unusable;
            result.disk_full = failure->disk_full;
            result.permanent = failure->permanent;
            result.error_message = "Download failed: " + failure->error;
            return result;
        }

        cursor = chunk.end();
        tuner.chunk_finished(seconds > 0.0 ? static_cast<double>(fresh) / seconds : 0.0);
    }

    fs::remove(journal_fs, ec);
    result.success = true;
    result.http_code = 206;
    return result;
}

DownloadResult HttpClient::download_file(const std::string& url,
                                         const std::string& output_path,
                                         ProgressCallback callback,
                                         const std::map<std::string, std::string>& headers,
                                         const DownloadOptions& options,
                                         HttpSecurityPolicy policy,
                                         const CancelToken& cancel) {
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
    const fs::path journal_path_fs = path_from_utf8(part_journal_path(partial_path));

    // A partial is only worth keeping when a later call may resume it; otherwise a
    // failed or cancelled multi-GB download would stay on disk.
    struct DiscardPartialOnExit {
        const std::string& path;
        bool active;
        ~DiscardPartialOnExit() {
            if (active) {
                std::error_code ec;
                remove_staged_download(path, ec);
            }
        }
    } discard_partial_on_exit{partial_path, !options.resume_partial};

    // If a verified final file exists next to a stale .partial file, trust the
    // verified final file and remove the stale partial.
    if (expected_hash.present() && fs::exists(output_path_fs) && fs::exists(partial_path_fs)) {
        auto hash_result = verify_file_hash(output_path_fs, expected_hash);
        if (hash_result.ok) {
            std::error_code remove_partial_ec;
            remove_staged_download(partial_path, remove_partial_ec);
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
            auto hash_result = verify_file_hash(output_path_fs, expected_hash);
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

    if (cancel.cancelled() || g_download_cancelled.load()) {
        final_result.cancelled = true;
        final_result.can_resume = true;
        final_result.error_message = "Download cancelled by user";
        return final_result;
    }

    if (options.parallel_parts > 1 && download_rate_limit_bytes_per_second_.load() == 0) {
        const size_t total = options.expected_total_bytes > 0
            ? options.expected_total_bytes
            : probe_total_size(url, headers, policy);
        const size_t parts = (std::min)({static_cast<size_t>(options.parallel_parts),
                                         static_cast<size_t>(kMaxConcurrency),
                                         total / (std::max)(options.parallel_min_bytes_per_part,
                                                            size_t{1})});
        std::error_code ec;
        const bool only_needs_publishing = !fs::exists(journal_path_fs, ec) &&
                                           fs::file_size(partial_path_fs, ec) == total && !ec;

        if (parts >= 2 && !only_needs_publishing) {
            DownloadResult parallel = download_parallel(url, partial_path, total,
                                                        static_cast<int>(parts), callback, headers,
                                                        options, policy, cancel);
            if (parallel.cancelled) {
                LOG(INFO, "Download") << " Cancelled by user" << std::endl;
                return parallel;
            }
            if (!parallel.success && !parallel.ranges_unsupported) {
                LOG(ERROR, "HttpClient") << "[Download] " << parallel.error_message << std::endl;
                if (parallel.permanent && partial_bytes_on_disk(output_path) == 0) {
                    remove_staged_download(partial_path, ec);
                }
                return parallel;
            }
            if (parallel.success && (!expected_hash.present() ||
                                     verify_file_hash(partial_path_fs, expected_hash).ok)) {
                if (!publish_staged_file(partial_path_fs, output_path_fs, ec)) {
                    parallel.success = false;
                    parallel.error_message =
                        "Download succeeded but failed to publish file: " + ec.message();
                }
                return parallel;
            }

            LOG(INFO, "Download") << " Parallel download unusable ("
                                  << (parallel.success ? "failed verification"
                                                       : parallel.error_message)
                                  << "); using single-stream download" << std::endl;
            remove_staged_download(partial_path, ec);
        }
    }

    // A journal marks a pre-sized partial, whose length says nothing about how much of
    // it arrived, so the single stream cannot append to it.
    if (fs::exists(journal_path_fs)) {
        std::error_code ec;
        if (!remove_staged_download(partial_path, ec)) {
            final_result.error_message =
                "Could not discard an unfinished parallel download: " + partial_path + " (" +
                ec.message() + ")";
            LOG(ERROR, "HttpClient") << "[Download] " << final_result.error_message << std::endl;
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
                auto hash_result = verify_file_hash(partial_path_fs, expected_hash);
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

            // Download complete - rename .partial to final path
            std::error_code ec;
            fs::rename(partial_path_fs, output_path_fs, ec);
            if (ec) {
                // Rename failed - try copy and delete
                fs::copy_file(partial_path_fs, output_path_fs, fs::copy_options::overwrite_existing, ec);
                if (!ec) {
                    fs::remove(partial_path_fs, ec);
                }
            }
            if (ec) {
                final_result.success = false;
                final_result.error_message = "Download succeeded but failed to rename file: " + ec.message();
            }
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
}

std::string part_journal_path(const std::string& partial_path) {
    return partial_path + ".parts";
}

bool remove_staged_download(const std::string& partial_path, std::error_code& ec) {
    ec.clear();
    fs::remove(path_from_utf8(partial_path), ec);
    if (ec) return false;
    fs::remove(path_from_utf8(part_journal_path(partial_path)), ec);
    return !ec;
}

size_t partial_bytes_on_disk(const std::string& output_path) {
    const std::string partial_path = output_path + ".partial";
    std::error_code ec;
    const auto size = fs::file_size(path_from_utf8(partial_path), ec);
    if (ec) return 0;
    if (!fs::exists(path_from_utf8(part_journal_path(partial_path)), ec)) {
        return static_cast<size_t>(size);
    }

    PartJournal journal;
    if (!read_part_journal(partial_path, journal) || journal.total != size) return 0;
    return static_cast<size_t>(journal.bytes_on_disk());
}

bool HttpClient::is_reachable(const std::string& url,
                              int timeout_seconds,
                              HttpSecurityPolicy policy,
                              bool accept_redirect) {
    CURL* curl = curl_easy_init();
    if (!curl) {
        return false;
    }

    std::string response_body;

    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, timeout_seconds);
    curl_easy_setopt(curl, CURLOPT_USERAGENT, "lemon.cpp/1.0");
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, write_callback);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &response_body);
    if (!apply_http_security_policy(curl, policy, false)) {
        curl_easy_cleanup(curl);
        return false;
    }

    CURLcode res = curl_easy_perform(curl);

    if (res != CURLE_OK) {
        curl_easy_cleanup(curl);
        return false;
    }

    // Check HTTP status code
    long response_code;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &response_code);
    curl_easy_cleanup(curl);

    if (accept_redirect && response_code >= 300 && response_code < 400) {
        return true;
    }
    return response_code == 200;
}

} // namespace utils
} // namespace lemon
