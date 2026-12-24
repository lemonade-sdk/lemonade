#pragma once

// TheNoise runs in a locked Python environment. Each of its releases carries a
// manifest that names, for every build, the wheels, the wheels each GPU adds,
// the Python version and the variables the process needs. Lemonade only picks
// the build and the GPUs, so a new release needs no change here.

#include <filesystem>
#include <optional>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "lemon/backends/python_env.h"

namespace lemon {
namespace backends {
namespace thenoise {

inline constexpr const char* kRepo = "lemonade-sdk/thenoise";
inline constexpr const char* kManifestFile = "thenoise-manifest.json";

// One build of a manifest with the wheels for this host.
struct Build {
    std::string python;
    std::string min_glibc;  // empty when the manifest states no floor
    std::vector<python_env::LockedWheel> packages;
    std::vector<std::string> devices;  // GPU ISAs `packages` covers; empty for CUDA
    nlohmann::json launch;  // "env" and "library_dirs", which runtime_env reads
    std::string digest;     // of all of the above
};

// Reads the build `name`, such as "rocm-linux-x86_64". `gpus` are the host's
// GPUs, the one to run on first, each as its ISA or, where only that is known,
// its family. The first must have wheels; others that have none are left out.
// `base_url` is where the files next to the manifest are, empty for a local one.
// Throws std::invalid_argument naming the first thing wrong.
Build parse_manifest(const nlohmann::json& manifest, const std::string& name,
                     const std::vector<std::string>& gpus, const std::string& base_url);

// The host's GPUs in the form parse_manifest takes them; empty for CUDA.
std::vector<std::string> host_gpus(const std::string& backend);

// Whether thenoise.<backend>_bin is the path of the user's own build.
bool uses_own_build(const std::string& backend);

python_env::Layout env_layout(const std::string& backend);

// The active environment when it has the wheels of the GPU to run on.
std::optional<python_env::ActiveEnv> usable_env(const std::string& backend);

// The launcher of the release bundle that an older Lemonade installed, which
// runs until an environment replaces it. Empty when there is none.
std::filesystem::path old_bundle_launcher(const std::string& backend);

// The id of the environment a local manifest describes, or nullopt without one.
std::optional<std::string> local_env_id(const std::string& backend);

// Environment of every TheNoise process in `env_dir`.
python_env::EnvVars runtime_env(const std::string& backend, const std::filesystem::path& env_dir,
                                const nlohmann::json& launch);

// BackendSpec::custom_install_fn. An update that fails keeps what is installed.
void install_env(const std::string& backend, bool force, DownloadProgressCallback progress_cb);

}  // namespace thenoise
}  // namespace backends
}  // namespace lemon
