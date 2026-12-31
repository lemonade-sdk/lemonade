// A disk that fails while the partial is being written must surface the OS
// error, keep the partial at its verified offset, and let the next attempt
// resume from that offset. A disk that fails while an existing file is being
// verified must not be reported as a hash mismatch or delete the file.

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <mutex>
#include <string>
#include <system_error>
#include <thread>
#include <vector>

#include <httplib.h>

#ifdef _WIN32
#include <windows.h>
#else
#include <csignal>
#include <fcntl.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#include <lemon/utils/http_client.h>

using lemon::utils::DownloadOptions;
using lemon::utils::HttpClient;
using lemon::utils::HttpSecurityPolicy;

namespace fs = std::filesystem;

static int passed = 0;
static int failed = 0;

static void check(bool cond, const char* name) {
    std::printf("[%s] %s\n", cond ? "PASS" : "FAIL", name);
    (cond ? passed : failed)++;
}

static const std::string kBody = [] {
    std::string body;
    body.reserve(32768);
    for (int i = 0; i < 32768; ++i) {
        body.push_back(static_cast<char>('a' + (i % 26)));
    }
    return body;
}();
constexpr const char kBodySha256[] =
    "830b1a2bd2cc4a2bf44d61197030bda0a9bc0b8e12dd72a0bb04568ada34fda0";
constexpr std::size_t kPartialBytes = 1000;

static std::string read_file(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in),
                       std::istreambuf_iterator<char>());
}

// Makes appends past `offset` fail as a full/blocked disk would.
class WriteBlocker {
public:
    ~WriteBlocker() { release(); }

    bool arm(const fs::path& path, std::size_t offset) {
#ifdef _WIN32
        handle_ = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE,
                              FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                              nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (handle_ == INVALID_HANDLE_VALUE) {
            return false;
        }
        OVERLAPPED ov{};
        ov.Offset = static_cast<DWORD>(offset);
        ov.OffsetHigh = static_cast<DWORD>(static_cast<std::uint64_t>(offset) >> 32);
        lock_offset_ = ov;
        if (!LockFileEx(handle_, LOCKFILE_FAIL_IMMEDIATELY | LOCKFILE_EXCLUSIVE_LOCK,
                        0, 0x40000000, 0, &lock_offset_)) {
            CloseHandle(handle_);
            handle_ = INVALID_HANDLE_VALUE;
            return false;
        }
        armed_ = true;
        return true;
#else
        struct sigaction ignore {};
        ignore.sa_handler = SIG_IGN;
        sigemptyset(&ignore.sa_mask);
        if (sigaction(SIGXFSZ, &ignore, &old_action_) != 0) {
            return false;
        }
        if (getrlimit(RLIMIT_FSIZE, &old_limit_) != 0) {
            return false;
        }
        struct rlimit limited = old_limit_;
        limited.rlim_cur = static_cast<rlim_t>(offset);
        if (setrlimit(RLIMIT_FSIZE, &limited) != 0) {
            sigaction(SIGXFSZ, &old_action_, nullptr);
            return false;
        }
        armed_ = true;
        return true;
#endif
    }

    void release() {
        if (!armed_) {
            return;
        }
        armed_ = false;
#ifdef _WIN32
        UnlockFileEx(handle_, 0, 0x40000000, 0, &lock_offset_);
        CloseHandle(handle_);
        handle_ = INVALID_HANDLE_VALUE;
#else
        setrlimit(RLIMIT_FSIZE, &old_limit_);
        sigaction(SIGXFSZ, &old_action_, nullptr);
#endif
    }

private:
    bool armed_ = false;
#ifdef _WIN32
    HANDLE handle_ = INVALID_HANDLE_VALUE;
    OVERLAPPED lock_offset_{};
#else
    struct rlimit old_limit_ {};
    struct sigaction old_action_ {};
#endif
};

// Makes an existing file unreadable without removing it.
class UnreadableFile {
public:
    ~UnreadableFile() { release(); }

