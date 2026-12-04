#pragma once
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <functional>
#include <mutex>
#include <string>
#include <thread>

#include <nlohmann/json.hpp>

namespace lemon::usage {

// Counts and timings use a negative value for "not reported by the backend".
struct UsageEvent {
    int64_t end_unix_ms = 0;
    std::string request;
    std::string model;
    std::string backend;
    std::string device;
    bool stream = false;
    std::string status;
    int64_t duration_ms = 0;
    double ttft_ms = -1;
    double tokens_per_second = -1;
    int input_tokens = -1;
    int output_tokens = -1;
    int cached_tokens = -1;
    bool output_estimated = false;
    std::string session_id;
    std::string client_ip;
    std::string input;
    std::string output;
};

nlohmann::ordered_json make_record(const UsageEvent& event, bool include_content);

// A limit of 0 means unlimited.
struct UsageLogOptions {
    std::string dir;
    uint64_t max_total_bytes = 0;
    int max_days = 0;
    // While false, queued records are still written but no files are deleted.
    bool enabled = true;
};

// A daily log opened for appending. The log directory is configurable and may be
// writable by others, so open() refuses anything but a regular file the server owns.
class LogFile {
public:
    LogFile() = default;
    LogFile(const LogFile&) = delete;
    LogFile& operator=(const LogFile&) = delete;
    ~LogFile() { close(); }

    void open(const std::filesystem::path& path);
    void close();
    bool is_open() const;
    uint64_t size() const;
    bool read_at(uint64_t offset, char* buf, size_t len) const;
    void truncate(uint64_t len);
    void append(const std::string& data);
    // False once the open file is no longer at its path (deleted or replaced).
    bool still_at_path() const;

private:
    std::string path_;
#ifdef _WIN32
    void* handle_ = nullptr;
#else
    int fd_ = -1;
#endif
};

// Appends JSON lines to usage-YYYY-MM-DD.jsonl on a background thread.
// Options are re-read for every batch so config changes apply without restart.
// After a write failure, records are dropped until a retry after retry_interval.
class UsageLog {
public:
    explicit UsageLog(std::function<UsageLogOptions()> options, size_t queue_capacity = 10000,
                      std::chrono::milliseconds retention_interval = std::chrono::hours(1),
                      std::chrono::milliseconds retry_interval = std::chrono::minutes(5),
                      size_t max_queue_bytes = 64 * 1024 * 1024);
    ~UsageLog();

    void start();
    // Writes what is queued and ends the worker; later records are dropped.
    void stop();
    void push(nlohmann::ordered_json record);
    void flush();
    bool failed() const;
    uint64_t disk_usage_bytes() const;

private:
    void run();
    void write(const UsageLogOptions& opts, const nlohmann::ordered_json& record);
    void prune(const UsageLogOptions& opts);

    std::function<UsageLogOptions()> options_;
    size_t capacity_;
    size_t max_queue_bytes_;
    size_t queued_bytes_ = 0;
    std::chrono::milliseconds retention_interval_;
    std::chrono::milliseconds retry_interval_;
    mutable std::mutex mutex_;
    std::condition_variable cv_;
    std::condition_variable cv_idle_;
    std::deque<nlohmann::ordered_json> queue_;
    uint64_t dropped_ = 0;
    bool busy_ = false;
    bool stop_ = false;
    bool failed_ = false;
    std::atomic<uint64_t> disk_bytes_{0};
    std::thread worker_;

    LogFile file_;
    std::string file_path_;
    std::string file_dir_;
    std::string file_date_;
};

bool enabled();
// True when records carry the prompt and response (content: "full").
bool content_enabled();
void record(const UsageEvent& event);
nlohmann::json status();
// Starts the worker when the log is enabled, so retention runs before the first request.
void start();
void shutdown();

} // namespace lemon::usage
