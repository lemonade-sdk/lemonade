// Pressure tests for HttpClient's parallel ranged download path.
//
// Every case compares the produced file byte-for-byte against the served body:
// length-correct but content-wrong is the failure mode a size assertion waves
// through.
//
// Checks use an explicit pass/fail counter (not assert()) so the test stays
// effective under the Release CI build, where -DNDEBUG no-ops assert().

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cctype>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <random>
#include <set>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
using sock_t = SOCKET;
#define CLOSESOCK closesocket
static const sock_t kInvalidSock = INVALID_SOCKET;
// Winsock needs process-wide init before any socket call; this test no longer
// includes httplib, which is what used to do it.
struct WsaInit {
    WsaInit() { WSADATA d; WSAStartup(MAKEWORD(2, 2), &d); }
    ~WsaInit() { WSACleanup(); }
};
static WsaInit g_wsa_init;
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
using sock_t = int;
#define CLOSESOCK close
static const sock_t kInvalidSock = -1;
#endif

#include <lemon/models/artifact_transfer.h>
#include <lemon/utils/http_client.h>

namespace fs = std::filesystem;
using lemon::utils::CancelToken;
using lemon::utils::DownloadOptions;
using lemon::utils::DownloadResult;
using lemon::utils::HttpClient;
using lemon::utils::HttpSecurityPolicy;

struct TestResult {
    int passed = 0;
    int failed = 0;

    void check(bool cond, const std::string& name) {
        if (cond) {
            printf("[PASS] %s\n", name.c_str());
            ++passed;
        } else {
            printf("[FAIL] %s\n", name.c_str());
            ++failed;
        }
    }
};

