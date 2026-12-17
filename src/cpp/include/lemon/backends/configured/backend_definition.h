#pragma once

#include "lemon/backend_operation.h"
#include "lemon/recipe_options.h"

#include <map>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

namespace lemon::backends {

enum class DefinitionOrigin { Builtin, External };
struct DefinitionSource {
    std::string file;
    std::string text;
    DefinitionOrigin origin;
};
struct DefinitionDiagnostic {
    std::string code, definition, file, pointer, message;
};
struct Expression {
    enum class Kind { Literal, Ref, Concat, String, Coalesce, Present, Eq, Gt, All, Any, Not, When, ParentPath, PathJoin };
    Kind kind = Kind::Literal;
    json literal;
    std::string reference, type;
    std::optional<json> default_value;
    std::vector<Expression> children;
    std::optional<json> evaluate(const json& context) const;
};
struct OptionHeader {
    std::string option;
    bool omit_nonpositive = false;
};
struct FormatMetadata {
    std::string content_type;
    std::map<std::string, std::string> headers;
    std::map<std::string, OptionHeader> option_headers;
};
struct MultipartPartExtract {
    std::string content_type_prefix;
    std::string boundary_marker;
    std::string missing_error;
};
struct AsyncPreStage {
    std::string path;
    std::string request_field;
    std::string sentinel_value;
    std::string fallback_field;
    std::string fallback_value;
    std::vector<std::pair<std::string, Expression>> set;
};
struct AsyncJobConfig {
    std::string id_field;
    std::string poll_path_template;
    std::string result_path_template;
    std::string status_field;
    std::string done_status;
    std::vector<std::string> terminal_statuses;
    long submit_timeout = 60;
    long poll_timeout = 30;
    long result_timeout = 120;
    long poll_interval_ms = 1000;
    int max_polls = 1200;
    std::optional<MultipartPartExtract> result_extract;
    std::optional<AsyncPreStage> pre_stage;
};
struct CompanionSwapConfig {
    std::string artifact;
    std::string trigger_field;
    std::string skip_if_present;
    std::string target_field;
    std::string missing_artifact_error;
    long deadline_seconds = 300;
    long recovery_seconds = 60;
    std::string endpoint;
    std::string encoding;
    std::vector<std::pair<std::string, Expression>> request_set;
};
struct RequestContextFit {
    std::string tokenize_path;
    int64_t threshold = 8192;
    bool legacy_max_tokens_alias = false;
};
struct StreamingTelemetryConfig {
    bool include_usage = false;
    bool fallback_tps = false;
};
struct CliUpscaleConfig {
    json binary;
    std::string backend_option;
    std::string device_option;
    std::string default_backend;
    std::string rocm_channel_fallback;
    bool install_if_missing = false;
    bool bundled_python_windows = false;
    std::vector<std::string> args;
    std::string factor_flag;
};
struct OperationProgram {
    OperationDescription description;
    std::string kind, method, path, port, codec, handler;
    long timeout_seconds = 0;
    std::vector<std::string> formats;
    std::map<std::string, FormatMetadata> format_metadata;
    std::optional<AsyncJobConfig> async_job;
    std::optional<CompanionSwapConfig> companion_swap;
    std::optional<RequestContextFit> request_context_fit;
    std::optional<StreamingTelemetryConfig> streaming_telemetry;
    std::optional<CliUpscaleConfig> cli_upscale;
    std::string job_kind;
    std::string synthetic_prompt;
    bool include_flow_shift = true;
    bool identity = false;
    bool omit_missing = false;
    std::vector<std::string> remove;
    std::vector<std::pair<std::string, Expression>> set;
    std::vector<std::string> request_hooks, response_hooks;
};
struct BackendDefinition {
    std::string id, recipe, digest;
    DefinitionOrigin origin;
    json records;
    std::map<std::string, Expression> expressions;
    std::vector<OperationProgram> operations;
    std::optional<json> evaluate(const std::string& pointer, const json& context) const;
    json required_value(const std::string& pointer, const json& context) const;
};
struct DefinitionValidationResult {
    std::shared_ptr<const BackendDefinition> definition;
    std::vector<DefinitionDiagnostic> diagnostics;
};
class DefinitionValidationError : public std::runtime_error {
public:
    explicit DefinitionValidationError(std::vector<DefinitionDiagnostic> errors)
        : std::runtime_error("Invalid backend definition"), diagnostics(std::move(errors)) {}
    const std::vector<DefinitionDiagnostic> diagnostics;
};

}
