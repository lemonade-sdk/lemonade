// Proves the loom recipe's bundle planning, launch, request shaping, readiness,
// install, catalog and cache layout contracts without a GPU, an external network or a
// running loom-serve.

#include "lemon/backend_manager.h"
#include "lemon/backends/backend_ops.h"
#include "lemon/backends/backend_utils.h"
#include "lemon/backends/hf_cache_util.h"
#include "lemon/backends/loom/loom.h"
#include "lemon/backends/loom/loom_bundle.h"
#include "lemon/backends/loom/loom_server.h"
#include "lemon/config_file.h"
#include "lemon/error_types.h"
#include "lemon/models/fetchable_repository.h"
#include "lemon/models/json_catalog.h"
#include "lemon/models/scan_catalog.h"
#include "lemon/router.h"
#include "lemon/runtime_config.h"
#include "lemon/system_info.h"
#include "lemon/utils/http_client.h"
#include "lemon/utils/http_security_policy.h"
#include "lemon/utils/path_utils.h"
#include "lemon/utils/process_manager.h"
#include "lemon/wrapped_server.h"

#include "support/test_state_isolation.h"

#include <httplib.h>
#include <nlohmann/json.hpp>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#ifndef _WIN32
#include <sys/file.h>
#include <unistd.h>
#endif
#ifdef __linux__
#include <csignal>
#endif

namespace lemon {

namespace models {
std::unique_ptr<FetchableRepository> fixture_with_listing(
    const ArtifactRef& ref, std::function<void(RepoListing&)> adjust);
}

struct LoomRouterTestHook {
    static void add_server(Router& router, std::unique_ptr<WrappedServer> server) {
        std::lock_guard<std::mutex> lock(router.load_mutex_);
        router.loaded_servers_.push_back(std::move(server));
    }

    static bool is_loaded(Router& router, const std::string& model_name) {
        std::lock_guard<std::mutex> lock(router.load_mutex_);
        for (const auto& server : router.loaded_servers_) {
            if (server->get_model_name() == model_name) {
                return true;
            }
        }
        return false;
    }
};

}  // namespace lemon

namespace {

namespace fs = std::filesystem;
namespace loom = lemon::backends::loom;
using json = nlohmann::json;
using lemon::backends::LoomServer;

int failures = 0;

void check(const std::string& what, bool ok) {
    std::printf("%s %s\n", ok ? "PASS" : "FAIL", what.c_str());
    if (!ok) ++failures;
}

bool throws_exception(const std::function<void()>& operation) {
    try {
        operation();
    } catch (const std::exception&) {
        return true;
    }
    return false;
}

const json kCard = json::parse(R"({
  "schema_version": 1,
  "model": {"id": "Qwen/Qwen3.6-27B"},
  "programs": {"source": {"inputs": [{"path": "program/prepare.loom", "data": ["weights.loom"]}]}},
  "services": {"chat": {"kind": "text"}},
  "variants": {"gguf": {"services": {"chat": {
    "parameters": {
      "model": {"files": [{"path": "parameter/model.gguf", "format": "gguf",
                           "origin": "@checkpoint/Qwen3.6-27B-Q4_K_M.gguf"}]},
      "draft": {"files": [{"path": "parameter/draft.gguf", "format": "gguf",
                           "origin": "@drafter/Qwen3.6-27B-DFlash-Q4_K_M.gguf"}]}
    },
    "tokenizers": {"text": "tokenizer.json"}
  }}}},
  "presets": {"chat": {"execution": {"context_capacity": 262144, "max_tokens": 4096}}},
  "origins": {
    "checkpoint": {"kind": "hf", "repository": "ggml-org/Qwen3.6-27B-GGUF",
                   "revision": "1132d03976d88e30a09ab0ddbf1531d5e1b46e7c"},
    "drafter": {"kind": "hf", "repository": "Anbeeld/Qwen3.6-27B-DFlash-GGUF",
                "revision": "f14c6b308ee71deb2b2cb47c331e164271968e6b"}
  }
})");

const json kLock = json::parse(R"({
  "schema_version": 2,
  "origins": {
    "checkpoint": {"resolved": {"revision": "1132d03976d88e30a09ab0ddbf1531d5e1b46e7c"}},
    "drafter": {"resolved": {"revision": "f14c6b308ee71deb2b2cb47c331e164271968e6b"}}
  },
  "files": [
    {"origin": "@checkpoint/Qwen3.6-27B-Q4_K_M.gguf", "size": 19095766304,
     "sha256": "65b753ea835627f7b511143c6ceb976525c7f21f5df8c664bc0a9c23d1c49921"},
    {"origin": "@drafter/Qwen3.6-27B-DFlash-Q4_K_M.gguf", "size": 1033066592,
     "sha256": "9600166778e487031cc711b30c0ec098df91156ec9bfda177185637784935c18"},
    {"origin": "tokenizer.json", "size": 9832586,
     "sha256": "cf360f770fae77c3e5e783bce81eb01aebda1627cdc38736b4a0d30f8c5f4fe7"}
  ]
})");

void check_bundle_plan() {
    const loom::BundlePlan plan = loom::plan_bundle(kCard, kLock);
    check("Plan carries the card's model id", plan.model_id == "Qwen/Qwen3.6-27B");
    check("Plan lists one file per pinned parameter", plan.origin_files.size() == 2);
    if (plan.origin_files.size() == 2) {
        const auto& model = plan.origin_files[0].path == "parameter/model.gguf"
                                ? plan.origin_files[0]
                                : plan.origin_files[1];
        check("A parameter keeps its card-relative path, repository, revision and file",
              model.path == "parameter/model.gguf" &&
                  model.repository == "ggml-org/Qwen3.6-27B-GGUF" &&
                  model.revision == "1132d03976d88e30a09ab0ddbf1531d5e1b46e7c" &&
                  model.file == "Qwen3.6-27B-Q4_K_M.gguf");
        check("A parameter carries its locked size and digest",
              model.size == 19095766304ull &&
                  model.sha256 ==
                      "65b753ea835627f7b511143c6ceb976525c7f21f5df8c664bc0a9c23d1c49921");
    }
    check("Bundle-local locked files are verified too",
          plan.locked_files.size() == 1 && plan.locked_files[0].path == "tokenizer.json");

    json url_origin = kCard;
    url_origin["origins"]["drafter"]["kind"] = "url";
    check("Non-Hugging-Face origins are rejected",
          throws_exception([&] { (void)loom::plan_bundle(url_origin, kLock); }));

    json missing_digest = kLock;
    missing_digest["files"].erase(1);
    check("A parameter without a locked digest is rejected",
          throws_exception([&] { (void)loom::plan_bundle(kCard, missing_digest); }));

    json escaping = kCard;
    escaping["variants"]["gguf"]["services"]["chat"]["parameters"]["model"]["files"][0]["path"] =
        "../outside.gguf";
    check("A parameter placed outside the card's folder is rejected",
          throws_exception([&] { (void)loom::plan_bundle(escaping, kLock); }));

    json undeclared = kCard;
    undeclared["origins"].erase("drafter");
    check("A parameter naming an undeclared origin is rejected",
          throws_exception([&] { (void)loom::plan_bundle(undeclared, kLock); }));

    check("A card without a model id is rejected",
          throws_exception([&] { (void)loom::plan_bundle(json::object(), kLock); }));
}

void check_paths() {
    check("Nested relative paths are contained", loom::is_contained_relative_path("parameter/x.gguf"));
    for (const std::string path : {"", "/abs", "../x", "a/../b", "a//b", "C:/x", "a\\b", "./x"}) {
        check("Path is rejected: '" + path + "'", !loom::is_contained_relative_path(path));
    }
    check("An org/name repository id is accepted",
          !throws_exception([] { loom::validate_repo_id("loom-fun/unsloth-Qwen3.5-0.8B-loom"); }));
    for (const std::string repo : {"noslash", "a/b/c", "/name", "org/", "org/..", "org/a b"}) {
        check("Repository id is rejected: '" + repo + "'",
              throws_exception([&] { loom::validate_repo_id(repo); }));
    }
}

void check_program_files() {
    json card = kCard;
    card["programs"]["source"]["inputs"].push_back("program/control.loom");
    card["programs"]["source"]["libraries"] = {"program/llm.loom"};
    check("Program sources, their data files and libraries are listed",
          loom::program_files(card) ==
              std::vector<std::string>{"program/prepare.loom", "weights.loom",
                                       "program/control.loom", "program/llm.loom"});
    check("A card without programs lists none", loom::program_files(json::object()).empty());

    json escaping = kCard;
    escaping["programs"]["source"]["inputs"][0]["data"] = {"../weights.loom"};
    check("A program data file outside the card's folder is rejected",
          throws_exception([&] { (void)loom::program_files(escaping); }));
}

void check_launch_contract() {
    const std::string device = "--device=amdgpu://";
    const std::vector<std::string> expected = {
        "--model=/run/model.json",
        "--listen=127.0.0.1:14123",
        device + "?completion_spin_ns=123",
        "--preset=vision-mtp",
        "--memory_bytes=57000000000",
        "--workers=4",
    };
    check("Launch argv binds loopback and appends benign custom flags",
          loom::build_server_argv("/run", 14123, "vision-mtp", {"--memory_bytes=57000000000"},
                                  "--workers=4", "completion_spin_ns=123") == expected);
    check("Launch argv omits an unset preset and serve flags",
          loom::build_server_argv("/run", 1, "", {}, "") ==
              std::vector<std::string>({"--model=/run/model.json", "--listen=127.0.0.1:1", device}));
    check("Serve flags are passed through in order",
          loom::build_server_argv("/run", 1, "", {"--pool_backing=fixed", loom::kPreloadFlag}, "") ==
              std::vector<std::string>({"--model=/run/model.json", "--listen=127.0.0.1:1", device,
                                        "--pool_backing=fixed", "--parameter_mode=preload"}));
    check("A custom device and memory size follow the defaults, so they win",
          loom::build_server_argv("/run", 1, "", {}, "--device=amdgpu://1 --memory_bytes=16gib", "completion_spin_ns=123") ==
              std::vector<std::string>({"--model=/run/model.json", "--listen=127.0.0.1:1", device + "?completion_spin_ns=123",
                                        "--device=amdgpu://1", "--memory_bytes=16gib"}));

    for (const std::string custom : {"--listen=0.0.0.0:80", "--model=other.json",
                                     "--devices=d.json", "--preset=x",
                                     "--flagfile=f", "--listen 0.0.0.0:80"}) {
        check("Reserved custom argument is rejected: " + custom, throws_exception([&] {
                  (void)loom::build_server_argv("/run", 1, "", {}, custom);
              }));
    }
}

void check_device_targets() {
    check("Strix Halo runs the strix-halo build",
          loom::device_target("gfx1151", "110501") == loom::kStrixHaloTarget);
    check("A gfx1201 ISA runs the radeon-r9700 build",
          loom::device_target("gfx1201", "120001") == loom::kRadeonR9700Target);
    check("A Windows R9700 named by family runs the radeon-r9700 build",
          loom::device_target("gfx120X", "AMD Radeon AI PRO R9700") == loom::kRadeonR9700Target);
    check("A gfx1201 ISA with 32 GB runs the radeon-r9700 build",
          loom::device_target("gfx1201", "120001", 31.9) == loom::kRadeonR9700Target);
    check("A gfx1201 ISA with 16 GB runs the gfx1201-16gb build",
          loom::device_target("gfx1201", "120001", 15.9) == loom::kGfx120116gbTarget);
    check("A gfx1201 ISA with 14 GiB is the 16 GB class",
          loom::device_target("gfx1201", "120001", 14.0) == loom::kGfx120116gbTarget);
    check("A gfx1201 ISA with 29.9 GiB (R9700 usable VRAM) runs the radeon-r9700 build",
          loom::device_target("gfx1201", "120001", 29.9) == loom::kRadeonR9700Target);
    check("A gfx1201 ISA with 24 GiB is the 32 GB class",
          loom::device_target("gfx1201", "120001", 24.0) == loom::kRadeonR9700Target);
    check("A gfx1201 ISA below 24 GiB is the 16 GB class",
          loom::device_target("gfx1201", "120001", 23.9) == loom::kGfx120116gbTarget);
    check("A gfx1201 ISA below 14 GiB has no build",
          loom::device_target("gfx1201", "120001", 8.0).empty());
    check("A Windows gfx120X family with 16 GB runs the gfx1201-16gb build",
          loom::device_target("gfx120X", "AMD Radeon RX 9070 XT", 16.0) == loom::kGfx120116gbTarget);
    check("A gfx1200 card has no build", loom::device_target("gfx1200", "120000").empty());
    check("A Windows RX 9060 named by family has no build",
          loom::device_target("gfx120X", "AMD Radeon RX 9060 XT").empty());
    check("Other GPUs have no build", loom::device_target("gfx1100", "110000").empty());

    const json info = json::parse(R"({"devices":{
        "strix-halo":{"gates":{}},
        "radeon-r9700":{"required_bytes":82400000000,"state":"unsupported"}}})");
    check("A gated target is supported", loom::bundle_supports_target(info, loom::kStrixHaloTarget));
    check("A target marked unsupported is refused",
          !loom::bundle_supports_target(info, loom::kRadeonR9700Target));
    check("A GPU the card marks as not a target is refused",
          !loom::bundle_supports_target(json::parse(R"({"devices":{"strix-halo":{"state":"not_a_target"}}})"),
                                        loom::kStrixHaloTarget));
    check("A target the bundle does not list is refused",
          !loom::bundle_supports_target(json::parse(R"({"devices":{"strix-halo":{}}})"),
                                        loom::kRadeonR9700Target));
    check("A bundle without a devices map is left to loom-serve",
          loom::bundle_supports_target(json::object(), loom::kRadeonR9700Target) &&
              loom::bundle_supports_target(json(), loom::kRadeonR9700Target));
}

void check_request_contract() {
    const json disabled = {
        {"model", "Qwen3.6-27B-Loom"},
        {"reasoning_effort", "none"},
        {"chat_template_kwargs", {{"enable_thinking", false}}},
        {"messages", {{{"role", "user"}, {"content", "/no_think\nHello"}}}},
    };
    const json prepared = loom::prepare_chat_request(disabled, "Qwen/Qwen3.6-27B");
    check("Requests address the card's model id", prepared["model"] == "Qwen/Qwen3.6-27B");
    check("Disabled thinking reaches loom-serve as the template switch only",
          prepared["chat_template_kwargs"]["enable_thinking"] == false &&
              !prepared.contains("reasoning_effort") &&
              prepared["messages"][0]["content"] == "Hello");

    const json enabled = {
        {"model", "x"},
        {"reasoning_effort", "none"},
        {"messages", {{{"role", "user"}, {"content", "/no_think\nHello"}}}},
    };
    const json untouched = loom::prepare_chat_request(enabled, "Qwen/Qwen3.6-27B");
    check("Without the template switch the request keeps the user's text and effort",
          untouched["reasoning_effort"] == "none" &&
              untouched["messages"][0]["content"] == "/no_think\nHello");
    const json native = {{"model", "x"}, {"reasoning_effort", "xhigh"},
                         {"messages", {{{"role", "user"}, {"content", "Hello"}}}}};
    const json native_prepared = loom::prepare_chat_request(native, "Qwen/Qwen3.6-27B");
    check("Native granular effort reaches Loom without a template switch",
          native_prepared["reasoning_effort"] == "xhigh" &&
              !native_prepared.contains("chat_template_kwargs") &&
              native_prepared["messages"] == native["messages"]);

    const json raw_response = {{"id", "loom-1"}, {"model", "qwen3.8-27b"}, {"choices", json::array()}};
    check("Response model is normalized to the requested Lemonade model id",
          loom::normalize_chat_response(raw_response, {{"model", "Qwen3.8-27B-Loom"}}, "fallback")["model"] ==
              "Qwen3.8-27B-Loom");
    check("Response model falls back when request omits model",
          loom::normalize_chat_response(raw_response, json::object(), "Qwen3.8-27B-Loom")["model"] ==
              "Qwen3.8-27B-Loom");
    check("Error responses without model stay untouched",
          !loom::normalize_chat_response({{"error", {{"message", "bad"}}}}, {{"model", "Qwen3.8-27B-Loom"}}, "fallback")
               .contains("model"));
}

