// Unit tests for the CloudProviderRegistry per-provider config fields that
// describe how to reach a gateway. All must reproduce the previously
// hardcoded behavior when omitted, and an explicitly empty auth header prefix
// must stay distinct from "not provided" -- some gateways have no prefix.
//
// Checks use an explicit pass/fail counter (not assert()) so the test stays
// effective under the Release build the CI `default` preset uses, where
// -DNDEBUG would compile assert() to a no-op.

#include <cstdio>
#include <string>
#include <vector>

#include <lemon/cloud_provider_registry.h>

#include <nlohmann/json.hpp>

using lemon::CloudProviderRegistry;
using json = nlohmann::json;

struct TestResult {
    int passed = 0;
    int failed = 0;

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
    printf("=== CloudProviderRegistry config Unit Tests ===\n\n");

    {
        CloudProviderRegistry registry;
        registry.install("fireworks", "https://api.fireworks.ai/inference/v1");
        const auto header = registry.auth_header_for("fireworks");
        r.check(header.name == "Authorization",
                "install() with default options -> default header name Authorization");
        r.check(header.prefix == "Bearer ",
                "install() with default options -> default header prefix 'Bearer '");
    }

    {
        CloudProviderRegistry::InstallOptions options;
        options.auth_header_name = "X-Api-Key";
        options.auth_header_prefix = "";

        CloudProviderRegistry registry;
        registry.install("acme", "https://gateway.example.com/v1", options);
        const auto header = registry.auth_header_for("acme");
        r.check(header.name == "X-Api-Key",
                "install() with explicit header name -> stored verbatim");
        r.check(header.prefix.empty(),
                "install() with explicit empty prefix -> stored as empty, not defaulted");
    }

    {
        // Round-trip through to_config_array() / load_from_config(), the path
        // used to persist and reload config.json across a server restart.
        CloudProviderRegistry::InstallOptions options;
        options.auth_header_name = "X-Api-Key";
        options.auth_header_prefix = "";

        CloudProviderRegistry registry;
        registry.install("acme", "https://gateway.example.com/v1", options);

        CloudProviderRegistry reloaded;
        reloaded.load_from_config(registry.to_config_array());
        const auto header = reloaded.auth_header_for("acme");
        r.check(header.name == "X-Api-Key",
                "round-trip through config array -> header name preserved");
        r.check(header.prefix.empty(),
                "round-trip through config array -> empty prefix preserved");
    }

    {
        // A default-configured provider must not gain new keys in config.json,
        // so upgrading lemonade leaves an existing file byte-identical.
        CloudProviderRegistry registry;
        registry.install("fireworks", "https://api.fireworks.ai/inference/v1");
        const json array = registry.to_config_array();
        r.check(array.size() == 1 && !array[0].contains("auth_header_name") &&
                    !array[0].contains("auth_header_prefix"),
                "default auth header is omitted from the serialized config");
    }

    {
        // An old config.json written before these fields existed has no
        // auth_header_* keys at all -- must fall back to the previously
        // hardcoded Bearer behavior, not an empty header.
        CloudProviderRegistry registry;
        json legacy_array = json::array({
            {{"name", "openai"}, {"base_url", "https://api.openai.com/v1"}}
        });
        registry.load_from_config(legacy_array);
        const auto header = registry.auth_header_for("openai");
        r.check(header.name == "Authorization",
                "legacy config entry missing header fields -> defaults to Authorization");
        r.check(header.prefix == "Bearer ",
                "legacy config entry missing header fields -> defaults to 'Bearer '");
    }

    {
        CloudProviderRegistry registry;
        const auto header = registry.auth_header_for("not-installed");
        r.check(header.name == "Authorization" && header.prefix == "Bearer ",
                "auth_header_for() on unknown provider -> default header");
    }

    {
        // Re-installing with identical options reports "unchanged" so callers
        // can skip a config write; changing only the header must report a change.
        CloudProviderRegistry::InstallOptions options;
        options.auth_header_name = "X-Api-Key";
        options.auth_header_prefix = "";

        CloudProviderRegistry registry;
        registry.install("acme", "https://gateway.example.com/v1", options);
        r.check(!registry.install("acme", "https://gateway.example.com/v1", options),
                "re-install with identical options -> reports no change");

        options.auth_header_name = "X-Other-Key";
        r.check(registry.install("acme", "https://gateway.example.com/v1", options),
                "re-install with a changed header name -> reports a change");
        r.check(registry.auth_header_for("acme").name == "X-Other-Key",
                "re-install with a changed header name -> new value stored");
    }

