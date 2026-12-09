// Unit tests for the CloudServer statics that address an outbound provider
// request: discovery_policy(), upstream_headers(), and upstream_url().
//
// The invariant worth guarding: the AllowInsecureHttp opt-in must apply only to
// plaintext http:// providers. An https:// provider stays HTTPS-only even when
// allow_insecure_http is stale, since the request carries the API key.
//
// Checks use an explicit pass/fail counter (not assert()) so the test stays
// effective under the Release build the CI `default` preset uses, where
// -DNDEBUG would compile assert() to a no-op.

#include <cstdio>
#include <map>
#include <string>
#include <thread>

#include <httplib.h>

#include <lemon/backends/cloud/cloud_server.h>
#include <lemon/model_types.h>
#include <lemon/utils/http_client.h>

using lemon::CloudProviderRegistry;
using lemon::backends::CloudServer;
using lemon::has_label;
using lemon::utils::HttpSecurityPolicy;

struct TestResult {
    int passed = 0;
    int failed = 0;

    // Not map::at: a dropped header should fail a check, not terminate the run
    // on an uncaught std::out_of_range.
    static std::string header(const std::map<std::string, std::string>& headers,
                              const std::string& name) {
        auto it = headers.find(name);
        return it == headers.end() ? std::string("<absent>") : it->second;
    }

    void check(bool cond, const std::string& name) {
        if (cond) {
            printf("[PASS] %s\n", name.c_str());
            ++passed;
        } else {
            printf("[FAIL] %s\n", name.c_str());
            ++failed;
        }
    }
};

