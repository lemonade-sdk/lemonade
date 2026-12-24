// A loopback server cuts every transfer short. download_file must keep the
// partial file for a later resume by default, and delete it when the caller
// downloads with resume_partial=false (it could never be reused). A finished
// download also has to rename its partial while a child process is alive: the
// child inherits the open handle, and an inheritable one keeps the file locked.

#include <atomic>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <string>
#include <thread>

#include <httplib.h>

#include <lemon/utils/http_client.h>
#include <lemon/utils/safe_fs.h>

#ifdef _WIN32
#include <windows.h>
#endif

using lemon::utils::DownloadOptions;
using lemon::utils::HttpClient;
using lemon::utils::HttpSecurityPolicy;

namespace fs = std::filesystem;

static int passed = 0;
static int failed = 0;

static constexpr std::size_t kGatedSize = 65536;

static void check(bool cond, const char* name) {
    std::printf("[%s] %s\n", cond ? "PASS" : "FAIL", name);
    (cond ? passed : failed)++;
}

#ifdef _WIN32
// Handle inheritance on, as when lemond starts a backend.
static bool spawn_child(PROCESS_INFORMATION& child) {
    STARTUPINFOA startup{};
    startup.cb = sizeof(startup);
    std::string command = "ping.exe -n 60 127.0.0.1";
    return CreateProcessA(nullptr, command.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW,
                          nullptr, nullptr, &startup, &child) != 0;
}

static void stop_child(PROCESS_INFORMATION& child) {
    TerminateProcess(child.hProcess, 0);
    WaitForSingleObject(child.hProcess, 5000);
    CloseHandle(child.hThread);
    CloseHandle(child.hProcess);
}

static void check_private_file_survives_child(const fs::path& dir, const char* mode,
                                              const char* name) {
    const fs::path file = dir / (std::string("private-") + mode + ".bin");
    const fs::path moved = dir / (std::string("moved-") + mode + ".bin");
    if (mode[0] == 'r') {
        std::FILE* seed = std::fopen(file.string().c_str(), "wb");
        if (seed == nullptr) {
            check(false, name);
            return;
        }
        std::fputs("seed", seed);
        std::fclose(seed);
    }
    std::FILE* open_file = lemon::utils::open_private_file(file, mode);
    PROCESS_INFORMATION child{};
    const bool spawned = spawn_child(child);
    if (open_file) {
        std::fclose(open_file);
    }
    std::error_code ec;
    fs::rename(file, moved, ec);
    check(open_file != nullptr && spawned && !ec, name);
    if (spawned) {
        stop_child(child);
    }
}
#endif

