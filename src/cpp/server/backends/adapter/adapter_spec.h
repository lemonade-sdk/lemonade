#pragma once

// Engine adapter specs: the pure part of the adapter backend. Everything here reads JSON and
// returns values or throws SpecError; nothing starts a process, opens a socket or reads a file,
// so each function is tested on its own (test/cpp/adapter_spec/). adapter_server.cpp does the I/O.

#include <cstdint>
#include <map>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

namespace lemon {
namespace backends {
namespace adapter {
namespace specs {

using json = nlohmann::json;

// The newest spec schema this backend reads.
inline constexpr int kSpecVersion = 1;

// Every failure here names what is wrong; the message is shown to the user as is.
struct SpecError : std::runtime_error {
    using std::runtime_error::runtime_error;
};

// A spec name is a file stem in the adapters folder: letters, digits, - _ . ; at most 64; no "..".
bool valid_spec_name(const std::string& name);
// Replaces every occurrence of each key (e.g. "{port}") in text with its value.
std::string fill(std::string text, const std::map<std::string, std::string>& subs);
// Splits on whitespace (no quoting).
std::vector<std::string> split_args(const std::string& text);
// True when `values` is a JSON array holding the string v.
bool contains(const json& values, const std::string& v);

// ---- the argument vector (R1, R16) ----

// The placeholders a spec may use. Their values come from lemond, never from the spec.
inline const std::vector<std::string> kPlaceholders = {
    "{port}", "{model}", "{model_path}", "{device}", "{gpu_uuids}", "{ctx}", "{spec_dir}"};

// The argv after the program, from spec["args"] with each placeholder replaced from `values` (keys like
// "{port}"). An element stays one argv entry even when a value contains spaces. A placeholder is an
// identifier in braces; any other braces (e.g. "{}") are plain text. "args_template" (one string, split
// on whitespace) is read only when "args" is absent and spec_version is 1 or absent. SpecError names a
// field of the wrong type, a placeholder outside kPlaceholders, or one that `values` lacks.
std::vector<std::string> build_argv(const json& spec, const std::map<std::string, std::string>& values);

// ---- the environment (R3) ----

// Variable names a spec may set: any name starting with one of these prefixes ...
inline const std::vector<std::string> kEnvPrefixes = {
    "CUDA_", "HIP_", "ROCR_", "HSA_", "GGML_", "LLAMA_", "OMP_", "MKL_", "VK_", "NAUTIBURN_", "STRATA_", "LEMONADE_ENGINE_"};
// ... and these exact names.
inline const std::vector<std::string> kEnvNames = {"LD_LIBRARY_PATH", "TZ"};

// The (name, value) pairs of a spec's "env" object in key order, values filled as in build_argv.
// Refused with a SpecError that names it: a value that is not a string, a name not listed above, and
// an LD_LIBRARY_PATH entry that contains "..", is relative, or lies outside `allowed_dirs`.
std::vector<std::pair<std::string, std::string>> build_env(
    const json& env, const std::map<std::string, std::string>& values, const std::vector<std::string>& allowed_dirs);

// The value to launch with. Drops empty LD_LIBRARY_PATH entries, which would make ld.so search the
// current working directory; any other variable is returned as given.
std::string launch_env_value(const std::string& name, const std::string& value);

// ---- which card (R11) ----

struct Gpu {
    int index;         // the driver's index on this host
    std::string uuid;  // as lemond reports it (GPUInfo::uuid); empty when unknown
};
struct DeviceChoice {
    int index;
    std::string uuid;
};

// Resolves the device to run on: `requested` (the user's adapter_device option), else `spec_default`,
// else "0". The text is a decimal index or a whole uuid (case-insensitive). An index means Gpu::index,
// never a position: an inventory may be sparse or unordered. Anything that names no card in
// `inventory` is a SpecError.
DeviceChoice choose_device(const std::string& requested, const std::string& spec_default, const std::vector<Gpu>& inventory);

// The values of the {device} and {gpu_uuids} placeholders.
struct DeviceValues {
    std::string device;     // the card's index as decimal text
    std::string gpu_uuids;  // the card's uuid, or the index text when the card has no uuid
};
// A `requested` of "auto" counts as empty: RecipeOptions keeps it so that it can override a device
// set in a lower layer.
// With an empty inventory (lemond found no card list) the text is used as given, trimmed, and
// gpu_uuids equals device. Otherwise choose_device decides, its SpecError propagates, and gpu_uuids is
// the card's uuid, or the index text when the card has none.
DeviceValues device_values(const std::string& requested, const std::string& spec_default, const std::vector<Gpu>& inventory);

// ---- is this a spec we can run (R16) ----

struct SpecCheck {
    int level_cap;                      // 0: run without control (provider fallback); 4: no cap
    std::vector<std::string> problems;  // one line each, empty when the spec is fine
};

// Checks a parsed spec without running it. Required: "binary" (non-empty string) and either
// "args" (array) or "args_template" (string). Optional fields, when present, must have their type:
// "spec_version" integer >= 1, "env" object, "ready" object, "telemetry" object, "telemetry_path"
// string, "memory_path" string, "budget_path" string, "binary_sha256" 64 hex chars,
// "default_device_index" string. Unknown fields are ignored (no problem reported).
// A spec_version above kSpecVersion, a missing required field, or a wrong-typed field adds one
// problem each and sets level_cap to 0; otherwise level_cap is 4. A spec that is not a JSON
// object gives level_cap 0 with one problem.
SpecCheck check_spec(const json& spec);

// ---- memory by device and tier (R9) ----

struct DeviceMemory {
    std::string uuid;
    uint64_t bytes;
    bool evictable;  // the engine can give these bytes back without unloading (cache)
};
struct MemoryReport {
    std::vector<DeviceMemory> devices;
    uint64_t pinned_host = 0;  // page-locked host RAM
    uint64_t remote = 0;       // memory held on other hosts (e.g. an RDMA expert window)
    uint64_t disk = 0;         // tiers on local disk
};

// Parses an engine's memory answer: {"devices":[{"uuid":"GPU-..","bytes":N,"evictable":bool}],
// "pinned_host":N, "remote":N, "disk":N}. Missing tiers are 0, "evictable" defaults to false and
// "devices" may be absent. Throws SpecError for a wrong type, a negative count or a bad uuid.
MemoryReport parse_memory_report(const json& body);
// The one number lemond's evictor sees: device bytes plus pinned_host (remote and disk excluded).
uint64_t local_bytes(const MemoryReport& report);
// Bytes on the device with this uuid (case-insensitive), 0 when absent.
uint64_t device_bytes(const MemoryReport& report, const std::string& uuid);

// The "adapter_memory" stats object: the parsed report plus "local_bytes", or {"error": "<message>"}
// when the answer does not parse. Never throws.
json memory_telemetry(const json& body);

// ---- shrink instead of unload (R10) ----

// The body POSTed to the engine's budget_path: {"device":"<uuid>","mib":N}. Throws SpecError when
// uuid is empty or mib is negative.
json budget_request(const std::string& uuid, int64_t mib);

struct BudgetResult {
    bool accepted;
    uint64_t now_bytes;   // the engine's bytes on that device after the change
    std::string reason;   // filled when not accepted
};
// Parses {"accepted":bool,"now_bytes":N,"reason":"..."} ("reason" optional). Throws SpecError when
// "accepted" is missing or not a bool, or an accepted reply has no valid now_bytes.
BudgetResult parse_budget_reply(const json& body);

// ---- ready states (R5) ----

enum class ReadyState { Starting, Loading, Ready, Warm, Error };
struct Readiness {
    ReadyState state;
    double progress;  // 0..1 while Loading when the engine says, else -1
};

// Maps an engine's status answer to a state using the spec's "ready" object:
//   {"json_field": "status", "ready_values": [...], "warm_values": [...], "loading_values": [...],
//    "error_values": [...], "progress_field": "progress"}
// No json_field: any object answer is Ready. With json_field: a missing field or a value in none of
// the lists is Starting; error_values -> Error; warm_values -> Warm; ready_values -> Ready;
// loading_values -> Loading. A non-object status is Starting. progress is read from
// progress_field only in Loading: a number in 0..1 is used as is, a number in (1..100] is divided by
// 100, anything else gives -1.
Readiness ready_state(const json& status, const json& ready_spec);

}  // namespace specs
}  // namespace adapter
}  // namespace backends
}  // namespace lemon
