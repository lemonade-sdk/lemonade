#include "lemon/server/video_store.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <limits>
#include <set>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include <nlohmann/json.hpp>

namespace fs = std::filesystem;
namespace store = lemon::video_store;

static int g_failures = 0;

static void check(const char* name, bool ok) {
    std::printf("[%s] %s\n", ok ? "PASS" : "FAIL", name);
    if (!ok) ++g_failures;
}

static void test_file_names() {
    const std::string a = store::new_file_name();
    const std::string b = store::new_file_name();
    check("name: generated names are valid", store::is_valid_file_name(a) && store::is_valid_file_name(b));
    check("name: generated names differ", a != b);

    std::string upper = a;
    upper.back() = 'A';
    for (const std::string& bad : {std::string(), std::string("video-"), std::string("../") + a,
                                   a + "/x", std::string("video-../../../../../../etc/passwd"), upper, a + "0",
                                   a.substr(0, a.size() - 1)}) {
        if (store::is_valid_file_name(bad)) {
            check(("name: rejects " + bad).c_str(), false);
            return;
        }
    }
    check("name: rejects traversal, wrong length and other shapes", true);
}

static void test_write_read() {
    const std::string name = store::new_file_name();
    const std::string bytes("\x1a\x45\xdf\xa3\0clip", 9);
    store::write(name, bytes);
    std::string back;
    check("io: a written clip reads back unchanged", store::read(name, back) && back == bytes);
    check("io: a missing clip does not read", !store::read(store::new_file_name(), back));
    check("io: a written clip exists", store::exists(name));
    check("io: a missing clip does not exist", !store::exists(store::new_file_name()));
    check("io: an invalid name does not read", !store::read("../" + name, back));

    bool threw = false;
    try {
        store::write("../escape", bytes);
    } catch (const std::runtime_error&) {
        threw = true;
    }
    check("io: an invalid name does not write", threw && !fs::exists(store::dir().parent_path() / "escape"));
}

static store::CleanupSnapshot snapshot(std::set<std::string> referenced, std::set<std::string> live_jobs) {
    return store::CleanupSnapshot{std::move(referenced), std::move(live_jobs)};
}

static void sweep(std::set<std::string> referenced, std::set<std::string> live_jobs = {}) {
    store::clean_up([&] { return snapshot(referenced, live_jobs); });
}

static void test_clean_up() {
    const std::string keep = store::new_file_name();
    const std::string drop = store::new_file_name();
    store::write(keep, "keep");
    store::write(drop, "drop");
    { std::ofstream(store::dir() / "notes.txt") << "not a clip"; }

    sweep({keep});
    check("prune: a referenced clip stays", fs::exists(store::dir() / keep));
    check("prune: an unreferenced clip goes", !fs::exists(store::dir() / drop));
    check("prune: a file it did not make stays", fs::exists(store::dir() / "notes.txt"));
}

static void test_reservations() {
    const std::string written = store::new_file_name();
    store::write(written, "taken");
    const std::string preferred = store::new_file_name();
    check("reserve: a free preferred name is kept", store::reserve_file_name(preferred, "job-a") == preferred);
    const std::string second = store::reserve_file_name(preferred, "job-b");
    check("reserve: a reserved name is not handed out again",
          second != preferred && store::is_valid_file_name(second));
    const std::string third = store::reserve_file_name(written, "job-c");
    check("reserve: an existing clip's name is not reused", third != written);
    const std::string fourth = store::reserve_file_name("../escape", "job-d");
    check("reserve: an invalid name is replaced", store::is_valid_file_name(fourth));

    store::write(second, "being published");
    sweep({}, {"job-b"});
    check("reserve: a clip whose job still runs survives a clean-up", fs::exists(store::dir() / second));
    check("reserve: an unreferenced written clip goes", !fs::exists(store::dir() / written));

    sweep({second}, {"job-b"});
    sweep({}, {"job-b"});
    check("reserve: once its job names the clip, the reservation is dropped",
          !fs::exists(store::dir() / second));

    store::write(third, "failed run");
    store::release(third);
    sweep({}, {"job-c"});
    check("reserve: a released name is cleaned up", !fs::exists(store::dir() / third));
    store::release(preferred);
    store::release(fourth);
}

