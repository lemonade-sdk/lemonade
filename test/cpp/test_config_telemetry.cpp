#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

#include <lemon/config_file.h>
#include <lemon/runtime_config.h>
#include <lemon/server.h>
#include <lemon/utils/aixlog.hpp>
#include <lemon/utils/path_utils.h>
#include <nlohmann/json.hpp>

#include "test_config_helpers.h"

namespace fs = std::filesystem;
using json = nlohmann::json;
using lemon::ConfigFile;
using lemon::RuntimeConfig;
using lemon::Server;
using test_helpers::check;
using test_helpers::parse_cli_args;

namespace {

class ScopedTempDir {
public:
    ScopedTempDir() {
        path_ = fs::temp_directory_path() /
                ("lemon_test_otlp_hdr_" + std::to_string(std::rand()) + "_" +
                 std::to_string(std::chrono::system_clock::now().time_since_epoch().count()));
        fs::create_directories(path_);
    }
    ~ScopedTempDir() {
        std::error_code ec;
        fs::remove_all(path_, ec);
    }
    const fs::path& path() const { return path_; }
    std::string string() const { return lemon::utils::path_to_utf8(path_); }

private:
    fs::path path_;
};

class ScopedEnvVar {
public:
    ScopedEnvVar(const char* name, const std::string& value) : name_(name) {
        if (const char* prev = std::getenv(name)) {
            had_prev_ = true;
            prev_ = prev;
        }
        set_raw(value);
    }
    ~ScopedEnvVar() {
        if (had_prev_) {
            set_raw(prev_);
        } else {
            unset_raw();
        }
    }
    void unset() { unset_raw(); }

private:
    void set_raw(const std::string& value) {
#ifdef _WIN32
        _putenv_s(name_, value.c_str());
#else
        setenv(name_, value.c_str(), 1);
#endif
    }
    void unset_raw() {
#ifdef _WIN32
        _putenv_s(name_, "");
#else
        unsetenv(name_);
#endif
    }

    const char* name_;
    bool had_prev_ = false;
    std::string prev_;
};

struct ScopedGlobalConfig {
    explicit ScopedGlobalConfig(RuntimeConfig* cfg) { RuntimeConfig::set_global(cfg); }
    ~ScopedGlobalConfig() { RuntimeConfig::set_global(nullptr); }
};

httplib::Response post_internal_set(Server& server, const json& body) {
    httplib::Request req;
    req.method = "POST";
    req.path = "/internal/set";
    req.body = body.dump();
    httplib::Response res;
    server.handle_request(req, res);
    return res;
}

} // namespace

