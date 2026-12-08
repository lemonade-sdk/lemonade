// Proves the loom recipe's bundle planning, launch, request shaping, readiness,
// install, catalog and cache layout contracts without a GPU, a network or a
// running loom-serve.

#include "lemon/backends/backend_ops.h"
#include "lemon/backends/backend_utils.h"
#include "lemon/backends/loom/loom.h"
#include "lemon/backends/loom/loom_bundle.h"
#include "lemon/backends/loom/loom_catalog.h"
#include "lemon/backends/loom/loom_server.h"
#include "lemon/error_types.h"
#include "lemon/models/artifact_source.h"
#include "lemon/models/artifact_store.h"
#include "lemon/models/catalog_set.h"
#include "lemon/models/composition.h"
#include "lemon/models/ingest.h"
#include "lemon/models/json_catalog.h"
#include "lemon/models/registry_id.h"
#include "lemon/runtime_config.h"
#include "lemon/utils/http_client.h"
#include "lemon/utils/path_utils.h"
#include "lemon/utils/safe_fs.h"

#include "show_all_models.h"
#include "support/test_state_isolation.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <exception>
#include <filesystem>
#include <fstream>
#include <functional>
#include <future>
#include <iterator>
#include <limits>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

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

bool throws_invalid_request(const std::function<void()>& operation) {
    try {
        operation();
    } catch (const lemon::InvalidRequestException&) {
        return true;
    } catch (const std::exception&) {
        return false;
    }
    return false;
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

    // loom-fun cards give each program entry both the runtime name (`path`) and the
    // bundle file it ships at (`origin`); the bundle-relative one is what is present
    // on disk, while an '@' origin is fetched and placed at `path`.
    const json shipped = json::parse(R"({
      "schema_version": 1,
      "model": {"id": "SenseNova/U1"},
      "programs": {"image-256": {
        "inputs": [{"path": "service.loom",
                    "data": [{"path": "weights.loom", "origin": "policies/image-weights.loom"}],
                    "origin": "programs/image-256/service.loom"}],
        "libraries": [{"path": "generate.loom", "origin": "programs/image-256/generate.loom"},
                      {"path": "program/control.loom", "origin": "@checkpoint/control.loom"}]
      }}
    })");
    check("Program entries list the bundle file their origin names",
          loom::program_files(shipped) ==
              std::vector<std::string>{"programs/image-256/service.loom",
                                       "policies/image-weights.loom",
                                       "programs/image-256/generate.loom",
                                       "program/control.loom"});
}

void check_preset_files() {
    json card = json::parse(R"({
      "schema_version": 1,
      "model": {"id": "org/Model"},
      "programs": {
        "image-256": {
          "inputs": [{"path": "service.loom",
                      "data": [{"path": "weights.loom", "origin": "policies/image-weights.loom"}],
                      "origin": "programs/image-256/service.loom"}],
          "libraries": [{"path": "generate.loom", "origin": "programs/image-256/generate.loom"},
                        "shared.loom"]
        },
        "chat": {
          "inputs": [{"path": "program/prepare.loom", "origin": "programs/chat/prepare.loom"}],
          "libraries": []
        }
      },
      "variants": {
        "bf16": {"services": {"render": {
          "tokenizers": {"prompt": {"path": "tokenizer.json", "origin": "tokenizers/generation.json"}},
          "parameters": {"model": {"files": [
            {"path": "parameter/model.safetensors", "origin": "@checkpoint/model.safetensors"},
            {"path": "parameter/ffn.safetensors", "origin": "parameter/ffn.safetensors"}
          ]}}
        }}}
      },
      "presets": {"image-256": {"service": "render", "variant": "bf16", "programs": "image-256"}}
    })");
    const std::vector<loom::PresetFile> files = loom::preset_files(card, "image-256");
    check("A preset's in-bundle origins are listed for materialization",
          files == std::vector<loom::PresetFile>{
              {"programs/image-256/service.loom", "service.loom"},
              {"policies/image-weights.loom", "weights.loom"},
              {"programs/image-256/generate.loom", "generate.loom"},
              {"tokenizers/generation.json", "tokenizer.json"}});
    check("'@' and self-origin parameter files are not materialized",
          std::none_of(files.begin(), files.end(), [](const loom::PresetFile& file) {
              return file.path.compare(0, 10, "parameter/") == 0;
          }));
    check("An unknown preset materializes nothing", loom::preset_files(card, "nope").empty());
    check("Another preset's program set is not materialized",
          std::none_of(files.begin(), files.end(), [](const loom::PresetFile& file) {
              return file.origin.find("programs/chat/") == 0;
          }));

    card["presets"]["image-256"]["execution"] = {{"width", 1024}, {"height", 1024}};
    card["presets"]["chat"] = {{"service", "chat"}, {"variant", "bf16"}, {"programs", "chat"},
                               {"execution", {{"context_capacity", 1024}}}};
    check("An image preset's fixed geometry is reported",
          loom::preset_image_size(card, "image-256") == "1024x1024");
    check("A chat preset records no image size", loom::preset_image_size(card, "chat").empty());
    check("An unknown preset records no image size", loom::preset_image_size(card, "nope").empty());

    card["programs"]["image-256"]["inputs"].push_back(
        {{"path", "shared.loom"}, {"origin", "policies/linked.loom"}});
    check("A preset file that overwrites a linked library file is rejected", throws_exception([&] {
        (void)loom::preset_files(card, "image-256");
    }));
    card["programs"]["image-256"]["inputs"].erase(
        card["programs"]["image-256"]["inputs"].end() - 1);

    card["programs"]["image-256"]["libraries"].push_back(
        {{"path", "programs/image-256/service.loom"}, {"origin", "programs/image-256/shared.loom"}});
    check("A preset file that overwrites another entry's origin is rejected", throws_exception([&] {
        (void)loom::preset_files(card, "image-256");
    }));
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
    check("Other custom flags keep the recorded size",
          loom::serve_args(gfx1201, true, "--workers=4") == gfx1201.args);
    check("Preload is not added when the card omits it",
          loom::serve_args(gfx1201, true, "") == gfx1201.args);
    const json idle = json::parse(R"({"devices":{"strix-halo":{"quick_start":{
        "preset":"image-256-gfx1151-64gb","device":"amdgpu://0",
        "args":["--pool_backing=elastic","--memory_bytes=68719476736","--memory_prewarm_bytes=8gib",
                "--parameter_idle_ms=0","--workspace_idle_ms=30000"]}}}})");
    const loom::QuickStart elastic = loom::quick_start(idle, loom::kStrixHaloTarget);
    check("Recorded prewarm and idle-expiry flags are served",
          elastic.args == Args({"--pool_backing=elastic", "--memory_bytes=68719476736",
                                "--memory_prewarm_bytes=8gib", "--parameter_idle_ms=0",
                                "--workspace_idle_ms=30000"}));
    check("A custom size drops the recorded prewarm with the recorded pool",
          loom::serve_args(elastic, false, "--memory_bytes=16gib") ==
              Args({"--parameter_idle_ms=0", "--workspace_idle_ms=30000"}));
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
    check("Loom has one experimental native variant",
          support.size() == 1 && support[0].backend == "hrx" &&
              support[0].tier == lemon::BackendTier::Experimental);
    if (support.size() == 1) {
        const auto gpus = support[0].devices.find("amd_gpu");
        check("Loom supports Strix Halo and the R9700's family",
              gpus != support[0].devices.end() && gpus->second.size() == 2 &&
                  gpus->second.count("gfx1151") == 1 && gpus->second.count("gfx120X") == 1);
    }
    check("Loom pulls its own bundles", loom::descriptor.self_manages_downloads);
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
        check("Deleting a bundle stored in extra_models_dir is refused",
              throws_exception([&] { loom::ops()->remove_self_managed_model(FixtureHub::model()); }));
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

json card_with(const json& services) {
    json card = kCard;
    card["services"] = services;
    return card;
}

json info_for(const std::vector<std::string>& targets, const std::string& preset = "chat") {
    json devices = json::object();
    for (const auto& target : targets) {
        devices[target] = {{"quick_start",
                            {{"preset", preset},
                             {"device", "amdgpu://"},
                             {"args", json::array({"--parameter_mode=preload"})}}}};
    }
    return {{"devices", devices}};
}

const json kChatServices = json::parse(R"({"chat": {"kind": "text", "version": 1}})");
const json kImageServices = json::parse(R"({"image": {"kind": "image", "version": 1}})");

json image_card(const json& services = kImageServices) {
    json card = card_with(services);
    card["presets"] = {{"image", {{"execution", {{"context_capacity", 4096}}}}}};
    return card;
}
const json kVideoServices = json::parse(R"({"render": {"kind": "video", "version": 1}})");

void check_bundle_modes() {
    using loom::BundleMode;
    const auto mode = [](const json& services) { return loom::bundle_mode(card_with(services)); };
    check("A text service is a chat bundle", mode(kChatServices) == BundleMode::Chat);
    check("A vision-chat text service is a chat bundle",
          mode(json::parse(R"({"vision-chat": {"kind": "text"}})")) == BundleMode::Chat);
    check("An image service is an image bundle", mode(kImageServices) == BundleMode::Image);
    const json sensenova = json::parse(R"({"render": {"kind": "image", "version": 1},
        "chat": {"kind": "text", "version": 1},
        "vqa": {"kind": "text", "version": 1, "components": {"image": {"version": 1}}}})");
    check("An image service beside chat and vqa services makes an image bundle",
          mode(sensenova) == BundleMode::Image);
    check("An image service beside a video service is unsupported",
          mode(json::parse(R"({"render": {"kind": "image"}, "clip": {"kind": "video"}})")) ==
              BundleMode::Unsupported);
    check("A video service is unsupported", mode(kVideoServices) == BundleMode::Unsupported);
    check("Text beside a video service is unsupported",
          mode(json::parse(R"({"chat": {"kind": "text"}, "render": {"kind": "video"}})")) ==
              BundleMode::Unsupported);
    check("A recognition service is unsupported",
          mode(json::parse(R"({"asr": {"kind": "recognition"}})")) == BundleMode::Unsupported);
    check("Text beside a speech service is unsupported",
          mode(json::parse(R"({"chat": {"kind": "text"}, "tts": {"kind": "speech"}})")) ==
              BundleMode::Unsupported);
    check("A service without a kind is unsupported",
          mode(json::parse(R"({"chat": {"version": 1}})")) == BundleMode::Unsupported);
    check("No services is unsupported", mode(json::object()) == BundleMode::Unsupported);
    check("A card without services is unsupported",
          loom::bundle_mode(json::parse(R"({"schema_version": 1})")) == BundleMode::Unsupported);
    check("A card that is not an object is unsupported",
          loom::bundle_mode(json::array()) == BundleMode::Unsupported);

    const json mixed = card_with(sensenova);
    check("A mixed bundle registered as an image model launches its image preset",
          loom::launch_mode(mixed, true) == BundleMode::Image);
    check("A mixed bundle registered as a chat model launches its chat preset",
          loom::launch_mode(mixed, false) == BundleMode::Chat);
    check("An image-only bundle launches its image preset whatever the row says",
          loom::launch_mode(card_with(kImageServices), false) == BundleMode::Image);
    check("A chat bundle launches its chat preset",
          loom::launch_mode(card_with(kChatServices), true) == BundleMode::Chat);

    check("A loom-serve repository is listable",
          loom::is_listable_repository({"loom", "loom-serve", "gguf"}));
    check("A repository without loom-serve is not listable",
          !loom::is_listable_repository({"loom", "gguf"}));
    check("An upscaler is not listable",
          !loom::is_listable_repository({"loom-serve", "super-resolution", "image-to-image"}));
}

