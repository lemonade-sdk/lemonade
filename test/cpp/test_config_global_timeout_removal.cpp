// Regression: deprecated global_timeout only extends automatic timeout defaults.
#include <cstdio>
#include <limits>
#include <stdexcept>
#include <nlohmann/json.hpp>
#include <lemon/runtime_config.h>

int main() {
    using json = nlohmann::json;
    using lemon::RuntimeConfig;
    int failed = 0;
    const auto check = [&failed](bool condition, const char* description) {
        std::printf("[%s] %s\n", condition ? "PASS" : "FAIL", description);
        if (!condition) ++failed;
    };

    RuntimeConfig defaults(json{{"global_timeout", 0},
                                {"inference_inactivity_timeout_seconds", -1},
                                {"backend_startup_timeout_seconds", 0}});
    check(defaults.inference_inactivity_timeout_seconds() == 1800,
          "automatic inference default is 1800 seconds");
    check(defaults.backend_startup_timeout_seconds(600) == 600 &&
          defaults.backend_startup_timeout_seconds(1800) == 1800,
          "automatic startup retains backend-specific defaults");

    RuntimeConfig cfg(json{{"global_timeout", 3600}, {"port", 13305},
                           {"inference_inactivity_timeout_seconds", -1},
                           {"backend_startup_timeout_seconds", 0}});
    check(cfg.inference_inactivity_timeout_seconds() == 3600,
          "persisted legacy value extends automatic inference inactivity");
    check(cfg.snapshot().value("global_timeout", 0L) == 3600 &&
          cfg.legacy_global_timeout_seconds() == 3600,
          "valid legacy value remains readable and persisted");
    check(cfg.snapshot().value("port", 0) == 13305,
          "unrelated persisted configuration survives");
    check(cfg.backend_startup_timeout_seconds(600) == 3600 &&
          cfg.backend_startup_timeout_seconds(1800) == 3600,
          "legacy value extends generic and slow backend startup defaults");

    json observed_diff;
    const auto response = cfg.set(json{{"global_timeout", 10800}},
        [&](const json& diff) { observed_diff = diff; });
    check(response.value("status", "") == "success" &&
          response.value("message", "").find("deprecated") != std::string::npos &&
          observed_diff.value("global_timeout", 0L) == 10800,
          "legacy writes succeed, report deprecation and dispatch side effects");
    check(cfg.inference_inactivity_timeout_seconds() == 10800 &&
          cfg.backend_startup_timeout_seconds(600) == 10800,
          "runtime legacy update takes effect");

    cfg.set(json{{"global_timeout", 300}});
    check(cfg.inference_inactivity_timeout_seconds() == 1800 &&
          cfg.backend_startup_timeout_seconds(600) == 600 &&
          cfg.backend_startup_timeout_seconds(1800) == 1800,
          "short legacy value never lowers automatic defaults");
    cfg.set(json{{"global_timeout", 7200}});
    cfg.set(json{{"backend_startup_timeout_seconds", 900}});
    check(cfg.backend_startup_timeout_seconds(600) == 900 &&
          cfg.backend_startup_timeout_seconds(1800) == 900,
          "explicit startup override wins over legacy value and backend default");
    cfg.set(json{{"backend_startup_timeout_seconds", 0}});
    check(cfg.backend_startup_timeout_seconds(600) == 7200,
          "zero restores automatic startup including legacy floor");

    cfg.set(json{{"inference_inactivity_timeout_seconds", 1800}});
    check(cfg.inference_inactivity_timeout_seconds() == 1800,
          "explicit 1800 differs from the automatic sentinel");
    cfg.set(json{{"inference_inactivity_timeout_seconds", 0}});
    cfg.set(json{{"global_timeout", 10800}});
    check(cfg.inference_inactivity_timeout_seconds() == 0,
          "explicitly disabled inference guard survives legacy update");
    cfg.set(json{{"inference_inactivity_timeout_seconds", -1}});
    check(cfg.inference_inactivity_timeout_seconds() == 10800,
          "automatic inference restores legacy floor");
    cfg.set(json{{"global_timeout", 0}});
    check(cfg.legacy_global_timeout_seconds() == 0 &&
          cfg.inference_inactivity_timeout_seconds() == 1800 &&
          cfg.backend_startup_timeout_seconds(600) == 600,
          "clearing legacy value restores automatic defaults");

    const long largest = (std::numeric_limits<long>::max)();
    cfg.set(json{{"global_timeout", largest}});
    check(cfg.inference_inactivity_timeout_seconds() == largest &&
          cfg.backend_startup_timeout_seconds(1800) == largest,
          "large legacy values are not truncated by int or new-setting range");
    cfg.set(json{{"global_timeout", 7200}});
    for (const json& bad : {json(-1), json("3600"), json(1.5),
                            json((std::numeric_limits<uint64_t>::max)())}) {
        bool rejected = false;
        try { cfg.set(json{{"global_timeout", bad}}); }
        catch (const std::invalid_argument&) { rejected = true; }
        check(rejected, "invalid legacy write rejected");
    }
    check(cfg.legacy_global_timeout_seconds() == 7200,
          "invalid writes preserve valid legacy value");
    RuntimeConfig invalid_legacy(json{{"global_timeout", -1}});
    check(invalid_legacy.legacy_global_timeout_seconds() == 0 &&
          invalid_legacy.inference_inactivity_timeout_seconds() == 1800,
          "invalid persisted legacy value does not prevent startup");

    for (const json& bad : {json(-1), json(86401), json("3600"), json(1.5)}) {
        bool rejected = false;
        try { cfg.set(json{{"backend_startup_timeout_seconds", bad}}); }
        catch (const std::invalid_argument&) { rejected = true; }
        check(rejected, "invalid startup timeout rejected");
    }
    check(cfg.backend_startup_timeout_seconds(600) == 7200,
          "invalid startup writes preserve automatic policy");
    bool invalid_persisted_rejected = false;
    try { RuntimeConfig invalid(json{{"backend_startup_timeout_seconds", -1}}); }
    catch (const std::invalid_argument&) { invalid_persisted_rejected = true; }
    check(invalid_persisted_rejected, "invalid persisted startup timeout rejected");

    for (const json& bad : {json(-2), json(86401), json("3600"), json(1.5)}) {
        bool rejected = false;
        try { cfg.set(json{{"inference_inactivity_timeout_seconds", bad}}); }
        catch (const std::invalid_argument&) { rejected = true; }
        check(rejected, "invalid inference idle timeout rejected");
    }
    check(cfg.inference_inactivity_timeout_seconds() == 7200,
          "invalid inference writes preserve automatic policy");
    bool invalid_idle_persisted_rejected = false;
    try { RuntimeConfig invalid(json{{"inference_inactivity_timeout_seconds", -2}}); }
    catch (const std::invalid_argument&) { invalid_idle_persisted_rejected = true; }
    check(invalid_idle_persisted_rejected, "invalid persisted inference timeout rejected");
    return failed == 0 ? 0 : 1;
}
