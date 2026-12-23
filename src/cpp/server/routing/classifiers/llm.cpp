#include "lemon/routing_policy.h"
#include "lemon/error_types.h"
#include "../routing_internal.h"

#include <cstddef>
#include <stdexcept>
#include <utility>
#include <vector>

namespace lemon {

using namespace routing_internal;

namespace {

// Trim leading/trailing ASCII whitespace. Used by the llm router to normalize a
// chat reply before matching it against candidate names.
std::string trim_copy(const std::string& s) {
    const char* ws = " \t\r\n";
    const auto begin = s.find_first_not_of(ws);
    if (begin == std::string::npos) return std::string();
    const auto end = s.find_last_not_of(ws);
    return s.substr(begin, end - begin + 1);
}

// The `llm` router / L0(a) on-ramp. Runs a small chat model with the author's
// prompt plus a fixed response-contract suffix (listing the candidates), and
// requires a structured reply: a single JSON object
//   {"model": "<exact candidate name>", "rationale": "<one short sentence>"}
// The chosen candidate becomes the label (score 1.0) and the model's stated
// rationale is recorded in Score::rationale for the trace. Malformed JSON, a
// missing/unknown "model", or any extra prose yields an empty Score (ok=true,
// no labels): no identity rule fires and the engine fails open to
// default_model. A backend failure yields Score{ok=false} so the owning
// condition applies on_error.
class LlmClassifier final : public Classifier {
public:
    LlmClassifier(std::string id, std::string type, std::string model, std::string prompt,
                  OnError on_error, std::vector<std::string> labels,
                  std::optional<std::string> default_label,
                  bool expose_request_features)
        : Classifier(std::move(id), std::move(type), on_error, std::move(model),
                     std::move(labels), std::move(default_label)),
          prompt_(std::move(prompt)),
          expose_request_features_(expose_request_features) {
        if (model_name_.empty()) {
            throw std::invalid_argument("llm classifier requires model");
        }
        if (prompt_.empty()) {
            throw std::invalid_argument("llm classifier requires prompt");
        }
        if (this->labels().empty()) {
            throw std::invalid_argument("llm classifier requires at least one label (candidate)");
        }
    }

    Score evaluate(const ClassifierContext& ctx) const override {
        if (!ctx.services.chat) {
            return failed_score();
        }
        std::string reply;
        try {
            reply = ctx.services.chat(model_name_, effective_prompt(),
                                      build_context_payload(ctx.request));
        } catch (const RouterResidencyConflictException&) {
            throw;
        } catch (...) {
            return failed_score();
        }

        Score score;
        score.ok = true;

        const json parsed = parse_structured_reply(reply);
        if (!parsed.is_object() || parsed.size() != 2 ||
            !parsed.contains("model") || !parsed["model"].is_string() ||
            !parsed.contains("rationale") || !parsed["rationale"].is_string()) {
            // The backend only guarantees a JSON object. Lemonade owns the
            // portable protocol contract: exactly `model` and `rationale`, no
            // missing fields and no backend/model-invented extras. Invalid
            // replies fail open to default_model.
            return score;
        }
        const std::string rationale = trim_copy(parsed["rationale"].get<std::string>());
        if (rationale.empty()) {
            return score;
        }
        const std::string chosen = parsed["model"].get<std::string>();
        const std::string* label = match_label(chosen);
        if (label == nullptr) {
            // Unknown choice => same fail-open path.
            return score;
        }
        score.labels[*label] = 1.0;
        score.rationale = rationale;
        return score;
    }

private:
    // The user message handed to the judge: a structured JSON view of the
    // routing context — not just the latest text. has_tools/has_images are
    // only present when expose_request_features_ is set (see
    // effective_prompt below for which classifiers that is); when present, an
    // image-only request is visible as has_images=true with empty text and a
    // tool-bearing request as has_tools=true. chars and metadata are always
    // present. `text` is the latest user turn only, per the frozen v1
    // RouteContext contract, so earlier turns cannot skew routing.
    std::string build_context_payload(const RouteContext& request) const {
        json metadata = json::object();
        for (const auto& [key, value] : request.metadata) {
            metadata[key] = value;
        }
        json payload = {
            {"text", request.input},
            {"chars", request.params.chars},
            {"metadata", std::move(metadata)},
        };
        // Withheld entirely (not just disclaimed) unless expose_request_features_
        // is set. When constructed through the policy parser this is only the
        // routing.router sugar's synthesized classifier; the make_classifier(s)
        // helpers default it to true for direct callers.
        if (expose_request_features_) {
            payload["has_tools"] = request.params.has_tools;
            payload["has_images"] = request.params.has_images;
        }
        return payload.dump();
    }