    bool arm(const fs::path& path) {
#ifdef _WIN32
        handle_ = CreateFileW(path.c_str(), GENERIC_READ, 0, nullptr,
                              OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (handle_ == INVALID_HANDLE_VALUE) {
            return false;
        }
        armed_ = true;
        return true;
#else
        struct stat st {};
        if (stat(path.c_str(), &st) != 0) {
            return false;
        }
        old_mode_ = st.st_mode;
        if (chmod(path.c_str(), 0) != 0) {
            return false;
        }
        const int probe = open(path.c_str(), O_RDONLY);
        if (probe >= 0) {
            // A privileged process can still read the file; the fixture cannot
            // establish a read failure here.
            close(probe);
            chmod(path.c_str(), old_mode_);
            return false;
        }
        path_ = path;
        armed_ = true;
        return true;
#endif
    }

    void release() {
        if (!armed_) {
            return;
        }
        armed_ = false;
#ifdef _WIN32
        CloseHandle(handle_);
        handle_ = INVALID_HANDLE_VALUE;
#else
        chmod(path_.c_str(), old_mode_);
#endif
    }

private:
    bool armed_ = false;
#ifdef _WIN32
    HANDLE handle_ = INVALID_HANDLE_VALUE;
#else
    fs::path path_;
    mode_t old_mode_ = 0;
#endif
};

int main() {
    std::printf("=== HttpClient file I/O error tests ===\n\n");

    std::mutex ranges_mutex;
    std::vector<std::string> ranges;
    httplib::Server server;
    server.Get("/data", [&](const httplib::Request& req, httplib::Response& res) {
        std::string asked;
        const auto range = req.headers.find("Range");
        if (range != req.headers.end()) {
            asked = range->second;
        }
        {
            std::lock_guard<std::mutex> lock(ranges_mutex);
            ranges.push_back(asked.empty() ? "<none>" : asked);
        }
        std::size_t from = 0;
        if (asked.rfind("bytes=", 0) == 0) {
            from = static_cast<std::size_t>(strtoull(asked.c_str() + 6, nullptr, 10));
        }
        if (from >= kBody.size()) {
            res.status = 416;
            return;
        }
        if (from > 0) {
            res.status = 206;
            res.set_header("Content-Range",
                           "bytes " + std::to_string(from) + "-" +
                               std::to_string(kBody.size() - 1) + "/" +
                               std::to_string(kBody.size()));
            res.set_content(kBody, "application/octet-stream");
        } else {
            res.set_content(kBody, "application/octet-stream");
        }
    });

    const int port = server.bind_to_any_port("127.0.0.1");
    std::thread thread([&] { server.listen_after_bind(); });
    server.wait_until_ready();
    const std::string url = "http://127.0.0.1:" + std::to_string(port) + "/data";

    const fs::path dir = fs::temp_directory_path() / "lemonade-download-io-error-test";
    std::error_code cleanup_ec;
    fs::remove_all(dir, cleanup_ec);
    fs::create_directories(dir);

    DownloadOptions options;
    options.max_retries = 1;
    options.initial_retry_delay_ms = 10;
    options.max_retry_delay_ms = 20;
    options.resume_partial = true;
    options.expected_hash_algorithm = "sha256";
    options.expected_hash = kBodySha256;

    // --- mid-write failure keeps the partial and resumes from its offset ---
    {
        const fs::path output = dir / "resume.bin";
        const fs::path partial = fs::path(output.string() + ".partial");
        {
            std::ofstream out(partial, std::ios::binary | std::ios::trunc);
            out.write(kBody.data(), static_cast<std::streamsize>(kPartialBytes));
            out.close();
        }
        WriteBlocker blocker;
        check(blocker.arm(partial, kPartialBytes), "write blocker armed at partial offset");

        auto failed_result = HttpClient::download_file(
            url, output.string(), nullptr, {}, options, HttpSecurityPolicy::AllowInsecureHttp);
        check(!failed_result.success, "download fails while the disk rejects writes");
        check(failed_result.io_error, "the failure is classified as a local I/O error");
        check(failed_result.error_message.find("I/O error") != std::string::npos,
              "the error names the local I/O failure");
        check(failed_result.error_message.find(".partial") != std::string::npos,
              "the error names the partial file path");
        std::error_code partial_ec;
        const auto partial_size = fs::file_size(partial, partial_ec);
        check(!partial_ec && partial_size == kPartialBytes,
              "the partial stays at its verified offset during retries");

        blocker.release();
        {
            std::lock_guard<std::mutex> lock(ranges_mutex);
            ranges.clear();
        }
        auto resumed_result = HttpClient::download_file(
            url, output.string(), nullptr, {}, options, HttpSecurityPolicy::AllowInsecureHttp);
        check(resumed_result.success, "the next attempt succeeds once the disk is writable");
        check(fs::exists(output) && read_file(output) == kBody,
              "the resumed file has the full expected content");
        check(!fs::exists(partial), "the partial is gone after a successful resume");
        std::string first_range;
        {
            std::lock_guard<std::mutex> lock(ranges_mutex);
            if (!ranges.empty()) {
                first_range = ranges.front();
            }
        }
        check(first_range == "bytes=" + std::to_string(kPartialBytes) + "-",
              "the resume asks for the bytes after the verified partial offset");
    }

    // --- open failure is reported as an I/O error with its path ---
    {
        const fs::path output = dir / "missing-subdir" / "open.bin";
        DownloadOptions fresh_options;
        fresh_options.max_retries = 0;
        fresh_options.resume_partial = true;
        auto open_result = HttpClient::download_file(
            url, output.string(), nullptr, {}, fresh_options,
            HttpSecurityPolicy::AllowInsecureHttp);
        check(!open_result.success, "a download into an unwritable path fails");
        check(open_result.io_error, "the open failure is classified as a local I/O error");
        check(open_result.error_message.find("I/O error") != std::string::npos,
              "the open failure shows the local I/O error");
        check(open_result.error_message.find(".partial") != std::string::npos,
              "the open failure names the partial path");
    }

    // --- a verification read failure is not a hash mismatch and keeps the file ---
    {
        const fs::path output = dir / "existing.bin";
        {
            std::ofstream out(output, std::ios::binary | std::ios::trunc);
            out.write(kBody.data(), static_cast<std::streamsize>(kBody.size()));
            out.close();
        }
        {
            std::lock_guard<std::mutex> lock(ranges_mutex);
            ranges.clear();
        }
        UnreadableFile unreadable;
        if (unreadable.arm(output)) {
            auto verify_result = HttpClient::download_file(
                url, output.string(), nullptr, {}, options, HttpSecurityPolicy::AllowInsecureHttp);
            check(!verify_result.success, "verification of an unreadable file fails");
            check(verify_result.io_error, "the verification failure is classified as a local I/O error");
            check(verify_result.error_message.find("I/O error verifying existing file") != std::string::npos,
                  "the verification error names the local I/O failure");
            check(verify_result.error_message.find("hash mismatch") == std::string::npos &&
                      verify_result.error_message.find("failed verification") == std::string::npos,
                  "the verification error is not reported as a hash mismatch");
            unreadable.release();
            check(fs::exists(output) && read_file(output) == kBody,
                  "the existing file is kept intact after a verification I/O error");
            bool requested = false;
            {
                std::lock_guard<std::mutex> lock(ranges_mutex);
                requested = !ranges.empty();
            }
            check(!requested, "no download is started after a verification I/O error");
        } else {
            std::printf("[SKIP] existing file unreadable fixture needs a non-privileged user\n");
        }
    }

    server.stop();
    thread.join();
    fs::remove_all(dir, cleanup_ec);

    std::printf("\n%d passed, %d failed\n", passed, failed);
    return failed == 0 ? 0 : 1;
}
