#include <cstdio>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include <lemon/backends/openmoss/openmoss.h>
#include <lemon/backends/openmoss/openmoss_server.h>
#include <lemon/recipe_options.h>

namespace {

int g_failures = 0;

void check(const char* name, bool ok) {
    std::printf("[%s] %s\n", ok ? "PASS" : "FAIL", name);
    if (!ok) {
        ++g_failures;
    }
}

std::optional<std::string> find_env(
    const std::vector<std::pair<std::string, std::string>>& env,
    const std::string& key) {
    for (const auto& entry : env) {
        if (entry.first == key) {
            return entry.second;
        }
    }
    return std::nullopt;
}

class TestOpenMossServer : public lemon::backends::OpenMossServer {
public:
    TestOpenMossServer()
        : lemon::backends::OpenMossServer("error", nullptr, nullptr) {
        set_descriptor(&lemon::backends::openmoss::descriptor);
    }

    void configure(const lemon::RecipeOptions& options,
                   const std::string& active_backend = "",
                   bool force_empty_backend_option = false) {
        force_empty_backend_option_ = force_empty_backend_option;
        set_model_metadata(
            "test-openmoss",
            "test/openmoss",
            lemon::ModelType::TTS,
            lemon::DeviceType::DEVICE_GPU,
            options);
        if (!active_backend.empty()) {
            set_active_backend(active_backend);
        }
    }

    lemon::ServerCommand voice_design_cmd(const std::string& model_path) const {
        return build_voice_design_command(model_path);
    }

protected:
    std::string resolve_common_gpu_visibility_backend(const std::string& recipe) const override {
        if (force_empty_backend_option_) {
            return "";
        }
        return lemon::backends::OpenMossServer::resolve_common_gpu_visibility_backend(recipe);
    }

private:
    bool force_empty_backend_option_ = false;
};

void test_voice_design_vulkan_device_selection() {
    TestOpenMossServer server;
    server.configure(lemon::RecipeOptions(
        "openmoss",
        lemon::json{{"openmoss_backend", "vulkan"}, {"openmoss_device", "vulkan1"}}));
    const auto cmd = server.voice_design_cmd("/tmp/voicegen-model");
    check("openmoss descriptor opts into common_gpu_visibility",
          lemon::backends::openmoss::descriptor.common_gpu_visibility);
    check("voice design sets GGML_VK_VISIBLE_DEVICES=1 for vulkan1",
          find_env(cmd.env, "GGML_VK_VISIBLE_DEVICES") == std::optional<std::string>("1"));

    server.configure(lemon::RecipeOptions(
        "openmoss",
        lemon::json{{"openmoss_backend", "vulkan"}, {"openmoss_device", "Vulkan0"}}));
    const auto cmd0 = server.voice_design_cmd("/tmp/voicegen-model");
    check("voice design sets GGML_VK_VISIBLE_DEVICES=0 for Vulkan0",
          find_env(cmd0.env, "GGML_VK_VISIBLE_DEVICES") == std::optional<std::string>("0"));
}

void test_voice_design_active_backend_fallback() {
    TestOpenMossServer server;
    server.configure(
        lemon::RecipeOptions("openmoss", lemon::json{{"openmoss_device", "vulkan1"}}),
        "vulkan",
        /*force_empty_backend_option=*/true);
    const auto cmd = server.voice_design_cmd("/tmp/voicegen-model");
    check("voice design uses active_backend_ fallback when openmoss_backend resolves empty",
          find_env(cmd.env, "GGML_VK_VISIBLE_DEVICES") == std::optional<std::string>("1"));
}

void test_voice_design_auto_and_invalid_device() {
    TestOpenMossServer server;
    server.configure(lemon::RecipeOptions(
        "openmoss",
        lemon::json{{"openmoss_backend", "vulkan"}, {"openmoss_device", "auto"}}));
    const auto cmd = server.voice_design_cmd("/tmp/voicegen-model");
    check("voice design auto device does not force GGML_VK_VISIBLE_DEVICES",
          !find_env(cmd.env, "GGML_VK_VISIBLE_DEVICES").has_value());

    server.configure(lemon::RecipeOptions(
        "openmoss",
        lemon::json{{"openmoss_backend", "vulkan"}, {"openmoss_device", "Vulkan0,Vulkan1"}}));
    bool rejected = false;
    try {
        (void)server.voice_design_cmd("/tmp/voicegen-model");
    } catch (const std::invalid_argument&) {
        rejected = true;
    }
    check("voice design rejects multi-GPU vulkan selector", rejected);
}

}  // namespace

int main() {
    test_voice_design_vulkan_device_selection();
    test_voice_design_active_backend_fallback();
    test_voice_design_auto_and_invalid_device();
    if (g_failures != 0) {
        std::fprintf(stderr, "%d OpenMOSS device env test(s) failed\n", g_failures);
        return 1;
    }
    std::printf("All OpenMOSS device env tests passed!\n");
    return 0;
}
