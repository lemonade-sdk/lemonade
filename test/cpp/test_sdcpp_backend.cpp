#include <atomic>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <set>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include <httplib.h>

#include <lemon/backends/sdcpp/sdcpp_server.h>
#include <lemon/utils/http_client.h>
#include <lemon/utils/path_utils.h>

#include "support/test_state_isolation.h"

namespace {

int g_failures = 0;

void check(const char* name, bool ok) {
    std::printf("[%s] %s\n", ok ? "PASS" : "FAIL", name);
    if (!ok) ++g_failures;
}

class FakeSdServer : public lemon::backends::SDServer {
public:
    explicit FakeSdServer(int port) : lemon::backends::SDServer("error", nullptr, nullptr) {
        port_ = port;
        set_state(lemon::ModelState::READY);
    }

    bool is_backend_alive() const override { return true; }
};

constexpr long kGlobalTimeoutSeconds = 1;
constexpr auto kGenerationTime = std::chrono::seconds(3);

struct SlowImageBackend {
    httplib::Server server;
    std::thread thread;
    int port = 0;

    SlowImageBackend() {
        auto generate = [](const httplib::Request&, httplib::Response& res) {
            std::this_thread::sleep_for(kGenerationTime);
            res.set_content(R"({"created":1,"data":[{"b64_json":"AAAA"}]})", "application/json");
        };
        server.Post("/v1/images/generations", generate);
        server.Post("/v1/images/edits", generate);
        port = server.bind_to_any_port("127.0.0.1");
        thread = std::thread([this] { server.listen_after_bind(); });
        server.wait_until_ready();
    }

    ~SlowImageBackend() {
        server.stop();
        thread.join();
    }
};

bool has_image(const lemon::json& result) {
    return !result.contains("error") && result.contains("data") && result["data"].is_array() &&
           result["data"].size() == 1;
}

void test_image_requests_outlive_the_global_timeout() {
    const long previous_timeout = lemon::utils::HttpClient::legacy_global_timeout_seconds();
    lemon::utils::HttpClient::set_legacy_global_timeout_seconds(kGlobalTimeoutSeconds);
    {
        SlowImageBackend backend;
        FakeSdServer sd(backend.port);
        check("generations: the image comes back after the global timeout",
              has_image(sd.image_generations({{"prompt", "a lemon"}})));
        check("edits: the image comes back after the global timeout",
              has_image(sd.image_edits({{"prompt", "a lemon"}})));
        check("variations: the image comes back after the global timeout",
              has_image(sd.image_variations(lemon::json::object())));
    }
    lemon::utils::HttpClient::set_legacy_global_timeout_seconds(previous_timeout);
}

// Answers each poll with the next of `reports` while generating, then the finished clip.
struct ProgressBackend {
    httplib::Server server;
    std::thread thread;
    std::atomic<int> polls{0};
    std::vector<std::string> reports;
    int port = 0;

    explicit ProgressBackend(std::vector<std::string> generating) : reports(std::move(generating)) {
        server.Post("/sdcpp/v1/vid_gen", [](const httplib::Request&, httplib::Response& res) {
            res.status = 202;
            res.set_content(R"({"id":"j1","poll_url":"/sdcpp/v1/jobs/j1"})", "application/json");
        });
        server.Get("/sdcpp/v1/jobs/j1", [this](const httplib::Request&, httplib::Response& res) {
            const int poll = polls++;
            if (poll < static_cast<int>(reports.size())) {
                res.set_content(reports[poll], "application/json");
                return;
            }
            res.set_content(
                R"({"id":"j1","status":"completed","error":null,"result":{"b64_json":"AAAA"}})",
                "application/json");
        });
        port = server.bind_to_any_port("127.0.0.1");
        thread = std::thread([this] { server.listen_after_bind(); });
        server.wait_until_ready();
    }

    ~ProgressBackend() {
        server.stop();
        thread.join();
    }
};

// Answers the first failing_polls polls with a 500, then reports the clip done.
struct FakeBackend {
    httplib::Server server;
    std::thread thread;
    std::atomic<int> submits{0};
    std::atomic<int> polls{0};
    std::mutex body_mutex;
    std::string last_body;
    int port = 0;