void check_readiness_contract() {
    const json empty_models = json::parse(R"({"object":"list","data":[]})");
    const json preparing = json::parse(
        R"({"object":"list","data":[{"id":"Qwen/Qwen3.5-0.8B","loom":{"registration":"preparing"}}]})");
    const json failed = json::parse(R"({"object":"list","data":[{"id":"Qwen/Qwen3.5-0.8B",
        "loom":{"registration":"failed","error":{"code":3,"message":"LOWERING/036: rejected"}}}]})");
    const json ready_models =
        json::parse(R"({"object":"list","data":[{"id":"Qwen/Qwen3.5-0.8B"}]})");

    check("A preparing bundle is pending",
          loom::parse_readiness(empty_models, preparing, "Qwen/Qwen3.5-0.8B").state ==
              loom::Readiness::Pending);
    const auto failure = loom::parse_readiness(empty_models, failed, "Qwen/Qwen3.5-0.8B");
    check("A failed registration reports loom-serve's reason",
          failure.state == loom::Readiness::Failed && failure.error == "LOWERING/036: rejected");
    check("A listed model is ready",
          loom::parse_readiness(ready_models, preparing, "Qwen/Qwen3.5-0.8B").state ==
              loom::Readiness::Ready);
    check("Another model's failure does not fail this load",
          loom::parse_readiness(empty_models, failed, "Qwen/Other").state ==
              loom::Readiness::Pending);
    check("Unreachable endpoints are pending",
          loom::parse_readiness(json(), json(), "Qwen/Qwen3.5-0.8B").state ==
              loom::Readiness::Pending);
}

void check_startup_failure_detail() {
    const std::string device_error =
        "runtime/src/iree/hal/drivers/amd/driver.c:146: UNIMPLEMENTED; "
        "[gpu.endpoint_query_info] libamdf API status 0x00000003";
    check("A device error is reported verbatim",
          loom::startup_failure_detail({device_error + "\r", ""}) == device_error);
    check("Only the last four printed lines are kept",
          loom::startup_failure_detail({"a", "  ", "b", "c", "d", "e"}) == "b; c; d; e");
    check("Silent exits give no detail", loom::startup_failure_detail({"", " \r"}).empty());
    check("Long output is cut from the front",
          loom::startup_failure_detail({std::string(1500, 'x')}).size() == 1003);
}

void check_card_metadata() {
    const json info = json::parse(R"({"card":{"memory_bytes":57000000000,"features":{
        "image_input":{"status":"yes"},"tool_calling":{"status":"yes"},
        "thinking":{"status":"yes"},"audio":{"status":"n/a"},
        "speculative_decoding":{"status":"yes","value":{"method":"dflash"}}}}})");
    using Args = std::vector<std::string>;
    const json cards = json::parse(R"({"devices":{
        "strix-halo":{"quick_start":{"preset":"chat","device":"amdgpu://?completion_spin_ns=4294967295",
                                     "args":["--pool_backing=fixed","--parameter_mode=preload"]}},
        "radeon-r9700":{"quick_start":{"preset":"chat-r9700","device":"amdgpu://?completion_spin_ns=4294967295",
                                       "args":["--pool_backing=fixed","--parameter_mode=preload"]}},
        "gfx1201-16gb":{"quick_start":{"preset":null,"device":"amdgpu://",
                                       "args":["--memory_bytes=15000000000","--state_slab_bytes=4mib"]}}}})");
    const loom::QuickStart strix = loom::quick_start(cards, loom::kStrixHaloTarget);
    check("A GPU serves the preset, device query and flags its card records",
          strix.preset == "chat" && strix.device_query == "completion_spin_ns=4294967295" &&
              strix.args == Args({"--pool_backing=fixed", "--parameter_mode=preload"}));
    const Args elastic_args = {"--pool_backing=elastic", "--memory_prewarm_bytes=8gib"};
    json elastic_card = cards;
    elastic_card["devices"]["strix-halo"]["quick_start"]["args"] = elastic_args;
    const auto elastic = loom::quick_start(elastic_card, loom::kStrixHaloTarget);
    check("An elastic pool preserves its recorded prewarm size",
          loom::serve_args(elastic, false, "") == elastic_args);
    check("Custom fixed backing drops the recorded elastic pool and prewarm",
          loom::serve_args(elastic, true, "--pool_backing=fixed").empty());
    check("A custom memory limit drops the recorded prewarm",
          loom::serve_args(elastic, true, "--memory_bytes=4gib").empty());
    check("A final elastic backing keeps the recorded prewarm",
          loom::serve_args(elastic, true, "--pool_backing=fixed --pool_backing=elastic") == elastic_args);
    check("A final fixed backing drops the recorded prewarm",
          loom::serve_args(elastic, true, "--pool_backing=elastic --pool_backing=fixed").empty());
    check("The R9700 serves its own recorded preset",
          loom::quick_start(cards, loom::kRadeonR9700Target).preset == "chat-r9700");
    const loom::QuickStart gfx1201 = loom::quick_start(cards, loom::kGfx120116gbTarget);
    check("A card without a preset or device query leaves both empty",
          gfx1201.preset.empty() && gfx1201.device_query.empty());
    check("Recorded flags are served as they are where the host preloads",
          loom::serve_args(strix, true, "") == Args({"--pool_backing=fixed", "--parameter_mode=preload"}));
    check("No preload where the host has no memlock problem",
          loom::serve_args(strix, false, "") == Args({"--pool_backing=fixed"}));
    check("A custom size drops the recorded fixed pool",
          loom::serve_args(strix, true, "--memory_bytes=16gib") ==
              Args({"--parameter_mode=preload"}));
    check("A size the user asks for replaces the recorded one",
          loom::serve_args(gfx1201, true, "--memory_bytes 8gib") == Args({"--state_slab_bytes=4mib"}));
    check("Custom fixed backing drops the recorded limit but keeps slab sizing",
          loom::serve_args(gfx1201, true, "--pool_backing=fixed") == Args({"--state_slab_bytes=4mib"}));
    check("Other custom flags keep the recorded size",
          loom::serve_args(gfx1201, true, "--workers=4") == gfx1201.args);
    check("Preload is not added when the card omits it",
          loom::serve_args(gfx1201, true, "") == gfx1201.args);
    check("A bundle reports whether it records a Quick start for a GPU",
          loom::records_quick_start(cards, loom::kStrixHaloTarget) &&
              !loom::records_quick_start(cards, "gfx1150") &&
              !loom::records_quick_start(json::object(), loom::kStrixHaloTarget) &&
              !loom::records_quick_start(json(), loom::kStrixHaloTarget));
    check("A GPU without a recorded Quick start is refused",
          throws_exception([&] { (void)loom::quick_start(cards, "gfx1150"); }) &&
              throws_exception([&] { (void)loom::quick_start(json::object(), loom::kStrixHaloTarget); }));
    for (const std::string bad :
         {"\"--listen=0.0.0.0:18080\"", "\"--model=other.json\"", "\"--device=amdgpu://1\"",
          "\"--devices=d.json\"", "\"--flagfile=f\"", "\"--preset=x\"", "\"--listen\"",
          "\"0.0.0.0:80\"", "\"--memory_bytes=\"", "\"--memory_bytes=1 --listen=0.0.0.0:1\"", "1"}) {
        const json info_with_bad = json::parse(
            R"({"devices":{"strix-halo":{"quick_start":{"preset":"chat","device":"amdgpu://","args":["--memory_bytes=1",)" +
            bad + "]}}}}");
        check("A recorded serve argument outside the allowlist is rejected: " + bad,
              throws_exception([&] { (void)loom::quick_start(info_with_bad, loom::kStrixHaloTarget); }));
    }
    for (const std::string bad : {R"("device":"file:///x","preset":"chat")", R"("device":"amdgpu://?a=1 --listen","preset":"chat")",
                                  R"("device":"amdgpu://","preset":"a b")", R"("device":"amdgpu://","preset":1)"}) {
        const json info_with_bad = json::parse(
            R"({"devices":{"strix-halo":{"quick_start":{)" + bad + R"(,"args":[]}}}})");
        check("A recorded device or preset outside the allowlist is rejected: " + bad,
              throws_exception([&] { (void)loom::quick_start(info_with_bad, loom::kStrixHaloTarget); }));
    }
    json r9700_card = kCard;
    r9700_card["presets"]["chat-r9700"] = {{"execution", {{"context_capacity", 131072}, {"max_tokens", 8192}}}};
    r9700_card["presets"]["chat-16gb"] = {{"execution", {{"context_capacity", 65536}, {"max_tokens", 2048}}}};
    const auto strix_limits = loom::preset_limits(r9700_card, strix.preset);
    check("Strix Halo reads the base preset's context capacity and max tokens",
          strix_limits.context_capacity == 262144 && strix_limits.max_tokens == 4096);
    const auto r9700_limits = loom::preset_limits(r9700_card, loom::quick_start(cards, loom::kRadeonR9700Target).preset);
    check("R9700 reads the -r9700 preset's context capacity and max tokens",
          r9700_limits.context_capacity == 131072 && r9700_limits.max_tokens == 8192);
    const auto gfx16_limits = loom::preset_limits(r9700_card, "chat-16gb");
    check("16 GB class reads the -16gb preset's context capacity and max tokens",
          gfx16_limits.context_capacity == 65536 && gfx16_limits.max_tokens == 2048);

    json vision_card = kCard;
    vision_card["presets"] = {
        {"vision", {{"execution", {{"context_capacity", 262144}, {"max_tokens", 4096}}}}},
        {"vision-r9700", {{"execution", {{"context_capacity", 131072}, {"max_tokens", 4096}}}}},
        {"vision-16gb", {{"execution", {{"context_capacity", 32768}, {"max_tokens", 2048}}}}},
    };
    check("Non-chat base preset keeps its own capacity on Strix Halo instead of last alphabetical variant",
          loom::preset_limits(vision_card, "vision").context_capacity == 262144);
    check("Non-chat base preset resolves its -16gb variant",
          loom::preset_limits(vision_card, "vision-16gb").context_capacity == 32768);
    vision_card["presets"]["deployment"] = vision_card["presets"]["vision-16gb"];
    json custom_cards = cards;
    custom_cards["devices"]["strix-halo"]["quick_start"]["preset"] = "deployment";
    check("Metadata follows a recorded preset without a GPU naming convention",
          loom::preset_limits(vision_card, loom::quick_start(custom_cards, loom::kStrixHaloTarget).preset)
                  .context_capacity == 32768);
    check("An unknown preset does not report another preset's limits",
          loom::preset_limits(vision_card, "missing").context_capacity == 0);
    check("An unambiguous card can report limits without a named preset",
          loom::preset_limits(kCard).context_capacity == 262144);
    check("Verified features become catalog labels",
          loom::suggested_labels(info, "Qwen3.6-27B-Loom") ==
              std::vector<std::string>({"chat", "vision", "tool-calling", "reasoning", "dflash"}));
    check("Search names drop the GGUF publisher and the -loom suffix",
          loom::suggested_name("loom-fun/ggml-org-Qwen3.6-27B-loom", kCard) == "Qwen3.6-27B-Loom");
    check("Bundle size sums the locked files",
          loom::locked_bytes(kLock) == 19095766304ull + 1033066592ull + 9832586ull);
}

void check_sdk_release() {
    const json older = {{"source", "pypi"}, {"hrx_loom", "0.2.0"}};
    const json newer = {{"source", "pypi"}, {"hrx_loom", "0.3.0"}};
    json info, config;
    info["sources"]["old"]["hrx_loom"] = older;
    info["sources"]["new"]["hrx_loom"] = newer;
    info["versions"]["package"]["hrx_loom"] = older;
    config["generator"]["hrx_loom"] = {{"source", "release"}, {"hrx_loom", "0.3.0rc1"},
                                       {"branch", "v0.3.0-rc1"}, {"wheel_sha256", std::string(64, 'a')}};
    config["sdk"] = newer;
    check("Explicit SDK overrides generation and measurement records",
          loom::sdk_release(config, info).tag == "v0.3.0");
    config.erase("sdk");
    const auto release = loom::sdk_release(config, info);
    check("Generator pin keeps the release tag and wheel version",
          release.tag == "v0.3.0-rc1" && release.version == "0.3.0rc1");
    check("Older package records precede measurements", loom::sdk_release({}, info).tag == "v0.2.0");
    info.erase("versions");
    check("Conflicting runs cannot select an SDK", throws_exception([&] { (void)loom::sdk_release({}, info); }));
    info["sources"].erase("new");
    check("Agreeing runs supply the release", loom::sdk_release({}, info).tag == "v0.2.0");
    check("Pre-pin cards use 0.1.0", loom::sdk_release({}, {}).tag == "v0.1.0");
    for (const json& invalid : std::vector<json>{
             {{"source", "ci"}, {"hrx_loom", "0.3.0"}}, {{"hrx_loom", "1/../bad"}},
             {{"source", "release"}, {"hrx_loom", "0.3.0"}, {"branch", "../bad"}}}) {
        check("Unpublished or unsafe pins are rejected",
              throws_exception([&] { (void)loom::sdk_release({{"sdk", invalid}}, info); }));
    }
}

void check_card_format() {
    check("A card at the supported schema is read", loom::supports_card(kCard));
    check("A newer card schema is not read",
          !loom::supports_card({{"schema_version", loom::kCardSchemaVersion + 1}}));
    check("A card without a schema is not read", !loom::supports_card({{"model", json::object()}}));
    const json refs = {{"tags", {{{"name", "v0.2.0"}}, {{"name", "v0.3.0rc1"}}, {{"name", "v0.10.0"}},
                                 {{"name", "v0.3.0"}}, {{"name", "latest"}}, {{"name", "v"}}}}};
    check("SDK tags are tried newest first, a release before its candidates",
          loom::sdk_tags_newest_first(refs) ==
              std::vector<std::string>({"v0.10.0", "v0.3.0", "v0.3.0rc1", "v0.2.0"}));
    check("A refs listing without tags offers no fallback", loom::sdk_tags_newest_first({}).empty());
}

void check_installer_contract() {
#if defined(_WIN32)
    const auto params = LoomServer::get_install_params("hrx", "v0.2.0");
    check("Windows installs the win_amd64 wheel",
          params.filename == "hrx_loom-0.2.0-py3-none-win_amd64.whl");
#elif defined(__linux__) && (defined(__x86_64__) || defined(__amd64__))
    const auto params = LoomServer::get_install_params("hrx", "v0.2.0");
    check("Linux installs the manylinux wheel",
          params.filename == "hrx_loom-0.2.0-py3-none-manylinux_2_39_x86_64.whl");
#endif
#if defined(_WIN32) || (defined(__linux__) && (defined(__x86_64__) || defined(__amd64__)))
    check("The wheel comes from the hrx-system release", params.repo == "ROCm/hrx-system");
    check("Only the wheel's scripts directory is installed",
          params.archive_subdir == "hrx_loom-0.2.0.data/scripts");
#endif
    const auto system_params = LoomServer::get_install_params("system", "");
    check("System backend returns empty install params",
          system_params.repo.empty() && system_params.filename.empty() &&
              system_params.archive_subdir.empty());
    check("Another backend is rejected",
          throws_exception([] { (void)LoomServer::get_install_params("vulkan", "v0.2.0"); }));

    const fs::path staging = fs::temp_directory_path() / "lemonade-loom-contract.staging";
    std::error_code ec;
    fs::remove_all(staging, ec);
    fs::create_directories(staging / "hrx_loom-0.2.0.data" / "scripts");
    fs::create_directories(staging / "loom");
    std::ofstream(staging / "hrx_loom-0.2.0.data" / "scripts" / "loom-serve") << "binary";
    std::ofstream(staging / "loom" / "dsl.py") << "python";
    lemon::backends::BackendUtils::keep_archive_subdir(staging.string(),
                                                       "hrx_loom-0.2.0.data/scripts");
    check("The kept directory becomes the install root",
          fs::exists(staging / "loom-serve") && !fs::exists(staging / "loom") &&
              !fs::exists(staging / "hrx_loom-0.2.0.data"));
    check("An escaping subdirectory is rejected", throws_exception([&] {
              lemon::backends::BackendUtils::keep_archive_subdir(staging.string(), "../x");
          }));
    check("A missing subdirectory is rejected", throws_exception([&] {
              lemon::backends::BackendUtils::keep_archive_subdir(staging.string(), "absent");
          }));
    fs::remove_all(staging, ec);
}

