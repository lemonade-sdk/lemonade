#include <lemon/backends/install_staging.h>
#include <lemon/backends/llamacpp/llamacpp.h>
#include <lemon/backends/thenoise/thenoise_server.h>
#include <lemon/backends/whispercpp/whispercpp.h>
#include <lemon/config_file.h>
#include <lemon/runtime_config.h>
#include <lemon/server/download_manager.h>
#include <lemon/utils/path_utils.h>

#include <nlohmann/json.hpp>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <future>
#include <stdexcept>
#include <string>
#include <thread>

using lemon::RuntimeConfig;
using nlohmann::json;

namespace lemon {
struct RuntimeConfigTestHook {
    static void activate(RuntimeConfig& config, const std::function<void()>& on_wait,
                         ConfigSideEffectCallback persist) {
        config.set_strata_runtime_transactionally_impl(
            "qwen", "inkling", [](const std::function<void()>& commit) { commit(); },
            std::move(persist), on_wait);
    }
};
}

namespace {

int failures = 0;

// A config that never named a setting has to answer with its default. Reaching for a
// missing key through a const object reads past the end, and the model store reads
// both of these on every rebuild.
void expect_absent_key_answers_default(const std::string& key, bool answered) {
    if (answered) {
        std::printf("[FAIL] an absent %s did not answer its default\n", key.c_str());
        ++failures;
    } else {
        std::printf("[PASS] an absent %s answers its default\n", key.c_str());
    }
}

void expect_accepted(const std::string& section, const std::string& key, const json& value) {
    RuntimeConfig config(json::object());
    try {
        config.set({{section, {{key, value}}}});
        std::printf("[PASS] %s.%s is accepted\n", section.c_str(), key.c_str());
    } catch (const std::invalid_argument& error) {
        std::printf("[FAIL] %s.%s was rejected: %s\n", section.c_str(), key.c_str(), error.what());
        ++failures;
    }
}

void expect_rejected(const std::string& section, const std::string& key, const json& value,
                     const std::string& expected_message) {
    RuntimeConfig config(json::object());
    try {
        config.set({{section, {{key, value}}}});
        std::printf("[FAIL] %s.%s was accepted\n", section.c_str(), key.c_str());
        ++failures;
    } catch (const std::invalid_argument& error) {
        const std::string message = error.what();
        if (message.find(expected_message) == std::string::npos) {
            std::printf("[FAIL] %s.%s rejected with unexpected message: %s\n",
                        section.c_str(), key.c_str(), message.c_str());
            ++failures;
        } else {
            std::printf("[PASS] %s.%s is rejected\n", section.c_str(), key.c_str());
        }
    }
}

void expect_unknown_key(const std::string& section, const std::string& key, const json& value) {
    expect_rejected(section, key, value, "Unknown key: '" + section + "." + key + "'");
}

void expect_args_variant(const lemon::BackendDescriptor& descriptor,
                         const std::string& variant, const std::string& args) {
    const std::string key = variant + "_args";
    const json defaults = descriptor.config_defaults();
    if (!defaults.contains(key) || defaults.at(key) != "") {
        std::printf("[FAIL] %s.%s missing from defaults\n", descriptor.recipe.c_str(), key.c_str());
        ++failures;
    } else {
        std::printf("[PASS] %s.%s in defaults\n", descriptor.recipe.c_str(), key.c_str());
    }

    RuntimeConfig config(json::object());
    try {
        config.set({{descriptor.effective_config_section(), {{key, args}}}});
        const json resolved = config.recipe_options(variant);
        const std::string option_key = descriptor.recipe + "_args";
        if (resolved.value(option_key, std::string{}) == args) {
            std::printf("[PASS] %s.%s resolves to %s\n",
                        descriptor.recipe.c_str(), key.c_str(), option_key.c_str());
        } else {
            std::printf("[FAIL] %s.%s does not resolve to %s\n",
                        descriptor.recipe.c_str(), key.c_str(), option_key.c_str());
            ++failures;
        }
    } catch (const std::exception& error) {
        std::printf("[FAIL] %s.%s could not be configured: %s\n",
                    descriptor.recipe.c_str(), key.c_str(), error.what());
        ++failures;
    }
}

}  // namespace