void check_listed_bundles() {
    const std::string repo = "loom-fun/ggml-org-Qwen3.6-27B-loom";
    const auto chat = loom::listed_bundle(repo, kCard, kLock,
                                          info_for({"strix-halo", "radeon-r9700"}));
    check("A chat bundle with Quick starts is listed", chat.has_value());
    check("The listing names it like a registered bundle",
          chat && chat->name == "Qwen3.6-27B-Loom" && chat->repo_id == repo);
    check("A chat bundle is labelled chat", chat && !chat->labels.empty() && chat->labels[0] == "chat" &&
                                                chat->mode == loom::BundleMode::Chat);
    check("Its size is the locked bytes in GB",
          chat && chat->size_gb > 20.1 && chat->size_gb < 20.2);
    check("Its targets are the GPUs that record a Quick start",
          chat && chat->targets == std::set<std::string>({"strix-halo", "radeon-r9700"}));

    json measured = info_for({"strix-halo"});
    measured["devices"]["gfx1201-16gb"] = {{"state", "not_measured"}};
    measured["devices"]["gfx1150"] = {{"state", "unsupported"}};
    const auto partial = loom::listed_bundle(repo, kCard, kLock, measured);
    check("A GPU without a recorded Quick start is not a target",
          partial && partial->targets == std::set<std::string>({"strix-halo"}));

    // The recorded Quick start names the preset the row launches; an image bundle
    // records its image preset.
    const json plain_image_card = image_card();
    const json image_info = info_for({"strix-halo"}, "image");
    const auto image = loom::listed_bundle("loom-fun/Tongyi-MAI-Z-Image-Turbo-loom",
                                           plain_image_card, kLock, image_info);
    check("An image bundle is listed as an image model",
          image && image->mode == loom::BundleMode::Image &&
              image->labels == std::vector<std::string>({"image"}));
    check("An image bundle launches the image preset its Quick start records",
          loom::resolve_quick_start(image_info, plain_image_card, loom::BundleMode::Image,
                                    "strix-halo")
                  .preset == "image");
    check("An image bundle without an edit preset lists no edit target",
          image && image->edit_targets.empty());

    const json mixed_services = json::parse(
        R"({"render": {"kind": "image"}, "chat": {"kind": "text"}, "vqa": {"kind": "text"}})");
    json mixed_card = card_with(mixed_services);
    mixed_card["presets"] = {{"image-r9700", {{"execution", {{"context_capacity", 4096}}}}},
                             {"chat", {{"execution", {{"context_capacity", 4096}}}}}};
    const json mixed_info = info_for({"radeon-r9700"});
    const auto unified = loom::listed_bundle("loom-fun/SenseNova-U1.6-MoT-R9700-loom", mixed_card,
                                             kLock, mixed_info);
    check("A bundle that generates images and also chats is listed as an image model",
          unified && unified->mode == loom::BundleMode::Image &&
              unified->labels == std::vector<std::string>({"image"}) &&
              unified->targets == std::set<std::string>({"radeon-r9700"}));
    check("A mixed bundle runs its image preset, not the chat Quick start it records",
          loom::resolve_quick_start(mixed_info, mixed_card, loom::BundleMode::Image, "radeon-r9700")
                  .preset == "image-r9700");
    check("A mixed card with no image preset for a GPU is not listed as an image model",
          !loom::listed_bundle(
              "loom-fun/SenseNova-U1.6-MoT-R9700-loom",
              card_with(json::parse(R"({"render": {"kind": "image"},
                                       "chat": {"kind": "text"}})")),
              kLock, info_for({"radeon-r9700"})));
    check("A video bundle is not listed",
          !loom::listed_bundle(repo, card_with(kVideoServices), kLock, info_for({"strix-halo"})));
    const auto from_presets = loom::listed_bundle(repo, kCard, kLock, json());
    check("A bundle with no info.json runs on the GPUs its presets name",
          from_presets && from_presets->targets == std::set<std::string>({"strix-halo"}));
    json no_presets = kCard;
    no_presets.erase("presets");
    check("A bundle with neither info.json nor presets is not listed",
          !loom::listed_bundle(repo, no_presets, kLock, json()));
    check("A bundle that runs on no GPU is not listed",
          !loom::listed_bundle(repo, kCard, kLock, json::parse(R"({"devices": {}})")));
    json newer = kCard;
    newer["schema_version"] = loom::kCardSchemaVersion + 1;
    check("A card newer than this Lemonade reads is not listed",
          !loom::listed_bundle(repo, newer, kLock, info_for({"strix-halo"})));
    check("A lock that misses a digest is not listed",
          !loom::listed_bundle(repo, kCard, json::parse(R"({"files": []})"), info_for({"strix-halo"})));
    check("A name that is not a repository id is not listed",
          !loom::listed_bundle("../escape", kCard, kLock, info_for({"strix-halo"})));

    check("A bundle runs on a GPU it records",
          chat && loom::listed_bundle_runs_on(*chat, "radeon-r9700"));
    check("A bundle does not run on a GPU it does not record",
          chat && !loom::listed_bundle_runs_on(*chat, "gfx1201-16gb"));
}

void check_image_requests() {
    const json request = json::parse(R"({"model": "Z-Image-Turbo-Loom", "prompt": "a red fox",
        "size": "384x384", "seed": 7, "steps": 20, "cfg_scale": 3.5, "n": 2})");
    const json body = loom::prepare_image_request(request, "Tongyi-MAI/Z-Image-Turbo");
    check("The served model id replaces the requested name",
          body["model"] == "Tongyi-MAI/Z-Image-Turbo");
    check("The prompt, size and seed reach loom-serve",
          body["prompt"] == "a red fox" && body["size"] == "384x384" && body["seed"] == 7);
    check("Fields loom-serve does not document are dropped",
          !body.contains("steps") && !body.contains("cfg_scale") && !body.contains("n"));
    check("Images come back as base64 unless asked otherwise",
          body["response_format"] == "b64_json");
    check("A requested response format is kept",
          loom::prepare_image_request(json{{"prompt", "x"}, {"response_format", "url"}}, "m")
                  ["response_format"] == "url");
    check("A width and a height make a size",
          loom::prepare_image_request(json{{"prompt", "x"}, {"width", 512}, {"height", 768}}, "m")
                  ["size"] == "512x768");
    check("An explicit size wins over width and height",
          loom::prepare_image_request(
              json{{"prompt", "x"}, {"size", "64x64"}, {"width", 512}, {"height", 768}}, "m")["size"] ==
              "64x64");
    check("A width above the 32-bit range is rejected before the batch starts",
          throws_invalid_request([] {
              (void)loom::validate_image_batch(
                  json::parse(R"({"width": 4294967808, "height": 512})"));
          }));
    check("A height below the 32-bit range is rejected before the batch starts",
          throws_invalid_request([] {
              (void)loom::validate_image_batch(
                  json::parse(R"({"width": 512, "height": -4294967296})"));
          }));
    check("An explicit size skips the width and height it overrides",
          loom::validate_image_batch(json::parse(
              R"({"size": "64x64", "width": 4294967808, "height": -4294967296})")) == 1);
    check("Later images of one request take later seeds",
          loom::prepare_image_request(request, "m", 1)["seed"] == 8);
    const json unseeded = loom::prepare_image_request(json{{"prompt", "x"}}, "m");
    check("An omitted seed produces a seed in range",
          unseeded.contains("seed") && unseeded["seed"] >= 0 && unseeded["seed"] <= 2147483647);
    const json negative_seed = loom::prepare_image_request(json{{"seed", -1}}, "m");
    check("A negative seed produces a seed in range",
          negative_seed.contains("seed") && negative_seed["seed"] >= 0 && negative_seed["seed"] <= 2147483647);
    const json float_batch = json::parse(R"({"n": 2.0, "seed": -1.0})");
    const json float_negative_seed = loom::prepare_image_request(float_batch, "m");
    check("Integral float counts and negative seeds are accepted",
          loom::validate_image_batch(float_batch) == 2 &&
              float_negative_seed["seed"].is_number_integer() && float_negative_seed["seed"] >= 0 &&
              float_negative_seed["seed"] <= 2147483647);
    const json float_seed = loom::prepare_image_request(json{{"seed", 7.0}}, "m", 1)["seed"];
    check("An integral float seed becomes an integer before the image offset is added",
          float_seed.is_number_integer() && float_seed == 8);
    check("A fractional seed is rejected", throws_invalid_request([] {
        (void)loom::validate_image_batch(json{{"seed", 1.5}});
    }));
    constexpr auto max_seed = std::numeric_limits<std::int64_t>::max();
    const auto oversized_seed = static_cast<std::uint64_t>(max_seed) + 1;
    check("A seed above INT64_MAX is rejected", throws_invalid_request([&] {
        (void)loom::prepare_image_request(json{{"seed", oversized_seed}}, "m");
    }));
    check("A batch whose last seed exceeds INT64_MAX is rejected",
          throws_invalid_request([&] {
              (void)loom::validate_image_batch(json{{"seed", max_seed}, {"n", 2}});
          }));
    const json last_seed_at_limit = {{"seed", max_seed - 1}, {"n", 2}};
    check("A batch can use INT64_MAX as its last seed",
          loom::validate_image_batch(last_seed_at_limit) == 2 &&
              loom::prepare_image_request(last_seed_at_limit, "m", 1)["seed"] == max_seed);
    check("A float seed above INT64_MAX is rejected before the batch starts",
          throws_invalid_request([] {
              (void)loom::validate_image_batch(
                  json::parse(R"({"seed": 9223372036854775808.0})"));
          }));
    check("A float seed below INT64_MIN is rejected", throws_invalid_request([] {
        (void)loom::validate_image_batch(json{{"seed", -0x1.0000000000001p63}});
    }));

    check("One image is the default", loom::image_count(json::object()) == 1);
    check("n sets the image count", loom::image_count(json{{"n", 3}}) == 3);
    check("n below one is one", loom::image_count(json{{"n", 0}}) == 1);
    check("A non-integer n is one", loom::image_count(json{{"n", "2"}}) == 1);
    check("A float n at the batch limit is accepted", loom::validate_image_batch(json{{"n", 10.0}}) == 10);
    check("A fractional n is rejected", throws_invalid_request([] {
        (void)loom::validate_image_batch(json{{"n", 2.5}});
    }));
    check("A float n above the batch limit is rejected", throws_invalid_request([] {
        (void)loom::validate_image_batch(json::parse(R"({"n": 11.0})"));
    }));

    const json first = json::parse(R"({"created": 1, "data": [{"b64_json": "AA"}]})");
    const json second = json::parse(R"({"created": 2, "data": [{"b64_json": "BB"}]})");
    const json merged = loom::merge_image_responses({first, second});
    check("Responses merge into one data list in order",
          merged["data"] == json::parse(R"([{"b64_json": "AA"}, {"b64_json": "BB"}])") &&
              merged.contains("created"));
    const json failure = json::parse(R"({"error": {"message": "bad size"}})");
    check("An error response is returned as it is",
          loom::merge_image_responses({first, failure}) == failure);
    check("A response without data is an error",
          loom::merge_image_responses({json::object()}).contains("error"));
}