void check_latest_sdk() {
#if defined(_WIN32) || (defined(__linux__) && (defined(__x86_64__) || defined(__amd64__)))
    using lemon::backends::BackendUtils;
    using lemon::utils::HttpResponse;
    const auto& spec = *loom::spec();
    const std::string digest(64, 'a');
    const auto mirror = [&](const std::string& url) -> HttpResponse {
        if (url.find("/repo/tree?") != std::string::npos) {
            const auto tags = url.find("PageNumber=1") != std::string::npos
                ? std::vector<std::string>{"v0.9.0", "v1.0.0rc1"}
                : std::vector<std::string>{"v0.10.0", "v0.11.0"};
            json files = json::array();
            for (const auto& tag : tags) files.push_back({{"Name", tag}, {"Type", "tree"}});
            return {200, json({{"Data", {{"Files", files}, {"TotalCount", 4}}}}).dump()};
        }
        for (const auto& tag : {"v0.9.0", "v0.10.0", "v0.11.0", "v1.0.0rc1"}) {
            if (url.find(tag) == std::string::npos) continue;
            const auto name = spec.install_params_fn("hrx", tag).filename;
            const json file = {{"name", name}, {"sha256", std::string(tag) == "v0.11.0" ? "" : digest}};
            return {200, json({{"files", json::array({file})}}).dump()};
        }
        return {404, ""};
    };
    check("Latest mirrored SDK skips RCs and unverified wheels across pages",
          BackendUtils::latest_loom_tag(spec, "modelscope", mirror) == "v0.10.0");
    json releases = json::array();
    for (const std::string tag : {"v1.0.0rc1", "v0.12.0", "v0.11.0", "v0.10.0"}) {
        const json asset = {{"name", spec.install_params_fn("hrx", tag).filename}, {"digest", "sha256:" + digest}};
        releases.push_back({{"tag_name", tag}, {"draft", tag == "v0.12.0"}, {"prerelease", tag == "v0.11.0"},
                            {"assets", json::array({asset})}});
    }
    const auto github = [&](const std::string&) -> HttpResponse { return {200, releases.dump()}; };
    check("Latest GitHub SDK skips RC tags, drafts and marked prereleases",
          BackendUtils::latest_loom_tag(spec, "github", github) == "v0.10.0");
    releases.erase(releases.end() - 1);
    check("A registry with only prereleases and drafts has no latest stable SDK", throws_exception([&] {
        BackendUtils::latest_loom_tag(spec, "github", github);
    }));
#endif
}

void check_descriptor_contract() {
    const auto& support = loom::descriptor.support;
    check("Loom exposes selectable backends", loom::descriptor.selectable_backend);
    const json defaults = loom::descriptor.config_defaults();
    check("Loom config defaults enable backend auto-selection and prefer_system",
          defaults.value("backend", "") == "auto" && defaults.value("prefer_system", false));
    check("Loom has experimental native system and hrx variants",
          support.size() == 2 && support[0].backend == "system" &&
              support[0].tier == lemon::BackendTier::Experimental &&
              support[1].backend == "hrx" &&
              support[1].tier == lemon::BackendTier::Experimental);
    for (const auto& row : support) {
        const auto gpus = row.devices.find("amd_gpu");
        const std::string expected_navi4 = row.backend == "system" ? "gfx1201" : "gfx120X";
        check("Loom " + row.backend + " supports Strix Halo and the R9700's family",
              gpus != row.devices.end() && gpus->second.size() == 2 &&
                  gpus->second.count("gfx1151") == 1 && gpus->second.count(expected_navi4) == 1);
    }
    check("Loom pulls its own bundles", loom::descriptor.self_manages_downloads);
}

void check_system_backend() {
    check("Parses release loom-serve --version output",
          loom::parse_system_version("loom-serve 0.2.0 (commit abc123)\n") == "v0.2.0");
    check("Parses v-prefixed prerelease loom-serve --version output",
          loom::parse_system_version("loom-serve v0.3.0-rc1 (commit def456)\n") == "v0.3.0-rc1");
    check("Parses development loom-serve --version output",
          loom::parse_system_version("loom-serve development (commit unknown)\n") == "development");
    check("Falls back to detected for unrecognized non-empty version output",
          loom::parse_system_version("loom-serve custom-build\n") == "detected");
    check("Empty version output reports unknown",
          loom::parse_system_version("   \n") == "unknown");

    const loom::SdkRelease v020{"0.2.0", "v0.2.0"};
    const loom::SdkRelease v030rc1{"0.3.0rc1", "v0.3.0-rc1"};
    check("Matching system SDK version satisfies bundle pin",
          loom::system_version_matches_release("v0.2.0", v020) &&
              loom::system_version_matches_release("0.2.0", v020));
    check("Older, newer, or patch-mismatched system SDK does not satisfy bundle pin",
          !loom::system_version_matches_release("v0.1.0", v020) &&
              !loom::system_version_matches_release("v0.3.0", v020) &&
              !loom::system_version_matches_release("v0.2.1", v020));
    check("Prerelease system SDK matches either tag or wheel version",
          loom::system_version_matches_release("v0.3.0-rc1", v030rc1) &&
              loom::system_version_matches_release("v0.3.0rc1", v030rc1) &&
              !loom::system_version_matches_release("v0.3.0", v030rc1));
    check("Unversioned system builds never satisfy a pinned SDK release",
          !loom::system_version_matches_release("development", v020) &&
              !loom::system_version_matches_release("development", {"0.2.0", "development"}) &&
              !loom::system_version_matches_release("detected", v020) &&
              !loom::system_version_matches_release("unknown", v020) &&
              !loom::system_version_matches_release("", v020));

    check("Auto-selected system backend runs when SDK version matches",
          loom::resolve_runtime_choice("system", false, false, "v0.2.0", v020) ==
              loom::RuntimeChoice::System);
    check("Auto-selected system backend falls back to managed HRX on SDK mismatch",
          loom::resolve_runtime_choice("system", false, false, "v0.1.0", v020) ==
                  loom::RuntimeChoice::ManagedHrx &&
              loom::resolve_runtime_choice("system", false, false, "development", v020) ==
                  loom::RuntimeChoice::ManagedHrx &&
              loom::resolve_runtime_choice("system", false, false, "unknown", v020) ==
                  loom::RuntimeChoice::ManagedHrx);
    check("Auto-selected system backend defers to explicit hrx_bin override",
          loom::resolve_runtime_choice("system", false, true, "v0.2.0", v020) ==
              loom::RuntimeChoice::ManagedHrx);
    check("Explicit system backend stays on system despite SDK mismatch or hrx_bin override",
          loom::resolve_runtime_choice("system", true, false, "v0.1.0", v020) ==
                  loom::RuntimeChoice::System &&
              loom::resolve_runtime_choice("system", true, true, "development", v020) ==
                  loom::RuntimeChoice::System);
    check("HRX backend always selects managed HRX runtime",
          loom::resolve_runtime_choice("hrx", false, false, "v0.2.0", v020) ==
              loom::RuntimeChoice::ManagedHrx);

    lemon::BackendManager backend_manager;
    check("loom:system omits release_url from BackendManager",
          backend_manager.get_release_url("loom", "system").empty() &&
              backend_manager.get_backend_enrichment("loom", "system").release_url.empty());
    check("BackendManager rejects uninstalling system backends",
          throws_exception([&] { backend_manager.uninstall_backend("loom", "system"); }) &&
              throws_exception([&] { backend_manager.uninstall_backend("llamacpp", "system"); }));
    check("llamacpp:system omits release_url from BackendManager",
          backend_manager.get_release_url("llamacpp", "system").empty() &&
              backend_manager.get_backend_enrichment("llamacpp", "system").release_url.empty());
#ifdef __APPLE__
    const std::string managed_llamacpp = "metal";
#else
    const std::string managed_llamacpp = "cpu";
#endif
    check("Managed backend preserves release_url from BackendManager",
          backend_manager.get_release_url("llamacpp", managed_llamacpp)
                  .find("https://github.com/ggml-org/llama.cpp/releases/tag/") == 0 &&
              backend_manager.get_backend_enrichment("llamacpp", managed_llamacpp)
                      .release_url.find("https://github.com/ggml-org/llama.cpp/releases/tag/") == 0);

    class ScopedRuntimeConfig {
    public:
        explicit ScopedRuntimeConfig(lemon::RuntimeConfig* config)
            : previous_(lemon::RuntimeConfig::global()) {
            lemon::RuntimeConfig::set_global(config);
        }
        ~ScopedRuntimeConfig() { lemon::RuntimeConfig::set_global(previous_); }

    private:
        lemon::RuntimeConfig* previous_;
    };

#ifdef __linux__
    class ScopedEnvVar {
    public:
        explicit ScopedEnvVar(std::string name) : name_(std::move(name)) {
            if (const char* value = std::getenv(name_.c_str())) {
                had_value_ = true;
                old_value_ = value;
            }
        }
        ~ScopedEnvVar() {
            if (had_value_) {
                setenv(name_.c_str(), old_value_.c_str(), 1);
            } else {
                unsetenv(name_.c_str());
            }
        }
        void set(const std::string& value) const { setenv(name_.c_str(), value.c_str(), 1); }
        void unset() const { unsetenv(name_.c_str()); }

    private:
        std::string name_;
        std::string old_value_;
        bool had_value_ = false;
    };

    class TestSystemInfo final : public lemon::SystemInfo {
    public:
        lemon::CPUInfo get_cpu_device() override { return {}; }
        lemon::GPUInfo get_amd_igpu_device() override { return {}; }
        std::vector<lemon::GPUInfo> get_amd_dgpu_devices() override { return {}; }
        std::vector<lemon::GPUInfo> get_nvidia_gpu_devices() override { return {}; }
        lemon::NPUInfo get_npu_device() override { return {}; }
    };

    const fs::path root = lemon::test::make_scratch_dir("loom_system_backend");
    const fs::path system_bin = root / "system-bin";
    const fs::path empty_bin = root / "empty-bin";
    fs::create_directories(system_bin);
    fs::create_directories(empty_bin);
    const fs::path loom_serve = system_bin / "loom-serve";
    {
        std::ofstream out(loom_serve, std::ios::binary);
        out << "#!/bin/sh\nprintf 'loom-serve 0.2.0 (commit mock)\\n'\n";
    }
    std::error_code perm_ec;
    fs::permissions(loom_serve,
                    fs::perms::owner_exec | fs::perms::group_exec | fs::perms::others_exec,
                    fs::perm_options::add, perm_ec);
    check("Mock loom-serve is executable", !perm_ec);

    const json strix_devices = {
        {"cpu", {{"name", "Test CPU"}, {"available", true}, {"family", "x86_64"}}},
        {"amd_gpu",
         json::array({{{"name", "AMD Strix Halo"}, {"available", true}, {"family", "gfx1151"}}})},
    };
    const json cpu_only_devices = {
        {"cpu", {{"name", "Test CPU"}, {"available", true}, {"family", "x86_64"}}},
    };

    const fs::path custom_hrx_dir = root / "custom-hrx-bin";
    fs::create_directories(custom_hrx_dir);
    const fs::path custom_hrx_bin = custom_hrx_dir / "loom-serve";
    {
        std::ofstream out(custom_hrx_bin, std::ios::binary);
        out << "#!/bin/sh\nprintf 'loom-serve 0.2.0 (commit custom)\\n'\n";
    }
    fs::permissions(custom_hrx_bin,
                    fs::perms::owner_exec | fs::perms::group_exec | fs::perms::others_exec,
                    fs::perm_options::add, perm_ec);
    check("Mock custom hrx_bin loom-serve is executable", !perm_ec);

    auto build_recipes = [&](const fs::path& path_dir, const json& devices,
                             const std::string& configured_backend,
                             std::optional<bool> prefer_system_override,
                             bool no_fetch_executables = false,
                             std::optional<bool> llamacpp_prefer_system = std::nullopt,
                             const std::string& hrx_bin_config = "",
                             const std::string& hrx_bin_env = "") {
        json config_json = lemon::ConfigFile::base_defaults();
        config_json["loom"]["backend"] = configured_backend;
        if (prefer_system_override.has_value()) {
            config_json["loom"]["prefer_system"] = *prefer_system_override;
        }
        if (llamacpp_prefer_system.has_value()) {
            config_json["llamacpp"]["prefer_system"] = *llamacpp_prefer_system;
        }
        if (!hrx_bin_config.empty()) {
            config_json["loom"]["hrx_bin"] = hrx_bin_config;
        }
        config_json["no_fetch_executables"] = no_fetch_executables;
        lemon::RuntimeConfig config(config_json);
        ScopedRuntimeConfig config_scope(&config);
        ScopedEnvVar path_scope("PATH");
        path_scope.set(path_dir.string());
        ScopedEnvVar hrx_bin_scope("LEMONADE_LOOM_HRX_BIN");
        if (hrx_bin_env.empty()) {
            hrx_bin_scope.unset();
        } else {
            hrx_bin_scope.set(hrx_bin_env);
        }
        TestSystemInfo system_info;
        return system_info.build_recipes_info(devices);
    };

    const json default_pref = build_recipes(system_bin, strix_devices, "auto", std::nullopt);
    check("Default config marks PATH loom-serve as installed with detected version and non-uninstallable",
          default_pref["loom"]["backends"]["system"].value("state", "") == "installed" &&
              default_pref["loom"]["backends"]["system"].value("version", "") == "v0.2.0" &&
              default_pref["loom"]["backends"]["system"].contains("can_uninstall") &&
              !default_pref["loom"]["backends"]["system"]["can_uninstall"].get<bool>());
    check("Default config prefers available loom:system over loom:hrx",
          default_pref["loom"].value("default_backend", "") == "system");

    const json not_preferred = build_recipes(system_bin, strix_devices, "auto", false);
    check("loom.prefer_system=false keeps loom:system out of default selection",
          not_preferred["loom"]["backends"]["system"].value("state", "") == "installed" &&
              not_preferred["loom"].value("default_backend", "") == "hrx");

    const json explicit_system = build_recipes(system_bin, strix_devices, "system", false);
    check("Explicit loom.backend=system overrides loom.prefer_system=false",
          explicit_system["loom"].value("default_backend", "") == "system");

    const json explicit_hrx = build_recipes(system_bin, strix_devices, "hrx", true);
    check("Explicit loom.backend=hrx overrides loom.prefer_system=true",
          explicit_hrx["loom"].value("default_backend", "") == "hrx");

    const json independent_pref =
        build_recipes(system_bin, strix_devices, "auto", true, false, false);
    check("loom.prefer_system is independent of llamacpp.prefer_system",
          independent_pref["loom"].value("default_backend", "") == "system");

    const json no_fetch = build_recipes(system_bin, strix_devices, "auto", true, true);
    check("no_fetch_executables keeps PATH loom:system usable while disabling hrx install",
          no_fetch["loom"]["backends"]["system"].value("state", "") == "installed" &&
              no_fetch["loom"]["backends"]["hrx"].value("state", "") == "unsupported" &&
              no_fetch["loom"].value("default_backend", "") == "system");

    const json missing_bin = build_recipes(empty_bin, strix_devices, "auto", true);
    check("Missing PATH loom-serve reports unsupported and falls back to hrx",
          missing_bin["loom"]["backends"]["system"].value("state", "") == "unsupported" &&
              missing_bin["loom"]["backends"]["system"]
                      .value("message", "")
                      .find("loom-serve not found in PATH") != std::string::npos &&
              missing_bin["loom"].value("default_backend", "") == "hrx");

    const json unsupported_gpu = build_recipes(system_bin, cpu_only_devices, "auto", true);
    check("loom:system stays unsupported when no supported AMD GPU is present",
          unsupported_gpu["loom"]["backends"]["system"].value("state", "") == "unsupported");

    const json gfx1200_devices = {
        {"cpu", {{"name", "Test CPU"}, {"available", true}, {"family", "x86_64"}}},
        {"amd_gpu",
         json::array({{{"name", "AMD Radeon RX 9060"}, {"available", true}, {"family", "gfx1200"}}})},
    };
    const json gfx1200_only = build_recipes(system_bin, gfx1200_devices, "auto", true);
    check("loom:system stays unsupported on a gfx1200-only GPU",
          gfx1200_only["loom"]["backends"]["system"].value("state", "") == "unsupported");

    const json no_fetch_not_preferred = build_recipes(system_bin, strix_devices, "auto", false, true);
    check("Automatic default_backend excludes unsupported backends when downloads are disabled",
          no_fetch_not_preferred["loom"]["backends"]["hrx"].value("state", "") == "unsupported" &&
              no_fetch_not_preferred["loom"].value("default_backend", "").empty());

    const json hrx_bin_override = build_recipes(
        system_bin, strix_devices, "auto", true, false, std::nullopt, custom_hrx_bin.string());
    check("Explicit loom.hrx_bin config path overrides auto-selected loom:system",
          hrx_bin_override["loom"]["backends"]["hrx"].value("state", "") == "installed" &&
              hrx_bin_override["loom"].value("default_backend", "") == "hrx");

    const json hrx_bin_empty_dir = build_recipes(
        system_bin, strix_devices, "auto", true, false, std::nullopt, empty_bin.string());
    check("Empty directory loom.hrx_bin does not override working loom:system",
          hrx_bin_empty_dir["loom"].value("default_backend", "") == "system");

    const fs::path failing_bin = root / "failing-bin";
    fs::create_directories(failing_bin);
    const fs::path failing_loom_serve = failing_bin / "loom-serve";
    {
        std::ofstream out(failing_loom_serve, std::ios::binary);
        out << "#!/bin/sh\nprintf 'loom-serve 0.2.0 (commit broken)\\n'\nexit 1\n";
    }
    fs::permissions(failing_loom_serve,
                    fs::perms::owner_exec | fs::perms::group_exec | fs::perms::others_exec,
                    fs::perm_options::add, perm_ec);
    const json failing_version = build_recipes(failing_bin, strix_devices, "auto", true);
    check("Non-zero loom-serve --version exit does not report a release version",
          !failing_version["loom"]["backends"]["system"].contains("version"));

    const fs::path hanging_after_eof = root / "hang-after-eof.sh";
    {
        std::ofstream out(hanging_after_eof, std::ios::binary);
        out << "#!/bin/sh\nprintf 'loom-serve 0.2.0\\n'\nexec 1>&-\nexec sleep 30\n";
    }
    fs::permissions(hanging_after_eof,
                    fs::perms::owner_exec | fs::perms::group_exec | fs::perms::others_exec,
                    fs::perm_options::add, perm_ec);
    const auto timeout_start = std::chrono::steady_clock::now();
    const int hang_rc = lemon::utils::ProcessManager::run_process_with_output(
        hanging_after_eof.string(), {}, [](const std::string&) { return true; }, "",
        /*timeout_seconds=*/1, /*capture_stderr=*/false);
    const auto timeout_elapsed = std::chrono::duration_cast<std::chrono::seconds>(
        std::chrono::steady_clock::now() - timeout_start).count();
    check("Process runner enforces timeout even after child closes stdout",
          hang_rc == -1 && timeout_elapsed < 5);

    auto kill_recorded_pid = [](const fs::path& pid_file) {
        std::ifstream in(pid_file);
        pid_t child_pid = 0;
        if (in >> child_pid && child_pid > 1) {
            ::kill(child_pid, SIGKILL);
        }
    };

    const fs::path orphan_pipe_holder = root / "orphan-pipe-holder.sh";
    const fs::path orphan_pid_file = root / "orphan.pid";
    {
        std::ofstream out(orphan_pipe_holder, std::ios::binary);
        out << "#!/bin/sh\nsleep 15 &\nprintf '%s\\n' \"$!\" > \"$1\"\n"
            << "printf 'loom-serve 0.2.0 (commit orphan)\\n'\nexit 0\n";
    }
    fs::permissions(orphan_pipe_holder,
                    fs::perms::owner_exec | fs::perms::group_exec | fs::perms::others_exec,
                    fs::perm_options::add, perm_ec);
    std::string orphan_first_line;
    const auto orphan_start = std::chrono::steady_clock::now();
    const int orphan_rc = lemon::utils::ProcessManager::run_process_with_output(
        orphan_pipe_holder.string(), {orphan_pid_file.string()},
        [&orphan_first_line](const std::string& line) {
            if (orphan_first_line.empty()) orphan_first_line = line;
            return true;
        },
        "", /*timeout_seconds=*/1, /*capture_stderr=*/false);
    const auto orphan_elapsed = std::chrono::duration_cast<std::chrono::seconds>(
        std::chrono::steady_clock::now() - orphan_start).count();
    kill_recorded_pid(orphan_pid_file);
    check("Process runner does not block past child exit when a descendant holds stdout open",
          orphan_rc == 0 && orphan_elapsed < 5 &&
              loom::parse_system_version(orphan_first_line) == "v0.2.0");

    const fs::path noisy_orphan = root / "noisy-orphan.sh";
    const fs::path noisy_pid_file = root / "noisy.pid";
    {
        std::ofstream out(noisy_orphan, std::ios::binary);
        out << "#!/bin/sh\nyes tick &\nprintf '%s\\n' \"$!\" > \"$1\"\nsleep 0.1\nexit 0\n";
    }
    fs::permissions(noisy_orphan,
                    fs::perms::owner_exec | fs::perms::group_exec | fs::perms::others_exec,
                    fs::perm_options::add, perm_ec);
    const auto noisy_start = std::chrono::steady_clock::now();
    const int noisy_rc = lemon::utils::ProcessManager::run_process_with_output(
        noisy_orphan.string(), {noisy_pid_file.string()},
        [](const std::string&) { return true; }, "", /*timeout_seconds=*/1,
        /*capture_stderr=*/false);
    const auto noisy_elapsed = std::chrono::duration_cast<std::chrono::seconds>(
        std::chrono::steady_clock::now() - noisy_start).count();
    kill_recorded_pid(noisy_pid_file);
    check("Process runner enforces deadline when a descendant keeps writing after child exit",
          (noisy_rc == 0 || noisy_rc == -1) && noisy_elapsed < 5);

    const json hrx_bin_env_override = build_recipes(
        system_bin, strix_devices, "auto", true, false, std::nullopt, "", custom_hrx_bin.string());
    check("Explicit LEMONADE_LOOM_HRX_BIN env var overrides auto-selected loom:system",
          hrx_bin_env_override["loom"]["backends"]["hrx"].value("state", "") == "installed" &&
              hrx_bin_env_override["loom"].value("default_backend", "") == "hrx");

    const json hrx_bin_with_explicit_system = build_recipes(
        system_bin, strix_devices, "system", true, false, std::nullopt, custom_hrx_bin.string());
    check("Explicit loom.backend=system takes precedence over loom.hrx_bin",
          hrx_bin_with_explicit_system["loom"].value("default_backend", "") == "system");

    const json hrx_bin_no_fetch = build_recipes(
        system_bin, strix_devices, "auto", true, true, std::nullopt, custom_hrx_bin.string());
    check("Explicit loom.hrx_bin stays selected when no_fetch_executables is enabled",
          hrx_bin_no_fetch["loom"]["backends"]["hrx"].value("state", "") == "installed" &&
              hrx_bin_no_fetch["loom"].value("default_backend", "") == "hrx");
#endif

    class StubLoomServer final : public lemon::WrappedServer {
    public:
        StubLoomServer(const std::string& model_name, const lemon::RecipeOptions& options,
                       const std::string& active_backend)
            : WrappedServer("stub-loom", "error", nullptr, nullptr) {
            set_model_metadata(model_name, "", lemon::ModelType::LLM, lemon::DEVICE_GPU, options);
            set_active_backend(active_backend);
            set_state(lemon::ModelState::READY);
        }

        void load(const std::string&, const lemon::ModelInfo&, const lemon::RecipeOptions&,
                  bool) override {}
        void unload() override {}
        bool is_backend_alive() const override { return true; }
    };

    {
        const lemon::RecipeOptions explicit_system_opts("loom", {{"loom_backend", "system"}});
        const lemon::RecipeOptions explicit_hrx_opts("loom", {{"loom_backend", "hrx"}});
        const lemon::RecipeOptions auto_opts("loom", json::object());
        const json resolved_system = {{"loom_backend", "system"}, {"loom_args", ""}};
        const json resolved_hrx = {{"loom_backend", "hrx"}, {"loom_args", ""}};

        StubLoomServer explicit_system_server("M", explicit_system_opts, "system");
        check("Switching from explicit loom:system back to auto reloads to re-check SDK compatibility",
              lemon::Router::should_reload_for_option_change(
                  explicit_system_server, resolved_system, auto_opts, resolved_system, "loom"));
        check("Re-requesting explicit loom:system reuses the running process",
              !lemon::Router::should_reload_for_option_change(
                  explicit_system_server, resolved_system, explicit_system_opts, resolved_system,
                  "loom"));

        StubLoomServer auto_fallback_server("M", auto_opts, "hrx");
        check("Auto load that fell back to loom:hrx is reused by subsequent auto loads",
              !lemon::Router::should_reload_for_option_change(
                  auto_fallback_server, resolved_system, auto_opts, resolved_system, "loom"));
        check("Explicit loom:system reloads a model that auto-selected loom:hrx fallback",
              lemon::Router::should_reload_for_option_change(
                  auto_fallback_server, resolved_system, explicit_system_opts, resolved_system,
                  "loom"));

        StubLoomServer auto_system_server("M", auto_opts, "system");
        check("Auto loom:system is reused by explicit loom:system",
              !lemon::Router::should_reload_for_option_change(
                  auto_system_server, resolved_system, explicit_system_opts, resolved_system,
                  "loom"));
        check("Auto loom:system reloads when auto default switches to loom:hrx",
              lemon::Router::should_reload_for_option_change(
                  auto_system_server, resolved_system, auto_opts, resolved_hrx, "loom"));

        StubLoomServer explicit_hrx_server("M", explicit_hrx_opts, "hrx");
        check("Explicit loom:hrx is reused when auto also resolves to loom:hrx",
              !lemon::Router::should_reload_for_option_change(
                  explicit_hrx_server, resolved_hrx, auto_opts, resolved_hrx, "loom"));
        check("Explicit loom:hrx reloads when auto resolves to loom:system",
              lemon::Router::should_reload_for_option_change(
                  explicit_hrx_server, resolved_hrx, auto_opts, resolved_system, "loom"));
    }

    {
        lemon::RuntimeConfig config(lemon::ConfigFile::base_defaults());
        ScopedRuntimeConfig config_scope(&config);
        lemon::Router router(&config, nullptr, nullptr);

        auto auto_system = std::make_unique<StubLoomServer>(
            "AutoSystem-Loom", lemon::RecipeOptions("loom", json::object()), "system");
        auto auto_hrx_fallback = std::make_unique<StubLoomServer>(
            "AutoHrxFallback-Loom", lemon::RecipeOptions("loom", json::object()), "hrx");
        auto explicit_system = std::make_unique<StubLoomServer>(
            "ExplicitSystem-Loom",
            lemon::RecipeOptions("loom", {{"loom_backend", "system"}}), "system");
        auto explicit_hrx = std::make_unique<StubLoomServer>(
            "ExplicitHrx-Loom",
            lemon::RecipeOptions("loom", {{"loom_backend", "hrx"}}), "hrx");
        auto other_recipe = std::make_unique<StubLoomServer>(
            "Other-Llama", lemon::RecipeOptions("llamacpp", json::object()), "");

        lemon::LoomRouterTestHook::add_server(router, std::move(auto_system));
        lemon::LoomRouterTestHook::add_server(router, std::move(auto_hrx_fallback));
        lemon::LoomRouterTestHook::add_server(router, std::move(explicit_system));
        lemon::LoomRouterTestHook::add_server(router, std::move(explicit_hrx));
        lemon::LoomRouterTestHook::add_server(router, std::move(other_recipe));

        const auto absent = router.prepare_unload_for_delete("New-Loom");
        lemon::LoomRouterTestHook::add_server(router, std::make_unique<StubLoomServer>(
            "New-Loom", lemon::RecipeOptions("loom", json::object()), "system"));
        check("A delete started without a runtime cannot unload a later one",
              throws_exception(absent) && lemon::LoomRouterTestHook::is_loaded(router, "New-Loom"));
        const auto unload = router.prepare_unload_for_delete("Other-Llama");
        unload();
        check("Deletion releases the original runtime",
              !lemon::LoomRouterTestHook::is_loaded(router, "Other-Llama"));
        unload();
        lemon::LoomRouterTestHook::add_server(router, std::make_unique<StubLoomServer>(
            "Other-Llama", lemon::RecipeOptions("llamacpp", json::object()), ""));
        check("A delete retry refuses to evict a replacement runtime",
              throws_exception(unload) && lemon::LoomRouterTestHook::is_loaded(router, "Other-Llama"));

        router.unload_models_for_backend("loom", "hrx");

        check("Uninstalling loom:hrx keeps auto-loaded loom:system models running",
              lemon::LoomRouterTestHook::is_loaded(router, "AutoSystem-Loom"));
        check("Uninstalling loom:hrx keeps explicit loom:system models running",
              lemon::LoomRouterTestHook::is_loaded(router, "ExplicitSystem-Loom"));
        check("Uninstalling loom:hrx unloads auto-loaded models that fell back to loom:hrx",
              !lemon::LoomRouterTestHook::is_loaded(router, "AutoHrxFallback-Loom"));
        check("Uninstalling loom:hrx unloads explicit loom:hrx models",
              !lemon::LoomRouterTestHook::is_loaded(router, "ExplicitHrx-Loom"));
        check("Uninstalling loom:hrx leaves other recipes running",
              lemon::LoomRouterTestHook::is_loaded(router, "Other-Llama"));
    }
}