int main() {
    // The gated route holds the transfer open until the test says so, which is
    // long enough for a child process to be spawned in the middle of it.
    std::atomic<bool> release{false};

    httplib::Server server;
    server.Get("/bundle.tar.gz", [](const httplib::Request&, httplib::Response& res) {
        res.set_content_provider(
            100000, "application/octet-stream",
            [](size_t offset, size_t, httplib::DataSink& sink) {
                if (offset == 0) {
                    const std::string chunk(1000, 'x');
                    sink.write(chunk.data(), chunk.size());
                    return true;
                }
                return false;  // drop the connection after the first chunk
            });
    });
    server.Get("/gated.bin", [&release](const httplib::Request&, httplib::Response& res) {
        res.set_content_provider(
            kGatedSize, "application/octet-stream",
            [&release](size_t offset, size_t, httplib::DataSink& sink) {
                if (offset == 0) {
                    const std::string head(1024, 'g');
                    sink.write(head.data(), head.size());
                    while (!release.load()) {
                        std::this_thread::sleep_for(std::chrono::milliseconds(10));
                    }
                    return true;
                }
                if (offset < kGatedSize) {
                    const std::string tail(kGatedSize - offset, 'g');
                    sink.write(tail.data(), tail.size());
                }
                return true;
            });
    });
    const int port = server.bind_to_any_port("127.0.0.1");
    std::thread thread([&] { server.listen_after_bind(); });
    server.wait_until_ready();

    const std::string url = "http://127.0.0.1:" + std::to_string(port) + "/bundle.tar.gz";
    const fs::path dir = fs::temp_directory_path() / "lemonade-partial-cleanup-test";
    fs::remove_all(dir);
    fs::create_directories(dir);

    DownloadOptions options;
    options.max_retries = 1;
    options.initial_retry_delay_ms = 10;
    options.max_retry_delay_ms = 20;

    const std::string kept = (dir / "kept.tar.gz").string();
    auto resumable = HttpClient::download_file(url, kept, nullptr, {}, options,
                                               HttpSecurityPolicy::AllowInsecureHttp);
    check(!resumable.success, "a cut-short download fails");
    check(fs::exists(kept + ".partial"), "the partial is kept when it can be resumed");

    options.resume_partial = false;
    const std::string discarded = (dir / "discarded.tar.gz").string();
    auto fresh = HttpClient::download_file(url, discarded, nullptr, {}, options,
                                           HttpSecurityPolicy::AllowInsecureHttp);
    check(!fresh.success, "a cut-short download without resume fails");
    check(!fs::exists(discarded + ".partial"), "the partial is deleted when it cannot be resumed");
    check(fresh.error_message.find("Partial file preserved") == std::string::npos,
          "the error does not offer a resume that cannot happen");

    DownloadOptions slow_retry = options;
    slow_retry.initial_retry_delay_ms = 5000;
    slow_retry.max_retry_delay_ms = 5000;
    for (const bool resume : {false, true}) {
        slow_retry.resume_partial = resume;
        const std::string target = (dir / (resume ? "keep.bin" : "drop.bin")).string();
        const auto started = std::chrono::steady_clock::now();
        lemon::utils::CancelToken cancel_in_backoff;
        cancel_in_backoff.should_cancel = [started] {
            return std::chrono::steady_clock::now() - started >= std::chrono::milliseconds(500);
        };
        const auto cancelled = HttpClient::download_file(
            url, target, nullptr, {}, slow_retry, HttpSecurityPolicy::AllowInsecureHttp,
            cancel_in_backoff);
        check(cancelled.cancelled, "a cancelled download reports the cancellation");
        check(std::chrono::steady_clock::now() - started < std::chrono::seconds(4),
              "a cancel does not wait out the retry backoff");
        check(fs::exists(target + ".partial") == resume,
              "the cancelled partial stays only when it can be resumed");
        check(cancelled.can_resume == resume,
              "a cancelled download offers a resume only when partials are kept");
    }

#ifdef _WIN32
    // Backends are spawned with handle inheritance on. A child that picks up the
    // open .partial keeps it locked, and the finished download can then neither
    // rename it into place nor delete the leftover.
    DownloadOptions held;
    held.max_retries = 0;
    const fs::path kept_open = dir / "gated.bin";
    const std::string kept_open_url =
        "http://127.0.0.1:" + std::to_string(port) + "/gated.bin";
    lemon::utils::DownloadResult held_result;
    std::thread held_download([&] {
        held_result = HttpClient::download_file(kept_open_url, kept_open.string(), nullptr, {},
                                                held, HttpSecurityPolicy::AllowInsecureHttp);
    });
    for (int i = 0; i < 1000 && !fs::exists(kept_open.string() + ".partial"); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    check(fs::exists(kept_open.string() + ".partial"), "the in-flight download opened a partial");

    PROCESS_INFORMATION child{};
    const bool child_started = spawn_child(child);
    check(child_started, "a child process is spawned with inherited handles");

    release = true;
    held_download.join();
    check(held_result.success, "an inherited handle does not fail the finished download");
    check(fs::exists(kept_open), "the finished download is renamed into place");
    check(!fs::exists(kept_open.string() + ".partial"), "no partial is left behind");

    if (child_started) {
        stop_child(child);
    }

    // The hash pass reads the file for as long as it takes, so a read handle needs
    // the same protection as the write one.
    check_private_file_survives_child(dir, "wb", "a file opened for writing can be renamed under a live child");
    check_private_file_survives_child(dir, "rb", "a file opened for reading can be renamed under a live child");
#endif

    server.stop();
    thread.join();
    fs::remove_all(dir);

    std::printf("\n%d passed, %d failed\n", passed, failed);
    return failed == 0 ? 0 : 1;
}
