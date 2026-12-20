// Unit tests for the CloudServer discovery statics: discovery_policy(),
// upstream_headers(), upstream_url(), and the listing/model-info parsers
// (limits, reasoning effort tiers, modalities, temperature, capability
// labels via build_discovered_model()).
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
#include <atomic>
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
        // A price in another currency is not reported as USD.
        const nlohmann::json devup = {
            {"id", "deepseek-ai/DeepSeek-V3.2"},
            {"pricing", {{"unit", "1M Tokens"}, {"currency", "DZD"}, {"input", 91}, {"output", 133}}}};
        const auto dzd = CloudServer::parse_cloud_cost(devup);
        r.check(dzd.first == -1.0 && dzd.second == -1.0, "cost: a non-USD price is dropped");

        const nlohmann::json usd = {
            {"id", "m"}, {"pricing", {{"currency", "usd"}, {"input", 0.26}, {"output", 0.38}}}};
        const auto kept = CloudServer::parse_cloud_cost(usd);
        r.check(kept.first == 0.26 && kept.second == 0.38, "cost: a USD price is kept, any case");

        const nlohmann::json odd = {
            {"id", "m"}, {"pricing", {{"currency", 1}, {"input", 0.26}, {"output", 0.38}}}};
        r.check(CloudServer::parse_cloud_cost(odd).first == -1.0, "cost: a malformed currency is dropped");

        const nlohmann::json together = {
            {"id", "m"}, {"pricing", {{"input", 0.26}, {"output", 0.38}}}};
        r.check(CloudServer::parse_cloud_cost(together).first == 0.26,
                "cost: a price with no currency is still read as USD");

        const nlohmann::json openrouter = {
            {"id", "m"}, {"pricing", {{"prompt", "0.00000026"}, {"completion", "0.00000038"}}}};
        const auto per_token = CloudServer::parse_cloud_cost(openrouter);
        r.check(per_token.first > 0.2599 && per_token.first < 0.2601,
                "cost: OpenRouter per-token prices become per million");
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

    {
        // Every string model_name counts toward the duplicate check, even
        // when a row's model_info is missing or malformed: one deployment
        // with metadata and one without must not apply the first row's
        // metadata to the shared name.
        nlohmann::json body = {
            {"data", nlohmann::json::array({
                {{"model_name", "m1"}, {"model_info", {{"context_window", 4096}}}},
                {{"model_name", "m1"}, {"model_info", nullptr}},
                {{"model_name", "m1"}, {{"other", 1}}},
                {{"model_name", "clean"}, {"model_info", {{"context_window", 8192}}}}
            })}
        };
        const auto index = CloudServer::parse_model_info_index(body);
        r.check(index.size() == 1 && index.count("clean") == 1,
                "model/info: a name repeated with missing model_info is still dropped");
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
            svr.wait_until_ready();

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
                r.check(info.max_output_tokens == 8192,
                        "integration: model/info max_output_tokens replaces the listing value");
                r.check(has_label(info.labels, "vision"),
                        "integration: enriched vision label from model/info");
                r.check(info.reasoning_effort_levels.size() == 3,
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
            svr.wait_until_ready();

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

    // A redirect on /v1/model/info is not followed: the request carries the
    // provider's auth headers, so only the original origin sees them. The
    // provider keeps its listing-only discovery.
    {
        httplib::Server svr;
        std::atomic<int> redirect_target_hits{0};
        const int port = svr.bind_to_any_port("127.0.0.1");
        if (port <= 0) {
            r.check(false, "integration redirect: failed to bind loopback test server");
        } else {
            svr.Get("/v1/models", [](const httplib::Request&, httplib::Response& res) {
                res.set_content(R"json({"data": [
                    {"id": "test-model", "owned_by": "test", "supports_chat": true,
                     "max_input_tokens": 100000, "max_output_tokens": 4096}
                ]})json", "application/json");
            });
            svr.Get("/v1/model/info", [&port](const httplib::Request&, httplib::Response& res) {
                res.set_redirect("http://127.0.0.1:" + std::to_string(port) + "/v1/enriched");
            });
            svr.Get("/v1/enriched", [&redirect_target_hits](const httplib::Request&,
                                                             httplib::Response& res) {
                ++redirect_target_hits;
                res.set_content(R"json({"data": [
                    {"model_name": "test-model", "model_info": {"context_window": 262144}}
                ]})json", "application/json");
            });
            std::thread server_thread([&svr]() { svr.listen_after_bind(); });
            svr.wait_until_ready();

            const std::string base_url = "http://127.0.0.1:" + std::to_string(port) + "/v1";
            auto models = CloudServer::discover_models("test", "test-key", base_url,
                                                       /*allow_insecure_http=*/true);
            svr.stop();
            server_thread.join();

            r.check(models.size() == 1, "integration redirect: discovers 1 model");
            if (models.size() == 1) {
                r.check(models[0].max_context_window == 100000,
                        "integration redirect: listing context kept when model/info redirects");
                r.check(redirect_target_hits.load() == 0,
                        "integration redirect: the redirect target was never contacted");
            }
        }
    }

    // A model-info response past the size cap aborts the fetch and discovery
    // falls back to the listing.
    {
        httplib::Server svr;
        const int port = svr.bind_to_any_port("127.0.0.1");
        if (port <= 0) {
            r.check(false, "integration size cap: failed to bind loopback test server");
        } else {
            svr.Get("/v1/models", [](const httplib::Request&, httplib::Response& res) {
                res.set_content(R"json({"data": [
                    {"id": "test-model", "owned_by": "test", "supports_chat": true,
                     "max_input_tokens": 100000, "max_output_tokens": 4096}
                ]})json", "application/json");
            });
            svr.Get("/v1/model/info", [](const httplib::Request&, httplib::Response& res) {
                // Valid JSON padded with whitespace past the cap: with the
                // cap the fetch throws into the listing fallback; without it
                // the parse would succeed and the enriched context window
                // would fail the listing-window assertion below.
                std::string body =
                    R"json({"data": [{"model_name": "test-model", "model_info": {"context_window": 262144}},)json";
                body.append(9 * 1024 * 1024, ' ');
                body += R"json({"model_name": "pad", "model_info": {}}]})json";
                res.set_content(body, "application/json");
            });
            std::thread server_thread([&svr]() { svr.listen_after_bind(); });
            svr.wait_until_ready();

            const std::string base_url = "http://127.0.0.1:" + std::to_string(port) + "/v1";
            auto models = CloudServer::discover_models("test", "test-key", base_url,
                                                       /*allow_insecure_http=*/true);
            svr.stop();
            server_thread.join();

            r.check(models.size() == 1, "integration size cap: discovers 1 model");
            if (models.size() == 1) {
                r.check(models[0].max_context_window == 100000,
                        "integration size cap: listing context kept when model/info overshoots");
            }
        }
    }

    // Capability precedence and merge rules as unit tests: the enrichment is
    // JSON in / ModelInfo out, so these scenarios need no loopback server.
    // One happy-path and one 404 loopback test above cover the fetch itself.
    {
        auto discover = [](const nlohmann::json& listing,
                           const nlohmann::json& model_info) {
            return CloudServer::build_discovered_model(
                "test", listing, model_info.is_null() ? nullptr : &model_info);
        };
        auto has_image_input = [](const lemon::ModelInfo& info) {
            return std::find(info.input_modalities.begin(),
                             info.input_modalities.end(), "image") !=
                   info.input_modalities.end();
        };

        // 1. An explicit supports_vision:false from model-info wins over the
        //    retained image modalities: the label drops and the image input
        //    modality is stripped.
        {
            nlohmann::json listing = {
                {"id", "neg-vision"}, {"supports_chat", true},
                {"input_modalities", nlohmann::json::array({"text", "image"})}};
            nlohmann::json mi = {
                {"supports_vision", false},
                {"output_modalities", nlohmann::json::array({"text"})}};
            const auto info = discover(listing, mi);
            r.check(!has_label(info.labels, "vision"),
                    "merge: supports_vision:false drops the vision label");
            r.check(!has_image_input(info),
                    "merge: supports_vision:false strips the image input modality");
            r.check(info.output_modalities.size() == 1 && info.output_modalities[0] == "text",
                    "merge: model-info output modalities are merged in");
        }

        // 2. Model-info without reasoning metadata leaves a listing reasoning
        //    label intact; temperature support from the same entry is read.
        {
            nlohmann::json listing = {
                {"id", "reason-model"}, {"supports_chat", true},
                {"supports_reasoning", true}};
            nlohmann::json mi = {
                {"supported_parameters", nlohmann::json::array({"temperature"})}};
            const auto info = discover(listing, mi);
            r.check(has_label(info.labels, "reasoning"),
                    "merge: missing reasoning metadata keeps the listing label");
            r.check(info.supports_temperature.has_value() && *info.supports_temperature,
                    "merge: temperature support read from model-info parameter metadata");
        }

        // 3. A reasoning object carrying effort tiers is not a false flag: the
        //    tiers are parsed and imply the reasoning label.
        {
            nlohmann::json listing = {{"id", "reason-object"}, {"supports_chat", true}};
            nlohmann::json mi = {
                {"reasoning", {{"supported_efforts", nlohmann::json::array({"low", "high"})}}}};
            const auto info = discover(listing, mi);
            r.check(info.reasoning_effort_levels.size() == 2 &&
                        info.reasoning_effort_levels[0] == "low" &&
                        info.reasoning_effort_levels[1] == "high",
                    "merge: reasoning object preserves parsed effort tiers");
            r.check(has_label(info.labels, "reasoning"),
                    "merge: reasoning object implies the reasoning label");
        }

        // 4. An explicit reasoning:false clears the effort tiers the listing
        //    reports and suppresses the reasoning label.
        {
            nlohmann::json listing = {
                {"id", "no-reason"}, {"supports_chat", true},
                {"reasoning_effort_levels", nlohmann::json::array({"low", "high"})}};
            nlohmann::json mi = {{"supports_reasoning", false}};
            const auto info = discover(listing, mi);
            r.check(info.reasoning_effort_levels.empty(),
                    "merge: explicit reasoning:false clears the effort tiers");
            r.check(!has_label(info.labels, "reasoning"),
                    "merge: explicit reasoning:false suppresses the reasoning label");
        }

        // 5. Uppercase modalities from model-info are matched
        //    case-insensitively and normalised to lowercase.
        {
            nlohmann::json listing = {{"id", "uppercase-vision"}, {"supports_chat", true}};
            nlohmann::json mi = {
                {"input_modalities", nlohmann::json::array({"TEXT", "IMAGE"})}};
            const auto info = discover(listing, mi);
            r.check(has_label(info.labels, "vision"),
                    "merge: uppercase IMAGE modality implies the vision label");
            r.check(info.input_modalities.size() == 2 &&
                        info.input_modalities[0] == "text" &&
                        info.input_modalities[1] == "image",
                    "merge: uppercase modalities normalise to lowercase");
        }

        // 6. A negative vision also strips an image vector refilled from
        //    model-info itself.
        {
            nlohmann::json listing = {{"id", "neg-vision-refill"}, {"supports_chat", true}};
            nlohmann::json mi = {
                {"supports_vision", false},
                {"input_modalities", nlohmann::json::array({"text", "image"})}};
            const auto info = discover(listing, mi);
            r.check(!has_label(info.labels, "vision"),
                    "merge: negative vision drops the label even when model-info refills image");
            r.check(!has_image_input(info),
                    "merge: negative vision strips the refilled image input modality");
        }

        // 7. A listing-only model with generic `capabilities` gets no vision
        //    via ID-inference (conservative, as on main), and without any
        //    parameter metadata temperature support stays not-reported.
        {
            nlohmann::json listing = {
                {"id", "gpt-4o-compatible"}, {"supports_chat", true},
                {"capabilities", nlohmann::json::array({"chat", "tools"})}};
            const auto info = discover(listing, nlohmann::json());
            r.check(!has_label(info.labels, "vision"),
                    "merge: generic capabilities suppress vision ID-inference");
            r.check(has_label(info.labels, "tool-calling"),
                    "merge: capabilities list still reads as tool-calling");
            r.check(!info.supports_temperature.has_value(),
                    "merge: no parameter metadata leaves temperature not-reported");
        }

        // 8. Parameter metadata from model-info counts the same way it does in
        //    the listing: supported_openai_params ["tools"] reads as
        //    tool-calling through the merged view.
        {
            nlohmann::json listing = {{"id", "openai-params"}, {"supports_chat", true}};
            nlohmann::json mi = {
                {"supported_openai_params", nlohmann::json::array({"tools", "temperature"})}};
            const auto info = discover(listing, mi);
            r.check(has_label(info.labels, "tool-calling"),
                    "merge: model-info supported_openai_params counts for tool-calling");
            r.check(info.supports_temperature.has_value() && *info.supports_temperature,
                    "merge: model-info supported_openai_params counts for temperature");
        }

        // 9. Null flag keys are skipped in the overlay, so the listing's
        //    capabilities survive; non-boolean string values decide nothing.
        {
            nlohmann::json listing = {
                {"id", "null-flags"}, {"supports_chat", true},
                {"input_modalities", nlohmann::json::array({"text", "image"})},
                {"supported_parameters", nlohmann::json::array({"tools"})}};
            nlohmann::json mi = {
                {"supports_vision", nullptr}, {"supports_image_input", nullptr},
                {"vision", nullptr}, {"supports_tools", nullptr},
                {"function_calling", nullptr},
                {"supports_function_calling", nullptr}};
            const auto info = discover(listing, mi);
            r.check(has_label(info.labels, "vision"),
                    "merge: null vision flags keep the listing label");
            r.check(has_label(info.labels, "tool-calling"),
                    "merge: null tools flags keep the listing label");
            r.check(has_image_input(info),
                    "merge: null vision flags keep the image input modality");
        }
        {
            nlohmann::json listing = {{"id", "string-flags"}, {"supports_chat", true}};
            nlohmann::json mi = {{"supports_vision", "true"}, {"supports_tools", "true"}};
            const auto info = discover(listing, mi);
            r.check(!has_label(info.labels, "vision"),
                    "merge: a string 'true' flag adds no vision label");
            r.check(!has_label(info.labels, "tool-calling"),
                    "merge: a string 'true' flag adds no tool-calling label");
        }

        // 10. A null modality list is skipped in the overlay (the listing's
        //    arrays survive); a non-null list without image replaces the
        //    listing's and drops the vision label and image modality.
        {
            nlohmann::json listing = {
                {"id", "null-modalities"}, {"supports_chat", true},
                {"input_modalities", nlohmann::json::array({"text", "image"})}};
            nlohmann::json mi = {{"input_modalities", nullptr},
                                 {"modalities", {{"input", nullptr}}}};
            const auto info = discover(listing, mi);
            r.check(has_label(info.labels, "vision"),
                    "merge: null input modalities preserve the vision label");
            r.check(has_image_input(info),
                    "merge: null input modalities preserve the image modality");
        }
        {
            nlohmann::json listing = {
                {"id", "list-no-image"}, {"supports_chat", true},
                {"input_modalities", nlohmann::json::array({"text", "image"})}};
            nlohmann::json mi = {{"input_modalities", nlohmann::json::array({"text"})}};
            const auto info = discover(listing, mi);
            r.check(!has_label(info.labels, "vision"),
                    "merge: an explicit list without image drops the vision label");
            r.check(!has_image_input(info),
                    "merge: an explicit list without image strips the image modality");
            r.check(info.input_modalities.size() == 1 && info.input_modalities[0] == "text",
                    "merge: the model-info modality list replaces the listing's");
        }

        // 11. Limits: model/info wins per component when it reports one; a
        //     stock LiteLLM model_info (max_input_tokens / max_output_tokens,
        //     no context_window) still yields a context window.
        {
            nlohmann::json listing = {
                {"id", "limits"}, {"supports_chat", true},
                {"max_input_tokens", 100000}, {"max_output_tokens", 4096}};
            nlohmann::json mi = {{"context_window", 262144}, {"max_output_tokens", 8192}};
            const auto info = discover(listing, mi);
            r.check(info.max_context_window == 262144,
                    "merge: model/info context_window overrides the listing value");
            r.check(info.max_output_tokens == 8192,
                    "merge: model/info max_output_tokens replaces the listing value");
        }
        {
            nlohmann::json listing = {{"id", "litellm-stock"}, {"supports_chat", true}};
            nlohmann::json mi = {{"max_input_tokens", 100000}, {"max_output_tokens", 4096}};
            const auto info = discover(listing, mi);
            r.check(info.max_context_window == 100000,
                    "merge: stock LiteLLM model_info max_input_tokens yields a context window");
            r.check(info.max_output_tokens == 4096,
                    "merge: stock LiteLLM model_info max_output_tokens is read");
        }
        {
            nlohmann::json listing = {{"id", "max-model-len"}, {"supports_chat", true},
                                      {"max_model_len", 4096}};
            nlohmann::json mi = {{"context_window", 262144}};
            const auto info = discover(listing, mi);
            r.check(info.max_context_window == 262144,
                    "merge: model/info context_window beats a listing max_model_len");
        }

        // 12. Deployment ids: the model-info `id` (LiteLLM puts the deployment
        //     id there) never overlays the listing entry's id.
        {
            nlohmann::json listing = {{"id", "gpt-4o"}, {"supports_chat", true}};
            nlohmann::json mi = {{"id", "deployment-123"}, {"context_window", 4096}};
            const auto info = discover(listing, mi);
            r.check(info.checkpoint() == "gpt-4o",
                    "merge: the model-info deployment id does not overlay the listing id");
            r.check(info.max_context_window == 4096,
                    "merge: model-info limits are read even when its id is skipped");
        }

        // 13. Nested modality objects merge per sub-key: a model-info entry
        //     that reports only output modalities preserves the listing's
        //     input modalities, and an explicit text-only input list still
        //     replaces them.
        {
            nlohmann::json listing = {
                {"id", "out-only-mi"}, {"supports_chat", true},
                {"modalities", {{"input", nlohmann::json::array({"text", "image"})}}}};
            nlohmann::json mi = {{"modalities", {{"output", nlohmann::json::array({"text"})}}}};
            const auto info = discover(listing, mi);
            r.check(has_label(info.labels, "vision"),
                    "merge: output-only model-info modalities keep the listing vision label");
            r.check(std::find(info.input_modalities.begin(), info.input_modalities.end(),
                              "image") != info.input_modalities.end(),
                    "merge: output-only model-info modalities keep the listing image input");
            r.check(info.output_modalities.size() == 1 && info.output_modalities[0] == "text",
                    "merge: output-only model-info modalities are merged in");
        }
        {
            nlohmann::json listing = {
                {"id", "input-replace"}, {"supports_chat", true},
                {"modalities", {{"input", nlohmann::json::array({"text", "image"})}}}};
            nlohmann::json mi = {{"modalities", {{"input", nlohmann::json::array({"text"})}}}};
            const auto info = discover(listing, mi);
            r.check(!has_label(info.labels, "vision"),
                    "merge: a model-info input list replaces the listing's");
            r.check(std::find(info.input_modalities.begin(), info.input_modalities.end(),
                              "image") == info.input_modalities.end(),
                    "merge: a model-info text-only input list strips the image modality");
        }

        // 14. Capability aliases are resolved per source: a model-info decision
        //     spelled under a different alias than the listing's still wins,
        //     and the listing's decision stands when model-info has none.
        {
            nlohmann::json listing = {{"id", "alias-1"}, {"supports_chat", true},
                                      {"supports_vision", true}};
            nlohmann::json mi = {{"supports_image_input", false}};
            r.check(!has_label(discover(listing, mi).labels, "vision"),
                    "merge: model-info supports_image_input:false beats a listing supports_vision:true");
        }
        {
            nlohmann::json listing = {{"id", "alias-2"}, {"supports_chat", true},
                                      {"supports_image_input", true}};
            nlohmann::json mi = {{"supports_vision", false}};
            r.check(!has_label(discover(listing, mi).labels, "vision"),
                    "merge: model-info supports_vision:false beats a listing supports_image_input:true");
        }
        {
            nlohmann::json listing = {{"id", "alias-3"}, {"supports_chat", true},
                                      {"reasoning", {{"supported_efforts",
                                          nlohmann::json::array({"low", "high"})}}}};
            nlohmann::json mi = {{"supports_reasoning", false}};
            const auto info = discover(listing, mi);
            r.check(info.reasoning_effort_levels.empty(),
                    "merge: model-info supports_reasoning:false clears listing effort tiers");
            r.check(!has_label(info.labels, "reasoning"),
                    "merge: model-info supports_reasoning:false suppresses the reasoning label");
        }
        {
            nlohmann::json listing = {{"id", "alias-4"}, {"supports_chat", true},
                                      {"supports_vision", true}};
            nlohmann::json mi = {{"supports_image_input", true}};
            r.check(has_label(discover(listing, mi).labels, "vision"),
                    "merge: agreeing aliases keep the capability on");
        }

        // 15. Output-only model-info metadata does not suppress the ID-based
        //     vision inference: a bare gpt-4o with model-info output
        //     modalities still infers vision from its id.
        {
            nlohmann::json listing = {{"id", "gpt-4o-out-only"}, {"supports_chat", true}};
            nlohmann::json mi = {{"modalities", {{"output", nlohmann::json::array({"text"})}}}};
            const auto info = discover(listing, mi);
            r.check(has_label(info.labels, "vision"),
                    "merge: output-only model-info metadata keeps the gpt-4o vision inference");
        }

        // 16. Limit precedence across the two sources: a zero model-info value
        //     erases nothing, and a model-info max_input_tokens stays the last
        //     resort behind an explicit listing context window.
        {
            nlohmann::json listing = {{"id", "zero-out"}, {"supports_chat", true},
                                      {"max_output_tokens", 4096}};
            nlohmann::json mi = {{"max_output_tokens", 0}};
            r.check(discover(listing, mi).max_output_tokens == 4096,
                    "merge: a zero model-info max_output_tokens keeps the listing value");
        }
        {
            nlohmann::json listing = {{"id", "ctx-vs-budget"}, {"supports_chat", true},
                                      {"context_length", 128000}};
            nlohmann::json mi = {{"max_input_tokens", 100000}};
            r.check(discover(listing, mi).max_context_window == 128000,
                    "merge: a model-info max_input_tokens never beats a listing context_length");
        }
        {
            nlohmann::json listing = {{"id", "budget-vs-ctx"}, {"supports_chat", true},
                                      {"max_input_tokens", 100000}};
            nlohmann::json mi = {{"context_window", 262144}};
            r.check(discover(listing, mi).max_context_window == 262144,
                    "merge: a model-info context_window beats a listing max_input_tokens");
        }
        {
            nlohmann::json listing = {{"id", "budget-vs-budget"}, {"supports_chat", true},
                                      {"max_input_tokens", 100000}};
            nlohmann::json mi = {{"max_input_tokens", 131072}};
            r.check(discover(listing, mi).max_context_window == 131072,
                    "merge: with no explicit window anywhere, the model-info budget wins");
        }

        // 17. Temperature support stays unset unless a real parameter list is
        //     reported: a null list is not a list, an empty array is one.
        {
            nlohmann::json listing = {{"id", "null-params"}, {"supports_chat", true},
                                      {"supported_parameters", nullptr}};
            r.check(!discover(listing, nlohmann::json()).supports_temperature.has_value(),
                    "merge: a null supported_parameters list leaves temperature not-reported");
        }
        {
            nlohmann::json listing = {{"id", "empty-params"}, {"supports_chat", true},
                                      {"supported_parameters", nlohmann::json::array()}};
            const auto info = discover(listing, nlohmann::json());
            r.check(info.supports_temperature.has_value() && !*info.supports_temperature,
                    "merge: an empty supported_parameters list yields a reported false");
        }

        // 19. Modality precedence is per direction across field shapes: a
        //     model-info list replaces the listing's whichever shape each
        //     source used.
        {
            nlohmann::json listing = {
                {"id", "arch-vs-toplevel"}, {"supports_chat", true},
                {"architecture", {{"input_modalities", nlohmann::json::array({"text", "image"})}}}};
            nlohmann::json mi = {{"input_modalities", nlohmann::json::array({"text"})}};
            const auto info = discover(listing, mi);
            r.check(!has_label(info.labels, "vision"),
                    "merge: a model-info top-level list beats a listing architecture list");
            r.check(info.input_modalities.size() == 1 && info.input_modalities[0] == "text",
                    "merge: the model-info top-level list is applied");
        }
        {
            nlohmann::json listing = {
                {"id", "toplevel-vs-arch"}, {"supports_chat", true},
                {"input_modalities", nlohmann::json::array({"text", "image"})}};
            nlohmann::json mi = {{"architecture",
                                   {{"input_modalities", nlohmann::json::array({"text"})}}}};
            const auto info = discover(listing, mi);
            r.check(!has_label(info.labels, "vision"),
                    "merge: a model-info architecture list beats a listing top-level list");
            r.check(info.input_modalities.size() == 1 && info.input_modalities[0] == "text",
                    "merge: the model-info architecture list is applied");
        }

        // 20. The legacy flat modalities array is input metadata: an
        //     output-only model-info object keeps it, and a bare listing
        //     stores it directly.
        {
            nlohmann::json listing = {
                {"id", "legacy-array"}, {"supports_chat", true},
                {"capabilities", nlohmann::json::array({"chat"})},
                {"modalities", nlohmann::json::array({"text", "image"})}};
            nlohmann::json mi = {{"modalities", {{"output", nlohmann::json::array({"text"})}}}};
            const auto info = discover(listing, mi);
            r.check(has_label(info.labels, "vision"),
                    "merge: an output-only model-info object keeps the legacy array's vision");
            r.check(std::find(info.input_modalities.begin(), info.input_modalities.end(),
                              "image") != info.input_modalities.end(),
                    "merge: the legacy array's image input survives the output-only overlay");
            r.check(info.output_modalities.size() == 1 && info.output_modalities[0] == "text",
                    "merge: the model-info output modalities are merged in");
        }
        {
            nlohmann::json listing = {
                {"id", "legacy-alone"}, {"supports_chat", true},
                {"modalities", nlohmann::json::array({"text", "image"})}};
            const auto info = discover(listing, nlohmann::json());
            r.check(has_label(info.labels, "vision"),
                    "merge: a bare legacy modalities array implies vision");
            r.check(std::find(info.input_modalities.begin(), info.input_modalities.end(),
                              "image") != info.input_modalities.end(),
                    "merge: a bare legacy modalities array is stored as input metadata");
        }

        // 21. A listing reasoning:false keeps governing when model-info sends
        //     only a reasoning object (metadata, not a flag).
        {
            nlohmann::json listing = {
                {"id", "neg-reason-object"}, {"supports_chat", true},
                {"reasoning", false},
                {"reasoning_effort_levels", nlohmann::json::array({"low", "high"})}};
            nlohmann::json mi = {{"reasoning",
                                   {{"supported_efforts", nlohmann::json::array({"low"})}}}};
            const auto info = discover(listing, mi);
            r.check(info.reasoning_effort_levels.empty(),
                    "merge: a listing reasoning:false clears tiers a reasoning object reports");
            r.check(!has_label(info.labels, "reasoning"),
                    "merge: a listing reasoning:false suppresses the reasoning label");
        }

        // 22. Vision follows the same input-array resolution the stored
        //     modalities use: an architecture input list outranks the legacy
        //     flat array, on the listing-only path and through enrichment
        //     alike.
        {
            nlohmann::json listing = {
                {"id", "arch-vs-legacy"}, {"supports_chat", true},
                {"architecture", {{"input_modalities", nlohmann::json::array({"text"})}}},
                {"modalities", nlohmann::json::array({"text", "image"})}};
            const auto listing_only = discover(listing, nlohmann::json());
            r.check(!has_label(listing_only.labels, "vision"),
                    "merge: an architecture input list outranks the legacy array for vision");
            r.check(listing_only.input_modalities.size() == 1 &&
                        listing_only.input_modalities[0] == "text",
                    "merge: the stored input modalities match the vision decision");
            nlohmann::json mi = {{"context_window", 4096}};
            const auto enriched = discover(listing, mi);
            r.check(!has_label(enriched.labels, "vision"),
                    "merge: enrichment keeps the listing-only vision decision");
            r.check(enriched.input_modalities.size() == 1 &&
                        enriched.input_modalities[0] == "text",
                    "merge: enrichment keeps the listing-only stored input modalities");
        }

        // 24. The effective reasoning decision governs the label as well as
        //     the tiers: a listing reasoning:false beats parameter metadata
        //     plus a model-info reasoning object.
        {
            nlohmann::json listing = {
                {"id", "neg-reason-params"}, {"supports_chat", true},
                {"reasoning", false},
                {"supported_parameters", nlohmann::json::array({"reasoning"})}};
            nlohmann::json mi = {{"reasoning",
                                   {{"supported_efforts", nlohmann::json::array({"low"})}}}};
            const auto info = discover(listing, mi);
            r.check(info.reasoning_effort_levels.empty(),
                    "merge: the listing reasoning:false clears tiers from a reasoning object");
            r.check(!has_label(info.labels, "reasoning"),
                    "merge: the listing reasoning:false suppresses the label parameter metadata adds");
        }

        // 25. An explicitly empty model-info input list is a decision, not an
        //     absence: it beats the listing's architecture input list, replaces
        //     it, and fabricates nothing.
        {
            nlohmann::json listing = {
                {"id", "arch-empty-mi"}, {"supports_chat", true},
                {"architecture", {{"input_modalities", nlohmann::json::array({"text", "image"})}}}};
            r.check(has_label(discover(listing, nlohmann::json()).labels, "vision"),
                    "merge: without model-info the architecture input list implies vision");
            nlohmann::json mi = {{"input_modalities", nlohmann::json::array()}};
            const auto info = discover(listing, mi);
            r.check(!has_label(info.labels, "vision"),
                    "merge: an explicitly empty model-info input list beats the listing's");
            r.check(info.input_modalities.empty(),
                    "merge: an explicitly empty input list fabricates no input modalities");
        }
        {
            nlohmann::json listing = {
                {"id", "empty-replaces"}, {"supports_chat", true},
                {"input_modalities", nlohmann::json::array({"text", "image"})}};
            nlohmann::json mi = {{"input_modalities", nlohmann::json::array()}};
            const auto info = discover(listing, mi);
            r.check(!has_label(info.labels, "vision"),
                    "merge: an explicitly empty model-info input list replaces the listing's");
            r.check(info.input_modalities.empty(),
                    "merge: an explicitly empty model-info input list strips the stored input");
        }

        // 26. Non-boolean model-info metadata must not erase the listing's
        //     boolean decision: a reasoning object keeps its tiers parseable
        //     while the listing's reasoning:false governs, and a string tools
        //     flag cannot resurrect what the listing declared off.
        {
            nlohmann::json listing = {
                {"id", "bool-vs-object"}, {"supports_chat", true},
                {"reasoning", false},
                {"reasoning_effort_levels", nlohmann::json::array({"low", "high"})}};
            nlohmann::json mi = {{"reasoning",
                                   {{"supported_efforts", nlohmann::json::array({"low"})}}}};
            const auto info = discover(listing, mi);
            r.check(!has_label(info.labels, "reasoning"),
                    "merge: the listing reasoning:false governs over a model-info reasoning object");
            r.check(info.reasoning_effort_levels.empty(),
                    "merge: the listing reasoning:false clears the object's tiers");
        }
        {
            nlohmann::json listing = {
                {"id", "bool-vs-string"}, {"supports_chat", true},
                {"supports_tools", false},
                {"supported_parameters", nlohmann::json::array({"tools"})}};
            nlohmann::json mi = {{"supports_tools", "unknown"}};
            const auto info = discover(listing, mi);
            r.check(!has_label(info.labels, "tool-calling"),
                    "merge: a string model-info flag cannot resurrect a listing tools:false");
        }
        {
            nlohmann::json listing = {{"id", "bool-kept"}, {"supports_chat", true},
                                      {"supports_vision", true}};
            nlohmann::json mi = {{"vision", "maybe"}};
            r.check(has_label(discover(listing, mi).labels, "vision"),
                    "merge: the listing's boolean decision survives a string model-info flag");
        }

        // 27. An explicitly reported (possibly empty) input array is the
        //     provider's decision: it is preserved through enrichment and the
        //     vision-derived default never fires over it.
        {
            nlohmann::json listing = {
                {"id", "empty-listing-array"}, {"supports_chat", true},
                {"input_modalities", nlohmann::json::array()}};
            nlohmann::json mi = {{"context_window", 4096}};
            const auto info = discover(listing, mi);
            r.check(!has_label(info.labels, "vision"),
                    "merge: enrichment keeps an explicitly empty listing input array decisive");
            r.check(info.input_modalities.empty(),
                    "merge: an explicitly empty listing input array is restored, not erased");
        }
        {
            nlohmann::json listing = {{"id", "vision-empty-array"}, {"supports_chat", true},
                                      {"supports_vision", true}};
            nlohmann::json mi = {{"input_modalities", nlohmann::json::array()}};
            const auto info = discover(listing, mi);
            r.check(has_label(info.labels, "vision"),
                    "merge: an explicit vision flag keeps the label over an empty model-info list");
            r.check(info.input_modalities.empty(),
                    "merge: an explicit vision flag synthesizes nothing over a reported list");
        }

        // 28. Cross-source limit precedence mirrors the within-source rule:
        //     only an explicit context key overrides the other source; the
        //     max_model_len fallback stays a fallback.
        {
            nlohmann::json listing = {{"id", "ctx-vs-mml"}, {"supports_chat", true},
                                      {"context_length", 32768}};
            nlohmann::json mi = {{"max_model_len", 4096}};
            r.check(discover(listing, mi).max_context_window == 32768,
                    "merge: a model-info max_model_len never beats a listing context_length");
        }
        {
            nlohmann::json listing = {{"id", "mml-vs-mml"}, {"supports_chat", true},
                                      {"max_model_len", 1048576}};
            nlohmann::json mi = {{"max_model_len", 524288}};
            r.check(discover(listing, mi).max_context_window == 524288,
                    "merge: with no explicit window anywhere, the model-info fallback wins");
        }

        // 29. The fallback tiers keep their order across sources: a listing
        //     max_model_len outranks a model-info input budget, and a
        //     model-info max_model_len outranks a listing budget.
        {
            nlohmann::json listing = {{"id", "mml-vs-budget"}, {"supports_chat", true},
                                      {"max_model_len", 131072}};
            nlohmann::json mi = {{"max_input_tokens", 100000}};
            r.check(discover(listing, mi).max_context_window == 131072,
                    "merge: a model-info input budget never beats a listing max_model_len");
        }
        {
            nlohmann::json listing = {{"id", "budget-vs-mml"}, {"supports_chat", true},
                                      {"max_input_tokens", 100000}};
            nlohmann::json mi = {{"max_model_len", 131072}};
            r.check(discover(listing, mi).max_context_window == 131072,
                    "merge: a model-info max_model_len outranks a listing input budget");
        }

        // 30. An explicitly reported higher-priority empty array stops the
        //     modality fallback: within one entry, an empty architecture
        //     list wins over that entry's own top-level list.
        {
            nlohmann::json listing = {{"id", "empty-arch"}, {"supports_chat", true}};
            nlohmann::json mi = {{"architecture", {{"input_modalities", nlohmann::json::array()}}},
                                 {"input_modalities", nlohmann::json::array({"text", "image"})}};
            const auto info = discover(listing, mi);
            r.check(!has_label(info.labels, "vision"),
                    "merge: an explicit empty architecture list stops the top-level fallback");
            r.check(info.input_modalities.empty(),
                    "merge: the explicit empty architecture list is stored");
        }

        // 31. Reasoning evidence is read from supported_openai_params too,
        //     and its bare presence suppresses the ID fallback exactly like
        //     supported_parameters does.
        {
            nlohmann::json listing = {{"id", "openai-reasoning"}, {"supports_chat", true},
                                      {"supported_openai_params", nlohmann::json::array({"reasoning"})}};
            r.check(has_label(discover(listing, nlohmann::json()).labels, "reasoning"),
                    "merge: supported_openai_params reasoning implies the reasoning label");
        }
        {
            nlohmann::json listing = {{"id", "openai-include"}, {"supports_chat", true},
                                      {"supported_openai_params", nlohmann::json::array({"include_reasoning"})}};
            r.check(has_label(discover(listing, nlohmann::json()).labels, "reasoning"),
                    "merge: supported_openai_params include_reasoning implies the reasoning label");
        }
        {
            nlohmann::json listing = {{"id", "o1-openai-params"}, {"supports_chat", true},
                                      {"supported_openai_params", nlohmann::json::array({"temperature"})}};
            r.check(!has_label(discover(listing, nlohmann::json()).labels, "reasoning"),
                    "merge: openai parameter metadata suppresses the o1 reasoning inference");
        }

        // 32. Round-trip: one lemonade configured as an OpenAI-compatible
        //     provider of another. The entries below are shaped like what
        //     /v1/models emits (capabilities object, top-level modality
        //     arrays, no supported_parameters, no supports_chat — chat-ness
        //     re-derives from the id), so discovery must keep the
        //     capabilities the emission carries instead of degrading to
        //     ID-pattern inference.
        {
            nlohmann::json listing = {
                {"id", "gpt-4o-2024-11-20"},
                {"capabilities", {{"reasoning", false}, {"tool_calling", true},
                                  {"vision", true}, {"temperature", true}}},
                {"input_modalities", nlohmann::json::array({"text", "image"})},
                {"output_modalities", nlohmann::json::array({"text"})}};
            const auto info = discover(listing, nlohmann::json());
            r.check(has_label(info.labels, "vision"),
                    "round-trip: capabilities.vision survives the object format");
            r.check(has_label(info.labels, "tool-calling"),
                    "round-trip: capabilities.tool_calling survives the object format");
            r.check(!has_label(info.labels, "reasoning"),
                    "round-trip: capabilities.reasoning:false stays off for gpt-4o");
            r.check(info.supports_temperature.has_value() && *info.supports_temperature,
                    "round-trip: capabilities.temperature:true is read back");
            r.check(info.input_modalities.size() == 2 &&
                        info.input_modalities[0] == "text" && info.input_modalities[1] == "image",
                    "round-trip: emitted input modalities are preserved");
        }
        {
            // An emitted explicit false is authoritative: the gpt-4o id must
            // not re-infer vision or tools the first hop said are absent.
            nlohmann::json listing = {
                {"id", "gpt-4o-mini-text-only"},
                {"capabilities", {{"reasoning", false}, {"tool_calling", false},
                                  {"vision", false}, {"temperature", false}}}};
            const auto info = discover(listing, nlohmann::json());
            r.check(!has_label(info.labels, "vision") && !has_label(info.labels, "tool-calling") &&
                        !has_label(info.labels, "reasoning"),
                    "round-trip: explicit false in the object suppresses ID inference");
            r.check(info.supports_temperature.has_value() && !*info.supports_temperature,
                    "round-trip: capabilities.temperature:false stays reported-false");
        }
        {
            // Effort tiers imply reasoning without an explicit reasoning flag.
            nlohmann::json listing = {
                {"id", "qwen-reasoner"},
                {"capabilities", {{"reasoning", true},
                                  {"effort_tiers", nlohmann::json::array({"low", "high"})}}}};
            const auto info = discover(listing, nlohmann::json());
            r.check(has_label(info.labels, "reasoning"),
                    "round-trip: capabilities.reasoning implies the reasoning label");
            r.check(info.reasoning_effort_levels.size() == 2 &&
                        info.reasoning_effort_levels[0] == "low" &&
                        info.reasoning_effort_levels[1] == "high",
                    "round-trip: capabilities.effort_tiers are read back");
        }
        {
            // effort_tiers alone (no reasoning boolean) are positive evidence.
            nlohmann::json listing = {
                {"id", "tiers-only"},
                {"capabilities", {{"effort_tiers", nlohmann::json::array({"minimal", "high"})}}}};
            r.check(has_label(discover(listing, nlohmann::json()).labels, "reasoning"),
                    "round-trip: effort_tiers alone imply the reasoning label");
        }
        {
            // Existing array-based providers must keep working unchanged.
            nlohmann::json listing = {
                {"id", "array-provider-model"}, {"supports_chat", true},
                {"capabilities", nlohmann::json::array({"function_calling"})}};
            r.check(has_label(discover(listing, nlohmann::json()).labels, "tool-calling"),
                    "round-trip: array-format capabilities still read as tool-calling");
        }
        {
            // An explicit nested reasoning false is a structured decision:
            // the reasoning ID patterns must not override it.
            nlohmann::json listing = {
                {"id", "o3-mini-reasoner"},
                {"capabilities", {{"reasoning", false}, {"temperature", true}}}};
            const auto info = discover(listing, nlohmann::json());
            r.check(!has_label(info.labels, "reasoning"),
                    "round-trip: nested reasoning:false beats the o3 ID pattern");
            r.check(info.supports_temperature.has_value() && *info.supports_temperature,
                    "round-trip: nested temperature survives beside the reasoning decision");
        }
        {
            // Without a reasoning decision the ID patterns still fire.
            nlohmann::json listing = {
                {"id", "o3-mini-reasoner"},
                {"capabilities", {{"tool_calling", true}}}};
            r.check(has_label(discover(listing, nlohmann::json()).labels, "reasoning"),
                    "round-trip: no nested reasoning decision keeps the ID inference");
        }
        {
            // A nested reasoning false clears the tiers it sits beside, as a
            // top-level supports_reasoning:false does; true or undecided
            // preserves them.
            nlohmann::json listing = {
                {"id", "plain"},
                {"capabilities", {{"reasoning", false},
                                  {"effort_tiers", nlohmann::json::array({"low"})}}}};
            const auto info = discover(listing, nlohmann::json());
            r.check(!has_label(info.labels, "reasoning"),
                    "round-trip: nested reasoning:false clears the tiers' label");
            r.check(info.reasoning_effort_levels.empty(),
                    "round-trip: nested reasoning:false clears the tier list");
        }
        {
            nlohmann::json listing = {
                {"id", "plain"},
                {"capabilities", {{"reasoning", true},
                                  {"effort_tiers", nlohmann::json::array({"low"})}}}};
            const auto info = discover(listing, nlohmann::json());
            r.check(has_label(info.labels, "reasoning") &&
                        info.reasoning_effort_levels.size() == 1,
                    "round-trip: nested reasoning:true keeps the tiers");
        }
        {
            // Model-info decides per source across equivalent spellings: a
            // nested tool_calling:false overrides a listing top-level true,
            // and a nested true overrides a listing false.
            nlohmann::json listing = {
                {"id", "cross-source"}, {"supports_chat", true}, {"supports_tools", true}};
            nlohmann::json mi = {{"capabilities", {{"tool_calling", false}}}};
            r.check(!has_label(discover(listing, mi).labels, "tool-calling"),
                    "round-trip: model-info nested tool_calling:false overrides the listing flag");
        }
        {
            nlohmann::json listing = {
                {"id", "cross-source"}, {"supports_chat", true}, {"supports_tools", false}};
            nlohmann::json mi = {{"capabilities", {{"tool_calling", true}}}};
            r.check(has_label(discover(listing, mi).labels, "tool-calling"),
                    "round-trip: model-info nested tool_calling:true overrides the listing flag");
        }
        {
            // An explicitly reported empty input list stays reported (with
            // the vision label intact) so the serializer can carry the []
            // decision instead of letting the next hop derive from vision.
            nlohmann::json listing = {
                {"id", "explicit-empty"}, {"supports_chat", true},
                {"supports_vision", true},
                {"input_modalities", nlohmann::json::array()}};
            const auto info = discover(listing, nlohmann::json());
            r.check(has_label(info.labels, "vision"),
                    "round-trip: vision label survives an explicit empty input list");
            r.check(info.input_modalities.empty() && info.input_modalities_reported,
                    "round-trip: the explicit empty input list stays reported");
        }
        {
            // Temperature is resolved per source first, then across sources:
            // a listing parameter list can neither confirm nor refute a
            // model-info nested temperature decision, and vice versa.
            nlohmann::json listing = {
                {"id", "temp-precedence"}, {"supports_chat", true},
                {"supported_parameters", nlohmann::json::array({"temperature"})}};
            nlohmann::json mi = {{"capabilities", {{"temperature", false}}}};
            const auto denied = discover(listing, mi);
            r.check(denied.supports_temperature.has_value() && !*denied.supports_temperature,
                    "round-trip: model-info nested temperature:false beats a listing parameter list");
        }
        {
            // A model-info parameter list that merely does not mention
            // temperature is not an explicit negative: with no nested
            // decision in either source, the merged legacy lists decide as
            // before, so a listing positive survives.
            nlohmann::json listing = {
                {"id", "temp-precedence-2"}, {"supports_chat", true},
                {"supported_parameters", nlohmann::json::array({"temperature"})}};
            nlohmann::json mi = {
                {"supported_openai_params", nlohmann::json::array({"max_tokens"})}};
            const auto info = discover(listing, mi);
            r.check(info.supports_temperature.has_value() && *info.supports_temperature,
                    "round-trip: a model-info list without temperature does not negate a listing positive");
        }
        {
            // An explicit nested decision takes precedence over the other
            // source's parameter list.
            nlohmann::json listing = {
                {"id", "temp-precedence-3"}, {"supports_chat", true},
                {"capabilities", {{"temperature", false}}}};
            nlohmann::json mi = {
                {"supported_openai_params", nlohmann::json::array({"temperature"})}};
            const auto info2 = discover(listing, mi);
            r.check(info2.supports_temperature.has_value() && !*info2.supports_temperature,
                    "round-trip: an explicit nested temperature:false stands over a model-info list");
        }
        {
            // Non-boolean model-info enrichment must not stop the listing's
            // own decision from governing the merged view.
            nlohmann::json listing = {
                {"id", "restore-false"}, {"supports_chat", true},
                {"supports_tools", false}};
            nlohmann::json mi = {
                {"supported_parameters", nlohmann::json::array({"temperature"})}};
            const auto info = discover(listing, mi);
            r.check(!has_label(info.labels, "tool-calling"),
                    "round-trip: non-boolean enrichment keeps the listing's tools decision off");
        }
        {
            nlohmann::json listing = {
                {"id", "restore-true"}, {"supports_chat", true},
                {"supports_tools", true}};
            nlohmann::json mi = {
                {"supported_parameters", nlohmann::json::array({"temperature"})}};
            const auto info = discover(listing, mi);
            r.check(has_label(info.labels, "tool-calling"),
                    "round-trip: non-boolean enrichment keeps the listing's tools decision on");
        }
        {
            // A model-info capabilities object replaces a listing
            // capabilities array in the overlay: the array's string evidence
            // must survive the replacement (stashed beside the object).
            nlohmann::json listing = {
                {"id", "array-vs-object"}, {"supports_chat", true},
                {"capabilities", nlohmann::json::array({"tools"})}};
            nlohmann::json mi = {{"capabilities", {{"temperature", true}}}};
            const auto info = discover(listing, mi);
            r.check(has_label(info.labels, "tool-calling"),
                    "round-trip: listing array evidence survives a model-info object overlay");
            r.check(info.supports_temperature.has_value() && *info.supports_temperature,
                    "round-trip: the overlay object's nested values stay readable");
        }
        {
            // An explicit decision still outranks the stashed array
            // evidence.
            nlohmann::json listing = {
                {"id", "array-vs-object-2"}, {"supports_chat", true},
                {"capabilities", nlohmann::json::array({"tools"})}};
            nlohmann::json mi = {{"capabilities", {{"tool_calling", false}}}};
            r.check(!has_label(discover(listing, mi).labels, "tool-calling"),
                    "round-trip: the model-info tool decision outranks the listing array");
        }
        {
            // Array-to-array keeps its own precedence: the model-info
            // array replaces the listing's, and the listing's tools
            // evidence does not leak back in.
            nlohmann::json listing = {
                {"id", "array-vs-array"}, {"supports_chat", true},
                {"capabilities", nlohmann::json::array({"chat", "tools"})}};
            nlohmann::json mi = {{"capabilities", nlohmann::json::array({"chat"})}};
            r.check(!has_label(discover(listing, mi).labels, "tool-calling"),
                    "round-trip: a model-info array replaces the listing array without restoring its evidence");
        }
        {
            // The saved array never travels through provider JSON: a
            // provider-supplied capabilities_listed key is ignored, with
            // or without a model-info object overlay.
            nlohmann::json listing = {
                {"id", "smuggled"}, {"supports_chat", true},
                {"capabilities_listed", nlohmann::json::array({"tools"})}};
            r.check(!has_label(discover(listing, nlohmann::json()).labels, "tool-calling"),
                    "round-trip: a provider-supplied capabilities_listed key is ignored");
            nlohmann::json mi = {{"capabilities", {{"temperature", true}}}};
            r.check(!has_label(discover(listing, mi).labels, "tool-calling"),
                    "round-trip: the smuggled key stays ignored under an object overlay too");
        }
        {
            // Tier evidence is the parsed result: a raw list of
            // unrecognized names is not reasoning evidence.
            nlohmann::json listing = {
                {"id", "bogus-tiers"},
                {"capabilities", {{"effort_tiers", nlohmann::json::array({"bogus"})}}}};
            const auto info = discover(listing, nlohmann::json());
            r.check(!has_label(info.labels, "reasoning"),
                    "round-trip: only unrecognized tiers do not imply reasoning");
            r.check(info.reasoning_effort_levels.empty(),
                    "round-trip: unrecognized tiers parse to none");
        }
        {
            // Object-form suppression is capability-specific: a partial
            // object with no vision/tools decision leaves ID inference
            // available for those capabilities.
            nlohmann::json listing = {
                {"id", "gpt-4o"}, {"supports_chat", true},
                {"capabilities", {{"temperature", true}}}};
            const auto info = discover(listing, nlohmann::json());
            r.check(has_label(info.labels, "vision"),
                    "round-trip: a partial object leaves vision ID inference available");
            r.check(has_label(info.labels, "tool-calling"),
                    "round-trip: a partial object leaves tools ID inference available");
            r.check(!has_label(info.labels, "reasoning"),
                    "round-trip: gpt-4o has no reasoning signal or ID pattern");
        }
        {
            // When the overlay replaces a listing capabilities array with a
            // partial object, the entry was array-form before the overlay, so
            // the legacy presence suppression carries through it exactly as
            // the merge base had it.
            nlohmann::json listing = {
                {"id", "gpt-4o"}, {"supports_chat", true},
                {"capabilities", nlohmann::json::array({"chat"})}};
            nlohmann::json mi = {{"capabilities", {{"temperature", true}}}};
            const auto info = discover(listing, mi);
            r.check(!has_label(info.labels, "vision"),
                    "round-trip: an array-to-object overlay keeps vision inference suppressed");
            r.check(!has_label(info.labels, "tool-calling"),
                    "round-trip: an array-to-object overlay keeps tools inference suppressed");
        }
        {
            // An explicit false suppresses only its own capability.
            nlohmann::json listing = {
                {"id", "gpt-4o"}, {"supports_chat", true},
                {"capabilities", {{"vision", false}}}};
            const auto info = discover(listing, nlohmann::json());
            r.check(!has_label(info.labels, "vision"),
                    "round-trip: explicit vision:false still suppresses vision inference");
            r.check(has_label(info.labels, "tool-calling"),
                    "round-trip: the same object leaves tools ID inference available");
        }
    }

    printf("\n=== %d passed, %d failed ===\n", r.passed, r.failed);
    return r.failed == 0 ? 0 : 1;
}