void check_catalog_contract() {
    std::ifstream stream(LOOM_TEST_CATALOG_PATH);
    const auto catalog = json::parse(stream);
    int rows = 0;
    bool all_valid = true;
    for (const auto& [name, row] : catalog.items()) {
        if (!row.is_object() || row.value("recipe", "") != "loom") continue;
        ++rows;
        const auto info = lemon::models::parse_registry_row(name, row,
                                                            lemon::models::RegistryRowRules{});
        const bool valid = info.has_value() &&
                           loom::ops()->validate_registration_checkpoint(info->checkpoint()).empty() &&
                           info->checkpoint().rfind("loom-fun/", 0) == 0;
        if (!valid) std::printf("  invalid catalog row: %s\n", name.c_str());
        all_valid = all_valid && valid;
    }
    check("The catalog ships the loom-fun bundles", rows >= 51);
    check("Every loom row names a loom-fun bundle repository", all_valid);
    check("A variant suffix is not a bundle",
          !loom::ops()->validate_registration_checkpoint("loom-fun/x-loom:Q4_K_M").empty());
}

// The Hugging Face cache loom-fetch leaves behind: the bundle repository's files
// in a snapshot, each origin file in its own repository's snapshot at the pinned
// revision, and refs/main on whatever revision `hf` last resolved.
class FixtureHub {
public:
    static constexpr const char* kBundleRepo = "loom-fun/fixture-bundle-loom";
    static constexpr const char* kSnapshot = "1111111111111111111111111111111111111111";
    static constexpr const char* kGgufRevision = "2222222222222222222222222222222222222222";
    static constexpr const char* kGgufSha256 =
        "3333333333333333333333333333333333333333333333333333333333333333";
    // sha256 of the four bytes "gguf" an origin file holds in these fixtures.
    static constexpr const char* kGgufContentSha256 =
        "1cb1b7e0f8b96cee3445e317b8064d8805bf35c7dc7de82cddcb9f78d4c95e0e";

    explicit FixtureHub(const std::string& name) : root_(lemon::test::make_scratch_dir(name)) {
        lemon::utils::set_models_dir(root_.string());
    }

    fs::path bundle_cache() const { return root_ / "models--loom-fun--fixture-bundle-loom"; }
    fs::path gguf_cache() const { return root_ / "models--fixture-org--Fixture-GGUF"; }
    fs::path snapshot(const std::string& revision = kSnapshot) const {
        return bundle_cache() / "snapshots" / revision;
    }

