// Image generation and editing run through TheNoise's backend job API, the same
// flow video already used: submit, poll, cancel, wait for a terminal state, then
// read the encoded image from the job's content route.
//
// The point of the job flow is that a job-service interrupt reaches the
// renderer. A synchronous /text2image request can only be abandoned, leaving
// TheNoise rendering an image nobody waits for; the next request then queues
// behind that orphan and can time out. These tests drive the real
// TheNoiseServer against an in-process backend that keeps rendering until it is
// told to stop.
#include <atomic>
#include <chrono>
#include <cstdio>
#include <mutex>
#include <string>
#include <thread>

#include <httplib.h>

#include <lemon/backends/thenoise/thenoise_server.h>
#include <lemon/utils/json_utils.h>

namespace {
using lemon::json;
int failures = 0;
void check(const char* name, bool ok) {
    std::printf("[%s] %s\n", ok ? "PASS" : "FAIL", name);
    if (!ok) ++failures;
}

class FakeTheNoise : public lemon::backends::TheNoiseServer {
public:
    explicit FakeTheNoise(int port) : TheNoiseServer("error", nullptr, nullptr) {
        port_ = port;
        set_state(lemon::ModelState::READY);
    }
    bool is_backend_alive() const override { return true; }
    void options(const json& values) {
        recipe_options_ = lemon::RecipeOptions("thenoise", values);
    }
};

// A 1x1 PNG signature plus a marker, so a byte-level loss anywhere between the
// backend and `b64_json` is visible.
const std::string png_bytes("\x89PNG\r\n\x1a\nfake-image", 18);

struct FakeImageBackend {
    httplib::Server server;
    std::thread thread;
    std::atomic<int> submits{0}, polls{0}, cancels{0}, downloads{0}, after_cancel{0};
    // Keeps reporting "running" for a couple of polls after acknowledging a
    // cancel, the way a real renderer stops at its next step check.
    std::atomic<bool> hold_running{false};
    // 409 when the render finished before the cancel landed.
    std::atomic<bool> complete_on_cancel{false};
    std::atomic<bool> fail_all_polls{false};
    std::atomic<bool> fail_render{false};
    // Set the job-service flag from inside the backend, so the cancel arrives
    // while a render is in flight.
    std::atomic<bool> cancel_when_polled{false};
    std::atomic<bool>* cancel_flag = nullptr;
    std::mutex mutex;
    json last_body;
    std::string last_path;
    int port = 0;