int main() {
    TestResult r;
    printf("=== CloudServer discovery policy Unit Tests ===\n\n");

    r.check(CloudServer::discovery_policy("https://api.example.com/v1", false) ==
                HttpSecurityPolicy::ExternalHttpsOnly,
            "https + allow_insecure_http=false -> ExternalHttpsOnly");

    r.check(CloudServer::discovery_policy("https://api.example.com/v1", true) ==
                HttpSecurityPolicy::ExternalHttpsOnly,
            "https + allow_insecure_http=true -> ExternalHttpsOnly (flag ignored)");

    r.check(CloudServer::discovery_policy("http://127.0.0.1:1234/v1", true) ==
                HttpSecurityPolicy::AllowInsecureHttp,
            "http + allow_insecure_http=true -> AllowInsecureHttp");

    r.check(CloudServer::discovery_policy("http://127.0.0.1:1234/v1", false) ==
                HttpSecurityPolicy::ExternalHttpsOnly,
            "http + allow_insecure_http=false -> ExternalHttpsOnly");

    {
        const auto headers = CloudServer::upstream_headers(
            {"Authorization", "Bearer "}, "sk-test", "openai");
        r.check(TestResult::header(headers, "Authorization") == "Bearer sk-test",
                "openai -> auth header is name + prefix + key");
        r.check(headers.count("anthropic-version") == 0,
                "openai -> no anthropic-version header");
    }

    {
        const auto headers = CloudServer::upstream_headers(
            {"x-api-key", ""}, "sk-test", "anthropic");
        r.check(TestResult::header(headers, "x-api-key") == "sk-test",
                "anthropic -> empty prefix sends the bare key");
        r.check(TestResult::header(headers, "anthropic-version") == CloudServer::kAnthropicVersion,
                "anthropic -> anthropic-version is sent");
        r.check(headers.size() == 2,
                "anthropic -> no headers beyond auth and version");
    }

    {
        // The wire format and the auth header are independent settings: a
        // gateway can front the Anthropic format behind bearer auth.
        const auto headers = CloudServer::upstream_headers(
            {"Authorization", "Bearer "}, "sk-test", "anthropic");
        r.check(TestResult::header(headers, "Authorization") == "Bearer sk-test" &&
                    TestResult::header(headers, "anthropic-version") == CloudServer::kAnthropicVersion,
                "anthropic + bearer auth -> both headers sent");
    }

    {
        // Call sites used to hardcode Authorization/Bearer. A provider that
        // sets neither field must still go out byte-identical to that, or the
        // feature silently breaks every existing provider.
        const auto headers = CloudServer::upstream_headers(
            CloudProviderRegistry::AuthHeader{}, "sk-test", "openai");
        r.check(headers.size() == 1 && TestResult::header(headers, "Authorization") == "Bearer sk-test",
                "default AuthHeader + openai -> exactly Authorization: Bearer <key>");
    }

    {
        // A gateway may serve the OpenAI shape at a base with no version
        // segment, so the local "/v1" cannot be assumed to match the
        // provider's layout.
        r.check(CloudServer::upstream_url("https://gw.example.com/OpenAI",
                                          "/v1/chat/completions") ==
                    "https://gw.example.com/OpenAI/chat/completions",
                "base without /v1 -> local /v1 prefix is not duplicated");

        r.check(CloudServer::upstream_url("https://api.example.com/v1",
                                          "/v1/chat/completions") ==
                    "https://api.example.com/v1/chat/completions",
                "base with /v1 -> provider's own version segment is preserved");

        r.check(CloudServer::upstream_url("https://api.example.com/v1/",
                                          "/v1/completions") ==
                    "https://api.example.com/v1/completions",
                "trailing slash on base -> no doubled separator");

        r.check(CloudServer::upstream_url("https://gw.example.com/OpenAI",
                                          "/models") ==
                    "https://gw.example.com/OpenAI/models",
                "discovery path without /v1 -> joined unchanged");

        r.check(CloudServer::upstream_url("https://api.example.com", "/v1x/foo") ==
                    "https://api.example.com/v1x/foo",
                "/v1 is matched as a whole segment, not a byte prefix");
    }

    {
        // OpenRouter format: top-level context_length and top_provider completion tokens.
        nlohmann::json openrouter_entry = {
            {"id", "deepseek/deepseek-v4-flash-0731"},
            {"context_length", 1310720},
            {"top_provider", {
                {"context_length", 1048576},
                {"max_completion_tokens", 943718}
            }}
        };
        const auto limits = CloudServer::parse_cloud_limits(openrouter_entry);
        r.check(limits.first == 1310720, "OpenRouter: reads top-level context_length");
        r.check(limits.second == 943718, "OpenRouter: reads top_provider.max_completion_tokens");
    }

    {
        // Fallback to top_provider when top-level context_length is missing.
        nlohmann::json top_provider_fallback = {
            {"id", "provider/model"},
            {"top_provider", {
                {"context_length", 32768},
                {"max_output_tokens", 4096}
            }}
        };
        const auto limits = CloudServer::parse_cloud_limits(top_provider_fallback);
        r.check(limits.first == 32768, "top_provider fallback: reads context_length");
        r.check(limits.second == 4096, "top_provider fallback: reads max_output_tokens");
    }

    {
        // OpenRouter per_request_limits: completion_tokens caps top_provider.max_completion_tokens.
        nlohmann::json openrouter_capped = {
            {"id", "provider/model"},
            {"context_length", 1310720},
            {"top_provider", {
                {"context_length", 1048576},
                {"max_completion_tokens", 943718}
            }},
            {"per_request_limits", {
                {"completion_tokens", 16384}
            }}
        };
        const auto limits = CloudServer::parse_cloud_limits(openrouter_capped);
        r.check(limits.first == 1310720, "OpenRouter: preserves context_length");
        r.check(limits.second == 16384, "per_request_limits.completion_tokens caps top_provider output");
    }

    {
        // Float overflow beyond int64_t max is rejected.
        nlohmann::json overflow_float = {
            {"id", "overflow/model"},
            {"context_length", 1e30}
        };
        const auto limits = CloudServer::parse_cloud_limits(overflow_float);
        r.check(limits.first == 0, "float above int64_t range rejected -> 0");
    }

    {
        // String numeric values and per_request_limits fallback.
        nlohmann::json string_limits = {
            {"id", "custom/model"},
            {"max_context_length", "65536"},
            {"per_request_limits", {
                {"max_completion_tokens", "8192"}
            }}
        };
        const auto limits = CloudServer::parse_cloud_limits(string_limits);
        r.check(limits.first == 65536, "string conversion: reads max_context_length");
        r.check(limits.second == 8192, "string conversion: reads per_request_limits.max_completion_tokens");
    }

    {
        // Stricter string numeric conversion: trailing junk or negative values are rejected.
        nlohmann::json malformed_limits = {
            {"id", "malformed/model"},
            {"context_length", "128k"},
            {"max_completion_tokens", "-50"}
        };
        const auto limits = CloudServer::parse_cloud_limits(malformed_limits);
        r.check(limits.first == 0, "malformed string with trailing chars rejected -> 0");
        r.check(limits.second == 0, "negative value rejected -> 0");
    }

    {
        // vLLM-style max_model_len (oMLX) is read as the context window.
        nlohmann::json omlx_entry = {
            {"id", "omlx/model"},
            {"owned_by", "omlx"},
            {"max_model_len", 1048576}
        };
        const auto limits = CloudServer::parse_cloud_limits(omlx_entry);
        r.check(limits.first == 1048576, "oMLX: reads max_model_len");
    }

    {
        // max_model_len is a fallback: top-level context_length still wins.
        nlohmann::json both = {
            {"id", "omlx/model"},
            {"context_length", 131072},
            {"max_model_len", 1048576}
        };
        const auto limits = CloudServer::parse_cloud_limits(both);
        r.check(limits.first == 131072, "max_model_len is a fallback, not a primary key");
    }

    {
        // max_model_len must not beat top_provider context_length.
        nlohmann::json cross_scope = {
            {"id", "omlx/model"},
            {"max_model_len", 100000},
            {"top_provider", {
                {"context_length", 262144}
            }}
        };
        const auto limits = CloudServer::parse_cloud_limits(cross_scope);
        r.check(limits.first == 262144, "top_provider context_length beats top-level max_model_len");
    }

    {
        // LiteLLM-style max_input_tokens is read as the context window.
        nlohmann::json litellm_entry = {
            {"id", "provider/model"},
            {"max_input_tokens", 1015808},
            {"max_output_tokens", 32768}
        };
        const auto limits = CloudServer::parse_cloud_limits(litellm_entry);
        r.check(limits.first == 1015808, "LiteLLM: reads max_input_tokens as context");
        r.check(limits.second == 32768, "LiteLLM: reads max_output_tokens");
    }

    {
        // max_input_tokens is lower priority than explicit context keys.
        nlohmann::json explicit_ctx = {
            {"id", "provider/model"},
            {"context_window", 262144},
            {"max_input_tokens", 229376}
        };
        const auto limits = CloudServer::parse_cloud_limits(explicit_ctx);
        r.check(limits.first == 262144, "explicit context_window beats max_input_tokens");
    }

    {
        // max_input_tokens is the last fallback: max_model_len wins over it.
        nlohmann::json model_len_wins = {
            {"id", "omlx/model"},
            {"max_model_len", 1048576},
            {"max_input_tokens", 1015808}
        };
        const auto limits = CloudServer::parse_cloud_limits(model_len_wins);
        r.check(limits.first == 1048576, "max_model_len beats max_input_tokens");
    }

    {
        // max_input_tokens is the last fallback: nested top_provider context_length wins.
        nlohmann::json nested_wins = {
            {"id", "provider/model"},
            {"max_input_tokens", 1015808},
            {"top_provider", {
                {"context_length", 262144}
            }}
        };
        const auto limits = CloudServer::parse_cloud_limits(nested_wins);
        r.check(limits.first == 262144, "nested top_provider context_length beats max_input_tokens");
    }

    {
        // Empty / missing limits default to 0
        nlohmann::json bare = {{"id", "bare/model"}};
        const auto limits = CloudServer::parse_cloud_limits(bare);
        r.check(limits.first == 0 && limits.second == 0, "missing limits -> 0, 0");
    }

    {
        // OpenRouter-style reasoning.supported_efforts.
        nlohmann::json entry = {
            {"id", "provider/model"},
            {"reasoning", {{"supported_efforts", nlohmann::json::array({"low", "medium", "high"})}}}
        };
        const auto efforts = CloudServer::parse_cloud_reasoning_efforts(entry);
        r.check(efforts.size() == 3 && efforts[0] == "low" && efforts[1] == "medium" && efforts[2] == "high",
                "OpenRouter: reads reasoning.supported_efforts");
    }

    {
        // Flat supported_efforts, case-insensitive, deduped.
        nlohmann::json entry = {
            {"id", "provider/model"},
            {"supported_efforts", nlohmann::json::array({"Low", "HIGH", "low", "bogus"})}
        };
        const auto efforts = CloudServer::parse_cloud_reasoning_efforts(entry);
        r.check(efforts.size() == 2 && efforts[0] == "low" && efforts[1] == "high",
                "flat supported_efforts: normalises case, dedupes, drops unknown tiers");
    }

    {
        // LiteLLM-style supports_<tier>_reasoning_effort flags.
        nlohmann::json entry = {
            {"id", "provider/model"},
            {"supports_reasoning", true},
            {"supports_low_reasoning_effort", true},
            {"supports_high_reasoning_effort", true},
            {"supports_none_reasoning_effort", false}
        };
        const auto efforts = CloudServer::parse_cloud_reasoning_efforts(entry);
        r.check(efforts.size() == 2 && efforts[0] == "low" && efforts[1] == "high",
                "LiteLLM: reads supports_<tier>_reasoning_effort flags (canonical order, booleans only)");
    }

    {
        // LiteLLM-style reasoning_effort_levels array.
        nlohmann::json entry = {
            {"id", "provider/model"},
            {"reasoning_effort_levels", nlohmann::json::array({"low", "high", "max"})}
        };
        const auto efforts = CloudServer::parse_cloud_reasoning_efforts(entry);
        r.check(efforts.size() == 3 && efforts[0] == "low" && efforts[1] == "high" && efforts[2] == "max",
                "LiteLLM: reads reasoning_effort_levels array");
    }

    {
        // No reasoning metadata -> empty.
        nlohmann::json entry = {{"id", "provider/model"}};
        const auto efforts = CloudServer::parse_cloud_reasoning_efforts(entry);
        r.check(efforts.empty(), "missing reasoning metadata -> empty");
    }

    {
        // OpenRouter-style architecture modalities.
        nlohmann::json entry = {
            {"id", "provider/model"},
            {"architecture", {{"input_modalities", nlohmann::json::array({"text", "image"})},
                              {"output_modalities", nlohmann::json::array({"text"})}}}
        };
        const auto modalities = CloudServer::parse_cloud_modalities(entry);
        r.check(modalities.first.size() == 2 && modalities.first[0] == "text" && modalities.first[1] == "image" &&
                    modalities.second.size() == 1 && modalities.second[0] == "text",
                "OpenRouter: reads architecture.input/output_modalities");
    }

    {
        // LiteLLM-style modalities.input/output, with speech normalised to audio.
        nlohmann::json entry = {
            {"id", "provider/model"},
            {"modalities", {{"input", nlohmann::json::array({"text", "speech"})},
                             {"output", nlohmann::json::array({"audio"})}}}
        };
        const auto modalities = CloudServer::parse_cloud_modalities(entry);
        r.check(modalities.first.size() == 2 && modalities.first[1] == "audio" &&
                    modalities.second.size() == 1,
                "LiteLLM: reads modalities.input/output, normalises speech -> audio");
    }

    {
        // Top-level input_modalities/output_modalities.
        nlohmann::json entry = {
            {"id", "provider/model"},
            {"input_modalities", nlohmann::json::array({"text", "video"})},
            {"output_modalities", nlohmann::json::array({"text"})}
        };
        const auto modalities = CloudServer::parse_cloud_modalities(entry);
        r.check(modalities.first.size() == 2 && modalities.first[1] == "video" &&
                    modalities.second.size() == 1,
                "top-level input/output_modalities");
    }

    {
        // Missing modalities -> empty.
        nlohmann::json entry = {{"id", "provider/model"}};
        const auto modalities = CloudServer::parse_cloud_modalities(entry);
        r.check(modalities.first.empty() && modalities.second.empty(), "missing modalities -> empty");
    }

    {
        // Temperature support from supported_parameters / supported_openai_params.
        nlohmann::json with_temp = {
            {"id", "provider/model"},
            {"supported_parameters", nlohmann::json::array({"temperature", "top_p"})}
        };
        r.check(CloudServer::parse_cloud_temperature(with_temp), "supported_parameters with temperature -> true");

        nlohmann::json with_temp2 = {
            {"id", "provider/model"},
            {"supported_openai_params", nlohmann::json::array({"temperature"})}
        };
        r.check(CloudServer::parse_cloud_temperature(with_temp2), "supported_openai_params with temperature -> true");

        nlohmann::json without_temp = {
            {"id", "provider/model"},
            {"supported_parameters", nlohmann::json::array({"top_p"})}
        };
        r.check(!CloudServer::parse_cloud_temperature(without_temp), "supported_parameters without temperature -> false");

        nlohmann::json bare = {{"id", "provider/model"}};
        r.check(!CloudServer::parse_cloud_temperature(bare), "missing supported_parameters -> false");
    }

    {
        // /v1/model/info envelope: data array with model_name + model_info.
        nlohmann::json body = {
            {"data", nlohmann::json::array({
                {
                    {"model_name", "Inkling-2-Mini"},
                    {"litellm_params", {{"model", "openai/Inkling-2-Mini-Prime-oQ4e-mtp"}}},
                    {"model_info", {
                        {"supports_reasoning", true},
                        {"reasoning_effort_levels", nlohmann::json::array({"low", "high", "max"})},
                        {"context_window", 1048576},
                        {"max_output_tokens", 32768},
                        {"supports_vision", true}
                    }}
                },
                {
                    {"model_name", "Qwen3.8-Flash-Next"},
                    {"model_info", {
                        {"supports_reasoning", true},
                        {"reasoning_effort_levels", nlohmann::json::array({"low", "medium", "xhigh"})},
                        {"context_window", 262144},
                        {"max_output_tokens", 32768},
                        {"supports_vision", true}
                    }}
                }
            })}
        };
        const auto index = CloudServer::parse_model_info_index(body);
        r.check(index.size() == 2, "model/info: indexes 2 entries");
        r.check(index.count("Inkling-2-Mini") == 1, "model/info: indexes by model_name");
        r.check(index.at("Inkling-2-Mini").at("context_window").get<int>() == 1048576,
                "model/info: carries model_info fields");
        r.check(index.at("Qwen3.8-Flash-Next").at("context_window").get<int>() == 262144,
                "model/info: second entry carries its own fields");
    }

    {
        // Bare top-level array shape.
        nlohmann::json body = nlohmann::json::array({
            {{"model_name", "m1"}, {"model_info", {{"context_window", 100}}}}
        });
        const auto index = CloudServer::parse_model_info_index(body);
        r.check(index.size() == 1 && index.count("m1") == 1, "model/info: accepts bare array");
    }

    {
        // Entries missing model_name or model_info are skipped.
        nlohmann::json body = {
            {"data", nlohmann::json::array({
                {{"model_name", "ok"}, {"model_info", {{"context_window", 100}}}},
                {{"model_name", "no-info"}},
                {{"model_info", {{"context_window", 100}}}}
            })}
        };
        const auto index = CloudServer::parse_model_info_index(body);
        r.check(index.size() == 1 && index.count("ok") == 1,
                "model/info: skips entries missing model_name or model_info");
    }

    {
        // Shape mismatch -> empty map.
        nlohmann::json body = {{"object", "list"}};
        const auto index = CloudServer::parse_model_info_index(body);
        r.check(index.empty(), "model/info: shape mismatch -> empty map");
    }

    {
        // Duplicate model_name entries conflict: the name is dropped so
        // discovery falls back to listing metadata.
        nlohmann::json body = {
            {"data", nlohmann::json::array({
                {{"model_name", "dup"}, {"model_info", {{"context_window", 100}}}},
                {{"model_name", "dup"}, {"model_info", {{"context_window", 200}}}},
                {{"model_name", "unique"}, {"model_info", {{"context_window", 300}}}}
            })}
        };
        const auto index = CloudServer::parse_model_info_index(body);
        r.check(index.size() == 1 && index.count("unique") == 1,
                "model/info: duplicate model_name is dropped, unique entry kept");
        r.check(index.at("unique").at("context_window").get<int>() == 300,
                "model/info: unique entry carries its own fields");
    }

    // Integration test: successful enrichment and listing-only fallback.
    // A local httplib server stands in for the provider.
    {
        httplib::Server svr;
        const int port = svr.bind_to_any_port("127.0.0.1");
        if (port <= 0) {
            r.check(false, "integration: failed to bind loopback test server");
        } else {
            svr.Get("/v1/models", [](const httplib::Request&, httplib::Response& res) {
                res.set_content(R"json({"data": [
                    {"id": "test-model", "owned_by": "test", "supports_chat": true,
                     "max_input_tokens": 100000, "max_output_tokens": 4096}
                ]})json", "application/json");
            });
            svr.Get("/v1/model/info", [](const httplib::Request&, httplib::Response& res) {
                res.set_content(R"json({"data": [
                    {"model_name": "test-model", "model_info": {
                        "context_window": 262144,
                        "max_output_tokens": 8192,
                        "supports_vision": true,
                        "reasoning_effort_levels": ["low", "medium", "high"]
                    }}
                ]})json", "application/json");
            });
            std::thread server_thread([&svr]() { svr.listen_after_bind(); });

            const std::string base_url = "http://127.0.0.1:" + std::to_string(port) + "/v1";
            auto models = CloudServer::discover_models("test", "test-key", base_url,
                                                       /*allow_insecure_http=*/true);
            svr.stop();
            server_thread.join();

            r.check(models.size() == 1, "integration: discovers 1 model");
            if (models.size() == 1) {
                const auto& info = models[0];
                r.check(info.max_context_window == 262144,
                        "integration: enriched context_window from model/info");
                r.check(info.max_output_tokens == 4096,
                        "integration: listing max_output_tokens retained over model/info");
                r.check(has_label(info.labels, "vision"),
                        "integration: enriched vision label from model/info");
                r.check(info.reasoning_efforts.size() == 3,
                        "integration: enriched reasoning efforts from model/info");
            }
        }
    }

    // Listing-only fallback: /v1/model/info fails, discovery proceeds unenriched.
    {
        httplib::Server svr;
        const int port = svr.bind_to_any_port("127.0.0.1");
        if (port <= 0) {
            r.check(false, "integration fallback: failed to bind loopback test server");
        } else {
            svr.Get("/v1/models", [](const httplib::Request&, httplib::Response& res) {
                res.set_content(R"json({"data": [
                    {"id": "test-model", "owned_by": "test", "supports_chat": true,
                     "max_input_tokens": 100000, "max_output_tokens": 4096}
                ]})json", "application/json");
            });
            svr.Get("/v1/model/info", [](const httplib::Request&, httplib::Response& res) {
                res.status = 404;
                res.set_content("not found", "text/plain");
            });
            std::thread server_thread([&svr]() { svr.listen_after_bind(); });

            const std::string base_url = "http://127.0.0.1:" + std::to_string(port) + "/v1";
            auto models = CloudServer::discover_models("test", "test-key", base_url,
                                                       /*allow_insecure_http=*/true);
            svr.stop();
            server_thread.join();

            r.check(models.size() == 1, "integration fallback: discovers 1 model");
            if (models.size() == 1) {
                const auto& info = models[0];
                r.check(info.max_context_window == 100000,
                        "integration fallback: listing max_input_tokens used when model/info fails");
                r.check(info.max_output_tokens == 4096,
                        "integration fallback: listing max_output_tokens used when model/info fails");
            }
        }
    }

    // Capability precedence regressions (fl0rianr):
    // 1. An explicit negative from model-info wins over retained modalities.
    // 2. Missing model-info metadata never disables a listing capability.
    // 3. A listing-only model with generic `capabilities` gets no vision via
    //    ID-inference (conservative, as on main).
    {
        httplib::Server svr;
        const int port = svr.bind_to_any_port("127.0.0.1");
        if (port <= 0) {
            r.check(false, "cap precedence: failed to bind loopback test server");
        } else {
            svr.Get("/v1/models", [](const httplib::Request&, httplib::Response& res) {
                res.set_content(R"json({"data": [
                    {"id": "neg-vision", "owned_by": "test", "supports_chat": true,
                     "input_modalities": ["text", "image"]},
                    {"id": "neg-vision-refill", "owned_by": "test", "supports_chat": true},
                    {"id": "reason-model", "owned_by": "test", "supports_chat": true,
                     "supports_reasoning": true},
                    {"id": "reason-object", "owned_by": "test", "supports_chat": true},
                    {"id": "uppercase-vision", "owned_by": "test", "supports_chat": true},
                    {"id": "gpt-4o-compatible", "owned_by": "test", "supports_chat": true,
                     "capabilities": ["chat", "tools"]}
                ]})json", "application/json");
            });
            svr.Get("/v1/model/info", [](const httplib::Request&, httplib::Response& res) {
                res.set_content(R"json({"data": [
                    {"model_name": "neg-vision", "model_info": {
                        "supports_vision": false,
                        "output_modalities": ["text"]
                    }},
                    {"model_name": "neg-vision-refill", "model_info": {
                        "supports_vision": false,
                        "input_modalities": ["text", "image"]
                    }},
                    {"model_name": "reason-model", "model_info": {
                        "supported_parameters": ["temperature"]
                    }},
                    {"model_name": "reason-object", "model_info": {
                        "reasoning": {"supported_efforts": ["low", "high"]}
                    }},
                    {"model_name": "uppercase-vision", "model_info": {
                        "input_modalities": ["TEXT", "IMAGE"]
                    }}
                ]})json", "application/json");
            });
            std::thread server_thread([&svr]() { svr.listen_after_bind(); });

            const std::string base_url = "http://127.0.0.1:" + std::to_string(port) + "/v1";
            auto models = CloudServer::discover_models("test", "test-key", base_url,
                                                       /*allow_insecure_http=*/true);
            svr.stop();
            server_thread.join();

            auto find = [&models](const std::string& id) -> const lemon::ModelInfo* {
                for (const auto& m : models) {
                    if (m.checkpoint() == id) return &m;
                }
                return nullptr;
            };

            // 1. Explicit `supports_vision:false` overrides retained image modalities.
            const lemon::ModelInfo* neg = find("neg-vision");
            r.check(neg != nullptr, "cap precedence: neg-vision discovered");
            if (neg) {
                r.check(!has_label(neg->labels, "vision"),
                        "cap precedence: supports_vision:false drops the vision label");
                const bool has_image = std::find(neg->input_modalities.begin(),
                                                 neg->input_modalities.end(), "image") !=
                                       neg->input_modalities.end();
                r.check(!has_image,
                        "cap precedence: negative vision strips the image input modality");
            }

            // 2. model-info with only parameter metadata leaves listing reasoning intact.
            const lemon::ModelInfo* reason = find("reason-model");
            r.check(reason != nullptr, "cap precedence: reason-model discovered");
            if (reason) {
                r.check(has_label(reason->labels, "reasoning"),
                        "cap precedence: missing reasoning metadata keeps the listing label");
            }

            // 3. Listing-only `gpt-4o-compatible` with `capabilities` gets no vision.
            const lemon::ModelInfo* gpt = find("gpt-4o-compatible");
            r.check(gpt != nullptr, "cap precedence: gpt-4o-compatible discovered");
            if (gpt) {
                r.check(!has_label(gpt->labels, "vision"),
                        "cap precedence: generic capabilities suppress vision ID-inference");
            }

            // 4. A reasoning object is not a false flag; effort tiers stay.
            const lemon::ModelInfo* reasonObj = find("reason-object");
            r.check(reasonObj != nullptr, "cap precedence: reason-object discovered");
            if (reasonObj) {
                r.check(reasonObj->reasoning_efforts.size() == 2,
                        "cap precedence: reasoning object preserves parsed effort tiers");
                r.check(has_label(reasonObj->labels, "reasoning"),
                        "cap precedence: reasoning object implies the reasoning label");
            }

            // 5. Negative vision also strips an image vector refilled from model-info.
            const lemon::ModelInfo* negRefill = find("neg-vision-refill");
            r.check(negRefill != nullptr, "cap precedence: neg-vision-refill discovered");
            if (negRefill) {
                r.check(!has_label(negRefill->labels, "vision"),
                        "cap precedence: negative vision drops the label even when model-info refills image");
                const bool has_image = std::find(negRefill->input_modalities.begin(),
                                                 negRefill->input_modalities.end(), "image") !=
                                       negRefill->input_modalities.end();
                r.check(!has_image,
                        "cap precedence: negative vision strips refilled image input modality");
            }

            // 6. Uppercase input modalities still imply vision (case-insensitive).
            const lemon::ModelInfo* upper = find("uppercase-vision");
            r.check(upper != nullptr, "cap precedence: uppercase-vision discovered");
            if (upper) {
                r.check(has_label(upper->labels, "vision"),
                        "cap precedence: uppercase IMAGE modality implies the vision label");
                const bool has_image = std::find(upper->input_modalities.begin(),
                                                 upper->input_modalities.end(), "image") !=
                                       upper->input_modalities.end();
                r.check(has_image,
                        "cap precedence: uppercase IMAGE is normalized to lowercase image");
            }
        }
    }

    // Null / non-boolean flags in model-info are not decisions: a provider
    // reporting {"supports_vision": null} says nothing about vision, so the
    // listing's capability must survive the merge. Only explicit booleans
    // decide (explicit false still disables — covered above). The same holds
    // for modality keys: a non-array value is not a list and must not be read
    // as an explicit absence, while an actual list still decides.
    {
        httplib::Server svr;
        const int port = svr.bind_to_any_port("127.0.0.1");
        if (port <= 0) {
            r.check(false, "null flags: failed to bind loopback test server");
        } else {
            svr.Get("/v1/models", [](const httplib::Request&, httplib::Response& res) {
                res.set_content(R"json({"data": [
                    {"id": "null-flags", "owned_by": "test", "supports_chat": true,
                     "input_modalities": ["text", "image"],
                     "supported_parameters": ["tools"]},
                    {"id": "string-flags", "owned_by": "test", "supports_chat": true},
                    {"id": "null-modalities", "owned_by": "test", "supports_chat": true,
                     "input_modalities": ["text", "image"]},
                    {"id": "list-no-image", "owned_by": "test", "supports_chat": true,
                     "input_modalities": ["text", "image"]}
                ]})json", "application/json");
            });
            svr.Get("/v1/model/info", [](const httplib::Request&, httplib::Response& res) {
                res.set_content(R"json({"data": [
                    {"model_name": "null-flags", "model_info": {
                        "supports_vision": null,
                        "supports_image_input": null,
                        "vision": null,
                        "supports_tools": null,
                        "function_calling": null,
                        "supports_function_calling": null
                    }},
                    {"model_name": "string-flags", "model_info": {
                        "supports_vision": "true",
                        "supports_tools": "true"
                    }},
                    {"model_name": "null-modalities", "model_info": {
                        "input_modalities": null,
                        "modalities": {"input": null}
                    }},
                    {"model_name": "list-no-image", "model_info": {
                        "input_modalities": ["text"]
                    }}
                ]})json", "application/json");
            });
            std::thread server_thread([&svr]() { svr.listen_after_bind(); });

            const std::string base_url = "http://127.0.0.1:" + std::to_string(port) + "/v1";
            auto models = CloudServer::discover_models("test", "test-key", base_url,
                                                       /*allow_insecure_http=*/true);
            svr.stop();
            server_thread.join();

            auto find = [&models](const std::string& id) -> const lemon::ModelInfo* {
                for (const auto& m : models) {
                    if (m.checkpoint() == id) return &m;
                }
                return nullptr;
            };

            // Null flags say nothing: the listing's vision / tool-calling
            // labels and image input modality survive the merge.
            const lemon::ModelInfo* nulls = find("null-flags");
            r.check(nulls != nullptr, "null flags: model discovered");
            if (nulls) {
                r.check(has_label(nulls->labels, "vision"),
                        "null flags: listing vision label preserved");
                r.check(has_label(nulls->labels, "tool-calling"),
                        "null flags: listing tool-calling label preserved");
                const bool has_image = std::find(nulls->input_modalities.begin(),
                                                 nulls->input_modalities.end(), "image") !=
                                       nulls->input_modalities.end();
                r.check(has_image, "null flags: listing image input modality preserved");
            }

            // Non-boolean strings are not decisions either: no label is added.
            const lemon::ModelInfo* strings = find("string-flags");
            r.check(strings != nullptr, "null flags: string-flag model discovered");
            if (strings) {
                r.check(!has_label(strings->labels, "vision"),
                        "null flags: string 'true' adds no vision label");
                r.check(!has_label(strings->labels, "tool-calling"),
                        "null flags: string 'true' adds no tool-calling label");
            }

            // A non-array modality value is not a list either: the listing's
            // vision label and image input modality survive.
            const lemon::ModelInfo* nullm = find("null-modalities");
            r.check(nullm != nullptr, "null flags: null-modalities model discovered");
            if (nullm) {
                r.check(has_label(nullm->labels, "vision"),
                        "null flags: null input modalities preserve the vision label");
                const bool has_image_nm = std::find(nullm->input_modalities.begin(),
                                                    nullm->input_modalities.end(), "image") !=
                                          nullm->input_modalities.end();
                r.check(has_image_nm,
                        "null flags: null input modalities preserve the image modality");
            }

            // An actual list still decides: an explicit list without image
            // removes the vision label and the image input modality.
            const lemon::ModelInfo* noimg = find("list-no-image");
            r.check(noimg != nullptr, "null flags: list-no-image model discovered");
            if (noimg) {
                r.check(!has_label(noimg->labels, "vision"),
                        "null flags: explicit list without image drops the vision label");
                const bool has_image_li = std::find(noimg->input_modalities.begin(),
                                                    noimg->input_modalities.end(), "image") !=
                                          noimg->input_modalities.end();
                r.check(!has_image_li,
                        "null flags: explicit list without image strips the image modality");
            }
        }
    }

    printf("\n=== %d passed, %d failed ===\n", r.passed, r.failed);
    return r.failed == 0 ? 0 : 1;
}