struct FakeHub {
    std::mutex mutex;
    std::map<std::string, loom::TextResponse> routes;
    std::vector<std::string> requests;

    loom::CatalogTransport transport() {
        loom::CatalogTransport transport;
        transport.list_url = "https://hub.test/api/models?author=loom-fun";
        transport.get = [this](const std::string& url, std::atomic<bool>*) {
            std::lock_guard<std::mutex> lock(mutex);
            requests.push_back(url);
            const auto it = routes.find(url);
            if (it != routes.end()) return it->second;
            loom::TextResponse missing;
            missing.status = 404;
            return missing;
        };
        transport.file_url = [](const std::string& repo, const std::string& revision,
                                const std::string& path) {
            return "https://hub.test/" + repo + "/resolve/" + revision + "/" + path;
        };
        transport.refs_url = [](const std::string& repo) {
            return "https://hub.test/api/models/" + repo + "/refs";
        };
        return transport;
    }

    void put(const std::string& url, const json& body, int status = 200) {
        std::lock_guard<std::mutex> lock(mutex);
        loom::TextResponse response;
        response.status = status;
        response.body = body.dump();
        routes[url] = response;
    }

    void put_status(const std::string& url, int status) {
        std::lock_guard<std::mutex> lock(mutex);
        loom::TextResponse response;
        response.status = status;
        routes[url] = response;
    }

    void drop(const std::string& url) {
        std::lock_guard<std::mutex> lock(mutex);
        routes.erase(url);
    }

    void add_bundle(const std::string& repo, const std::string& sha, const json& card,
                    const json& info) {
        const std::string base = "https://hub.test/" + repo + "/resolve/" + sha + "/";
        put(base + "model.json", card);
        put(base + "model.json.lock", kLock);
        put(base + "info.json", info);
    }

    void list(const json& entries) { put("https://hub.test/api/models?author=loom-fun", entries); }

    size_t request_count() {
        std::lock_guard<std::mutex> lock(mutex);
        return requests.size();
    }

    void reset_requests() {
        std::lock_guard<std::mutex> lock(mutex);
        requests.clear();
    }
};

json listing_entry(const std::string& repo, const std::string& sha,
                   const std::vector<std::string>& tags = {"loom", "loom-serve"}) {
    return {{"id", repo}, {"sha", sha}, {"tags", tags}};
}

std::set<std::string> repo_ids(const std::vector<loom::ListedBundle>& bundles) {
    std::set<std::string> ids;
    for (const auto& bundle : bundles) ids.insert(bundle.repo_id);
    return ids;
}

loom::CatalogOptions test_options() {
    loom::CatalogOptions options;
    options.ttl = std::chrono::seconds(0);
    options.retry_after = std::chrono::seconds(0);
    options.workers = 4;
    return options;
}

