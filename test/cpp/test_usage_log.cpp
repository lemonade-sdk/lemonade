#include <algorithm>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <random>
#include <string>
#include <thread>
#include <vector>
#include "usage_log.h"

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <aclapi.h>
#endif

namespace fs = std::filesystem;
using lemon::usage::make_record;
using lemon::usage::UsageEvent;
using lemon::usage::UsageLog;
using lemon::usage::UsageLogOptions;

static int g_failures = 0;

static void check(const char* name, bool ok) {
    std::printf("[%s] %s\n", ok ? "PASS" : "FAIL", name);
    if (!ok) ++g_failures;
}

// One root per run, so two runs at once never delete each other's files.
static const fs::path& test_root() {
    static const fs::path root = [] {
        std::random_device rd;
        auto tag = std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + "_" +
                   std::to_string(rd());
        return fs::temp_directory_path() / ("lemonade_usage_test_" + tag);
    }();
    return root;
}

static fs::path fresh_dir(const std::string& name) {
    fs::path dir = test_root() / name;
    fs::remove_all(dir);
    return dir;
}

static std::vector<std::string> read_lines(const fs::path& file) {
    std::vector<std::string> lines;
    std::ifstream in(file);
    for (std::string line; std::getline(in, line);) lines.push_back(line);
    return lines;
}

static std::vector<std::string> file_names(const fs::path& dir) {
    std::vector<std::string> names;
    if (!fs::exists(dir)) return names;
    for (const auto& entry : fs::directory_iterator(dir)) names.push_back(entry.path().filename().string());
    std::sort(names.begin(), names.end());
    return names;
}

// Fixed-date records must not age out as the real clock moves on.
static UsageLogOptions roomy(const fs::path& dir) {
    return UsageLogOptions{dir.string(), 100 * 1024 * 1024, 1000000};
}

static nlohmann::ordered_json record_on(const std::string& date, int n = 0) {
    return {{"ts", date + "T12:00:00.000Z"}, {"n", n}};
}

static UsageEvent sample_event() {
    UsageEvent e;
    e.end_unix_ms = 1790622131412;  // 2026-09-28T19:02:11.412Z
    e.request = "chat.completions";
    e.model = "Qwen3-8B-GGUF";
    e.backend = "llamacpp";
    e.device = "gpu";
    e.stream = true;
    e.status = "ok";
    e.duration_ms = 4210;
    e.input_tokens = 812;
    e.output_tokens = 356;
    e.cached_tokens = 640;
    e.ttft_ms = 182.4;
    e.tokens_per_second = 48.26;
    e.input = "hello";
    e.output = "hi there";
    return e;
}

static void test_record_format() {
    auto r = make_record(sample_event(), false);
    check("record: ts is ISO-8601 UTC with ms", r["ts"] == "2026-09-28T19:02:11.412Z");
    check("record: host is set", r["host"].is_string() && !r["host"].get<std::string>().empty());
    check("record: lemonade_version is set", r["lemonade_version"].is_string());
    check("record: token counts", r["input_tokens"] == 812 && r["output_tokens"] == 356 && r["cached_tokens"] == 640);
    check("record: tokens_reported true", r["tokens_reported"] == true);
    check("record: tokens_estimated false", r["tokens_estimated"] == false);
    check("record: ttft_ms rounded to whole ms", r["ttft_ms"] == 182);
    check("record: tokens_per_second rounded to 0.1", r["tokens_per_second"] == 48.3);
    check("record: missing session/client_ip are null", r["session_id"].is_null() && r["client_ip"].is_null());
    check("record: content none omits text", !r.contains("input") && !r.contains("output"));

    auto full = make_record(sample_event(), true);
    check("record: content full includes text", full["input"] == "hello" && full["output"] == "hi there");
}

static void test_record_unreported_tokens() {
    auto e = sample_event();
    e.input_tokens = e.output_tokens = e.cached_tokens = -1;
    auto r = make_record(e, false);
    check("unreported: tokens_reported false", r["tokens_reported"] == false);
    check("unreported: token fields null, not 0",
          r["input_tokens"].is_null() && r["output_tokens"].is_null() && r["cached_tokens"].is_null());

    e.cached_tokens = 12;
    check("unreported: a cache count alone is reported", make_record(e, false)["tokens_reported"] == true);
}