    // The author's prompt describes routing intent; the response contract —
    // input format, candidate vocabulary, and the required JSON shape — is
    // appended here so every llm router speaks the same protocol regardless
    // of authoring.
    //
    // has_tools/has_images reach the judge only for the routing.router sugar's
    // synthesized classifier, the sole decision mechanism there. An
    // author-declared classifier never gets them: next to a has_tools rule it
    // would weigh the same field twice. Compose the leaf in a rule instead.
    std::string effective_prompt() const {
        std::string suffix;
        if (expose_request_features_) {
            suffix =
                "The user message is a JSON object describing the request to "
                "route: {\"text\": latest user turn only, \"has_tools\": "
                "whether the API call includes a non-empty tools parameter, "
                "\"has_images\": whether it includes image content, "
                "\"chars\": byte length of text, \"metadata\": caller routing "
                "hints}. has_tools and has_images describe the request's "
                "FORMAT, not its content: treat either as evidence of intent "
                "or risk only when the routing criteria above explicitly ask "
                "you to condition on tool or image presence; otherwise judge "
                "the request using \"text\" alone. You must choose exactly "
                "one of these models: ";
        } else {
            suffix =
                "The user message is a JSON object describing the request to "
                "route: {\"text\": latest user turn only, \"chars\": byte "
                "length of text, \"metadata\": caller routing hints}. Judge "
                "the request using \"text\" against the routing criteria "
                "above. You must choose exactly one of these models: ";
        }
        for (std::size_t i = 0; i < labels().size(); ++i) {
            if (i > 0) suffix += ", ";
            suffix += labels()[i];
        }
        suffix +=
            ". Respond with ONLY a JSON object of the form "
            "{\"model\": \"<one of the listed names>\", "
            "\"rationale\": \"<one short sentence>\"} and no other text.";
        return prompt_ + "\n\n" + suffix;
    }

    // Parse the model's reply into the structured-choice object. Strict: the
    // trimmed reply must be a JSON object. One leading/trailing ``` fence pair
    // is tolerated and stripped (instruction-tuned models often add it), but
    // the closing fence must END the reply — trailing prose after it violates
    // the "no other text" contract and rejects.
    static json parse_structured_reply(const std::string& reply) {
        std::string text = trim_copy(reply);
        if (text.rfind("```", 0) == 0) {
            const auto first_newline = text.find('\n');
            const auto last_fence = text.rfind("```");
            if (first_newline == std::string::npos || last_fence <= first_newline) {
                return json(nullptr);  // opening fence without a closing fence
            }
            if (!trim_copy(text.substr(last_fence + 3)).empty()) {
                return json(nullptr);  // text after the closing fence
            }
            text = trim_copy(text.substr(first_newline + 1, last_fence - first_newline - 1));
        }
        json parsed = json::parse(text, nullptr, /*allow_exceptions=*/false);
        return parsed.is_discarded() ? json(nullptr) : parsed;
    }

    // Which candidate did the model name? Exact match only, against the
    // structured "model" field. A substring fallback was rejected in review:
    // it can turn contradictory or negated answers into a valid route and
    // weakens the required invalid-choice fallback.
    const std::string* match_label(const std::string& chosen) const {
        for (const auto& label : labels()) {
            if (chosen == label) return &label;
        }
        return nullptr;
    }

private:
    std::string prompt_;
    bool expose_request_features_;
};

} // namespace

namespace routing_internal {

ClassifierTypeDescriptor llm_classifier_type() {
    ClassifierTypeDescriptor descriptor{"llm", [](const json& config, const ClassifierCommon& common) -> ClassifierPtr {
        const std::string& id = common.id;
        const std::string& type = common.type;
        const OnError on_error = common.on_error;
        const bool expose_request_features = common.expose_request_features;
        std::vector<std::string> labels = parse_labels(config, id);
        std::optional<std::string> default_label = parse_default_label(config, labels, id);
        return std::make_shared<LlmClassifier>(
            id, type, config.value("model", ""), config.value("prompt", ""),
            on_error, std::move(labels), std::move(default_label),
            expose_request_features);
    }};
    descriptor.schema = R"json({
      "then": {
        "required": ["model", "prompt", "labels"],
        "properties": { "labels": { "minItems": 1 } }
      }
    })json";
    return descriptor;
}

} // namespace routing_internal

} // namespace lemon