int main() {
    std::puts("=== RUNNING RUNTIME CONFIG & TELEMETRY TESTS ===");

    json base_cfg = {
        {"config_version", 2},
        {"port", 13305},
        {"host", "localhost"},
        {"telemetry", {
            {"enabled", false},
            {"hide_inputs", false},
            {"hide_outputs", false},
            {"hide_thinking", false},
            {"max_queue_capacity", 1000},
            {"otlp", {
                {"endpoint", "http://localhost:4318/v1/traces"},
                {"protocol", "http/protobuf"},
                {"semantics", {"openinference", "otel_genai"}},
                {"headers", json::object()},
                {"max_retries", 0},
                {"retry_backoff_base_s", 5.0},
                {"send_batch_size", 100},
                {"batch_timeout_s", 1.0}
            }}
        }}
    };

    RuntimeConfig config(base_cfg);

    // 1. Test recursive merge: toggling telemetry should preserve existing otlp.* settings
    json toggle_off = {
        {"telemetry", {
            {"enabled", false}
        }}
    };
    config.set(toggle_off);
    json snapshot = config.snapshot();
    check(snapshot["telemetry"]["enabled"] == false, "telemetry toggled off");
    check(snapshot["telemetry"]["otlp"]["endpoint"] == "http://localhost:4318/v1/traces", "otlp.endpoint preserved on toggle off");
    check(snapshot["telemetry"]["otlp"]["semantics"] == json::array({"openinference", "otel_genai"}), "otlp.semantics preserved on toggle off");

    json toggle_on = {
        {"telemetry", {
            {"enabled", true}
        }}
    };
    config.set(toggle_on);
    snapshot = config.snapshot();
    check(snapshot["telemetry"]["enabled"] == true, "telemetry toggled on");
    check(snapshot["telemetry"]["otlp"]["endpoint"] == "http://localhost:4318/v1/traces", "otlp.endpoint preserved on toggle on");
    check(snapshot["telemetry"]["otlp"]["semantics"] == json::array({"openinference", "otel_genai"}), "otlp.semantics preserved on toggle on");

    // 2. Test validation: rejecting unknown telemetry / OTLP subkeys
    bool threw_unknown_telemetry = false;
    try {
        json invalid_telemetry = {
            {"telemetry", {
                {"unknown_field", true}
            }}
        };
        config.set(invalid_telemetry);
    } catch (const std::invalid_argument& e) {
        threw_unknown_telemetry = true;
        std::printf("Expected exception caught: %s\n", e.what());
    }
    check(threw_unknown_telemetry, "rejects unknown telemetry subkey");

    bool threw_unknown_otlp = false;
    try {
        json invalid_otlp = {
            {"telemetry", {
                {"otlp", {
                    {"unknown_otlp_field", "val"}
                }}
            }}
        };
        config.set(invalid_otlp);
    } catch (const std::invalid_argument& e) {
        threw_unknown_otlp = true;
        std::printf("Expected exception caught: %s\n", e.what());
    }
    check(threw_unknown_otlp, "rejects unknown telemetry.otlp subkey");

    config.set({{"telemetry", {{"usage_log", {{"enabled", true}, {"content", "full"}, {"max_size_mb", 50}}}}}});
    check(config.telemetry_usage_log_enabled() && config.telemetry_usage_log_content() == "full" &&
              config.telemetry_usage_log_max_size_mb() == 50,
          "accepts telemetry.usage_log settings");

    config.set({{"telemetry", {{"usage_log", {{"content", "none"}}}}}});
    check(config.telemetry_usage_log_enabled() && config.telemetry_usage_log_max_size_mb() == 50,
          "telemetry.usage_log sibling keys preserved on partial set");

    config.set({{"telemetry", {{"usage_log", {{"max_size_mb", -1}, {"max_days", -1}}}}}});
    check(config.telemetry_usage_log_max_size_mb() == -1 && config.telemetry_usage_log_max_days() == -1,
          "accepts -1 (unlimited) for telemetry.usage_log limits");

    for (const json& bad : {json{{"content", "prompts"}}, json{{"max_size_mb", 0}}, json{{"max_days", 0}},
                            json{{"max_size_mb", -2}}, json{{"max_days", -5}},
                            json{{"enabled", "yes"}}, json{{"path", 1}}, json{{"bogus", 1}}}) {
        bool threw = false;
        try {
            config.set({{"telemetry", {{"usage_log", bad}}}});
        } catch (const std::invalid_argument&) {
            threw = true;
        }
        check(threw, ("rejects invalid telemetry.usage_log " + bad.dump()).c_str());
    }

    bool threw_old_key = false;
    try {
        config.set({{"telemetry", {{"file", {{"enabled", true}}}}}});
    } catch (const std::invalid_argument&) {
        threw_old_key = true;
    }
    check(threw_old_key, "rejects the old telemetry.file key");

    // 3. Test CLI dotted key config path parsing logic
    std::vector<std::string> cli_args = {
        "telemetry.otlp.endpoint=http://127.0.0.1:5555/v1/traces",
        "telemetry.otlp.protocol=http/json",
        "telemetry.otlp.semantics=[\"openinference\"]",
        "telemetry.otlp.headers={\"Authorization\":\"Bearer test-key\"}",
        "port=9090"
    };
    json cli_updates = parse_cli_args(cli_args);
    check(cli_updates["port"] == 9090, "CLI parses top-level key");
    check(cli_updates["telemetry"]["otlp"]["endpoint"] == "http://127.0.0.1:5555/v1/traces", "CLI parses 3-level dotted path endpoint");
    check(cli_updates["telemetry"]["otlp"]["protocol"] == "http/json", "CLI parses 3-level dotted path protocol");
    check(cli_updates["telemetry"]["otlp"]["semantics"].is_array(), "CLI parses JSON array for semantics");
    check(cli_updates["telemetry"]["otlp"]["semantics"][0] == "openinference", "CLI parsed array value matches");
    check(cli_updates["telemetry"]["otlp"]["headers"].is_object(), "CLI parses JSON object for headers");
    check(cli_updates["telemetry"]["otlp"]["headers"]["Authorization"] == "Bearer test-key", "CLI parsed object field matches");

    // 4. Test telemetry.session.headers.(id|client) config, validation and snapshot
    json session_cfg = {
        {"telemetry", {
            {"session", {
                {"headers", {
                    {"id", json::array({"x-custom-session", "x-alt-session"})},
                    {"client", json::array({"x-custom-client"})}
                }}
            }}
        }}
    };
    config.set(session_cfg);
    snapshot = config.snapshot();
    check(snapshot["telemetry"]["session"]["headers"]["id"].is_array(), "telemetry.session.headers.id is array in snapshot");
    check(snapshot["telemetry"]["session"]["headers"]["id"].size() == 2, "telemetry.session.headers.id has 2 entries");
    check(config.telemetry_session_headers_id().size() == 2, "telemetry_session_headers_id returns 2 headers");
    check(config.telemetry_session_headers_id()[0] == "x-custom-session", "telemetry_session_headers_id first header matches");
    check(config.telemetry_session_headers_client().size() == 1, "telemetry_session_headers_client returns 1 header");
    check(config.telemetry_session_headers_client()[0] == "x-custom-client", "telemetry_session_headers_client header matches");

    // Test rejection of non-string elements in array
    bool threw_invalid_element = false;
    try {
        json invalid_sess = {
            {"telemetry", {
                {"session", {
                    {"headers", {
                        {"id", json::array({123})}
                    }}
                }}
            }}
        };
        config.set(invalid_sess);
    } catch (const std::invalid_argument& e) {
        threw_invalid_element = true;
        std::printf("Expected exception caught: %s\n", e.what());
    }
    check(threw_invalid_element, "rejects non-string elements in telemetry.session.headers.id");

    // Test single string format for id and client
    json single_str_sess = {
        {"telemetry", {
            {"session", {
                {"headers", {
                    {"id", "x-single-session"},
                    {"client", "x-single-client"}
                }}
            }}
        }}
    };
    config.set(single_str_sess);
    check(config.telemetry_session_headers_id().size() == 1, "telemetry_session_headers_id accepts single string header");
    check(config.telemetry_session_headers_id()[0] == "x-single-session", "single header matches");
    check(config.telemetry_session_headers_client().size() == 1, "telemetry_session_headers_client accepts single string client header");
    check(config.telemetry_session_headers_client()[0] == "x-single-client", "single client header matches");

    // Test CLI parsing with dotted syntax
    std::vector<std::string> session_cli_args = {
        "telemetry.session.headers.id=[\"x-cli-session\"]",
        "telemetry.session.headers.client=x-cli-client"
    };
    json session_cli_updates = parse_cli_args(session_cli_args);
    config.set(session_cli_updates);
    check(config.telemetry_session_headers_id().size() == 1, "CLI sets telemetry.session.headers.id");
    check(config.telemetry_session_headers_id()[0] == "x-cli-session", "CLI session header matches");
    check(config.telemetry_session_headers_client().size() == 1, "CLI sets telemetry.session.headers.client");
    check(config.telemetry_session_headers_client()[0] == "x-cli-client", "CLI client header matches");
    // 5. Test telemetry.otlp.headers validation and replacement
    auto check_header_throws = [&config](const json& headers_obj, const std::string& desc) {
        bool threw = false;
        try {
            json payload = {
                {"telemetry", {
                    {"otlp", {
                        {"headers", headers_obj}
                    }}
                }}
            };
            config.set(payload);
        } catch (const std::invalid_argument& e) {
            threw = true;
            std::printf("Expected exception caught (%s): %s\n", desc.c_str(), e.what());
        }
        check(threw, desc.c_str());
    };

    check_header_throws(json::array(), "rejects non-object headers");
    check_header_throws({{"X-Test", 123}}, "rejects non-string header value");
    check_header_throws({{"", "val"}}, "rejects empty header key");
    check_header_throws({{"   ", "val"}}, "rejects whitespace-only header key");
    check_header_throws({{"X-Bad\nKey", "val"}}, "rejects header key with LF");
    check_header_throws({{"X-Bad\rKey", "val"}}, "rejects header key with CR");
    check_header_throws({{"\nLeadingLF", "val"}}, "rejects header key with leading LF");
    check_header_throws({{"TrailingCRLF\r\n", "val"}}, "rejects header key with trailing CRLF");
    check_header_throws({{"Key", "val\r\n"}}, "rejects header value with trailing CRLF");
    check_header_throws({{"Key", "val\nval"}}, "rejects header value with embedded LF");
    check_header_throws({{"X-BadKey", std::string("val\0bad", 7)}}, "rejects header value with NUL");
    check_header_throws({{std::string("bad\0key", 7), "val"}}, "rejects header key with NUL");
    check_header_throws({{"X-BadKey", "val\vbad"}}, "rejects header value with VT");
    check_header_throws({{"X-BadKey", std::string("val\x7f" "bad", 7)}}, "rejects header value with DEL");
    check_header_throws({{"Content-Type", "application/json"}}, "rejects overriding Content-Type");
    check_header_throws({{"content-type", "application/json"}}, "rejects overriding content-type lowercase");
    check_header_throws({{"Content-Length", "100"}}, "rejects overriding Content-Length");
    check_header_throws({{"content-length", "100"}}, "rejects overriding content-length lowercase");
    check_header_throws({{"Content-Type: foo", "application/json"}}, "rejects key with colon");
    check_header_throws({{"X Header", "val"}}, "rejects key with space");
    check_header_throws({{"X[Header]", "val"}}, "rejects key with delimiter");
    check_header_throws({{"X-Dup", "1"}, {"X-Dup ", "2"}}, "rejects duplicate key after trimming");
    check_header_throws({{"X-Case", "1"}, {"x-case", "2"}}, "rejects case-insensitive duplicate header key");

    // Test valid headers update and replacement
    json valid_headers = {
        {"telemetry", {
            {"otlp", {
                {"headers", {
                    {"X-Custom-Header", "CustomVal"},
                    {"Authorization", "Bearer token123"}
                }}
            }}
        }}
    };
    config.set(valid_headers);
    check(config.telemetry_otlp_headers().size() == 2, "telemetry_otlp_headers returns 2 headers");
    check(config.telemetry_otlp_headers()["X-Custom-Header"] == "CustomVal", "custom header matches");
    check(config.telemetry_otlp_headers()["Authorization"] == "Bearer token123", "auth header matches");

    // Test replacing headers with new headers replaces rather than accumulates
    json replaced_headers = {
        {"telemetry", {
            {"otlp", {
                {"headers", {
                    {"X-Another", "NewVal"}
                }}
            }}
        }}
    };
    config.set(replaced_headers);
    check(config.telemetry_otlp_headers().size() == 1, "replacing headers reduces count to 1");
    check(config.telemetry_otlp_headers().count("X-Custom-Header") == 0, "previous custom header is gone");
    check(config.telemetry_otlp_headers()["X-Another"] == "NewVal", "new header matches");

    // Test clearing headers with empty object
    json empty_headers = {
        {"telemetry", {
            {"otlp", {
                {"headers", json::object()}
            }}
        }}
    };
    config.set(empty_headers);
    check(config.telemetry_otlp_headers().empty(), "clearing headers with empty object results in empty map");

    // Test whitespace normalization in config.set
    json spaced_headers = {
        {"telemetry", {
            {"otlp", {
                {"headers", {
                    {"  X-Spaced-Key  ", "  Spaced-Val  "}
                }}
            }}
        }}
    };
    config.set(spaced_headers);
    check(config.telemetry_otlp_headers().size() == 1, "whitespace headers accepted and trimmed");
    check(config.telemetry_otlp_headers().count("X-Spaced-Key") == 1, "trimmed key exists");
    check(config.telemetry_otlp_headers()["X-Spaced-Key"] == "Spaced-Val", "trimmed val matches");
    check(config.snapshot()["telemetry"]["otlp"]["headers"].contains("X-Spaced-Key"), "config snapshot stores trimmed key");

    // Test startup sanitization: bad headers from existing config.json are filtered out on construction
    // without echoing unvalidated header keys into warning logs
    json bad_startup_config = {
        {"telemetry", {
            {"otlp", {
                {"headers", {
                    {"Content-Type", "application/json"},
                    {"Content-Length", "100"},
                    {"X-Bad\nKey", "val"},
                    {"Authorization: Bearer secret-startup-key", ""},
                    {"Authorization: Bearer secret-nonstring", 123},
                    {"", "empty_key"},
                    {"   ", "whitespace_key"},
                    {"  X-Startup-Valid  ", "  Startup-Val  "},
                    {"X-Startup-Case", "First"},
                    {"x-startup-case", "Second"}
                }}
            }}
        }}
    };
    std::vector<std::string> startup_warnings;
    AixLog::Log::init({std::make_shared<AixLog::SinkCallback>(
        AixLog::Severity::warning,
        [&startup_warnings](const AixLog::Metadata&, const std::string& message) {
            startup_warnings.push_back(message);
        })});
    RuntimeConfig startup_cfg(bad_startup_config);
    AixLog::Log::init();
    std::string all_startup_warnings;
    for (const auto& w : startup_warnings) {
        all_startup_warnings += w;
        all_startup_warnings += "\n";
    }
    check(startup_cfg.telemetry_otlp_headers().size() == 2, "startup sanitization filters invalid and deduplicates case-insensitively");
    check(startup_cfg.telemetry_otlp_headers().count("Content-Type") == 0, "startup filters Content-Type");
    check(startup_cfg.telemetry_otlp_headers().count("Content-Length") == 0, "startup filters Content-Length");
    check(startup_cfg.telemetry_otlp_headers().count("X-Bad\nKey") == 0, "startup filters key with newline");
    check(startup_cfg.telemetry_otlp_headers().count("X-Startup-Valid") == 1, "startup normalizes valid key");
    check(startup_cfg.telemetry_otlp_headers()["X-Startup-Valid"] == "Startup-Val", "startup normalizes valid val");
    check(startup_cfg.telemetry_otlp_headers().count("X-Startup-Case") == 0, "startup drops earlier case-variant key");
    check(startup_cfg.telemetry_otlp_headers().count("x-startup-case") == 1, "startup keeps last case-variant key");
    check(startup_cfg.telemetry_otlp_headers()["x-startup-case"] == "Second", "startup keeps last case-variant value");
    check(all_startup_warnings.find("secret-startup-key") == std::string::npos,
          "startup warnings do not leak invalid key text");
    check(all_startup_warnings.find("secret-nonstring") == std::string::npos,
          "startup warnings do not leak non-string value key text");
    check(all_startup_warnings.find("config entry ") != std::string::npos &&
              all_startup_warnings.find("empty key") != std::string::npos &&
              all_startup_warnings.find("non-string value") != std::string::npos &&
              all_startup_warnings.find("Content-Type") != std::string::npos &&
              all_startup_warnings.find("Content-Length") != std::string::npos,
          "startup warnings log entry indices, reasons, and disallowed header names");

    // Test real persist/load cycle via POST /internal/set and ConfigFile::load
    {
        ScopedTempDir temp_dir;
        ScopedTempDir defaults_dir;
        fs::path defaults_file = defaults_dir.path() / "defaults.json";
        {
            std::ofstream out(defaults_file);
            json distro_defaults = {
                {"telemetry", {
                    {"otlp", {
                        {"headers", {
                            {"X-Distro-Header", "DistroVal"},
                            {"X-Second-Distro", "SecondVal"}
                        }}
                    }}
                }}
            };
            out << distro_defaults.dump(2) << "\n";
        }

        ScopedEnvVar env_defaults("LEMONADE_DEFAULTS_PATH", lemon::utils::path_to_utf8(defaults_file));
        json initial_cfg = ConfigFile::load(temp_dir.string(), temp_dir.string());
        initial_cfg["auto_check_model_updates"] = false;
        initial_cfg["broadcast"] = false;
        initial_cfg["websocket_port"] = 9002;
        auto runtime_cfg = std::make_shared<RuntimeConfig>(initial_cfg);
        ScopedGlobalConfig global_guard(runtime_cfg.get());
        Server server(runtime_cfg, temp_dir.string(), temp_dir.string());

        // (a) Replacing distro defaults with a custom header persists and replaces on reload
        auto res_replace = post_internal_set(server, {
            {"telemetry", {{"otlp", {{"headers", {{"X-User-Header", "UserVal"}}}}}}}
        });
        check(res_replace.status == 200 || res_replace.status == -1, "/internal/set replace returns 200");
        json disk_replace = ConfigFile::load_raw(temp_dir.string());
        check(disk_replace["telemetry"]["otlp"]["headers"] == json{{"X-User-Header", "UserVal"}},
              "disk stores replacement header");
        json reloaded_replace = ConfigFile::load(temp_dir.string(), temp_dir.string());
        check(reloaded_replace["telemetry"]["otlp"]["headers"] == json{{"X-User-Header", "UserVal"}},
              "ConfigFile::load replaces distro defaults with user header");

        // (b) Setting a partial subset of distro defaults does not resurrect omitted defaults
        auto res_partial = post_internal_set(server, {
            {"telemetry", {{"otlp", {{"headers", {{"X-Distro-Header", "DistroVal"}}}}}}}
        });
        check(res_partial.status == 200 || res_partial.status == -1, "/internal/set partial subset returns 200");
        json disk_partial = ConfigFile::load_raw(temp_dir.string());
        check(disk_partial["telemetry"]["otlp"]["headers"] == json{{"X-Distro-Header", "DistroVal"}},
              "disk retains partial distro subset across prune");
        json reloaded_partial = ConfigFile::load(temp_dir.string(), temp_dir.string());
        check(reloaded_partial["telemetry"]["otlp"]["headers"] == json{{"X-Distro-Header", "DistroVal"}},
              "ConfigFile::load does not resurrect omitted distro header");

        // (c) Clearing with {} keeps an explicit empty object on disk and clears distro defaults
        auto res_clear = post_internal_set(server, {
            {"telemetry", {{"otlp", {{"headers", json::object()}}}}}
        });
        check(res_clear.status == 200 || res_clear.status == -1, "/internal/set clear returns 200");
        json disk_clear = ConfigFile::load_raw(temp_dir.string());
        check(disk_clear["telemetry"]["otlp"]["headers"] == json::object(),
              "disk retains explicit empty headers override against non-empty defaults");
        json reloaded_clear = ConfigFile::load(temp_dir.string(), temp_dir.string());
        check(reloaded_clear["telemetry"]["otlp"]["headers"].empty(),
              "ConfigFile::load keeps headers cleared against distro defaults");

        // (d) Updating an unrelated key preserves the explicit {} override
        auto res_unrelated = post_internal_set(server, {{"log_level", "debug"}});
        check(res_unrelated.status == 200 || res_unrelated.status == -1, "/internal/set unrelated key returns 200");
        json disk_unrelated = ConfigFile::load_raw(temp_dir.string());
        check(disk_unrelated["telemetry"]["otlp"]["headers"] == json::object(),
              "disk keeps explicit empty headers after unrelated update");
        json reloaded_unrelated = ConfigFile::load(temp_dir.string(), temp_dir.string());
        check(reloaded_unrelated["telemetry"]["otlp"]["headers"].empty(),
              "ConfigFile::load keeps headers cleared after unrelated update");

        // (e) With empty default headers, clearing prunes telemetry.otlp.headers sparsely
        env_defaults.unset();
        auto res_set_temp = post_internal_set(server, {
            {"telemetry", {{"otlp", {{"headers", {{"X-Temp", "1"}}}}}}}
        });
        check(res_set_temp.status == 200 || res_set_temp.status == -1, "/internal/set temp header returns 200");
        auto res_clear_sparse = post_internal_set(server, {
            {"telemetry", {{"otlp", {{"headers", json::object()}}}}}
        });
        check(res_clear_sparse.status == 200 || res_clear_sparse.status == -1, "/internal/set sparse clear returns 200");
        json disk_sparse = ConfigFile::load_raw(temp_dir.string());
        bool has_disk_headers = disk_sparse.contains("telemetry") &&
                                disk_sparse["telemetry"].is_object() &&
                                disk_sparse["telemetry"].contains("otlp") &&
                                disk_sparse["telemetry"]["otlp"].is_object() &&
                                disk_sparse["telemetry"]["otlp"].contains("headers");
        check(!has_disk_headers, "disk sparsely prunes headers when matching empty default");
        json reloaded_sparse = ConfigFile::load(temp_dir.string(), temp_dir.string());
        check(reloaded_sparse["telemetry"]["otlp"]["headers"].empty(),
              "ConfigFile::load returns empty headers after sparse prune");

        // (f) Updating headers on an unmigrated config.json must not stamp config_version
        {
            ScopedTempDir unmigrated_dir;
            ConfigFile::save(unmigrated_dir.string(), json{{"ctx_size", 4096}});
            Server unmigrated_server(runtime_cfg, unmigrated_dir.string(), unmigrated_dir.string());
            auto res_unmigrated = post_internal_set(unmigrated_server, {
                {"telemetry", {{"otlp", {{"headers", {{"X-Unmigrated", "Val"}}}}}}}
            });
            check(res_unmigrated.status == 200 || res_unmigrated.status == -1,
                  "/internal/set on unmigrated file returns 200");
            json disk_unmigrated = ConfigFile::load_raw(unmigrated_dir.string());
            check(!disk_unmigrated.contains("config_version"),
                  "disk does not stamp config_version on unmigrated file");
            check(disk_unmigrated["telemetry"]["otlp"]["headers"] == json{{"X-Unmigrated", "Val"}},
                  "disk stores headers on unmigrated file");
            json migrated_on_load = ConfigFile::load(unmigrated_dir.string(), unmigrated_dir.string());
            check(migrated_on_load["ctx_size"] == -1,
                  "ConfigFile::load still migrates ctx_size 4096 -> -1");
            check(migrated_on_load["telemetry"]["otlp"]["headers"] == json{{"X-Unmigrated", "Val"}},
                  "ConfigFile::load preserves headers after migration");
        }

        // (g) Clearing headers to {} against non-empty defaults preserves an existing config_version
        {
            ScopedEnvVar env_defaults_v2("LEMONADE_DEFAULTS_PATH", lemon::utils::path_to_utf8(defaults_file));
            ScopedTempDir v2_dir;
            ConfigFile::save(v2_dir.string(), json{
                {"config_version", 2},
                {"telemetry", {{"otlp", {{"headers", {{"X-Old", "1"}}}}}}}
            });
            Server v2_server(runtime_cfg, v2_dir.string(), v2_dir.string());
            auto res_v2_clear = post_internal_set(v2_server, {
                {"telemetry", {{"otlp", {{"headers", json::object()}}}}}
            });
            check(res_v2_clear.status == 200 || res_v2_clear.status == -1,
                  "/internal/set clear on v2 file returns 200");
            json disk_v2 = ConfigFile::load_raw(v2_dir.string());
            check(disk_v2.contains("config_version") && disk_v2["config_version"] == 2,
                  "disk preserves existing config_version when headers override is restored");
            check(disk_v2["telemetry"]["otlp"]["headers"] == json::object(),
                  "disk keeps explicit empty headers on v2 file");
        }
    }

    return test_helpers::report_results("C++ config/telemetry");
}