    {
        // The clobbering case: a re-install that doesn't repeat the auth flags
        // (the desktop add-provider form, or a base-url-only CLI re-install)
        // must leave the configured header alone rather than resetting it to
        // Authorization/Bearer and silently 401ing against the gateway.
        CloudProviderRegistry::InstallOptions options;
        options.auth_header_name = "X-Api-Key";
        options.auth_header_prefix = "";
        options.allow_insecure_http = true;

        CloudProviderRegistry registry;
        registry.install("acme", "http://gateway.example.com/v1", options);

        r.check(registry.install("acme", "http://gateway.example.com/v2"),
                "re-install with only a new base_url -> reports a change");
        const auto header = registry.auth_header_for("acme");
        r.check(header.name == "X-Api-Key" && header.prefix.empty(),
                "re-install without auth options -> custom header preserved");
        r.check(registry.allow_insecure_http_for("acme"),
                "re-install without allow_insecure_http -> flag preserved");
        r.check(registry.base_url_for("acme") == "http://gateway.example.com/v2",
                "re-install without auth options -> base_url still updated");
    }

    {
        // Header values reach libcurl as a header line, so anything that could
        // terminate that line or blank out the name has to be refused at the
        // boundary rather than sanitized on the way out.
        r.check(CloudProviderRegistry::validate_auth_header_name("X-Api-Key").empty(),
                "validate_auth_header_name() accepts a token");
        r.check(!CloudProviderRegistry::validate_auth_header_name("").empty(),
                "validate_auth_header_name() rejects empty");
        r.check(!CloudProviderRegistry::validate_auth_header_name("X-Api-Key\r\nX: y").empty(),
                "validate_auth_header_name() rejects CRLF injection");
        r.check(!CloudProviderRegistry::validate_auth_header_name("X Api Key").empty(),
                "validate_auth_header_name() rejects spaces");
        r.check(!CloudProviderRegistry::validate_auth_header_name("X:Api").empty(),
                "validate_auth_header_name() rejects a colon");

        r.check(CloudProviderRegistry::validate_auth_header_prefix("Bearer ").empty(),
                "validate_auth_header_prefix() accepts the default");
        r.check(CloudProviderRegistry::validate_auth_header_prefix("").empty(),
                "validate_auth_header_prefix() accepts empty");
        r.check(!CloudProviderRegistry::validate_auth_header_prefix("a\r\nX: y").empty(),
                "validate_auth_header_prefix() rejects CRLF injection");
        r.check(!CloudProviderRegistry::validate_auth_header_prefix("a\nb").empty(),
                "validate_auth_header_prefix() rejects a bare newline");
    }

    {
        // config.json is hand-editable, so a malformed value on disk must fall
        // back to the default instead of reaching curl.
        CloudProviderRegistry registry;
        registry.load_from_config(json::array({
            {{"name", "acme"},
             {"base_url", "https://gateway.example.com/v1"},
             {"auth_header_name", "X-Bad\r\nInjected: 1"},
             {"auth_header_prefix", "Bad\r\n"}}
        }));
        const auto header = registry.auth_header_for("acme");
        r.check(header.name == "Authorization" && header.prefix == "Bearer ",
                "load_from_config() rejects injected header values -> defaults");
    }

    {
        // The insecure-http opt-in path must not disturb the auth header: it
        // is a separate setter precisely so a partial update cannot silently
        // reset unrelated fields back to their defaults.
        CloudProviderRegistry::InstallOptions options;
        options.auth_header_name = "X-Api-Key";
        options.auth_header_prefix = "";

        CloudProviderRegistry registry;
        registry.install("acme", "http://gateway.example.com/v1", options);
        r.check(registry.set_allow_insecure_http("acme", true),
                "set_allow_insecure_http() on an installed provider -> true");
        r.check(registry.allow_insecure_http_for("acme"),
                "set_allow_insecure_http() -> flag is set");

        const auto header = registry.auth_header_for("acme");
        r.check(header.name == "X-Api-Key" && header.prefix.empty(),
                "set_allow_insecure_http() preserves the custom auth header");
        r.check(!registry.set_allow_insecure_http("not-installed", true),
                "set_allow_insecure_http() on unknown provider -> false");
    }

    {
        r.check(CloudProviderRegistry::validate_wire_format("openai").empty(),
                "validate_wire_format() accepts openai");
        r.check(CloudProviderRegistry::validate_wire_format("anthropic").empty(),
                "validate_wire_format() accepts anthropic");
        r.check(!CloudProviderRegistry::validate_wire_format("ollama").empty(),
                "validate_wire_format() rejects an unknown format");
        r.check(!CloudProviderRegistry::validate_wire_format("").empty(),
                "validate_wire_format() rejects an empty format");
    }