void check_bundle_catalog() {
    const fs::path dir = lemon::test::make_scratch_dir("loom-catalog");
    const fs::path cache = lemon::test::state_dir() / "loom" / "bundle-catalog.json";
    const json both = info_for({"strix-halo", "radeon-r9700"});

    FakeHub hub;
    hub.list(json::array({
        listing_entry("loom-fun/chat-loom", "s1"),
        listing_entry("loom-fun/image-loom", "s2"),
        listing_entry("loom-fun/video-loom", "s3"),
        listing_entry("loom-fun/gguf-only", "s4"),
        listing_entry("loom-fun/no-device-loom", "s5"),
        listing_entry("loom-fun/untagged-loom", "s6", {"loom"}),
        listing_entry("loom-fun/upscaler-loom", "s7", {"loom-serve", "super-resolution"}),
        listing_entry("loom-fun/extra-loom", "s8"),
    }));
    hub.add_bundle("loom-fun/chat-loom", "s1", card_with(kChatServices), both);
    hub.add_bundle("loom-fun/image-loom", "s2", image_card(),
                   info_for({"strix-halo", "radeon-r9700"}, "image"));
    hub.add_bundle("loom-fun/video-loom", "s3", card_with(kVideoServices), both);
    json no_presets = card_with(kChatServices);
    no_presets.erase("presets");
    hub.add_bundle("loom-fun/no-device-loom", "s5", no_presets, json::object());
    hub.add_bundle("loom-fun/untagged-loom", "s6", card_with(kChatServices), both);
    hub.add_bundle("loom-fun/upscaler-loom", "s7", card_with(kImageServices), both);
    hub.add_bundle("loom-fun/extra-loom", "s8", card_with(kChatServices), both);

    {
        const fs::path blocker = dir / "blocked";
        FixtureHub::write(blocker, "not a directory");
        const fs::path unwritable = blocker / "bundle-catalog.json";
        loom::BundleCatalog catalog(unwritable, test_options());
        (void)catalog.refresh(hub.transport());
        check("A failed cache write leaves no cache", !fs::exists(unwritable));
        fs::remove(blocker);
        (void)catalog.refresh(hub.transport());
        check("An unchanged refresh retries a cache write that failed", fs::exists(unwritable));
        loom::BundleCatalog reread(unwritable, test_options());
        check("The retried cache holds the listed bundles", reread.cached().size() == 3);
    }

    {
        loom::BundleCatalog catalog(cache, test_options());
        const auto bundles = catalog.refresh(hub.transport());
        check("The catalog lists the chat and image bundles only",
              repo_ids(bundles) == std::set<std::string>({"loom-fun/chat-loom", "loom-fun/image-loom",
                                                         "loom-fun/extra-loom"}));
        check("An empty detected target matches no bundle when filtering",
              std::none_of(bundles.begin(), bundles.end(), [](const loom::ListedBundle& bundle) {
                  return loom::listed_bundle_runs_on(bundle, "");
              }));
        {
            const ShowAllModels unfiltered;
            const auto discovered = loom::ops()->discover_models({});
            std::set<std::string> checkpoints;
            for (const auto& model : discovered) {
                checkpoints.insert(model.checkpoint());
            }
            check("Unfiltered discovery lists every bundle in the catalog",
                  checkpoints == repo_ids(bundles));

            const auto& huggingface = lemon::models::huggingface_descriptor().id;
            auto default_source = lemon::models::modelscope_descriptor().id;
            lemon::models::ModelIngest::Deps deps{};
            deps.default_registry_source = [&default_source] { return default_source; };
            const lemon::models::ModelIngest ingest(deps);
            check("A discovered Loom bundle resolves to Hugging Face with a ModelScope default",
                  !discovered.empty() && ingest.download_source_for(discovered.front()) == huggingface);
            default_source = huggingface;
            check("A discovered Loom bundle resolves to Hugging Face with a Hugging Face default",
                  !discovered.empty() && ingest.download_source_for(discovered.front()) == huggingface);
        }

        hub.reset_requests();
        const auto again = catalog.refresh(hub.transport());
        check("A second refresh with unchanged revisions asks only for the listing",
              hub.request_count() == 1 && repo_ids(again) == repo_ids(bundles));

        hub.add_bundle("loom-fun/chat-loom", "s1b", card_with(kChatServices),
                       info_for({"strix-halo", "radeon-r9700", "gfx1201-16gb"}));
        hub.list(json::array({
            listing_entry("loom-fun/chat-loom", "s1b"),
            listing_entry("loom-fun/image-loom", "s2"),
            listing_entry("loom-fun/video-loom", "s3"),
            listing_entry("loom-fun/gguf-only", "s4"),
            listing_entry("loom-fun/no-device-loom", "s5"),
        }));
        hub.reset_requests();
        const auto moved = catalog.refresh(hub.transport());
        check("Only a repository whose revision moved is read again", hub.request_count() == 4);
        const auto chat = std::find_if(moved.begin(), moved.end(), [](const loom::ListedBundle& b) {
            return b.repo_id == "loom-fun/chat-loom";
        });
        check("The moved bundle shows its new targets",
              chat != moved.end() && chat->targets.count("gfx1201-16gb") == 1);
        check("A listed bundle that left the listing is pruned",
              repo_ids(moved) ==
                  std::set<std::string>({"loom-fun/chat-loom", "loom-fun/image-loom"}));
    }

    {
        FakeHub down;
        down.put_status("https://hub.test/api/models?author=loom-fun", 503);
        loom::BundleCatalog restarted(cache, test_options());
        check("A restart serves the catalog cached on disk when the hub is down",
              repo_ids(restarted.refresh(down.transport())) ==
                  std::set<std::string>({"loom-fun/chat-loom", "loom-fun/image-loom"}));
        loom::BundleCatalog offline(cache, test_options());
        check("An offline catalog reads the disk cache without a request",
              repo_ids(offline.cached()) ==
                      std::set<std::string>({"loom-fun/chat-loom", "loom-fun/image-loom"}) &&
                  down.request_count() == 1);
    }

    {
        const std::string repo = "loom-fun/chat-loom";
        const std::string sha = "s1";
        const fs::path legacy_cache = dir / "legacy.json";
        const json bundle = {{"repo_id", repo},
                             {"name", "chat-loom"},
                             {"labels", json::array()},
                             {"mode", "chat"},
                             {"size_gb", 1.0},
                             {"targets", {"strix-halo", "radeon-r9700"}}};
        const json document = {{"schema", 3},
                               {"repos", {{repo, {{"sha", sha}, {"bundle", bundle}}}}}};
        std::ofstream(legacy_cache) << document.dump();

        json info = both;
        info["devices"]["radeon-r9700"]["quick_start"]["device"] = "cpu";
        FakeHub legacy;
        legacy.list(json::array({listing_entry(repo, sha)}));
        loom::BundleCatalog migrated(legacy_cache, test_options());
        const auto offline = migrated.cached();
        check("An offline catalog keeps the schema-3 bundle without its old targets",
              offline.size() == 1 && offline.front().repo_id == repo &&
                  offline.front().targets.empty() && offline.front().targets_unverified &&
                  !loom::listed_bundle_runs_on(offline.front(), "radeon-r9700"));

        const auto transport = legacy.transport();
        legacy.put_status(transport.file_url(repo, sha, "model.json"), 503);
        check("A failed revalidation keeps the legacy bundle cached",
              repo_ids(migrated.refresh(transport)) == std::set<std::string>{repo});
        loom::BundleCatalog restarted(legacy_cache, test_options());
        const auto saved = restarted.cached();
        check("The unverified bundle survives a restart without its old targets",
              saved.size() == 1 && saved.front().targets_unverified && saved.front().targets.empty());

        legacy.add_bundle(repo, sha, card_with(kChatServices), info);
        const auto refreshed = restarted.refresh(transport);
        check("A schema-3 row is revalidated at the same SHA",
              refreshed.size() == 1 && !refreshed.front().targets_unverified &&
                  refreshed.front().targets == std::set<std::string>{"strix-halo"});
    }

    {
        FakeHub flaky;
        flaky.list(json::array({listing_entry("loom-fun/chat-loom", "s1")}));
        const std::string base = "https://hub.test/loom-fun/chat-loom/resolve/s1/";
        flaky.put(base + "model.json", card_with(kChatServices));
        flaky.put_status(base + "model.json.lock", 503);
        loom::BundleCatalog catalog(dir / "flaky.json", test_options());
        check("A transient failure leaves the repository out", catalog.refresh(flaky.transport()).empty());
        flaky.put_status(base + "model.json.lock", 200);
        check("A malformed lock leaves the repository out", catalog.refresh(flaky.transport()).empty());
        flaky.put(base + "model.json.lock", kLock);
        flaky.put(base + "info.json", both);
        check("The lock is retried at the same SHA after a malformed HTTP 200",
              catalog.refresh(flaky.transport()).size() == 1);
    }

    {
        FakeHub paged;
        paged.put("https://hub.test/api/models?author=loom-fun", json::array({listing_entry("loom-fun/chat-loom", "s1")}));
        {
            std::lock_guard<std::mutex> lock(paged.mutex);
            paged.routes["https://hub.test/api/models?author=loom-fun"].headers["link"] =
                "<https://hub.test/api/models?author=loom-fun&cursor=2>; rel=\"next\"";
        }
        paged.put("https://hub.test/api/models?author=loom-fun&cursor=2",
                  json::array({listing_entry("loom-fun/image-loom", "s2")}));
        paged.add_bundle("loom-fun/chat-loom", "s1", card_with(kChatServices), both);
        paged.add_bundle("loom-fun/image-loom", "s2", image_card(),
                         info_for({"strix-halo", "radeon-r9700"}, "image"));
        loom::BundleCatalog catalog(dir / "paged.json", test_options());
        check("The catalog follows the listing's next page",
              repo_ids(catalog.refresh(paged.transport())) ==
                  std::set<std::string>({"loom-fun/chat-loom", "loom-fun/image-loom"}));

        FakeHub hostile;
        hostile.put("https://hub.test/api/models?author=loom-fun", json::array({listing_entry("loom-fun/chat-loom", "s1")}));
        {
            std::lock_guard<std::mutex> lock(hostile.mutex);
            hostile.routes["https://hub.test/api/models?author=loom-fun"].headers["link"] =
                "<https://elsewhere.test/api/models?cursor=2>; rel=\"next\"";
        }
        hostile.add_bundle("loom-fun/chat-loom", "s1", card_with(kChatServices), both);
        loom::BundleCatalog guarded(dir / "hostile.json", test_options());
        check("A next page on another host is refused before it is requested",
              guarded.refresh(hostile.transport()).empty() && hostile.request_count() == 1);
    }

    {
        json newer = card_with(kChatServices);
        newer["schema_version"] = loom::kCardSchemaVersion + 1;
        FakeHub tagged;
        tagged.list(json::array({listing_entry("loom-fun/chat-loom", "s1")}));
        tagged.add_bundle("loom-fun/chat-loom", "s1", newer, both);
        const std::string refs_url = "https://hub.test/api/models/loom-fun/chat-loom/refs";
        loom::BundleCatalog catalog(dir / "tagged.json", test_options());
        tagged.put_status(refs_url, 503);
        check("A transient refs failure leaves the repository out",
              catalog.refresh(tagged.transport()).empty());
        tagged.put_status(refs_url, 200);
        check("A malformed refs response leaves the repository out",
              catalog.refresh(tagged.transport()).empty());
        tagged.put(refs_url, json::parse(R"({"tags": [null]})"));
        check("A malformed tag entry leaves the repository out",
              catalog.refresh(tagged.transport()).empty());
        tagged.put(refs_url, json::parse(
            R"({"tags": [{"name": "v0.3.0"}, {"name": "v0.2.0"}, {"name": "v0.1.0"},
                          {"name": "latest"}]})"));
        const std::string newest_base = "https://hub.test/loom-fun/chat-loom/resolve/v0.2.0/";
        const std::string older_base = "https://hub.test/loom-fun/chat-loom/resolve/v0.1.0/";
        tagged.put("https://hub.test/loom-fun/chat-loom/resolve/v0.3.0/model.json", newer);
        tagged.put(newest_base + "model.json", card_with(kChatServices));
        tagged.put(newest_base + "model.json.lock", kLock);
        tagged.put(newest_base + "info.json", info_for({"strix-halo"}));
        tagged.put(older_base + "model.json", card_with(kChatServices));
        tagged.put(older_base + "model.json.lock", kLock);
        tagged.put(older_base + "info.json", both);
        const auto tagged_bundles = catalog.refresh(tagged.transport());
        check("The refs response is retried at the same SHA and uses the newest readable SDK tag",
              tagged_bundles.size() == 1 &&
                  tagged_bundles.front().targets == std::set<std::string>({"strix-halo"}));

        tagged.drop(newest_base + "model.json");
        tagged.drop(older_base + "model.json");
        loom::BundleCatalog none(dir / "tagged-none.json", test_options());
        check("A repository with no readable card or tag is not listed",
              none.refresh(tagged.transport()).empty());

        tagged.drop(refs_url);
        loom::BundleCatalog missing_refs(dir / "missing-refs.json", test_options());
        check("A refs 404 leaves the repository out", missing_refs.refresh(tagged.transport()).empty());
        tagged.reset_requests();
        check("A refs 404 settles the repository at its current SHA",
              missing_refs.refresh(tagged.transport()).empty() && tagged.request_count() == 1);
    }
}

void check_discovery_names() {
    const ShowAllModels unfiltered;
    std::map<std::string, lemon::ModelInfo> claimed;
    lemon::backends::BackendOpsContext ctx;
    ctx.claimed_models = &claimed;
    const auto chat_name = [&] {
        const auto discovered = loom::ops()->discover_models(ctx);
        const auto chat = std::find_if(discovered.begin(), discovered.end(), [](const auto& model) {
            return model.checkpoint() == "loom-fun/chat-loom";
        });
        return chat == discovered.end() ? std::string{} : chat->model_name;
    };
    check("Loom discovery keeps a free preferred name", chat_name() == "chat-Loom");
    claimed["chat-Loom"].model_name = "chat-Loom";
    check("Loom discovery uses a free numbered suffix", chat_name() == "chat-Loom-2");
    claimed["user.chat-Loom-2"].model_name = "user.chat-Loom-2";
    check("Loom discovery skips a suffix claimed by a registered model", chat_name() == "chat-Loom-3");
}

