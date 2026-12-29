// Proves the loom recipe's bundle planning, launch, request shaping, readiness,
// install, catalog and cache layout contracts without a GPU, a network or a
// running loom-serve.

#include "lemon/backend_manager.h"
#include "lemon/backends/backend_ops.h"
#include "lemon/backends/backend_utils.h"
#include "lemon/backends/loom/loom.h"
#include "lemon/backends/loom/loom_bundle.h"
#include "lemon/backends/loom/loom_server.h"
#include "lemon/config_file.h"
#include "lemon/models/artifact_source.h"
#include "lemon/models/artifact_store.h"
#include "lemon/models/json_catalog.h"
#include "lemon/router.h"
#include "lemon/runtime_config.h"
#include "lemon/system_info.h"
#include "lemon/utils/http_client.h"
#include "lemon/utils/path_utils.h"
#include "lemon/utils/process_manager.h"
#include "lemon/wrapped_server.h"

#include "support/test_state_isolation.h"

#include <nlohmann/json.hpp>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#ifdef __linux__
#include <csignal>
#endif

namespace lemon {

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
    check("A custom --device replaces the default device flag instead of duplicating it",
          loom::build_server_argv("/run", 1, "", {}, "--device=amdgpu://1 --memory_bytes=16gib",
                                  "completion_spin_ns=123") ==
                  std::vector<std::string>({"--model=/run/model.json", "--listen=127.0.0.1:1",
                                            "--device=amdgpu://1", "--memory_bytes=16gib"}) &&
              loom::build_server_argv("/run", 1, "", {}, "--device amdgpu://1",
                                      "completion_spin_ns=123") ==
                  std::vector<std::string>({"--model=/run/model.json", "--listen=127.0.0.1:1",
                                            "--device", "amdgpu://1"}));

    for (const std::string custom : {"--listen=0.0.0.0:80", "--model=other.json",
                                     "--devices=d.json", "--preset=x",
                                     "--flagfile=f", "--listen 0.0.0.0:80"}) {
        check("Reserved custom argument is rejected: " + custom, throws_exception([&] {
                  (void)loom::build_server_argv("/run", 1, "", {}, custom);
              }));
    }
}