// Reported in review: clean-up A takes its snapshot before a generic job publishes its
// clip, clean-up B sees the clip and drops the reservation, then A sweeps with its older
// snapshot and deletes a clip the job still names. clean_up() takes the snapshot and
// sweeps under one lock, so B can only run before A's snapshot or after A's sweep.
static void test_stale_snapshot_cannot_delete() {
    const std::string clip = store::reserve_file_name(store::new_file_name(), "job-e");
    store::write(clip, "published");
    std::atomic<bool> b_done{false};
    bool b_done_during_a = true;
    std::thread b;
    store::clean_up([&] {
        // A's snapshot predates the job naming the clip.
        b = std::thread([&] {
            sweep({clip}, {"job-e"});
            b_done.store(true);
        });
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        b_done_during_a = b_done.load();
        return snapshot({}, {"job-e"});
    });
    b.join();
    check("stale: a second clean-up waits for the first one's sweep", !b_done_during_a);
    check("stale: the clip survives both clean-ups", fs::exists(store::dir() / clip));
    sweep({clip}, {"job-e"});
    check("stale: and every later clean-up while the job names it", fs::exists(store::dir() / clip));
}

// Reported in review: a job deleted before any clean-up saw its clip left the
// reservation, and the clip, in place until restart.
static void test_reservation_of_deleted_job_is_released() {
    const std::string clip = store::reserve_file_name(store::new_file_name(), "job-f");
    store::write(clip, "orphan");
    sweep({}, {});
    check("orphan: the clip of a deleted job is removed", !fs::exists(store::dir() / clip));
}

static void test_staged_images() {
    using nlohmann::json;
    // Large images survive staging, publication and resume without making
    // persisted job parameters large.
    const std::string encoded(7 * 1024 * 1024, 'A');
    std::string file;
    json params;
    {
        store::StagedImages staged;
        file = staged.stage(encoded);
        sweep({});
        check("input: staging survives a sweep before the job exists", fs::exists(store::dir() / file));
        params = {{"image_file", file}};
        check("input: job parameters stay small", params.dump().size() < 128);
        std::string clip;
        check("input: image names cannot be read as clips", !store::read(file, clip));
    }
    sweep({file}, {"job-image"});
    check("input: published image survives cleanup", fs::exists(store::dir() / file));
    auto request = params;
    check("input: restores the exact image for execution or resume",
          store::restore_image(request).empty() && !request.contains("image_file") &&
              request.value("image", std::string()) == encoded);
    check("input: persisted params are still compact", params.dump().size() < 128);

    for (const json& bad : {json{{"image_file", "../secret"}}, json{{"image_file", 1}},
                            json{{"image_file", store::new_file_name()}},
                            json{{"image_file", file}, {"image", "AAAA"}}}) {
        auto copy = bad;
        check("input: rejects invalid or conflicting references", !store::restore_image(copy).empty());
    }
    sweep({});
    check("input: unreferenced image is removed", !fs::exists(store::dir() / file));
    check("input: missing image fails rather than becoming text-to-video",
          !store::restore_image(params).empty());

    std::string abandoned;
    {
        store::StagedImages staged;
        abandoned = staged.stage("AAAA");
    }
    sweep({});
    check("input: abandoned staging is cleaned up", !fs::exists(store::dir() / abandoned));
}