    explicit FakeImageBackend(std::atomic<bool>* flag = nullptr) : cancel_flag(flag) {
        auto submit = [this](const httplib::Request& req, httplib::Response& res) {
            ++submits;
            polls = 0;
            after_cancel = 0;
            {
                std::lock_guard<std::mutex> lock(mutex);
                last_body = json::parse(req.body);
                last_path = req.path;
            }
            res.status = 202;
            res.set_content(
                R"({"id":"job_img","kind":"image","status":"queued","model":"stub","created_at":"2026-01-01T00:00:00Z"})",
                "application/json");
        };
        server.Post("/jobs/text2image", submit);
        server.Post("/jobs/edit", submit);
        server.Get("/jobs/job_img", [this](const httplib::Request&, httplib::Response& res) {
            ++polls;
            if (fail_all_polls) {
                res.status = 503;
                res.set_content("busy", "text/plain");
                return;
            }
            if (hold_running) {
                if (cancels == 0) {
                    if (cancel_when_polled && cancel_flag) cancel_flag->store(true);
                    // Bound a regression: an implementation that never cancels
                    // would otherwise leave this test hanging.
                    if (polls < 60) {
                        res.set_content(R"({"status":"running","progress":{"stage":"sampling"}})",
                                        "application/json");
                        return;
                    }
                } else if (++after_cancel <= 2) {
                    res.set_content(R"({"status":"running","progress":{"stage":"sampling"}})",
                                    "application/json");
                    return;
                }
                if (!complete_on_cancel) {
                    res.set_content(R"({"status":"canceled"})", "application/json");
                    return;
                }
            }
            if (polls < 3) {
                res.set_content(
                    R"({"status":"running","progress":{"stage":"sampling"},"resolved":{"width":64,"height":64}})",
                    "application/json");
                return;
            }
            if (fail_render) {
                res.set_content(
                    R"({"status":"failed","error":"CUDA out of memory","progress":{"stage":"failed"}})",
                    "application/json");
                return;
            }
            res.set_content(
                R"({"status":"completed","mime_type":"image/png","progress":{"stage":"completed"},"resolved":{"width":64,"height":64}})",
                "application/json");
        });
        server.Post("/jobs/job_img/cancel", [this](const httplib::Request&, httplib::Response& res) {
            ++cancels;
            res.status = complete_on_cancel ? 409 : 200;
            res.set_content(R"({"status":"canceling"})", "application/json");
        });
        server.Get("/jobs/job_img/content", [this](const httplib::Request&, httplib::Response& res) {
            ++downloads;
            res.set_content(png_bytes, "image/png");
        });
        port = server.bind_to_any_port("127.0.0.1");
        thread = std::thread([this] { server.listen_after_bind(); });
        server.wait_until_ready();
    }
    ~FakeImageBackend() {
        server.stop();
        thread.join();
    }
    json body() {
        std::lock_guard<std::mutex> lock(mutex);
        return last_body;
    }
    std::string path() {
        std::lock_guard<std::mutex> lock(mutex);
        return last_path;
    }
};

// Today's response shape, which Lemonade's own image tests assert: a `created`
// timestamp and one `b64_json` item per requested image.
void test_success_shape_matches_synchronous_response() {
    FakeImageBackend backend;
    FakeTheNoise model(backend.port);
    const auto result = model.image_generations(
        {{"model", "alias"}, {"prompt", "a cat"}, {"size", "64x64"}, {"n", 1}});

    check("image job is submitted to /jobs/text2image", backend.path() == "/jobs/text2image");
    // The same body the synchronous endpoint used to receive, except that a job
    // serves its own bytes, so `out` asks for the job's shape instead of json.
    check("job body keeps the image fields and asks for the job's own shape",
          backend.body() == json({{"prompt", "a cat"}, {"width", 64}, {"height", 64},
                                  {"steps", 20}, {"guidance_scale", 7.0}, {"out", "png"}}));
    check("response keeps today's shape", result.contains("created") && result.contains("data") &&
          result["data"].is_array() && result["data"].size() == 1);
    check("each item is a b64_json entry backed by the backend's bytes",
          result["data"][0].size() == 1 &&
          lemon::utils::JsonUtils::base64_decode(result["data"][0].value("b64_json", "")) == png_bytes);
    check("a completed job is downloaded once", backend.downloads == 1 && backend.submits == 1);
}

// n > 1 loops the job flow, one job per image, exactly as the synchronous path
// looped one request per image.
void test_multiple_images_loop() {
    FakeImageBackend backend;
    FakeTheNoise model(backend.port);
    const auto result = model.image_generations({{"prompt", "a cat"}, {"n", 3}});
    check("n=3 submits three jobs", backend.submits == 3 && backend.downloads == 3);
    check("n=3 returns three b64_json items", result["data"].size() == 3 &&
          lemon::utils::JsonUtils::base64_decode(result["data"][2].value("b64_json", "")) == png_bytes);
}

void test_edits_use_the_edit_job() {
    FakeImageBackend backend;
    FakeTheNoise model(backend.port);
    const auto result = model.image_edits({{"prompt", "make it blue"},
                                           {"image_files", json::array({{{"data", "cmVm"}}})}});
    check("an edit is submitted to /jobs/edit", backend.path() == "/jobs/edit");
    check("the reference image is carried on the job", backend.body().value("image", "") == "cmVm" &&
          backend.body().value("out", "") == "png");
    check("an edit returns today's shape", result.contains("created") &&
          result["data"].size() == 1 && result["data"][0].contains("b64_json"));
}

// (a) An interrupt returns promptly, but only once the backend is terminal.
// (b) Until then nothing is downloaded and the error tells the job service the
//     backend settled, which is what keeps the model warm instead of freeing it
//     while an orphan is still rendering.
void test_cancel_waits_for_the_backend_to_settle() {
    std::atomic<bool> flag{false};
    FakeImageBackend backend(&flag);
    FakeTheNoise model(backend.port);
    backend.hold_running = true;
    backend.cancel_when_polled = true;
    const auto start = std::chrono::steady_clock::now();
    const auto result = model.image_generations({{"prompt", "a cat"}}, &flag);
    const auto elapsed = std::chrono::steady_clock::now() - start;

    check("a canceled image job returns promptly", elapsed < std::chrono::seconds(5));
    check("the cancel reached the backend exactly once", backend.cancels == 1);
    check("the call returns only after the backend's terminal state", backend.after_cancel == 3);
    check("nothing is downloaded or published for a canceled image",
          backend.downloads == 0 && !result.contains("data"));
    check("a canceled image reports 499 with backend_job_settled",
          result.contains("error") && result["error"].value("status_code", 0) == 499 &&
          result["error"].contains("details") &&
          result["error"]["details"].value("backend_job_settled", false));

    // (c) The backend is idle again: the next request is not queued behind an
    // orphaned render.
    backend.hold_running = false;
    backend.cancel_when_polled = false;
    flag = false;
    const auto next_start = std::chrono::steady_clock::now();
    const auto next = model.image_generations({{"prompt", "another cat"}}, &flag);
    const auto next_elapsed = std::chrono::steady_clock::now() - next_start;
    check("the next image request is not stuck behind the canceled render",
          next.contains("data") && backend.submits == 2 && backend.downloads == 1 &&
          next_elapsed < std::chrono::seconds(5));
}

// A render that finishes before the cancel lands (the backend answers 409) is
// still a settled cancel, and its image must not be handed out.
void test_cancel_racing_completion() {
    std::atomic<bool> flag{false};
    FakeImageBackend backend(&flag);
    FakeTheNoise model(backend.port);
    backend.hold_running = true;
    backend.complete_on_cancel = true;
    backend.cancel_when_polled = true;
    const auto result = model.image_generations({{"prompt", "a cat"}}, &flag);
    check("a 409 cancel is accepted as delivered", backend.cancels == 1);
    check("a completion that won the cancel race is not published",
          !result.contains("data") && result.contains("error") &&
          result["error"]["details"].value("backend_job_settled", false));
}

void test_cancel_before_submit() {
    std::atomic<bool> flag{true};
    FakeImageBackend backend(&flag);
    FakeTheNoise model(backend.port);
    const auto result = model.image_generations({{"prompt", "a cat"}}, &flag);
    check("a pre-submit cancel submits nothing", backend.submits == 0);
    check("a pre-submit cancel is settled", result.contains("error") &&
          result["error"]["details"].value("backend_job_settled", false));
}

// A failed render keeps the same error envelope as the synchronous path and
// never looks like a success.
void test_failed_render_error_envelope() {
    FakeImageBackend backend;
    FakeTheNoise model(backend.port);
    backend.fail_render = true;
    const auto result = model.image_generations({{"prompt", "a cat"}});
    check("a failed render returns an error, not data",
          result.contains("error") && !result.contains("data"));
    check("the failure names the backend and its state",
          result["error"].value("message", "").find("failed") != std::string::npos);
    check("a failed render downloads nothing", backend.downloads == 0);
}

// Losing the job handle must not replay the submission: that would start a
// second render behind the one whose state is unknown.
void test_lost_job_is_not_resubmitted() {
    FakeImageBackend backend;
    FakeTheNoise model(backend.port);
    backend.fail_all_polls = true;
    const auto result = model.image_generations({{"prompt", "a cat"}});
    check("persistent status loss fails without resubmission",
          result.contains("error") && backend.submits == 1 && backend.polls == 3);
}
}  // namespace

int main() {
    test_success_shape_matches_synchronous_response();
    test_multiple_images_loop();
    test_edits_use_the_edit_job();
    test_cancel_waits_for_the_backend_to_settle();
    test_cancel_racing_completion();
    test_cancel_before_submit();
    test_failed_render_error_envelope();
    test_lost_job_is_not_resubmitted();
    return failures ? 1 : 0;
}