void check_background_catalog() {
    const fs::path dir = lemon::test::make_scratch_dir("loom-catalog-poll");
    const json both = info_for({"strix-halo", "radeon-r9700"});

    FakeHub hub;
    hub.list(json::array({listing_entry("loom-fun/chat-loom", "s1")}));
    hub.add_bundle("loom-fun/chat-loom", "s1", card_with(kChatServices), both);

    std::atomic<int> announced{0};
    {
        loom::BundleCatalog catalog(dir / "poll.json", test_options());
        const auto cold = catalog.poll(hub.transport(), [&] { ++announced; });
        check("A cold poll returns at once with nothing listed yet", cold.empty());
        catalog.wait_idle();
        check("The refresh announces the bundles it found", announced == 1);
        check("The next poll lists them", catalog.poll(hub.transport(), [&] { ++announced; }).size() == 1);
        catalog.wait_idle();
        check("A refresh that changes nothing announces nothing", announced == 1);
    }

    {
        std::mutex gate_mutex;
        std::condition_variable gate;
        bool open = false;
        bool timed_out = false;
        FakeHub slow;
        slow.list(json::array({listing_entry("loom-fun/chat-loom", "s1")}));
        slow.add_bundle("loom-fun/chat-loom", "s1", card_with(kChatServices), both);
        loom::CatalogTransport transport = slow.transport();
        const auto inner = transport.get;
        transport.get = [&](const std::string& url, std::atomic<bool>* stop) {
            std::unique_lock<std::mutex> lock(gate_mutex);
            if (!gate.wait_for(lock, std::chrono::seconds(5),
                               [&] { return open || (stop != nullptr && stop->load()); })) {
                timed_out = true;
                return loom::TextResponse{};
            }
            lock.unlock();
            return inner(url, stop);
        };

        std::atomic<int> first{0};
        std::atomic<int> second{0};
        loom::BundleCatalog catalog(dir / "slow.json", test_options());
        catalog.poll(transport, [&] { ++first; });
        catalog.poll(transport, [&] { ++second; });
        bool waited = false;
        {
            std::lock_guard<std::mutex> lock(gate_mutex);
            waited = timed_out;
            open = true;
        }
        gate.notify_all();
        check("A poll never waits for the network", !waited);
        catalog.wait_idle();
        check("The transport gate opened before its deadline", !timed_out);
        check("A refresh notifies only the first poll", first == 1 && second == 0);
    }

    {
        FakeHub stuck;
        loom::CatalogTransport transport = stuck.transport();
        std::promise<void> entered;
        auto entry = entered.get_future();
        std::atomic<bool> cancelled{false};
        transport.get = [&](const std::string&, std::atomic<bool>* stop) {
            if (stop == nullptr || stop->load()) return loom::TextResponse{};

            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
            entered.set_value();
            while (!stop->load() && std::chrono::steady_clock::now() < deadline) {
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
            cancelled = stop->load();
            return loom::TextResponse{};
        };
        {
            loom::BundleCatalog catalog(dir / "stuck.json", test_options());
            catalog.poll(transport, nullptr);
            check("The transport starts before catalog destruction",
                  entry.wait_for(std::chrono::seconds(5)) == std::future_status::ready);
        }
        check("Destroying a catalog cancels a request in flight", cancelled);
    }
}

json card_with_presets(const std::vector<std::string>& names, const json& services = kChatServices) {
    json presets = json::object();
    for (const auto& name : names) presets[name] = {{"execution", {{"context_capacity", 4096}}}};
    json card = card_with(services);
    card["presets"] = presets;
    return card;
}

std::string inflation_bomb_png(std::size_t inflated_bytes) {
    std::string deflate;
    std::uint32_t bits = 0;
    int count = 0;
    const auto put = [&](std::uint32_t value, int width) {
        bits |= value << count;
        count += width;
        while (count >= 8) {
            deflate.push_back(static_cast<char>(bits & 0xff));
            bits >>= 8;
            count -= 8;
        }
    };
    const auto put_code = [&](std::uint32_t code, int width) {
        for (int bit = width - 1; bit >= 0; --bit) put((code >> bit) & 1, 1);
    };
    put(1, 1);
    put(1, 2);
    put_code(0x30, 8);
    for (std::size_t written = 1; written <= inflated_bytes; written += 258) {
        put_code(0xc5, 8);
        put_code(0, 5);
    }
    put_code(0, 7);
    if (count > 0) put(0, 8 - count);

    const auto be32 = [](std::uint32_t value) {
        std::string out(4, '\0');
        for (int i = 0; i < 4; ++i) out[i] = static_cast<char>((value >> (24 - 8 * i)) & 0xff);
        return out;
    };
    const auto chunk = [&](const char* type, const std::string& data) {
        return be32(static_cast<std::uint32_t>(data.size())) + type + data + be32(0);
    };
    const std::string header = be32(1) + be32(1) + std::string("\x08\x02\x00\x00\x00", 5);
    return std::string("\x89PNG\r\n\x1a\n", 8) + chunk("IHDR", header) +
           chunk("IDAT", std::string("\x78\x01", 2) + deflate) + chunk("IEND", "");
}

void check_edit_presets() {
    const json card =
        card_with_presets({"image-r9700", "edit", "edit-2mp-gfx1201-32gb", "chat"}, kImageServices);
    check("An edit preset names its GPU like an image preset",
          loom::edit_preset_for_target(card, "radeon-r9700") == "edit-2mp-gfx1201-32gb");
    check("A plain edit preset is the Strix Halo one",
          loom::edit_preset_for_target(card, "strix-halo") == "edit");
    check("A GPU with no edit preset gets none",
          loom::edit_preset_for_target(card, "gfx1201-16gb").empty());
    check("A card with an edit preset says so", loom::card_has_edit_preset(card));
    check("A card without one does not",
          !loom::card_has_edit_preset(card_with_presets({"image-r9700"}, kImageServices)));

    json sized = card_with_presets({"image-r9700", "edit-2mp-gfx1201-32gb"}, kImageServices);
    sized["presets"]["image-r9700"]["execution"] = {{"width", 2048}, {"height", 2048}};
    sized["presets"]["edit-2mp-gfx1201-32gb"]["execution"] = {{"width", 2048}, {"height", 2048}};
    int width = 0;
    int height = 0;
    check("A preset's geometry reads back", loom::preset_geometry(sized, "edit-2mp-gfx1201-32gb", width, height) &&
                                               width == 2048 && height == 2048);
    check("A preset without geometry reports none",
          !loom::preset_geometry(card_with_presets({"edit"}, kImageServices), "edit", width, height));

    auto edit_geometry = loom::edit_preset_geometry(sized, "edit-2mp-gfx1201-32gb");
    check("Legacy edits use the output size for the reference",
          edit_geometry && edit_geometry->reference_width == 2048 &&
              edit_geometry->reference_height == 2048 && !edit_geometry->bicubic_reference);
    auto& edit = sized["presets"]["edit-2mp-gfx1201-32gb"];
    edit["x-reference-image"] = {{"width", 992}, {"height", 992}};
    edit_geometry = loom::edit_preset_geometry(sized, "edit-2mp-gfx1201-32gb");
    check("An edit preset can fix a different reference size without changing the output",
          edit_geometry && edit_geometry->width == 2048 && edit_geometry->height == 2048 &&
              edit_geometry->reference_width == 992 && edit_geometry->reference_height == 992 &&
              edit_geometry->bicubic_reference &&
              loom::preset_image_size(sized, "edit-2mp-gfx1201-32gb") == "2048x2048");
    edit["x-reference-image"].erase("height");
    check("An incomplete reference geometry does not silently use the output size",
          !loom::edit_preset_geometry(sized, "edit-2mp-gfx1201-32gb"));
    edit["x-reference-image"] = {{"width", -1}, {"height", 992}};
    check("Negative reference dimensions reject",
          !loom::edit_preset_geometry(sized, "edit-2mp-gfx1201-32gb"));

    const json registration =
        loom::edit_registration("m-edit", "/cache/presets/rev-edit", "edit-256");
    check("An edit deployment registers its card with an absolute base directory",
          registration["base_directory"] == "/cache/presets/rev-edit" &&
              registration["model"]["path"] == "/cache/presets/rev-edit/model.json" &&
              registration["model"]["preset"] == "edit-256" && registration["name"] == "m-edit" &&
              registration["definition"]["kind"] == "image");

    json huge_reference = card_with_presets({"image", "edit"}, kImageServices);
    huge_reference["presets"]["edit"]["execution"] = {{"width", 256}, {"height", 256}};
    huge_reference["presets"]["edit"]["x-reference-image"] = {{"width", 16384}, {"height", 16384}};
    check("An edit preset with an oversized reference is not offered",
          !loom::edit_preset_geometry(huge_reference, "edit"));
    huge_reference["presets"]["edit"]["x-reference-image"] = {{"width", 2048}, {"height", 1024}};
    check("An edit preset with a practical reference size is offered",
          loom::edit_preset_geometry(huge_reference, "edit").has_value());
    check("Packing refuses a reference size beyond the budget",
          throws_exception([] { (void)loom::pack_edit_prompt("x", 8192, 8192, "x"); }));
    const json image_reply = {{"data", json::array({{{"b64_json", "AA=="}}})}};
    check("A reply without an image fails the batch",
          loom::merge_image_responses({image_reply, json{{"data", json::array()}}})
              .contains("error"));
    check("Replies with one image each are merged in order",
          loom::merge_image_responses({image_reply, image_reply})["data"].size() == 2);

    check("Hex encoding is lowercase",
          loom::hex_encode(reinterpret_cast<const unsigned char*>("\x00\xab\xff\x5a"), 4) == "00abff5a");

    // A 1x1 red PNG, resized to 2x2: the wire prompt is 12 bytes of ff0000 plus the instruction.
    static const unsigned char kRedPixelPng[] = {
        0x89, 0x50, 0x4e, 0x47, 0x0d, 0x0a, 0x1a, 0x0a, 0x00, 0x00, 0x00, 0x0d, 0x49, 0x48, 0x44,
        0x52, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x01, 0x08, 0x02, 0x00, 0x00, 0x00, 0x90,
        0x77, 0x53, 0xde, 0x00, 0x00, 0x00, 0x0c, 0x49, 0x44, 0x41, 0x54, 0x78, 0x9c, 0x63, 0xf8,
        0xcf, 0xc0, 0x00, 0x00, 0x03, 0x01, 0x01, 0x00, 0xc9, 0xfe, 0x92, 0xef, 0x00, 0x00, 0x00,
        0x00, 0x49, 0x45, 0x4e, 0x44, 0xae, 0x42, 0x60, 0x82};
    const std::string png(reinterpret_cast<const char*>(kRedPixelPng), sizeof(kRedPixelPng));
    const std::string wire = loom::pack_edit_prompt(png, 2, 2, "make it blue");
    check("An edit prompt is the hex-packed reference plus the instruction",
          wire == "ff0000ff0000ff0000ff0000make it blue");
    // A 4x4 image with one lit pixel per corner row and column, downsampled to 1x1:
    // Catmull-Rom weights the corners differently from the default filter.
    static const unsigned char kCornerPixelsPng[] = {
        0x89, 0x50, 0x4e, 0x47, 0x0d, 0x0a, 0x1a, 0x0a, 0x00, 0x00, 0x00, 0x0d, 0x49, 0x48, 0x44,
        0x52, 0x00, 0x00, 0x00, 0x04, 0x00, 0x00, 0x00, 0x04, 0x08, 0x02, 0x00, 0x00, 0x00, 0x26,
        0x93, 0x09, 0x29, 0x00, 0x00, 0x00, 0x12, 0x49, 0x44, 0x41, 0x54, 0x78, 0x9c, 0x63, 0xf8,
        0xcf, 0x80, 0x06, 0x08, 0x08, 0xfc, 0xff, 0xff, 0x1f, 0x00, 0x6b, 0xc8, 0x05, 0xfb, 0xdc,
        0x2f, 0x2e, 0xc6, 0x00, 0x00, 0x00, 0x00, 0x49, 0x45, 0x4e, 0x44, 0xae, 0x42, 0x60, 0x82};
    const std::string corners(reinterpret_cast<const char*>(kCornerPixelsPng),
                              sizeof(kCornerPixelsPng));
    check("A bicubic reference downsamples with Catmull-Rom",
          loom::pack_edit_prompt(corners, 1, 1, "x", true) == "222020x");
    check("The default reference filter differs from Catmull-Rom on a downsample",
          loom::pack_edit_prompt(corners, 1, 1, "x") == "292121x");
    bool threw = false;
    try {
        (void)loom::pack_edit_prompt("not an image", 2, 2, "x");
    } catch (const std::exception&) {
        threw = true;
    }
    check("An undecodable reference rejects", threw);
    // IHDR claims 16385x1, one pixel past the side limit, and the IDAT header lets the
    // header read succeed, so only the reference budget can reject this image.
    static const unsigned char kWidePng[] = {
        0x89, 0x50, 0x4e, 0x47, 0x0d, 0x0a, 0x1a, 0x0a, 0x00, 0x00, 0x00, 0x0d, 0x49, 0x48, 0x44,
        0x52, 0x00, 0x00, 0x40, 0x01, 0x00, 0x00, 0x00, 0x01, 0x08, 0x02, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x49, 0x44, 0x41, 0x54};
    std::string oversize_reason;
    try {
        (void)loom::pack_edit_prompt(
            std::string(reinterpret_cast<const char*>(kWidePng), sizeof(kWidePng)), 992, 992, "x");
    } catch (const std::exception& error) {
        oversize_reason = error.what();
    }
    check("An oversized reference rejects before it is decoded",
          oversize_reason.find("too large") != std::string::npos);

    static const unsigned char kCgbiRedPixelPng[] = {
        0x89, 0x50, 0x4e, 0x47, 0x0d, 0x0a, 0x1a, 0x0a, 0x00, 0x00, 0x00, 0x04, 0x43, 0x67, 0x42,
        0x49, 0x50, 0x00, 0x20, 0x02, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x0d, 0x49, 0x48,
        0x44, 0x52, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x01, 0x08, 0x02, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x09, 0x49, 0x44, 0x41, 0x54, 0x01, 0x04, 0x00,
        0xfb, 0xff, 0x00, 0x00, 0x00, 0xff, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x49,
        0x45, 0x4e, 0x44, 0xae, 0x42, 0x60, 0x82};
    check("A CgBI reference is packed as RGB",
          loom::pack_edit_prompt(std::string(reinterpret_cast<const char*>(kCgbiRedPixelPng),
                                             sizeof(kCgbiRedPixelPng)),
                                 1, 1, "x") == "ff0000x");

    const std::string bomb = inflation_bomb_png(std::size_t{1} << 21);
    std::string bomb_reason;
    loom::set_decoder_allocation_limit(std::size_t{1} << 20);
    try {
        (void)loom::pack_edit_prompt(bomb, 1, 1, "x");
    } catch (const std::exception& error) {
        bomb_reason = error.what();
    }
    loom::set_decoder_allocation_limit(std::size_t{512} * 1024 * 1024);
    check("A reference that inflates past the decoder budget rejects",
          bomb_reason.find("outofmem") != std::string::npos);
    std::string unbounded_reason;
    try {
        (void)loom::pack_edit_prompt(bomb, 1, 1, "x");
    } catch (const std::exception& error) {
        unbounded_reason = error.what();
    }
    check("The same reference decodes within the default budget",
          unbounded_reason.find("outofmem") == std::string::npos);

    const auto bmp = [](int width, int height, std::size_t drop) {
        const std::size_t row = (static_cast<std::size_t>(width) * 24 + 31) / 32 * 4;
        const std::size_t pixels = row * static_cast<std::size_t>(height);
        std::string out(54 + pixels, '\0');
        const auto put = [&out](std::size_t at, std::uint32_t value, int bytes) {
            for (int i = 0; i < bytes; ++i) {
                out[at + i] = static_cast<char>((value >> (8 * i)) & 0xff);
            }
        };
        out[0] = 'B';
        out[1] = 'M';
        put(2, static_cast<std::uint32_t>(out.size()), 4);
        put(10, 54, 4);
        put(14, 40, 4);
        put(18, static_cast<std::uint32_t>(width), 4);
        put(22, static_cast<std::uint32_t>(height), 4);
        put(26, 1, 2);
        put(28, 24, 2);
        for (std::size_t i = 54; i < out.size(); i += 3) out[i + 2] = static_cast<char>(0xff);
        out.resize(out.size() - drop);
        return out;
    };
    check("A complete BMP reference is packed",
          loom::pack_edit_prompt(bmp(1, 1, 0), 1, 1, "x") == "ff0000x");
    check("A BMP reference with a truncated last row is rejected",
          throws_exception([&] { (void)loom::pack_edit_prompt(bmp(2, 2, 2), 2, 2, "x"); }));

    const auto listed = [](const json& card) {
        return loom::listed_bundle("loom-fun/example-loom", card, kLock, json());
    };
    json editable = card_with_presets({"image-r9700", "edit-2mp-gfx1201-32gb"}, kImageServices);
    editable["presets"]["edit-2mp-gfx1201-32gb"]["execution"] = {{"width", 2048}, {"height", 2048}};
    const auto bundle = listed(editable);
    check("A bundle records the GPU its fixed-size edit preset serves",
          bundle && bundle->edit_targets == std::set<std::string>({"radeon-r9700"}));
    check("An edit preset does not add a label",
          bundle && bundle->labels == std::vector<std::string>({"image"}));
    const auto plain = listed(card_with_presets({"image-r9700"}, kImageServices));
    check("A bundle without an edit preset records no edit target",
          plain && plain->edit_targets.empty());
    const auto unsized =
        listed(card_with_presets({"image-r9700", "edit-2mp-gfx1201-32gb"}, kImageServices));
    check("An edit preset with no fixed geometry records no edit target",
          unsized && unsized->edit_targets.empty());
}

void check_preset_targets() {
    using Map = std::map<std::string, std::string>;
    const json chat = card_with_presets({"chat", "chat-r9700", "chat-16gb", "chat-gfx1150",
                                         "chat-gfx1152", "vqa", "lifecycle", "image-1mp"});
    check("Presets name a GPU by their suffix",
          loom::preset_targets(chat, "chat") ==
              Map({{"strix-halo", "chat"},
                   {"radeon-r9700", "chat-r9700"},
                   {"gfx1201-16gb", "chat-16gb"},
                   {"gfx1150", "chat-gfx1150"},
                   {"gfx1152", "chat-gfx1152"}}));
    check("A preset with no suffix is Strix Halo", loom::preset_targets(card_with_presets({"image"}), "image") ==
                                                       Map({{"strix-halo", "image"}}));
    check("gfx1151 and gfx1201 are Strix Halo and the R9700",
          loom::preset_targets(card_with_presets({"chat-gfx1151", "chat-gfx1201"}), "chat") ==
              Map({{"strix-halo", "chat-gfx1151"}, {"radeon-r9700", "chat-gfx1201"}}));
    check("Presets named by architecture and memory name their GPU",
          loom::preset_targets(card_with_presets({"chat-gfx1151", "chat-gfx1201-16gb", "chat-gfx1201-32gb",
                                                  "chat-gfx1150", "chat-gfx1152-24gb"}),
                               "chat") ==
              Map({{"strix-halo", "chat-gfx1151"},
                   {"gfx1201-16gb", "chat-gfx1201-16gb"},
                   {"radeon-r9700", "chat-gfx1201-32gb"},
                   {"gfx1150", "chat-gfx1150"},
                   {"gfx1152-24gb", "chat-gfx1152-24gb"}}));
    check("A memory part that is not a size names no device",
          loom::preset_targets(card_with_presets({"chat-gfx1201-big", "chat-gfx1201-16gb-x", "chat-gfx1201-gb"}),
                               "chat")
              .empty());
    check("Both conventions can share one card",
          loom::preset_targets(card_with_presets({"chat", "chat-r9700", "chat-gfx1201-16gb"}), "chat") ==
              Map({{"strix-halo", "chat"}, {"radeon-r9700", "chat-r9700"}, {"gfx1201-16gb", "chat-gfx1201-16gb"}}));
    check("A plain preset beats the gfx1151 spelling",
          loom::preset_targets(card_with_presets({"chat-gfx1151", "chat"}), "chat") ==
              Map({{"strix-halo", "chat"}}));
    check("Suffixes that are not GPUs name no device",
          loom::preset_targets(card_with_presets({"image-bounded-workspace", "image-1mp", "image-256",
                                                  "edit-1mp", "lifecycle"}),
                               "image")
              .empty());
    check("Other modalities' presets are not read",
          loom::preset_targets(card_with_presets({"chat", "chat-r9700"}), "image").empty());
    check("A preset name with unsafe characters is ignored",
          loom::preset_targets(card_with_presets({"chat r9700", "chat-r9700;x", "chat/../x"}), "chat")
              .empty());
    check("A card with no presets names no device", loom::preset_targets(json::object(), "chat").empty());
    check("No base names no device", loom::preset_targets(chat, "").empty());
    check("A chat bundle reads chat presets and an image bundle image presets",
          loom::preset_base(loom::BundleMode::Chat) == "chat" &&
              loom::preset_base(loom::BundleMode::Image) == "image" &&
              loom::preset_base(loom::BundleMode::Unsupported).empty());

    using loom::BundleMode;
    const json recorded = info_for({"radeon-r9700"});
    check("A recorded Quick start launches a GPU whatever the presets say",
          loom::can_launch_on(recorded, card_with_presets({"vision-mtp"}), BundleMode::Chat, "radeon-r9700"));
    check("A preset launches a GPU the info.json does not record",
          loom::can_launch_on(json(), card_with_presets({"chat-r9700"}), BundleMode::Chat, "radeon-r9700"));
    check("Without a recorded Quick start or a preset nothing launches",
          !loom::can_launch_on(json(), card_with_presets({"chat-r9700"}), BundleMode::Chat, "strix-halo"));
    json gated = json::parse(R"({"devices": {"strix-halo": {"state": "not_a_target"}}})");
    check("A GPU the info.json rules out stays out although the card has its preset",
          !loom::can_launch_on(gated, card_with_presets({"chat"}), BundleMode::Chat, "strix-halo"));
    check("A GPU the info.json's device list leaves out stays out",
          !loom::can_launch_on(recorded, card_with_presets({"chat"}), BundleMode::Chat, "strix-halo"));
    json unmeasured = json::parse(R"({"devices": {"gfx1201-16gb": {"state": "not_measured"}}})");
    check("A GPU not yet measured launches from its card preset",
          loom::can_launch_on(unmeasured, card_with_presets({"chat", "chat-16gb"}), BundleMode::Chat,
                              "gfx1201-16gb"));
    check("A GPU not yet measured without a preset does not launch",
          !loom::can_launch_on(unmeasured, card_with_presets({"chat"}), BundleMode::Chat, "gfx1201-16gb"));

    const loom::QuickStart from_info = loom::resolve_quick_start(
        recorded, card_with_presets({"chat-r9700"}), BundleMode::Chat, "radeon-r9700");
    check("A recorded Quick start wins over a preset", from_info.preset == "chat" &&
                                                           from_info.args ==
                                                               std::vector<std::string>({"--parameter_mode=preload"}));
    const loom::QuickStart from_preset = loom::resolve_quick_start(
        json(), card_with_presets({"chat", "chat-r9700"}), BundleMode::Chat, "radeon-r9700");
    check("A preset becomes the Quick start of its GPU",
          from_preset.preset == "chat-r9700" && from_preset.device_query.empty() &&
              from_preset.args == std::vector<std::string>({loom::kPreloadFlag}));
    const json both_services = json::parse(
        R"({"render": {"kind": "image", "version": 1}, "chat": {"kind": "text", "version": 1}})");
    json chat_recorded = recorded;
    chat_recorded["devices"]["radeon-r9700"]["quick_start"]["preset"] = "chat-r9700";
    check("A card that serves both runs its image preset, not the recorded chat Quick start",
          loom::resolve_quick_start(chat_recorded, card_with_presets({"image-r9700", "chat-r9700"}, both_services),
                                    BundleMode::Image, "radeon-r9700")
                  .preset == "image-r9700");
    check("A mixed card with no image preset for a GPU does not run as an image model",
          throws_exception([&] {
              (void)loom::resolve_quick_start(chat_recorded, card_with_presets({"chat-r9700"}, both_services),
                                              BundleMode::Image, "radeon-r9700");
          }));
    check("An image bundle starts on its image preset",
          loom::resolve_quick_start(json(), card_with_presets({"image", "lifecycle"}, kImageServices),
                                    BundleMode::Image, "strix-halo")
                  .preset == "image");
    check("A GPU with no Quick start and no preset has nothing to start",
          throws_exception([&] {
              (void)loom::resolve_quick_start(json(), card_with_presets({"chat"}), BundleMode::Chat,
                                              "radeon-r9700");
          }));
    check("A bundle of an unsupported mode starts only from a recorded Quick start",
          throws_exception([&] {
              (void)loom::resolve_quick_start(json(), card_with_presets({"chat"}), BundleMode::Unsupported,
                                              "strix-halo");
          }));

    const std::string repo = "loom-fun/ggml-org-Qwen3.6-27B-loom";
    const auto several = loom::listed_bundle(
        repo, card_with_presets({"chat", "chat-r9700", "chat-16gb", "chat-gfx1150"}), kLock, json());
    check("A card with presets for several GPUs lists them all",
          several && several->targets == std::set<std::string>({"strix-halo", "radeon-r9700",
                                                                 "gfx1201-16gb", "gfx1150"}));
    const auto by_memory = loom::listed_bundle(
        repo, card_with_presets({"chat-gfx1151", "chat-gfx1201-16gb", "chat-gfx1201-32gb"}), kLock, json());
    check("A card with architecture-and-memory presets lists those GPUs",
          by_memory && by_memory->targets == std::set<std::string>({"strix-halo", "gfx1201-16gb", "radeon-r9700"}));
    const auto by_memory_start = loom::resolve_quick_start(
        json(), card_with_presets({"chat-gfx1151", "chat-gfx1201-32gb"}), loom::BundleMode::Chat, "radeon-r9700");
    check("A GPU starts on its architecture-and-memory preset", by_memory_start.preset == "chat-gfx1201-32gb");
    json measured = info_for({"strix-halo"});
    measured["devices"]["gfx1201-16gb"] = {{"state", "not_measured"}};
    measured["devices"]["radeon-r9700"] = {{"state", "not_a_target"}};
    const auto mixed = loom::listed_bundle(
        repo, card_with_presets({"chat", "chat-r9700", "chat-16gb"}), kLock, measured);
    check("The info.json's device list decides which GPUs a card's presets may serve",
          mixed && mixed->targets == std::set<std::string>({"strix-halo", "gfx1201-16gb"}));
    const auto diffusion = loom::listed_bundle(
        "loom-fun/Tongyi-MAI-Z-Image-Turbo-loom",
        card_with_presets({"image", "image-bounded-workspace", "lifecycle"}, kImageServices), kLock,
        json());
    check("An image bundle without info.json runs on the GPU its image preset names",
          diffusion && diffusion->mode == loom::BundleMode::Image &&
              diffusion->targets == std::set<std::string>({"strix-halo"}));
    const auto sensenova = loom::listed_bundle(
        "loom-fun/SenseNova-U1.6-MoT-R9700-loom",
        card_with_presets({"image-1mp", "edit-1mp", "image-256", "edit-256", "chat", "vqa"},
                          json::parse(R"({"render": {"kind": "image"}, "chat": {"kind": "text"}})")),
        kLock,
        json::parse(R"({"devices": {"radeon-r9700": {"quick_start": {"preset": "image-1mp",
            "device": "amdgpu", "args": ["--pool_backing=fixed"]}}}})"));
    check("A bundle whose info.json records only the R9700 runs only there",
          sensenova && sensenova->targets == std::set<std::string>({"radeon-r9700"}));
}

