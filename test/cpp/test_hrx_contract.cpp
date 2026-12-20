// Proves HRX keeps its narrow install, custom-argument, and process-launch
// contract. These checks resolve runtime options and call the launch helpers without
// starting the backend or duplicating descriptor-derived data tables.

#include "lemon/backends/backend_ops.h"
#include "lemon/backends/hrx/hrx.h"
#include "lemon/backends/hrx/hrx_server.h"
#include "lemon/model_manager.h"
#include "lemon/models/json_catalog.h"
#include "lemon/recipe_options.h"
#include "lemon/system_info.h"
#include "lemon/utils/custom_args.h"

#include <cstdio>
#include <exception>
#include <fstream>
#include <functional>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace {

namespace hrx = lemon::backends::hrx;
using lemon::backends::HrxServer;

constexpr const char* kReleaseVersion = "hrx-b129";

int failures = 0;

void check(const std::string& what, bool ok) {
    std::printf("%s %s\n", ok ? "PASS" : "FAIL", what.c_str());
    if (!ok) {
        ++failures;
    }
}

bool throws_exception(const std::function<void()>& operation) {
    try {
        operation();
    } catch (const std::exception&) {
        return true;
    }
    return false;
}

void check_launch_contract() {
    const std::vector<std::string> expected_argv = {
        "-m", "/models/qualified.gguf",
        "--ctx-size", "32768",
        "--device", "HRX0",
        "--port", "14123",
        "--jinja",
        "--metrics",
        "--threads", "7",
        "--load-mode", "none",
        "--parallel", "1",
    };
    const auto argv = hrx::build_server_argv(
        "/models/qualified.gguf", 32768, 14123, "--threads 7 --load-mode none");
    check("HRX builds the complete managed argv with a benign custom tail",
          argv == expected_argv);

    const std::vector<std::string> expected_default_argv = {
        "-m", "/models/qualified.gguf",
        "--ctx-size", "32768",
        "--device", "HRX0",
        "--port", "14123",
        "--jinja",
        "--metrics",
        "--parallel", "1",
    };
    check("HRX pins --parallel 1 when no custom args are given",
          hrx::build_server_argv("/models/qualified.gguf", 32768, 14123, "") ==
              expected_default_argv);

    const std::vector<std::string> expected_override_argv = {
        "-m", "/models/qualified.gguf",
        "--ctx-size", "32768",
        "--device", "HRX0",
        "--port", "14123",
        "--jinja",
        "--metrics",
        "-np", "2",
    };
    check("HRX lets a custom -np override the --parallel default",
          hrx::build_server_argv("/models/qualified.gguf", 32768, 14123,
                                 "-np 2") == expected_override_argv);

    std::string host_igpu_arch;
    std::vector<std::string> host_dgpu_archs;
    try {
        const auto sys = lemon::create_system_info();
        const auto igpu = sys->get_amd_igpu_device();
        if (igpu.available) {
            host_igpu_arch = lemon::identify_rocm_arch_from_name(igpu.name);
        }
        for (const auto& dgpu : sys->get_amd_dgpu_devices()) {
            if (dgpu.available) {
                const std::string arch = lemon::identify_rocm_arch_from_name(dgpu.name);
                host_dgpu_archs.push_back(arch.empty() ? "unknown" : arch);
            }
        }
    } catch (...) {
        host_igpu_arch.clear();
        host_dgpu_archs.clear();
    }
    check("HRX builds the exact process environment",
          hrx::build_server_environment() ==
              hrx::build_server_environment_for_devices(host_igpu_arch, host_dgpu_archs));

    const std::vector<std::pair<std::string, std::string>> gfx1150_env = {
        {"GGML_DISABLE_VULKAN", "1"},
        {"HSA_OVERRIDE_GFX_VERSION", "11.5.1"},
    };
    const std::vector<std::pair<std::string, std::string>> default_env = {
        {"GGML_DISABLE_VULKAN", "1"},
    };
    check("HRX sets HSA_OVERRIDE_GFX_VERSION=11.5.1 for gfx1150 without AMD dGPU",
          hrx::build_server_environment_for_devices("gfx1150", {}) == gfx1150_env &&
              hrx::build_server_environment_for_arch("gfx1150") == gfx1150_env);
    check("HRX does not set HSA_OVERRIDE_GFX_VERSION on mixed gfx1150 iGPU + gfx1100 dGPU",
          hrx::build_server_environment_for_devices("gfx1150", {"gfx1100"}) == default_env);
    check("HRX does not set HSA_OVERRIDE_GFX_VERSION on mixed gfx1150 iGPU + gfx1151 dGPU",
          hrx::build_server_environment_for_devices("gfx1150", {"gfx1151"}) == default_env);
    check("HRX does not set HSA_OVERRIDE_GFX_VERSION on mixed gfx1150 iGPU + unidentified dGPU",
          hrx::build_server_environment_for_devices("gfx1150", {"unknown"}) == default_env);
    check("HRX does not set HSA_OVERRIDE_GFX_VERSION for other architectures",
          hrx::build_server_environment_for_arch("gfx1100") == default_env);
    check("HRX does not set HSA_OVERRIDE_GFX_VERSION when architecture is empty",
          hrx::build_server_environment_for_arch("") == default_env);
}