    explicit FakeBackend(int failing_polls) {
        server.Post("/sdcpp/v1/vid_gen", [this](const httplib::Request& req, httplib::Response& res) {
            ++submits;
            {
                std::lock_guard<std::mutex> lock(body_mutex);
                last_body = req.body;
            }
            res.status = 202;
            res.set_content(R"({"id":"j1","poll_url":"/sdcpp/v1/jobs/j1"})", "application/json");
        });
        server.Get("/sdcpp/v1/jobs/j1", [this, failing_polls](const httplib::Request&,
                                                              httplib::Response& res) {
            if (++polls <= failing_polls) {
                res.status = 500;
                res.set_content(R"({"error":"busy"})", "application/json");
                return;
            }
            res.set_content(
                R"({"id":"j1","status":"completed","error":null,"result":{"b64_json":"AAAA"}})",
                "application/json");
        });
        port = server.bind_to_any_port("127.0.0.1");
        thread = std::thread([this] { server.listen_after_bind(); });
        server.wait_until_ready();
    }

    ~FakeBackend() {
        server.stop();
        thread.join();
    }
};

// Accepts the clip, then never answers a poll or a cancel until released.
struct StalledBackend {
    httplib::Server server;
    std::thread thread;
    std::atomic<bool> released{false};
    std::atomic<int> cancels{0};
    int port = 0;

    StalledBackend() {
        server.Post("/sdcpp/v1/vid_gen", [](const httplib::Request&, httplib::Response& res) {
            res.status = 202;
            res.set_content(R"({"id":"j1","poll_url":"/sdcpp/v1/jobs/j1"})", "application/json");
        });
        server.Get("/sdcpp/v1/jobs/j1", [this](const httplib::Request&, httplib::Response& res) {
            stall();
            res.set_content(R"({"id":"j1","status":"generating","error":null})",
                            "application/json");
        });
        server.Post("/sdcpp/v1/jobs/j1/cancel", [this](const httplib::Request&,
                                                       httplib::Response& res) {
            ++cancels;
            stall();
            res.set_content(R"({"id":"j1","status":"cancelled"})", "application/json");
        });
        port = server.bind_to_any_port("127.0.0.1");
        thread = std::thread([this] { server.listen_after_bind(); });
        server.wait_until_ready();
    }

    void stall() {
        while (!released) std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }

    ~StalledBackend() {
        released = true;
        server.stop();
        thread.join();
    }
};

// Never answers the clip submission until released.
struct StalledSubmitBackend {
    httplib::Server server;
    std::thread thread;
    std::atomic<bool> released{false};
    std::atomic<int> submits{0};
    int port = 0;

    StalledSubmitBackend() {
        server.Post("/sdcpp/v1/vid_gen", [this](const httplib::Request&, httplib::Response& res) {
            ++submits;
            while (!released) std::this_thread::sleep_for(std::chrono::milliseconds(20));
            res.status = 202;
            res.set_content(R"({"id":"j1","poll_url":"/sdcpp/v1/jobs/j1"})", "application/json");
        });
        port = server.bind_to_any_port("127.0.0.1");
        thread = std::thread([this] { server.listen_after_bind(); });
        server.wait_until_ready();
    }