    {
        CloudProviderRegistry registry;
        registry.install("acme", "https://gateway.example.com/v1");
        r.check(registry.wire_format_for("acme") == "openai",
                "wire_format defaults to openai");
        r.check(registry.wire_format_for("not-installed") == "openai",
                "wire_format_for() on unknown provider -> openai");
        r.check(!registry.to_config_array()[0].contains("wire_format"),
                "default wire_format is omitted from the serialized config");
    }

    {
        CloudProviderRegistry::InstallOptions options;
        options.wire_format = "anthropic";

        CloudProviderRegistry registry;
        registry.install("acme", "https://gateway.example.com/v1", options);
        r.check(!registry.install("acme", "https://gateway.example.com/v1", options),
                "re-install with an identical wire_format -> reports no change");

        CloudProviderRegistry reloaded;
        reloaded.load_from_config(registry.to_config_array());
        r.check(reloaded.wire_format_for("acme") == "anthropic",
                "non-default wire_format round-trips through the config");
    }

    {
        // Same clobbering case as the auth header, and worse in effect: a
        // re-install that drops back to "openai" stops /v1/messages relaying
        // and starts /v1/chat/completions forwarding an OpenAI-shaped body to
        // a provider that doesn't serve one.
        CloudProviderRegistry::InstallOptions options;
        options.wire_format = "anthropic";
        options.auth_header_name = "x-api-key";
        options.auth_header_prefix = "";

        CloudProviderRegistry registry;
        registry.install("acme", "https://gateway.example.com/v1", options);

        r.check(registry.install("acme", "https://gateway.example.com/v2"),
                "re-install with only a new base_url -> reports a change");
        r.check(registry.wire_format_for("acme") == "anthropic",
                "re-install without wire_format -> anthropic preserved");
        r.check(registry.base_url_for("acme") == "https://gateway.example.com/v2",
                "re-install without wire_format -> base_url still updated");

        CloudProviderRegistry::InstallOptions to_openai;
        to_openai.wire_format = "openai";
        r.check(registry.install("acme", "https://gateway.example.com/v2", to_openai),
                "re-install with an explicit wire_format -> reports a change");
        r.check(registry.wire_format_for("acme") == "openai",
                "re-install with an explicit wire_format -> new value stored");
    }

    {
        // An unrecognized persisted value would leave the provider
        // undispatchable, so it must not survive a load.
        json bad_array = json::array({
            {{"name", "acme"}, {"base_url", "https://gateway.example.com/v1"},
             {"wire_format", "ollama"}}
        });
        CloudProviderRegistry registry;
        registry.load_from_config(bad_array);
        r.check(registry.wire_format_for("acme") == "openai",
                "invalid persisted wire_format falls back to openai");
    }

    {
        using Declared = CloudProviderRegistry::DeclaredModel;
        r.check(CloudProviderRegistry::validate_declared_checkpoint("xai.grok-4.3").empty(),
                "validate_declared_checkpoint() accepts a dotted id");
        r.check(CloudProviderRegistry::validate_declared_checkpoint("accounts/acme/models/kimi")
                    .empty(),
                "validate_declared_checkpoint() accepts a slashed id");
        r.check(!CloudProviderRegistry::validate_declared_checkpoint("").empty(),
                "validate_declared_checkpoint() rejects an empty id");
        r.check(!CloudProviderRegistry::validate_declared_checkpoint("gpt 4").empty(),
                "validate_declared_checkpoint() rejects whitespace");
        r.check(!CloudProviderRegistry::validate_declared_checkpoint("gpt\r\n4").empty(),
                "validate_declared_checkpoint() rejects control characters");
        r.check(!CloudProviderRegistry::validate_declared_checkpoint(std::string(257, 'a')).empty(),
                "validate_declared_checkpoint() rejects an id over 256 characters");
        r.check(CloudProviderRegistry::validate_declared_models({}).empty(),
                "validate_declared_models() accepts an empty list");
        r.check(CloudProviderRegistry::validate_declared_models(
                    {Declared{"a", {"vision", "tool-calling"}}, Declared{"b", {}}})
                    .empty(),
                "validate_declared_models() accepts labelled and unlabelled entries");
        r.check(!CloudProviderRegistry::validate_declared_models(
                     {Declared{"a", {}}, Declared{"b", {}}, Declared{"a", {"vision"}}})
                     .empty(),
                "validate_declared_models() rejects a repeated checkpoint");
        r.check(!CloudProviderRegistry::validate_declared_models(
                     std::vector<Declared>(CloudProviderRegistry::kMaxDeclaredModels + 1,
                                           Declared{"a", {}}))
                     .empty(),
                "validate_declared_models() rejects a list over the limit");
        r.check(!CloudProviderRegistry::validate_declared_models({Declared{"a", {""}}}).empty(),
                "validate_declared_models() rejects an empty label");
        r.check(!CloudProviderRegistry::validate_declared_models({Declared{"a", {"two words"}}})
                     .empty(),
                "validate_declared_models() rejects a label with whitespace");
        r.check(!CloudProviderRegistry::validate_declared_models(
                     {Declared{"a", {std::string(65, 'x')}}})
                     .empty(),
                "validate_declared_models() rejects a label over 64 characters");
        r.check(!CloudProviderRegistry::validate_declared_models(
                     {Declared{"a", std::vector<std::string>(
                                        CloudProviderRegistry::kMaxDeclaredLabels + 1, "x")}})
                     .empty(),
                "validate_declared_models() rejects more labels than the limit");
    }

