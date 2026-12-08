#pragma once

#include <nlohmann/json.hpp>

#include <cstdint>
#include <map>
#include <optional>
#include <set>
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

// Keys of info.json's `devices` map, one per GPU a bundle is built and gated for.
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

// A file the card's selected preset reads at `path` that the bundle ships at
// `origin`: loom-fetch materializes it at `path`, and so must a server started
// against the raw snapshot. '@' origins come from other repositories and are
// placed by the downloader instead.
struct PresetFile {
    std::string origin;
    std::string path;
    bool operator==(const PresetFile& other) const {
        return origin == other.origin && path == other.path;
    }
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

// The program sources and data files the card's program sets read, as paths inside
// the bundle (see PresetFile for the origin/path split).
// A lock published with the default "assets" scope leaves them unrecorded.
// Throws std::runtime_error when one escapes the card's folder.
std::vector<std::string> program_files(const json& card);

// The PresetFile entries the named preset reads: its program set (inputs, libraries
// and their data) plus the selected variant service's tokenizers, parameters and
// voices. Throws std::runtime_error when one escapes the card's folder.
std::vector<PresetFile> preset_files(const json& card, const std::string& preset);
bool preset_overwrites_bundle(const json& card, const json& lock, const std::string& preset);

// A relative path that stays inside the folder it is joined to.
bool is_contained_relative_path(const std::string& path);

// Throws std::invalid_argument unless `repo_id` is a plain `org/name` repository id.
void validate_repo_id(const std::string& repo_id);

// The device target a GPU runs, or "" when Loom has no build for it. `arch` is
// what identify_rocm_arch_from_name gives for `gpu_name`: the exact ISA on Linux,
// but only the gfx120X family on Windows, where the name tells gfx1201 (Navi 48:
// R9700, RX 9070) from gfx1200 (RX 9060). gfx1201 is chosen by VRAM class
// (`vram_gb`, 0 when unknown): >= 24 GiB is the 32 GB class (radeon-r9700),
// 14 to 24 GiB the 16 GB class (gfx1201-16gb), less has no build. An unknown
// size is taken as the 32 GB class.
std::string device_target(const std::string& arch, const std::string& gpu_name,
                          double vram_gb = 0.0);

// False when info.json gates its targets and `target` is missing or marked
// unsupported (a bundle too large for the R9700's 32 GB) or not a target. A
// bundle without that map is left to loom-serve.
bool bundle_supports_target(const json& info, const std::string& target);

struct PresetLimits {
    std::int64_t context_capacity = 0;
    std::int64_t max_tokens = 0;
};

PresetLimits preset_limits(const json& card, const std::string& preset = "");

// The "WIDTHxHEIGHT" an image preset fixes in its execution settings, or "" when
// the preset records no image geometry (chat bundles) — loom-serve then rejects
// any request size other than this.
std::string preset_image_size(const json& card, const std::string& preset);

// The preset's fixed output geometry; false when it records none.
bool preset_geometry(const json& card, const std::string& preset, int& width, int& height);

struct EditPresetGeometry {
    int width;
    int height;
    int reference_width;
    int reference_height;
    bool bicubic_reference;
};

std::optional<EditPresetGeometry> edit_preset_geometry(const json& card, const std::string& preset);

// The "edit-*" preset that serves `target`, or "" when the card declares none.
std::string edit_preset_for_target(const json& card, const std::string& target);

// Whether the card declares any "edit-*" preset.
bool card_has_edit_preset(const json& card);
std::set<std::string> edit_targets(const json& card, const std::set<std::string>& targets);

// Lowercase hex of raw bytes — the wire encoding a reference image takes at the
// start of an edit prompt.
std::string hex_encode(const unsigned char* data, std::size_t size);

// Decode an uploaded reference image (PNG/JPEG/GIF/BMP), resize it to the
// reference geometry as RGB, and pack the loom edit wire prompt: hex(RGB pixels)
// followed by the instruction. Throws std::runtime_error on undecodable input.
std::string pack_edit_prompt(const std::string& image_bytes, int width, int height,
                             const std::string& instruction, bool bicubic = false);

struct QuickStart {
    std::string preset;
    std::string device_query;
    std::vector<std::string> args;
};

// Throws when `info` records no Quick start for `target`, or one Lemonade does not allow.
QuickStart quick_start(const json& info, const std::string& target);

// Whether `info` records a Quick start for `target` at all (a bundle fetched
// before cards recorded one does not).
bool records_quick_start(const json& info, const std::string& target);

// --parameter_mode=preload: reads the weights into host memory first, which
// avoids ROCm/hrx-system#3332 (the default parameter mode fails under the stock
// 8 MiB RLIMIT_MEMLOCK on Linux).
inline constexpr const char* kPreloadFlag = "--parameter_mode=preload";

// loom-serve rejects a memory limit on a fixed pool, so a custom --memory_bytes
// drops the recorded backing and size before custom arguments are appended.
std::vector<std::string> serve_args(const QuickStart& quick_start,
                                    bool preload, const std::string& custom_args);

std::vector<std::string> build_server_argv(const std::string& model_dir, int port,
                                           const std::string& preset,
                                           const std::vector<std::string>& serve_args,
                                           const std::string& custom_args,
                                           const std::string& device_query = "");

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

// So a bundle found by search registers like the curated rows Lemonade ships.
std::vector<std::string> suggested_labels(const json& info, const std::string& name);
std::string suggested_name(const std::string& repo_id, const json& card);
std::uint64_t locked_bytes(const json& lock);

enum class BundleMode { Chat, Image, Unsupported };

BundleMode bundle_mode(const json& card);
BundleMode launch_mode(const json& card, bool image_row);

bool is_listable_repository(const std::vector<std::string>& tags);

struct ListedBundle {
    std::string repo_id;
    std::string name;
    std::vector<std::string> labels;
    BundleMode mode = BundleMode::Unsupported;
    double size_gb = 0.0;
    std::set<std::string> targets;
    // The GPUs whose edit preset resolves, so a row advertises Edit only where the
    // bundle can actually run one.
    std::set<std::string> edit_targets;
    bool targets_unverified = false;
};

std::optional<ListedBundle> listed_bundle(const std::string& repo_id, const json& card,
                                          const json& lock, const json& info);

bool listed_bundle_runs_on(const ListedBundle& bundle, const std::string& target);

std::string preset_base(BundleMode mode);
std::map<std::string, std::string> preset_targets(const json& card, const std::string& base);
bool can_launch_on(const json& info, const json& card, BundleMode mode, const std::string& target);
QuickStart resolve_quick_start(const json& info, const json& card, BundleMode mode,
                               const std::string& target);

json prepare_image_request(const json& request, const std::string& model_id, int index = 0);
json edit_registration(const std::string& name, const std::string& directory,
                       const std::string& preset);
int image_count(const json& request);
int validate_image_batch(const json& request);
json merge_image_responses(const std::vector<json>& responses);
void set_decoder_allocation_limit(std::size_t bytes);

}  // namespace loom
}  // namespace backends
}  // namespace lemon