static void test_normalize_request() {
    using nlohmann::json;
    json request = {{"video_frames", 9.0}, {"fps", 8.0}, {"steps", 20}, {"seed", -1.0}, {"duration", 1.5}};
    check("numbers: integer-valued floats are accepted", store::normalize_request(request).empty());
    check("numbers: 9.0 frames becomes the integer 9",
          request["video_frames"].is_number_integer() && request["video_frames"].get<int>() == 9);
    check("numbers: 8.0 fps becomes the integer 8",
          request["fps"].is_number_integer() && request["fps"].get<int>() == 8);
    check("numbers: -1.0 seed becomes the integer -1",
          request["seed"].is_number_integer() && request["seed"].get<int64_t>() == -1);

    for (const json& bad : {json{{"video_frames", 9.5}}, json{{"video_frames", 0}},
                            json{{"video_frames", 2147483648.0}}, json{{"video_frames", "9"}},
                            json{{"fps", 1000}}, json{{"width", 100000}}, json{{"steps", 1e12}},
                            json{{"duration", -1}}, json{{"duration", 1e9}}, json{{"seed", 1.5}},
                            json{{"cfg_scale", "high"}}, json{{"seed", 9223372036854775808ULL}},
                            json{{"seed", 9223372036854775808.0}}, json{{"seed", 1e19}}}) {
        json copy = bad;
        if (store::normalize_request(copy).empty()) {
            check(("numbers: rejects " + bad.dump()).c_str(), false);
            return;
        }
    }
    check("numbers: rejects fractions, out-of-range values and non-numbers", true);

    json extremes = {{"seed", std::numeric_limits<int64_t>::max()}};
    check("numbers: INT64_MAX is a valid seed",
          store::normalize_request(extremes).empty() &&
              extremes["seed"].get<int64_t>() == std::numeric_limits<int64_t>::max());
    json lowest = {{"seed", -9223372036854775808.0}};
    check("numbers: -2^63 as a float is a valid seed",
          store::normalize_request(lowest).empty() &&
              lowest["seed"].get<int64_t>() == std::numeric_limits<int64_t>::min());

    json absent = {{"prompt", "a cat"}, {"video_frames", nullptr}};
    check("numbers: absent and null fields are left alone", store::normalize_request(absent).empty());

    json image = {{"image", "aW1hZ2U="}};
    check("image: valid base64 accepted", store::normalize_request(image).empty());
    check("image: image-only gets a non-empty prompt", image["prompt"] == "Animate the image.");
    json image_prompt = {{"image", "AAAA"}, {"prompt", "a cat walking"}};
    check("image: explicit prompt is preserved",
          store::normalize_request(image_prompt).empty() && image_prompt["prompt"] == "a cat walking");
    json data_url = {{"image", "data:image/png;base64,AAAA"}};
    check("image: data URL error is explicit",
          store::normalize_request(data_url).find("data URLs are not accepted") != std::string::npos);
    for (const json& bad : {json(""), json("invalid!"), json("a==="), json("AAAA=AAA"),
                            json("../secret"), json(12),
                            json(std::string(store::kMaxImageBase64Bytes + 4, 'A'))}) {
        json request_with_image = {{"image", bad}};
        check("image: invalid or oversized input rejected",
              !store::normalize_request(request_with_image).empty());
    }
}