    {
        // The install request is read strictly: nothing is dropped in silence.
        using Declared = CloudProviderRegistry::DeclaredModel;
        std::vector<Declared> parsed;
        r.check(CloudProviderRegistry::parse_declared_models(
                    json::parse(R"([{"checkpoint": "model-a"},
                                    {"checkpoint": "model-b",
                                     "labels": ["vision", "tool-calling", "vision"]}])"),
                    parsed)
                    .empty(),
                "parse_declared_models() accepts objects with a checkpoint");
        r.check(parsed == std::vector<Declared>{Declared{"model-a", {}},
                                                Declared{"model-b", {"vision", "tool-calling"}}},
                "parse_declared_models() keeps order and folds a repeated label");
        r.check(CloudProviderRegistry::parse_declared_models(json::array(), parsed).empty() &&
                    parsed.empty(),
                "parse_declared_models() accepts an empty array");
        r.check(!CloudProviderRegistry::parse_declared_models(json::parse(R"(["model-a"])"), parsed)
                     .empty(),
                "parse_declared_models() rejects a bare string entry");
        r.check(!CloudProviderRegistry::parse_declared_models(
                     json::parse(R"([{"labels": ["vision"]}])"), parsed)
                     .empty(),
                "parse_declared_models() rejects an entry without a checkpoint");
        r.check(!CloudProviderRegistry::parse_declared_models(
                     json::parse(R"([{"checkpoint": 7}])"), parsed)
                     .empty(),
                "parse_declared_models() rejects a checkpoint that is not a string");
        r.check(!CloudProviderRegistry::parse_declared_models(
                     json::parse(R"([{"checkpoint": "model-a", "recipe": "cloud"}])"), parsed)
                     .empty(),
                "parse_declared_models() rejects a field it does not act on");
        r.check(!CloudProviderRegistry::parse_declared_models(
                     json::parse(R"([{"checkpoint": "model-a", "labels": "vision"}])"), parsed)
                     .empty(),
                "parse_declared_models() rejects labels that are not an array");
        r.check(!CloudProviderRegistry::parse_declared_models(
                     json::parse(R"([{"checkpoint": "model-a", "labels": [1]}])"), parsed)
                     .empty(),
                "parse_declared_models() rejects a label that is not a string");
        r.check(!CloudProviderRegistry::parse_declared_models(
                     json::parse(R"([{"checkpoint": "model-a"}, {"checkpoint": "model-a"}])"),
                     parsed)
                     .empty(),
                "parse_declared_models() rejects a repeated checkpoint");
        r.check(!CloudProviderRegistry::parse_declared_models(json::parse(R"({})"), parsed).empty(),
                "parse_declared_models() rejects a value that is not an array");
        {
            json crowded = json::array();
            for (int i = 0; i < 20000; ++i) {
                crowded.push_back("label-" + std::to_string(i));
            }
            // Only reached by a parser that reads past the limit.
            crowded.push_back(7);
            const json request =
                json::array({json{{"checkpoint", "model-a"}, {"labels", crowded}}});
            r.check(CloudProviderRegistry::parse_declared_models(request, parsed) ==
                        "Model 'model-a' has more than " +
                            std::to_string(CloudProviderRegistry::kMaxDeclaredLabels) + " labels",
                    "parse_declared_models() stops reading labels at the limit");
        }
        {
            const json request = json::array(
                {json{{"checkpoint", "model-a"}, {"labels", json::array_t(5000, "vision")}}});
            r.check(CloudProviderRegistry::parse_declared_models(request, parsed).empty() &&
                        parsed.size() == 1 &&
                        parsed[0].labels == std::vector<std::string>{"vision"},
                    "parse_declared_models() still folds a label repeated past the limit");
        }