static void test_invalid_utf8_does_not_pause_log() {
    auto dir = fresh_dir("utf8");
    UsageLog log([&] { return roomy(dir); });
    log.start();
    auto bad = record_on("2026-09-28", 1);
    bad["session_id"] = std::string("team\xff\xfe");
    log.push(bad);
    log.push(record_on("2026-09-28", 2));
    log.flush();
    auto lines = read_lines(dir / "usage-2026-09-28.jsonl");
    check("utf8: invalid UTF-8 does not pause the log", !log.failed());
    check("utf8: both records written", lines.size() == 2 && nlohmann::json::accept(lines[0]) &&
                                            nlohmann::json::parse(lines[1])["n"] == 2);
}

static void test_record_unreported_perf() {
    auto e = sample_event();
    e.ttft_ms = -1;
    e.tokens_per_second = 0;
    auto r = make_record(e, false);
    check("perf: missing ttft_ms is null", r.contains("ttft_ms") && r["ttft_ms"].is_null());
    check("perf: zero tokens_per_second is null", r.contains("tokens_per_second") && r["tokens_per_second"].is_null());
}

static void test_record_estimated_abort() {
    auto e = sample_event();
    e.status = "aborted";
    e.input_tokens = -1;
    e.cached_tokens = -1;
    e.output_tokens = 42;
    e.output_estimated = true;
    auto r = make_record(e, false);
    check("aborted: status", r["status"] == "aborted");
    check("aborted: tokens_estimated true", r["tokens_estimated"] == true);
    check("aborted: tokens_reported false", r["tokens_reported"] == false);
    check("aborted: output_tokens holds chunk count", r["output_tokens"] == 42);
}

static void test_writes_one_line_per_record_into_dated_file() {
    auto dir = fresh_dir("dated");
    UsageLog log([&] { return roomy(dir); });
    log.start();
    log.push(record_on("2026-09-28", 1));
    log.push(record_on("2026-09-28", 2));
    log.flush();
    auto lines = read_lines(dir / "usage-2026-09-28.jsonl");
    check("dated: two lines in usage-2026-09-28.jsonl", lines.size() == 2);
    check("dated: lines are the records", lines.size() == 2 && nlohmann::json::parse(lines[1])["n"] == 2);
}

static void test_rolls_over_at_day_boundary() {
    auto dir = fresh_dir("day");
    UsageLog log([&] { return roomy(dir); });
    log.start();
    log.push(record_on("2026-09-28"));
    log.push(record_on("2026-09-29"));
    log.flush();
    auto names = file_names(dir);
    check("day: one file per date",
          names == std::vector<std::string>{"usage-2026-09-28.jsonl", "usage-2026-09-29.jsonl"});
}

static void test_prunes_oldest_days_over_total_cap() {
    auto dir = fresh_dir("cap");
    auto opts = roomy(dir);
    opts.max_total_bytes = 150;
    UsageLog log([&] { return opts; });
    log.start();
    for (int d = 20; d <= 29; ++d) log.push(record_on("2026-09-" + std::to_string(d), d));
    log.flush();
    uint64_t total = 0;
    for (const auto& n : file_names(dir)) total += fs::file_size(dir / n);
    auto names = file_names(dir);
    check("cap: total size within max_size", total <= 150);
    std::vector<std::string> newest;
    for (int d = 30 - static_cast<int>(names.size()); d <= 29; ++d) {
        newest.push_back("usage-2026-09-" + std::to_string(d) + ".jsonl");
    }
    check("cap: some days deleted", names.size() < 10);
    check("cap: the newest days are the ones kept", !names.empty() && names == newest);
}

static void test_cap_never_deletes_newest_day() {
    auto dir = fresh_dir("cap_today");
    auto opts = roomy(dir);
    opts.max_total_bytes = 100;
    UsageLog log([&] { return opts; });
    log.start();
    for (int i = 0; i < 20; ++i) log.push(record_on("2026-09-29", i));
    log.flush();
    check("cap: a single day over the cap is kept whole", read_lines(dir / "usage-2026-09-29.jsonl").size() == 20);
}

