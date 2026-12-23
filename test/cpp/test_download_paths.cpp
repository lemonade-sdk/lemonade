#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>
#include <thread>

#include <httplib.h>

#include <lemon/utils/http_client.h>
#include <lemon/utils/path_utils.h>

namespace fs = std::filesystem;
using namespace lemon::utils;

namespace {

void check(bool ok, const std::string& description) {
    if (!ok) throw std::runtime_error(description);
    std::cout << "[PASS] " << description << '\n';
}

void check_download(const std::string& url, const fs::path& path, bool resume,
                    const std::atomic<int>& requests, const std::atomic<int>& ranges) {
    const auto output = path.generic_u8string();
    const auto target = download_io_path(output);
    const auto partial = download_io_path(output + ".partial");
    fs::create_directories(target.parent_path());
    if (resume) std::ofstream(partial, std::ios::binary) << "a";

    DownloadOptions options;
    options.max_retries = 0;
    options.expected_hash = "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad";
    auto pull = [&] {
        return HttpClient::download_file(url, output, nullptr, {}, options,
                                         HttpSecurityPolicy::TrustedLoopback);
    };
    const int before = requests.load();
    const int range_count = ranges.load();
    auto result = pull();
    check(result.success, "download at length " + std::to_string(path.native().size() + 8) +
                          " " + result.error_message);
    check(ranges == range_count + (resume ? 1 : 0), "correct resume offset");
    std::ifstream in(target, std::ios::binary);
    std::string contents;
    in >> contents;
    check(contents == "abc" && !fs::exists(partial), "verified content finalized");
    in.close();
    check(pull().success && requests == before + 1, "verified file reused");
    fs::remove(target);
}

} // namespace

int main() {
    std::atomic<int> requests{0}, ranges{0};
    httplib::Server server;
    server.Get("/model", [&](const httplib::Request& req, httplib::Response& res) {
        ++requests;
        if (req.get_header_value("Range") == "bytes=1-") ++ranges;
        res.set_content("abc", "application/octet-stream");
    });
    const int port = server.bind_to_any_port("127.0.0.1");
    if (port <= 0) return 1;
    std::thread worker([&] { server.listen_after_bind(); });
    server.wait_until_ready();
    const std::string url = "http://127.0.0.1:" + std::to_string(port) + "/model";
    const auto root = fs::temp_directory_path() /
        ("lemon-pull-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    int status = 0;
    try {
        check(fs::create_directory(root), "isolated cache");
        check_download(url, root / "short.bin", false, requests, ranges);
        const std::string flux1 =
            "dd_metastate_Flux_Transformer_modelsingle_transformer_blocks.0normnormLayerNormalization.ddbundle";
        const std::string flux2 =
            "dd_metastate_Flux_Transformer_transformersingle_transformer_blocks.0normLayerNormalization.ddbundle";
        auto dir = root / fs::u8path(u8"\u6a21\u578b") / "transformer/dynamic/dd";
        while ((dir / flux1).native().size() < 252) dir /= "long";
        check_download(url, dir / flux1, false, requests, ranges);
        while ((dir / flux2).native().size() < 500) dir /= std::string(60, 'd');
        check_download(url, dir / flux2, true, requests, ranges);
#ifdef _WIN32
        const auto unc = download_io_path("//server/share/" + std::string(140, 'a') +
                                          "/./" + std::string(140, 'b'));
        check(unc.native().rfind(L"\\\\?\\UNC\\server\\share\\", 0) == 0 &&
              unc.native().find(L"\\.\\") == std::wstring::npos, "normalized UNC path");
        check(download_io_path(path_to_utf8(unc)) == unc, "extended prefix is idempotent");
        DownloadOptions options;
        options.max_retries = 1;
        options.initial_retry_delay_ms = 1;
        auto failure = HttpClient::download_file(url, path_to_utf8(root / "missing" / "file"),
                                                 nullptr, {}, options, HttpSecurityPolicy::TrustedLoopback);
        check(!failure.success && failure.permanent &&
              failure.error_message.find("Windows error") != std::string::npos,
              "missing directory is a terminal local error");
#endif
        while (dir != root) {
            fs::remove(download_io_path(path_to_utf8(dir)));
            dir = dir.parent_path();
        }
        fs::remove(root);
    } catch (const std::exception& e) {
        std::cerr << "[FAIL] " << e.what() << '\n';
        status = 1;
    }
    server.stop();
    worker.join();
    return status;
}