    static json card() {
        return json::parse(R"({
          "schema_version": 1,
          "model": {"id": "Fixture/Model"},
          "programs": {"source": {
            "inputs": [{"path": "program/prepare.loom", "data": ["weights.loom"]}],
            "libraries": ["program/llm.loom"]}},
          "variants": {"gguf": {"services": {"chat": {
            "parameters": {"model": {"files": [{"path": "parameter/model.gguf", "format": "gguf",
                                                 "origin": "@checkpoint/model.gguf"}]}},
            "tokenizers": {"text": "tokenizer.json"}}}}},
          "presets": {"chat": {"execution": {"context_capacity": 4096}}},
          "origins": {"checkpoint": {"kind": "hf", "repository": "fixture-org/Fixture-GGUF",
                                     "revision": "2222222222222222222222222222222222222222"}}
        })");
    }

    static json lock() {
        return json{{"schema_version", 2},
                    {"files",
                     {{{"origin", "@checkpoint/model.gguf"}, {"size", 4}, {"sha256", kGgufSha256}},
                      {{"origin", "tokenizer.json"},
                       {"size", 2},
                       {"sha256", std::string(64, '4')}}}}};
    }

    // The files loom-fetch's `hf` downloads land in a bundle snapshot: no parameter/.
    void write_bundle(const std::string& revision = kSnapshot) const {
        write(snapshot(revision) / "model.json", card().dump());
        write(snapshot(revision) / "model.json.lock", lock().dump());
        write(snapshot(revision) / "tokenizer.json", "{}");
        write(snapshot(revision) / "weights.loom", "w");
        write(snapshot(revision) / "program" / "prepare.loom", "p");
        write(snapshot(revision) / "program" / "llm.loom", "l");
    }

    void write_card_only(const std::string& revision = kSnapshot) const {
        write(snapshot(revision) / "model.json", card().dump());
        write(snapshot(revision) / "model.json.lock", lock().dump());
        write(snapshot(revision) / "info.json", "{}");
    }

    void write_gguf_snapshot() const {
        write(gguf_cache() / "snapshots" / kGgufRevision / "model.gguf", "gguf");
    }

    void write_ref_main(const std::string& revision) const {
        write(bundle_cache() / "refs" / "main", revision);
    }

    static void write(const fs::path& path, const std::string& content) {
        fs::create_directories(path.parent_path());
        std::ofstream(path, std::ios::binary | std::ios::trunc) << content;
    }

    static lemon::ModelInfo model() {
        lemon::ModelInfo info;
        info.model_name = "Fixture-Loom";
        info.recipe = "loom";
        info.checkpoints["main"] = kBundleRepo;
        return info;
    }

    static bool downloaded() {
        return loom::ops()->is_downloaded(model(), lemon::backends::BackendOpsContext{});
    }

    static fs::path resolved() {
        lemon::backends::CheckpointResolveContext ctx;
        ctx.checkpoint = kBundleRepo;
        ctx.repo_id = kBundleRepo;
        ctx.type = "main";
        return fs::path(loom::ops()->resolve_checkpoint_path(model(), ctx));
    }

private:
    fs::path root_;
};

bool same_path(const fs::path& a, const fs::path& b) {
    return !a.empty() && a.lexically_normal() == b.lexically_normal();
}

// Points the process at an extra models directory, as lemond does at startup.
class ExtraModelsDirScope {
public:
    explicit ExtraModelsDirScope(const fs::path& dir)
        : config_(json::object({{"extra_models_dir", dir.string()}})) {
        previous_ = lemon::RuntimeConfig::global();
        lemon::RuntimeConfig::set_global(&config_);
    }

    ~ExtraModelsDirScope() { lemon::RuntimeConfig::set_global(previous_); }

    ExtraModelsDirScope(const ExtraModelsDirScope&) = delete;
    ExtraModelsDirScope& operator=(const ExtraModelsDirScope&) = delete;

private:
    lemon::RuntimeConfig config_;
    lemon::RuntimeConfig* previous_ = nullptr;
};

// The bundle repository directory as moved out of the cache, which is what an
// operator who relocated one has on disk.
fs::path relocate_bundle(FixtureHub& hub, const fs::path& extra) {
    const fs::path moved = extra / hub.bundle_cache().filename();
    fs::copy(hub.bundle_cache(), moved, fs::copy_options::recursive);
    fs::remove_all(hub.bundle_cache());
    return moved;
}

class LocalBundleFetch : public lemon::models::ArtifactFetchService {
public:
    explicit LocalBundleFetch(std::function<void(lemon::models::RepoListing&)> adjust)
        : adjust_(std::move(adjust)) {}

    explicit LocalBundleFetch(
        lemon::utils::HttpSecurityPolicy policy = lemon::utils::HttpSecurityPolicy::ExternalHttpsOnly)
        : policy_(policy) {}

    lemon::models::RegistryId download_source_for(const lemon::ModelInfo&) const override {
        return lemon::models::huggingface_descriptor().id;
    }

    void fetch_registry_artifacts(const lemon::ModelInfo&, lemon::DownloadProgressCallback,
                                  const lemon::utils::CancelToken&) override {
        throw std::logic_error("Expected a self-managed pull");
    }

    std::unique_ptr<lemon::models::FetchableRepository> repository_for(
        const lemon::models::ArtifactRef& ref) const override {
        if (adjust_) return lemon::models::fixture_with_listing(ref, adjust_);
        return lemon::models::create_repository(lemon::models::RegistryId("fixture-hub"), ref);
    }

    lemon::utils::HttpSecurityPolicy http_security_policy() const override { return policy_; }

private:
    std::function<void(lemon::models::RepoListing&)> adjust_;
    lemon::utils::HttpSecurityPolicy policy_ = lemon::utils::HttpSecurityPolicy::ExternalHttpsOnly;
};

void check_bundle_update() {
    FixtureHub hub("loom_update");
    hub.write_bundle();
    hub.write_card_only("preview");
    hub.write_ref_main("preview");
    const fs::path weight = "parameter/model.gguf";
    FixtureHub::write(hub.snapshot() / weight, "GGUFa");
    const auto extra = lemon::test::make_scratch_dir("loom_extra");
    const auto cache = relocate_bundle(hub, extra);
    ExtraModelsDirScope scope(extra);

    const auto remote = lemon::test::make_scratch_dir("loom_registry");
    lemon::utils::set_environment_variable_utf8("LEMONADE_FIXTURE_HUB_ROOT", remote.string());
    lemon::utils::set_environment_variable_utf8("LEMONADE_FIXTURE_HUB_ENDPOINT", "");
    const auto repo = remote / FixtureHub::kBundleRepo;
    const auto old = cache / "snapshots" / FixtureHub::kSnapshot;
    fs::create_directories(repo.parent_path());
    fs::copy(old, repo, fs::copy_options::recursive);
    fs::remove_all(repo / "parameter");
    json lock = FixtureHub::lock();
    lock["files"][0]["size"] = 5;
    lock["files"][0]["sha256"] = "5bbc1c37978c9e6aa56d7ea0b4a3031c759193223b8e8f21b09dbe8153911dab";
    lock["files"][1]["sha256"] = "44136fa355b3678a1146ad16f7e8649e94fb4fc21fe77e8310c060f61caaff8a";
    FixtureHub::write(repo / "model.json.lock", lock.dump());
    FixtureHub::write(old / "model.json.lock", lock.dump());

    LocalBundleFetch fetch;
    lemon::backends::BackendOpsContext context;
    context.fetch = &fetch;
    const auto pull = [&] { loom::ops()->download_model(FixtureHub::model(), false, {}, context); };
    const auto ref = [&] { return lemon::backends::hf_cache::read_ref_main(cache); };

    const auto main = cache / "refs" / "main";
    const auto rejected = [&] {
        try {
            pull();
        } catch (const lemon::ConfigurationException&) {
            return true;
        }
        return false;
    };
    lemon::models::ArtifactRef request;
    request.repo_id = FixtureHub::kBundleRepo;
    const auto fixture_revision = [&] {
        return fetch.repository_for(request)->list(request.repo_id).revision.id;
    };

    fs::remove(repo / "program/llm.loom");
    const auto missing_program_rev = fixture_revision();
    check("A missing program leaves the fallback snapshot selected and installs no snapshot",
          throws_exception(pull) && ref() == "preview" && FixtureHub::resolved() == old &&
              !fs::exists(cache / "snapshots" / missing_program_rev));
    FixtureHub::write(repo / "program/llm.loom", "l");

    FixtureHub::write(repo / "tokenizer.json", "!!");
    const auto bad_lock_rev = fixture_revision();
    check("A bad lock leaves the fallback snapshot selected and installs no snapshot",
          throws_exception(pull) && ref() == "preview" && FixtureHub::resolved() == old &&
              !fs::exists(cache / "snapshots" / bad_lock_rev));
    FixtureHub::write(repo / "tokenizer.json", "{}");

    const auto revision = fixture_revision();
    const auto incoming = cache / "snapshots" / revision;
    check("Rejected snapshots stay outside the fallback search", !fs::exists(incoming));
    const auto staging = cache / ".lemonade-loom-update";
    const auto stage = staging / "work";
    const auto pending = staging / "pending" / revision;
    FixtureHub::write(pending, revision);
    fs::copy(old, incoming, fs::copy_options::recursive);
    fs::last_write_time(incoming, fs::last_write_time(old) + std::chrono::seconds(5));
    const auto legacy = cache / "snapshots/.lemonade-loom-copy";
    const auto nested_copy = incoming / "parameter/.lemonade-loom-copy";
    const auto unowned = incoming / "program/.lemonade-loom-copy";
    const auto unrelated = unowned / "payload/file.partial";
    for (const auto& dir : {legacy, nested_copy}) {
        FixtureHub::write(dir / ".lemonade-scratch-v1", "");
        FixtureHub::write(dir / "payload/file.partial", "interrupted");
    }
    FixtureHub::write(unrelated, "operator");
    check("Fallback ignores a complete snapshot until its ref commits", FixtureHub::resolved() == old);
    pull();
    check("Retry commits a complete pending revision", !fs::exists(pending) && ref() == revision);
    check("A retry with nothing to install reclaims only owned payloads",
          !fs::exists(legacy / "payload") && !fs::exists(nested_copy / "payload") &&
              fs::exists(unrelated));

    const auto late_conflict = [&](const fs::path& input, const std::string& previous) {
        fs::remove(main);
        if (!previous.empty()) FixtureHub::write(main, previous);
        const auto target = incoming / input;
        const auto copy = target.parent_path() / ".lemonade-loom-copy/payload/file";
        fs::remove(target);
        bool inserted = false;
        context.cancel.should_cancel = [&] {
            if (!inserted && fs::exists(copy)) {
                FixtureHub::write(target, "operator");
                inserted = true;
            }
            return false;
        };
        const bool failed = rejected();
        context.cancel = {};
        check("Late conflict preserves the competing " + input.string(),
              inserted && failed && fs::file_size(target) == 8 && !fs::exists(copy));
        check("Failed activation restores the prior ref for " + input.string(),
              ref() == previous && fs::exists(main) == !previous.empty() &&
                  fs::exists(pending) && FixtureHub::resolved() == old);
        fs::remove(target);
        pull();
        check("Retry completes after removing the conflicting " + input.string(),
              !fs::exists(pending) && ref() == revision && FixtureHub::resolved() == incoming);
    };
    fs::remove_all(unowned);
    late_conflict(weight, "preview");
    late_conflict("program/llm.loom", "");
    late_conflict("model.json", FixtureHub::kSnapshot);

    const auto journal = main.parent_path() / ".lemonade-loom-ref";
    FixtureHub::write(journal / "previous", "preview");
    FixtureHub::write(journal / "undo", revision);
    FixtureHub::write(pending, revision);
    FixtureHub::write(incoming / "tokenizer.json", "!!");
    check("After a crash the old ref returns even if another error stops the retry",
          rejected() && ref() == "preview" && fs::exists(pending) &&
              !fs::exists(journal / "undo") && FixtureHub::resolved() == old);
    FixtureHub::write(journal / "previous", "preview");
    FixtureHub::write(journal / "undo", revision);
    FixtureHub::write(main, FixtureHub::kSnapshot);
    check("Recovery respects a ref changed by another writer",
          rejected() && ref() == FixtureHub::kSnapshot && !fs::exists(journal / "undo"));
    fs::remove(pending);

    FixtureHub::write(main, "preview");
    fs::remove_all(incoming);
    size_t previous_bytes = 0;
    const auto pause = [&] {
        loom::ops()->download_model(FixtureHub::model(), false, [&](const auto& progress) {
            if (progress.file != "program/llm.loom" || !progress.bytes_downloaded) return true;
            previous_bytes = progress.bytes_previously_downloaded;
            return false;
        }, context);
    };
    const auto saved = stage / revision / "program/llm.loom.partial";
    check("A paused pull keeps its partial outside snapshots",
          throws_exception(pause) && fs::exists(saved) && FixtureHub::resolved() == old);
    check("A retry sees the bytes saved for this revision", throws_exception(pause) && previous_bytes == 1);
    fs::remove(saved);
    fs::create_hard_link(old / weight, saved);
    check("A resumed transfer cannot write through a link to an installed weight",
          throws_exception(pause) && previous_bytes == 0 && fs::file_size(old / weight) == 5);
#ifndef _WIN32
    fs::create_directory_symlink(remote, incoming);
    check("An incoming revision link cannot redirect writes",
          rejected() && !fs::exists(remote / "model.json") && ref() == "preview");
    fs::remove(incoming);
#endif
    fs::remove(main);
    fs::create_directory(main);
    check("Failed ref replacement keeps the new snapshot hidden behind pending",
          rejected() && fs::is_directory(main) && fs::exists(pending) &&
              FixtureHub::resolved() == old);
    check("Readers without pending support still see an incomplete snapshot",
          !fs::exists(incoming / "model.json") && fs::exists(incoming / weight));
    fs::remove(main);
    const auto outside = remote / "outside";
    FixtureHub::write(outside, "preview");
#ifdef _WIN32
    fs::create_hard_link(outside, main);
#else
    fs::create_symlink(outside, main);
#endif
    bool transferred_on_pending_commit = false;
    loom::ops()->download_model(FixtureHub::model(), false, [&](const auto& progress) {
        if (!progress.file.empty()) transferred_on_pending_commit = true;
        return true;
    }, context);
    check("Retrying after ref replacement failure commits without transferring weights again",
          !transferred_on_pending_commit && !fs::exists(pending) && ref() == revision &&
              FixtureHub::resolved() == incoming);
    check("Activation replaces the ref without writing through it",
          !fs::equivalent(main, outside) && fs::file_size(outside) == 7);

    FixtureHub::write(main, "preview");
    fs::remove_all(incoming);
    const auto partial = stage / "obsolete" / "old.partial";
    FixtureHub::write(partial, "interrupted");
    const auto obsolete = cache / "snapshots/obsolete/parameter/.lemonade-loom-copy";
    FixtureHub::write(obsolete / ".lemonade-scratch-v1", "");
    FixtureHub::write(obsolete / "payload/file.partial", "interrupted");
    bool checked_owner = false;
    loom::ops()->download_model(FixtureHub::model(), false, [&](const auto&) {
        if (!checked_owner) {
            checked_owner = true;
            check("A retry reclaims abandoned bytes before transfer",
                  !fs::exists(partial) && !fs::exists(obsolete / "payload"));
            check("Another pull cannot reclaim a live stage",
                  fs::exists(stage / revision / "model.json") && rejected());
        }
        return true;
    }, context);
    check("The owner releases its stage after activation", checked_owner && !fs::exists(stage));
    check("An update activates the new revision where the bundle was found",
          ref() == revision && FixtureHub::resolved() == incoming &&
              !fs::exists(hub.bundle_cache()));
    check("The new snapshot reuses the previous weights without fetching them",
          fs::exists(old / weight) && fs::file_size(incoming / weight) == 5);
    check("Snapshots in the same extra cache share unchanged weights",
          fs::equivalent(old / weight, incoming / weight));
    for (const auto& active : {revision, std::string(FixtureHub::kSnapshot)}) {
        FixtureHub::write(main, active);
        int polls = 0;
        context.cancel.should_cancel = [&] { return ++polls >= 2; };
        check("Cancellation while verifying an existing revision stops the pull",
              throws_exception(pull) && polls >= 2 && ref() == active);
        context.cancel = {};
    }
    FixtureHub::write(main, revision);
    const auto stamp = fs::last_write_time(main);
#ifndef _WIN32
    if (::geteuid() != 0) {
        FixtureHub::write(journal / "undo", revision);
        FixtureHub::write(journal / "previous", "preview");
        fs::permissions(journal, fs::perms::owner_read | fs::perms::owner_exec);
        const bool committed = !throws_exception(pull);
        fs::permissions(journal, fs::perms::owner_all);
        check("A cleanup error after commit leaves the revision active",
              committed && ref() == revision && fs::exists(journal / "undo"));
        pull();
        check("A later pull retries cleanup without rolling back a committed ref",
              ref() == revision && !fs::exists(journal / "undo") && !fs::exists(journal / "previous"));
    }
#endif
    FixtureHub::write(partial, "interrupted");
    pull();
    check("A current pull reclaims abandoned work", !fs::exists(stage));
    auto invalid_lock = lock;
    invalid_lock["files"][0]["sha256"] =
        "f3c16f525a1b7c204fc953d6d7db7168d84ebf4902f83c3a37d113b18c28981f";
    FixtureHub::write(incoming / weight, "bogus");
    FixtureHub::write(incoming / "model.json.lock", invalid_lock.dump());
    check("A matching digest cannot make an invalid GGUF reusable", rejected());
    FixtureHub::write(incoming / weight, "GGUFa");
    FixtureHub::write(incoming / "model.json.lock", lock.dump());
#ifndef _WIN32
    fs::permissions(cache, fs::perms::owner_read | fs::perms::owner_exec);
#endif
    pull();
#ifndef _WIN32
    fs::permissions(cache, fs::perms::owner_all);
#endif
    check("A current bundle needs no ref write", fs::last_write_time(main) == stamp);
    FixtureHub::write(incoming / "tokenizer.json", "!!");
    check("An explicit pull detects same-size corruption", rejected());
    FixtureHub::write(incoming / "tokenizer.json", "{}");

    const auto nested = cache / "managed";
    lemon::utils::set_models_dir(nested.string());
    const auto managed = nested / cache.filename();
    fs::create_directories(managed / "snapshots");
    fs::copy(incoming, managed / "snapshots" / ref(), fs::copy_options::recursive);
    fs::remove(managed / "snapshots" / ref() / weight);
    const auto origin = extra / hub.gguf_cache().filename() / "snapshots" /
                        FixtureHub::kGgufRevision / "model.gguf";
    FixtureHub::write(origin, "GGUFa");
    FixtureHub::write(remote / "fixture-org/Fixture-GGUF/model.gguf", "GGUFa");
    const auto abandoned = managed / "snapshots/older/parameter/.lemonade-loom-copy";
    const auto marker = abandoned / ".lemonade-scratch-v1";
    const auto payload = abandoned / "payload/file.partial";
    FixtureHub::write(marker, "");
    FixtureHub::write(payload, "interrupted");
#ifndef _WIN32
    {
        std::unique_ptr<FILE, int (*)(FILE*)> held(std::fopen(marker.c_str(), "r+"), std::fclose);
        check("Hold the load's private workspace lock",
              held && flock(fileno(held.get()), LOCK_EX | LOCK_NB) == 0);
        fs::permissions(nested, fs::perms::owner_read | fs::perms::owner_exec);
        const bool completed = !throws_exception(pull);
        fs::permissions(nested, fs::perms::owner_all);
        check("A writable managed repository needs no new sibling to update",
              completed && fs::exists(managed / "snapshots" / ref() / weight));
        check("A pull leaves a live copy in an older snapshot alone", fs::exists(payload));
    }
#endif
    bool unloaded = false;
    const auto remove_managed = [&] {
        loom::ops()->remove_self_managed_model(FixtureHub::model(), [&] { unloaded = true; });
    };
    bool delete_blocked = false;
    context.cancel.should_cancel = [&] {
        if (!delete_blocked && fs::exists(managed / ".lemonade-loom-update/work")) {
            delete_blocked = throws_exception(remove_managed);
        }
        return false;
    };
    pull();
    context.cancel = {};
    check("A busy delete leaves inference running", delete_blocked && !unloaded);
    check("An old load's abandoned copy is reclaimed after the lock is released",
          !fs::exists(payload));
    check("A nested managed cache takes precedence and gains its missing weight",
          FixtureHub::resolved() == managed / "snapshots" / ref() &&
              fs::exists(FixtureHub::resolved() / weight));
    check("A managed bundle copies a missing weight from the extra origin repository",
          !fs::equivalent(FixtureHub::resolved() / weight, origin));
    remove_managed();
    check("Deleting the managed copy unloads it and preserves the moved bundle",
          unloaded && !fs::exists(managed) && FixtureHub::resolved() == incoming);
#ifndef _WIN32
    if (const char* volume = std::getenv("LEMONADE_TEST_SECOND_VOLUME")) {
        const auto snapshots = fs::path(volume) / remote.parent_path().filename();
        if (!fs::create_directory(snapshots)) {
            throw std::runtime_error("Expected a fresh snapshot directory");
        }
        fs::create_directories(managed);
        fs::create_directory_symlink(snapshots, managed / "snapshots");
        fs::copy(old, snapshots / FixtureHub::kSnapshot, fs::copy_options::recursive);
        std::error_code ec;
        fs::create_hard_link(main, snapshots / "probe", ec);
        check("Snapshot volume prevents hard links from staging", ec == std::errc::cross_device_link);
        pull();
        const auto installed = snapshots / revision;
        std::string bytes;
        std::ifstream(installed / weight, std::ios::binary) >> bytes;
        check("Cross-device activation copies the weight and removes both scratch payloads",
              fs::equivalent(FixtureHub::resolved(), installed) && bytes == "GGUFa" &&
                  !fs::exists(installed / "parameter/.lemonade-loom-copy/payload") &&
                  !fs::exists(installed / ".lemonade-loom-copy/payload"));
        remove_managed();
        fs::remove_all(snapshots);
    }
#endif
    FixtureHub::write(repo / weight, "GGUFb");
    bool listed_weight = false;
    loom::ops()->download_model(FixtureHub::model(), false, [&](const auto& progress) {
        if (progress.file == weight.generic_string()) listed_weight = true;
        return true;
    }, context);
    const auto current = FixtureHub::resolved();
    std::string digest_error;
    check("Only the lock supplies a weight also listed by the bundle",
          !listed_weight && current != incoming &&
              lemon::utils::HttpClient::verify_file_digest(
                  (current / weight).string(), "sha256", lock["files"][0]["sha256"], digest_error));
    check("Verifying the new revision applies the same origin policy", !throws_exception(pull));
    fs::remove_all(repo / "parameter");
    ExtraModelsDirScope no_extra({});
    FixtureHub::write(repo / "tokenizer.json", "!!");
    check("A managed pull cannot expose a snapshot that failed its lock",
          throws_exception(pull) && !FixtureHub::downloaded());
    lemon::utils::set_models_dir("");
}

