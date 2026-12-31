#pragma once

#include "lemon/backends/backend_ops.h"
#include "lemon/backends/backend_utils.h"
#include "lemon/server_process.h"

#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>
#include <vector>

namespace lemon::backends::runtime {
struct PreparedProfileLaunch;
struct ProfileLaunchRequest;
}

namespace lemon::backends::strata {

struct LaunchPaths {
    std::filesystem::path control;
    std::filesystem::path python;
    std::filesystem::path executable;
    std::filesystem::path cache;
};

LaunchPaths launch_paths(const std::filesystem::path& install, const std::filesystem::path& executable,
                         const std::filesystem::path& cache);
ServerCommand server_command(const LaunchPaths& paths, const std::filesystem::path& config, int port);
std::string engine_asset(const std::string& platform, const std::string& backend, const std::string& arch,
                         const json& assets);
InstallParams install_params(const std::string& backend, const std::string& version);
std::string resolve_engine_asset(const std::string& backend, const std::string& version,
                                 const std::string& asset_pattern);
std::vector<BackendAsset> additional_assets(const std::string& backend, const std::string& version);
std::string asset_hash(const std::string& version, const std::string& filename);
json checkpoint_selection(const std::string& checkpoint);
double streaming_memory_pool_gb(const json& devices, const std::vector<std::string>& backends,
                                double system_ram_gb, bool assume_dgpu_gtt);
void validate_options(int ctx_size, const std::string& custom_args, int parallel, bool embedded_mtp);
json slots(const std::string& slots_path, const std::function<json(const std::string&)>& get);
const BackendOps* engine_ops();
runtime::PreparedProfileLaunch prepare_launch(const runtime::ProfileLaunchRequest& request, std::uint64_t instance_id);

}