void check_preset_staging() {
    json card = FixtureHub::card();
    card["programs"]["edit"] = {
        {"inputs", json::array({{{"path", "program/run.loom"},
                                 {"origin", "programs/edit/run.loom"}}})},
        {"libraries", json::array()}};
    card["programs"]["staged"] = {
        {"inputs", json::array({{{"path", "program/run.loom"},
                                 {"origin", "programs/staged/run.loom"}}})},
        {"libraries", json::array()}};
    card["presets"]["chat"]["programs"] = "staged";
    card["presets"]["edit-256"] = {{"programs", "edit"}};
    const auto write_card = [&card](const fs::path& snapshot) {
        FixtureHub::write(snapshot / "model.json", card.dump());
        FixtureHub::write(snapshot / "programs" / "edit" / "run.loom", "edit");
        FixtureHub::write(snapshot / "programs" / "staged" / "run.loom", "staged");
        FixtureHub::write(snapshot / "parameter" / "model.gguf", "gguf");
    };
    const auto read = [](const fs::path& path) {
        std::ifstream in(path, std::ios::binary);
        return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    };
    const auto snapshot_count = [](const fs::path& cache) {
        std::size_t count = 0;
        for (const auto& entry : fs::directory_iterator(cache / "snapshots")) {
            (void)entry;
            ++count;
        }
        return count;
    };
    const fs::path mirrors = lemon::test::state_dir() / "loom" / "presets";
    const json lock = json::parse(FixtureHub::lock().dump());
    check("A preset that places only runtime paths overwrites nothing",
          !loom::preset_overwrites_bundle(card, lock, "chat"));
    json shadowing = card;
    shadowing["variants"]["gguf"]["services"]["chat"]["tokenizers"]["text"] = {
        {"path", "tokenizers/edit.json"}, {"origin", "tokenizers/generation.json"}};
    shadowing["presets"]["chat"]["variant"] = "gguf";
    shadowing["presets"]["chat"]["service"] = "chat";
    shadowing["variants"]["edit"]["services"]["render"]["tokenizers"]["text"] = {
        {"path", "tokenizer-edit.json"}, {"origin", "tokenizers/edit.json"}};
    shadowing["presets"]["edit-256"]["variant"] = "edit";
    shadowing["presets"]["edit-256"]["service"] = "render";
    check("A preset that places a file over another preset's source overwrites the bundle",
          loom::preset_overwrites_bundle(shadowing, lock, "chat"));
    json over_locked = card;
    over_locked["programs"]["staged"]["inputs"].push_back(
        {{"path", "tokenizer.json"}, {"origin", "programs/staged/run.loom"}});
    check("A preset that places a file over a locked bundle file overwrites the bundle",
          loom::preset_overwrites_bundle(over_locked, lock, "chat"));
    {
        FixtureHub hub("loom_stage_shadowing");
        hub.write_bundle();
        write_card(hub.snapshot());
        FixtureHub::write(hub.snapshot() / "model.json", shadowing.dump());
        FixtureHub::write(hub.snapshot() / "tokenizers" / "generation.json", "generation");
        FixtureHub::write(hub.snapshot() / "tokenizers" / "edit.json", "edit");
        hub.write_ref_main(FixtureHub::kSnapshot);
        const fs::path served =
            loom::stage_preset(FixtureHub::kBundleRepo, hub.snapshot(), shadowing, "chat", false);
        check("A preset that would overwrite another preset's source is served from a staged copy",
              !same_path(served, hub.snapshot()) &&
                  read(served / "tokenizers" / "edit.json") == "generation");
        check("The other preset's source keeps its bytes",
              read(hub.snapshot() / "tokenizers" / "edit.json") == "edit");
        const fs::path edit = loom::stage_preset(FixtureHub::kBundleRepo, hub.snapshot(),
                                                 shadowing, "edit-256", true);
        check("The edit preset reads its own source",
              read(edit / "tokenizer-edit.json") == "edit");
    }
    {
        FixtureHub hub("loom_stage_managed");
        hub.write_bundle();
        write_card(hub.snapshot());
        hub.write_ref_main(FixtureHub::kSnapshot);
        const fs::path served =
            loom::stage_preset(FixtureHub::kBundleRepo, hub.snapshot(), card, "chat", false);
        check("A managed bundle serves its preset in place", same_path(served, hub.snapshot()));
        check("A managed bundle receives its preset files",
              read(hub.snapshot() / "program" / "run.loom") == "staged");
        const fs::path edit =
            loom::stage_preset(FixtureHub::kBundleRepo, hub.snapshot(), card, "edit-256", true);
        check("An edit preset is staged outside the bundle snapshots",
              !lemon::utils::path_inside_lexically(edit, hub.bundle_cache()) &&
                  snapshot_count(hub.bundle_cache()) == 1);
        check("An edit preset reads its own program",
              read(edit / "program" / "run.loom") == "edit");
        check("Staging the edit preset leaves the bundle's program",
              read(hub.snapshot() / "program" / "run.loom") == "staged");
        loom::ops()->remove_self_managed_model(FixtureHub::model());
        check("Deleting a bundle removes its staged presets",
              !fs::exists(mirrors / hub.bundle_cache().filename()));
    }
    {
        FixtureHub hub("loom_stage_extra");
        hub.write_bundle();
        write_card(hub.snapshot());
        hub.write_ref_main(FixtureHub::kSnapshot);
        const fs::path extra = lemon::test::make_scratch_dir("loom_stage_extra_models");
        const fs::path moved = relocate_bundle(hub, extra);
        const fs::path moved_snapshot = moved / "snapshots" / FixtureHub::kSnapshot;
        ExtraModelsDirScope scope(extra);
        check("A staged extra-directory bundle is downloaded",
              same_path(FixtureHub::resolved(), moved_snapshot));
        const fs::path served =
            loom::stage_preset(FixtureHub::kBundleRepo, moved_snapshot, card, "chat", false);
        check("An extra-directory bundle is served from a staged copy",
              !served.empty() && !lemon::utils::path_inside_lexically(served, extra));
        check("The staged copy reads the preset file",
              read(served / "program" / "run.loom") == "staged");
        check("The staged copy reads the bundle's weights",
              read(served / "parameter" / "model.gguf") == "gguf");
        check("Staging writes no preset file into extra_models_dir",
              !fs::exists(moved_snapshot / "program" / "run.loom"));
        const fs::path edit =
            loom::stage_preset(FixtureHub::kBundleRepo, moved_snapshot, card, "edit-256", true);
        check("An extra-directory edit preset is staged outside extra_models_dir",
              !lemon::utils::path_inside_lexically(edit, extra) && snapshot_count(moved) == 1);
        check("The staged edit preset reads its own program",
              read(edit / "program" / "run.loom") == "edit");
        check("Staging the edit preset leaves the main preset's copy",
              read(served / "program" / "run.loom") == "staged");
        struct RelativeCache {
            fs::path directory = fs::current_path();
            RelativeCache() {
                fs::current_path(lemon::test::state_dir().parent_path());
                lemon::utils::set_cache_dir(lemon::test::state_dir().filename().string());
            }
            ~RelativeCache() {
                lemon::utils::set_cache_dir(lemon::test::state_dir().string());
                std::error_code ec;
                fs::current_path(directory, ec);
            }
        };
        fs::path relative_cache_edit;
        {
            RelativeCache relative;
            relative_cache_edit =
                loom::stage_preset(FixtureHub::kBundleRepo, moved_snapshot, card, "edit-256", true);
        }
        check("A relative cache directory still stages at an absolute path",
              relative_cache_edit.is_absolute() &&
                  read(relative_cache_edit / "program" / "run.loom") == "edit");
        json plain = card;
        plain["presets"]["chat"].erase("programs");
        check("A preset with no files to place is served from the extra directory",
              same_path(loom::stage_preset(FixtureHub::kBundleRepo, moved_snapshot, plain, "chat",
                                           false),
                        moved_snapshot));
    }
}

