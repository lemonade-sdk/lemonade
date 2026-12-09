#pragma once

#include "lemon/backends/backend_registry.h"
#include "lemon/backends/backend_utils.h"
#include "lemon/wrapped_server.h"

#include <filesystem>

namespace lemon {
namespace backends {

class StrataServer : public WrappedServer, public ISlotsServer {
public:
    StrataServer(const std::string& log_level, ModelManager* model_manager,
                 BackendManager* backend_manager);
    ~StrataServer() override;
    static InstallParams get_install_params(const std::string& backend, const std::string& version);
    static InstallParams get_install_params_for_runtime(const std::string& backend,
                                                        const std::string& version,
                                                        const std::string& runtime);
    void load(const std::string& model_name, const ModelInfo& model_info,
              const RecipeOptions& options, bool do_not_upgrade = false) override;
    void unload() override;
    json chat_completion(const json& request) override;
    json responses(const json& request) override;
    json get_slots() override;
    json slots_action(int slot_id, const std::string& action, const json& request_body) override;

private:
    std::string runtime_dir_;
};

namespace strata {
struct LaunchPaths {
    std::filesystem::path control;
    std::filesystem::path python;
    std::filesystem::path executable;
    std::filesystem::path cache;
};
LaunchPaths launch_paths(const std::filesystem::path& install,
                         const std::filesystem::path& executable,
                         const std::filesystem::path& cache);
std::string engine_asset(const std::string& platform, const std::string& backend,
                         const std::string& arch, const json& assets, const std::string& family = "qwen");
std::string feed_asset_release(const std::string& version, const std::string& url);
std::string program_for_selection(const std::string& executable, const json& selection);
std::vector<BackendAsset> additional_assets(const std::string& backend, const std::string& version);
bool rocm_runtime_arch_supported(const std::string& arch, const std::string& runtime);
json checkpoint_selection(const std::string& checkpoint);
double streaming_memory_pool_gb(const json& devices, const std::vector<std::string>& backends,
                                double system_ram_gb, bool assume_dgpu_gtt);
void validate_options(int ctx_size, const std::string& custom_args, int parallel, bool embedded_mtp,
                      const std::string& family = "qwen");
std::unique_ptr<WrappedServer> create(const BackendContext& ctx);
const BackendSpec* spec();
const BackendSpec* spec_for_runtime(const std::string& runtime);
const BackendOps* ops();
constexpr uint32_t capabilities() { return capability_mask_of<StrataServer>(); }
}  // namespace strata
}  // namespace backends
}  // namespace lemon
