#include "lemon/backends/configured/backend_definition_store.h"
#include "backend_definition_resources.h"

#include <openssl/evp.h>

#include <algorithm>
#include <regex>
#include <set>
#include <tuple>

namespace lemon::backends {
namespace {

std::string escape(const std::string& token) {
    std::string result;
    for (char c : token) result += c == '~' ? "~0" : c == '/' ? "~1" : std::string(1, c);
    return result;
}
bool type_matches(const json& value, const std::string& type) {
    if (type == "object") return value.is_object();
    if (type == "array") return value.is_array();
    if (type == "string") return value.is_string();
    if (type == "integer") return value.is_number_integer();
    if (type == "number") return value.is_number();
    if (type == "boolean") return value.is_boolean();
    return type == "null" && value.is_null();
}

class Validator {
public:
    Validator(const DefinitionSource& input, DefinitionValidationResult& output)
        : source(input), result(output) {}
    void error(const std::string& code, const std::string& pointer, const std::string& message) {
        if (result.diagnostics.size() < 100) result.diagnostics.push_back({code, id, source.file, pointer, message});
    }
    void schema(const json& value, const json& rule, const json& root, const std::string& pointer, size_t depth = 0) {
        if (depth > 128) { error("limit_exceeded", pointer, "Structural depth exceeded"); return; }
        if (rule.contains("$ref")) { schema(value, root.at(json::json_pointer(rule["$ref"].get<std::string>().substr(1))), root, pointer, depth + 1); return; }
        for (const auto* alternatives : {"anyOf", "oneOf"}) {
            if (!rule.contains(alternatives)) continue;
            size_t matches = 0;
            for (const auto& option : rule[alternatives]) {
                DefinitionValidationResult probe;
                Validator validator(source, probe);
                validator.schema(value, option, root, pointer, depth + 1);
                if (probe.diagnostics.empty()) ++matches;
            }
            if (!matches || (std::string(alternatives) == "oneOf" && matches != 1)) error("invalid_shape", pointer, "No unique valid structural alternative");
            return;
        }
        if (rule.contains("type")) {
            const auto types = rule["type"].is_array() ? rule["type"] : json::array({rule["type"]});
            bool valid = false;
            for (const auto& type : types) valid |= type_matches(value, type.get<std::string>());
            if (!valid) { error("invalid_type", pointer, "Incorrect value type"); return; }
        }
        if (rule.contains("const") && value != rule["const"]) error("invalid_value", pointer, "Incorrect constant");
        if (rule.contains("enum") && std::find(rule["enum"].begin(), rule["enum"].end(), value) == rule["enum"].end()) error("invalid_value", pointer, "Unknown enum value");
        if (value.is_string()) {
            const auto text = value.get<std::string>();
            if (rule.contains("minLength") && text.size() < rule["minLength"].get<size_t>()) error("invalid_value", pointer, "String too short");
            if (rule.contains("pattern") && !std::regex_match(text, std::regex(rule["pattern"].get<std::string>()))) error("invalid_value", pointer, "Invalid identifier or digest");
        }
        if (value.is_number()) {
            if (rule.contains("minimum") && value < rule["minimum"]) error("invalid_value", pointer, "Below minimum");
            if (rule.contains("maximum") && value > rule["maximum"]) error("invalid_value", pointer, "Above maximum");
        }
        if (value.is_array()) {
            if (rule.contains("minItems") && value.size() < rule["minItems"].get<size_t>()) error("invalid_value", pointer, "Array too short");
            if (rule.contains("maxItems") && value.size() > rule["maxItems"].get<size_t>()) error("invalid_value", pointer, "Array too long");
            for (size_t i = 0; i < value.size(); ++i) {
                if (rule.value("uniqueItems", false)) for (size_t j = 0; j < i; ++j) if (value[i] == value[j]) error("duplicate_value", pointer + "/" + std::to_string(i), "Duplicate array value");
                if (rule.contains("items")) schema(value[i], rule["items"], root, pointer + "/" + std::to_string(i), depth + 1);
            }
        }
        if (value.is_object()) {
            for (const auto& key : rule.value("required", json::array())) if (!value.contains(key.get<std::string>())) error("required", pointer + "/" + escape(key.get<std::string>()), "Required field absent");
            const auto properties = rule.value("properties", json::object());
            for (const auto& [key, field] : value.items()) {
                const auto path = pointer + "/" + escape(key);
                if (properties.contains(key)) schema(field, properties[key], root, path, depth + 1);
                else if (rule.contains("additionalProperties")) {
                    if (rule["additionalProperties"].is_object()) schema(field, rule["additionalProperties"], root, path, depth + 1);
                    else if (rule["additionalProperties"] == false) error("unknown_key", path, "Unknown field");
                }
            }
        }
    }
    Expression compile(const json& value, const std::string& pointer, size_t depth = 0) {
        Expression expression;
        if (++nodes > 4096 || depth > 32) { error("limit_exceeded", pointer, "Expression depth/node limit exceeded"); return expression; }
        if (!value.is_object()) { expression.literal = value; return expression; }
        using K = Expression::Kind;
        if (value.contains("literal")) { expression.literal = value["literal"]; return expression; }
        if (value.contains("ref")) {
            expression.kind = K::Ref;
            expression.reference = value["ref"];
            expression.type = value.value("type", "");
            if (value.contains("default")) expression.default_value = value["default"];
            pointer_valid(expression.reference, pointer + "/ref", false);
            const auto slash = expression.reference.find('/', 1);
            const auto root = expression.reference.substr(0, slash);
            const std::set<std::string> roots = {"/options", "/model", "/artifacts", "/platform", "/install", "/launch", "/request"};
            if (!roots.count(root)) error("invalid_reference", pointer + "/ref", "Unknown expression context root");
            if (expression.default_value && !expression.type.empty() && !type_matches(*expression.default_value, expression.type)) error("invalid_type", pointer + "/default", "Reference default has wrong type");
            return expression;
        }
        const auto& entry = *value.begin();
        const auto name = value.begin().key();
        const std::map<std::string, K> kinds = {{"concat", K::Concat}, {"string", K::String}, {"coalesce", K::Coalesce}, {"present", K::Present}, {"eq", K::Eq}, {"gt", K::Gt}, {"all", K::All}, {"any", K::Any}, {"not", K::Not},
            {"when", K::When}, {"parent_path", K::ParentPath}, {"path_join", K::PathJoin}};
        expression.kind = kinds.at(name);
        if (name == "string" || name == "present" || name == "not" || name == "parent_path") expression.children.push_back(compile(entry, pointer + "/" + name, depth + 1));
        else for (size_t i = 0; i < entry.size(); ++i) expression.children.push_back(compile(entry[i], pointer + "/" + name + "/" + std::to_string(i), depth + 1));
        if (name == "present" && expression.children.front().kind != K::Ref) error("invalid_expression", pointer, "present requires a reference");
        return expression;
    }
    void pointer_valid(const std::string& text, const std::string& pointer, bool allow_root) {
        try {
            json::json_pointer parsed(text);
            if ((!allow_root && text.empty()) || (!text.empty() && text[0] != '/')) throw std::invalid_argument("Invalid pointer");
        } catch (const std::exception&) { error("invalid_pointer", pointer, "Invalid JSON pointer"); }
    }
    void hook(const json& selection, const std::string& pointer, const std::string& stage, const std::string& operation = "") {
        if (source.origin != DefinitionOrigin::Builtin) { error("reserved_hook", pointer + "/id", "Compiled hooks are reserved for built-in definitions"); return; }
        const auto& manifest = installed_hook_manifest();
        if (std::none_of(manifest.begin(), manifest.end(), [&](const auto& hook) { return hook.id == selection["id"] && hook.stage == stage && hook.operation == operation; })) {
            error(stage == "operation" || stage == "sink_operation" ? "unknown_handler" : "unknown_hook", pointer + "/id", "Hook implementation is not installed");
        } else if (!selection["params"].empty()) error("invalid_value", pointer + "/params", "Hook accepts no parameters");
    }
    std::vector<std::string> hook_ids(const json& selections, const std::string& pointer, const std::string& stage) {
        std::vector<std::string> ids;
        for (size_t i = 0; i < selections.size(); ++i) {
            hook(selections[i], pointer + "/" + std::to_string(i), stage);
            ids.push_back(selections[i]["id"]);
        }
        return ids;
    }
    void expression(BackendDefinition& definition, const std::string& pointer) {
        definition.expressions.emplace(pointer, compile(definition.records.at(json::json_pointer(pointer)), pointer));
    }
    void relationships(BackendDefinition& definition) {
        auto& doc = definition.records;
        const bool is_remote = doc["kind"] == "remote";
        if (is_remote) {
            if (doc.contains("launch") || !doc.contains("remote")) { error("invalid_relationship", "/remote", "Remote definition requires only remote"); return; }
        } else {
            if (!doc.contains("launch") || doc.contains("remote")) { error("invalid_relationship", "/launch", "Local definition requires only launch"); return; }
        }
        auto& metadata = doc["metadata"];
        for (const auto* key : {"display_name", "server_name", "binary"}) if (!metadata.contains(key)) error("required", std::string("/metadata/") + key, "Local metadata required");
        metadata["log_category"] = metadata.value("log_category", metadata.value("server_name", ""));
        metadata["log_level_policy"] = metadata.value("log_level_policy", "passthrough");
        metadata["options"] = metadata.value("options", json::array());
        std::set<std::string> generated_keys;
        if (metadata.value("selectable_backend", false)) generated_keys.insert("backend");
        if (metadata.value("takes_args", false)) generated_keys.insert("args");
        for (const auto& variant : metadata.value("arg_variants", json::array())) generated_keys.insert(variant.get<std::string>() + "_args");
        for (const auto& variant : metadata.value("bin_variants", json::array())) generated_keys.insert(variant.get<std::string>() + "_bin");
        const auto extra = metadata.value("config_extra", json::object());
        for (const auto& [key, value] : extra.items()) if (generated_keys.count(key) && !value.is_string()) error("invalid_type", "/metadata/config_extra/" + escape(key), "Generated config field type mismatch");
        const auto declared_modes = metadata.value("supported_modes", json::array({"chat"}));
        for (const auto& mode : declared_modes) {
            ModelType type;
            if (!deployment_mode_of(mode.get<std::string>(), type)) error("invalid_value", "/metadata/supported_modes", "Unknown deployment mode");
        }
        const auto required_roles = metadata.value("required_checkpoints", json::array({"main"}));
        const auto optional_roles = metadata.value("optional_checkpoints", json::array());
        for (size_t i = 0; i < optional_roles.size(); ++i)
            if (std::find(required_roles.begin(), required_roles.end(), optional_roles[i]) != required_roles.end())
                error("invalid_relationship", "/metadata/optional_checkpoints/" + std::to_string(i), "Checkpoint role is already required");
        std::set<std::string> option_names;
        for (size_t i = 0; i < metadata["options"].size(); ++i) {
            auto& option = metadata["options"][i];
            const std::string p = "/metadata/options/" + std::to_string(i);
            const std::string name = option["name"];
            if (!option_names.insert(name).second) error("option_collision", p + "/name", "Duplicate option ownership");
            const std::set<std::string> reserved = {"model", "model_name", "prompt", "stream", "recipe", "checkpoints", "backend", "type", "save_options", "dry_run", "messages", "input", "instructions", "tools", "tool_choice", "temperature", "top_p", "max_tokens", "response_format", "audio", "image", "file", "n", "seed", "stop", "user"};
            if (reserved.count(name)) error("option_collision", p + "/name", "Reserved option name");
            if (source.origin == DefinitionOrigin::External && !option.value("cli_flag", "").empty()) error("invalid_value", p + "/cli_flag", "External named flags are forbidden");
            const auto sentinels = option.value("unset_values", json::array({nullptr}));
            for (const auto& value : sentinels) if (value.is_object() || value.is_array()) error("invalid_type", p + "/unset_values", "Option unset values must be scalar");
            auto valid = [&](const json& value) { return type_matches(value, option["value_type"]) || std::find(sentinels.begin(), sentinels.end(), value) != sentinels.end(); };
            if (!valid(option["default_value"])) error("invalid_type", p + "/default_value", "Option default type mismatch");
            for (const auto& value : option.value("enum", json::array())) if (!valid(value)) error("invalid_type", p + "/enum", "Option enum type mismatch");
            for (const auto& value : option.value("enum", json::array())) {
                if (std::find(sentinels.begin(), sentinels.end(), value) != sentinels.end()) continue;
                if ((option.contains("minimum") && (!value.is_number() || value < option["minimum"])) ||
                    (option.contains("maximum") && (!value.is_number() || value > option["maximum"]))) error("invalid_value", p + "/enum", "Enum value outside option bounds");
            }
            const auto default_value = option["default_value"];
            const bool sentinel = std::find(sentinels.begin(), sentinels.end(), default_value) != sentinels.end();
            if (!sentinel) {
                if (option.contains("enum") && std::find(option["enum"].begin(), option["enum"].end(), default_value) == option["enum"].end()) error("invalid_value", p + "/default_value", "Default absent from enum");
                if (option.contains("minimum") && (!default_value.is_number() || default_value < option["minimum"])) error("invalid_value", p + "/default_value", "Default below minimum");
                if (option.contains("maximum") && (!default_value.is_number() || default_value > option["maximum"])) error("invalid_value", p + "/default_value", "Default above maximum");
            }
            if (option.contains("minimum") && option.contains("maximum") && option["minimum"] > option["maximum"]) error("invalid_value", p, "Option bounds reversed");
            if (option.contains("ui") && option["ui"]["control"] == "select") {
                const bool choices = option["ui"].contains("choices");
                if (choices == option.contains("enum")) error("invalid_relationship", p + "/ui", "Select requires one choice source");
                if (choices && doc["launch"]["backend"].value("option", "") != name) error("invalid_relationship", p + "/ui/choices", "Only backend option uses supported_backends");
            }
        }
        std::set<std::string> ports;
        std::map<std::string, int> spans;
        if (!is_remote) {
            const auto& launch = doc["launch"];
            const auto& order = launch["prepare_order"];
            auto position = [&](const char* name) { return std::find(order.begin(), order.end(), name); };
            const bool install_phase = position("install") != order.end();
            const bool complete = position("artifacts") != order.end() && position("program") != order.end() && position("ports") != order.end();
            const bool installs_first = install_phase ? position("backend") < position("install") && position("install") < position("program") && position("install") < position("ports") : position("program") < position("ports");
            if (!complete || !(position("backend") < position("program") && installs_first)) error("invalid_relationship", "/launch/prepare_order", "Preparation dependency order violated");
            if (install_phase && (launch["program"]["source"] != "managed" || (doc["install"]["strategy"] != "github_release" && doc["install"]["strategy"] != "direct_url"))) error("invalid_relationship", "/launch/prepare_order", "Separate installation requires a managed release program");
            if (position("custom_args") != order.end() && !launch.contains("custom_args")) error("invalid_relationship", "/launch/prepare_order", "A custom_args phase requires custom_args");
            if (launch.contains("no_gpu_args") && (!launch.contains("device_by_backend") || !launch.contains("custom_args"))) error("invalid_relationship", "/launch/no_gpu_args", "no_gpu_args requires device_by_backend and custom_args");
            const auto top_hooks = doc.value("hooks", json::object());
            if ((position("hook") != order.end()) != top_hooks.contains("launch")) error("invalid_relationship", "/launch/prepare_order", "A hook phase requires exactly one launch hook");
            if (top_hooks.contains("launch")) hook(top_hooks["launch"], "/hooks/launch", "launch");
            if (top_hooks.contains("start_failure")) hook(top_hooks["start_failure"], "/hooks/start_failure", "start_failure");
            if (launch["backend"].contains("option") && !option_names.count(launch["backend"]["option"])) error("invalid_reference", "/launch/backend/option", "Undeclared option");
            if (launch["backend"].contains("option") && launch["backend"].value("fallback", "first_supported") == "first_supported" && !launch["backend"].contains("on_empty")) error("required", "/launch/backend/on_empty", "Fallback requires on_empty");
            for (size_t i = 0; i < launch["ports"].size(); ++i) {
                const auto& port = launch["ports"][i];
                const std::string p = "/launch/ports/" + std::to_string(i);
                if (!ports.insert(port["name"]).second) error("duplicate_value", p + "/name", "Duplicate port");
                const auto strategy = port.value("strategy", "standard");
                if ((strategy != "probe" && (port.contains("span") || port.contains("attempts"))) || (strategy != "offset" && (port.contains("base") || port.contains("offset")))) error("invalid_relationship", p, "Port fields do not match its strategy");
                if (strategy == "probe") spans[port["name"]] = port.value("span", 1);
                if (strategy == "offset" && (!port.contains("base") || !port.contains("offset") || !spans.count(port["base"]) || port["offset"].get<int>() >= spans[port["base"]])) error("invalid_reference", p + "/base", "Offset ports lie inside an earlier probed span");
            }
            if (!ports.count(launch["readiness"]["port"]) || launch["watchdog"]["port"] != launch["readiness"]["port"] || launch["watchdog"]["path"] != launch["readiness"]["path"]) error("invalid_relationship", "/launch/watchdog", "Readiness/watchdog must share a declared endpoint");
            for (size_t i = 0; i < launch["argv"].size(); ++i) {
                const std::string p = "/launch/argv/" + std::to_string(i);
                if (launch["argv"][i].contains("when")) expression(definition, p + "/when");
                for (size_t j = 0; j < launch["argv"][i]["args"].size(); ++j) expression(definition, p + "/args/" + std::to_string(j));
            }
            std::set<std::string> environment;
            const auto entries = launch["environment"].value("set", json::array());
            for (size_t i = 0; i < entries.size(); ++i) {
                const std::string p = "/launch/environment/set/" + std::to_string(i);
                if (!environment.insert(entries[i]["name"]).second) error("duplicate_value", p + "/name", "Duplicate environment variable");
                expression(definition, p + "/value");
            }
            if (launch["program"].contains("missing_error")) expression(definition, "/launch/program/missing_error");
        }
        const auto artifacts = doc.value("artifacts", json::object());
        for (const auto& [name, artifact] : artifacts.items()) {
            const std::string p = "/artifacts/" + escape(name);
            const auto cache = artifact.value("cache_resolution", "default");
            const auto import_mode = artifact.value("import_resolution", "default");
            if (cache == "sentinel_directory" || cache == "sentinel_file" || import_mode == "sentinel_directory") {
                const std::string sentinel = artifact.value("sentinel", "");
                if (sentinel.empty() || sentinel == "." || sentinel == ".." || sentinel.find_first_of("/\\:") != std::string::npos || sentinel.find('\0') != std::string::npos) {
                    error("invalid_relationship", p + "/sentinel", "Sentinel must be a nonempty single filename");
                }
                if (artifact.value("selection", "") != "first_existing") error("unsupported_feature", p + "/selection", "Sentinel selection must be first_existing");
            }
            if (cache == "extension_file" || import_mode == "extension_file") {
                const std::string ext = artifact.value("extension", "");
                if (ext.empty() || ext.find_first_of("/\\:") != std::string::npos || ext.find('\0') != std::string::npos) {
                    error("invalid_relationship", p + "/extension", "Extension must be a nonempty filename suffix");
                }
                if (cache == "extension_file" && artifact.contains("selection") && artifact["selection"] != "sorted_first") {
                    error("unsupported_feature", p + "/selection", "Extension selection must be sorted_first");
                }
            }
            if (artifact.contains("acquire_on_backends") && !artifact.value("acquires_lazily", false)) {
                error("invalid_relationship", p + "/acquire_on_backends", "Backend acquisition filter requires acquires_lazily");
            }
            if (artifact.contains("files_from")) {
                if (artifact["role"] != "main" || artifact.contains("files") || !artifact.contains("files_error")) error("invalid_relationship", p + "/files_from", "Variant directory selection owns main-checkpoint files");
                else expression(definition, p + "/files_error");
            } else if (artifact.contains("files_error")) error("invalid_relationship", p + "/files_error", "File errors require variant directory selection");
            if (artifact.contains("companion_placement") && artifact["role"] != "main") error("invalid_relationship", p + "/companion_placement", "Companion placement applies to the main checkpoint");
            if (artifact.contains("missing_error")) expression(definition, p + "/missing_error");
            else if (artifact.value("required", true)) error("required", p + "/missing_error", "Load artifact error is required");
            if (artifact.contains("hook") != (artifact["strategy"] == "hook")) error("invalid_relationship", p + "/hook", "Artifact hook requires the hook strategy");
            else if (artifact.contains("hook")) {
                hook(artifact["hook"], p + "/hook", "artifacts");
                if (artifact["role"] != "main" || artifact.contains("files") || artifact.value("cache_resolution", "default") != "default" || artifact.value("import_resolution", "default") != "default") {
                    error("invalid_relationship", p + "/hook", "Artifact hooks own main-checkpoint resolution");
                }
            }
        }
        auto& install = doc["install"];
        if (install["strategy"] == "hook" || install.contains("hook")) error("unknown_hook", "/install/hook", "Install hook not installed");
        install["cases"] = install.value("cases", json::array());
        if ((install["strategy"] == "github_release" || install["strategy"] == "direct_url") && install["cases"].empty()) error("required", "/install/cases", "Release cases required");
        for (size_t i = 0; i < install["cases"].size(); ++i) {
            const std::string p = "/install/cases/" + std::to_string(i);
            if (install["strategy"] == "github_release" && !install["cases"][i].contains("repo")) error("required", p + "/repo", "GitHub release case requires repo");
            if (install["strategy"] == "direct_url" && !install["cases"][i].contains("url")) error("required", p + "/url", "Direct URL install case requires url");
            if (install.value("supports_split_archive", false) && install["cases"][i].contains("sha256")) error("unsupported_feature", p + "/sha256", "Combined split archive digest is not installed");
            expression(definition, p + "/filename");
            if (install["cases"][i].contains("url")) expression(definition, p + "/url");
            if (install["cases"][i].contains("archive_subdir")) expression(definition, p + "/archive_subdir");
            if (install["cases"][i].contains("version_override")) expression(definition, p + "/version_override");
            if (install["cases"][i].contains("version_prefix_error")) expression(definition, p + "/version_prefix_error");
            for (size_t j = 0; j < i; ++j) {
                bool overlap = true;
                for (const auto* axis : {"backend", "os", "machine_arch", "arch"}) {
                    const auto& left = install["cases"][i]; const auto& right = install["cases"][j];
                    if (!left.contains(axis) || !right.contains(axis)) continue;
                    bool intersects = false;
                    for (const auto& item : left[axis]) intersects |= std::find(right[axis].begin(), right[axis].end(), item) != right[axis].end();
                    overlap &= intersects;
                }
                if (overlap) error("selector_overlap", p, "Install selectors overlap");
            }
        }
        const auto install_errors = install.value("errors", json::object());
        for (const auto& [key, value] : install_errors.items()) expression(definition, "/install/errors/" + key);
        const auto hooks = doc.value("hooks", json::object());
        for (const auto& [stage, selection] : hooks.items()) if (stage != "launch" && stage != "start_failure") error("unknown_hook", "/hooks/" + stage + "/id", "Hook implementation is not installed");
        for (size_t i = 0; i < doc.value("rationale", json::array()).size(); ++i) {
            const std::string p = "/rationale/" + std::to_string(i) + "/subject";
            const std::string subject = doc["rationale"][i]["subject"];
            pointer_valid(subject, p, true);
            try { if (!doc.contains(json::json_pointer(subject))) error("invalid_reference", p, "Rationale subject absent"); } catch (...) {}
        }
        for (size_t i = 0; i < doc["operations"].size(); ++i) {
            const auto& record = doc["operations"][i];
            const std::string p = "/operations/" + std::to_string(i);
            OperationProgram program;
            BackendOperation operation = BackendOperation::Count;
            if (!parse_backend_operation(record["operation"].get<std::string>(), operation)) error("unknown_operation", p + "/operation", "Unknown operation");
            const std::string delivery = record["delivery"];
            const auto mode = delivery == "buffered" ? OperationDelivery::Buffered : delivery == "streaming" ? OperationDelivery::Streaming : OperationDelivery::Realtime;
            ModelTypeMask mask = 0;
            const std::map<std::string, ModelType> modes = {{"chat", ModelType::LLM}, {"embedding", ModelType::EMBEDDING}, {"reranking", ModelType::RERANKING}, {"transcription", ModelType::TRANSCRIPTION}, {"image", ModelType::IMAGE}, {"tts", ModelType::TTS}, {"audio-generation", ModelType::AUDIO_GENERATION}, {"classification", ModelType::CLASSIFICATION}, {"mesh", ModelType::MESH}};
            for (const auto& value : record["model_modes"]) {
                const auto name = value.get<std::string>();
                const auto found = modes.find(name);
                const auto bit = name == "*" ? k_all_operation_model_types : found == modes.end() ? 0 : operation_model_type_mask(found->second);
                if (!bit) error("invalid_value", p + "/model_modes", "Unknown model mode");
                if (mask & bit) error("operation_overlap", p + "/model_modes", "Duplicate mode");
                mask |= bit;
            }
            program.description = {operation, mode, mask, OperationProvenance::Implemented};
            if (!mask || !valid_operation_delivery(operation, mode)) error("unsupported_feature", p, "Invalid operation/delivery/modes");
            if (record.contains("transport") == record.contains("handler")) error("invalid_relationship", p, "Exactly one transport or handler required");
            if (record.contains("handler")) {
                const bool media = operation == BackendOperation::Model3DGeneration || operation == BackendOperation::TextToSpeech || operation == BackendOperation::AudioGeneration;
                hook(record["handler"], p + "/handler", media ? "sink_operation" : "operation", record["operation"]);
                program.handler = record["handler"]["id"];
                if (mode != OperationDelivery::Buffered) error("unsupported_feature", p + "/delivery", "Operation handlers serve buffered delivery");
            }
            if (record.contains("transport")) {
                const auto& transport = record["transport"];
                program.kind = transport["kind"]; program.method = transport["method"]; program.path = transport["path"]; program.port = transport["port"];
                if (!is_remote) {
                    const auto& launch = doc["launch"];
                    if (program.kind != "realtime" && program.port != launch["readiness"]["port"].get<std::string>()) error("unsupported_feature", p + "/transport/port", "Multiple HTTP service ports are not installed");
                    if (!ports.count(program.port)) error("invalid_reference", p + "/transport/port", "Undeclared transport port");
                }
                if (program.path.empty() || program.path[0] != '/' || program.path.find("://") != std::string::npos) error("invalid_value", p + "/transport/path", "Relative endpoint path required");
                program.timeout_seconds = transport["timeout"] == "global" ? 0 : transport["timeout"].get<long>();
                program.codec = transport.value("response_codec", transport.value("stream_codec", ""));
                const bool json_operation = operation <= BackendOperation::Reranking || operation == BackendOperation::Slots || operation == BackendOperation::SlotAction || operation == BackendOperation::Tokenize;
                const bool json_transport = program.kind == "http_json" && mode == OperationDelivery::Buffered && json_operation && program.codec == "json.v1" && !transport.contains("stream_codec");
                const bool sse_transport = program.kind == "http_sse" && mode == OperationDelivery::Streaming && operation <= BackendOperation::Responses && program.codec == "openai_sse.v1" && !transport.contains("response_codec");
                const bool remote_json_transport = is_remote && program.kind == "remote_openai_json" && mode == OperationDelivery::Buffered && (operation == BackendOperation::ChatCompletion || operation == BackendOperation::Completion) && program.codec == "json.v1";
                const bool remote_sse_transport = is_remote && program.kind == "remote_openai_sse" && mode == OperationDelivery::Streaming && (operation == BackendOperation::ChatCompletion || operation == BackendOperation::Completion) && program.codec == "openai_sse.v1";
                const bool flm_json_transport = program.kind == "flm_json" && mode == OperationDelivery::Buffered && (operation == BackendOperation::ChatCompletion || operation == BackendOperation::Completion || operation == BackendOperation::Embeddings) && program.codec == "json.v1";
                const bool flm_sse_transport = program.kind == "flm_sse" && mode == OperationDelivery::Streaming && (operation == BackendOperation::ChatCompletion || operation == BackendOperation::Completion) && program.codec == "openai_sse.v1";
                const bool flm_transcription_transport = program.kind == "flm_transcription" && mode == OperationDelivery::Buffered && operation == BackendOperation::Transcription && program.codec == "transcription_body.v1";
                const bool loom_json_transport = program.kind == "loom_chat_json" && mode == OperationDelivery::Buffered && operation == BackendOperation::ChatCompletion && program.codec == "json.v1";
                const bool loom_sse_transport = program.kind == "loom_chat_sse" && mode == OperationDelivery::Streaming && operation == BackendOperation::ChatCompletion && program.codec == "openai_sse.v1";
                const bool media_operation = (operation == BackendOperation::AudioGeneration && mode == OperationDelivery::Buffered) || operation == BackendOperation::TextToSpeech;
                const bool bytes_transport = program.kind == "http_bytes" && media_operation && program.codec == "raw_bytes.v1" && !transport.contains("response_codec");
                const bool async_job_transport = program.kind == "http_async_job" && operation == BackendOperation::AudioGeneration && mode == OperationDelivery::Buffered && program.codec == "raw_bytes.v1" && !transport.contains("response_codec") && transport.contains("async_job");
                const bool multipart_transport = program.kind == "multipart" && operation == BackendOperation::Transcription && mode == OperationDelivery::Buffered && program.codec == "transcription_body.v1" && !transport.contains("stream_codec");
                const bool sdcpp_json_transport = program.kind == "sdcpp_image_json" && operation == BackendOperation::ImageGeneration && mode == OperationDelivery::Buffered && program.codec == "json.v1";
                const bool sdcpp_multipart_transport = program.kind == "sdcpp_image_multipart" && (operation == BackendOperation::ImageEdits || operation == BackendOperation::ImageVariations) && mode == OperationDelivery::Buffered && program.codec == "json.v1";
                const bool thenoise_job_transport = program.kind == "thenoise_job" && ((operation == BackendOperation::ImageGeneration || operation == BackendOperation::ImageEdits) && program.codec == "json.v1" || (operation == BackendOperation::Model3DGeneration && program.codec == "raw_bytes.v1")) && mode == OperationDelivery::Buffered && transport.contains("job_kind");
                const bool cli_upscale_transport = program.kind == "cli_upscale" && operation == BackendOperation::Upscale && mode == OperationDelivery::Buffered && program.codec == "base64.v1" && transport.contains("cli_upscale");
                const bool realtime_transport = program.kind == "realtime" && operation == BackendOperation::StreamingTranscription && program.codec == "jsonl.v1" && program.path == "/" && !transport.contains("response_codec");
                const auto method = realtime_transport ? "TCP" : cli_upscale_transport ? "CLI" : operation == BackendOperation::Slots ? "GET" : "POST";
                if (transport.contains("async_job") && program.kind != "http_async_job") error("invalid_relationship", p + "/transport/async_job", "Async job configuration requires http_async_job transport");
                if (program.method != method || !(json_transport || sse_transport || remote_json_transport || remote_sse_transport || flm_json_transport || flm_sse_transport || flm_transcription_transport || loom_json_transport || loom_sse_transport || bytes_transport || async_job_transport || multipart_transport || sdcpp_json_transport || sdcpp_multipart_transport || thenoise_job_transport || cli_upscale_transport || realtime_transport)) error("unsupported_feature", p + "/transport", "Executable transport/codec/adapter combination not installed");
                program.job_kind = transport.value("job_kind", "");
                program.synthetic_prompt = transport.value("synthetic_prompt", "");
                program.include_flow_shift = transport.value("include_flow_shift", true);
                if (cli_upscale_transport) {
                    const auto& cli = transport["cli_upscale"];
                    CliUpscaleConfig cfg;
                    if (cli.contains("binary")) cfg.binary = cli["binary"];
                    cfg.backend_option = cli.value("backend_option", "");
                    cfg.device_option = cli.value("device_option", "");
                    cfg.default_backend = cli.value("default_backend", "");
                    cfg.rocm_channel_fallback = cli.value("rocm_channel_fallback", "");
                    cfg.install_if_missing = cli.value("install_if_missing", false);
                    cfg.bundled_python_windows = cli.value("bundled_python_windows", false);
                    cfg.args = cli["args"].get<std::vector<std::string>>();
                    cfg.factor_flag = cli.value("factor_flag", "");
                    program.cli_upscale = std::move(cfg);
                }
                if (async_job_transport) {
                    const auto& job = transport["async_job"];
                    AsyncJobConfig cfg;
                    cfg.id_field = job["id_field"];
                    cfg.poll_path_template = job["poll_path_template"];
                    cfg.result_path_template = job["result_path_template"];
                    cfg.status_field = job["status_field"];
                    cfg.done_status = job["done_status"];
                    cfg.terminal_statuses = job["terminal_statuses"].get<std::vector<std::string>>();
                    cfg.submit_timeout = job["submit_timeout"];
                    cfg.poll_timeout = job["poll_timeout"];
                    cfg.result_timeout = job["result_timeout"];
                    cfg.poll_interval_ms = job["poll_interval_ms"];
                    cfg.max_polls = job["max_polls"];
                    if (cfg.poll_path_template.empty() || cfg.poll_path_template[0] != '/' || cfg.poll_path_template.find("{id}") == std::string::npos) error("invalid_value", p + "/transport/async_job/poll_path_template", "Poll path template requires leading '/' and {id}");
                    if (cfg.result_path_template.empty() || cfg.result_path_template[0] != '/' || cfg.result_path_template.find("{id}") == std::string::npos) error("invalid_value", p + "/transport/async_job/result_path_template", "Result path template requires leading '/' and {id}");
                    if (job.contains("result_extract")) {
                        const auto& ex = job["result_extract"];
                        cfg.result_extract = MultipartPartExtract{ex["content_type_prefix"], ex["boundary_marker"], ex["missing_error"]};
                    }
                    if (job.contains("pre_stage")) {
                        const auto& pre = job["pre_stage"];
                        AsyncPreStage stage;
                        stage.path = pre["path"];
                        if (stage.path.empty() || stage.path[0] != '/') error("invalid_value", p + "/transport/async_job/pre_stage/path", "Pre-stage path requires leading '/'");
                        stage.request_field = pre["request_field"];
                        stage.sentinel_value = pre["sentinel_value"];
                        stage.fallback_field = pre["fallback_field"];
                        stage.fallback_value = pre["fallback_value"];
                        const auto pre_set = pre.value("set", json::object());
                        for (const auto& [destination, value] : pre_set.items()) {
                            const std::string sp = p + "/transport/async_job/pre_stage/set/" + escape(destination);
                            pointer_valid(destination, sp, false);
                            stage.set.emplace_back(destination, compile(value, sp));
                        }
                        cfg.pre_stage = std::move(stage);
                    }
                    program.async_job = std::move(cfg);
                }
            }
            for (const auto& previous : definition.operations) if (previous.description.operation == operation && previous.description.delivery == mode && (previous.description.model_types & mask)) error("operation_overlap", p, "Overlapping operation cells");
            const auto& request = record["request"];
            program.identity = request["base"] == "identity";
            program.omit_missing = request.value("omit_missing", false);
            program.remove = request.value("remove", std::vector<std::string>{});
            program.request_hooks = hook_ids(request.value("hooks", json::array()), p + "/request/hooks", "request");
            program.response_hooks = hook_ids(record.value("response", json::object()).value("hooks", json::array()), p + "/response/hooks", "response");
            if (!program.response_hooks.empty() && program.kind != "http_json") error("invalid_relationship", p + "/response/hooks", "Response hooks require a JSON transport");
            for (const auto& path : program.remove) pointer_valid(path, p + "/request/remove", false);
            std::vector<std::string> destinations;
            const auto assignments = request.value("set", json::object());
            for (const auto& [destination, value] : assignments.items()) {
                const std::string path = p + "/request/set/" + escape(destination);
                pointer_valid(destination, path, false);
                for (const auto& prior : destinations) if (destination.rfind(prior + "/", 0) == 0 || prior.rfind(destination + "/", 0) == 0) error("mapping_overlap", path, "Overlapping destinations");
                destinations.push_back(destination);
                program.set.emplace_back(destination, compile(value, path));
            }
            program.formats = record.value("formats", std::vector<std::string>{});
            const auto formats = record.value("format_metadata", json::object());
            for (const auto& [format, metadata] : formats.items()) {
                FormatMetadata fm{metadata.value("content_type", ""), metadata.value("headers", std::map<std::string, std::string>{}), {}};
                const auto option_headers = metadata.value("option_headers", json::object());
                for (const auto& [header, opt] : option_headers.items()) {
                    const std::string opt_name = opt["option"];
                    if (!option_names.count(opt_name)) error("invalid_reference", p + "/format_metadata/" + escape(format) + "/option_headers/" + escape(header), "Undeclared option");
                    fm.option_headers.emplace(header, OptionHeader{opt_name, opt.value("omit_nonpositive", false)});
                }
                program.format_metadata.emplace(format, std::move(fm));
            }
            if (record.contains("companion_swap")) {
                const auto& swap = record["companion_swap"];
                CompanionSwapConfig cfg;
                cfg.artifact = swap["artifact"];
                if (!artifacts.contains(cfg.artifact)) error("invalid_reference", p + "/companion_swap/artifact", "Undeclared companion artifact");
                cfg.trigger_field = swap["trigger_field"];
                cfg.skip_if_present = swap.value("skip_if_present", "");
                cfg.target_field = swap["target_field"];
                cfg.missing_artifact_error = swap["missing_artifact_error"];
                cfg.deadline_seconds = swap["deadline_seconds"];
                cfg.recovery_seconds = swap["recovery_seconds"];
                cfg.endpoint = swap["endpoint"];
                if (cfg.endpoint.empty() || cfg.endpoint[0] != '/') error("invalid_value", p + "/companion_swap/endpoint", "Companion endpoint requires leading '/'");
                cfg.encoding = swap["encoding"];
                for (const auto& [destination, value] : swap["request_set"].items()) {
                    const std::string sp = p + "/companion_swap/request_set/" + escape(destination);
                    pointer_valid(destination, sp, false);
                    cfg.request_set.emplace_back(destination, compile(value, sp));
                }
                program.companion_swap = std::move(cfg);
            }
            if (record.contains("request_context_fit")) {
                const auto& fit = record["request_context_fit"];
                program.request_context_fit = RequestContextFit{
                    fit["tokenize_path"].get<std::string>(),
                    fit["threshold"].get<int64_t>(),
                    fit.value("legacy_max_tokens_alias", false)
                };
            }
            if (record.contains("streaming_telemetry")) {
                const auto& st = record["streaming_telemetry"];
                program.streaming_telemetry = StreamingTelemetryConfig{
                    st.value("include_usage", false),
                    st.value("fallback_tps", false)
                };
            }
            if ((operation == BackendOperation::AudioGeneration || operation == BackendOperation::TextToSpeech) && program.formats.empty()) error("required", p + "/formats", "Media formats required");
            for (size_t j = 0; j < i; ++j) {
                const auto& previous = doc["operations"][j];
                const bool speech = previous["operation"] == "text_to_speech" && record["operation"] == "text_to_speech";
                const bool cross_media = (previous["operation"] == "text_to_speech" && record["operation"] == "audio_generation") ||
                                         (previous["operation"] == "audio_generation" && record["operation"] == "text_to_speech");
                if (cross_media && (definition.operations[j].description.model_types & mask)) error("operation_overlap", p, "Text-to-speech and audio-generation modes must be disjoint");
                if (speech && (previous.value("transport", json()) != record.value("transport", json()) || previous["request"] != record["request"] || previous.value("companion_swap", json()) != record.value("companion_swap", json()))) error("invalid_relationship", p, "Speech deliveries share one transport and request");
            }
            definition.operations.push_back(std::move(program));
        }
    }
    std::string id;
private:
    const DefinitionSource& source;
    DefinitionValidationResult& result;
    size_t nodes = 0;
};
}

std::string schema_digest(const std::string& text) {
    unsigned char digest[32];
    unsigned int length = 0;
    if (EVP_Digest(text.data(), text.size(), digest, &length, EVP_sha256(), nullptr) != 1 || length != sizeof(digest))
        throw std::runtime_error("SHA-256 unavailable");
    const char* hex = "0123456789abcdef";
    std::string result = "sha256:";
    for (auto byte : digest) { result += hex[byte >> 4]; result += hex[byte & 15]; }
    return result;
}

const std::vector<InstalledHook>& installed_hook_manifest() {
    static const std::vector<InstalledHook> manifest = {
        {"llamacpp.gguf", "artifacts"},
        {"llamacpp.max_tokens_alias", "request"},
        {"llamacpp.tool_schema_limits", "request"},
        {"llamacpp.client_model", "response"},
        {"kokoro.voice_index", "launch"},
        {"moonshine.model_arch", "launch"},
        {"moonshine.transcription", "operation", "transcription"},
        {"onnxruntime.model_directory", "artifacts"},
        {"onnxruntime.servable_directory", "launch"},
        {"onnxruntime.classify", "operation", "classification"},
        {"onnxruntime.startup_error", "start_failure"},
        {"trellis.mesh", "sink_operation", "model_3d_generation"}
    };
    return manifest;
}

json installed_definition_features() {
    json hooks = json::array();
    for (const auto& hook : installed_hook_manifest()) hooks.push_back(hook.stage + ":" + hook.id + (hook.operation.empty() ? "" : ":" + hook.operation));
    return {{"definition_schema_version", 1}, {"schema", schema_digest(k_backend_definition_schema)},
        {"transports", {"http_json:json.v1", "http_json:json.v1:get", "http_sse:openai_sse.v1", "http_bytes:raw_bytes.v1", "http_async_job:raw_bytes.v1", "sdcpp_image_json:json.v1", "sdcpp_image_multipart:json.v1", "thenoise_job:json.v1", "thenoise_job:raw_bytes.v1", "cli_upscale:base64.v1", "remote_openai_json:json.v1", "remote_openai_sse:openai_sse.v1", "flm_json:json.v1", "flm_sse:openai_sse.v1", "flm_transcription:transcription_body.v1", "loom_chat_json:json.v1", "loom_chat_sse:openai_sse.v1", "multipart:transcription_body.v1", "realtime:jsonl.v1:tcp"}},
        {"operations", {"chat_completion", "completion", "responses", "embeddings", "reranking", "classification", "transcription", "streaming_transcription", "text_to_speech", "audio_generation", "image_generation", "image_edits", "image_variations", "upscale", "model_3d_generation", "slots", "slot_action", "tokenize"}},
        {"ports", {"standard", "probe", "offset"}},
        {"install", {"github_release", "direct_url", "external_only", "none", "machine_arch"}},
        {"launch", {"install_phase", "hook_phase", "custom_args_phase", "platform_requirement", "custom_arg_defaults", "fixed_backend_by_os", "device_by_backend", "no_gpu_args", "posix_executable_loader_path", "posix_rocm_loader_path", "environment_order"}},
        {"expressions", {"literal", "ref", "concat", "string", "coalesce", "present", "eq", "gt", "all", "any", "not", "when", "parent_path", "path_join"}},
        {"artifact", {"default", "active_snapshot", "sentinel_directory:first_existing", "sentinel_file:first_existing", "extension_file:sorted_first", "layout:sibling", "acquires_lazily", "optional", "check:nonempty", "files_from:variant_directory", "companion_placement:same_directory"}},
        {"unsupported_messages", {"chat_completion", "completion", "responses"}}, {"hooks", hooks}, {"hook_origins", {"builtin"}}};
}

DefinitionValidationResult BackendDefinitionStore::validate(const DefinitionSource& source) const {
    DefinitionValidationResult result;
    Validator validator(source, result);
    if (source.text.size() > 1024 * 1024) { validator.error("limit_exceeded", "", "Definition exceeds 1 MiB"); return result; }
    try {
        struct ParseContainer {
            std::string pointer, key;
            size_t index = 0;
            bool array;
            std::set<std::string> keys;
        };
        std::vector<ParseContainer> containers;
        auto next_pointer = [&] {
            if (containers.empty()) return std::string();
            const auto& parent = containers.back();
            return parent.pointer + "/" + (parent.array ? std::to_string(parent.index) : escape(parent.key));
        };
        auto duplicate_keys = [&](int, json::parse_event_t event, json& value) {
            if (event == json::parse_event_t::object_start || event == json::parse_event_t::array_start) {
                containers.push_back({next_pointer(), "", 0, event == json::parse_event_t::array_start, {}});
            } else if (event == json::parse_event_t::key) {
                auto& parent = containers.back();
                parent.key = value.get<std::string>();
                if (!parent.keys.insert(parent.key).second) validator.error("duplicate_key", next_pointer(), "Duplicate object key");
            } else if (event == json::parse_event_t::object_end || event == json::parse_event_t::array_end) {
                containers.pop_back();
                if (!containers.empty() && containers.back().array) ++containers.back().index;
            } else if (event == json::parse_event_t::value && !containers.empty() && containers.back().array) {
                ++containers.back().index;
            }
            return true;
        };
        auto definition = std::make_shared<BackendDefinition>();
        definition->records = json::parse(source.text, duplicate_keys);
        validator.id = definition->records.is_object() && definition->records.value("id", json()).is_string() ? definition->records["id"].get<std::string>() : "";
        static const json schema = json::parse(k_backend_definition_schema);
        validator.schema(definition->records, schema, schema, "");
        if (result.diagnostics.empty()) {
            definition->id = definition->records["id"];
            definition->recipe = definition->records["recipe"];
            definition->origin = source.origin;
            definition->digest = schema_digest(definition->records.dump());
            validator.relationships(*definition);
            if (result.diagnostics.empty()) result.definition = std::move(definition);
        }
    } catch (const json::parse_error& error) {
        validator.error("syntax_error", "", "JSON syntax error at byte " + std::to_string(error.byte));
    } catch (const std::exception&) {
        validator.error("invalid_definition", "", "Definition cannot be compiled");
    }
    for (auto& error : result.diagnostics) error.definition = validator.id;
    std::sort(result.diagnostics.begin(), result.diagnostics.end(), [](const auto& left, const auto& right) { return std::tie(left.file, left.pointer, left.code) < std::tie(right.file, right.pointer, right.code); });
    return result;
}

}