static void test_unlimited_limits_keep_everything() {
    auto dir = fresh_dir("unlimited");
    fs::create_directories(dir);
    std::ofstream(dir / "usage-2020-01-01.jsonl") << "{}\n";
    UsageLogOptions opts{dir.string(), 0, 0};
    UsageLog log([&] { return opts; });
    log.start();
    for (int i = 0; i < 20; ++i) log.push(record_on("2026-09-29", i));
    log.flush();
    check("unlimited: old file kept", fs::exists(dir / "usage-2020-01-01.jsonl"));
}

static void test_disk_usage_tracks_files() {
    auto dir = fresh_dir("disk");
    fs::create_directories(dir);
    std::ofstream(dir / "usage-2026-09-27.jsonl") << "{\"n\":0}\n";
    auto opts = roomy(dir);
    UsageLog log([&] { return opts; });
    log.start();
    log.flush();
    check("disk: existing files counted at startup", log.disk_usage_bytes() == fs::file_size(dir / "usage-2026-09-27.jsonl"));
    log.push(record_on("2026-09-29", 1));
    log.flush();
    uint64_t total = 0;
    for (const auto& n : file_names(dir)) total += fs::file_size(dir / n);
    check("disk: total follows writes", log.disk_usage_bytes() == total);
}

static void test_prunes_files_older_than_max_days() {
    auto dir = fresh_dir("age");
    fs::create_directories(dir);
    std::ofstream(dir / "usage-2020-01-01.jsonl") << "{}\n";
    auto opts = roomy(dir);
    opts.max_days = 90;
    UsageLog log([&] { return opts; });
    log.start();
    log.push(record_on("2026-09-28"));
    log.flush();
    check("age: file older than max_days deleted", !fs::exists(dir / "usage-2020-01-01.jsonl"));
}

static void test_prunes_single_expired_file() {
    auto dir = fresh_dir("age_single");
    fs::create_directories(dir);
    std::ofstream(dir / "usage-2020-01-01.jsonl") << "{}\n";
    auto opts = roomy(dir);
    opts.max_days = 1;
    UsageLog log([&] { return opts; });
    log.start();
    log.flush();
    check("age: the only file, if expired, is deleted", !fs::exists(dir / "usage-2020-01-01.jsonl"));
}