static void test_references() {
    using nlohmann::json;
    const auto ok = [](json request) { return store::normalize_request(request).empty(); };
    const auto error = [](json request) { return store::normalize_request(request); };
    const json all = {{"prompt", "a cat"},
                      {"references", {{{"media", "AAAA"}, {"role", "first_frame"}},
                                      {{"media", "AAAA"}, {"role", "last_frame"}},
                                      {{"media", "AAAA"}, {"role", "control"}},
                                      {{"media", "AAAA"}},
                                      {{"media", "AAAA"}, {"frame", -1}}}},
                      {"conditioning_strength", 0.5}};
    check("refs: every role together is accepted", ok(all));

    json first_only = {{"references", {{{"media", "AAAA"}, {"role", "first_frame"}}}}};
    check("refs: a first_frame alone gets the image prompt",
          store::normalize_request(first_only).empty() && first_only["prompt"] == "Animate the image.");

    const json two_controls = {{"references", {{{"media", "AAAA"}, {"role", "control"}},
                                               {{"media", "AAAA"}, {"role", "control"}}}}};
    check("refs: one control item at most", error(two_controls).find("one control") != std::string::npos);
    check("refs: image and first_frame are one input",
          !ok({{"image", "AAAA"}, {"references", {{{"media", "AAAA"}, {"role", "first_frame"}}}}}));
    check("refs: conditioning_strength needs a control item",
          !ok({{"conditioning_strength", 1.0}}) &&
              !ok({{"conditioning_strength", 1.0}, {"references", {{{"media", "AAAA"}}}}}));
    check("refs: every role may exceed the start image limit",
          ok({{"references", {{{"media", std::string(store::kMaxImageBase64Bytes + 4, 'A')}}}}}));
    check("refs: an item over the reference limit is refused",
          !ok({{"references", {{{"media", std::string(store::kMaxReferenceBase64Bytes + 4, 'A')},
                                {"role", "control"}}}}}));
    const json last_frame = {{"media", "AAAA"}, {"role", "last_frame"}};
    check("refs: last_frame needs a first frame",
          error({{"references", {last_frame}}}).find("first_frame") != std::string::npos &&
              ok({{"image", "AAAA"}, {"references", {last_frame}}}));
    check("refs: a job expression is left for the engine",
          ok({{"references", {{{"media", "${steps.a.output}"}}}}}));

    json too_many = {{"references", json::array()}};
    for (std::size_t i = 0; i <= store::kMaxReferences; ++i) too_many["references"].push_back({{"media", "AAAA"}});
    for (const json& bad : {json{{"references", "AAAA"}}, json{{"references", json::array()}}, too_many,
                            json{{"references", {"AAAA"}}},
                            json{{"references", {{{"role", "control"}}}}},
                            json{{"references", {{{"media", "AAAA"}, {"role", "mask"}}}}},
                            json{{"references", {{{"media", "AAAA"}, {"kind", "image"}}}}},
                            json{{"references", {{{"media", "AAAA"}, {"role", "first_frame"}, {"frame", 0}}}}},
                            json{{"references", {{{"media", "AAAA"}, {"frame", 1.5}}}}},
                            json{{"references", {{{"media", "AAAA"}, {"frame", store::kMaxVideoFrames}}}}},
                            json{{"references", {{{"media", "AAAA"}, {"frame", UINT64_MAX}}}}},
                            json{{"references", {{{"media", "data:image/png;base64,AAAA"}}}}},
                            json{{"references", {{{"media", "AAAA"}, {"media_file", "x"}}}}},
                            json{{"references", {{{"media_file", "../secret"}}}}},
                            json{{"end_image", "AAAA"}}, json{{"control_video", "AAAA"}},
                            json{{"reference_media", json::array()}},
                            json{{"conditioning_strength", -1},
                                 {"references", {{{"media", "AAAA"}, {"role", "control"}}}}}}) {
        if (ok(bad)) {
            check(("refs: rejects " + bad.dump()).c_str(), false);
            return;
        }
    }
    check("refs: rejects malformed items, unknown roles and server fields", true);

    check("refs: a client media_file is refused",
          !store::reject_server_fields({{"references", {{{"media_file", "video-x.ref.b64"}}}}}).empty() &&
              !store::reject_server_fields({{"image_file", "x"}}).empty() &&
              store::reject_server_fields(all).empty());
    check("refs: a references expression is refused, since it could resolve to a media_file",
          store::reject_server_fields({{"references", "${inputs.refs}"}}).find("job expression") !=
                  std::string::npos &&
              store::reject_server_fields({{"references", {{{"media", "AAAA"}}, "${inputs.ref}"}}})
                      .find("references[1]") != std::string::npos);
    check("refs: a media expression is still left for the engine",
          store::reject_server_fields({{"references", {{{"media", "${steps.a.output}"}}}}}).empty());
}

