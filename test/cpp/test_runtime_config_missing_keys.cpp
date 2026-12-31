#include <cstdio>
#include <cstdlib>
#include <exception>
#include <functional>
#include <string>
#include <utility>
#include <vector>
#include <nlohmann/json.hpp>
#include <lemon/config_file.h>
#include <lemon/runtime_config.h>

using json = nlohmann::json;
using lemon::ConfigFile;
using lemon::RuntimeConfig;

#ifdef _WIN32
    #define unset_env(k) _putenv_s(k, "")
#else
    #define unset_env(k) unsetenv(k)
#endif

static int passed = 0;
static int failures = 0;

static void check(bool cond, const std::string& desc) {
    if (cond) {
        std::printf("[PASS] %s\n", desc.c_str());
        ++passed;
    } else {
        std::printf("[FAIL] %s\n", desc.c_str());
        ++failures;
    }
}

int main() {
    // Tests and embedders build a RuntimeConfig from a partial json, without
    // defaults.json merged in; a missing key must read as its default.
    // CI mode overrides log_level to debug, which isn't a missing key's default.
    unset_env("LEMONADE_CI_MODE");
    const json defaults = ConfigFile::base_defaults();
    const RuntimeConfig config(json::object());
    const std::vector<std::pair<std::string, std::function<json()>>> accessors = {
        {"port", [&] { return json(config.port()); }},
        {"host", [&] { return json(config.host()); }},
        {"log_level", [&] { return json(config.log_level()); }},
        {"extra_models_dir", [&] { return json(config.extra_models_dir()); }},
        {"global_timeout", [&] { return json(config.legacy_global_timeout_seconds()); }},
        {"max_loaded_models", [&] { return json(config.max_loaded_models()); }},
        {"models_dir", [&] { return json(config.models_dir()); }},
        {"ctx_size", [&] { return json(config.ctx_size()); }},
        {"offline", [&] { return json(config.offline()); }},
        {"no_fetch_executables", [&] { return json(config.no_fetch_executables()); }},
        {"rocm_channel", [&] { return json(config.rocm_channel()); }},
    };
    for (const auto& [key, read] : accessors) {
        try {
            const json value = read();
            check(value == defaults.at(key),
                  "missing " + key + " reads as its defaults.json value " + defaults.at(key).dump() +
                      " (got " + value.dump() + ")");
        } catch (const std::exception& e) {
            check(false, "missing " + key + " throws: " + e.what());
        }
    }

    check(defaults.at("websocket_port") == "auto",
          "defaults.json websocket_port is \"auto\"");
    try {
        check(config.websocket_port() == 0, "missing websocket_port reads as auto (0)");
    } catch (const std::exception& e) {
        check(false, std::string("missing websocket_port throws: ") + e.what());
    }

    std::printf("\n%d passed, %d failed\n", passed, failures);
    return failures == 0 ? 0 : 1;
}