void check_device_targets() {
    check("Strix Halo maps to the strix-halo target",
          loom::device_target("gfx1151", "110501") == loom::kStrixHaloTarget);
    check("A gfx1201 ISA maps to the radeon-r9700 target",
          loom::device_target("gfx1201", "120001") == loom::kRadeonR9700Target);
    check("A Windows R9700 named by family maps to the radeon-r9700 target",
          loom::device_target("gfx120X", "AMD Radeon AI PRO R9700") == loom::kRadeonR9700Target);
    check("A gfx1201 ISA with 32 GB maps to the radeon-r9700 target",
          loom::device_target("gfx1201", "120001", 31.9) == loom::kRadeonR9700Target);
    check("A gfx1201 ISA with 16 GB maps to the gfx1201-16gb target",
          loom::device_target("gfx1201", "120001", 15.9) == loom::kGfx120116gbTarget);
    check("A gfx1201 ISA with 14 GiB is the 16 GB class",
          loom::device_target("gfx1201", "120001", 14.0) == loom::kGfx120116gbTarget);
    check("A gfx1201 ISA with 29.9 GiB (R9700 usable VRAM) maps to the radeon-r9700 target",
          loom::device_target("gfx1201", "120001", 29.9) == loom::kRadeonR9700Target);
    check("A gfx1201 ISA with 24 GiB is the 32 GB class",
          loom::device_target("gfx1201", "120001", 24.0) == loom::kRadeonR9700Target);
    check("A gfx1201 ISA below 24 GiB is the 16 GB class",
          loom::device_target("gfx1201", "120001", 23.9) == loom::kGfx120116gbTarget);
    check("A gfx1201 ISA below 14 GiB keeps its ISA token",
          loom::device_target("gfx1201", "120001", 8.0) == "gfx1201");
    check("A Windows gfx120X family with 16 GB maps to the gfx1201-16gb target",
          loom::device_target("gfx120X", "AMD Radeon RX 9070 XT", 16.0) == loom::kGfx120116gbTarget);
    check("A Windows RX 9060 maps to gfx1200",
          loom::device_target("gfx120X", "AMD Radeon RX 9060 XT") == "gfx1200");
    check("Other AMD ISAs pass through verbatim for info.json matching",
          loom::device_target("gfx1150", "110500") == "gfx1150" &&
              loom::device_target("gfx1152", "110502") == "gfx1152" &&
              loom::device_target("gfx1200", "120000") == "gfx1200" &&
              loom::device_target("gfx1100", "110000") == "gfx1100" &&
              loom::device_target("gfx942", "90402") == "gfx942" &&
              loom::device_target("", "AMD Future GPU").empty());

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

    const loom::CandidateList strix_point_only = {{"gfx1150", "110500", 0.0}};
    const loom::CandidateList rx7900_only = {{"gfx1100", "110000", 24.0}};
    const loom::CandidateList unknown_amd_only = {{"", "AMD Future GPU", 32.0}};
    const loom::CandidateList r9700_only = {{"gfx1201", "120001", 32.0}};
    const loom::CandidateList mixed_strix_point_dgpu = {
        {"gfx1150", "110500", 0.0}, {"gfx1201", "120001", 32.0}};
    const loom::CandidateList mixed_raphael_dgpu = {
        {"gfx1036", "100306", 0.0}, {"gfx1201", "120001", 32.0}};
    const loom::CandidateList mixed_strix_halo_dgpu = {
        {"gfx1151", "110501", 0.0}, {"gfx1201", "120001", 32.0}};

    const auto sp_native = loom::select_bundle_target(
        strix_point_only, json::parse(R"({"devices":{"gfx1150":{},"strix-halo":{}}})"));
    check("gfx1150 prefers native gfx1150 metadata when present",
          sp_native.target == "gfx1150" && sp_native.rejected.empty());

    const auto sp_unlisted = loom::select_bundle_target(
        strix_point_only, json::parse(R"({"devices":{"strix-halo":{}}})"));
    check("Unlisted AMD ISAs fall back to generic defaults instead of failing",
          sp_unlisted.target.empty() && sp_unlisted.rejected.empty());

    const auto rx7900_unlisted = loom::select_bundle_target(
        rx7900_only, json::parse(R"({"devices":{"strix-halo":{},"radeon-r9700":{}}})"));
    check("An unlisted gfx1100 GPU falls back to generic defaults",
          rx7900_unlisted.target.empty() && rx7900_unlisted.rejected.empty());

    const auto unknown_unlisted = loom::select_bundle_target(
        unknown_amd_only, json::parse(R"({"devices":{"strix-halo":{}}})"));
    check("An unrecognized AMD GPU without an ISA falls back to generic defaults",
          unknown_unlisted.target.empty() && unknown_unlisted.rejected.empty());

    const auto sp_unsupported = loom::select_bundle_target(
        strix_point_only,
        json::parse(R"({"devices":{"gfx1150":{"state":"unsupported"},"strix-halo":{}}})"));
    const auto sp_not_target = loom::select_bundle_target(
        strix_point_only,
        json::parse(R"({"devices":{"gfx1150":{"state":"not_a_target"},"strix-halo":{}}})"));
    check("Explicit unsupported or not_a_target is respected",
          sp_unsupported.target.empty() && sp_unsupported.rejected == "gfx1150" &&
              sp_not_target.target.empty() && sp_not_target.rejected == "gfx1150");

    const auto r9700_unsupported = loom::select_bundle_target(r9700_only, info);
    check("An explicitly unsupported R9700 bundle is rejected",
          r9700_unsupported.target.empty() && r9700_unsupported.rejected == loom::kRadeonR9700Target);

    const loom::CandidateList win_rx9060 = {{"gfx120X", "AMD Radeon RX 9060 XT", 16.0}};
    const auto win_9060_supported = loom::select_bundle_target(
        win_rx9060, json::parse(R"({"devices":{"gfx1200":{}}})"));
    const auto win_9060_rejected = loom::select_bundle_target(
        win_rx9060, json::parse(R"({"devices":{"gfx1200":{"state":"unsupported"}}})"));
    check("Windows RX 9060 matches gfx1200 entries for both support and rejection",
          win_9060_supported.target == "gfx1200" && win_9060_supported.rejected.empty() &&
              win_9060_rejected.target.empty() && win_9060_rejected.rejected == "gfx1200");

    const auto mixed_sp = loom::select_bundle_target(
        mixed_strix_point_dgpu, json::parse(R"({"devices":{"radeon-r9700":{}}})"));
    check("Mixed gfx1150 iGPU + dGPU selects supported dGPU target",
          mixed_sp.target == loom::kRadeonR9700Target && mixed_sp.rejected.empty());

    const auto mixed_raphael = loom::select_bundle_target(
        mixed_raphael_dgpu,
        json::parse(R"({"devices":{"strix-halo":{},"radeon-r9700":{}}})"));
    check("Desktop with unlisted iGPU + profiled dGPU selects the dGPU target",
          mixed_raphael.target == loom::kRadeonR9700Target && mixed_raphael.rejected.empty());

    const auto mixed_raphael_rejected = loom::select_bundle_target(mixed_raphael_dgpu, info);
    check("Desktop with unlisted iGPU + explicitly unsupported dGPU preserves rejection",
          mixed_raphael_rejected.target.empty() &&
              mixed_raphael_rejected.rejected == loom::kRadeonR9700Target);

    const auto mixed_rejected_igpu = loom::select_bundle_target(
        mixed_strix_point_dgpu,
        json::parse(R"({"devices":{"gfx1150":{"state":"unsupported"},"radeon-r9700":{}}})"));
    check("Rejected iGPU still falls back to a supported dGPU",
          mixed_rejected_igpu.target == loom::kRadeonR9700Target &&
              mixed_rejected_igpu.rejected.empty());

    const auto mixed_sh = loom::select_bundle_target(
        mixed_strix_halo_dgpu,
        json::parse(R"({"devices":{"strix-halo":{},"radeon-r9700":{}}})"));
    check("Mixed gfx1151 iGPU + dGPU preserves iGPU-first preference",
          mixed_sh.target == loom::kStrixHaloTarget && mixed_sh.rejected.empty());

    const auto no_info = loom::select_bundle_target(r9700_only, json());
    check("A bundle without info.json uses generic defaults",
          no_info.target.empty() && no_info.rejected.empty());

    const loom::CandidateList mixed_identities = {
        {"gfx1150", "110500", 0.0, "linux_device:226:128"},
        {"gfx1201", "120001", 32.0, "linux_device:226:129"},
    };
    const json reject_igpu_support_dgpu =
        json::parse(R"({"devices":{"gfx1150":{"state":"unsupported"},"radeon-r9700":{}}})");
    const auto bound_dgpu = loom::select_bundle_target(mixed_identities, reject_igpu_support_dgpu);
    check("Mixed selection carries matched GPU assignment and records rejected sibling",
          bound_dgpu.target == loom::kRadeonR9700Target && bound_dgpu.rejected.empty() &&
              bound_dgpu.hal_assignment == "linux_device:226:129" &&
              bound_dgpu.rejected_candidate == "gfx1150");

    const loom::CandidateList mixed_sh_identities = {
        {"gfx1151", "110501", 0.0, "windows_adapter:0000000000010001:0"},
        {"gfx1201", "120001", 32.0, "windows_adapter:0000000000010002:0"},
    };
    const auto bound_igpu = loom::select_bundle_target(mixed_sh_identities, info);
    check("Accepted first GPU still detects a rejected second GPU",
          bound_igpu.target == loom::kStrixHaloTarget && bound_igpu.rejected.empty() &&
              bound_igpu.hal_assignment == "windows_adapter:0000000000010001:0" &&
              bound_igpu.rejected_candidate == loom::kRadeonR9700Target);

    check("HAL_AMD_GPU_ASSIGNMENT requires Loom SDK >= 0.2.0 or development",
          !loom::runtime_supports_gpu_assignment("0.1.0") &&
              !loom::runtime_supports_gpu_assignment("v0.1.0") &&
              !loom::runtime_supports_gpu_assignment("detected") &&
              !loom::runtime_supports_gpu_assignment("unknown") &&
              !loom::runtime_supports_gpu_assignment("") &&
              loom::runtime_supports_gpu_assignment("0.2.0") &&
              loom::runtime_supports_gpu_assignment("v0.2.0rc1") &&
              loom::runtime_supports_gpu_assignment("v0.3.0") &&
              loom::runtime_supports_gpu_assignment("development"));

    check("--parameter_mode=preload is only used on Loom SDK < 0.3.0",
          loom::runtime_supports_preload("0.1.0") &&
              loom::runtime_supports_preload("v0.1.0") &&
              loom::runtime_supports_preload("0.2.0") &&
              loom::runtime_supports_preload("v0.2.1") &&
              !loom::runtime_supports_preload("0.3.0") &&
              !loom::runtime_supports_preload("v0.3.0") &&
              !loom::runtime_supports_preload("v0.3.0-rc1") &&
              !loom::runtime_supports_preload("0.4.0") &&
              !loom::runtime_supports_preload("development") &&
              !loom::runtime_supports_preload("detected") &&
              !loom::runtime_supports_preload("unknown") &&
              !loom::runtime_supports_preload(""));

    const auto default_qs = loom::default_quick_start(json::parse(R"({"presets":{"chat":{}}})"));
    check("Default quick start strips --parameter_mode=preload on Loom SDK >= 0.3.0",
          loom::serve_args(default_qs, loom::runtime_supports_preload("0.3.0"), "").empty() &&
              loom::serve_args(default_qs, loom::runtime_supports_preload("development"), "")
                  .empty() &&
              loom::serve_args(default_qs, loom::runtime_supports_preload("0.2.0"), "") ==
                  std::vector<std::string>({loom::kPreloadFlag}));

    const auto single_plan = loom::resolve_gpu_assignment(1, bound_dgpu, "", true);
    check("Single-GPU hosts do not set HAL_AMD_GPU_ASSIGNMENT",
          single_plan.assignment.empty() && single_plan.error.empty());

    const auto multi_bound = loom::resolve_gpu_assignment(2, bound_dgpu, "", true);
    check("Mixed-GPU hosts bind loom-serve to the accepted GPU on SDK >= 0.2.0",
          multi_bound.assignment == "linux_device:226:129" && multi_bound.error.empty());

    const auto multi_win_bound = loom::resolve_gpu_assignment(2, bound_igpu, "", true);
    check("Windows mixed-GPU hosts bind via windows_adapter LUID",
          multi_win_bound.assignment == "windows_adapter:0000000000010001:0" &&
              multi_win_bound.error.empty());

    const auto multi_old_sdk = loom::resolve_gpu_assignment(2, bound_dgpu, "", false);
    check("Mixed-GPU host with rejected sibling refuses launch when runtime cannot bind",
          multi_old_sdk.assignment.empty() && !multi_old_sdk.error.empty());

    const auto multi_no_id = loom::resolve_gpu_assignment(2, mixed_rejected_igpu, "", true);
    check("Mixed-GPU host with rejected sibling refuses launch when native identity is unavailable",
          multi_no_id.assignment.empty() && !multi_no_id.error.empty());

    const auto multi_custom_device =
        loom::resolve_gpu_assignment(2, bound_dgpu, "--device=amdgpu://1", false);
    const auto multi_custom_device_space =
        loom::resolve_gpu_assignment(2, bound_dgpu, "--device amdgpu://1", true);
    check("Explicit --device in loom_args bypasses HAL_AMD_GPU_ASSIGNMENT",
          multi_custom_device.assignment.empty() && multi_custom_device.error.empty() &&
              multi_custom_device_space.assignment.empty() &&
              multi_custom_device_space.error.empty());

    const auto multi_external_env = loom::resolve_gpu_assignment(2, bound_dgpu, "", true, true);
    check("External HAL device env vars bypass Lemonade HAL_AMD_GPU_ASSIGNMENT",
          multi_external_env.assignment.empty() && multi_external_env.error.empty());

    const auto multi_both_supported = loom::select_bundle_target(
        mixed_sh_identities, json::parse(R"({"devices":{"strix-halo":{},"radeon-r9700":{}}})"));
    const auto both_supported_plan =
        loom::resolve_gpu_assignment(2, multi_both_supported, "", true);
    const auto both_supported_old =
        loom::resolve_gpu_assignment(2, multi_both_supported, "", false);
    check("Two supported GPUs bind when supported and fall through without error on SDK 0.1.0",
          both_supported_plan.assignment == "windows_adapter:0000000000010001:0" &&
              both_supported_plan.error.empty() && both_supported_old.assignment.empty() &&
              both_supported_old.error.empty());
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

    const auto single_default = loom::default_quick_start(kCard);
    check("Default quick start selects a single preset with elastic pool and preload",
          single_default.preset == "chat" && single_default.device_query.empty() &&
              single_default.args == Args({loom::kPreloadFlag}));
    const auto chat_variant_default = loom::default_quick_start(r9700_card);
    check("Default quick start selects chat over GPU suffix variants",
          chat_variant_default.preset == "chat");
    json vision_only_card = vision_card;
    vision_only_card["presets"].erase("deployment");
    const auto vision_variant_default = loom::default_quick_start(vision_only_card);
    check("Default quick start selects the unique base preset without info.json",
          vision_variant_default.preset == "vision");
    const auto recorded_base_default = loom::default_quick_start(vision_card, custom_cards);
    check("Default quick start honors a recorded strix-halo preset when present in the card",
          recorded_base_default.preset == "deployment");
    json ambiguous_card = kCard;
    ambiguous_card["presets"] = {{"alpha", json::object()}, {"beta", json::object()}};
    check("Default quick start leaves unrelated multi-preset cards to loom-serve",
          loom::default_quick_start(ambiguous_card).preset.empty());

    const auto resolved_recorded =
        loom::resolve_quick_start(r9700_card, cards, loom::kRadeonR9700Target);
    check("resolve_quick_start uses recorded Quick start when present",
          resolved_recorded.preset == "chat-r9700" &&
              resolved_recorded.device_query == "completion_spin_ns=4294967295");
    const auto resolved_without_qs = loom::resolve_quick_start(
        r9700_card, json::parse(R"({"devices":{"gfx1100":{}}})"), "gfx1100");
    check("resolve_quick_start falls back to defaults when target entry omits quick_start",
          resolved_without_qs.preset == "chat" && resolved_without_qs.device_query.empty() &&
              resolved_without_qs.args == Args({loom::kPreloadFlag}));
    const json bad_qs_info = json::parse(
        R"({"devices":{"gfx1100":{"quick_start":{"preset":"chat","device":"amdgpu://","args":["--listen=0.0.0.0:80"]}}}})");
    check("resolve_quick_start still rejects a disallowed recorded Quick start",
          throws_exception([&] {
              (void)loom::resolve_quick_start(r9700_card, bad_qs_info, "gfx1100");
          }));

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
#if defined(__APPLE__) && defined(__aarch64__)
    const auto params = LoomServer::get_install_params("hrx", "v0.2.0");
    check("macOS arm64 installs the darwin_arm64 archive",
          params.filename == "loom-serve-0.2.0-darwin_arm64.zip");
    check("The macOS archive comes from lemonade-sdk/loom-serve-mac",
          params.repo == "lemonade-sdk/loom-serve-mac");
    check("The macOS archive keeps LoomServe.app at the install root",
          params.archive_subdir.empty());
#elif defined(_WIN32)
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
#if defined(_WIN32) || (defined(__linux__) && (defined(__x86_64__) || defined(__amd64__))) || \
    (defined(__APPLE__) && defined(__aarch64__))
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
        check("Loom " + row.backend + " supports all AMD GPUs without ISA gating",
              gpus != row.devices.end() && gpus->second.empty() && row.arch_gates.empty());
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

    const loom::SdkRelease v010{"0.1.0", "v0.1.0"};
    check("Effective runtime version uses system version when system runtime is chosen",
          loom::effective_runtime_version(loom::RuntimeChoice::System, "v0.1.0", false, "", v020) ==
                  "v0.1.0" &&
              loom::effective_runtime_version(loom::RuntimeChoice::System, "v0.2.0", true, "v0.1.0",
                                              v010) == "v0.2.0");
    check("Effective runtime version uses external hrx_bin version over bundle release pin",
          loom::effective_runtime_version(loom::RuntimeChoice::ManagedHrx, "", true, "v0.2.0",
                                          v010) == "v0.2.0" &&
              loom::effective_runtime_version(loom::RuntimeChoice::ManagedHrx, "", true,
                                              "development", v010) == "development" &&
              loom::effective_runtime_version(loom::RuntimeChoice::ManagedHrx, "", true, "v0.1.0",
                                              v020) == "v0.1.0" &&
              loom::effective_runtime_version(loom::RuntimeChoice::ManagedHrx, "", true, "unknown",
                                              v020) == "unknown");
    check("Effective runtime version uses bundle release version for managed HRX without override",
          loom::effective_runtime_version(loom::RuntimeChoice::ManagedHrx, "v0.1.0", false, "",
                                          v020) == "0.2.0" &&
              loom::effective_runtime_version(loom::RuntimeChoice::ManagedHrx, "v0.2.0", false, "",
                                              v010) == "0.1.0");
    check("External hrx_bin version controls GPU assignment capability regardless of bundle pin",
          loom::runtime_supports_gpu_assignment(loom::effective_runtime_version(
              loom::RuntimeChoice::ManagedHrx, "", true, "v0.2.0", v010)) &&
              !loom::runtime_supports_gpu_assignment(loom::effective_runtime_version(
                  loom::RuntimeChoice::ManagedHrx, "", true, "v0.1.0", v020)));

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
    check("loom:system and loom:hrx are supported on a gfx1200-only GPU",
          gfx1200_only["loom"]["backends"]["system"].value("state", "") == "installed" &&
              gfx1200_only["loom"]["backends"]["hrx"].value("state", "") == "installable");

    const json unknown_amd_devices = {
        {"cpu", {{"name", "Test CPU"}, {"available", true}, {"family", "x86_64"}}},
        {"amd_gpu",
         json::array({{{"name", "AMD Future GPU"}, {"available", true}, {"family", ""}}})},
    };
    const json unknown_amd_only = build_recipes(system_bin, unknown_amd_devices, "auto", true);
    check("loom:system and loom:hrx are supported on an AMD GPU without a known ISA",
          unknown_amd_only["loom"]["backends"]["system"].value("state", "") == "installed" &&
              unknown_amd_only["loom"]["backends"]["hrx"].value("state", "") == "installable");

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
        FixtureHub hub("loom_delete_shared");
        hub.write_bundle();
        const lemon::models::ModelArtifactStore store{lemon::models::ModelArtifactStore::Hooks{
            [] { return std::string(); },
            [](const lemon::ModelInfo&, const std::string&)
                -> std::unique_ptr<lemon::models::ArtifactSource> {
                return std::make_unique<lemon::models::SelfManagedArtifactSource>(
                    lemon::models::ArtifactRef{}, "loom");
            },
            [] { return std::string(); },
        }};
        lemon::ModelInfo victim = FixtureHub::model();
        victim.downloaded = true;
        lemon::ModelInfo twin = victim;
        twin.model_name = "user.Fixture-Loom-Alias";
        store.delete_artifacts(victim, {{victim.model_name, victim}, {twin.model_name, twin}});
        check("Deleting keeps a bundle another downloaded model names",
              fs::exists(hub.bundle_cache()));
        victim.downloaded = false;
        store.delete_artifacts(twin, {{victim.model_name, victim}, {twin.model_name, twin}});
        check("Deleting the last downloaded model naming a bundle removes it",
              !fs::exists(hub.bundle_cache()));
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
