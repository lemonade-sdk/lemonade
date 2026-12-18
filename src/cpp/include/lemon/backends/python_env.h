#pragma once

// Locked Python environments for backends that run from a Python package set.
// An environment is a uv virtualenv installed from an exact, hash-pinned list
// of wheels; nothing is resolved or built on the user's machine.
//
// <bin>/uv is shared by all such backends: the pinned uv, its wheel cache and
// the CPython builds it provisions. Environments hard-link wheel files from
// that cache, so Torch and the ROCm SDK are stored once. Each backend keeps
// its environments, active pointer and install lock in its own directory and
// supplies its lock format, wheel rules and environment checks.

#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include "lemon/models/download_progress.h"

namespace lemon {
namespace backends {
namespace python_env {

using EnvVars = std::vector<std::pair<std::string, std::string>>;

// ---------------------------------------------------------------------------
// Locked wheels

struct LockedWheel {
    std::string name;  // normalized per PEP 503
    std::string version;
    std::string url;
    std::string sha256;
    uint64_t size = 0;
};

std::string normalize_name(const std::string& name);
bool is_sha256_hex(const std::string& value);
std::string sha256_hex(const std::string& data);

// True when dotted numeric version `have` is at least `need`.
bool version_at_least(const std::string& have, const std::string& need);

// A backend's own rules, called for each parsed wheel with its URL host.
using WheelCheck = std::function<void(const LockedWheel& wheel, const std::string& host)>;

// Parses a JSON array of {name, version, url, sha256, size} into wheels sorted
// by name. Errors, also those of `check`, throw std::invalid_argument prefixed
// with `what`. A built-in lock allows https URLs only; a local one also
// file:/// URLs and bare file names relative to its directory.
std::vector<LockedWheel> parse_wheels(const nlohmann::json& packages, bool local,
                                      const std::string& what, const WheelCheck& check = nullptr);

// Rejects CUDA packages, and Torch-stack wheels from PyPI (those are CUDA
// builds), for environments that must run on ROCm.
void require_rocm_wheel(const LockedWheel& wheel, const std::string& host);

const LockedWheel* find_wheel(const std::vector<LockedWheel>& wheels, const std::string& name);

// uv requirements in `name @ url --hash=sha256:<hex>` form, one per line.
std::string requirements_text(const std::vector<LockedWheel>& wheels);
uint64_t download_bytes(const std::vector<LockedWheel>& wheels);

// Turns bare file names into file:// URLs inside `dir`, after checking that
// each file exists with the locked size.
void resolve_local_wheels(std::vector<LockedWheel>& wheels, const std::filesystem::path& dir);

std::optional<nlohmann::json> read_json(const std::filesystem::path& path);
void write_file_atomically(const std::filesystem::path& path, const std::string& content);

// ---------------------------------------------------------------------------
// Shared uv resources

struct UvPin {
    std::string version;
    std::string url;
    std::string sha256;
    uint64_t size = 0;
};

UvPin parse_uv_pin(const nlohmann::json& pin);
// The pin in resources/uv.json.
UvPin shipped_uv_pin();

struct SharedTools {
    std::filesystem::path root;

    std::filesystem::path uv(const std::string& version) const {
        return root / ("uv-" + version) / "uv";
    }
    std::filesystem::path cache() const { return root / "cache"; }
    std::filesystem::path pythons() const { return root / "python"; }
    std::filesystem::path lock_file() const { return root / ".tools.lock"; }
};

// <bin>/uv in Lemonade's backend directory.
SharedTools shared_tools();

// The environment for every uv invocation: no user configuration, the shared
// cache and the shared CPython installs.
EnvVars uv_env(const SharedTools& tools);

// ---------------------------------------------------------------------------
// Install progress and steps

class InstallCancelled : public std::runtime_error {
public:
    InstallCancelled() : std::runtime_error("Install cancelled") {}
};

// Reports a fixed number of install steps to a download progress listener.
class InstallProgress {
public:
    InstallProgress(DownloadProgressCallback callback, int steps, uint64_t download_bytes);

    // Throws InstallCancelled once the listener asks to stop.
    void step(int index, const std::string& file, int percent);
    // Returns false once the listener asks to stop.
    bool bytes(int index, const std::string& file, size_t done, size_t total);
    void complete(const std::string& file);

    // A heartbeat for run_step that reports `step` and honours cancellation.
    std::function<void()> heartbeat(int index, const std::string& file, int percent);

private:
    bool send(int index, const std::string& file, size_t done, size_t total, int percent,
              bool complete);