struct RecordedRequest {
    std::string range;
    int status = 0;
    std::size_t bytes_sent = 0;
    bool complete = false;
};

void check_bundle_http_resume() {
    const std::string w1_body = "GGUF" + std::string(65532, '1');
    const std::string w2_body = "GGUF" + std::string(65532, '2');
    const std::string w1_corrupt = "GGUF" + std::string(65532, '9');
    constexpr const char* kW1Sha =
        "1c7fef010739d4ab33e6d588f25c0eeb02e84f1175b567dd1fef81de65046bea";
    constexpr const char* kW2Sha =
        "71bec9938914b86f5e96bcf08a1370d2db52fa3964832f04c7d30593b324e646";
    constexpr const char* kTokSha =
        "44136fa355b3678a1146ad16f7e8649e94fb4fc21fe77e8310c060f61caaff8a";

    FixtureHub hub("loom_http_resume");
    hub.write_bundle();
    const fs::path old_weight = "parameter/model.gguf";
    FixtureHub::write(hub.snapshot() / old_weight, "GGUFa");
    json old_lock = FixtureHub::lock();
    old_lock["files"][0]["size"] = 5;
    old_lock["files"][0]["sha256"] =
        "5bbc1c37978c9e6aa56d7ea0b4a3031c759193223b8e8f21b09dbe8153911dab";
    old_lock["files"][1]["sha256"] = kTokSha;
    FixtureHub::write(hub.snapshot() / "model.json.lock", old_lock.dump());
    hub.write_ref_main(FixtureHub::kSnapshot);

    const auto extra = lemon::test::make_scratch_dir("loom_http_extra");
    const auto cache = relocate_bundle(hub, extra);
    ExtraModelsDirScope scope(extra);
    const auto old_snap = cache / "snapshots" / FixtureHub::kSnapshot;

    const auto remote = lemon::test::make_scratch_dir("loom_http_remote");
    const auto repo = remote / FixtureHub::kBundleRepo;
    json two_weight_card = FixtureHub::card();
    two_weight_card["variants"]["gguf"]["services"]["chat"]["parameters"]["model"]["files"] =
        json::array({
            {{"path", "parameter/w1.gguf"}, {"format", "gguf"}, {"origin", "@checkpoint/w1.gguf"}},
            {{"path", "parameter/w2.gguf"}, {"format", "gguf"}, {"origin", "@checkpoint/w2.gguf"}},
        });
    json two_weight_lock = {
        {"schema_version", 2},
        {"files",
         {
             {{"origin", "@checkpoint/w1.gguf"}, {"size", w1_body.size()}, {"sha256", kW1Sha}},
             {{"origin", "@checkpoint/w2.gguf"}, {"size", w2_body.size()}, {"sha256", kW2Sha}},
             {{"origin", "tokenizer.json"}, {"size", 2}, {"sha256", kTokSha}},
         }},
    };
    FixtureHub::write(repo / "model.json", two_weight_card.dump());
    FixtureHub::write(repo / "model.json.lock", two_weight_lock.dump());
    FixtureHub::write(repo / "tokenizer.json", "{}");
    FixtureHub::write(repo / "weights.loom", "w");
    FixtureHub::write(repo / "program/prepare.loom", "p");
    FixtureHub::write(repo / "program/llm.loom", "l");

    std::mutex mu;
    std::condition_variable response_finished;
    std::map<std::string, std::vector<RecordedRequest>> requests;
    std::map<const httplib::Request*, std::size_t> request_indices;
    std::atomic<bool> drip_w2{true};

    httplib::Server server;
    server.set_mount_point("/" + std::string(FixtureHub::kBundleRepo), repo.string());
    server.Get(R"(/fixture-org/Fixture-GGUF/w[12]\.gguf)", [&](const auto& req, auto& res) {
        const auto rel = req.path.substr(1);
        const bool second = rel == "fixture-org/Fixture-GGUF/w2.gguf";
        const auto& body = second ? w2_body : w1_body;
        const bool slow = second && drip_w2;
        std::size_t index;
        {
            std::lock_guard<std::mutex> lock(mu);
            auto& records = requests[rel];
            index = records.size();
            records.push_back({req.get_header_value("Range")});
            request_indices.emplace(&req, index);
        }
        res.set_content_provider(body.size(), "application/octet-stream",
            [&, body, rel, slow, index](size_t offset, size_t length, httplib::DataSink& sink) {
                const auto n = slow ? (std::min)(length, size_t{4096}) : length;
                if (!sink.write(body.data() + offset, n)) return false;
                {
                    std::lock_guard<std::mutex> lock(mu);
                    requests.at(rel)[index].bytes_sent += n;
                }
                if (slow) std::this_thread::sleep_for(std::chrono::milliseconds(15));
                return true;
            },
            [&, rel, index](bool) {
                {
                    std::lock_guard<std::mutex> lock(mu);
                    requests.at(rel)[index].complete = true;
                }
                response_finished.notify_all();
            });
    });
    server.set_post_routing_handler([&](const auto& req, auto& res) {
        std::lock_guard<std::mutex> lock(mu);
        const auto index = request_indices.find(&req);
        if (index == request_indices.end()) return;
        requests.at(req.path.substr(1))[index->second].status = res.status;
        request_indices.erase(index);
    });

    const int port = server.bind_to_any_port("127.0.0.1");
    if (port < 0) throw std::runtime_error("Cannot bind loopback server");
    struct ServerGuard {
        httplib::Server& srv;
        std::thread thread;
        ~ServerGuard() {
            srv.stop();
            if (thread.joinable()) thread.join();
            lemon::utils::set_environment_variable_utf8("LEMONADE_FIXTURE_HUB_ENDPOINT", "");
        }
    } guard{server, std::thread([&] { server.listen_after_bind(); })};
    server.wait_until_ready();
    const std::string endpoint = "http://127.0.0.1:" + std::to_string(port);
    lemon::utils::set_environment_variable_utf8("LEMONADE_FIXTURE_HUB_ROOT", remote.string());
    lemon::utils::set_environment_variable_utf8("LEMONADE_FIXTURE_HUB_ENDPOINT", endpoint);

    LocalBundleFetch fetch(lemon::utils::HttpSecurityPolicy::TrustedLoopback);
    lemon::backends::BackendOpsContext ctx;
    ctx.fetch = &fetch;

    lemon::models::ArtifactRef ref_req;
    ref_req.repo_id = FixtureHub::kBundleRepo;
    const std::string rev_b = fetch.repository_for(ref_req)->list(ref_req.repo_id).revision.id;
    const fs::path work_b = cache / ".lemonade-loom-update" / "work" / rev_b;
    const fs::path snap_b = cache / "snapshots" / rev_b;

    std::atomic<bool> cancel_flag{false};
    ctx.cancel.flag = &cancel_flag;
    bool paused_mid_w2 = false;
    check("First pull pauses partway through the second HTTP weight",
          throws_exception([&] {
              loom::ops()->download_model(
                  FixtureHub::model(), false,
                  [&](const lemon::DownloadProgress& progress) {
                      if (progress.file == "parameter/w2.gguf" &&
                          progress.bytes_downloaded >= 8192 &&
                          progress.bytes_downloaded < w2_body.size()) {
                          paused_mid_w2 = true;
                          cancel_flag.store(true);
                          return false;
                      }
                      return true;
                  },
                  ctx);
          }) && paused_mid_w2);

    const fs::path w1_staged = work_b / "parameter/w1.gguf";
    const fs::path w2_partial = work_b / "parameter/w2.gguf.partial";
    const std::size_t saved_n =
        fs::exists(w2_partial) ? static_cast<std::size_t>(fs::file_size(w2_partial)) : 0;
    check("Paused HTTP pull keeps completed W1 and partial W2 outside snapshots",
          fs::exists(w1_staged) && fs::file_size(w1_staged) == w1_body.size() &&
              saved_n > 0 && saved_n < w2_body.size() && FixtureHub::resolved() == old_snap &&
              !fs::exists(snap_b));
    check("Generic scanner omits paused staged weights",
          lemon::models::ScanCatalog::for_dir(extra.string()).enumerate({}).empty());

    drip_w2.store(false);
    cancel_flag.store(false);
    ctx.cancel = {};
    loom::ops()->download_model(FixtureHub::model(), false, {}, ctx);

    std::size_t w1_hits = 0;
    std::vector<RecordedRequest> w2_reqs;
    bool resumed_response_finished;
    {
        std::unique_lock<std::mutex> lock(mu);
        const auto& w2 = requests["fixture-org/Fixture-GGUF/w2.gguf"];
        resumed_response_finished = response_finished.wait_for(
            lock, std::chrono::seconds(5), [&] { return w2.size() >= 2 && w2[1].complete; });
        w1_hits = requests["fixture-org/Fixture-GGUF/w1.gguf"].size();
        w2_reqs = w2;
    }
    check("Resumed HTTP pull reuses verified completed W1 without downloading it again",
          w1_hits == 1);
    check("Resumed HTTP pull sends Range at saved offset and receives only remaining W2 bytes",
          resumed_response_finished && w2_reqs.size() == 2 &&
              w2_reqs[1].range == "bytes=" + std::to_string(saved_n) + "-" &&
              w2_reqs[1].status == 206 &&
              w2_reqs[1].bytes_sent == w2_body.size() - saved_n);
    std::string digest_err;
    check("Resumed HTTP pull commits valid W1 and W2 with no orphan scan imports",
          lemon::backends::hf_cache::read_ref_main(cache) == rev_b &&
              FixtureHub::resolved() == snap_b &&
              lemon::utils::HttpClient::verify_file_digest(
                  (snap_b / "parameter/w1.gguf").string(), "sha256", kW1Sha, digest_err) &&
              lemon::utils::HttpClient::verify_file_digest(
                  (snap_b / "parameter/w2.gguf").string(), "sha256", kW2Sha, digest_err) &&
              lemon::models::ScanCatalog::for_dir(extra.string()).enumerate({}).empty());

    FixtureHub::write(cache / "refs" / "main", FixtureHub::kSnapshot);
    fs::remove_all(snap_b);
    FixtureHub::write(w1_staged, w1_corrupt);
    loom::ops()->download_model(FixtureHub::model(), false, {}, ctx);
    {
        std::lock_guard<std::mutex> lock(mu);
        w1_hits = requests["fixture-org/Fixture-GGUF/w1.gguf"].size();
    }
    check("Same-size corrupted W1 in work is rejected and transferred again",
          w1_hits == 2 &&
              lemon::utils::HttpClient::verify_file_digest(
                  (snap_b / "parameter/w1.gguf").string(), "sha256", kW1Sha, digest_err));

    lemon::utils::set_models_dir("");
}

bool independent_weights(const fs::path& managed, const fs::path& extra) {
    FixtureHub::write(extra, "GGUFx");
    std::string bytes;
    std::ifstream(managed, std::ios::binary) >> bytes;
    FixtureHub::write(extra, "GGUFa");
    return bytes == "GGUFa" && !fs::equivalent(managed, extra);
}