    ~StalledSubmitBackend() {
        released = true;
        server.stop();
        thread.join();
    }
};

lemon::json request() {
    return {{"prompt", "a kite"}, {"width", 480}, {"height", 272}, {"video_frames", 17}};
}

void test_a_few_failed_polls_are_tolerated() {
    FakeBackend backend(2);
    FakeSdServer sd(backend.port);
    auto req = request();
    req["image"] = "aW1hZ2U=";
    const lemon::json result = sd.video_generations(req);
    check("failed polls: two in a row do not fail the video", !result.contains("error"));
    check("failed polls: the clip still comes back", result.value("b64_json", "") == "AAAA");
    std::lock_guard<std::mutex> lock(backend.body_mutex);
    check("image conditioning: start image maps to init_image",
          lemon::json::parse(backend.last_body).value("init_image", "") == "aW1hZ2U=");
}

void test_progress_is_reported() {
    ProgressBackend backend({
        R"({"id":"j1","status":"generating","error":null,"progress":{"stage":"conditioning","detail":"positive_prompt","pass":0,"completed":null,"total":null,"unit":null}})",
        R"({"id":"j1","status":"generating","error":null,"progress":{"stage":"sampling","detail":"","pass":1,"completed":3,"total":8,"unit":"steps"}})",
        R"({"id":"j1","status":"generating","error":null,"progress":{"stage":7,"completed":"many"}})",
        R"({"id":"j1","status":"generating","error":null})",
    });
    FakeSdServer sd(backend.port);
    std::vector<lemon::json> seen;
    const lemon::json result = sd.video_generations(request(), nullptr,
                                                    [&](const lemon::json& p) { seen.push_back(p); });
    check("progress: the clip still comes back", result.value("b64_json", "") == "AAAA");
    check("progress: one report per poll that carries one", seen.size() == 3);
    check("progress: an uncounted stage has null counts",
          seen.size() > 0 && seen[0] == lemon::json({{"stage", "conditioning"}, {"completed", nullptr}, {"total", nullptr}}));
    check("progress: sampling steps are passed on",
          seen.size() > 1 && seen[1] == lemon::json({{"stage", "sampling"}, {"completed", 3}, {"total", 8}}));
    check("progress: malformed fields become empty, not an error",
          seen.size() > 2 && seen[2] == lemon::json({{"stage", ""}, {"completed", nullptr}, {"total", nullptr}}));
}

void test_persistent_failed_polls_give_up() {
    FakeBackend backend(1000);
    FakeSdServer sd(backend.port);
    const lemon::json result = sd.video_generations(request());
    check("failed polls: persistent failures fail the video", result.contains("error"));
    check("failed polls: it gives up after five", backend.polls.load() == 5);
}

void test_cancel_before_submit_skips_the_backend() {
    FakeBackend backend(0);
    FakeSdServer sd(backend.port);
    std::atomic<bool> cancel{true};
    const lemon::json result = sd.video_generations(request(), &cancel);
    check("early cancel: the video is canceled", result.contains("error"));
    check("early cancel: sd-server never sees the clip", backend.submits.load() == 0);
}

void test_cancel_is_not_held_by_a_stalled_backend() {
    StalledBackend backend;
    FakeSdServer sd(backend.port);
    std::atomic<bool> cancel{false};
    std::thread canceler([&cancel] {
        std::this_thread::sleep_for(std::chrono::seconds(1));
        cancel = true;
    });
    const auto start = std::chrono::steady_clock::now();
    const lemon::json result = sd.video_generations(request(), &cancel);
    const auto elapsed = std::chrono::steady_clock::now() - start;
    canceler.join();
    check("stalled backend: the video is canceled", result.contains("error"));
    check("stalled backend: the cancel was sent", backend.cancels.load() == 1);
    check("stalled backend: one poll and one cancel timeout, not the 300 s default",
          elapsed < std::chrono::seconds(20));
}

void test_cancel_is_not_held_by_a_stalled_submit() {
    StalledSubmitBackend backend;
    FakeSdServer sd(backend.port);
    std::atomic<bool> cancel{false};
    std::thread canceler([&cancel] {
        std::this_thread::sleep_for(std::chrono::seconds(1));
        cancel = true;
    });
    const auto start = std::chrono::steady_clock::now();
    const lemon::json result = sd.video_generations(request(), &cancel);
    const auto elapsed = std::chrono::steady_clock::now() - start;
    canceler.join();
    check("stalled submit: sd-server got the clip", backend.submits.load() == 1);
    check("stalled submit: the video is canceled",
          result.contains("error") && result.dump().find("canceled") != std::string::npos);
    check("stalled submit: the cancel is not held by the 300 s default",
          elapsed < std::chrono::seconds(20));
}

lemon::json submitted_seed(lemon::json req) {
    FakeBackend backend(0);
    FakeSdServer sd(backend.port);
    sd.video_generations(req);
    std::lock_guard<std::mutex> lock(backend.body_mutex);
    return lemon::json::parse(backend.last_body).value("seed", lemon::json());
}

void test_negative_seed_becomes_random() {
    lemon::json req = request();
    req["seed"] = 7;
    check("seed: a fixed seed is passed through", submitted_seed(req) == 7);
    req["seed"] = -1;
    const lemon::json first = submitted_seed(req);
    check("seed: -1 becomes a concrete seed", first.is_number_integer() && first.get<int>() >= 0);
    bool varies = false;
    for (int i = 0; i < 5 && !varies; ++i) varies = submitted_seed(req) != first;
    check("seed: -1 gives a different seed across clips", varies);
}


using Args = std::vector<std::string>;

std::string touch(const std::filesystem::path& dir, const std::string& name) {
    const std::filesystem::path file = dir / name;
    std::ofstream(file) << "x";
    return lemon::utils::path_to_utf8(file);
}

bool throws_naming(const lemon::ModelInfo& info, const std::string& role) {
    try {
        lemon::backends::sdcpp_component_args(info, {});
    } catch (const std::runtime_error& e) {
        return std::string(e.what()).find("'" + role + "'") != std::string::npos;
    }
    return false;
}

void test_component_checkpoints_become_flags() {
    const std::filesystem::path dir = lemon::test::make_scratch_dir("sdcpp-components");
    lemon::ModelInfo info;
    info.checkpoints = {{"main", "org/repo:main.gguf"}, {"vae", "org/repo:vae.safetensors"}};
    check("components: a model with none adds no flag",
          lemon::backends::sdcpp_component_args(info, {}).empty());

    const std::string high_noise = touch(dir, "high_noise.gguf");
    const std::string clip_vision = touch(dir, "clip_vision.safetensors");
    const std::string llm_vision = touch(dir, "llm_vision.safetensors");
    const std::string connectors = touch(dir, "connectors.safetensors");
    const std::string audio_vae = touch(dir, "audio_vae.safetensors");
    const std::string audio_encoder = touch(dir, "audio_encoder.safetensors");
    for (const auto& [role, path] : std::vector<std::pair<std::string, std::string>>{
             {"high_noise_diffusion_model", high_noise}, {"clip_vision", clip_vision},
             {"llm_vision", llm_vision}, {"embeddings_connectors", connectors},
             {"audio_vae", audio_vae}, {"audio_encoder", audio_encoder}}) {
        info.checkpoints[role] = "org/repo:" + role;
        info.resolved_paths[role] = path;
    }
    check("components: each role reaches sd-server with its own flag",
          lemon::backends::sdcpp_component_args(info, {}) ==
              Args{"--high-noise-diffusion-model", high_noise, "--clip_vision", clip_vision,
                   "--llm_vision", llm_vision, "--embeddings-connectors", connectors,
                   "--audio-vae", audio_vae, "--audio-encoder", audio_encoder});

    const Args without_user_flags =
        lemon::backends::sdcpp_component_args(info, {"--audio-vae", "--clip_vision"});
    check("components: a flag set in sdcpp_args is left to the user",
          without_user_flags == Args{"--high-noise-diffusion-model", high_noise, "--llm_vision", llm_vision,
                                     "--embeddings-connectors", connectors, "--audio-encoder", audio_encoder});

    lemon::ModelInfo missing;
    missing.checkpoints = {{"main", "org/repo:main.gguf"}, {"audio_vae", "org/repo:audio_vae.safetensors"}};
    check("components: a declared role with no file fails and names the role",
          throws_naming(missing, "audio_vae"));
    missing.resolved_paths["audio_vae"] = lemon::utils::path_to_utf8(dir / "absent.safetensors");
    check("components: a declared role whose file is gone fails and names the role",
          throws_naming(missing, "audio_vae"));
    check("components: the user's own flag replaces a missing file",
          lemon::backends::sdcpp_component_args(missing, {"--audio-vae"}).empty());
}

} // namespace

int main() {
    test_a_few_failed_polls_are_tolerated();
    test_progress_is_reported();
    test_persistent_failed_polls_give_up();
    test_cancel_before_submit_skips_the_backend();
    test_cancel_is_not_held_by_a_stalled_backend();
    test_cancel_is_not_held_by_a_stalled_submit();
    test_negative_seed_becomes_random();
    test_image_requests_outlive_the_global_timeout();
    test_component_checkpoints_become_flags();
    if (g_failures) {
        std::printf("%d FAILURE(S)\n", g_failures);
        return 1;
    }
    std::printf("ALL PASS (0 failures)\n");
    return 0;
}