static void test_model_inputs() {
    using nlohmann::json;
    const std::vector<std::string> t2v = {"video"};
    const std::vector<std::string> i2v = {"video", "image-to-video"};
    const std::vector<std::string> edit = {"video", "video-edit"};
    const std::vector<std::string> ref = {"video", "ref-to-video"};
    const std::vector<std::string> edit_ref = {"video", "video-edit", "ref-to-video"};
    const auto refs = [](const char* role) {
        return json{{"references", {{{"media", "AAAA"}, {"role", role}}}}};
    };
    const auto takes = [](const json& r, const std::vector<std::string>& labels, const char* recipe) {
        return store::check_model_inputs(r, "m", labels, recipe).empty();
    };
    check("gate: text only fits any video model", takes({{"prompt", "x"}}, t2v, "sd-cpp"));
    check("gate: first_frame and last_frame need image-to-video",
          !takes(refs("first_frame"), t2v, "sd-cpp") && takes(refs("first_frame"), i2v, "sd-cpp") &&
              !takes(refs("last_frame"), t2v, "thenoise") && takes(refs("last_frame"), i2v, "thenoise"));
    check("gate: image needs image-to-video", !takes({{"image", "AAAA"}}, t2v, "sd-cpp"));
    check("gate: control needs video-edit, or ref-to-video on TheNoise",
          !takes(refs("control"), i2v, "sd-cpp") && takes(refs("control"), edit, "sd-cpp") &&
              !takes(refs("control"), i2v, "thenoise") && takes(refs("control"), ref, "thenoise"));
    check("gate: a plain reference needs ref-to-video",
          !takes(refs("reference"), edit, "sd-cpp") && takes(refs("reference"), edit_ref, "sd-cpp") &&
              !takes(refs("reference"), i2v, "thenoise") && takes(refs("reference"), ref, "thenoise"));
    json strength = refs("control");
    strength["conditioning_strength"] = 0.5;
    check("gate: conditioning_strength is refused on TheNoise",
          !takes(strength, ref, "thenoise") && takes(strength, edit, "sd-cpp"));
    const json two = {{"references", {{{"media", "AAAA"}}, {{"media", "AAAA"}}}}};
    const json pinned = {{"references", {{{"media", "AAAA"}, {"frame", 0}}}}};
    check("gate: sd-cpp takes one reference, without a frame",
          !takes(two, edit_ref, "sd-cpp") && !takes(pinned, edit_ref, "sd-cpp") && takes(two, ref, "thenoise") &&
              takes(pinned, ref, "thenoise"));
    const std::vector<std::string> all_labels = {"video", "image-to-video", "video-edit", "ref-to-video"};
    json started = refs("reference");
    started["image"] = "AAAA";
    check("gate: sd-cpp takes a reference or a start image, not both",
          !takes(started, all_labels, "sd-cpp") && takes(started, all_labels, "thenoise"));
}

static void test_staged_references() {
    using nlohmann::json;
    const std::string video(store::kMaxImageBase64Bytes + 4, 'A');
    json params = {{"references", {{{"media", "AAAA"}, {"role", "first_frame"}},
                                   {{"media", "BBBB"}, {"role", "last_frame"}},
                                   {{"media", video}, {"role", "control"}},
                                   {{"media", "CCCC"}, {"frame", 4}},
                                   {{"media", "DDDD"}}}}};
    std::set<std::string> files;
    {
        store::StagedImages staged;
        staged.stage_references(params["references"]);
        store::collect_input_files(params, files);
        sweep({});
        check("refs input: staging survives a sweep before the job exists",
              files.size() == 5 && std::all_of(files.begin(), files.end(), [](const std::string& f) {
                  return fs::exists(store::dir() / f);
              }));
        check("refs input: job parameters stay small", params.dump().size() < 1024);
    }
    sweep(files, {"job-refs"});
    check("refs input: a published reference survives cleanup",
          fs::exists(store::dir() / *files.begin()));

    json request = params;
    check("refs input: restored request is still valid", store::normalize_request(request).empty());
    check("refs input: restores into the backend fields",
          store::restore_references(request).empty() && !request.contains("references") &&
              request["image"] == "AAAA" && request["end_image"] == "BBBB" && request["control_video"] == video &&
              request["reference_media"] ==
                  json::array({{{"media", "CCCC"}, {"frame", 4}}, {{"media", "DDDD"}}}));

    sweep({});
    json gone = params;
    check("refs input: a missing file fails rather than being dropped",
          store::restore_references(gone).find("missing") != std::string::npos);

    json bad = {{"references", {{{"media", "data:x"}}}}};
    bool threw = false;
    try {
        store::StagedImages staged;
        staged.stage_references(bad["references"]);
    } catch (const std::invalid_argument&) {
        threw = true;
    }
    check("refs input: invalid media is not staged", threw);

    json many = json::array();
    for (std::size_t i = 0; i <= store::kMaxReferences; ++i) many.push_back({{"media", "AAAA"}});
    threw = false;
    try {
        store::StagedImages staged;
        staged.stage_references(many);
    } catch (const std::invalid_argument&) {
        threw = true;
    }
    check("refs input: too many references write no file", threw && many[0].contains("media"));
}