void check_authored_download_status() {
    using lemon::models::CatalogAccumulator;
    using lemon::models::CatalogSet;
    using lemon::models::Conflict;
    using lemon::models::DocEntry;
    using lemon::models::make_catalog_descriptor;
    namespace catalog_rank = lemon::models::catalog_rank;

    FixtureHub hub("loom_authored_status");
    hub.write_bundle();
    hub.write_gguf_snapshot();
    hub.write_ref_main(FixtureHub::kSnapshot);
    const json registry = {{"Fixture-Loom",
                            {{"recipe", "loom"},
                             {"labels", {"chat"}},
                             {"size", 1.0},
                             {"checkpoint", FixtureHub::kBundleRepo}}}};
    lemon::ModelInfo discovered;
    discovered.model_name = "Discovered-Loom";
    discovered.recipe = "loom";
    discovered.labels = {"chat"};
    discovered.checkpoints["main"] = "loom-fun/elsewhere-loom";
    discovered.downloaded = true;

    const fs::path cache = lemon::test::make_scratch_dir("loom_authored_status_cache");
    lemon::models::ModelArtifactStore artifacts{lemon::models::ModelArtifactStore::Hooks{
        [cache] { return cache.string(); },
        [](const lemon::ModelInfo&,
           const std::string&) -> std::unique_ptr<lemon::models::ArtifactSource> {
            return nullptr;
        },
        [] { return std::string(); },
    }};
    lemon::models::ModelComposition::Deps deps;
    deps.load_catalogs = [&](std::map<std::string, json>&, CatalogSet& set) {
        set.add(std::make_shared<lemon::models::JsonCatalog>(
            make_catalog_descriptor("test_registry", catalog_rank::builtin_registry,
                                    Conflict::Overwrite, DocEntry{"test", "test", "test", {}, ""}),
            std::make_shared<const json>(registry), lemon::models::RegistryRowRules{}));
        set.add(std::make_shared<lemon::models::EnumeratedCatalog>(
            make_catalog_descriptor("discovered:loom", catalog_rank::backend_discovery,
                                    Conflict::KeepExisting,
                                    DocEntry{"discovered", "discovered", "discovered", {}, ""}),
            [discovered](const CatalogAccumulator&) {
                return std::vector<lemon::ModelInfo>{discovered};
            }));
    };
    deps.saved_options = [] { return json::object(); };
    deps.availability = [](const std::map<std::string, lemon::ModelInfo>&) {
        lemon::models::BackendAvailability machine;
        machine.filtering_disabled = true;
        return machine;
    };
    deps.fetch = nullptr;
    deps.artifacts = &artifacts;
    auto composed = lemon::models::ModelComposition(std::move(deps)).run();
    check("A built-in Loom row reads its bundle's download status",
          composed.models.count("Fixture-Loom") == 1 && composed.models["Fixture-Loom"].downloaded);
    check("A discovered Loom row keeps the download status discovery gave it",
          composed.models.count("Discovered-Loom") == 1 &&
              composed.models["Discovered-Loom"].downloaded);
}

