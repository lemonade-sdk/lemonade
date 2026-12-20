#include "lemon/backends/cloud/cloud_server.h"
#include "lemon/backends/backend_registry.h"
#include "lemon/model_manager.h"
#include "lemon/cloud_provider_registry.h"
#include "lemon/error_types.h"
#include "lemon/runtime_config.h"
#include "lemon/streaming_proxy.h"
#include "lemon/utils/http_client.h"
#include "lemon/utils/json_utils.h"
#include "lemon/utils/session_utils.h"
#include <algorithm>
#include <cctype>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <curl/curl.h>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <string_view>
#include <utility>
#include <lemon/utils/aixlog.hpp>

namespace lemon {
namespace backends {

namespace {

// Cap for the optional /v1/model/info response, matching the fetched-catalog
// limit in configured_catalog.cpp: display-only metadata must not grow the
// server's peak memory, and exceeding the cap throws into the listing-only
// fallback.
constexpr std::size_t kMaxModelInfoBodyBytes = 8 * 1024 * 1024;

bool id_contains(const std::string& id, const std::string& needle) {
    return id.find(needle) != std::string::npos;
}

// Id-pattern fallback for /v1/models entries that don't publish capability
// metadata (notably OpenAI). Anything unmatched falls through to LLM.
ModelType infer_type(const std::string& id) {
    if (id_contains(id, "flux") || id_contains(id, "stable-diffusion") ||
        id_contains(id, "sdxl") || id_contains(id, "sd-") ||
        id_contains(id, "dall-e") || id_contains(id, "gpt-image") ||
        id_contains(id, "chatgpt-image") || id_contains(id, "sora")) {
        return ModelType::IMAGE;
    }
    if (id_contains(id, "tts")) {
        return ModelType::TTS;
    }
    if (id_contains(id, "whisper") || id_contains(id, "transcribe") ||
        id_contains(id, "realtime") || id_contains(id, "audio")) {
        return ModelType::TRANSCRIPTION;
    }
    if (id_contains(id, "rerank")) {
        return ModelType::RERANKING;
    }
    if (id_contains(id, "embed") || id_contains(id, "bge-") ||
        id_contains(id, "nomic-") || id_contains(id, "moderation")) {
        return ModelType::EMBEDDING;
    }
    return ModelType::LLM;
}

// Decide whether a /v1/models entry should be surfaced as a chat model.
// Trust provider capability metadata first, in priority order, falling back
// to infer_type(id) for bare responses:
//   1. supports_chat: bool       — Fireworks
//   2. capabilities: [string]    — generic
//   3. architecture.modality     — OpenRouter
//   4. type: string              — Together AI
bool is_chat_model(const json& m) {
    if (!m.is_object() || !m.contains("id") || !m["id"].is_string()) {
        return false;
    }

    // Output-shape veto: providers sometimes flag non-text generators with
    // supports_chat=true because they accept chat-shaped requests (Fireworks
    // does this for FLUMINA image-editing models — chat-shape input, image
    // output). Reject those before trusting supports_chat.
    if (m.contains("kind") && m["kind"].is_string()) {
        const std::string kind = m["kind"].get<std::string>();
        if (kind == "FLUMINA_BASE_MODEL" ||
            kind.find("IMAGE") != std::string::npos ||
            kind.find("AUDIO") != std::string::npos ||
            kind.find("VIDEO") != std::string::npos ||
            kind.find("EMBED") != std::string::npos) {
            return false;
        }
    }

    if (m.contains("supports_chat") && m["supports_chat"].is_boolean()) {
        return m["supports_chat"].get<bool>();
    }

    if (m.contains("capabilities") && m["capabilities"].is_array()) {
        for (const auto& cap : m["capabilities"]) {
            if (!cap.is_string()) continue;
            std::string s = cap.get<std::string>();
            if (s == "chat" || s == "chat.completions" || s == "completion") {
                return true;
            }
        }
        return false;
    }

    if (m.contains("architecture") && m["architecture"].is_object()) {
        const auto& arch = m["architecture"];
        if (arch.contains("modality") && arch["modality"].is_string()) {
            const std::string mod = arch["modality"].get<std::string>();
            // OpenRouter encodes modality as "<inputs>-><outputs>", e.g.
            // "text->text", "text+image->text", "text->image". Anything
            // that emits text from a chat-style call is fine; image/audio/
            // embedding outputs are not.
            return mod.find("->text") != std::string::npos;
        }
    }

    // Together AI doesn't use any of the fields above; it tags each model
    // with a "type" (chat / language / code / image / embedding / rerank /
    // moderation / audio). Trust it: text-generating types are chat/completion
    // capable, everything else is not.
    if (m.contains("type") && m["type"].is_string()) {
        const std::string t = m["type"].get<std::string>();
        if (t == "chat" || t == "language" || t == "code") return true;
        if (t == "image" || t == "embedding" || t == "rerank" ||
            t == "moderation" || t == "audio") return false;
    }

    return infer_type(m["id"].get<std::string>()) == ModelType::LLM;
}

std::vector<std::string> chat_labels() {
    return {"cloud", "chat"};
}

// Whether an entry makes an explicit boolean decision among `keys`:
// nullopt when none of the keys carries a boolean. Non-boolean values
// (null, strings) are not decisions and never count as an explicit false.
// Multiple booleans are OR'd, so one true among them decides "on".
std::optional<bool> explicit_flag(const json& m,
                                  std::initializer_list<const char*> keys) {
    if (!m.is_object()) return std::nullopt;
    bool saw = false;
    bool value = false;
    for (const char* key : keys) {
        auto it = m.find(key);
        if (it != m.end() && it->is_boolean()) {
            saw = true;
            value = it->get<bool>() || value;
        }
    }
    if (!saw) return std::nullopt;
    return value;
}

// An object-shaped capabilities block — the format lemonade's own
// /v1/models emission uses — carrying an explicit boolean for one
// capability. nullopt when the block is absent, an array, or the key is
// not a boolean, so non-decisions never read as an explicit false.
std::optional<bool> caps_boolean(const json& m, const char* key) {
    auto caps = m.find("capabilities");
    if (caps == m.end() || !caps->is_object()) return std::nullopt;
    auto it = caps->find(key);
    if (it == caps->end() || !it->is_boolean()) return std::nullopt;
    return it->get<bool>();
}

std::string to_lower(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return s;
}

// Canonical effort-tier vocabulary, matching the effort list the reasoning
// support filters to.
const std::vector<std::string> kEffortTiers = {
    "none", "minimal", "low", "medium", "high", "xhigh", "max", "ultra"};

// Whether the entry reports an input (or output) modality list in any shape
// parse_cloud_modalities reads: architecture.input_modalities/output_modalities,
// modalities.input/output, the legacy flat modalities array (input only), or
// top-level input_modalities/output_modalities.
bool reports_modality_list(const json& m, bool input) {
    if (!m.is_object()) return false;
    const char* top_key = input ? "input_modalities" : "output_modalities";
    if (m.contains(top_key) && m[top_key].is_array()) return true;
    if (input && m.contains("modalities") && m["modalities"].is_array()) return true;
    if (m.contains("modalities") && m["modalities"].is_object()) {
        const char* sub_key = input ? "input" : "output";
        if (m["modalities"].contains(sub_key) && m["modalities"][sub_key].is_array()) {
            return true;
        }
    }
    if (m.contains("architecture") && m["architecture"].is_object()) {
        const char* arch_key = input ? "input_modalities" : "output_modalities";
        if (m["architecture"].contains(arch_key) && m["architecture"][arch_key].is_array()) {
            return true;
        }
    }
    return false;
}

// The labels a provider's entry yields plus the explicit decisions behind
// them: the tri-state flags capability_labels resolved (any spelling),
// before array/ID evidence — evidence is not a decision, so an undecided
// capability stays nullopt and the serializer never fabricates a false.
struct CapabilitySignals {
    std::vector<std::string> labels;
    std::optional<bool> vision;
    std::optional<bool> tools;
    std::optional<bool> reasoning;
};

// Detect capability labels (vision / tool-calling / reasoning) from a
// provider's model entry, normalising the
// divergent fields providers use into lemonade's shared label vocabulary so
// cloud models gate inputs like local ones. When a signal is absent the
// capability defaults OFF — under-offering an input is safer than letting the
// client attach an image the provider rejects (the per-model override covers
// cases auto-detection can't).
CapabilitySignals capability_labels(const json& m, const json* listed_array) {
    CapabilitySignals signals;
    auto& labels = signals.labels;
    if (!m.is_object()) return signals;

    auto array_has = [](const json& arr, std::string_view needle) -> bool {
        if (!arr.is_array()) return false;
        for (const auto& e : arr) {
            if (!e.is_string()) continue;
            if (to_lower(e.get<std::string>()) == needle) return true;
        }
        return false;
    };

    // The input-modality evidence, resolved in the same precedence the stored
    // modalities use (parse_cloud_modalities), so the
    // vision label and the stored input vector can never disagree about which
    // array decided. Tri-state: nullopt when no input list is reported.
    std::optional<bool> input_decision;
    if (reports_modality_list(m, /*input=*/true)) {
        const auto resolved = CloudServer::parse_cloud_modalities(m).first;
        input_decision = std::find(resolved.begin(), resolved.end(), "image") !=
                         resolved.end();
    }

    // Vision: an explicit boolean flag decides; the resolved input list is
    // the next evidence — never an override of an explicit false.
    const json params = m.value("supported_parameters", json::array());
    const json caps = m.value("capabilities", json::array());
    const json openai_params = m.value("supported_openai_params", json::array());
    // Some providers report capabilities as a string array; lemonade's own
    // /v1/models emission as an object of per-capability booleans plus
    // effort_tiers. The object's booleans count as explicit decisions with
    // the same tri-state rule as the top-level flags, so an explicit false
    // on a re-served listing stands instead of degrading to ID-pattern
    // inference.
    std::optional<bool> vision_flag =
        explicit_flag(m, {"supports_image_input", "supports_vision", "vision"});
    if (!vision_flag.has_value()) vision_flag = caps_boolean(m, "vision");
    bool vision = vision_flag.value_or(input_decision.value_or(false));

    std::optional<bool> tools_flag = explicit_flag(
        m, {"supports_tools", "function_calling", "supports_function_calling"});
    if (!tools_flag.has_value()) tools_flag = caps_boolean(m, "tool_calling");
    // An overlay that replaced a listing capabilities array with a
    // model-info object passes that array out-of-band (never through
    // provider JSON); its string evidence counts until an explicit
    // decision decides.
    bool tools = tools_flag.value_or(
        array_has(params, "tools") || array_has(params, "tool_choice") ||
        array_has(caps, "tools") || array_has(caps, "function_calling") ||
        array_has(caps, "tool_calling") ||
        (listed_array != nullptr &&
         (array_has(*listed_array, "tools") ||
          array_has(*listed_array, "function_calling") ||
          array_has(*listed_array, "tool_calling"))) ||
        array_has(openai_params, "tools") || array_has(openai_params, "tool_choice"));

    std::optional<bool> reasoning_flag = explicit_flag(m, {"reasoning", "supports_reasoning"});
    if (!reasoning_flag.has_value()) reasoning_flag = caps_boolean(m, "reasoning");
    bool reasoning = reasoning_flag.value_or(
        array_has(params, "reasoning") || array_has(params, "include_reasoning") ||
        array_has(openai_params, "reasoning") ||
        array_has(openai_params, "include_reasoning"));
    // Positive evidence only, consulted when the explicit flags did not
    // decide: the effort sources the tier parser reads (per-tier flags,
    // flat and nested lists). The parsed result decides — a raw array of
    // unrecognized names is not evidence of reasoning support.
    if (!reasoning_flag.has_value() && !CloudServer::parse_cloud_reasoning_efforts(m).empty()) {
        reasoning = true;
    }

    // Id-pattern fallback, consulted only when the entry carries no structured
    // capability hints for the relevant capability, so an authoritative "false"
    // from a provider stands. Parameter metadata contributes positive evidence
    // only and its bare presence suppresses the fallback; modality containers
    // count as hints only when they speak about input (see the input decision
    // above for why an output-only object stays silent). A capabilities object
    // suppresses per capability — only when it decides that capability — while
    // an array (or any other shape) keeps the legacy presence rule. When the
    // overlay replaced a listing array with an object (listed_array set), the
    // entry was array-form before the overlay, so the legacy presence
    // suppression carries through it exactly as the merge base had it.
    const bool caps_is_object = caps.is_object();
    auto caps_decides = [&](const char* key) {
        if (listed_array != nullptr) return true;
        return caps_is_object ? caps_boolean(m, key).has_value()
                              : m.contains("capabilities");
    };
    const bool has_vision_meta = m.contains("supports_image_input") ||
                                 m.contains("supports_vision") || m.contains("vision") ||
                                 m.contains("input_modalities") || caps_decides("vision") ||
                                 reports_modality_list(m, /*input=*/true);
    const bool has_tools_meta = m.contains("supports_tools") ||
                                m.contains("function_calling") ||
                                m.contains("supports_function_calling") ||
                                caps_decides("tool_calling") ||
                                m.contains("supported_parameters") ||
                                m.contains("supported_openai_params");
    // A nested reasoning boolean is a structured decision: without counting
    // it here, an explicit capabilities.reasoning:false would be overridden
    // by the ID patterns below.
    const bool has_reasoning_meta = m.contains("reasoning") ||
                                    m.contains("supports_reasoning") ||
                                    m.contains("supported_parameters") ||
                                    m.contains("supported_openai_params") ||
                                    m.contains("reasoning_effort_levels") ||
                                    m.contains("supported_efforts") ||
                                    caps_boolean(m, "reasoning").has_value();
    if (m.contains("id") && m["id"].is_string()) {
        const std::string id = to_lower(m["id"].get<std::string>());
        if (!has_vision_meta) {
            if (id_contains(id, "gpt-4o") || id_contains(id, "gpt-4.1") ||
                id_contains(id, "gpt-5") || id_contains(id, "-vl") ||
                id_contains(id, "vision") || id_contains(id, "llava") ||
                id_contains(id, "pixtral")) {
                vision = true;
            }
        }
        if (!has_tools_meta) {
            if (id_contains(id, "gpt-4") || id_contains(id, "gpt-5") ||
                id_contains(id, "o1") || id_contains(id, "o3") || id_contains(id, "o4")) {
                tools = true;
            }
        }
        if (!has_reasoning_meta) {
            if (id_contains(id, "o1") || id_contains(id, "o3") || id_contains(id, "o4") ||
                id_contains(id, "reason") || id_contains(id, "-thinking")) {
                reasoning = true;
            }
        }
    }

    if (vision) labels.push_back("vision");
    if (tools) labels.push_back("tool-calling");
    if (reasoning) labels.push_back("reasoning");
    signals.vision = vision_flag;
    signals.tools = tools_flag;
    signals.reasoning = reasoning_flag;
    return signals;
}

} // namespace

// Normalise a model's pricing to USD per 1,000,000 tokens. Returns
// {input, output}; a component is -1 when the provider doesn't report it
// (or reports 0, which is ambiguous across providers and not worth showing).
//   OpenRouter: pricing.prompt / pricing.completion as USD-per-token strings.
//   Together:   pricing.input / pricing.output as USD-per-million numbers.
//   Fireworks:  no pricing field -> {-1, -1}.
// A price in another currency is dropped rather than shown or routed on as USD:
// Lemonade has no exchange rates.
std::pair<double, double> CloudServer::parse_cloud_cost(const json& m) {
    std::pair<double, double> cost{-1.0, -1.0};
    if (!m.contains("pricing") || !m["pricing"].is_object()) {
        return cost;
    }
    const auto& p = m["pricing"];
    if (p.contains("currency")) {
        const json& currency = p["currency"];
        std::string code = currency.is_string() ? currency.get<std::string>() : std::string();
        std::transform(code.begin(), code.end(), code.begin(),
                       [](unsigned char c) { return static_cast<char>(std::toupper(c)); });
        if (code != "USD") {
            return cost;
        }
    }
    auto to_num = [](const json& v) -> double {
        if (v.is_number()) return v.get<double>();
        if (v.is_string()) {
            try { return std::stod(v.get<std::string>()); } catch (...) {}
        }
        return -1.0;
    };
    if (p.contains("prompt") || p.contains("completion")) {
        // OpenRouter: per-token -> per-million.
        const double in = to_num(p.value("prompt", json(nullptr)));
        const double out = to_num(p.value("completion", json(nullptr)));
        if (in > 0) cost.first = in * 1e6;
        if (out > 0) cost.second = out * 1e6;
    } else if (p.contains("input") || p.contains("output")) {
        // Together: already per-million.
        const double in = to_num(p.value("input", json(nullptr)));
        const double out = to_num(p.value("output", json(nullptr)));
        if (in > 0) cost.first = in;
        if (out > 0) cost.second = out;
    }
    return cost;
}

namespace {

// Build the user-facing model name "<provider>.<cleaned_upstream_id>" by
// applying two content-pattern cleanup rules (no provider-specific code).
// Example: provider="fireworks", id="accounts/fireworks/models/deepseek-v4-pro"
// -> "fireworks.deepseek-v4-pro".
std::string build_public_name(const std::string& provider, const std::string& upstream_id) {
    std::string cleaned = upstream_id;

    // Rule 1: strip the leading "accounts/<x>/models/" wrapper if present.
    const std::string accounts_prefix = "accounts/";
    if (cleaned.rfind(accounts_prefix, 0) == 0) {
        std::string after_accounts = cleaned.substr(accounts_prefix.size());
        auto slash = after_accounts.find('/');
        if (slash != std::string::npos) {
            std::string account = after_accounts.substr(0, slash);
            std::string after_account = after_accounts.substr(slash + 1);
            const std::string models_prefix = "models/";
            if (after_account.rfind(models_prefix, 0) == 0) {
                cleaned = account + "/" + after_account.substr(models_prefix.size());
            }
        }
    }

    // Rule 2: dedup the leading provider segment so we don't double it up.
    std::string lead_dedup = provider + "/";
    if (cleaned.rfind(lead_dedup, 0) == 0) {
        cleaned = cleaned.substr(lead_dedup.size());
    }

    return provider + "." + cleaned;
}

// Safe integer conversion shared by parse_cloud_limits and the model-info
// enrichment path: accepts integers, unsigned integers, finite positive floats
// and numeric strings, rejecting everything else.
int64_t safe_to_int64(const json& v) {
    if (v.is_number_integer() || v.is_number_unsigned()) {
        return v.get<int64_t>();
    }
    if (v.is_number_float()) {
        double d = v.get<double>();
        if (std::isfinite(d) && d > 0 &&
            d < static_cast<double>(std::numeric_limits<int64_t>::max())) {
            return static_cast<int64_t>(d);
        }
        return 0;
    }
    if (v.is_string()) {
        try {
            const std::string s = v.get<std::string>();
            size_t idx = 0;
            long long val = std::stoll(s, &idx);
            if (idx == s.size() && val > 0) {
                return static_cast<int64_t>(val);
            }
        } catch (...) {}
    }
    return 0;
}

// The explicit context-window tier only — the keys allowed to override the
// other source; see parse_cloud_limits for the within-source fallback tiers.
int64_t explicit_context_window(const json& m) {
    if (!m.is_object()) return 0;
    std::vector<const json*> scopes{&m};
    auto top_it = m.find("top_provider");
    if (top_it != m.end() && top_it->is_object()) {
        scopes.push_back(&*top_it);
    }
    for (const json* scope : scopes) {
        for (const char* key : {"context_length", "max_context_length",
                                "context_window", "max_context_window"}) {
            auto it = scope->find(key);
            if (it != scope->end()) {
                const int64_t val = safe_to_int64(*it);
                if (val > 0) return val;
            }
        }
    }
    return 0;
}


} // namespace

std::pair<int64_t, int64_t> CloudServer::parse_cloud_limits(const json& m,
                                                            bool include_input_budget) {
    if (!m.is_object()) {
        return {0, 0};
    }

    std::vector<const json*> cap_scopes{&m};
    auto top_it = m.find("top_provider");
    if (top_it != m.end() && top_it->is_object()) {
        cap_scopes.push_back(&*top_it);
    }

    auto find_first_positive = [&](const std::vector<const json*>& scopes,
                                   std::initializer_list<const char*> keys) -> int64_t {
        for (const json* scope : scopes) {
            for (const char* key : keys) {
                auto it = scope->find(key);
                if (it != scope->end()) {
                    int64_t val = safe_to_int64(*it);
                    if (val > 0) return val;
                }
            }
        }
        return 0;
    };

    // Explicit context window keys win, including the nested top_provider scope.
    int64_t ctx = find_first_positive(
        cap_scopes,
        {"context_length", "max_context_length", "context_window", "max_context_window"});
    // max_model_len (vLLM-style, used by oMLX and other vLLM-compatible providers)
    // is a fallback: only consulted when no explicit key is positive.
    if (ctx <= 0) {
        ctx = find_first_positive(cap_scopes, {"max_model_len"});
    }
    // max_input_tokens is the last fallback: LiteLLM reports the window minus
    // the output budget, so it must never beat an explicit context key.
    if (ctx <= 0 && include_input_budget) {
        ctx = find_first_positive(cap_scopes, {"max_input_tokens"});
    }
    int64_t max_out = find_first_positive(
        cap_scopes,
        {"max_completion_tokens", "max_output_tokens", "max_tokens"});

    auto req_it = m.find("per_request_limits");
    if (req_it != m.end() && req_it->is_object()) {
        const std::vector<const json*> req_scope{&*req_it};
        int64_t req_out = find_first_positive(
            req_scope,
            {"completion_tokens", "max_completion_tokens", "max_output_tokens", "max_tokens"});

        if (req_out > 0) {
            max_out = (max_out > 0) ? std::min(max_out, req_out) : req_out;
        }
    }

    return {ctx, max_out};
}

std::vector<std::string> CloudServer::parse_cloud_reasoning_efforts(const json& m) {
    if (!m.is_object()) {
        return {};
    }

    // Known effort tiers (see kEffortTiers).
    static const std::set<std::string> kKnownTierSet(kEffortTiers.begin(),
                                                     kEffortTiers.end());

    std::vector<std::string> efforts;
    auto add = [&](const std::string& raw) {
        std::string tier = to_lower(raw);
        if (!kKnownTierSet.count(tier)) return;
        if (std::find(efforts.begin(), efforts.end(), tier) == efforts.end()) {
            efforts.push_back(tier);
        }
    };

    // OpenRouter-style: reasoning.supported_efforts.
    auto reasoning_it = m.find("reasoning");
    if (reasoning_it != m.end() && reasoning_it->is_object()) {
        auto efforts_it = reasoning_it->find("supported_efforts");
        if (efforts_it != reasoning_it->end() && efforts_it->is_array()) {
            for (const auto& e : *efforts_it) {
                if (e.is_string()) add(e.get<std::string>());
            }
        }
    }
    // Flat supported_efforts.
    auto flat_it = m.find("supported_efforts");
    if (flat_it != m.end() && flat_it->is_array()) {
        for (const auto& e : *flat_it) {
            if (e.is_string()) add(e.get<std::string>());
        }
    }
    // LiteLLM-style: reasoning_effort_levels array.
    auto levels_it = m.find("reasoning_effort_levels");
    if (levels_it != m.end() && levels_it->is_array()) {
        for (const auto& e : *levels_it) {
            if (e.is_string()) add(e.get<std::string>());
        }
    }
    // LiteLLM-style: supports_<tier>_reasoning_effort flags.
    for (const auto& tier : kEffortTiers) {
        const std::string key = "supports_" + tier + "_reasoning_effort";
        auto it = m.find(key);
        if (it != m.end() && it->is_boolean() && it->get<bool>()) {
            add(tier);
        }
    }
    // Lemonade's own emission nests the tier list in the capabilities object.
    auto caps_it = m.find("capabilities");
    if (caps_it != m.end() && caps_it->is_object()) {
        auto tiers_it = caps_it->find("effort_tiers");
        if (tiers_it != caps_it->end() && tiers_it->is_array()) {
            for (const auto& e : *tiers_it) {
                if (e.is_string()) add(e.get<std::string>());
            }
        }
    }
    return efforts;
}

std::pair<std::vector<std::string>, std::vector<std::string>> CloudServer::parse_cloud_modalities(const json& m) {
    if (!m.is_object()) {
        return {std::vector<std::string>(), std::vector<std::string>()};
    }

    auto norm = [](const json& arr) -> std::vector<std::string> {
        std::vector<std::string> out;
        if (!arr.is_array()) return out;
        for (const auto& e : arr) {
            if (!e.is_string()) continue;
            std::string s = to_lower(e.get<std::string>());
            if (s == "speech") s = "audio";
            if (s != "text" && s != "audio" && s != "image" && s != "video" && s != "pdf") continue;
            if (std::find(out.begin(), out.end(), s) == out.end()) {
                out.push_back(s);
            }
        }
        return out;
    };

    std::vector<std::string> input, output;
    // Presence, not emptiness, gates each fallback: an explicitly reported
    // higher-priority array is a decision even when it is empty, so a
    // lower-priority shape must not refill it.
    bool input_reported = false;
    bool output_reported = false;
    // OpenRouter-style: architecture.input_modalities/output_modalities.
    auto arch_it = m.find("architecture");
    if (arch_it != m.end() && arch_it->is_object()) {
        auto arch_in = arch_it->find("input_modalities");
        if (arch_in != arch_it->end() && arch_in->is_array()) {
            input = norm(*arch_in);
            input_reported = true;
        }
        auto arch_out = arch_it->find("output_modalities");
        if (arch_out != arch_it->end() && arch_out->is_array()) {
            output = norm(*arch_out);
            output_reported = true;
        }
    }
    // LiteLLM-style: modalities.input/output.
    auto mod_it = m.find("modalities");
    if (mod_it != m.end() && mod_it->is_object()) {
        if (!input_reported) {
            auto mod_in = mod_it->find("input");
            if (mod_in != mod_it->end() && mod_in->is_array()) {
                input = norm(*mod_in);
                input_reported = true;
            }
        }
        if (!output_reported) {
            auto mod_out = mod_it->find("output");
            if (mod_out != mod_it->end() && mod_out->is_array()) {
                output = norm(*mod_out);
                output_reported = true;
            }
        }
    } else if (mod_it != m.end() && mod_it->is_array() && !input_reported) {
        // Legacy flat array (OpenAI-style "modalities": ["text", "image"]):
        // input metadata, the same reading capability_labels gives it.
        input = norm(*mod_it);
        input_reported = true;
    }
    // Top-level input_modalities/output_modalities.
    if (!input_reported) {
        auto in_it = m.find("input_modalities");
        if (in_it != m.end() && in_it->is_array()) {
            input = norm(*in_it);
            input_reported = true;
        }
    }
    if (!output_reported) {
        auto out_it = m.find("output_modalities");
        if (out_it != m.end() && out_it->is_array()) {
            output = norm(*out_it);
            output_reported = true;
        }
    }

    return {input, output};
}

bool CloudServer::parse_cloud_temperature(const json& m) {
    if (!m.is_object()) {
        return false;
    }
    auto has_temperature_param = [&](const char* key) -> bool {
        auto it = m.find(key);
        if (it == m.end() || !it->is_array()) return false;
        for (const auto& e : *it) {
            if (e.is_string() && e.get<std::string>() == "temperature") return true;
        }
        return false;
    };
    return has_temperature_param("supported_parameters") ||
           has_temperature_param("supported_openai_params");
}

std::map<std::string, json> CloudServer::parse_model_info_index(const json& body) {
    std::map<std::string, json> index;
    if (!body.is_object() && !body.is_array()) {
        return index;
    }
    const json* arr = nullptr;
    if (body.is_array()) {
        arr = &body;
    } else if (body.contains("data") && body["data"].is_array()) {
        arr = &body["data"];
    } else {
        return index;
    }
    // LiteLLM supports multiple deployments under the same model_name. When
    // the same name appears more than once, drop it entirely so discovery
    // falls back to the listing metadata rather than depending on response
    // ordering. Every string model_name counts toward the duplicate check —
    // a row whose model_info is missing or malformed still makes the name
    // repeated; the object check below only gates which row could serve.
    std::map<std::string, int> counts;
    for (const auto& entry : *arr) {
        if (!entry.is_object()) continue;
        auto name_it = entry.find("model_name");
        if (name_it == entry.end() || !name_it->is_string()) continue;
        counts[name_it->get<std::string>()]++;
    }
    for (const auto& entry : *arr) {
        if (!entry.is_object()) continue;
        auto name_it = entry.find("model_name");
        if (name_it == entry.end() || !name_it->is_string()) continue;
        auto info_it = entry.find("model_info");
        if (info_it == entry.end() || !info_it->is_object()) continue;
        const std::string name = name_it->get<std::string>();
        if (counts[name] != 1) continue;  // duplicated name: fall back to listing
        index[name] = *info_it;
    }
    return index;
}

ModelInfo CloudServer::build_discovered_model(const std::string& provider,
                                              const json& listing,
                                              const json* model_info) {
    // Lay the non-null model-info keys over the listing entry (skipping `id`:
    // LiteLLM puts the deployment id there) and run the shared parsers once on
    // the merged view, so listing and model/info follow the same rules and
    // model/info — the richer source — wins wherever both report a key.
    const std::string upstream_id = listing["id"].get<std::string>();
    // Whether either source reports an input modality list: an explicit list
    // (even empty) is a decision, so the vision-derived {"text","image"}
    // default must not fire over it. The listing side is known up front; the
    // model-info side is OR'd in during the overlay.
    const bool listing_reports_input = reports_modality_list(listing, /*input=*/true);
    const bool listing_reports_output = reports_modality_list(listing, /*input=*/false);
    bool input_array_reported = listing_reports_input;
    // The listing's reasoning decision governs when the overlay leaves no
    // boolean; see the alias resolution below for the per-source rule.
    const std::optional<bool> listing_reasoning =
        explicit_flag(listing, {"reasoning", "supports_reasoning"});
    json merged = listing;
    // A model-info capabilities object replaces a listing capabilities
    // array wholesale in the overlay below; the array's string evidence
    // must survive that replacement, so it is passed to the reader
    // out-of-band — never through provider JSON, where a provider could
    // supply the same key itself. Only the object-overlay case needs it:
    // with no model-info capabilities key the listing's array stays in
    // `capabilities` itself, and with a model-info array the
    // array-to-array precedence (model-info wins) applies. The model-info
    // object stays in place — the tier parser and the temperature
    // resolution read its nested values.
    const json* listed_caps_array = nullptr;
    if (model_info != nullptr && model_info->is_object()) {
        const auto mi_caps = model_info->find("capabilities");
        if (listing.contains("capabilities") && listing["capabilities"].is_array() &&
            mi_caps != model_info->end() && mi_caps->is_object()) {
            listed_caps_array = &listing["capabilities"];
        }
        for (auto it = model_info->begin(); it != model_info->end(); ++it) {
            if (it.key() == "id" || it.value().is_null()) continue;
            auto listed = merged.find(it.key());
            if (listed != merged.end() && listed->is_object() && it.value().is_object()) {
                // One level deep: a model-info object that reports only some
                // sub-keys (modalities.output without modalities.input, ...)
                // must not erase the listing's other sub-keys.
                for (auto sub = it.value().begin(); sub != it.value().end(); ++sub) {
                    if (sub.value().is_null()) continue;
                    (*listed)[sub.key()] = sub.value();
                }
            } else {
                merged[it.key()] = it.value();
            }
        }
        // Capability aliases are resolved per source: an OR across sources
        // would let a listing "true" survive a model-info "false" merely
        // because the provider spelled the decision under a different alias
        // key. The model-info decision, when it has one, wins; without one
        // the listing's flags stay. Only boolean-valued aliases are erased —
        // a `reasoning` object carrying effort tiers is metadata, not a flag.
        // Each source's decision spans its equivalent spellings: the
        // top-level flags and the object-form capabilities boolean this
        // server emits, so a model-info negative in either spelling
        // overrides a listing positive in the other.
        struct FlagGroup {
            const char* canonical;
            std::initializer_list<const char*> aliases;
            const char* nested;  // the capability's key in a capabilities object
        };
        auto group_decision = [](const json& src,
                                 const FlagGroup& group) -> std::optional<bool> {
            if (std::optional<bool> decision = explicit_flag(src, group.aliases)) {
                return decision;
            }
            return caps_boolean(src, group.nested);
        };
        for (const FlagGroup& group : {FlagGroup{"supports_vision",
                                                    {"supports_image_input", "supports_vision", "vision"},
                                                    "vision"},
                                       FlagGroup{"supports_tools",
                                                    {"supports_tools", "function_calling",
                                                     "supports_function_calling"},
                                                    "tool_calling"},
                                       FlagGroup{"supports_reasoning",
                                                    {"reasoning", "supports_reasoning"},
                                                    "reasoning"}}) {
            const std::optional<bool> mi_decision = group_decision(*model_info, group);
            if (mi_decision.has_value()) {
                for (const char* alias : group.aliases) {
                    auto alias_it = merged.find(alias);
                    if (alias_it != merged.end() && alias_it->is_boolean()) {
                        merged.erase(alias_it);
                    }
                }
                merged[group.canonical] = *mi_decision;
            } else if (const std::optional<bool> listing_decision = group_decision(listing, group)) {
                // No model-info decision: the listing's own decision governs,
                // restored under the canonical key. Both the condition and the
                // value read the listing, not the merged view — the overlay
                // may have replaced the listing's boolean with non-boolean
                // metadata (only booleans decide), and a nested value the
                // overlay carried in without deciding anything must not stop
                // the listing's decision from governing.
                merged[group.canonical] = *listing_decision;
            }
        }

        // Canonicalize modalities across the two original sources so the
        // per-direction values do not depend on which field shape each
        // source used (a model-info top-level list must weigh the same as
        // one under architecture). Model-info wins per direction when it
        // reports one; the legacy flat array counts as input metadata.
        // The merged entry then carries only the resolved top-level arrays,
        // so every parser sees the same evidence.
        const auto listing_modalities = parse_cloud_modalities(listing);
        const auto mi_modalities = parse_cloud_modalities(*model_info);
        // Model-info wins per direction when it reports a list, even an empty
        // one; see parse_cloud_modalities for the presence-not-emptiness rule.
        const bool mi_reports_input = reports_modality_list(*model_info, /*input=*/true);
        const bool mi_reports_output = reports_modality_list(*model_info, /*input=*/false);
        input_array_reported = input_array_reported || mi_reports_input;
        const std::vector<std::string> resolved_input =
            mi_reports_input ? mi_modalities.first : listing_modalities.first;
        const std::vector<std::string> resolved_output =
            mi_reports_output ? mi_modalities.second : listing_modalities.second;
        merged.erase("architecture");
        merged.erase("modalities");
        merged.erase("input_modalities");
        merged.erase("output_modalities");
        // The resolved array is set back whenever either source reported one,
        // even when it is empty: an explicit list is a decision, and only an
        // absent key means "not reported" for the capability ID fallback.
        if (mi_reports_input || listing_reports_input) {
            merged["input_modalities"] = resolved_input;
        }
        if (mi_reports_output || listing_reports_output) {
            merged["output_modalities"] = resolved_output;
        }
    }

    ModelInfo info;
    info.model_name = build_public_name(provider, upstream_id);
    info.checkpoints["main"] = upstream_id;
    info.recipe = "cloud";
    info.cloud_provider = provider;
    // Mark suggested so the Model Manager's default suggested-only filter
    // doesn't hide every cloud model the user explicitly configured.
    info.suggested = true;
    info.downloaded = true;  // Cloud models have no local artifacts.
    info.size = 0.0;
    info.type = ModelType::LLM;
    info.device = DEVICE_NONE;
    info.labels = chat_labels();
    const auto signals = capability_labels(merged, listed_caps_array);
    for (auto& cap : signals.labels) {
        info.labels.push_back(std::move(cap));
    }
    // The explicit decisions behind the labels travel with the model so the
    // serializer can re-emit an explicit negative instead of dropping it.
    info.capability_vision = signals.vision;
    info.capability_tools = signals.tools;
    info.capability_reasoning = signals.reasoning;
    // Display-only metadata; never affects routing. Limits are parsed from the
    // original sources, not the overlay: a zero or budget-tier value in
    // model-info must not erase a listing value it does not actually replace,
    // and the fallback tiers keep their within-source order across sources —
    // only an explicit context key may override the other source, a
    // max_model_len outranks both input budgets, and same-tier values prefer
    // model-info.
    auto limits = parse_cloud_limits(listing);
    if (model_info != nullptr && model_info->is_object()) {
        const auto mi_limits = parse_cloud_limits(*model_info);
        const int64_t mi_explicit_ctx = explicit_context_window(*model_info);
        if (mi_explicit_ctx > 0) {
            limits.first = mi_explicit_ctx;
        } else if (explicit_context_window(listing) <= 0) {
            // No explicit window in either source: a max_model_len on either
            // side outranks both input budgets; only when neither side has
            // one does the model-info budget decide.
            const bool mi_has_fallback =
                parse_cloud_limits(*model_info, /*include_input_budget=*/false).first > 0;
            const bool listing_has_fallback =
                parse_cloud_limits(listing, /*include_input_budget=*/false).first > 0;
            if (mi_has_fallback || (!listing_has_fallback && mi_limits.first > 0)) {
                limits.first = mi_limits.first;
            }
        }
        if (mi_limits.second > 0) {
            limits.second = mi_limits.second;
        }
    }
    info.max_context_window = limits.first;
    info.max_output_tokens = limits.second;
    const auto cost = parse_cloud_cost(listing);
    info.cost_input_per_million = cost.first;
    info.cost_output_per_million = cost.second;
    info.reasoning_effort_levels = parse_cloud_reasoning_efforts(merged);
    // An explicit reasoning:false clears the effort tiers and the label;
    // see the alias resolution for which source's decision applies. The
    // object-form capabilities spelling counts as the same decision, so a
    // nested false cannot be undone by the tiers it sits beside.
    std::optional<bool> reasoning_flag =
        explicit_flag(merged, {"reasoning", "supports_reasoning"});
    if (!reasoning_flag.has_value()) reasoning_flag = caps_boolean(merged, "reasoning");
    const std::optional<bool> effective_reasoning =
        reasoning_flag.has_value() ? reasoning_flag : listing_reasoning;
    if (effective_reasoning.has_value() && !*effective_reasoning) {
        info.reasoning_effort_levels.clear();
        // The label follows the same explicit decision: parameter metadata in
        // the merged view must not re-enable what a provider declared off.
        info.labels.erase(
            std::remove(info.labels.begin(), info.labels.end(), "reasoning"),
            info.labels.end());
    }
    const auto modalities = parse_cloud_modalities(merged);
    info.input_modalities = modalities.first;
    info.output_modalities = modalities.second;
    // Whether each direction was reported at all — an explicitly reported
    // empty list is a decision the serializer must carry as [], while an
    // unknown one stays omitted so the second hop's vision derivation can
    // still fire. merged holds the resolved top-level arrays whenever a
    // source reported one, so its shape answers this directly.
    info.input_modalities_reported = reports_modality_list(merged, /*input=*/true);
    info.output_modalities_reported = reports_modality_list(merged, /*input=*/false);
    // Temperature support is tri-state: "not reported" and "reported
    // without temperature" stay distinguishable. An explicit decision in
    // the object-form capabilities block (this server's own emission
    // format) takes precedence — model-info first, then the listing — so
    // an explicit nested false is never overridden by a parameter list,
    // and an explicit nested true is never fabricated into a negative.
    // Without such a decision the legacy parameter lists decide exactly
    // as before: the merged view keeps both sources' keys, a list
    // mentioning temperature reads as supported, and a present list
    // without it reads as a reported negative. A key carrying a non-array
    // (e.g. JSON null) is not a list and must not produce a
    // reported-negative; an empty array is a real list and yields false.
    auto has_parameter_list = [](const json& m) {
        for (const char* key : {"supported_parameters", "supported_openai_params"}) {
            auto it = m.find(key);
            if (it != m.end() && it->is_array()) return true;
        }
        return false;
    };
    auto nested_temperature = [](const json& m) -> std::optional<bool> {
        // Lemonade's own emission carries the tri-state temperature decision
        // inside the capabilities object; keep it across a re-discovery hop.
        auto caps_it = m.find("capabilities");
        if (caps_it == m.end() || !caps_it->is_object()) return std::nullopt;
        auto temp_it = caps_it->find("temperature");
        if (temp_it == caps_it->end() || !temp_it->is_boolean()) return std::nullopt;
        return temp_it->get<bool>();
    };
    std::optional<bool> temperature;
    if (model_info != nullptr && model_info->is_object()) {
        temperature = nested_temperature(*model_info);
    }
    if (!temperature.has_value()) {
        temperature = nested_temperature(listing);
    }
    if (!temperature.has_value() && has_parameter_list(merged)) {
        temperature = parse_cloud_temperature(merged);
    }
    info.supports_temperature = temperature;

    // Effort tiers imply the reasoning label, which the Ollama show route
    // uses to advertise the thinking capability.
    if (!info.reasoning_effort_levels.empty() && !has_label(info.labels, "reasoning")) {
        info.labels.push_back("reasoning");
    }
    // Without a vision label, no image input: an explicit vision:false (or a
    // modalities list without image) must not leave an image modality the
    // label gates would never allow.
    if (!has_label(info.labels, "vision")) {
        info.input_modalities.erase(
            std::remove(info.input_modalities.begin(), info.input_modalities.end(), "image"),
            info.input_modalities.end());
    }
    // Derive input modalities from vision only when no input array was reported;
    // see input_array_reported above for the reported-list rule.
    if (!input_array_reported && info.input_modalities.empty() &&
        has_label(info.labels, "vision")) {
        info.input_modalities = {"text", "image"};
    }

    return info;
}

CloudServer::CloudServer(const std::string& provider,
                         const std::string& log_level,
                         ModelManager* model_manager,
                         BackendManager* backend_manager,
                         CloudProviderRegistry* registry)
    : WrappedServer("cloud", log_level, model_manager, backend_manager),
      provider_(provider),
      registry_(registry) {}

CloudServer::~CloudServer() {
    unload();
}

void CloudServer::load(const std::string& model_name,
                       const ModelInfo& model_info,
                       const RecipeOptions& options,
                       bool /*do_not_upgrade*/) {
    (void) options;
    LOG(INFO, "Cloud") << "Loading cloud model: " << model_name << std::endl;

    if (model_info.cloud_provider.empty()) {
        throw std::runtime_error(
            "Cloud model '" + model_name + "' is missing the 'cloud_provider' field "
            "in its registry entry");
    }
    if (model_info.checkpoint().empty()) {
        throw std::runtime_error(
            "Cloud model '" + model_name + "' is missing the 'checkpoint' field "
            "(provider's upstream model id)");
    }

    // No credential resolution at load time — creds are resolved per request
    // via the registry so a runtime key supplied after load still works for
    // already-loaded models. We just record the upstream model id so the
    // per-request handlers know what to rewrite "model" to before forwarding.
    upstream_model_ = model_info.checkpoint();
    LOG(INFO, "Cloud") << "Cloud provider: " << provider_
                       << ", upstream model: " << upstream_model_ << std::endl;
    loaded_ = true;
}

void CloudServer::unload() {
    if (loaded_) {
        LOG(INFO, "Cloud") << "Unloading cloud model: " << model_name_ << std::endl;
    }
    loaded_ = false;
}

bool CloudServer::is_backend_alive() const {
    return loaded_;
}

std::string CloudServer::get_backend_health_state() const {
    return loaded_ ? "ready" : "stopped";
}

CloudServer::ResolvedCreds CloudServer::resolve_creds() const {
    ResolvedCreds creds;
    if (registry_ == nullptr) {
        return creds;
    }
    creds.api_key = registry_->resolve_key(provider_);
    creds.base_url = registry_->base_url_for(provider_);
    creds.auth_header = registry_->auth_header_for(provider_);

    // The registry already normalizes base_url on install, but a defensive
    // strip here keeps the contract local — anyone tracing post_with_auth
    // can see the joined URL can't double-slash.
    while (!creds.base_url.empty() && creds.base_url.back() == '/') {
        creds.base_url.pop_back();
    }

    const bool allow_insecure_http =
        registry_->allow_insecure_http_for(provider_);
    creds.policy = discovery_policy(creds.base_url, allow_insecure_http);
    if (!creds.api_key.empty() &&
        CloudProviderRegistry::is_http_base_url(creds.base_url) &&
        !allow_insecure_http) {
        creds.insecure_http_blocked = true;
    }
    return creds;
}

json CloudServer::missing_creds_error() const {
    const std::string env_name = CloudProviderRegistry::env_var_name(provider_);
    bool installed = registry_ != nullptr && registry_->is_installed(provider_);
    std::string msg;
    if (!installed) {
        msg = "Cloud provider '" + provider_ + "' is not installed. "
              "POST /v1/install with {\"backend\":\"cloud\",\"provider\":\"" +
              provider_ + "\",\"base_url\":\"https://...\"} first.";
    } else {
        msg = "No API key for cloud provider '" + provider_ + "'. Set the " +
              env_name + " env var or POST /v1/cloud/auth with "
              "{\"provider\":\"" + provider_ + "\",\"api_key\":\"...\"}.";
    }
    return ErrorResponse::create(
        msg,
        ErrorType::BACKEND_ERROR,
        {{"provider", provider_}}
    );
}

std::string CloudServer::missing_creds_sse() const {
    const std::string env_name = CloudProviderRegistry::env_var_name(provider_);
    bool installed = registry_ != nullptr && registry_->is_installed(provider_);
    std::string msg;
    if (!installed) {
        msg = "Cloud provider '" + provider_ + "' is not installed.";
    } else {
        msg = "No API key for cloud provider '" + provider_ + "'. Set " +
              env_name + " or POST /v1/cloud/auth.";
    }
    json err = {{"error", {
        {"message", msg},
        {"type", "backend_error"},
        {"provider", provider_}
    }}};
    return "data: " + err.dump() + "\n\n";
}

bool CloudServer::wire_format_mismatch() const {
    return registry_ != nullptr && registry_->wire_format_for(provider_) != "openai";
}

std::string CloudServer::wire_format_message() const {
    const std::string wire_format = registry_->wire_format_for(provider_);
    return "Cloud provider '" + provider_ + "' speaks the '" + wire_format +
           "' wire format, which this endpoint does not serve. Send " + wire_format +
           "-shaped requests to POST /v1/messages instead.";
}

json CloudServer::wire_format_error() const {
    return ErrorResponse::create(
        wire_format_message(),
        ErrorType::UNSUPPORTED_OPERATION,
        {{"provider", provider_},
         {"wire_format", registry_->wire_format_for(provider_)}}
    );
}

json CloudServer::insecure_http_error() const {
    const std::string msg =
        "Cloud provider '" + provider_ + "' uses http:// with an API key. "
        "Reinstall or re-authenticate with allow_insecure_http=true to opt in.";
    return ErrorResponse::create(
        msg,
        ErrorType::BACKEND_ERROR,
        {{"provider", provider_}, {"code", "insecure_http_requires_opt_in"}}
    );
}

std::string CloudServer::insecure_http_sse() const {
    const std::string msg =
        "Cloud provider '" + provider_ + "' uses http:// with an API key. "
        "Reinstall or re-authenticate with allow_insecure_http=true to opt in.";
    json err = {{"error", {
        {"message", msg},
        {"type", "backend_error"},
        {"provider", provider_},
        {"code", "insecure_http_requires_opt_in"}
    }}};
    return "data: " + err.dump() + "\n\n";
}

json CloudServer::rewrite_model_field(const json& request) const {
    json modified = request;
    modified["model"] = upstream_model_;
    utils::JsonUtils::add_legacy_max_tokens_alias(modified);
    return modified;
}

json CloudServer::post_with_auth(const std::string& path, const json& request,
                                  const ResolvedCreds& creds, long timeout_seconds) {
    if (!loaded_) {
        return ErrorResponse::from_exception(ModelNotLoadedException(server_name_));
    }
    if (creds.insecure_http_blocked) {
        return insecure_http_error();
    }
    if (creds.api_key.empty() || creds.base_url.empty()) {
        return missing_creds_error();
    }
    std::string url = upstream_url(creds.base_url, path);
    auto headers = upstream_headers(creds.auth_header, creds.api_key, "openai");
    session::apply_forwardable_session(headers);

    auto cancel_token = current_request_cancel_context();
    if (cancel_token.cancelled()) {
        LOG(WARNING, "CloudServer") << "Client request already cancelled before forwarding cloud request; aborting." << std::endl;
        return ErrorResponse::create("Request cancelled by client", ErrorType::INVALID_REQUEST);
    }

    try {
        auto response = utils::HttpClient::post(
            url,
            request.dump(),
            headers,
            timeout_seconds,
            creds.policy,
            cancel_token);
        if (response.status_code == 200) {
            // Return the body unchanged so the chat/completions route picks up the
            // `usage` telemetry like every other backend.
            return json::parse(response.body);
        }

        json error_details;
        try {
            error_details = json::parse(response.body);
        } catch (...) {
            error_details = response.body;
        }
        return ErrorResponse::create(
            "cloud (" + provider_ + ") request failed",
            ErrorType::BACKEND_ERROR,
            {
                {"status_code", response.status_code},
                {"response", error_details}
            }
        );
    } catch (const utils::HttpClientCancellationException& e) {
        LOG(WARNING, "CloudServer") << "Cloud request aborted due to client disconnect: " << e.what() << std::endl;
        return ErrorResponse::create("Request cancelled by client", ErrorType::INVALID_REQUEST);
    } catch (const std::exception& e) {
        return ErrorResponse::from_exception(NetworkException(e.what()));
    }
}

json CloudServer::chat_completion(const json& request) {
    if (wire_format_mismatch()) {
        return wire_format_error();
    }
    json modified = rewrite_model_field(request);
    return post_with_auth("/chat/completions", modified, resolve_creds());
}

json CloudServer::completion(const json& request) {
    if (wire_format_mismatch()) {
        return wire_format_error();
    }
    json modified = rewrite_model_field(request);
    return post_with_auth("/completions", modified, resolve_creds());
}

json CloudServer::responses(const json& /*request*/) {
    return ErrorResponse::from_exception(
        UnsupportedOperationException("Responses API", "cloud (" + provider_ + ")")
    );
}

void CloudServer::forward_streaming_request(const std::string& endpoint,
                                            const std::string& request_body,
                                            httplib::DataSink& sink,
                                            bool sse,
                                            long timeout_seconds,
                                            TelemetryCallback telemetry_callback) {
    // Telemetry from cloud streaming responses: OpenAI-shape SSE puts the
    // usage block in the final pre-[DONE] chunk, but only when the request
    // sets stream_options.include_usage. When the client did not ask for it,
    // it is injected into the forwarded request and the resulting usage-only
    // frame is swallowed before the relay, so the client-visible stream is
    // unchanged while telemetry still gets provider-reported usage.
    auto error_telemetry = [](const std::string& message) {
        StreamingProxy::TelemetryData telemetry;
        telemetry.error_message = message;
        return telemetry;
    };
    auto sse_error = [](const std::string& message, const std::string& type,
                        const json& extra = json::object()) {
        json err = {{"error", {{"message", message}, {"type", type}}}};
        for (auto& [k, v] : extra.items()) {
            err["error"][k] = v;
        }
        return "data: " + err.dump() + "\n\n";
    };

    if (!loaded_) {
        std::string error_msg = sse_error("Cloud model not loaded", "model_not_loaded");
        sink.write(error_msg.c_str(), error_msg.size());
        sink.done();
        if (telemetry_callback) {
            telemetry_callback(error_telemetry("Cloud model not loaded"));
        }
        return;
    }

    if (wire_format_mismatch()) {
        const std::string message = wire_format_message();
        std::string error_msg = sse_error(
            message, ErrorType::UNSUPPORTED_OPERATION,
            {{"provider", provider_},
             {"wire_format", registry_->wire_format_for(provider_)}});
        sink.write(error_msg.c_str(), error_msg.size());
        sink.done();
        if (telemetry_callback) {
            telemetry_callback(error_telemetry(message));
        }
        return;
    }

    // Only the completion endpoints carry stream_options, so the usage
    // injection below has to know which one this is.
    std::string suffix = endpoint;
    const std::string v1_prefix = "/v1";
    if (suffix.rfind(v1_prefix, 0) == 0) {
        suffix = suffix.substr(v1_prefix.size());
    }

    // Rewrite the "model" field to the provider's upstream id. If parsing
    // fails the body forwards verbatim — most providers will then 400 with
    // a body the client can interpret, which is more informative than
    // refusing locally.
    std::string forwarded_body = request_body;
    bool injected_usage = false;
    try {
        json req = json::parse(request_body);
        req["model"] = upstream_model_;
        utils::JsonUtils::add_legacy_max_tokens_alias(req);
        if (sse && (suffix == "/chat/completions" || suffix == "/completions")) {
            json& stream_options = req["stream_options"];
            if (!stream_options.is_object()) {
                stream_options = json::object();
            }
            if (!stream_options.value("include_usage", false)) {
                stream_options["include_usage"] = true;
                injected_usage = true;
            }
        }
        forwarded_body = req.dump();
    } catch (const json::exception&) {
        // Best-effort: forward whatever we got.
    }

    ResolvedCreds creds = resolve_creds();
    if (creds.insecure_http_blocked) {
        std::string error_msg = insecure_http_sse();
        sink.write(error_msg.c_str(), error_msg.size());
        sink.done();
        return;
    }
    if (creds.api_key.empty() || creds.base_url.empty()) {
        std::string error_msg = missing_creds_sse();
        sink.write(error_msg.c_str(), error_msg.size());
        sink.done();
        if (telemetry_callback) {
            telemetry_callback(error_telemetry("Missing API credentials"));
        }
        return;
    }

    std::string url = upstream_url(creds.base_url, endpoint);

    auto headers = upstream_headers(creds.auth_header, creds.api_key, "openai");
    session::apply_forwardable_session(headers);

    try {
        if (sse) {
            // Providers return 200 with SSE events on success, and JSON (not
            // SSE) with 4xx/5xx on auth/quota/format errors. We need clean SSE
            // output in both cases — but post_stream only surfaces the status
            // code at the end, so we discriminate by peeking at the first
            // chunk: SSE bodies start with "data:" or ":" (comment/heartbeat),
            // JSON errors start with "{" or whitespace. Stream-through if SSE;
            // buffer if it looks like an error, then emit a clean SSE error
            // envelope on the non-200 path. Holding the whole body before
            // flushing (the previous behavior) defeats streaming.
            std::string body_buffer;
            bool has_done_marker = false;
            bool streaming_mode = false;
            bool first_chunk = true;

            StreamingProxy::TelemetryData telemetry;
            double time_to_first_token = 0.0;
            const auto start_time = std::chrono::steady_clock::now();
            std::string sse_line_buffer;

            auto process_cloud_line = [&](const std::string& line) {
                std::string json_str;
                if (line.find("data: ") == 0) {
                    json_str = line.substr(6);
                }
                if (!json_str.empty() && json_str != "[DONE]") {
                    try {
                        const int chunks_before = telemetry.output_chunks;
                        StreamingProxy::accumulate_telemetry(json::parse(json_str), telemetry);
                        if (chunks_before == 0 && telemetry.output_chunks > 0) {
                            time_to_first_token = std::chrono::duration<double>(
                                std::chrono::steady_clock::now() - start_time).count();
                        }
                    } catch (...) {}
                }
            };

            // A frame that carries usage but no choices content exists only
            // because include_usage was requested. Swallowing is limited to
            // that shape: a provider that attaches usage to a content-bearing
            // final chunk keeps its content (and its usage field) intact.
            auto is_usage_only_frame = [](const std::string& line) {
                if (line.rfind("data: ", 0) != 0) {
                    return false;
                }
                std::string json_str = line.substr(6);
                if (json_str == "[DONE]") {
                    return false;
                }
                try {
                    auto chunk = json::parse(json_str);
                    if (!chunk.is_object() || !chunk.contains("usage") || chunk["usage"].is_null()) {
                        return false;
                    }
                    if (!chunk.contains("choices")) {
                        return true;
                    }
                    return chunk["choices"].is_array() && chunk["choices"].empty();
                } catch (...) {
                    return false;
                }
            };

            auto result = utils::HttpClient::post_stream(
                url,
                forwarded_body,
                [&](const char* data, size_t length) -> bool {
                    if (length == 0) return true;
                    if (first_chunk) {
                        first_chunk = false;
                        size_t i = 0;
                        while (i < length && std::isspace(static_cast<unsigned char>(data[i]))) ++i;
                        if (i < length && (data[i] == 'd' || data[i] == ':')) {
                            streaming_mode = true;
                        }
                    }
                    if (streaming_mode) {
                        if (std::string_view(data, length).find("[DONE]") != std::string_view::npos) {
                            has_done_marker = true;
                        }


                        if (!injected_usage) {
                            // Parse SSE lines for telemetry; the client asked for
                            // whatever usage frames arrive, so relay bytes verbatim.
                            sse_line_buffer.append(data, length);
                            StreamingProxy::process_sse_lines(sse_line_buffer, process_cloud_line);
                            return sink.write(data, length);
                        }

                        // include_usage was injected: relay complete lines and
                        // drop the usage-only frame the injection added.
                        bool client_ok = true;
                        sse_line_buffer.append(data, length);
                        StreamingProxy::process_sse_lines(
                            sse_line_buffer, [&](const std::string& line) {
                                process_cloud_line(line);
                                if (is_usage_only_frame(line)) {
                                    return;
                                }
                                std::string out = line + "\n";
                                if (!sink.write(out.data(), out.size())) {
                                    client_ok = false;
                                }
                            });
                        return client_ok;
                    }
                    body_buffer.append(data, length);
                    return true;
                },
                headers,
                timeout_seconds,
                nullptr,
                creds.policy,
                [&sink]() { return sink.is_writable && !sink.is_writable(); }
            );

            if (result.curl_code != CURLE_OK) {
                if (result.curl_code == CURLE_WRITE_ERROR ||
                    result.curl_code == CURLE_ABORTED_BY_CALLBACK) {
                    LOG(WARNING, "Cloud") << "Client disconnected during stream: CURL error: " << result.curl_error << std::endl;
                    if (telemetry_callback) {
                        telemetry.error_message = "Client disconnected during stream";
                        telemetry.client_disconnected = true;
                        telemetry_callback(telemetry);
                    }
                    return;
                } else if (result.curl_code == CURLE_PARTIAL_FILE || result.curl_code == CURLE_RECV_ERROR) {
                    if (!has_done_marker) {
                        throw std::runtime_error("backend connection failed during SSE stream before DONE: CURL error: " + result.curl_error);
                    }
                } else {
                    throw std::runtime_error("SSE stream failed: CURL error: " + result.curl_error);
                }
            }

            if (result.status_code != 200) {
                LOG(ERROR, "Cloud") << "Provider returned status " << result.status_code
                                    << ", body: " << body_buffer.substr(0, 200) << std::endl;
                json extra = {{"status_code", result.status_code}};
                std::string error_msg = sse_error(
                    "cloud (" + provider_ + ") request failed", "backend_error", extra);
                sink.write(error_msg.c_str(), error_msg.size());
                sink.done();
                if (telemetry_callback) {
                    telemetry_callback(error_telemetry(
                        "cloud (" + provider_ + ") request failed with status " + std::to_string(result.status_code)));
                }
                return;
            }

            // 200 OK: if streaming_mode is true we've already flushed everything.
            // If we somehow buffered on a 200 (provider sent non-SSE success),
            // flush the buffer now so the client at least sees the payload.
            if (injected_usage && !sse_line_buffer.empty()) {
                // Line-mode relay held back a trailing fragment with no final
                // newline; deliver it unless it is the injected usage frame.
                process_cloud_line(sse_line_buffer);
                if (!is_usage_only_frame(sse_line_buffer)) {
                    sink.write(sse_line_buffer.data(), sse_line_buffer.size());
                }
                sse_line_buffer.clear();
            }
            if (!body_buffer.empty()) {
                sink.write(body_buffer.data(), body_buffer.size());
            }
            if (!has_done_marker) {
                const char* done_marker = "data: [DONE]\n\n";
                sink.write(done_marker, std::strlen(done_marker));
            }
            sink.done();

            if (telemetry_callback) {
                if (telemetry.output_tokens > 0 && time_to_first_token > 0.0) {
                    double duration = std::chrono::duration<double>(std::chrono::steady_clock::now() - start_time).count();
                    double generation_duration = duration - time_to_first_token;
                    if (generation_duration > 0.0) {
                        telemetry.tokens_per_second = telemetry.output_tokens / generation_duration;
                    }
                }
                telemetry.time_to_first_token = time_to_first_token;
                telemetry_callback(telemetry);
            }
        } else {
            utils::HttpResponse result = utils::HttpClient::post_stream(
                url,
                forwarded_body,
                [&sink](const char* data, size_t length) {
                    return sink.write(data, length);
                },
                headers,
                timeout_seconds,
                nullptr,
                creds.policy,
                [&sink]() { return sink.is_writable && !sink.is_writable(); }
            );
            if (result.curl_code != CURLE_OK) {
                if (result.curl_code == CURLE_WRITE_ERROR ||
                    result.curl_code == CURLE_ABORTED_BY_CALLBACK) {
                    LOG(WARNING, "Cloud") << "Client disconnected during stream: CURL error: " << result.curl_error << std::endl;
                    if (telemetry_callback) {
                        auto telemetry = error_telemetry("Client disconnected during stream");
                        telemetry.client_disconnected = true;
                        telemetry_callback(telemetry);
                    }
                    return;
                } else {
                    throw std::runtime_error("Request failed: CURL error: " + result.curl_error);
                }
            }
            if (result.status_code != 200) {
                LOG(ERROR, "Cloud") << "Provider returned status " << result.status_code << std::endl;
                if (telemetry_callback) {
                    telemetry_callback(error_telemetry("status_code " + std::to_string(result.status_code)));
                }
            } else {
                if (telemetry_callback) {
                    telemetry_callback(StreamingProxy::TelemetryData{});
                }
            }
            sink.done();
        }
    } catch (const std::exception& e) {
        LOG(ERROR, "Cloud") << "Streaming request failed: " << e.what() << std::endl;
        if (telemetry_callback) {
            telemetry_callback(error_telemetry(e.what()));
        }
        try {
            std::string error_msg = sse_error(e.what(), "streaming_error");
            sink.write(error_msg.c_str(), error_msg.size());
            sink.done();
        } catch (...) {
            // Sink may already be closed.
        }
    }
}

std::map<std::string, std::string> CloudServer::upstream_headers(
    const CloudProviderRegistry::AuthHeader& auth_header,
    const std::string& api_key,
    const std::string& wire_format) {
    std::map<std::string, std::string> headers = {
        {auth_header.name, auth_header.prefix + api_key}
    };
    if (wire_format == "anthropic") {
        headers["anthropic-version"] = kAnthropicVersion;
    }
    return headers;
}

std::string CloudServer::upstream_url(const std::string& base_url,
                                      const std::string& endpoint) {
    std::string normalized = base_url;
    while (!normalized.empty() && normalized.back() == '/') {
        normalized.pop_back();
    }
    // Match on the whole segment: "/v1x" is a different endpoint, not "/v1"
    // followed by a path.
    const std::string v1_prefix = "/v1";
    const bool strip = endpoint.rfind(v1_prefix, 0) == 0 &&
                       (endpoint.size() == v1_prefix.size() ||
                        endpoint[v1_prefix.size()] == '/');
    return normalized + (strip ? endpoint.substr(v1_prefix.size()) : endpoint);
}

utils::HttpSecurityPolicy CloudServer::discovery_policy(const std::string& base_url,
                                                        bool allow_insecure_http) {
    // The AllowInsecureHttp opt-in only applies to plaintext http:// providers.
    // An https:// provider stays HTTPS-only even if allow_insecure_http is stale
    // or accidentally set, so a redirect can never downgrade the
    // Bearer-carrying request to http.
    return allow_insecure_http && CloudProviderRegistry::is_http_base_url(base_url)
               ? utils::HttpSecurityPolicy::AllowInsecureHttp
               : utils::HttpSecurityPolicy::ExternalHttpsOnly;
}

std::vector<ModelInfo> CloudServer::discover_provider_models(
    const CloudProviderRegistry& registry, const std::string& provider) {
    const std::string api_key = registry.resolve_key(provider);
    const std::string base_url = registry.base_url_for(provider);
    if (api_key.empty() || base_url.empty()) {
        LOG(INFO, "CloudServer") << "Skipping cloud listing for '" << provider
                                 << "': no API key resolvable (set "
                                 << CloudProviderRegistry::env_var_name(provider)
                                 << " or POST /v1/cloud/auth)" << std::endl;
        return {};
    }

    // An API key never goes to a plaintext endpoint unless that provider opted
    // in (AGENTS.md invariant #11).
    const bool insecure_allowed = registry.allow_insecure_http_for(provider);
    if (CloudProviderRegistry::is_http_base_url(base_url) && !insecure_allowed) {
        LOG(WARNING, "CloudServer") << "Skipping cloud listing for '" << provider
                                    << "': http:// with API key requires allow_insecure_http=true"
                                    << std::endl;
        return {};
    }

    try {
        return discover_models(provider, api_key, base_url, insecure_allowed,
                               registry.auth_header_for(provider),
                               registry.wire_format_for(provider));
    } catch (const std::exception& e) {
        LOG(WARNING, "CloudServer") << "Cloud listing threw for '" << provider << "': "
                                    << e.what() << std::endl;
        return {};
    }
}

std::vector<ModelInfo> CloudServer::discover_models(const std::string& provider,
                                                     const std::string& api_key,
                                                     const std::string& base_url,
                                                     bool allow_insecure_http,
                                                     const CloudProviderRegistry::AuthHeader& auth_header,
                                                     const std::string& wire_format) {
    std::vector<ModelInfo> models;
    if (api_key.empty()) {
        return models;
    }
    if (base_url.empty()) {
        LOG(WARNING, "Cloud") << "Skipping discovery for provider '" << provider
                              << "': no base_url configured" << std::endl;
        return models;
    }

    std::string url = upstream_url(base_url, "/models");
    const auto headers = upstream_headers(auth_header, api_key, wire_format);

    const auto policy = discovery_policy(base_url, allow_insecure_http);

    utils::HttpResponse response;
    try {
        // Short timeout: this runs synchronously inside cache build, once per
        // configured provider. The 300 s default would block model listing
        // for minutes if a provider's API is unreachable. 15 s is plenty for
        // a /v1/models response under normal conditions.
        response = utils::HttpClient::get(url, headers, /*timeout_seconds=*/15, policy);
    } catch (const std::exception& e) {
        LOG(WARNING, "Cloud") << "Model discovery failed for provider '" << provider
                              << "': " << e.what() << std::endl;
        return models;
    }

    if (response.status_code != 200) {
        LOG(WARNING, "Cloud") << "GET " << url << " returned HTTP "
                              << response.status_code
                              << " — no models discovered for provider '" << provider
                              << "'. Body: " << response.body.substr(0, 200) << std::endl;
        return models;
    }

    json body;
    try {
        body = json::parse(response.body);
    } catch (const std::exception& e) {
        LOG(WARNING, "Cloud") << "Failed to parse /v1/models response from provider '"
                              << provider << "': " << e.what() << std::endl;
        return models;
    }

    // Provider responses come in two shapes: the OpenAI envelope
    // {"object":"list","data":[...]} (OpenAI, Fireworks, OpenRouter) and a
    // bare top-level array [...] (Together AI). Accept both.
    const json* model_array = nullptr;
    if (body.is_array()) {
        model_array = &body;
    } else if (body.contains("data") && body["data"].is_array()) {
        model_array = &body["data"];
    } else {
        LOG(WARNING, "Cloud") << "/v1/models response from provider '" << provider
                              << "' is neither a JSON array nor an object with a 'data' array"
                              << std::endl;
        return models;
    }

    // Chat-only by design; embeddings/audio/reranking/image belong in
    // sibling backends with diverging wire formats. Filter first so the
    // optional /v1/model/info fetch below is skipped entirely when the
    // catalog has no chat model (empty listing, embeddings-only provider).
    std::vector<const json*> chat_models;
    for (const auto& m : *model_array) {
        if (is_chat_model(m)) {
            chat_models.push_back(&m);
        }
    }

    // Best-effort enrichment from /v1/model/info. Providers that expose richer
    // per-model metadata there (e.g. LiteLLM) publish it only in that endpoint,
    // not in the /v1/models listing. This is optional and runs synchronously,
    // so it gets a shorter timeout than the listing fetch — providers that
    // don't implement the endpoint fail fast and discovery proceeds unenriched.
    std::map<std::string, json> model_info_by_name;
    if (!chat_models.empty()) {
        const std::string info_url = upstream_url(base_url, "/model/info");
        try {
            // Redirects stay unfollowed: the request carries the provider's
            // auth headers, and a cross-origin redirect (a scheme-only policy
            // permits one) would deliver them to another host. A provider
            // that redirects loses enrichment but keeps its listing.
            // The body is capped: a hostile or broken catalog must not grow
            // the server's peak memory in exchange for display-only metadata.
            utils::HttpResponse info_response = utils::HttpClient::get(
                info_url, headers, /*timeout_seconds=*/5, policy,
                /*max_body_bytes=*/kMaxModelInfoBodyBytes,
                /*cancel=*/{}, /*follow_redirects=*/false);
            if (info_response.status_code == 200) {
                model_info_by_name = parse_model_info_index(json::parse(info_response.body));
            } else if (info_response.status_code == 404 || info_response.status_code == 405 ||
                       info_response.status_code == 501) {
                // "No such endpoint" — the normal answer for providers without
                // /v1/model/info (OpenAI, OpenRouter, Together, Fireworks, the
                // Anthropic wire format, ...). Expected on every cache build,
                // so it must not warn.
                LOG(DEBUG, "Cloud") << "GET " << info_url << " returned HTTP "
                                    << info_response.status_code
                                    << " — provider has no /v1/model/info endpoint"
                                    << std::endl;
            } else {
                LOG(WARNING, "Cloud") << "GET " << info_url << " returned HTTP "
                                      << info_response.status_code
                                      << " — skipping /v1/model/info enrichment" << std::endl;
            }
        } catch (const std::exception& e) {
            LOG(WARNING, "Cloud") << "/v1/model/info fetch failed for provider '" << provider
                                  << "': " << e.what() << std::endl;
        }
    }

    for (const json* m : chat_models) {
        const std::string upstream_id = (*m)["id"].get<std::string>();
        auto info_it = model_info_by_name.find(upstream_id);
        models.push_back(build_discovered_model(
            provider, *m, info_it == model_info_by_name.end() ? nullptr : &info_it->second));
    }

    LOG(INFO, "Cloud") << "Discovered " << models.size()
                       << " model(s) from provider '" << provider
                       << "' via " << url << std::endl;
    return models;
}

} // namespace backends
} // namespace lemon