int main() {
    for (const std::string runtime : {"qwen", "qwen4-lite", "qwen4", "ling32", "hy4", "inkling"}) {
        expect_accepted("strata", "runtime", runtime);
    }
    for (const std::string runtime : {"xrt", "hrx"}) {
        expect_accepted("flm", "runtime", runtime);
        expect_rejected("strata", "runtime", runtime, "'strata.runtime'");
    }
    expect_rejected("strata", "runtime", 1, "'strata.runtime'");
    expect_rejected("flm", "runtime", "inkling", "'flm.runtime'");
    {
        RuntimeConfig config(json::object());
        config.set({{"flm", {{"runtime", "hrx"}}}, {"strata", {{"runtime", "inkling"}}}});
        config.set({{"strata", {{"runtime", "hy4"}}}});
        if (config.backend_string("flm", "runtime") != "hrx" ||
            config.backend_string("strata", "runtime") != "hy4") {
            std::puts("[FAIL] Strata runtime changes must not modify FLM");
            ++failures;
        }
    }
    {
        RuntimeConfig config({{"strata", {{"runtime", "qwen"}}}});
        std::atomic<bool> release{false};
        std::promise<void> persisting;
        auto persisting_ready = persisting.get_future();
        std::promise<void> blocked;
        auto blocked_ready = blocked.get_future();
        std::mutex persisted_mutex;
        json persisted = {{"strata", {{"runtime", "qwen"}}}};
        std::thread settings([&] {
            config.set({{"log_level", "debug"}}, nullptr, [&](const json& updated) {
                json snapshot;
                {
                    std::lock_guard<std::mutex> lock(persisted_mutex);
                    snapshot = persisted;
                }
                persisting.set_value();
                while (!release.load()) std::this_thread::sleep_for(std::chrono::milliseconds(5));
                snapshot["log_level"] = updated["log_level"];
                std::lock_guard<std::mutex> lock(persisted_mutex);
                persisted = snapshot;
            });
        });
        if (persisting_ready.wait_for(std::chrono::seconds(2)) != std::future_status::ready) {
            release.store(true);
            settings.join();
            std::puts("[FAIL] Settings persistence did not start");
            ++failures;
        } else {
            std::thread activation([&] {
                lemon::RuntimeConfigTestHook::activate(config, [&] { blocked.set_value(); },
                    [&](const json& applied) {
                        std::lock_guard<std::mutex> lock(persisted_mutex);
                        persisted["strata"]["runtime"] = applied["strata"]["runtime"];
                    });
            });
            const bool waited = blocked_ready.wait_for(std::chrono::seconds(2)) == std::future_status::ready;
            release.store(true);
            settings.join();
            activation.join();
            if (!waited || config.backend_string("strata", "runtime") != "inkling" ||
                persisted["strata"]["runtime"] != "inkling" || persisted["log_level"] != "debug") {
                std::puts("[FAIL] Runtime activation did not wait for settings persistence");
                ++failures;
            }
        }
    }
    {
        RuntimeConfig config({{"strata", {{"runtime", "qwen"}}}});
        std::atomic<bool> effect_started{false};
        std::atomic<bool> release_effect{false};
        std::thread first([&] {
            try {
                config.set({{"strata", {{"runtime", "inkling"}}}}, [&](const json&) {
                    effect_started.store(true);
                    while (!release_effect.load()) std::this_thread::sleep_for(std::chrono::milliseconds(5));
                    throw std::runtime_error("effect failed");
                });
            } catch (const std::runtime_error&) {}
        });
        for (int i = 0; i < 200 && !effect_started.load(); ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        std::thread concurrent([&] {
            config.set({{"log_level", "debug"}});
        });
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        release_effect.store(true);
        first.join();
        concurrent.join();
        if (config.backend_string("strata", "runtime") != "qwen" ||
            config.log_level() != "debug") {
            std::puts("[FAIL] Failed effect rollback overwrote or lost a concurrent setting");
            ++failures;
        }
    }
    {
        RuntimeConfig config({{"strata", {{"runtime", "qwen"}}}});
        const json change = {{"strata", {{"runtime", "inkling"}}}};
        int calls = 0;
        const auto effect = [&](const json& applied) {
            ++calls;
            if (calls == 1) throw std::runtime_error("unload failed");
            if (applied != change) throw std::runtime_error("missing pending effect");
        };
        try {
            config.set(change, effect);
            std::puts("[FAIL] Failed runtime effect was not reported");
            ++failures;
        } catch (const std::runtime_error&) {}
        if (config.backend_string("strata", "runtime") != "qwen") {
            std::puts("[FAIL] Failed runtime effect was not rolled back");
            ++failures;
        }
        const auto result = config.set(change, effect);
        if (calls != 2 || result.at("updated") != change) {
            std::puts("[FAIL] Failed runtime effect was not retried and returned for persistence");
            ++failures;
        }
        config.set(change, effect);
        if (calls != 2) {
            std::puts("[FAIL] Completed runtime effect was repeated");
            ++failures;
        }
    }
    {
        RuntimeConfig config(json::object());
        expect_absent_key_answers_default("disable_model_filtering", config.disable_model_filtering());
        expect_absent_key_answers_default("enable_dgpu_gtt", config.enable_dgpu_gtt());
    }
    {
        RuntimeConfig config({{"strata", {{"runtime", "qwen"}}}});
        const auto transaction = [&](const std::function<void()>& commit) {
            if (config.backend_string("strata", "runtime") != "qwen") {
                throw std::runtime_error("runtime changed before promotion");
            }
            commit();
        };
        try {
            config.set_strata_runtime_transactionally("qwen", "inkling", transaction,
                [](const json&) { throw std::runtime_error("activation failed"); });
            std::puts("[FAIL] Failed Strata activation succeeded");
            ++failures;
        } catch (const std::runtime_error&) {}
        if (config.backend_string("strata", "runtime") != "qwen") {
            std::puts("[FAIL] Failed Strata activation changed the runtime");
            ++failures;
        }
        bool applied = false;
        config.set_strata_runtime_transactionally("qwen", "inkling", transaction,
            [&](const json& diff) { applied = diff["strata"]["runtime"] == "inkling"; });
        if (!applied || config.backend_string("strata", "runtime") != "inkling") {
            std::puts("[FAIL] Successful Strata activation did not commit the runtime");
            ++failures;
        }
        try {
            config.set_strata_runtime_transactionally("qwen", "hy4",
                [](const std::function<void()>&) {}, nullptr);
            std::puts("[FAIL] Stale Strata activation was accepted");
            ++failures;
        } catch (const std::runtime_error&) {}
    }
    {
        RuntimeConfig config({{"strata", {{"runtime", "qwen"}}}});
        lemon::DownloadManager downloads;
        std::atomic<bool> started{false};
        std::atomic<bool> release{false};
        auto install = [&](lemon::DownloadProgressCallback, lemon::utils::CancelToken) {
            started.store(true);
            while (!release.load()) std::this_thread::sleep_for(std::chrono::milliseconds(5));
        };
        downloads.start("backend:strata:rocm", "backend", "strata:rocm", install, true, true);
        while (!started.load()) std::this_thread::sleep_for(std::chrono::milliseconds(5));
        const json change = {{"strata", {{"rocm_bin", "v0.2.29"}}}};
        bool rejected = false;
        try {
            config.set(change, [&](const json&) {
                downloads.run_tracked("backend:strata:rocm", "backend", "strata:rocm", install);
            });
        } catch (const std::runtime_error&) {
            rejected = true;
        }
        bool pending_rejected = true;
        try {
            config.set_strata_runtime_transactionally(
                "qwen", "inkling", [](const std::function<void()>& commit) { commit(); }, nullptr);
            pending_rejected = false;
        } catch (const std::runtime_error&) {
            pending_rejected = true;
        }
        release.store(true);
        downloads.cancel_all();
        const json retried = config.set(change, [](const json&) {});
        if (!rejected || pending_rejected || retried["updated"] != change) {
            std::puts("[FAIL] Conflicting install did not allow a clean runtime retry");
            ++failures;
        }
    }
    {
        namespace fs = std::filesystem;
        const fs::path root = fs::temp_directory_path() /
            ("strata-runtime-switch-" +
             std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
        const fs::path installed = root / "strata";
        const fs::path staged = root / "strata.staging";
        fs::create_directories(installed);
        fs::create_directories(staged);
        std::ofstream(installed / "strata") << "old";
        std::ofstream(staged / "strata") << "new";
        RuntimeConfig config({{"strata", {{"runtime", "qwen"}}}});
        const auto config_dir = lemon::utils::path_to_utf8(root);
        lemon::ConfigFile::save(config_dir, {{"strata", {{"runtime", "qwen"}}}});
        fs::create_directory(root / "config.json.tmp");
        const auto swap = [&](const std::function<void()>& commit) {
            if (config.backend_string("strata", "runtime") != "qwen") {
                throw std::runtime_error("runtime changed before swap");
            }
            if (lemon::backends::commit_staged_install(
                    staged.string(), installed.string(), "strata", commit).empty()) {
                throw std::runtime_error("missing staged engine");
            }
        };
        const auto persist = [&](const json& applied) {
            lemon::ConfigFile::save(config_dir, applied);
        };
        try {
            config.set_strata_runtime_transactionally("qwen", "inkling", swap, persist);
            std::puts("[FAIL] Failed Strata persistence succeeded");
            ++failures;
        } catch (const std::runtime_error&) {}
        std::string binary;
        std::ifstream(installed / "strata") >> binary;
        if (binary != "old" || config.backend_string("strata", "runtime") != "qwen" ||
            lemon::ConfigFile::load_raw(config_dir)["strata"]["runtime"] != "qwen") {
            std::puts("[FAIL] Failed activation did not restore the engine and runtime");
            ++failures;
        }
        fs::remove(root / "config.json.tmp");
        config.set_strata_runtime_transactionally("qwen", "inkling", swap, persist);
        std::ifstream(installed / "strata") >> binary;
        if (binary != "new" || config.backend_string("strata", "runtime") != "inkling" ||
            lemon::ConfigFile::load_raw(config_dir)["strata"]["runtime"] != "inkling") {
            std::puts("[FAIL] Successful activation did not install the engine and runtime");
            ++failures;
        }
        fs::remove_all(root);
    }
    {
        RuntimeConfig config(json::object());
        const json first = {{"strata", {{"runtime", "inkling"}}},
                            {"telemetry", {{"otlp", {{"headers", {{"Old", "value"}}}}}}}};
        try {
            config.set(first, [](const json&) { throw std::runtime_error("effect failed"); });
        } catch (const std::runtime_error&) {}
        if (config.backend_string("strata", "runtime") == "inkling") {
            std::puts("[FAIL] Failed combined effect was not rolled back");
            ++failures;
        }
        const json second = {{"telemetry", {{"otlp", {{"headers", json::object()}}}}}};
        json retried;
        const auto result = config.set(second, [&](const json& applied) { retried = applied; });
        if (retried["telemetry"]["otlp"]["headers"] != json::object() ||
            result["updated"]["telemetry"]["otlp"]["headers"] != json::object()) {
            std::puts("[FAIL] Retry loses the replacement telemetry headers");
            ++failures;
        }
    }

    try {
        RuntimeConfig::validate_backend_choice("llamacpp", "system");
#ifdef __linux__
        std::puts("[PASS] llamacpp system backend is accepted on Linux");
#else
        std::puts("[FAIL] llamacpp system backend was accepted on an unsupported platform");
        ++failures;
#endif
    } catch (const std::invalid_argument& error) {
#ifdef __linux__
        std::printf("[FAIL] llamacpp system backend was rejected on Linux: %s\n", error.what());
        ++failures;
#else
        std::puts("[PASS] llamacpp system backend is rejected on unsupported platforms");
#endif
    }

    expect_args_variant(lemon::backends::llamacpp::descriptor, "cuda", "--threads 4");
    expect_args_variant(lemon::backends::whispercpp::descriptor, "vulkan", "--convert");
    expect_args_variant(lemon::backends::whispercpp::descriptor, "rocm", "--convert");

    // _bin / _args keys must name a backend variant the section actually has.
    expect_unknown_key("flm", "flm_bin", "builtin");
    expect_unknown_key("flm", "random_bin", "builtin");
    expect_unknown_key("flm", "foo_args", "");
    expect_unknown_key("llamacpp", "vulkan_bin_extra", "builtin");
    expect_unknown_key("llamacpp", "vulkan_args_extra", "");
    expect_unknown_key("llamacpp", "npu_bin", "builtin");
    expect_unknown_key("whispercpp", "cuda_args", "");

    expect_accepted("llamacpp", "vulkan_bin", "builtin");
    expect_accepted("llamacpp", "cuda_bin", "b8664");
    expect_accepted("llamacpp", "vulkan_args", "--no-mmap");
    expect_accepted("llamacpp", "cuda_args", "--no-mmap");
    expect_accepted("llamacpp", "args", "--no-mmap");
    expect_accepted("flm", "npu_bin", "builtin");
    expect_accepted("flm", "args", "");
    expect_accepted("ryzenai", "server_bin", "latest");
    expect_accepted("hrx", "hrx_bin", "builtin");
    expect_accepted("thenoise", "rocm_bin", "builtin");
    expect_accepted("thenoise", "cuda_bin", "builtin");

#if defined(__linux__) && defined(__x86_64__)
    try {
        const auto cuda = lemon::backends::TheNoiseServer::get_install_params("cuda", "test-tag");
        if (cuda.repo == "lemonade-sdk/thenoise" &&
            cuda.filename == "test-tag-cuda-x64.tar.gz") {
            std::puts("[PASS] TheNoise CUDA uses the shared Linux release asset");
        } else {
            std::puts("[FAIL] TheNoise CUDA release asset name is incorrect");
            ++failures;
        }
    } catch (const std::exception& e) {
        std::printf("[FAIL] TheNoise CUDA install params failed: %s\n", e.what());
        ++failures;
    }
#elif defined(_WIN32) && (defined(__x86_64__) || defined(_M_X64) || defined(_M_AMD64))
    try {
        const auto cuda = lemon::backends::TheNoiseServer::get_install_params("cuda", "test-tag");
        if (cuda.repo == "lemonade-sdk/thenoise" &&
            cuda.filename == "test-tag-cuda-win-x64.zip") {
            std::puts("[PASS] TheNoise CUDA uses the shared Windows release asset");
        } else {
            std::puts("[FAIL] TheNoise CUDA release asset name is incorrect");
            ++failures;
        }
    } catch (const std::exception& e) {
        std::printf("[FAIL] TheNoise CUDA install params failed: %s\n", e.what());
        ++failures;
    }
#else
    try {
        (void)lemon::backends::TheNoiseServer::get_install_params("cuda", "test-tag");
        std::puts("[FAIL] TheNoise CUDA is accepted on an unsupported platform");
        ++failures;
    } catch (const std::runtime_error&) {
        std::puts("[PASS] TheNoise CUDA is rejected on unsupported platforms");
    }
#endif

    expect_rejected("llamacpp", "vulkan_bin", 1, "'llamacpp.vulkan_bin' must be a string");
    expect_rejected("llamacpp", "vulkan_args", 1, "'llamacpp.vulkan_args' must be a string");
    const std::string missing_bin =
        (std::filesystem::temp_directory_path() / "lemonade-does-not-exist" / "llama-server")
            .string();
    expect_rejected("llamacpp", "vulkan_bin", missing_bin,
                    "'llamacpp.vulkan_bin' path does not exist");

    return failures == 0 ? 0 : 1;
}