void check_card_only_and_recovery() {
    const auto card = FixtureHub::card().dump();
    constexpr const char* kFixedCardSha =
        "be2635ce0c4a642859024f9594b9d986116c64944ac7e222ab8a415a8dfd8417";
    constexpr const char* kGgufASha =
        "5bbc1c37978c9e6aa56d7ea0b4a3031c759193223b8e8f21b09dbe8153911dab";
    constexpr const char* kGgufBSha =
        "3cf1b45ceb8cc9e87827871bda64e46cc12b6dfb4d9b0ffbba3c8b790e8d48a2";
    constexpr const char* kTokSha =
        "44136fa355b3678a1146ad16f7e8649e94fb4fc21fe77e8310c060f61caaff8a";

    {
        FixtureHub hub("loom_card_only_repair");
        hub.write_bundle();
        const fs::path weight = "parameter/model.gguf";
        FixtureHub::write(hub.snapshot() / weight, "GGUFa");
        json lock = FixtureHub::lock();
        lock["files"][0]["size"] = 5;
        lock["files"][0]["sha256"] = kGgufASha;
        lock["files"][1]["sha256"] = kTokSha;
        FixtureHub::write(hub.snapshot() / "model.json", card);
        FixtureHub::write(hub.snapshot() / "model.json.lock", lock.dump());
        hub.write_ref_main(FixtureHub::kSnapshot);

        const auto extra = lemon::test::make_scratch_dir("loom_card_only_extra");
        const auto cache = relocate_bundle(hub, extra);
        ExtraModelsDirScope scope(extra);
        const auto snap_a = cache / "snapshots" / FixtureHub::kSnapshot;

        const auto remote = lemon::test::make_scratch_dir("loom_card_only_remote");
        lemon::utils::set_environment_variable_utf8("LEMONADE_FIXTURE_HUB_ROOT", remote.string());
        lemon::utils::set_environment_variable_utf8("LEMONADE_FIXTURE_HUB_ENDPOINT", "");
        const auto repo = remote / FixtureHub::kBundleRepo;
        FixtureHub::write(repo / "model.json", card);
        FixtureHub::write(repo / "model.json.lock", lock.dump());
        FixtureHub::write(repo / "info.json", "{}");
        FixtureHub::write(repo / "tokenizer.json", "{}");
        FixtureHub::write(repo / "weights.loom", "w");
        FixtureHub::write(repo / "program/prepare.loom", "p");
        FixtureHub::write(repo / "program/llm.loom", "l");

        LocalBundleFetch fetch;
        lemon::backends::BackendOpsContext ctx;
        ctx.fetch = &fetch;
        lemon::models::ArtifactRef ref_req;
        ref_req.repo_id = FixtureHub::kBundleRepo;
        const std::string rev_b = fetch.repository_for(ref_req)->list(ref_req.repo_id).revision.id;
        const fs::path snap_b = cache / "snapshots" / rev_b;
        const fs::path pending_b = cache / ".lemonade-loom-update" / "pending" / rev_b;

        const auto managed = hub.bundle_cache();
        const auto refresh = [&] {
            loom::fetch_for_load(fetch.repository_for(ref_req), loom::kStrixHaloTarget, {},
                                 {managed.parent_path(), extra});
        };
        check("A missing Quick Start cannot displace the installed bundle",
              throws_exception(refresh) && FixtureHub::resolved() == snap_a);
        FixtureHub::write(repo / "info.json", R"({
          "devices":{"strix-halo":{"quick_start":{"preset":"chat","device":"amdgpu://","args":[]}}}
        })");
        const auto refreshed = fetch.repository_for(ref_req)->list(ref_req.repo_id).revision.id;
        const auto stage = cache / loom::kUpdateDir;
#ifndef _WIN32
        const auto permissions = fs::status(cache).permissions();
        fs::permissions(cache, fs::perms::owner_read | fs::perms::owner_exec);
#endif
        const bool refreshed_card = !throws_exception(refresh);
#ifndef _WIN32
        fs::permissions(cache, permissions);
#endif
        check("An implicit Quick Start refresh works without a writable extra cache",
              refreshed_card && FixtureHub::resolved() == managed / "snapshots" / refreshed &&
                  !fs::exists(stage) && fs::exists(snap_a / weight));
        check("Quick Start isolates managed weights from later writes to the extra bundle",
              refreshed_card && independent_weights(managed / "snapshots" / refreshed / weight,
                                                    snap_a / weight));
        fs::remove_all(managed);
        FixtureHub::write(repo / "info.json", "{}");

        lemon::utils::set_environment_variable_utf8("LEMONADE_FIXTURE_HUB_TOKEN", "test-token");
        const bool authenticated = !throws_exception([&] {
            loom::ops()->download_model(FixtureHub::model(), false, {}, ctx);
        });
        lemon::utils::unset_environment_variable_utf8("LEMONADE_FIXTURE_HUB_TOKEN");
        check("Credentialed transfers stay out of the extra cache, including staging",
              authenticated && FixtureHub::resolved() == managed / "snapshots" / rev_b &&
                  !fs::exists(snap_b) && !fs::exists(cache / loom::kUpdateDir) &&
                  lemon::backends::hf_cache::read_ref_main(cache) == FixtureHub::kSnapshot);
        check("An authenticated pull isolates managed weights from the served extra bundle",
              authenticated && independent_weights(managed / "snapshots" / rev_b / weight,
                                                   snap_a / weight));
        fs::remove_all(managed);

        const auto pull = [&] { loom::ops()->download_model(FixtureHub::model(), false, {}, ctx); };
        const auto private_weight = hub.gguf_cache() / "snapshots" /
                                    FixtureHub::kGgufRevision / "model.gguf";
        FixtureHub::write(private_weight, "GGUFa");
        FixtureHub::write(snap_a / weight, "GGUFb");
        const auto staged = stage / loom::kWorkDir / rev_b / weight;
        const auto unpublished = [&] {
            return throws_exception(pull) && FixtureHub::resolved() == snap_a &&
                   lemon::backends::hf_cache::read_ref_main(cache) == FixtureHub::kSnapshot &&
                   !fs::exists(snap_b / weight) && !fs::exists(staged);
        };
        check("An anonymous pull cannot publish a managed-only origin", unpublished());
        fs::create_directories(staged.parent_path());
        fs::create_hard_link(private_weight, staged);
        check("A retry discards a staged hard link to a managed origin", unpublished());
#ifndef _WIN32
        const auto alias = extra / hub.gguf_cache().filename() / "snapshots" /
                           FixtureHub::kGgufRevision / "model.gguf";
        fs::create_directories(alias.parent_path());
        fs::create_symlink(private_weight, alias);
        check("An extra origin symlink cannot publish a managed-only weight", unpublished());
        fs::remove(alias);
#endif
        FixtureHub::write(remote / "fixture-org/Fixture-GGUF/model.gguf", "GGUFa");
        pull();
        check("An anonymous download leaves the managed origin independent",
              FixtureHub::resolved() == snap_b && independent_weights(private_weight, snap_b / weight));
        fs::remove_all(hub.gguf_cache());
        FixtureHub::write(snap_a / weight, "GGUFa");

        for (const std::string& initial_ref : {rev_b, std::string(""), std::string(FixtureHub::kSnapshot)}) {
            fs::remove_all(snap_b);
            fs::remove(pending_b);
            if (initial_ref.empty()) {
                std::error_code ec;
                fs::remove(cache / "refs" / "main", ec);
            } else {
                FixtureHub::write(cache / "refs" / "main", initial_ref);
            }
            FixtureHub::write(snap_b / "model.json", card);
            FixtureHub::write(snap_b / "model.json.lock", lock.dump());
            FixtureHub::write(snap_b / "info.json", "{}");
            FixtureHub::write(snap_b / "operator-notes.txt", "keep-me");

            check("Card-only destination resolves A before repair",
                  FixtureHub::resolved() == snap_a);
            loom::ops()->download_model(FixtureHub::model(), false, {}, ctx);
            std::ifstream notes(snap_b / "operator-notes.txt");
            std::string notes_text;
            std::getline(notes, notes_text);
            check("Card-only repair completes B, keeps operator file and commits ref",
                  FixtureHub::resolved() == snap_b &&
                      lemon::backends::hf_cache::read_ref_main(cache) == rev_b &&
                      notes_text == "keep-me" && fs::exists(snap_a / weight) &&
                      !fs::exists(pending_b) &&
                      lemon::models::ScanCatalog::for_dir(extra.string()).enumerate({}).empty());
        }

        // Partial installation behind pending marker stays hidden from Loom and ScanCatalog,
        // and retry finishes without re-downloading the already-installed verified weight.
        fs::remove_all(snap_b);
        FixtureHub::write(cache / "refs" / "main", rev_b);
        FixtureHub::write(pending_b, rev_b);
        FixtureHub::write(snap_b / "model.json", card);
        FixtureHub::write(snap_b / "model.json.lock", lock.dump());
        FixtureHub::write(snap_b / weight, "GGUFa");
        FixtureHub::write(snap_b / "operator-notes.txt", "keep-partial");
        check("Partially installed pending B resolves A and is omitted by scanner",
              FixtureHub::resolved() == snap_a &&
                  lemon::models::ScanCatalog::for_dir(extra.string()).enumerate({}).empty());
        bool transferred_weight = false;
        loom::ops()->download_model(FixtureHub::model(), false, [&](const auto& p) {
            if (p.file == weight.generic_string()) transferred_weight = true;
            return true;
        }, ctx);
        check("Retrying partially installed pending B finishes without transferring verified weight",
              !transferred_weight && FixtureHub::resolved() == snap_b && !fs::exists(pending_b) &&
                  fs::exists(snap_b / "operator-notes.txt"));

        // Corrupt existing file in card-only B rejects without overwriting operator files or A.
        fs::remove_all(snap_b);
        FixtureHub::write(cache / "refs" / "main", FixtureHub::kSnapshot);
        FixtureHub::write(snap_b / "model.json", card);
        FixtureHub::write(snap_b / "model.json.lock", lock.dump());
        FixtureHub::write(snap_b / "tokenizer.json", "!!");
        FixtureHub::write(snap_b / "operator-notes.txt", "do-not-touch");
        bool threw_config = false;
        try {
            loom::ops()->download_model(FixtureHub::model(), false, {}, ctx);
        } catch (const lemon::ConfigurationException&) {
            threw_config = true;
        }
        check("Conflicting bytes in card-only B fail safely while preserving A and operator files",
              threw_config && FixtureHub::resolved() == snap_a &&
                  fs::exists(snap_b / "operator-notes.txt") &&
                  lemon::backends::hf_cache::read_ref_main(cache) == FixtureHub::kSnapshot);

        fs::remove_all(snap_b);
        fs::copy(snap_a, snap_b, fs::copy_options::recursive);
        FixtureHub::write(snap_b / "info.json", "{}");
        FixtureHub::write(pending_b, rev_b);
        fs::remove_all(snap_a);
        FixtureHub::write(cache / "refs" / "main", FixtureHub::kSnapshot);
        check("Pending extra revision is never served even when A is gone",
              !FixtureHub::downloaded() && FixtureHub::resolved().empty());
        loom::ops()->download_model(FixtureHub::model(), false, {}, ctx);
        check("Pending extra revision recovers in extra_models_dir even after A disappeared",
              FixtureHub::resolved() == snap_b &&
                  lemon::backends::hf_cache::read_ref_main(cache) == rev_b &&
                  !fs::exists(pending_b) && !fs::exists(hub.bundle_cache()));

        fs::copy(snap_b, snap_a, fs::copy_options::recursive);
        FixtureHub::write(cache / "refs" / "main", FixtureHub::kSnapshot);
        fs::remove_all(snap_b);
        const fs::path work_b = cache / ".lemonade-loom-update" / "work" / rev_b;
        const fs::path origin_partial = work_b / "parameter/model.gguf.partial";
        FixtureHub::write(origin_partial, "stale-partial-bytes");
        loom::ops()->download_model(FixtureHub::model(), false, {}, ctx);
        check("Origin partial is removed after verified reuse from previous snapshot",
              FixtureHub::resolved() == snap_b && !fs::exists(snap_b / "parameter/model.gguf.partial"));

        // Reuse fails (remote wants GGUFb while previous has GGUFa): partial is preserved on cancel.
        json lock_b = lock;
        lock_b["files"][0]["sha256"] = kGgufBSha;
        FixtureHub::write(repo / "model.json.lock", lock_b.dump());
        FixtureHub::write(repo / "info.json", "{\"rev\":\"c\"}");
        FixtureHub::write(remote / "fixture-org/Fixture-GGUF/model.gguf", "GGUFb");
        const std::string rev_c = fetch.repository_for(ref_req)->list(ref_req.repo_id).revision.id;
        const fs::path work_c = cache / ".lemonade-loom-update" / "work" / rev_c;
        const fs::path origin_partial_c = work_c / "parameter/model.gguf.partial";
        FixtureHub::write(cache / "refs" / "main", FixtureHub::kSnapshot);
        FixtureHub::write(origin_partial_c, "GG");
        std::atomic<bool> cancel_before_weight{false};
        ctx.cancel.flag = &cancel_before_weight;
        check("Origin partial is preserved when reuse fails and transfer pauses",
              throws_exception([&] {
                  loom::ops()->download_model(FixtureHub::model(), false, [&](const auto& p) {
                      if (p.file == weight.generic_string()) {
                          cancel_before_weight.store(true);
                          return false;
                      }
                      return true;
                  }, ctx);
              }) && fs::exists(origin_partial_c) && fs::file_size(origin_partial_c) == 2);
        ctx.cancel = {};
        FixtureHub::write(repo / "model.json.lock", lock.dump());
        FixtureHub::write(repo / "info.json", "{}");
        FixtureHub::write(remote / "fixture-org/Fixture-GGUF/model.gguf", "GGUFa");

        {
            const auto card_listing = [&](std::uint64_t size, std::string digest) {
                LocalBundleFetch custom([&](auto& listing) {
                    for (auto& f : listing.files) {
                        if (f.path != "model.json") continue;
                        f.size = size;
                        f.hash_algorithm = "sha256";
                        f.hash = digest;
                    }
                });
                auto context = ctx;
                context.fetch = &custom;
                loom::ops()->download_model(FixtureHub::model(), false, {}, context);
            };
            FixtureHub::write(cache / "refs/main", FixtureHub::kSnapshot);
            fs::remove_all(snap_b);
            card_listing(0, kFixedCardSha);
            check("Omitted listing size installs nonempty card", FixtureHub::resolved() == snap_b);
            card_listing(0, kFixedCardSha);
            FixtureHub::write(pending_b, rev_b);
            card_listing(0, kFixedCardSha);
            check("Omitted listing size verifies and recovers pending revision",
                  FixtureHub::resolved() == snap_b && !fs::exists(pending_b));

            FixtureHub::write(cache / "refs/main", FixtureHub::kSnapshot);
            check("Omitted size still checks the supplied digest",
                  throws_exception([&] { card_listing(0, std::string(64, '0')); }) &&
                      FixtureHub::resolved() == snap_a);
            check("Incorrect positive listing size cannot commit",
                  throws_exception([&] { card_listing(12345, kFixedCardSha); }) &&
                      FixtureHub::resolved() == snap_a);

            json zero_lock = lock;
            zero_lock["files"][1]["size"] = 0;
            FixtureHub::write(repo / "model.json.lock", zero_lock.dump());
            FixtureHub::write(repo / "info.json", "{\"rev\":\"zero-lock\"}");
            const std::string zero_rev =
                fetch.repository_for(ref_req)->list(ref_req.repo_id).revision.id;
            LocalBundleFetch omit_tok_size_fetch([&](lemon::models::RepoListing& listing) {
                for (auto& f : listing.files) {
                    if (f.path == "tokenizer.json") f.size = 0;
                }
            });
            lemon::backends::BackendOpsContext zero_ctx;
            zero_ctx.fetch = &omit_tok_size_fetch;
            check("Exact zero lock size rejects nonempty bytes without committing",
                  throws_exception([&] {
                      loom::ops()->download_model(FixtureHub::model(), false, {}, zero_ctx);
                  }) && !fs::exists(cache / "snapshots" / zero_rev));
            FixtureHub::write(repo / "model.json.lock", lock.dump());
            FixtureHub::write(repo / "info.json", "{}");
        }

#ifdef __linux__
        {
            const std::string big_gguf = "GGUF" + std::string(2 * 1024 * 1024 - 4, 'b');
            constexpr const char* kBigGgufSha =
                "5028d4823a68fa49a3d35e3c10a14c82e1efb5125d8a034c6789a15c065bff8d";
            json lock_alt = lock;
            lock_alt["files"][0]["size"] = big_gguf.size();
            lock_alt["files"][0]["sha256"] = kBigGgufSha;
            FixtureHub::write(repo / "model.json.lock", lock_alt.dump());
            FixtureHub::write(repo / "info.json", "{\"rev\":\"alt-origin\"}");
            FixtureHub::write(remote / "fixture-org/Fixture-GGUF/model.gguf", big_gguf);
            const std::string rev_alt =
                fetch.repository_for(ref_req)->list(ref_req.repo_id).revision.id;
            const fs::path alt_origin_cache = extra / hub.gguf_cache().filename();
            const std::string alt_rev(40, 'a');
            FixtureHub::write(alt_origin_cache / "refs" / "main", alt_rev);
            FixtureHub::write(alt_origin_cache / "snapshots" / alt_rev / "model.gguf", big_gguf);
            const auto origin = alt_origin_cache / "snapshots" / alt_rev / "model.gguf";
            int hash_polls = 0;
            bool started_weight_transfer = false;
            lemon::backends::BackendOpsContext cancel_ctx;
            cancel_ctx.fetch = &fetch;
            cancel_ctx.cancel.should_cancel = [&] {
                // Only count digest polls while the alternate weight is open.
                for (const auto& fd : fs::directory_iterator("/proc/self/fd")) {
                    std::error_code ec;
                    if (fs::equivalent(fd.path(), origin, ec)) return ++hash_polls >= 2;
                }
                return false;
            };
            FixtureHub::write(cache / "refs" / "main", FixtureHub::kSnapshot);
            bool threw_cancel = false;
            try {
                loom::ops()->download_model(
                    FixtureHub::model(), false,
                    [&](const auto& p) {
                        if (p.file == weight.generic_string()) started_weight_transfer = true;
                        return true;
                    },
                    cancel_ctx);
            } catch (const std::exception& e) {
                threw_cancel = std::string(e.what()).find("cancelled") != std::string::npos;
            }
            check("Cancelling during cached-origin verification exits early without transfer or ref change",
                  threw_cancel && hash_polls >= 2 && !started_weight_transfer &&
                      lemon::backends::hf_cache::read_ref_main(cache) == FixtureHub::kSnapshot &&
                      !fs::exists(cache / "snapshots" / rev_alt));

            // Subsequent retry acquires the lock promptly and succeeds.
            loom::ops()->download_model(FixtureHub::model(), false, {}, ctx);
            check("Retry after cancelled cached-origin verification acquires lock and succeeds",
                  FixtureHub::resolved() == cache / "snapshots" / rev_alt);
            FixtureHub::write(repo / "model.json.lock", lock.dump());
            FixtureHub::write(repo / "info.json", "{}");
            FixtureHub::write(remote / "fixture-org/Fixture-GGUF/model.gguf", "GGUFa");
            fs::remove_all(alt_origin_cache);
        }
#endif

#ifndef _WIN32
        if (::geteuid() != 0) {
            const fs::path staging_dir = cache / ".lemonade-loom-update";
            fs::create_directories(staging_dir);
            fs::permissions(staging_dir, fs::perms::none);
            std::string staging_err;
            bool threw_staging_config = false;
            try {
                loom::ops()->download_model(FixtureHub::model(), false, {}, ctx);
            } catch (const lemon::ConfigurationException& e) {
                threw_staging_config = true;
                staging_err = e.what();
            }
            fs::permissions(staging_dir, fs::perms::owner_all);
            check("Unreadable staging metadata reports staging path and never falls back to managed",
                  threw_staging_config &&
                      staging_err.find(".lemonade-loom-update") != std::string::npos &&
                      !fs::exists(hub.bundle_cache()));

            ExtraModelsDirScope no_extra({});
            fs::create_directories(extra / "managed");
            fs::create_directory_symlink(extra / "managed", hub.bundle_cache());
            loom::ops()->download_model(FixtureHub::model(), false, {}, ctx);
            const fs::path managed_snap = FixtureHub::resolved();
            const fs::path managed_tok = managed_snap / "tokenizer.json";
            const fs::path managed_lock = managed_snap / "model.json.lock";
            check("Managed bundle installed before temporary read failure check",
                  !managed_snap.empty() && fs::exists(managed_lock));
            fs::permissions(managed_tok, fs::perms::none);
            const bool failed_while_unreadable = throws_exception([&] {
                loom::ops()->download_model(FixtureHub::model(), false, {}, ctx);
            });
            const bool lock_preserved = fs::exists(managed_lock);
            fs::permissions(managed_tok, fs::perms::owner_read | fs::perms::owner_write);
            check("Temporary read failure preserves installed managed lock and recovers on chmod",
                  failed_while_unreadable && lock_preserved && FixtureHub::downloaded() &&
                      FixtureHub::resolved() == managed_snap);
            FixtureHub::write(managed_tok, "!!");
            fs::remove(managed_snap / "info.json");
            loom::ops()->download_model(FixtureHub::model(), false, {}, ctx);
            std::string error;
            check("A managed pull repairs the same revision through a linked cache root",
                  FixtureHub::resolved() == managed_snap && fs::exists(managed_snap / "info.json") &&
                      lemon::utils::HttpClient::verify_file_digest(
                          managed_tok.string(), "sha256", kTokSha, error));
        }
#endif
    }
    lemon::utils::set_models_dir("");
}

