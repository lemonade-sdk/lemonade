// Real-network check: exercises the parallel path against Hugging Face itself
// (TLS, redirect to the CDN, the xet bridge's real 206 behavior) and verifies
// the result against the LFS sha256 the Hub publishes. Not a CI test: it needs
// the network.
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <string>
#include <vector>
#include <lemon/utils/http_client.h>

using lemon::utils::DownloadOptions;
using lemon::utils::HttpClient;
using lemon::utils::HttpSecurityPolicy;
namespace fs = std::filesystem;

struct Target {
    std::string url;
    size_t size;
    std::string sha256;
};

// Defaults to a small file so the correctness check stays cheap. A larger
// target can be passed on the command line when measuring throughput, where
// per-part slices need to be big enough for parallelism to pay for its
// connection setup.
Target g_target{
    "https://huggingface.co/ggerganov/whisper.cpp/resolve/main/ggml-base.en.bin",
    147964211,
    "a03779c86df3323075f5e796cb2ce5029f00ec8869eee3fdfb897afe36c6d002"};

// Each invocation owns its directory, so two runs never delete each other's files.
struct RunDir {
    fs::path path;
    RunDir() {
        path = fs::temp_directory_path() /
               ("lemon_e2e_" +
                std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
        fs::create_directories(path);
    }
    ~RunDir() {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
};

bool is_sha256(const std::string& value) {
    return value.size() == 64 && value.find_first_not_of("0123456789abcdefABCDEF") == std::string::npos;
}

bool parse_part_list(const std::string& list, std::vector<int>& parts) {
    size_t pos = 0;
    for (;;) {
        const auto comma = list.find(',', pos);
        const std::string field = list.substr(pos, comma == std::string::npos ? std::string::npos
                                                                              : comma - pos);
        if (field.empty() || field.find_first_not_of("0123456789") != std::string::npos ||
            field.size() > 3 || std::stoi(field) < 1) {
            fprintf(stderr, "invalid part count '%s' in '%s'\n", field.c_str(), list.c_str());
            return false;
        }
        parts.push_back(std::stoi(field));
        if (comma == std::string::npos) return true;
        pos = comma + 1;
    }
}

int run(const char* label, int parts, const std::string& out) {
    const std::string url = g_target.url;
    DownloadOptions o;
    o.parallel_parts = parts;
    o.expected_total_bytes = g_target.size;
    o.expected_hash_algorithm = "sha256";
    o.expected_hash = g_target.sha256;
    o.max_retries = 5;
    o.no_progress_timeout = 60;

    const auto t0 = std::chrono::steady_clock::now();
    auto res = HttpClient::download_file(url, out, nullptr, {}, o,
                                         HttpSecurityPolicy::ExternalHttpsOnly);
    const double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();

    const auto size = fs::exists(out) ? fs::file_size(out) : 0;
    printf("%-18s parts=%2d success=%d parts_used=%2d size=%llu  %.1fs  %.1f MB/s  hash=%s\n",
           label, parts, (int)res.success, res.max_parts_used, (unsigned long long)size, secs,
           (size / 1e6) / secs, res.success ? "VERIFIED" : "n/a");
    if (!res.success) printf("    error: %s\n", res.error_message.c_str());
    // A fallback to one stream can still match the hash; it is not a parallel transfer.
    if (res.success && parts > 1 && res.max_parts_used < 2) {
        printf("    error: the transfer fell back to a single connection\n");
        return 1;
    }
    return res.success ? 0 : 1;
}

int main(int argc, char** argv) {
    if (argc >= 4) {
        const std::string size(argv[2]);
        if (size.empty() || size.find_first_not_of("0123456789") != std::string::npos ||
            !is_sha256(argv[3])) {
            fprintf(stderr, "usage: %s [URL SIZE SHA256 [PARTS,PARTS,...]]\n", argv[0]);
            return 2;
        }
        g_target = {argv[1], static_cast<size_t>(std::stoull(size)), argv[3]};
        printf("target: %s (%.0f MB)\n", g_target.url.c_str(), g_target.size / 1e6);
    }
    RunDir dir;
    int bad = 0;
    if (argc >= 5) {
        // Ad-hoc sweep: a comma-separated part list, for tuning the per-part floor.
        std::vector<int> sweep;
        if (!parse_part_list(argv[4], sweep)) return 2;
        for (size_t i = 0; i < sweep.size(); ++i) {
            bad += run(("parts=" + std::to_string(sweep[i])).c_str(), sweep[i],
                       (dir.path / ("sweep_" + std::to_string(i) + ".bin")).string());
        }
        printf("\n%s\n", bad == 0 ? "both paths verified against the Hub's sha256" : "FAILURE");
        return bad;
    }
    bad += run("single-stream", 1, (dir.path / "single.bin").string());
    bad += run("parallel x16", 16, (dir.path / "parallel.bin").string());
    printf("\n%s\n", bad == 0 ? "both paths verified against the Hub's sha256" : "FAILURE");
    return bad;
}