namespace {

// Deterministic high-entropy body. A repeating or all-zero pattern would let a
// part that wrote at the wrong offset still compare equal.
std::string make_body(size_t size, uint32_t seed) {
    std::mt19937 rng(seed);
    std::string out(size, '\0');
    for (size_t i = 0; i < size; ++i) {
        out[i] = static_cast<char>(rng() & 0xFF);
    }
    return out;
}

std::string read_file(const fs::path& p) {
    std::ifstream in(p, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

bool file_matches_body(const fs::path& path, const std::string& body) {
    std::ifstream in(path, std::ios::binary);
    if (!in || fs::file_size(path) != body.size()) return false;
    std::vector<char> buffer(1024 * 1024);
    for (size_t offset = 0; offset < body.size(); offset += buffer.size()) {
        const size_t count = (std::min)(buffer.size(), body.size() - offset);
        in.read(buffer.data(), static_cast<std::streamsize>(count));
        if (in.gcount() != static_cast<std::streamsize>(count) ||
            std::memcmp(buffer.data(), body.data() + offset, count) != 0) return false;
    }
    return true;
}

struct Faults {
    std::atomic<bool> ignore_ranges{false};
    std::atomic<int> fail_every_n{0};      // 503 on every Nth ranged request
    std::atomic<int> truncate_every_n{0};  // drop the connection mid-body
    std::atomic<bool> lie_content_range{false};  // 206 labelled with the wrong offset
    std::atomic<bool> hide_total{false};         // 206 labelled `bytes a-b/*`
    std::atomic<int> overlong_every_n{0};  // send more bytes than promised
    std::atomic<int> error_body_bytes{0};  // body carried by every error response
    std::atomic<int> refuse_with{0};       // answer everything with this status
    std::atomic<long long> link_bytes_per_second{0};        // shared by every connection
    std::atomic<long long> connection_bytes_per_second{0};  // granted to each connection
    std::atomic<int> authorized_requests{0};
    std::string redirect_to;               // answer everything with a 302 to this URL
    std::atomic<int> requests{0};
    std::atomic<int> range_requests{0};
    std::atomic<long long> bytes_served{0};
    std::atomic<int> responding{0};

    // A client can return before the handler that served it counts its bytes.
    void settle() const {
        for (int i = 0; i < 200 && responding.load() > 0; ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
    }
};

// A deliberately hand-rolled origin. httplib cannot stand in here: it owns
// Range parsing and re-slices whatever a handler returns, so it can neither be
// made to emit the hostile responses these tests need (a 200 carrying the whole
// body in reply to a ranged request, a body shorter than its own
// Content-Length) nor be prevented from double-applying the range.
//
// Every response sets Connection: close, so each request is its own socket and
// a mid-body close is an unambiguous transport failure.
class RangeServer {
public:
    RangeServer(const std::string& body, Faults& faults) : body_(body), faults_(faults) {
        listen_fd_ = ::socket(AF_INET, SOCK_STREAM, 0);
        int yes = 1;
        ::setsockopt(listen_fd_, SOL_SOCKET, SO_REUSEADDR,
                     reinterpret_cast<const char*>(&yes), sizeof(yes));

        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port = 0;  // ephemeral: never collides with a running lemond
        ::bind(listen_fd_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr));
        ::listen(listen_fd_, 128);

        sockaddr_in bound{};
        socklen_t len = sizeof(bound);
        ::getsockname(listen_fd_, reinterpret_cast<sockaddr*>(&bound), &len);
        port_ = ntohs(bound.sin_port);

        accept_thread_ = std::thread([this]() { accept_loop(); });
    }

    ~RangeServer() {
        running_ = false;
        // Unblock accept() by connecting to ourselves; portable and avoids
        // depending on socket shutdown semantics that differ across platforms.
        sock_t waker = ::socket(AF_INET, SOCK_STREAM, 0);
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port = htons(static_cast<uint16_t>(port_));
        ::connect(waker, reinterpret_cast<sockaddr*>(&addr), sizeof(addr));
        CLOSESOCK(waker);

        if (accept_thread_.joinable()) accept_thread_.join();
        CLOSESOCK(listen_fd_);

        std::lock_guard<std::mutex> lock(workers_mutex_);
        for (auto& w : workers_) {
            if (w.joinable()) w.join();
        }
    }

    std::string url() const { return "http://127.0.0.1:" + std::to_string(port_) + "/file"; }

private:
    void accept_loop() {
        while (running_) {
            sock_t fd = ::accept(listen_fd_, nullptr, nullptr);
            if (fd == kInvalidSock) continue;
#ifdef __APPLE__
            int no_sigpipe = 1;
            ::setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &no_sigpipe, sizeof(no_sigpipe));
#endif
            if (!running_) {
                CLOSESOCK(fd);
                break;
            }
            std::lock_guard<std::mutex> lock(workers_mutex_);
            ++faults_.responding;
            workers_.emplace_back([this, fd]() {
                serve(fd);
                CLOSESOCK(fd);
                --faults_.responding;
            });
        }
    }

    static void send_all(sock_t fd, const char* data, size_t len) {
        size_t sent = 0;
        while (sent < len) {
#ifdef __linux__
            const auto n = ::send(fd, data + sent, static_cast<int>(len - sent), MSG_NOSIGNAL);
#else
            const auto n = ::send(fd, data + sent, static_cast<int>(len - sent), 0);
#endif
            if (n <= 0) return;
            sent += static_cast<size_t>(n);
        }
    }

    void serve(sock_t fd) {
        std::string request;
        char buf[4096];
        while (request.find("\r\n\r\n") == std::string::npos) {
            const auto n = ::recv(fd, buf, static_cast<int>(sizeof(buf)), 0);
            if (n <= 0) return;
            request.append(buf, static_cast<size_t>(n));
            if (request.size() > 64 * 1024) return;
        }

        const int n = ++faults_.requests;
        if (request.find("Authorization:") != std::string::npos) ++faults_.authorized_requests;

        if (!faults_.redirect_to.empty()) {
            send_error(fd, "302 Found\r\nLocation: " + faults_.redirect_to);
            return;
        }
        if (faults_.refuse_with.load() > 0) {
            send_error(fd, std::to_string(faults_.refuse_with.load()) + " Refused");
            return;
        }

        size_t start = 0, end = 0;
        const bool has_range = parse_range_header(request, &start, &end);

        if (!has_range || faults_.ignore_ranges.load()) {
            // An origin that does not honour Range answers with the whole body.
            // Writing that at a part's offset is the corruption this guards.
            std::string head = "HTTP/1.1 200 OK\r\nContent-Length: " +
                               std::to_string(body_.size()) +
                               "\r\nConnection: close\r\n\r\n";
            send_all(fd, head.data(), head.size());
            send_all(fd, body_.data(), body_.size());
            faults_.bytes_served += static_cast<long long>(body_.size());
            return;
        }

        if (start > end || end >= body_.size()) {
            std::string head = "HTTP/1.1 416 Range Not Satisfiable\r\nContent-Length: 0\r\n"
                               "Connection: close\r\n\r\n";
            send_all(fd, head.data(), head.size());
            return;
        }
        ++faults_.range_requests;

        const int fail_n = faults_.fail_every_n.load();
        if (fail_n > 0 && (n % fail_n) == 0) {
            send_error(fd, "503 Service Unavailable");
            return;
        }

        const size_t len = end - start + 1;
        const int over_n = faults_.overlong_every_n.load();
        // The surplus is declared, so the client's transport delivers it and only the
        // part's own byte budget can refuse it.
        const size_t over = (over_n > 0 && (n % over_n) == 0)
                                ? (std::min)(body_.size() - start, len + 4096)
                                : len;
        const size_t labelled_start = faults_.lie_content_range.load() ? start + 7 : start;
        std::string head = "HTTP/1.1 206 Partial Content\r\nContent-Length: " +
                           std::to_string(over) + "\r\nContent-Range: bytes " +
                           std::to_string(labelled_start) + "-" + std::to_string(end) + "/" +
                           (faults_.hide_total.load() ? std::string("*")
                                                      : std::to_string(body_.size())) +
                           "\r\nConnection: close\r\n\r\n";
        send_all(fd, head.data(), head.size());

        if (over > len) {
            // More bytes than the range asked for, and not the neighbour's: accepting
            // them would overwrite the start of the next part with garbage.
            send_all(fd, body_.data() + start, len);
            const std::string surplus(over - len, 'X');
            send_all(fd, surplus.data(), surplus.size());
            faults_.bytes_served += static_cast<long long>(over);
            return;
        }

        const int trunc_n = faults_.truncate_every_n.load();
        // Promise len bytes, deliver half, then close: a real mid-body drop
        // rather than an honest short Content-Length.
        const size_t to_send = (trunc_n > 0 && (n % trunc_n) == 0) ? len / 2 : len;
        send_paced(fd, body_.data() + start, to_send);
        faults_.bytes_served += static_cast<long long>(to_send);
    }

    void send_error(sock_t fd, const std::string& status) {
        const std::string body(static_cast<size_t>(faults_.error_body_bytes.load()), 'e');
        const std::string response = "HTTP/1.1 " + status + "\r\nContent-Length: " +
                                     std::to_string(body.size()) +
                                     "\r\nConnection: close\r\n\r\n" + body;
        send_all(fd, response.data(), response.size());
    }

    void send_paced(sock_t fd, const char* data, size_t len) {
        const long long shared = faults_.link_bytes_per_second.load();
        const long long own = faults_.connection_bytes_per_second.load();
        if (shared == 0 && own == 0) {
            send_all(fd, data, len);
            return;
        }
        constexpr size_t kSlice = 16 * 1024;
        auto own_due = std::chrono::steady_clock::now();
        for (size_t sent = 0; sent < len; sent += kSlice) {
            const size_t slice = (std::min)(kSlice, len - sent);
            const auto cost = std::chrono::nanoseconds(
                static_cast<long long>(slice) * 1000000000LL / (shared > 0 ? shared : own));
            std::chrono::steady_clock::time_point due;
            if (shared > 0) {
                std::lock_guard<std::mutex> lock(link_mutex_);
                // Restarts only after an idle spell. Restarting on every late wake-up would
                // charge a lone connection for sleep overshoot that several can hide.
                const auto now = std::chrono::steady_clock::now();
                if (now - link_due_ > std::chrono::milliseconds(100)) link_due_ = now;
                due = link_due_ += cost;
            } else {
                due = own_due += cost;
            }
            std::this_thread::sleep_until(due);
            send_all(fd, data + sent, slice);
        }
    }

    static bool parse_range_header(const std::string& request, size_t* start, size_t* end) {
        // Header names are case-insensitive; curl sends "Range".
        std::string lowered;
        lowered.reserve(request.size());
        for (char c : request) lowered.push_back(static_cast<char>(::tolower(c)));

        const auto pos = lowered.find("\r\nrange:");
        if (pos == std::string::npos) return false;
        const auto eol = lowered.find("\r\n", pos + 2);
        std::string value = lowered.substr(pos + 8, eol - (pos + 8));

        const auto eq = value.find("bytes=");
        if (eq == std::string::npos) return false;
        value = value.substr(eq + 6);
        const auto dash = value.find('-');
        if (dash == std::string::npos) return false;
        try {
            *start = static_cast<size_t>(std::stoull(value.substr(0, dash)));
            const std::string tail = value.substr(dash + 1);
            if (tail.empty()) return false;
            *end = static_cast<size_t>(std::stoull(tail));
        } catch (...) {
            return false;
        }
        return true;
    }

    const std::string& body_;
    Faults& faults_;
    sock_t listen_fd_ = kInvalidSock;
    int port_ = 0;
    std::atomic<bool> running_{true};
    std::thread accept_thread_;
    std::mutex workers_mutex_;
    std::vector<std::thread> workers_;
    std::mutex link_mutex_;
    std::chrono::steady_clock::time_point link_due_{};
};

DownloadOptions test_options(int parts, size_t total) {
    DownloadOptions o;
    o.parallel_parts = parts;
    o.parallel_min_bytes_per_part = 1024;
    o.parallel_probe_bytes = 0;
    o.expected_total_bytes = total;
    o.max_retries = 10;
    o.initial_retry_delay_ms = 20;
    o.max_retry_delay_ms = 200;
    o.no_progress_timeout = 20;
    o.connect_timeout = 10;
    return o;
}

struct Scratch {
    fs::path dir;
    explicit Scratch(const std::string& name) {
        static std::atomic<int> counter{0};
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        dir = fs::temp_directory_path() /
              ("lemon_par_test_" + name + "_" + std::to_string(stamp) + "_" +
               std::to_string(counter.fetch_add(1)));
        fs::remove_all(dir);
        fs::create_directories(dir);
    }
    ~Scratch() {
        std::error_code ec;
        fs::remove_all(dir, ec);
    }
    fs::path out() const { return dir / "model.bin"; }
};

}  // namespace

int main() {
    TestResult r;
    printf("=== HttpClient parallel download pressure tests ===\n\n");

    // ---- 1. Correctness across part counts and awkward sizes ----------------
    {
        // Prime and power-of-two sizes, including sizes that do not divide by
        // the part count, so a lost remainder or an off-by-one in the tiling
        // shows up as a content mismatch.
        const std::vector<size_t> sizes = {1024 * 1024, 1048573, 999983, 3 * 1024 * 1024 + 1};
        const std::vector<int> part_counts = {2, 3, 7, 8, 16};
        bool all_ok = true;
        for (size_t size : sizes) {
            const std::string body = make_body(size, static_cast<uint32_t>(size));
            Faults faults;
            RangeServer server(body, faults);
            for (int parts : part_counts) {
                Scratch s("basic");
                auto opts = test_options(parts, size);
                auto res = HttpClient::download_file(server.url(), s.out().string(), nullptr, {},
                                                     opts, HttpSecurityPolicy::AllowInsecureHttp);
                const std::string got = read_file(s.out());
                if (!res.success || got != body) {
                    printf("       size=%zu parts=%d success=%d bytes=%zu/%zu match=%d\n",
                           size, parts, (int)res.success, got.size(), body.size(),
                           (int)(got == body));
                    all_ok = false;
                }
                if (res.max_parts_used < 2) {
                    printf("       size=%zu parts=%d did not engage parallel path\n", size, parts);
                    all_ok = false;
                }
            }
        }
        r.check(all_ok, "byte-exact across 4 sizes x 5 part counts (20 combinations)");
    }

    // ---- 2. Origin that ignores Range must fall back, not corrupt -----------
    {
        const size_t size = 1024 * 1024;
        const std::string body = make_body(size, 7);
        Faults faults;
        RangeServer server(body, faults);
        faults.ignore_ranges = true;

        Scratch s("norange");
        auto opts = test_options(8, size);
        auto res = HttpClient::download_file(server.url(), s.out().string(), nullptr, {}, opts,
                                             HttpSecurityPolicy::AllowInsecureHttp);
        const std::string got = read_file(s.out());
        r.check(res.success && got == body,
                "origin ignoring Range falls back to single-stream with correct bytes");
        r.check(!fs::exists(s.out().string() + ".partial.parts"),
                "no part journal left behind after fallback");
    }

    // ---- 3. Transient 503s on a fraction of ranged requests -----------------
    {
        const size_t size = 2 * 1024 * 1024;
        const std::string body = make_body(size, 11);
        Faults faults;
        RangeServer server(body, faults);
        faults.fail_every_n = 3;  // every third request is rejected

        Scratch s("flaky");
        auto opts = test_options(8, size);
        auto res = HttpClient::download_file(server.url(), s.out().string(), nullptr, {}, opts,
                                             HttpSecurityPolicy::AllowInsecureHttp);
        const std::string got = read_file(s.out());
        r.check(res.success && got == body, "recovers from 503 on every 3rd ranged request");
    }

    // ---- 4. Mid-body connection drops --------------------------------------
    {
        const size_t size = 2 * 1024 * 1024;
        const std::string body = make_body(size, 13);
        Faults faults;
        RangeServer server(body, faults);
        faults.truncate_every_n = 2;  // half the responses die mid-body

        Scratch s("truncate");
        auto opts = test_options(8, size);
        auto res = HttpClient::download_file(server.url(), s.out().string(), nullptr, {}, opts,
                                             HttpSecurityPolicy::AllowInsecureHttp);
        const std::string got = read_file(s.out());
        r.check(res.success && got == body,
                "recovers from mid-body connection drops and resumes inside the part");
    }

    // ---- 5. Cancellation, journal, and resume across runs -------------------
    {
        const size_t size = 4 * 1024 * 1024;
        const std::string body = make_body(size, 17);
        Faults faults;
        RangeServer server(body, faults);

        Scratch s("resume");
        auto opts = test_options(8, size);

        // Cancel once a quarter of the file has arrived.
        std::atomic<bool> cancelled_once{false};
        auto cancelling = [&](size_t done, size_t total) -> bool {
            (void)total;
            if (done > size / 4) {
                cancelled_once = true;
                return false;
            }
            return true;
        };
        auto first = HttpClient::download_file(server.url(), s.out().string(), cancelling, {}, opts,
                                               HttpSecurityPolicy::AllowInsecureHttp);
        r.check(first.cancelled && cancelled_once, "callback returning false cancels the transfer");
        r.check(fs::exists(s.out().string() + ".partial.parts"),
                "cancelled transfer leaves a part journal for resume");
        r.check(!fs::exists(s.out()), "cancelled transfer does not publish the final file");

        faults.settle();
        const long long served_after_cancel = faults.bytes_served.load();

        auto second = HttpClient::download_file(server.url(), s.out().string(), nullptr, {}, opts,
                                                HttpSecurityPolicy::AllowInsecureHttp);
        const std::string got = read_file(s.out());
        r.check(second.success && got == body, "resumed transfer produces byte-exact file");
        r.check(!fs::exists(s.out().string() + ".partial.parts"),
                "journal removed once the transfer completes");

        faults.settle();
        const long long served_in_resume = faults.bytes_served.load() - served_after_cancel;
        r.check(served_in_resume < static_cast<long long>(size),
                "resume re-fetches less than the whole file");
    }

    // ---- 6. A stale journal that does not describe this file is rejected ----
    {
        const size_t size = 1024 * 1024;
        const std::string body = make_body(size, 19);
        Faults faults;
        RangeServer server(body, faults);

        Scratch s("staleJournal");
        const std::string partial = s.out().string() + ".partial";
        // A journal claiming a different size/part layout, next to a partial of
        // the wrong length: resuming from it would splice unrelated bytes.
        { std::ofstream(partial, std::ios::binary) << std::string(4096, 'x'); }
        { std::ofstream(partial + ".parts", std::ios::binary) << "LEMPART3garbagegarbage"; }

        auto opts = test_options(8, size);
        auto res = HttpClient::download_file(server.url(), s.out().string(), nullptr, {}, opts,
                                             HttpSecurityPolicy::AllowInsecureHttp);
        r.check(res.success && read_file(s.out()) == body,
                "stale/corrupt journal is discarded and the file restarts cleanly");
    }

    // ---- 7. A parallel partial must never be resumed by the single-stream path
    {
        const size_t size = 1024 * 1024;
        const std::string body = make_body(size, 23);
        Faults faults;
        RangeServer server(body, faults);

        Scratch s("crossPath");
        const std::string partial = s.out().string() + ".partial";
        // Pre-sized partial plus journal, exactly what an interrupted parallel
        // run leaves. The single-stream path would read its size as "already
        // downloaded" and append past real data.
        { std::ofstream(partial, std::ios::binary) << std::string(size, '\0'); }
        { std::ofstream(partial + ".parts", std::ios::binary) << "LEMPART1xxxxxxxx"; }

        DownloadOptions opts;  // parallel_parts defaults to 1 -> single-stream
        opts.max_retries = 3;
        auto res = HttpClient::download_file(server.url(), s.out().string(), nullptr, {}, opts,
                                             HttpSecurityPolicy::AllowInsecureHttp);
        r.check(res.success && read_file(s.out()) == body,
                "single-stream path discards a pre-sized parallel partial instead of resuming it");
    }

    // ---- 8. Progress callback: single-threaded, monotonic, terminates at total
    {
        const size_t size = 2 * 1024 * 1024;
        const std::string body = make_body(size, 29);
        Faults faults;
        RangeServer server(body, faults);

        Scratch s("progress");
        std::mutex m;
        std::set<std::thread::id> caller_threads;
        std::vector<size_t> samples;
        auto cb = [&](size_t done, size_t total) -> bool {
            std::lock_guard<std::mutex> lock(m);
            caller_threads.insert(std::this_thread::get_id());
            samples.push_back(done);
            (void)total;
            return true;
        };

        auto opts = test_options(8, size);
        auto res = HttpClient::download_file(server.url(), s.out().string(), cb, {}, opts,
                                             HttpSecurityPolicy::AllowInsecureHttp);

        bool monotonic = true;
        for (size_t i = 1; i < samples.size(); ++i) {
            if (samples[i] < samples[i - 1]) monotonic = false;
        }
        r.check(res.success, "progress run succeeded");
        r.check(caller_threads.size() == 1,
                "progress callback is invoked from exactly one thread");
        r.check(monotonic, "aggregated progress never goes backwards");
        r.check(!samples.empty() && samples.back() == size,
                "final progress callback reports the full size");
    }

    // ---- 9. Hash verification is enforced on the parallel result -----------
    {
        const size_t size = 1024 * 1024;
        const std::string body = make_body(size, 31);
        Faults faults;
        RangeServer server(body, faults);

        Scratch s("badhash");
        auto opts = test_options(8, size);
        opts.expected_hash_algorithm = "sha256";
        opts.expected_hash = std::string(64, 'a');  // deliberately wrong
        opts.max_retries = 1;
        auto res = HttpClient::download_file(server.url(), s.out().string(), nullptr, {}, opts,
                                             HttpSecurityPolicy::AllowInsecureHttp);
        r.check(!res.success, "wrong expected hash fails the download");
        r.check(!fs::exists(s.out()), "failed verification does not publish the final file");
    }

    // ---- 10. A configured rate limit keeps the transfer single-stream -------
    {
        const size_t size = 1024 * 1024;
        const std::string body = make_body(size, 37);
        Faults faults;
        RangeServer server(body, faults);

        HttpClient::set_download_rate_limit(4 * 1024 * 1024);
        Scratch s("ratelimit");
        auto opts = test_options(8, size);
        auto res = HttpClient::download_file(server.url(), s.out().string(), nullptr, {}, opts,
                                             HttpSecurityPolicy::AllowInsecureHttp);
        HttpClient::set_download_rate_limit(0);

        r.check(res.success && read_file(s.out()) == body,
                "rate-limited download still succeeds");
        r.check(res.max_parts_used == 1,
                "rate limit forces single-stream so the cap is not multiplied per connection");
    }

    // ---- 11. Randomized fuzz over size, part count and fault mix -----------
    {
        std::mt19937 rng(20260915);
        bool all_ok = true;
        int iterations = 0;
        for (int i = 0; i < 24; ++i) {
            const size_t size = 200000 + (rng() % 1500000);
            const int parts = 2 + static_cast<int>(rng() % 15);
            const std::string body = make_body(size, static_cast<uint32_t>(rng()));

            Faults faults;
            RangeServer server(body, faults);
            if (rng() % 2) faults.fail_every_n = 2 + static_cast<int>(rng() % 5);
            if (rng() % 2) faults.truncate_every_n = 2 + static_cast<int>(rng() % 5);

            Scratch s("fuzz");
            auto opts = test_options(parts, size);
            auto res = HttpClient::download_file(server.url(), s.out().string(), nullptr, {}, opts,
                                                 HttpSecurityPolicy::AllowInsecureHttp);
            const std::string got = read_file(s.out());
            ++iterations;
            if (!res.success || got != body) {
                printf("       fuzz iter=%d size=%zu parts=%d fail_n=%d trunc_n=%d success=%d match=%d\n",
                       i, size, parts, faults.fail_every_n.load(), faults.truncate_every_n.load(),
                       (int)res.success, (int)(got == body));
                all_ok = false;
            }
        }
        r.check(all_ok, "randomized fuzz: " + std::to_string(iterations) +
                            " transfers with mixed faults are byte-exact");
    }


    // ---- 12. An origin that mislabels Content-Range must not corrupt --------
    {
        const size_t size = 1024 * 1024;
        const std::string body = make_body(size, 41);
        Faults faults;
        RangeServer server(body, faults);
        faults.lie_content_range = true;

        Scratch s("liarRange");
        auto opts = test_options(8, size);
        opts.max_retries = 2;
        auto res = HttpClient::download_file(server.url(), s.out().string(), nullptr, {}, opts,
                                             HttpSecurityPolicy::AllowInsecureHttp);
        r.check(res.success && read_file(s.out()) == body,
                "Content-Range disagreeing with the request degrades to single-stream, bytes intact");
        r.check(!fs::exists(s.out().string() + ".partial.parts"),
                "mislabelled range leaves no parallel artifacts behind");
    }

    // ---- 13. An over-long 206 body must not spill into the next part --------
    {
        const size_t size = 2 * 1024 * 1024;
        const std::string body = make_body(size, 43);
        Faults faults;
        RangeServer server(body, faults);
        faults.overlong_every_n = 3;

        Scratch s("overlong");
        auto opts = test_options(8, size);
        auto res = HttpClient::download_file(server.url(), s.out().string(), nullptr, {}, opts,
                                             HttpSecurityPolicy::AllowInsecureHttp);
        const std::string got = read_file(s.out());
        r.check(!res.success || got == body,
                "surplus bytes beyond the requested range never corrupt the file");
    }

    // ---- 14. Repeated interrupt/resume cycles ------------------------------
    {
        const size_t size = 4 * 1024 * 1024;
        const std::string body = make_body(size, 47);
        Faults faults;
        RangeServer server(body, faults);

        Scratch s("churn");
        auto opts = test_options(8, size);

        int cancels = 0;
        for (int round = 1; round <= 6; ++round) {
            const size_t stop_at = (size * static_cast<size_t>(round)) / 8;
            auto cb = [&](size_t done, size_t total) -> bool {
                (void)total;
                return done <= stop_at;
            };
            auto res = HttpClient::download_file(server.url(), s.out().string(), cb, {}, opts,
                                                 HttpSecurityPolicy::AllowInsecureHttp);
            if (res.cancelled) ++cancels;
        }
        // Final pass with no interruption.
        auto done = HttpClient::download_file(server.url(), s.out().string(), nullptr, {}, opts,
                                              HttpSecurityPolicy::AllowInsecureHttp);
        r.check(cancels > 0, "interrupt/resume churn actually interrupted (" +
                                 std::to_string(cancels) + " cancels)");
        r.check(done.success && read_file(s.out()) == body,
                "file is byte-exact after repeated interrupt/resume cycles");
    }

    // ---- 15. Several files downloading concurrently -------------------------
    {
        constexpr int kFiles = 4;
        const size_t size = 1024 * 1024;
        std::vector<std::string> bodies;
        std::vector<std::unique_ptr<Faults>> faults;
        std::vector<std::unique_ptr<RangeServer>> servers;
        for (int i = 0; i < kFiles; ++i) {
            bodies.push_back(make_body(size, static_cast<uint32_t>(100 + i)));
        }
        for (int i = 0; i < kFiles; ++i) {
            faults.push_back(std::make_unique<Faults>());
            faults[i]->fail_every_n = 4;
            servers.push_back(std::make_unique<RangeServer>(bodies[i], *faults[i]));
        }

        Scratch s("concurrent");
        std::vector<std::thread> threads;
        std::atomic<int> ok{0};
        for (int i = 0; i < kFiles; ++i) {
            threads.emplace_back([&, i]() {
                const auto out = (s.dir / ("f" + std::to_string(i) + ".bin")).string();
                auto opts = test_options(8, size);
                auto res = HttpClient::download_file(servers[i]->url(), out, nullptr, {}, opts,
                                                     HttpSecurityPolicy::AllowInsecureHttp);
                if (res.success && read_file(out) == bodies[i]) ok.fetch_add(1);
            });
        }
        for (auto& t : threads) t.join();
        r.check(ok.load() == kFiles,
                "4 files x 8 parts downloading concurrently are all byte-exact");
    }

    // ---- 16. Sizes too small to split must degrade, not fail ---------------
    {
        bool all_ok = true;
        for (size_t size : {size_t{1}, size_t{2}, size_t{1023}, size_t{1024}, size_t{2048}}) {
            const std::string body = make_body(size, static_cast<uint32_t>(size + 500));
            Faults faults;
            RangeServer server(body, faults);
            Scratch s("tiny");
            auto opts = test_options(8, size);
            auto res = HttpClient::download_file(server.url(), s.out().string(), nullptr, {}, opts,
                                                 HttpSecurityPolicy::AllowInsecureHttp);
            if (!res.success || read_file(s.out()) != body) {
                printf("       tiny size=%zu success=%d\n", size, (int)res.success);
                all_ok = false;
            }
        }
        r.check(all_ok, "sizes below the per-part floor fall back and still transfer exactly");
    }

    // ---- 17. Resume across a chunk boundary, through the path production takes
    {
        const size_t size = 260ull * 1024 * 1024;
        const size_t boundary = 256ull * 1024 * 1024;
        const std::string body = make_body(size, 53);
        Faults faults;
        RangeServer server(body, faults);
        Scratch s("chunkResume");
        auto opts = test_options(8, size);
        opts.parallel_min_bytes_per_part = 32ull * 1024 * 1024;

        auto first = HttpClient::download_file(
            server.url(), s.out().string(),
            [boundary](size_t done, size_t) { return done < boundary; }, {}, opts,
            HttpSecurityPolicy::AllowInsecureHttp);
        r.check(first.cancelled && fs::exists(s.out().string() + ".partial.parts"),
                "cancel at the chunk boundary preserves a resumable journal");
        r.check(lemon::utils::partial_bytes_on_disk(s.out().string()) == boundary,
                "a pre-sized partial counts the bytes that arrived, not its length");

        lemon::models::DownloadPlan plan;
        plan.download_path = s.dir.string();
        lemon::models::DownloadFile file;
        file.name = s.out().filename().string();
        file.url = server.url();
        file.size = size;
        plan.files.push_back(file);
        const auto space = lemon::models::plan_filesystem_requirements(plan);
        r.check(space.size() == 1 && space[0].bytes_needed == size - boundary,
                "the disk check still reserves what the resumed download will write");

        faults.settle();
        const long long served_before_resume = faults.bytes_served.load();
        const int ranges_before_resume = faults.range_requests.load();
        std::vector<std::unique_ptr<lemon::models::FileTransfer>> transfers;
        transfers.push_back(std::make_unique<lemon::models::HttpFileTransfer>(
            HttpSecurityPolicy::AllowInsecureHttp));
        std::set<size_t> credited;
        bool resumed = true;
        try {
            lemon::models::ArtifactTransfer(std::move(transfers))
                .execute(plan, {},
                         [&](const lemon::DownloadProgress& update) {
                             if (update.bytes_downloaded > 0)
                                 credited.insert(update.bytes_previously_downloaded);
                             return true;
                         },
                         CancelToken());
        } catch (const std::exception& e) {
            printf("       %s\n", e.what());
            resumed = false;
        }
        r.check(resumed && file_matches_body(s.out(), body),
                "260 MiB transfer resumes across chunks with byte-exact output");
        r.check(credited == std::set<size_t>{boundary},
                "resumed progress credits only the bytes that had arrived");
        r.check(faults.range_requests.load() - ranges_before_resume == 5,
                "resumed transfer adapts concurrency for the next chunk");
        faults.settle();
        r.check(faults.bytes_served.load() - served_before_resume <
                    static_cast<long long>(size - boundary + 1024 * 1024),
                "resume does not fetch the completed chunk again");
    }

    // ---- 18. An error page is neither file content nor a verdict on Range ----
    {
        const size_t size = 2 * 1024 * 1024;
        const std::string body = make_body(size, 59);
        Faults faults;
        RangeServer server(body, faults);
        faults.fail_every_n = 3;
        faults.error_body_bytes = 512;

        Scratch s("errorBody");
        auto res = HttpClient::download_file(server.url(), s.out().string(), nullptr, {},
                                             test_options(8, size),
                                             HttpSecurityPolicy::AllowInsecureHttp);
        r.check(res.success && read_file(s.out()) == body, "recovers from a 503 that has a body");
        r.check(res.max_parts_used > 1, "a 503 body does not abandon the parallel transfer");
    }

    // ---- 19. A permanent refusal fails at once and leaves nothing behind -----
    {
        const size_t size = 2 * 1024 * 1024;
        const std::string body = make_body(size, 61);
        Faults faults;
        RangeServer server(body, faults);
        faults.refuse_with = 404;
        faults.error_body_bytes = 512;

        Scratch s("refused");
        auto res = HttpClient::download_file(server.url(), s.out().string(), nullptr, {},
                                             test_options(8, size),
                                             HttpSecurityPolicy::AllowInsecureHttp);
        r.check(!res.success && res.http_code == 404 &&
                    res.error_message.find("404") != std::string::npos,
                "a 404 is reported as such");
        r.check(faults.requests.load() <= 4, "a 404 is not retried");
        r.check(fs::is_empty(s.dir), "a refused download leaves no pre-sized file behind");
    }

    // ---- 20. Credentials stay with the origin that issued them ---------------
    {
        const size_t size = 1024 * 1024;
        const std::string body = make_body(size, 67);
        Faults cdn_faults;
        RangeServer cdn(body, cdn_faults);
        Faults hub_faults;
        hub_faults.redirect_to = cdn.url();
        hub_faults.error_body_bytes = 64;
        RangeServer hub(body, hub_faults);

        Scratch s("redirect");
        auto res = HttpClient::download_file(hub.url(), s.out().string(), nullptr,
                                             {{"Authorization", "Bearer secret"}},
                                             test_options(8, size),
                                             HttpSecurityPolicy::AllowInsecureHttp);
        r.check(res.success && res.max_parts_used > 1 && read_file(s.out()) == body,
                "a redirected parallel transfer is byte-exact");
        r.check(hub_faults.authorized_requests.load() == hub_faults.requests.load() &&
                    hub_faults.requests.load() > 1,
                "the issuing origin receives the credentials on every part");
        r.check(cdn_faults.authorized_requests.load() == 0,
                "no part hands the credentials to another origin");
    }

    // ---- 21. The caller's cancel token stops every part ----------------------
    {
        const size_t size = 4 * 1024 * 1024;
        const std::string body = make_body(size, 71);
        Faults faults;
        RangeServer server(body, faults);
        faults.link_bytes_per_second = 4 * 1024 * 1024;

        Scratch s("token");
        std::atomic<bool> flag{true};
        CancelToken token;
        token.flag = &flag;
        auto refused = HttpClient::download_file(server.url(), s.out().string(), nullptr, {},
                                                 test_options(8, size),
                                                 HttpSecurityPolicy::AllowInsecureHttp, token);
        r.check(refused.cancelled && faults.requests.load() == 0,
                "a token cancelled beforehand sends no request");

        flag = false;
        const auto cancel_partway = [&](size_t done, size_t) {
            if (done > size / 4) flag = true;
            return true;
        };
        auto res = HttpClient::download_file(server.url(), s.out().string(), cancel_partway, {},
                                             test_options(8, size),
                                             HttpSecurityPolicy::AllowInsecureHttp, token);
        const size_t kept = lemon::utils::partial_bytes_on_disk(s.out().string());
        r.check(res.cancelled && kept > 0 && kept < size,
                "cancelling the token mid-transfer keeps what had arrived");

        faults.link_bytes_per_second = 0;
        auto rest = HttpClient::download_file(server.url(), s.out().string(), nullptr, {},
                                              test_options(8, size),
                                              HttpSecurityPolicy::AllowInsecureHttp);
        r.check(rest.success && rest.bytes_downloaded == size - kept &&
                    read_file(s.out()) == body,
                "a download cancelled by token resumes byte-exact");

        Scratch once("tokenNoResume");
        flag = false;
        faults.link_bytes_per_second = 4 * 1024 * 1024;
        auto opts = test_options(8, size);
        opts.resume_partial = false;
        auto discarded = HttpClient::download_file(server.url(), once.out().string(),
                                                   cancel_partway, {}, opts,
                                                   HttpSecurityPolicy::AllowInsecureHttp, token);
        r.check(discarded.cancelled && fs::is_empty(once.dir),
                "a download that may not resume leaves neither partial nor journal");
    }

    // ---- 22. A single-stream partial is continued, not thrown away -----------
    {
        const size_t size = 2 * 1024 * 1024;
        const size_t have = 1024 * 1024 + 7;
        const std::string body = make_body(size, 73);
        Faults faults;
        RangeServer server(body, faults);

        Scratch s("prefix");
        { std::ofstream(s.out().string() + ".partial", std::ios::binary) << body.substr(0, have); }
        auto res = HttpClient::download_file(server.url(), s.out().string(), nullptr, {},
                                             test_options(8, size),
                                             HttpSecurityPolicy::AllowInsecureHttp);
        r.check(res.success && read_file(s.out()) == body && res.max_parts_used > 1,
                "a single-stream partial is finished in parallel");
        faults.settle();
        r.check(faults.bytes_served.load() == static_cast<long long>(size - have),
                "only the missing bytes are fetched");
    }

    // ---- 23. A manifest that misstates the size must not truncate the file ---
    {
        const size_t size = 1024 * 1024;
        const std::string body = make_body(size, 79);
        bool all_ok = true;
        for (size_t claimed : {size - 1000, size + 1000}) {
            Faults faults;
            RangeServer server(body, faults);
            Scratch s("wrongSize");
            auto res = HttpClient::download_file(server.url(), s.out().string(), nullptr, {},
                                                 test_options(8, claimed),
                                                 HttpSecurityPolicy::AllowInsecureHttp);
            if (!res.success || read_file(s.out()) != body) all_ok = false;
        }
        r.check(all_ok, "a misreported size falls back to the bytes the origin has");

        // `*` confirms nothing, so a short manifest size is not taken on trust.
        Faults faults;
        faults.hide_total = true;
        RangeServer server(body, faults);
        Scratch s("hiddenTotal");
        auto res = HttpClient::download_file(server.url(), s.out().string(), nullptr, {},
                                             test_options(8, size - 1000),
                                             HttpSecurityPolicy::AllowInsecureHttp);
        r.check(res.success && read_file(s.out()) == body,
                "a range that hides the complete length is not trusted to confirm the size");
    }

    // ---- 25. A staged file that cannot be removed keeps its journal ---------
    {
        const size_t size = 1024 * 1024;
        const std::string body = make_body(size, 89);
        Faults faults;
        RangeServer server(body, faults);

        Scratch s("stuckPartial");
        const std::string partial = s.out().string() + ".partial";
        // A non-empty directory stands in for a file another process holds open:
        // removing it fails on every platform.
        fs::create_directories(partial);
        { std::ofstream(partial + "/held", std::ios::binary) << "held"; }
        { std::ofstream(partial + ".parts", std::ios::binary) << "LEMPART4"; }

        DownloadOptions opts;
        opts.max_retries = 0;
        auto res = HttpClient::download_file(server.url(), s.out().string(), nullptr, {}, opts,
                                             HttpSecurityPolicy::AllowInsecureHttp);
        r.check(!res.success && faults.requests.load() == 0,
                "a parallel partial that cannot be discarded stops the single stream");
        r.check(fs::exists(partial + ".parts"),
                "its journal survives, so the partial still reads as unfinished");
    }

    // ---- 26. A progress callback that throws does not abort the process -----
    {
        const size_t size = 4 * 1024 * 1024;
        const std::string body = make_body(size, 97);
        Faults faults;
        faults.link_bytes_per_second = 8 * 1024 * 1024;
        RangeServer server(body, faults);

        Scratch s("throwingCallback");
        bool propagated = false;
        try {
            HttpClient::download_file(
                server.url(), s.out().string(),
                [size](size_t done, size_t) -> bool {
                    if (done > size / 4) throw std::runtime_error("listener failed");
                    return true;
                },
                {}, test_options(8, size), HttpSecurityPolicy::AllowInsecureHttp);
        } catch (const std::runtime_error&) {
            propagated = true;
        }
        r.check(propagated, "the callback's exception reaches the caller after the parts stop");

        faults.link_bytes_per_second = 0;
        auto rest = HttpClient::download_file(server.url(), s.out().string(), nullptr, {},
                                              test_options(8, size),
                                              HttpSecurityPolicy::AllowInsecureHttp);
        r.check(rest.success && read_file(s.out()) == body,
                "the download resumes byte-exact after the callback threw");
    }

    // ---- 24. Connections are opened only where they help ---------------------
    {
        constexpr int kProbe = 1, kTrial = 4;
        const size_t size = 6 * 1024 * 1024;
        const std::string body = make_body(size, 83);
        auto opts = test_options(8, size);
        opts.parallel_probe_bytes = 1024 * 1024;

        // A scheduler pause during the single-connection probe can make one trial look
        // faster; a tuner that never settles fails every attempt.
        bool settled = false;
        bool thin_exact = true;
        for (int attempt = 0; attempt < 3 && !settled; ++attempt) {
            Faults thin;
            thin.link_bytes_per_second = 4 * 1024 * 1024;
            RangeServer thin_server(body, thin);
            Scratch a("thinLink");
            auto over_thin = HttpClient::download_file(thin_server.url(), a.out().string(),
                                                       nullptr, {}, opts,
                                                       HttpSecurityPolicy::AllowInsecureHttp);
            thin_exact = thin_exact && over_thin.success && read_file(a.out()) == body;
            settled = thin.range_requests.load() == kProbe + kTrial + 1;
        }
        r.check(thin_exact, "every transfer over a thin link is byte-exact");
        r.check(settled, "a link one connection already fills settles on one connection");

        Faults throttled;
        throttled.connection_bytes_per_second = 1024 * 1024;
        RangeServer throttled_server(body, throttled);
        Scratch b("throttledConnection");
        auto over_throttled = HttpClient::download_file(throttled_server.url(), b.out().string(),
                                                        nullptr, {}, opts,
                                                        HttpSecurityPolicy::AllowInsecureHttp);
        r.check(over_throttled.success && read_file(b.out()) == body &&
                    throttled.range_requests.load() == kProbe + kTrial + 4,
                "an origin that throttles each connection keeps several");
    }

    printf("\n=== %d passed, %d failed ===\n", r.passed, r.failed);
    return r.failed == 0 ? 0 : 1;
}