void check_cache_layout() {
    {
        FixtureHub hub("loom_fetch_layout");
        hub.write_bundle();
        hub.write_gguf_snapshot();
        hub.write_ref_main(std::string(40, '9'));
        check("A loom-fetch bundle whose GGUF sits in its own repository is downloaded",
              FixtureHub::downloaded());
        check("It resolves to the complete snapshot, past a refs/main with no snapshot",
              same_path(FixtureHub::resolved(), hub.snapshot()));
    }
    {
        FixtureHub hub("loom_card_only");
        hub.write_card_only();
        hub.write_gguf_snapshot();
        hub.write_ref_main(FixtureHub::kSnapshot);
        check("A snapshot holding only the card is not downloaded", !FixtureHub::downloaded());
        check("A snapshot holding only the card resolves to nothing", FixtureHub::resolved().empty());
    }
    {
        FixtureHub hub("loom_missing_library");
        hub.write_bundle();
        hub.write_gguf_snapshot();
        fs::remove(hub.snapshot() / "program" / "llm.loom");
        check("A snapshot missing a program library is not downloaded", !FixtureHub::downloaded());
    }
    {
        FixtureHub hub("loom_missing_data");
        hub.write_bundle();
        hub.write_gguf_snapshot();
        fs::remove(hub.snapshot() / "weights.loom");
        check("A snapshot missing a program data file is not downloaded", !FixtureHub::downloaded());
    }
    {
        FixtureHub hub("loom_missing_tokenizer");
        hub.write_bundle();
        hub.write_gguf_snapshot();
        fs::remove(hub.snapshot() / "tokenizer.json");
        check("A snapshot missing a locked bundle file is not downloaded", !FixtureHub::downloaded());
    }
    {
        FixtureHub hub("loom_missing_gguf");
        hub.write_bundle();
        check("A bundle whose GGUF is cached nowhere is not downloaded", !FixtureHub::downloaded());
    }
    {
        FixtureHub hub("loom_resized_gguf");
        hub.write_bundle();
        FixtureHub::write(hub.gguf_cache() / "snapshots" / FixtureHub::kGgufRevision / "model.gguf",
                          "truncated");
        check("A cached GGUF of the wrong size does not count", !FixtureHub::downloaded());
    }
    {
        FixtureHub hub("loom_gguf_blob");
        hub.write_bundle();
        FixtureHub::write(hub.gguf_cache() / "blobs" / FixtureHub::kGgufSha256, "gguf");
        check("A GGUF found by its content-addressed blob counts", FixtureHub::downloaded());
    }
    {
        FixtureHub hub("loom_gguf_beside_card");
        hub.write_bundle();
        FixtureHub::write(hub.snapshot() / "parameter" / "model.gguf", "gguf");
        check("A GGUF already beside the card counts", FixtureHub::downloaded());
    }
    {
        FixtureHub hub("loom_old_marker");
        hub.write_bundle();
        hub.write_gguf_snapshot();
        FixtureHub::write(hub.snapshot() / ".lemonade-loom.json", json{{"loom", "v0.1.0"}}.dump());
        check("A legacy SDK marker does not invalidate a complete bundle", FixtureHub::downloaded());
        fs::remove(hub.snapshot() / "tokenizer.json");
        check("A legacy SDK marker does not hide a missing file", !FixtureHub::downloaded());
    }
    {
        FixtureHub hub("loom_newer_card");
        hub.write_bundle();
        hub.write_gguf_snapshot();
        json card = FixtureHub::card();
        card["schema_version"] = loom::kCardSchemaVersion + 1;
        FixtureHub::write(hub.snapshot() / "model.json", card.dump());
        check("A snapshot with a newer card format is not downloaded", !FixtureHub::downloaded());
    }
    {
        FixtureHub hub("loom_snapshot_choice");
        const std::string older(40, '5');
        const std::string newer(40, '6');
        hub.write_bundle(older);
        hub.write_bundle(newer);
        hub.write_gguf_snapshot();
        std::error_code ec;
        const auto now = fs::file_time_type::clock::now();
        fs::last_write_time(hub.snapshot(older), now - std::chrono::hours(48), ec);
        fs::last_write_time(hub.snapshot(newer), now, ec);
        check("Without refs/main the newest complete snapshot serves",
              same_path(FixtureHub::resolved(), hub.snapshot(newer)));
        hub.write_ref_main(older);
        check("refs/main's complete snapshot serves ahead of a newer one",
              same_path(FixtureHub::resolved(), hub.snapshot(older)));
    }
    {
        FixtureHub hub("loom_delete");
        hub.write_bundle();
        hub.write_gguf_snapshot();
        loom::ops()->remove_self_managed_model(FixtureHub::model());
        check("Deleting removes the bundle repository's cache", !fs::exists(hub.bundle_cache()));
        check("Deleting keeps the GGUF repository other tools share", fs::exists(hub.gguf_cache()));
    }
    {
        // Moved as fetched: the bundle carries the weights its card places.
        FixtureHub hub("loom_extra_dir");
        hub.write_bundle();
        FixtureHub::write(hub.snapshot() / "parameter" / "model.gguf", "gguf");
        hub.write_gguf_snapshot();
        hub.write_ref_main(FixtureHub::kSnapshot);
        const fs::path extra = lemon::test::make_scratch_dir("loom_extra_dir_models");
        const fs::path moved = relocate_bundle(hub, extra);
        const fs::path moved_snapshot = moved / "snapshots" / FixtureHub::kSnapshot;
        ExtraModelsDirScope scope(extra);
        check("A bundle moved to extra_models_dir is still downloaded",
              FixtureHub::downloaded());
        check("A bundle moved to extra_models_dir resolves there",
              same_path(FixtureHub::resolved(), moved_snapshot));
        const auto managed_root = hub.bundle_cache().parent_path();
        const auto owner = managed_root / (".lemonade-loom-" + hub.bundle_cache().filename().string());
#ifndef _WIN32
        fs::permissions(managed_root, fs::perms::owner_read | fs::perms::owner_exec);
#endif
        std::string reason;
        try {
            loom::ops()->remove_self_managed_model(FixtureHub::model());
        } catch (const std::exception& error) {
            reason = error.what();
        }
#ifndef _WIN32
        fs::permissions(managed_root, fs::perms::owner_all);
#endif
        check("Refusing an external delete needs no managed lock and names the bundle",
              !fs::exists(owner) && reason.find(lemon::utils::path_to_utf8(moved)) != std::string::npos);
        check("A refused delete keeps the extra-directory bundle", fs::exists(moved_snapshot));
        hub.write_bundle();
        check("A fetched bundle wins over the copy in extra_models_dir",
              same_path(FixtureHub::resolved(), hub.snapshot()));
    }
    {
        FixtureHub hub("loom_extra_dir_partial");
        hub.write_bundle();
        hub.write_gguf_snapshot();
        hub.write_ref_main(FixtureHub::kSnapshot);
        const fs::path extra = lemon::test::make_scratch_dir("loom_extra_dir_partial_models");
        const fs::path moved = relocate_bundle(hub, extra);
        fs::remove(moved / "snapshots" / FixtureHub::kSnapshot / "tokenizer.json");
        ExtraModelsDirScope scope(extra);
        check("An incomplete copy in extra_models_dir is not downloaded",
              !FixtureHub::downloaded());
    }
    {
        FixtureHub hub("loom_extra_dir_relocated");
        hub.write_bundle();
        hub.write_ref_main(FixtureHub::kSnapshot);
        FixtureHub::write(hub.snapshot() / "parameter" / "model.gguf", "gguf");
        const fs::path extra = lemon::test::make_scratch_dir("loom_extra_dir_relocated_models");
        const fs::path moved_bundle = relocate_bundle(hub, extra);
        hub.write_gguf_snapshot();
        fs::copy(hub.gguf_cache(), extra / hub.gguf_cache().filename(),
                 fs::copy_options::recursive);
        fs::remove_all(hub.gguf_cache());
        ExtraModelsDirScope scope(extra);
        check("A bundle and its origin repository both moved to extra_models_dir are downloaded",
              FixtureHub::downloaded());
        check("Both moved repositories resolve inside extra_models_dir",
              same_path(FixtureHub::resolved(),
                        moved_bundle / "snapshots" / FixtureHub::kSnapshot));
    }
    {
        // An extra-directory bundle is not Lemonade's to finish: weights it does
        // not carry stay unfetched, and the managed cache fetches the model.
        FixtureHub hub("loom_extra_dir_missing_weights");
        hub.write_bundle();
        hub.write_gguf_snapshot();
        hub.write_ref_main(FixtureHub::kSnapshot);
        const fs::path extra =
            lemon::test::make_scratch_dir("loom_extra_dir_missing_weights_models");
        relocate_bundle(hub, extra);
        ExtraModelsDirScope scope(extra);
        check("A moved bundle without its weights reads as not downloaded",
              !FixtureHub::downloaded());
    }
    {
        FixtureHub hub("loom_moved_origin_repo");
        hub.write_bundle();
        hub.write_ref_main(FixtureHub::kSnapshot);
        const fs::path extra = lemon::test::make_scratch_dir("loom_moved_origin_repo_models");
        hub.write_gguf_snapshot();
        fs::copy(hub.gguf_cache(), extra / hub.gguf_cache().filename(),
                 fs::copy_options::recursive);
        fs::remove_all(hub.gguf_cache());
        ExtraModelsDirScope scope(extra);
        check("An origin repository moved to extra_models_dir still completes a managed bundle",
              FixtureHub::downloaded());
    }
    {
        // A moved origin repository answers from paths that name their bytes. Its
        // active snapshot points at some revision, so completing from it would read
        // a whole weight file on every listing.
        FixtureHub hub("loom_moved_origin_active");
        hub.write_bundle();
        hub.write_ref_main(FixtureHub::kSnapshot);
        json lock = FixtureHub::lock();
        lock["files"][0]["sha256"] = FixtureHub::kGgufContentSha256;
        FixtureHub::write(hub.snapshot() / "model.json.lock", lock.dump());
        const fs::path extra = lemon::test::make_scratch_dir("loom_moved_origin_active_models");
        const fs::path origin = extra / hub.gguf_cache().filename();
        const std::string revision(40, '4');
        FixtureHub::write(origin / "refs" / "main", revision);
        FixtureHub::write(origin / "snapshots" / revision / "model.gguf", "gguf");
        ExtraModelsDirScope scope(extra);
        check("A moved active snapshot does not complete a managed bundle",
              !FixtureHub::downloaded());
        FixtureHub::write(origin / "blobs" / FixtureHub::kGgufContentSha256, "gguf");
        check("A moved content-addressed blob completes a managed bundle", FixtureHub::downloaded());
    }
    lemon::utils::set_models_dir("");
}

}  // namespace

int main() {
    try {
        check_bundle_plan();
        check_paths();
        check_program_files();
        check_launch_contract();
        check_device_targets();
        check_request_contract();
        check_readiness_contract();
        check_startup_failure_detail();
        check_card_metadata();
        check_installer_contract();
        check_latest_sdk();
        check_sdk_release();
        check_card_format();
        check_descriptor_contract();
        check_system_backend();
        check_catalog_contract();
        check_cache_layout();
        check_bundle_update();
        check_bundle_http_resume();
        check_card_only_and_recovery();
    } catch (const std::exception& error) {
        check(std::string("unexpected exception: ") + error.what(), false);
    }

    if (failures == 0) {
        std::printf("\nAll loom contract checks passed.\n");
        return 0;
    }
    std::printf("\n%d loom contract check(s) failed.\n", failures);
    return 1;
}