static void test_is_video_job() {
    using nlohmann::json;
    const json video_step = {{"id", "video"}, {"op", "generate_video"}, {"params", json::object()}};
    check("video job: one generate_video step", store::is_video_job({{"steps", {video_step}}}));
    check("video job: a load job is not one",
          !store::is_video_job({{"steps", {{{"id", "a"}, {"op", "load"}}}}}));
    check("video job: a chat job is not one",
          !store::is_video_job({{"steps", {{{"id", "a"}, {"op", "chat"}}}}}));
    check("video job: generate_video among other steps is not one",
          !store::is_video_job({{"steps", {{{"id", "a"}, {"op", "load"}}, video_step}}}));
    check("video job: no steps is not one", !store::is_video_job({{"steps", json::array()}}));
    check("video job: a malformed record is not one", !store::is_video_job(json::array()));
}

static void test_video_status() {
    using nlohmann::json;
    check("status: running passes through",
          store::video_status(json{{"status", "running"}}) == "running");
    check("status: a cancel reads canceled",
          store::video_status(json{{"status", "interrupted"}}) == "canceled");
    check("status: a restart reads failed",
          store::video_status(json{{"status", "interrupted"},
                                   {"error", "server restarted while the job was active"}}) ==
              "failed");
    const auto paused = [](const char* step_status) {
        return json{{"status", "paused"},
                    {"steps", json::array({{{"op", "generate_video"}, {"status", step_status}}})}};
    };
    check("status: paused after the clip was made reads completed",
          store::video_status(paused("completed")) == "completed");
    check("status: paused before the clip reads paused",
          store::video_status(paused("pending")) == "paused");
}

static void test_progress() {
    check("progress: none before a backend reports", store::progress("job-p").is_null());
    store::set_progress("job-p", {{"stage", "sampling"}, {"completed", 3}, {"total", 8}});
    store::set_progress("job-q", {{"stage", "conditioning"}, {"completed", nullptr}, {"total", nullptr}});
    store::set_progress("job-p", {{"stage", "sampling"}, {"completed", 4}, {"total", 8}});
    check("progress: the latest report is kept",
          store::progress("job-p") == nlohmann::json({{"stage", "sampling"}, {"completed", 4}, {"total", 8}}));
    check("progress: each job keeps its own", store::progress("job-q").value("stage", "") == "conditioning");
    store::clear_progress("job-p");
    check("progress: cleared once the job stops", store::progress("job-p").is_null() && !store::progress("job-q").is_null());
    store::set_progress("", {{"stage", "sampling"}});
    check("progress: a job without an id is not recorded", store::progress("").is_null());
    store::clear_progress("job-q");
}

int main() {
    test_file_names();
    test_write_read();
    test_clean_up();
    test_reservations();
    test_stale_snapshot_cannot_delete();
    test_reservation_of_deleted_job_is_released();
    test_staged_images();
    test_normalize_request();
    test_references();
    test_model_inputs();
    test_staged_references();
    test_is_video_job();
    test_video_status();
    test_progress();
    if (g_failures) {
        std::printf("%d FAILURE(S)\n", g_failures);
        return 1;
    }
    std::printf("ALL PASS (0 failures)\n");
    return 0;
}