void check_admission_contract() {
    const std::set<std::string> expected_reserved_flags = {
        "-c", "-dev", "-dr", "-hf", "-hff", "-hfr", "-m", "-mu",
        "--ctx-size", "--device", "--docker-repo", "--hf-file",
        "--hf-repo", "--jinja", "--metrics", "--model", "--model-url",
        "--no-jinja", "--port",
    };
    check("HRX reserves exactly its managed flags and aliases",
          hrx::reserved_custom_arg_flags() == expected_reserved_flags);

    const bool spaced_flag_rejected = throws_exception([] {
        (void)hrx::build_server_argv(
            "/models/qualified.gguf", 4096, 14123, "-m replacement.gguf");
    });
    check("HRX rejects a space-form managed argument", spaced_flag_rejected);

    const bool equals_flag_rejected = throws_exception([] {
        (void)hrx::build_server_argv(
            "/models/qualified.gguf", 4096, 14123, "--port=1");
    });
    check("HRX rejects an equals-form managed argument", equals_flag_rejected);
}

void check_catalog_mtp_contract() {
    std::ifstream stream(HRX_TEST_CATALOG_PATH);
    const auto catalog = lemon::json::parse(stream);
    const std::string name = "Qwen3.5-35B-A3B-HRX";
    const auto info = lemon::models::parse_registry_row(
        name, catalog.at(name), lemon::models::RegistryRowRules{});
    check("HRX MTP catalog entry parses", info.has_value());
    if (!info) return;

    check("HRX MTP catalog entry selects the HRX recipe",
          info->recipe == "llamacpp-hrx");
    check("HRX MTP catalog entry uses the dedicated MTP checkpoint",
          info->checkpoint() ==
              "unsloth/Qwen3.5-35B-A3B-MTP-GGUF:Qwen3.5-35B-A3B-UD-Q4_K_XL.gguf");
    lemon::RecipeOptions options(info->recipe, lemon::json::object());
    hrx::ops()->resolve_runtime_options(*info, options);
    check("Catalog MTP capability enables draft-mtp",
          options.get_option("hrx_args") == "--spec-type draft-mtp");
}

void check_mtp_contract() {
    lemon::ModelInfo info;
    info.labels = {"chat", "mtp"};
    lemon::RecipeOptions options("llamacpp-hrx", lemon::json::object());
    hrx::ops()->resolve_runtime_options(info, options);
    const auto args = hrx::build_server_argv(
        "/models/qualified.gguf", 4096, 14123, options.get_option("hrx_args"));
    check("MTP capability automatically reaches the HRX launch command",
          lemon::utils::custom_args_has_flag(args, "--spec-type"));
    check("MTP selects draft-mtp without overriding backend draft defaults",
          options.get_option("hrx_args") == "--spec-type draft-mtp");
    hrx::ops()->resolve_runtime_options(info, options);
    check("Repeated resolution does not duplicate MTP arguments",
          options.get_option("hrx_args") == "--spec-type draft-mtp");

    for (const std::string custom : {"--spec-type none", "--spec-type=none",
                                    "--spec-type draft-mtp --spec-draft-n-max 4"}) {
        lemon::RecipeOptions overridden("llamacpp-hrx", {{"hrx_args", custom}});
        hrx::ops()->resolve_runtime_options(info, overridden);
        check("Explicit speculative arguments win: " + custom,
              overridden.get_option("hrx_args") == custom);
    }

    lemon::RecipeOptions disabled("llamacpp-hrx", {{"merge_args", false},
                                                  {"hrx_args", "--threads 7"}});
    hrx::ops()->resolve_runtime_options(info, disabled);
    check("merge_args=false disables automatic MTP defaults",
          disabled.get_option("hrx_args") == "--threads 7");

    info.labels = {"chat"};
    lemon::RecipeOptions ordinary("llamacpp-hrx", {{"hrx_args", "--threads 7"}});
    hrx::ops()->resolve_runtime_options(info, ordinary);
    check("Non-MTP models retain their original arguments",
          ordinary.get_option("hrx_args") == "--threads 7");
}

void check_installer_contract() {
#if defined(__linux__) && (defined(__x86_64__) || defined(__amd64__))
    const auto params = HrxServer::get_install_params("hrx", kReleaseVersion);
    check("HRX installer selects the exact release repository",
          params.repo == "ROCm/ggml-staging-automation");
    check("HRX installer maps the version to the exact release asset",
          params.filename ==
              "llama-hrx-b129-bin-manylinux-hrx-x64.tar.gz");
#else
    const bool unsupported_host_rejected = throws_exception([] {
        (void)HrxServer::get_install_params("hrx", kReleaseVersion);
    });
    check("HRX installer rejects a non-Linux-x86-64 host",
          unsupported_host_rejected);
#endif

    const bool wrong_backend_rejected = throws_exception([] {
        (void)HrxServer::get_install_params("rocm", kReleaseVersion);
    });
    check("HRX installer rejects another backend", wrong_backend_rejected);
}

}  // namespace

int main() {
    try {
        check_launch_contract();
        check_admission_contract();
        check_catalog_mtp_contract();
        check_mtp_contract();
        check_installer_contract();
    } catch (const std::exception& error) {
        check(std::string("unexpected exception: ") + error.what(), false);
    }

    if (failures == 0) {
        std::printf("\nAll HRX contract checks passed.\n");
        return 0;
    }
    std::printf("\n%d HRX contract check(s) failed.\n", failures);
    return 1;
}