namespace lemon {
namespace backends {
namespace cloud {

std::unique_ptr<WrappedServer> create(const BackendContext& ctx) {
    return std::make_unique<CloudServer>(
        ctx.model_info->cloud_provider, ctx.log_level,
        ctx.model_manager, ctx.backend_manager, ctx.cloud_registry);
}


namespace {
class CloudOps : public BackendOps {
public:
    std::string resolve_checkpoint_path(const ModelInfo&,
                                        const CheckpointResolveContext&) const override {
        // Cloud models have no local artifacts; the checkpoint is the upstream
        // provider's model id, used directly when forwarding requests.
        return "";
    }

    // A route to someone else's GPU has no bytes to fetch, hold, or remove.
    DownloadPolicy plan_download(const ModelInfo&, const BackendOpsContext&) const override {
        return DownloadPolicy::None;
    }

    bool is_downloaded(const ModelInfo&, const BackendOpsContext&) const override {
        return true;
    }

    void download_model(const ModelInfo&, bool, DownloadProgressCallback,
                        const BackendOpsContext&) const override {}
};
}  // namespace

const BackendSpec* spec() { return nullptr; }
const BackendOps* ops() { return single_ops<CloudOps>(); }
}  // namespace cloud
}  // namespace backends
}  // namespace lemon
