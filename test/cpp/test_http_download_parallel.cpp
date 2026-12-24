// download_file with connections > 1 fetches ranges over several connections
// and appends them to the .partial file in order. Each case runs against a
// loopback server and checks the bytes on disk against the source.

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include <httplib.h>

#include <lemon/utils/http_client.h>

#ifdef _WIN32
#include <windows.h>
#endif

using lemon::utils::DownloadOptions;
using lemon::utils::HttpClient;
using lemon::utils::HttpSecurityPolicy;

namespace fs = std::filesystem;

static int passed = 0;
static int failed = 0;

static void check(bool cond, const std::string& name) {
    std::printf("[%s] %s\n", cond ? "PASS" : "FAIL", name.c_str());
    (cond ? passed : failed)++;
}

static std::string read_file(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

static void write_file(const fs::path& path, const std::string& data) {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out.write(data.data(), static_cast<std::streamsize>(data.size()));
}

// Three 16 MB chunks after the probe plus a short tail.
static std::string make_source() {
    std::string data(16 * 1024 * 1024 * 4 + 12345, '\0');
    uint32_t x = 2463534242u;
    for (auto& c : data) {
        x ^= x << 13;
        x ^= x >> 17;
        x ^= x << 5;
        c = static_cast<char>(x & 0xff);
    }
    return data;
}

struct Server {
    httplib::Server http;
    int port = 0;
    std::thread thread;

    void start() {
        port = http.bind_to_any_port("127.0.0.1");
        thread = std::thread([this] { http.listen_after_bind(); });
        http.wait_until_ready();
    }
    void stop() {
        http.stop();
        thread.join();
    }
    std::string url(const std::string& path) const {
        return "http://127.0.0.1:" + std::to_string(port) + path;
    }
};

struct Stats {
    std::mutex mu;
    std::vector<std::string> ranges;
    std::atomic<int> active{0};
    std::atomic<int> peak{0};
    std::atomic<int> fail_next{0};
    std::atomic<int> forbid_next{0};
    std::set<std::string> authorization;

    void reset() {
        std::lock_guard<std::mutex> lock(mu);
        ranges.clear();
        authorization.clear();
        peak = 0;
        fail_next = 0;
        forbid_next = 0;
    }
    size_t count() {
        std::lock_guard<std::mutex> lock(mu);
        return ranges.size();
    }
};

int main() {
    const std::string source = make_source();
    Stats stats;

    // httplib slices a 200 body to the requested range itself; an explicit 200
    // status opts out, which is how /norange ignores Range.
    const auto serve = [&](const httplib::Request& req, httplib::Response& res, bool honour_range) {
        {
            std::lock_guard<std::mutex> lock(stats.mu);
            stats.ranges.push_back(req.get_header_value("Range"));
            if (req.has_header("Authorization")) {
                stats.authorization.insert(req.get_header_value("Authorization"));
            }
        }
        const int now = ++stats.active;
        int seen = stats.peak.load();
        while (now > seen && !stats.peak.compare_exchange_weak(seen, now)) {
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(30));
        --stats.active;

        const bool after_probe = !req.ranges.empty() && req.ranges[0].first > 0;
        if (after_probe && stats.fail_next.fetch_sub(1) > 0) {
            res.status = 503;
            return;
        }
        if (after_probe && stats.forbid_next.fetch_sub(1) > 0) {
            res.status = 403;
            return;
        }
        if (!honour_range) res.status = 200;
        res.set_content(source, "application/octet-stream");
    };

    Server cdn;
    cdn.http.Get("/blob", [&](const httplib::Request& req, httplib::Response& res) {
        serve(req, res, true);
    });
    cdn.start();

    Server origin;
    origin.http.Get("/file", [&](const httplib::Request& req, httplib::Response& res) {
        serve(req, res, true);
    });
    origin.http.Get("/norange", [&](const httplib::Request& req, httplib::Response& res) {
        serve(req, res, false);
    });
    origin.http.Get("/redirect", [&](const httplib::Request& req, httplib::Response& res) {
        {
            std::lock_guard<std::mutex> lock(stats.mu);
            if (req.has_header("Authorization")) {
                stats.authorization.insert("origin:" + req.get_header_value("Authorization"));
            }
        }
        res.set_redirect(cdn.url("/blob"), 302);
    });
    origin.start();

    const fs::path dir = fs::temp_directory_path() / "lemonade-parallel-download-test";
    fs::remove_all(dir);
    fs::create_directories(dir);

    DownloadOptions options;
    options.max_retries = 3;
    options.initial_retry_delay_ms = 10;
    options.max_retry_delay_ms = 20;
    options.connections = 4;
    const auto policy = HttpSecurityPolicy::AllowInsecureHttp;

    {
        stats.reset();
        const fs::path out = dir / "parallel.bin";
        const auto caller = std::this_thread::get_id();
        bool off_thread = false;
        size_t last_progress = 0;
        auto result = HttpClient::download_file(
            origin.url("/file"), out.string(),
            [&](size_t now, size_t total) {
                off_thread |= std::this_thread::get_id() != caller;
                last_progress = now;
                return total == source.size();
            },
            {}, options, policy);
        check(result.success, "parallel download succeeds");
        check(read_file(out) == source, "parallel download matches the source byte for byte");
        check(stats.count() == 5, "probe plus one request per remaining chunk");
        check(stats.peak.load() > 1, "ranges are fetched concurrently");
        check(!off_thread, "the progress callback only runs on the calling thread");
        check(last_progress == source.size(), "progress reaches the file size");
        check(!fs::exists(out.string() + ".partial"), "the partial file is renamed");
    }

    {
        stats.reset();
        const fs::path out = dir / "single.bin";
        DownloadOptions single = options;
        single.connections = 1;
        auto result = HttpClient::download_file(origin.url("/file"), out.string(), nullptr, {},
                                                single, policy);
        check(result.success && read_file(out) == source, "one connection still downloads");
        check(stats.count() == 1 && stats.ranges[0].empty(),
              "one connection sends one request without Range, as before");
    }

    {
        stats.reset();
        const fs::path out = dir / "norange.bin";
        auto result = HttpClient::download_file(origin.url("/norange"), out.string(), nullptr, {},
                                                options, policy);
        check(result.success && read_file(out) == source,
              "a server that ignores Range falls back to one connection");
    }

    {
        stats.reset();
        stats.fail_next = 2;
        const fs::path out = dir / "retry.bin";
        auto result = HttpClient::download_file(origin.url("/file"), out.string(), nullptr, {},
                                                options, policy);
        check(result.success && read_file(out) == source, "a failed chunk is retried");
    }

    {
        stats.reset();
        const fs::path out = dir / "redirect.bin";
        auto result = HttpClient::download_file(origin.url("/redirect"), out.string(), nullptr,
                                                {{"Authorization", "Bearer secret"}}, options,
                                                policy);
        check(result.success && read_file(out) == source, "a redirected download succeeds");
        check(stats.authorization.count("origin:Bearer secret") == 1,
              "credentials reach the origin");
        check(stats.authorization.count("Bearer secret") == 0,
              "credentials never reach the other origin");
    }

    {
        stats.reset();
        stats.forbid_next = 1;
        const fs::path out = dir / "expired.bin";
        auto result = HttpClient::download_file(origin.url("/redirect"), out.string(), nullptr,
                                                {}, options, policy);
        check(result.success && read_file(out) == source,
              "a 403 from the CDN resolves the redirect again");
    }

    {
        stats.reset();
        const fs::path out = dir / "resume.bin";
        const size_t prefix = 5 * 1024 * 1024 + 7;
        write_file(out.string() + ".partial", source.substr(0, prefix));
        auto result = HttpClient::download_file(origin.url("/file"), out.string(), nullptr, {},
                                                options, policy);
        check(result.success && read_file(out) == source, "an existing partial is resumed");
        check(!stats.ranges.empty() && stats.ranges[0].rfind("bytes=" + std::to_string(prefix) + "-", 0) == 0,
              "the probe starts at the partial's size");
    }

    {
        stats.reset();
        const fs::path out = dir / "cancel.bin";
        auto result = HttpClient::download_file(
            origin.url("/file"), out.string(),
            [](size_t now, size_t) { return now < 20 * 1024 * 1024; }, {}, options, policy);
        const std::string partial = read_file(out.string() + ".partial");
        check(result.cancelled, "a cancelled download reports cancelled");
        check(!partial.empty() && partial == source.substr(0, partial.size()),
              "after cancel the partial is an exact prefix of the source");
    }

#ifdef _WIN32
    {
        // Backends are spawned with handle inheritance on. A child started while
        // the partial is open must not keep it locked past the rename.
        stats.reset();
        const fs::path out = dir / "child.bin";
        PROCESS_INFORMATION child{};
        bool child_started = false;
        auto result = HttpClient::download_file(
            origin.url("/file"), out.string(),
            [&](size_t, size_t) {
                if (!child_started) {
                    STARTUPINFOA startup{};
                    startup.cb = sizeof(startup);
                    std::string command = "ping.exe -n 60 127.0.0.1";
                    child_started = CreateProcessA(nullptr, command.data(), nullptr, nullptr,
                                                   TRUE, CREATE_NO_WINDOW, nullptr, nullptr,
                                                   &startup, &child) != 0;
                }
                return true;
            },
            {}, options, policy);
        check(child_started, "a child process is spawned mid-download with inherited handles");
        check(result.success && read_file(out) == source,
              "a parallel download finishes while the child is alive");
        check(!fs::exists(out.string() + ".partial"), "no partial is left behind under a live child");
        if (child_started) {
            TerminateProcess(child.hProcess, 0);
            WaitForSingleObject(child.hProcess, 5000);
            CloseHandle(child.hThread);
            CloseHandle(child.hProcess);
        }
    }
#endif

    origin.stop();
    cdn.stop();
    fs::remove_all(dir);

    std::printf("\n%d passed, %d failed\n", passed, failed);
    return failed == 0 ? 0 : 1;
}