    DownloadProgressCallback callback_;
    int steps_;
    uint64_t download_bytes_;
};

// Runs `program` to completion with its output in the server log under `tag`.
// `heartbeat` runs about once a second and may throw to cancel; the child is
// killed then, and also after `timeout_seconds` when that is positive.
void run_step(const std::filesystem::path& program, const std::vector<std::string>& args,
              const EnvVars& env, const std::filesystem::path& working_dir,
              const std::function<void()>& heartbeat, const std::string& what,
              const std::string& tag, int timeout_seconds = 0);

// The uv binary for `pin`, downloaded, checked against its SHA-256 and
// extracted into the shared tools on first use.
std::filesystem::path ensure_uv(const SharedTools& tools, const UvPin& pin,
                                InstallProgress& progress, int step_index,
                                const std::string& tag);

std::filesystem::path env_python(const std::filesystem::path& env_dir);

// A virtualenv at <env_dir>/venv on the exact CPython `python_version`.
void create_venv(const std::filesystem::path& uv, const SharedTools& tools,
                 const std::filesystem::path& env_dir, const std::string& python_version,
                 const std::function<void()>& heartbeat, const std::string& tag);

// Installs exactly `wheels` by URL and hash: no index, no source builds, no
// dependency resolution. Files are hard-linked from the shared cache.
void install_wheels(const std::filesystem::path& uv, const SharedTools& tools,
                    const std::filesystem::path& env_dir, const std::vector<LockedWheel>& wheels,
                    const std::function<void()>& heartbeat, const std::string& tag);

void pip_check(const std::filesystem::path& uv, const SharedTools& tools,
               const std::filesystem::path& env_dir, const std::function<void()>& heartbeat,
               const std::string& tag);

// The ROCm SDK tree (site-packages/_rocm_sdk_core) of an environment that
// installs ROCm from AMD's wheels.
std::optional<std::filesystem::path> rocm_sdk_core_root(const std::filesystem::path& env_dir);

// ---------------------------------------------------------------------------
// Environment store of one backend

struct Layout {
    std::filesystem::path root;

    std::filesystem::path envs() const { return root / "envs"; }
    std::filesystem::path active_file() const { return root / "active.json"; }
    std::filesystem::path version_file() const { return root / "version.txt"; }
    std::filesystem::path lock_file() const { return root / ".install.lock"; }
};

inline constexpr const char* kReadyMarker = "lemonade-ready.json";
inline constexpr const char* kInUseLock = ".in-use.lock";

struct ActiveEnv {
    std::string id;
    std::filesystem::path dir;
};

// The active environment, only when its ready marker names the same id and its
// interpreter exists. A half-built or foreign directory is never active.
std::optional<ActiveEnv> read_active_env(const Layout& layout);

// Advisory file lock: exclusive for an install, shared while a server runs from
// an environment. Released on destruction or process exit. try_acquire returns
// null only while another holder conflicts; a lock file that cannot be opened or
// locked throws, so callers never wait on an error.
class FileLock {
public:
    static std::unique_ptr<FileLock> try_acquire(const std::filesystem::path& path, bool exclusive);
    ~FileLock();
    FileLock(const FileLock&) = delete;
    FileLock& operator=(const FileLock&) = delete;

private:
    explicit FileLock(intptr_t handle) : handle_(handle) {}
    intptr_t handle_;
};

struct InstallSteps {
    std::function<void(const std::filesystem::path& env_dir)> create_env;
    std::function<void(const std::filesystem::path& env_dir)> install_packages;
    // Returns the record kept in the ready marker; throws when the environment
    // does not match its lock.
    std::function<nlohmann::json(const std::filesystem::path& env_dir)> validate;
};

enum class InstallOutcome { AlreadyInstalled, Installed };

// Builds a fresh environment at its final path and activates it only after
// validation. Any failure, including InstallCancelled, removes the new
// directory and leaves the previous active environment untouched.
InstallOutcome install_env(const Layout& layout, const std::string& id, bool force,
                           const InstallSteps& steps);

// Removes environments other than the active one that no running server holds.
void remove_inactive_envs(const Layout& layout);

// Removes every environment of `layout` and its records. Refuses, removing
// nothing, while an install runs or any server, in this or another process,
// runs from one of them.
void remove_store(const Layout& layout);

}  // namespace python_env
}  // namespace backends
}  // namespace lemon
