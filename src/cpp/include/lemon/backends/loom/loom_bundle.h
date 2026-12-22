#pragma once

#include <nlohmann/json.hpp>

#include <cstdint>
#include <string>
#include <vector>

namespace lemon {
namespace backends {
namespace loom {

using json = nlohmann::json;

inline constexpr const char* kCardFile = "model.json";
inline constexpr const char* kLockFile = "model.json.lock";
inline constexpr const char* kInfoFile = "info.json";
inline constexpr const char* kConfigFile = "llm_config.json";
// Bound on the card, lock, and info.json read while inspecting a repository.
inline constexpr std::uint64_t kMaxMetadataBytes = 8 * 1024 * 1024;

struct SdkRelease {
    std::string version;
    std::string tag;
};

SdkRelease sdk_release(const json& config, const json& info);

// Newest model.json schema_version this Lemonade reads.
inline constexpr int kCardSchemaVersion = 1;
bool supports_card(const json& card);
// The SDK tags of a Hugging Face refs listing, newest first. loom-fun tags a
// bundle's last revision for an SDK when its default branch moves to the next.
std::vector<std::string> sdk_tags_newest_first(const json& refs);

// Keys of info.json's `devices` map that do not match the GPU's ISA token.
inline constexpr const char* kStrixHaloTarget = "strix-halo";
inline constexpr const char* kRadeonR9700Target = "radeon-r9700";
// gfx1201 is configured by VRAM class: radeon-r9700 is the 32 GB class (R9700),
// gfx1201-16gb the 16 GB class (RX 9070 XT, RX 9070).
inline constexpr const char* kGfx120116gbTarget = "gfx1201-16gb";

// A parameter the card places beside itself but takes from a pinned revision
// of another repository.
struct OriginFile {
    std::string path;        // relative to the card, e.g. parameter/x.gguf
    std::string repository;  // e.g. unsloth/Qwen3.5-0.8B-GGUF
    std::string revision;    // commit the card pins
    std::string file;        // path inside that repository
    std::uint64_t size = 0;
    std::string sha256;
};

// A file the bundle repository itself ships whose digest the lock records.
struct LockedFile {
    std::string path;
    std::uint64_t size = 0;
    std::string sha256;
};

struct BundlePlan {
    std::string model_id;
    std::vector<OriginFile> origin_files;
    std::vector<LockedFile> locked_files;
};

// What the card and its lock require beyond the bundle repository's own files.
// Throws std::runtime_error when either document is malformed, names an origin
// kind other than "hf", or leaves a file without a locked digest.
BundlePlan plan_bundle(const json& card, const json& lock);

// The program sources and data files the card's program sets read. A lock
// published with the default "assets" scope leaves them unrecorded.
// Throws std::runtime_error when one escapes the card's folder.
std::vector<std::string> program_files(const json& card);

// A relative path that stays inside the folder it is joined to.
bool is_contained_relative_path(const std::string& path);

// Throws std::invalid_argument unless `repo_id` is a plain `org/name` repository id.
void validate_repo_id(const std::string& repo_id);

// Key in info.json's `devices` map for a GPU: known card aliases (strix-halo,
// radeon-r9700, gfx1201-16gb), or `arch` verbatim for any other ISA ("" when unknown).
// `arch` is what identify_rocm_arch_from_name gives for `gpu_name`: the exact ISA on
// Linux, or a family token on Windows, where the name distinguishes Navi 48 (R9700,
// RX 9070) from RX 9060 (gfx1200) and `vram_gb` (0 when unknown) splits 32 GB (>= 24 GiB)
// from 16 GB (14 to 24 GiB).
struct DeviceCandidate {
    std::string arch;
    std::string gpu_name;
    double vram_gb = 0.0;
    std::string hal_assignment;
};

using CandidateList = std::vector<DeviceCandidate>;

struct TargetSelection {
    std::string target;
    std::string rejected;
    std::string hal_assignment;
    std::string rejected_candidate;
};

struct GpuAssignmentPlan {
    std::string assignment;
    std::string error;
};

std::string device_target(const std::string& arch, const std::string& gpu_name,
                          double vram_gb = 0.0);

TargetSelection select_bundle_target(const CandidateList& candidates, const json& info);

bool runtime_supports_gpu_assignment(const std::string& runtime_version);

GpuAssignmentPlan resolve_gpu_assignment(std::size_t candidate_count,
                                         const TargetSelection& selection,
                                         const std::string& custom_args,
                                         bool runtime_supports_assignment,
                                         bool external_device_env = false);

// False when info.json gates its targets and `target` is missing or marked
// unsupported (a bundle too large for the R9700's 32 GB) or not a target. A
// bundle without that map is left to loom-serve.
bool bundle_supports_target(const json& info, const std::string& target);

struct PresetLimits {
    std::int64_t context_capacity = 0;
    std::int64_t max_tokens = 0;
};

PresetLimits preset_limits(const json& card, const std::string& preset = "");

struct QuickStart {
    std::string preset;
    std::string device_query;
    std::vector<std::string> args;
};

// Throws when `info` records no Quick start for `target`, or one Lemonade does not allow.
QuickStart quick_start(const json& info, const std::string& target);

// Launch defaults for an AMD GPU without a recorded Quick start in info.json.
QuickStart default_quick_start(const json& card, const json& info = json());

// Recorded Quick start for `target` when present, else default_quick_start().
QuickStart resolve_quick_start(const json& card, const json& info, const std::string& target);

// Whether `info` records a Quick start for `target` at all (a bundle fetched
// before cards recorded one does not).
bool records_quick_start(const json& info, const std::string& target);

// --parameter_mode=preload: reads the weights into host memory first, which
// avoids ROCm/hrx-system#3332 on Loom SDK < 0.3.0 (the default parameter mode
// fails under the stock 8 MiB RLIMIT_MEMLOCK on Linux). Retired in 0.3.0 by
// ROCm/hrx-system#3416.
inline constexpr const char* kPreloadFlag = "--parameter_mode=preload";
bool runtime_supports_preload(const std::string& runtime_version);

// Fixed pools reject a memory limit and prewarm. A custom limit may be smaller
// than the recorded prewarm, so either override replaces all three pool settings.
std::vector<std::string> serve_args(const QuickStart& quick_start,
                                    bool preload, const std::string& custom_args);

std::vector<std::string> build_server_argv(const std::string& model_dir, int port,
                                           const std::string& preset,
                                           const std::vector<std::string>& serve_args,
                                           const std::string& custom_args,
                                           const std::string& device_query = "");

// `gufo serve llm`'s arguments for a bundle directory. gufo picks the card's
// preset for the GPU itself.
std::vector<std::string> build_gufo_argv(const std::string& model_name,
                                         const std::string& model_dir, int port,
                                         const std::string& custom_args);

// loom-serve registers the bundle under the card's model id and reads
// chat_template_kwargs itself, so the `/no_think` prefix Lemonade adds for other
// templates would reach the model as user text.
json prepare_chat_request(json request, const std::string& model_id);
json normalize_chat_response(json response, const json& request, const std::string& fallback_model);

enum class Readiness { Pending, Ready, Failed };

struct ReadinessState {
    Readiness state = Readiness::Pending;
    std::string error;
};

// /readyz answers as soon as the listener is up; the bundle is usable once
// /v1/models lists the card's id, and lost once /v1/status reports it failed.
ReadinessState parse_readiness(const json& models, const json& status,
                               const std::string& model_id);

// loom-serve reports device and card errors on its console before it listens,
// so a failed start is explained by the last lines it printed.
std::string startup_failure_detail(const std::vector<std::string>& output_lines);
std::string parse_system_version(const std::string& output);
bool system_version_matches_release(const std::string& system_version, const SdkRelease& release);

enum class RuntimeChoice { System, ManagedHrx };

// Auto-selected `system` only runs when no explicit `hrx_bin` override is set
// and the PATH binary's SDK version matches the bundle's pin.
RuntimeChoice resolve_runtime_choice(const std::string& requested_backend,
                                     bool explicit_backend,
                                     bool has_external_hrx_override,
                                     const std::string& system_version,
                                     const SdkRelease& release);

std::string effective_runtime_version(RuntimeChoice choice,
                                      const std::string& system_version,
                                      bool has_external_hrx_override,
                                      const std::string& external_hrx_version,
                                      const SdkRelease& release);

// So a bundle found by search registers like the curated rows Lemonade ships.
std::vector<std::string> suggested_labels(const json& info, const std::string& name);
std::string suggested_name(const std::string& repo_id, const json& card);
std::uint64_t locked_bytes(const json& lock);

}  // namespace loom
}  // namespace backends
}  // namespace lemon