        r.check(CloudProviderRegistry::declared_models_to_json(
                    {Declared{"model-a", {}}, Declared{"model-b", {"vision"}}}) ==
                    json::parse(R"([{"checkpoint": "model-a"},
                                    {"checkpoint": "model-b", "labels": ["vision"]}])"),
                "declared_models_to_json() omits labels from an entry that has none");
    }

    {
        using Declared = CloudProviderRegistry::DeclaredModel;
        const std::vector<Declared> declared = {Declared{"model-b", {"vision"}},
                                                Declared{"model-a", {}}};
        CloudProviderRegistry registry;
        registry.install("acme", "https://gateway.example.com/v1");
        r.check(registry.declared_models_for("acme").empty(), "models default to none declared");
        r.check(registry.declared_models_for("not-installed").empty(),
                "declared_models_for() on unknown provider -> empty");
        r.check(!registry.to_config_array()[0].contains("declared_models"),
                "an empty declared list is omitted from the serialized config");

        CloudProviderRegistry::InstallOptions options;
        options.declared_models = declared;
        r.check(registry.install("acme", "https://gateway.example.com/v1", options),
                "install with declared models -> reports a change");
        r.check(!registry.install("acme", "https://gateway.example.com/v1", options),
                "re-install with identical declared models -> reports no change");
        r.check(registry.declared_models_for("acme") == declared,
                "declared models keep the order given");
        r.check(registry.to_config_array()[0]["declared_models"] ==
                    json::parse(R"([{"checkpoint": "model-b", "labels": ["vision"]},
                                    {"checkpoint": "model-a"}])"),
                "declared models are persisted as model definitions");

        CloudProviderRegistry reloaded;
        reloaded.load_from_config(registry.to_config_array());
        r.check(reloaded.declared_models_for("acme") == declared,
                "declared models round-trip through the config");

        CloudProviderRegistry::InstallOptions relabelled;
        relabelled.declared_models =
            std::vector<Declared>{Declared{"model-b", {}}, Declared{"model-a", {}}};
        r.check(registry.install("acme", "https://gateway.example.com/v1", relabelled),
                "re-install with other labels -> reports a change");
        options.declared_models = declared;
        registry.install("acme", "https://gateway.example.com/v1", options);

        r.check(!registry.install("acme", "https://gateway.example.com/v1"),
                "re-install without models -> reports no change");
        r.check(registry.declared_models_for("acme").size() == 2,
                "re-install without models -> declared list preserved");

        CloudProviderRegistry::InstallOptions cleared;
        cleared.declared_models = std::vector<Declared>{};
        r.check(registry.install("acme", "https://gateway.example.com/v1", cleared),
                "re-install with an empty list -> reports a change");
        r.check(registry.declared_models_for("acme").empty(),
                "re-install with an empty list -> declared list cleared");
    }

    {
        // config.json is hand-editable: one bad entry must not cost the rest.
        using Declared = CloudProviderRegistry::DeclaredModel;
        json mixed_array = json::parse(R"([
            {"name": "acme", "base_url": "https://gateway.example.com/v1",
             "declared_models": [
                {"checkpoint": "good-1", "labels": ["vision", "", 7, "has space", "vision"]},
                {"checkpoint": ""},
                7,
                "bare-string",
                {"labels": ["vision"]},
                {"checkpoint": "has space"},
                {"checkpoint": "good-1"},
                {"checkpoint": "good-2", "labels": "vision", "size": 3}
             ]}
        ])");
        CloudProviderRegistry registry;
        registry.load_from_config(mixed_array);
        r.check(registry.declared_models_for("acme") ==
                    std::vector<Declared>{Declared{"good-1", {"vision"}}, Declared{"good-2", {}}},
                "unusable persisted entries and labels are dropped individually");

        json not_array = json::array({
            {{"name", "acme"}, {"base_url", "https://gateway.example.com/v1"},
             {"declared_models", "good-1"}}
        });
        registry.load_from_config(not_array);
        r.check(registry.is_installed("acme") && registry.declared_models_for("acme").empty(),
                "a non-array persisted declared_models value is ignored, provider kept");
    }

    printf("\n=== %d passed, %d failed ===\n", r.passed, r.failed);
    return r.failed == 0 ? 0 : 1;
}