static void test_idle_worker_applies_retention() {
    auto dir = fresh_dir("age_idle");
    auto opts = roomy(dir);
    opts.max_days = 1;
    UsageLog log([&] { return opts; }, 10000, std::chrono::milliseconds(20));
    log.start();
    log.flush();
    fs::create_directories(dir);
    std::ofstream(dir / "usage-2020-01-01.jsonl") << "{}\n";
    for (int i = 0; i < 250 && fs::exists(dir / "usage-2020-01-01.jsonl"); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    check("age: retention runs with no new records", !fs::exists(dir / "usage-2020-01-01.jsonl"));
}

static void test_disabled_log_deletes_nothing() {
    auto dir = fresh_dir("age_disabled");
    fs::create_directories(dir);
    std::ofstream(dir / "usage-2020-01-01.jsonl") << "{}\n";
    auto opts = roomy(dir);
    opts.max_days = 1;
    opts.enabled = false;
    UsageLog log([&] { return opts; }, 10000, std::chrono::milliseconds(20));
    log.start();
    log.flush();
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    check("lifecycle: disabled log keeps expired files", fs::exists(dir / "usage-2020-01-01.jsonl"));
}

static void test_stop_writes_queue_then_drops() {
    auto dir = fresh_dir("stop");
    UsageLog log([&] { return roomy(dir); });
    log.push(record_on("2026-09-28", 0));
    log.push(record_on("2026-09-28", 1));
    log.start();
    log.stop();
    log.push(record_on("2026-09-28", 2));
    log.flush();
    check("lifecycle: stop writes queued records and drops later ones",
          read_lines(dir / "usage-2026-09-28.jsonl").size() == 2);
}

#ifndef _WIN32
static void test_existing_directory_keeps_permissions() {
    auto dir = fresh_dir("perms_existing");
    fs::create_directories(dir);
    fs::permissions(dir, fs::perms::owner_all | fs::perms::group_read | fs::perms::group_exec |
                             fs::perms::others_read | fs::perms::others_exec);
    auto before = fs::status(dir).permissions();
    UsageLog log([&] { return roomy(dir); });
    log.start();
    log.push(record_on("2026-09-28"));
    log.flush();
    check("perms: existing directory unchanged", fs::status(dir).permissions() == before);
    auto file_perms = fs::status(dir / "usage-2026-09-28.jsonl").permissions();
    check("perms: new log file is owner read/write only",
          file_perms == (fs::perms::owner_read | fs::perms::owner_write));
}

static void test_created_directory_is_private() {
    auto dir = fresh_dir("perms_created");
    UsageLog log([&] { return roomy(dir); });
    log.start();
    log.push(record_on("2026-09-28"));
    log.flush();
    check("perms: created directory is owner only", fs::status(dir).permissions() == fs::perms::owner_all);
}
#endif

static void test_queue_full_writes_dropped_marker() {
    auto dir = fresh_dir("drop");
    UsageLog log([&] { return roomy(dir); }, 2);
    for (int i = 0; i < 5; ++i) log.push(record_on("2026-09-28", i));
    log.start();
    log.flush();
    auto lines = read_lines(dir / "usage-2026-09-28.jsonl");
    check("drop: queued records written", lines.size() == 3);
    check("drop: marker counts dropped records",
          lines.size() == 3 && nlohmann::json::parse(lines[2]) == nlohmann::json{{"dropped", 3}});
}

static void test_queue_byte_budget_drops_large_records() {
    auto dir = fresh_dir("drop_bytes");
    UsageLog log([&] { return roomy(dir); }, 10000, std::chrono::hours(1), std::chrono::minutes(5), 4096);
    for (int i = 0; i < 4; ++i) {
        auto r = record_on("2026-09-28", i);
        r["output"] = std::string(1500, 'x');
        log.push(r);
    }
    log.start();
    log.flush();
    auto lines = read_lines(dir / "usage-2026-09-28.jsonl");
    check("drop bytes: records within the byte budget written", lines.size() == 3);
    check("drop bytes: marker counts records over the budget",
          lines.size() == 3 && nlohmann::json::parse(lines[2]) == nlohmann::json{{"dropped", 2}});
}

static void test_write_failure_disables_log() {
    auto blocker = fresh_dir("fail");
    std::ofstream(blocker) << "not a directory";
    UsageLog log([&] { return roomy(blocker); });
    log.start();
    log.push(record_on("2026-09-28"));
    log.flush();
    check("failure: log disabled", log.failed());
    log.push(record_on("2026-09-28"));
    log.flush();
    check("failure: later pushes are ignored without throwing", log.failed());
    fs::remove(blocker);
}

static void test_write_failure_is_retried() {
    auto blocker = fresh_dir("retry");
    std::ofstream(blocker) << "not a directory";
    UsageLog log([&] { return roomy(blocker); }, 10000, std::chrono::hours(1), std::chrono::milliseconds(20));
    log.start();
    log.push(record_on("2026-09-28"));
    log.flush();
    check("retry: log paused after failure", log.failed());
    fs::remove(blocker);
    for (int i = 0; i < 250 && log.failed(); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(20));
    check("retry: failure clears after the retry interval", !log.failed());
    log.push(record_on("2026-09-28", 1));
    log.flush();
    check("retry: records are written again", read_lines(blocker / "usage-2026-09-28.jsonl").size() == 1);
}

static void test_partial_record_trimmed_before_append() {
    auto dir = fresh_dir("partial");
    fs::create_directories(dir);
    std::ofstream(dir / "usage-2026-09-28.jsonl", std::ios::binary) << "{\"n\":1}\n{\"n\":2,\"tru";
    UsageLog log([&] { return roomy(dir); });
    log.start();
    log.push(record_on("2026-09-28", 3));
    log.flush();
    auto lines = read_lines(dir / "usage-2026-09-28.jsonl");
    bool all_parse = true;
    for (const auto& l : lines) all_parse = all_parse && nlohmann::json::accept(l);
    check("partial: incomplete tail removed, new record appended", lines.size() == 2 && all_parse);
    check("partial: earlier record kept", lines.size() == 2 && nlohmann::json::parse(lines[0])["n"] == 1);
}

static void test_tail_without_newline_only_record() {
    auto dir = fresh_dir("partial_only");
    fs::create_directories(dir);
    std::ofstream(dir / "usage-2026-09-28.jsonl", std::ios::binary) << "{\"n\":";
    UsageLog log([&] { return roomy(dir); });
    log.start();
    log.push(record_on("2026-09-28", 4));
    log.flush();
    auto lines = read_lines(dir / "usage-2026-09-28.jsonl");
    check("partial: file holding only half a record starts clean",
          lines.size() == 1 && nlohmann::json::parse(lines[0])["n"] == 4);
}

static void test_complete_tail_without_newline_kept() {
    auto dir = fresh_dir("complete_tail");
    fs::create_directories(dir);
    std::ofstream(dir / "usage-2026-09-28.jsonl", std::ios::binary) << "{\"n\":1}\n{\"n\":2}";
    UsageLog log([&] { return roomy(dir); });
    log.start();
    log.push(record_on("2026-09-28", 3));
    log.flush();
    auto lines = read_lines(dir / "usage-2026-09-28.jsonl");
    bool all_parse = true;
    for (const auto& l : lines) all_parse = all_parse && nlohmann::json::accept(l);
    check("partial: complete last record without newline kept",
          lines.size() == 3 && all_parse && nlohmann::json::parse(lines[1])["n"] == 2 &&
              nlohmann::json::parse(lines[2])["n"] == 3);
}

#ifdef _WIN32
static void test_windows_log_file_owner_only() {
    auto dir = fresh_dir("win_acl");
    UsageLog log([&] { return roomy(dir); });
    log.start();
    log.push(record_on("2026-09-28", 1));
    log.flush();
    auto file = dir / "usage-2026-09-28.jsonl";

    PACL dacl = nullptr;
    PSECURITY_DESCRIPTOR sd = nullptr;
    bool ok = GetNamedSecurityInfoW(file.c_str(), SE_FILE_OBJECT, DACL_SECURITY_INFORMATION, nullptr, nullptr,
                                    &dacl, nullptr, &sd) == ERROR_SUCCESS;
    SECURITY_DESCRIPTOR_CONTROL control = 0;
    DWORD revision = 0;
    bool is_protected = ok && GetSecurityDescriptorControl(sd, &control, &revision) && (control & SE_DACL_PROTECTED);

    bool only_me = false;
    HANDLE token = nullptr;
    void* ace = nullptr;
    if (ok && dacl && dacl->AceCount == 1 && GetAce(dacl, 0, &ace) &&
        OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) {
        DWORD len = 0;
        GetTokenInformation(token, TokenUser, nullptr, 0, &len);
        std::vector<BYTE> user(len);
        if (len > 0 && GetTokenInformation(token, TokenUser, user.data(), len, &len)) {
            auto* allowed = static_cast<ACCESS_ALLOWED_ACE*>(ace);
            only_me = allowed->Header.AceType == ACCESS_ALLOWED_ACE_TYPE &&
                      EqualSid(&allowed->SidStart, reinterpret_cast<TOKEN_USER*>(user.data())->User.Sid);
        }
        CloseHandle(token);
    }
    if (sd) LocalFree(sd);
    check("windows acl: log file does not inherit folder access", is_protected);
    check("windows acl: only the server's user is granted access", only_me);
    check("windows acl: record written", read_lines(file).size() == 1);
}
#endif

#ifndef _WIN32
static std::string read_all(const fs::path& file) {
    std::ifstream in(file, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

static void test_symlinked_log_file_refused() {
    auto dir = fresh_dir("symlink");
    auto outside = fresh_dir("symlink_target");
    fs::create_directories(dir);
    fs::create_directories(outside);
    const std::string original = "not a usage log, and no newline at the end";
    std::ofstream(outside / "target", std::ios::binary) << original;
    fs::create_symlink(outside / "target", dir / "usage-2026-09-28.jsonl");
    UsageLog log([&] { return roomy(dir); });
    log.start();
    log.push(record_on("2026-09-28", 1));
    log.flush();
    check("unsafe: symlink target neither truncated nor appended to", read_all(outside / "target") == original);
    check("unsafe: symlinked log file pauses the log", log.failed());
}

static void test_hard_linked_log_file_refused() {
    auto dir = fresh_dir("hardlink");
    auto outside = fresh_dir("hardlink_target");
    fs::create_directories(dir);
    fs::create_directories(outside);
    const std::string original = "{\"n\":1}\n";
    std::ofstream(outside / "target", std::ios::binary) << original;
    fs::create_hard_link(outside / "target", dir / "usage-2026-09-28.jsonl");
    UsageLog log([&] { return roomy(dir); });
    log.start();
    log.push(record_on("2026-09-28", 2));
    log.flush();
    check("unsafe: hard-linked file not appended to", read_all(outside / "target") == original);
    check("unsafe: hard-linked log file pauses the log", log.failed());
}

static void test_existing_file_permissions_tightened() {
    auto dir = fresh_dir("perms_file");
    fs::create_directories(dir);
    auto file = dir / "usage-2026-09-28.jsonl";
    std::ofstream(file, std::ios::binary) << "{\"n\":1}\n";
    fs::permissions(file, fs::perms::owner_read | fs::perms::owner_write | fs::perms::group_read |
                              fs::perms::others_read);
    UsageLog log([&] { return roomy(dir); });
    log.start();
    log.push(record_on("2026-09-28", 2));
    log.flush();
    check("perms: existing world-readable log file made owner only",
          fs::status(file).permissions() == (fs::perms::owner_read | fs::perms::owner_write));
    check("perms: existing records kept", read_lines(file).size() == 2);
}

static void test_deleted_log_file_reopened() {
    auto dir = fresh_dir("deleted");
    UsageLog log([&] { return roomy(dir); });
    log.start();
    log.push(record_on("2026-09-28", 1));
    log.flush();
    fs::remove_all(dir);
    log.push(record_on("2026-09-28", 2));
    log.flush();
    auto lines = read_lines(dir / "usage-2026-09-28.jsonl");
    check("deleted: log reopened after its file and directory were removed",
          !log.failed() && lines.size() == 1 && nlohmann::json::parse(lines[0])["n"] == 2);
}
#endif

int main() {
    std::printf("=== RUNNING USAGE LOG C++ TESTS ===\n");
    test_record_format();
    test_record_unreported_tokens();
    test_record_unreported_perf();
    test_record_estimated_abort();
    test_writes_one_line_per_record_into_dated_file();
    test_rolls_over_at_day_boundary();
    test_prunes_oldest_days_over_total_cap();
    test_cap_never_deletes_newest_day();
    test_unlimited_limits_keep_everything();
    test_disk_usage_tracks_files();
    test_prunes_files_older_than_max_days();
    test_prunes_single_expired_file();
    test_idle_worker_applies_retention();
    test_disabled_log_deletes_nothing();
    test_stop_writes_queue_then_drops();
#ifndef _WIN32
    test_existing_directory_keeps_permissions();
    test_created_directory_is_private();
#endif
    test_queue_full_writes_dropped_marker();
    test_queue_byte_budget_drops_large_records();
    test_write_failure_disables_log();
    test_write_failure_is_retried();
    test_partial_record_trimmed_before_append();
    test_tail_without_newline_only_record();
    test_complete_tail_without_newline_kept();
    test_invalid_utf8_does_not_pause_log();
#ifdef _WIN32
    test_windows_log_file_owner_only();
#endif
#ifndef _WIN32
    test_symlinked_log_file_refused();
    test_hard_linked_log_file_refused();
    test_existing_file_permissions_tightened();
    test_deleted_log_file_reopened();
#endif
    std::error_code ec;
    fs::remove_all(test_root(), ec);
    std::printf("=== %s (%d failures) ===\n", g_failures ? "FAILED" : "ALL PASSED", g_failures);
    return g_failures ? 1 : 0;
}