void check_preset_naming() {
    using loom::BundleMode;
    const json services =
        json::parse(R"({"render": {"kind": "image"}, "chat": {"kind": "text"}})");
    json mixed = card_with_presets({"chat", "chat-gfx1151", "image-gfx1201-32gb"}, services);
    const json recorded = info_for({"strix-halo"}, "chat-gfx1151");
    check("A recorded suffixed chat preset is not launched for an image row",
          !loom::can_launch_on(recorded, mixed, BundleMode::Image, loom::kStrixHaloTarget));
    check("The same preset still launches the chat row",
          loom::resolve_quick_start(recorded, mixed, BundleMode::Chat, loom::kStrixHaloTarget)
                  .preset == "chat-gfx1151");

    std::string long_name = "image";
    for (int i = 0; i < 100000; ++i) long_name += "-a";
    long_name += "-gfx1151-64gb";
    const auto long_targets =
        loom::preset_targets(card_with_presets({long_name}, kImageServices), "image");
    check("A long preset name still resolves its trailing GPU",
          long_targets.count(loom::kStrixHaloTarget) == 1);
    const auto geometry_targets =
        loom::preset_targets(card_with_presets({"image-2mp-gfx1201-32gb", "image-1mp-gfx1201-16gb",
                                                "image-256-gfx1151-64gb", "image-64gb"},
                                               kImageServices),
                             "image");
    check("Geometry prefixes and memory suffixes name their GPUs",
          geometry_targets.size() == 3 && geometry_targets.count(loom::kRadeonR9700Target) == 1 &&
              geometry_targets.count(loom::kGfx120116gbTarget) == 1 &&
              geometry_targets.count(loom::kStrixHaloTarget) == 1);

    json aliases = card_with_presets({"image"}, kImageServices);
    aliases["programs"] = {{"image", {{"inputs", json::array({
        {{"path", "service.loom"}, {"origin", "programs/a/service.loom"}},
        {{"path", "service.loom"}, {"origin", "programs/a/service.loom"}}})},
        {"libraries", json::array()}}}};
    aliases["presets"]["image"]["programs"] = "image";
    check("The same origin listed twice at one path is accepted",
          loom::preset_files(aliases, "image").size() == 2);
    aliases["programs"]["image"]["inputs"].push_back(
        {{"path", "service.loom"}, {"origin", "programs/b/service.loom"}});
    check("Two origins at one path are rejected",
          throws_exception([&] { (void)loom::preset_files(aliases, "image"); }));
}

void check_downloaded_edit_label() {
    const ShowAllModels unfiltered;
    FixtureHub hub("loom_edit_label");
    hub.write_bundle();
    hub.write_gguf_snapshot();
    hub.write_ref_main(FixtureHub::kSnapshot);
    const fs::path cache = lemon::test::make_scratch_dir("loom_edit_label_cache");
    const auto row = [](const std::string& repo) {
        return json{{"sha", "s1"},
                    {"bundle", {{"repo_id", repo},
                                {"name", repo.substr(repo.find('/') + 1)},
                                {"mode", "image"},
                                {"labels", {"image"}},
                                {"targets", {"strix-halo"}},
                                {"edit_targets", {"strix-halo"}},
                                {"size_gb", 1.0}}}};
    };
    FixtureHub::write(cache / "loom" / "bundle-catalog.json",
                      json{{"schema", 6},
                           {"repos",
                            {{FixtureHub::kBundleRepo, row(FixtureHub::kBundleRepo)},
                             {"loom-fun/remote-edit-loom", row("loom-fun/remote-edit-loom")}}}}
                          .dump());
    lemon::utils::set_cache_dir(cache.string());
    const auto labels_of = [](const std::string& repo) {
        std::map<std::string, lemon::ModelInfo> claimed;
        lemon::backends::BackendOpsContext ctx;
        ctx.claimed_models = &claimed;
        for (const auto& model : loom::ops()->discover_models(ctx)) {
            if (model.checkpoint() == repo) return model.labels;
        }
        return std::vector<std::string>{"missing"};
    };
    const auto has_edit = [](const std::vector<std::string>& labels) {
        return std::find(labels.begin(), labels.end(), "edit") != labels.end();
    };
    const auto local = labels_of(FixtureHub::kBundleRepo);
    const auto remote = labels_of("loom-fun/remote-edit-loom");
    json editable = FixtureHub::card();
    editable["presets"]["edit"] = {{"execution", {{"width", 256}, {"height", 256}}}};
    FixtureHub::write(hub.snapshot() / "model.json", editable.dump());
    const auto local_editable = labels_of(FixtureHub::kBundleRepo);
    lemon::utils::set_cache_dir(lemon::test::state_dir().string());
    check("A downloaded bundle whose card has no edit preset is not labelled for editing",
          local != std::vector<std::string>{"missing"} && !has_edit(local));
    check("A bundle that is not downloaded keeps the catalog's edit label", has_edit(remote));
    check("A downloaded bundle whose card has an edit preset is labelled for editing",
          has_edit(local_editable));
}

int main() {
    try {
        check_bundle_plan();
        check_paths();
        check_program_files();
        check_preset_files();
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
        check_catalog_contract();
        check_cache_layout();
        check_preset_staging();
        check_authored_download_status();
        check_bundle_modes();
        check_listed_bundles();
        check_preset_targets();
        check_edit_presets();
        check_image_requests();
        check_bundle_catalog();
        check_discovery_names();
        check_preset_naming();
        check_downloaded_edit_label();
        check_background_catalog();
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
