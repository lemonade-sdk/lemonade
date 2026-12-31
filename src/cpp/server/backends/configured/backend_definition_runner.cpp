#include "backend_definition_runner_internal.h"
#include "backend_diagnostics_internal.h"
#include "ds4_contract_internal.h"
#include "halogen_model_contract_internal.h"
#include "lemon/backends/backend_option_contract.h"
#include "lemon/backends/backend_utils.h"
#include "lemon/backends/llamacpp/llamacpp_decision.h"
#include "lemon/cuda_device_selection.h"
#include "lemon/error_types.h"
#include "lemon/parallel_requests.h"
#include "lemon/utils/aixlog.hpp"
#include "lemon/utils/custom_args.h"
#include "lemon/utils/path_utils.h"
#include "lemon/utils/recipe_arg_resolver.h"

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <limits>

namespace lemon::backends {
namespace {
const execution::Program& retained_program(const std::shared_ptr<const ExecutableDefinition>& executable) {
    if (!executable) throw std::invalid_argument("Runner requires a bound executable");
    return execution::Inspection::program(executable->compiled());
}
bool endpoint(const std::string& path) {
    return !path.empty() && path[0] == '/' && path.rfind("//", 0) != 0 &&
        path.find("://") == std::string::npos && path.find_first_of("\r\n") == std::string::npos && path.find('\0') == std::string::npos;
}
bool valid_spec_aliases(const ExecutableDefinition& executable, const BackendSpec& spec) {
    const auto& key = executable.compiled().authorized().definition().key;
    return (!spec.public_recipe.empty() && !spec.pin_recipe.empty()) ||
        (key.space == DefinitionNamespace::Builtin && key.id == "llamacpp" && key.contract == 1 && spec.recipe == "llamacpp");
}
std::string scalar(const json& value) { return value.is_string() ? value.get<std::string>() : value.dump(); }
json raw_label_facts(const ModelInfo& model) {
    const auto has = [&](const std::string& label) {
        return std::find(model.labels.begin(), model.labels.end(), label) != model.labels.end();
    };
    return {{"mtp", has("mtp")}, {"dflash", has("dflash")}};
}
void remove_pointer(json& body, const std::string& path) {
    const json::json_pointer pointer(path);
    if (!body.contains(pointer)) return;
    auto& parent = body.at(pointer.parent_pointer());
    if (parent.is_object()) parent.erase(pointer.back());
    else if (parent.is_array()) parent.erase(parent.begin() + std::stoul(pointer.back()));
}
}

DefinitionRunner::DefinitionRunner(std::shared_ptr<const ExecutableDefinition> executable)
    : executable_(std::move(executable)), program_(retained_program(executable_)) {
    if (!AuthorityInspection::permits_execution(executable_->compiled().authorized(), program_.normalized))
        throw std::runtime_error("Container execution is unavailable in C2");
    if (program_.launch.environment_preset != "inherit" && program_.launch.environment_preset != "hook")
        throw std::invalid_argument("Configured v2 launch service is unavailable");
    for (const auto& artifact : program_.artifacts) if (artifact.records.value("absolute_checkpoint_fallback", false) &&
        !artifact.records.contains("checkpoint_consumer"))
        throw std::invalid_argument("Configured v2 artifact consumer is unavailable");
    operation_bindings();
}
const json& DefinitionRunner::declaration() const { return program_.normalized; }
std::optional<BuiltinLoadLog> DefinitionRunner::builtin_load_log() const {
    if (program_.launch.diagnostics.empty()) return std::nullopt;
    if (!AuthorityInspection::permits_execution(executable_->compiled().authorized(), declaration()))
        throw std::logic_error("Unavailable builtin load-log binding");
    BuiltinLoadLog log;
    for (const auto& record : program_.launch.diagnostics) {
        const auto phase = record.at("phase").get<std::string>();
        auto callback = [this, phase](const std::string&, const json& values, const ServerCommand& command) { emit_diagnostics(phase, values, command); };
        if (phase == "starting") log.starting = callback;
        if (phase == "success") log.success = callback;
        if (phase == "failure") log.failure = callback;
    }
    return log;
}
void DefinitionRunner::emit_diagnostics(const std::string& phase, const json& values, const ServerCommand& command) const {
    for (const auto& record : program_.launch.diagnostics) {
        if (record.at("phase") != phase) continue;
        const auto condition = record.at("when").get<std::string>();
        const auto facts = values.value("diagnostic_facts", json::object());
        if (condition != "always" && !facts.at(condition).get<bool>()) continue;
        std::string line;
        for (const auto& [part, fact] : execution::diagnostic_parts(record.at("format"))) {
            std::string text = part;
            if (fact) {
                const auto name = part.substr(0, part.find(':'));
                if (part == "port:integer" || part == "loaded_port:integer") text = std::to_string(command.port);
                else if (part == "model:string") text = values.at("model").at("name").get<std::string>();
                else if (part == "gpu:boolean") text = facts.at(name).get<bool>() ? "true" : "false";
                else text = facts.at(name).get<std::string>();
                if (text.size() > 16384) throw std::invalid_argument("Diagnostic fact exceeds byte budget");
            }
            if (line.size() + text.size() > 32768) throw std::invalid_argument("Diagnostic line exceeds byte budget");
            line += text;
        }
        const auto category = record.at("category").get<std::string>();
        const auto level = record.at("level").get<std::string>();
        if (level == "info") LOG(INFO, category.c_str()) << line << std::endl;
        else if (level == "debug") LOG(DEBUG, category.c_str()) << line << std::endl;
        else if (level == "warning") LOG(WARNING, category.c_str()) << line << std::endl;
        else if (level == "error") LOG(ERROR, category.c_str()) << line << std::endl;
        else throw std::logic_error("Invalid diagnostic severity");
    }
}
std::vector<OperationBinding> DefinitionRunner::operation_bindings() const {
    std::vector<OperationBinding> result;
    const auto& readiness = program_.launch.records.at("readiness");
    if (!endpoint(readiness.at("path")) || (readiness["timeout"] != "global" && !readiness["timeout"].is_object() &&
        readiness["timeout"].get<std::uint64_t>() > static_cast<std::uint64_t>(std::numeric_limits<long>::max())))
        throw std::invalid_argument("Unsupported readiness adapter");
    for (const auto& op : program_.operations) {
        const auto& description = op.description;
        const auto operation = description.operation;
        const bool buffered = description.delivery == OperationDelivery::Buffered;
        const bool json_operation = operation <= BackendOperation::Classification || operation == BackendOperation::Slots ||
            operation == BackendOperation::SlotAction || operation == BackendOperation::Tokenize;
        const bool installed = buffered ? json_operation && op.kind == "http_json" && op.codec == "json.v1" :
            description.delivery == OperationDelivery::Streaming && operation <= BackendOperation::Responses && op.kind == "http_sse" && op.codec == "openai_sse.v1";
        OperationHandlerIdentity handler;
        const bool handler_installed = operation_handler_identity(operation, description.delivery, handler);
        const bool port = std::any_of(program_.launch.ports.begin(), program_.launch.ports.end(), [&](const auto& item) { return item.name == op.port; });
        if (!installed || !description.model_types || (description.model_types & ~k_all_operation_model_types) ||
            !handler_installed ||
            !endpoint(op.path) || op.method != (operation == BackendOperation::Slots ? "GET" : "POST") ||
            !port || op.port != readiness["port"] || op.timeout_seconds > static_cast<std::uint64_t>(std::numeric_limits<long>::max()))
            throw std::invalid_argument("Configured v2 transport signature is not installed");
        result.push_back({description, handler.handler, handler.codec});
    }
    validate_operation_binding_signatures(result, false);
    return result;
}
std::vector<std::size_t> DefinitionRunner::slots(SlotOwnerKind kind, const std::string& owner, const std::string& stage) const {
    std::vector<std::size_t> result;
    for (std::size_t i = 0; i < program_.hooks.size(); ++i) {
        const auto& hook = program_.hooks[i];
        if (hook.slot.owner_kind == kind && hook.slot.owner_id == owner && hook.slot.stage == stage) result.push_back(i);
    }
    std::sort(result.begin(), result.end(), [&](auto a, auto b) { return program_.hooks[a].order < program_.hooks[b].order; });
    return result;
}
const execution::OperationProgram& DefinitionRunner::cell(BackendOperation operation, OperationDelivery delivery, ModelType model_type) const {
    for (const auto& op : program_.operations) if (op.description.operation == operation && op.description.delivery == delivery &&
        (op.description.model_types & operation_model_type_mask(model_type))) return op;
    throw std::invalid_argument("Configured v2 operation cell is not bound");
}
runtime::Frame DefinitionRunner::request_frame(const ExecutionSession& session, const json& request) const {
    if (session.executable.get() != executable_.get()) throw std::logic_error("Foreign execution session");
    runtime::Frame frame(*executable_);
    frame.data = session.frame;
    frame.facts = session.facts;
    frame.produced = session.produced;
    frame.data.values["request"] = request;
    frame.facts.insert(typed::Fact::Request);
    return frame;
}
std::optional<json> DefinitionRunner::evaluate(const std::string& expression, const runtime::Frame& frame) const {
    return program_.expressions.at(expression).evaluate(frame.data, program_.bindings);
}
TransportRequest DefinitionRunner::map_request(BackendOperation operation, OperationDelivery delivery, ModelType model_type,
    const ExecutionSession& session, const json& request, std::optional<std::string_view> original_body, utils::RequestCancelToken cancel) const {
    runtime::check_cancelled(cancel);
    const auto& op = cell(operation, delivery, model_type);
    auto frame = request_frame(session, request);
    auto body = op.identity ? request : json::object();
    for (const auto& path : op.remove) remove_pointer(body, path);
    for (const auto& [path, expression] : op.set) {
        auto value = evaluate(expression, frame);
        if (!value && !op.omit_missing) throw std::invalid_argument("Missing request mapping value");
        if (value) body[json::json_pointer(path)] = std::move(*value);
    }
    const auto chain = slots(SlotOwnerKind::Operation, op.id, "request");
    for (const auto index : chain) body = invoke<typed::RequestTransform>(frame, index, SlotOwnerKind::Operation, op.id, "request", cancel,
        [&](auto target, auto&) { return target(std::move(body)); });
    if (op.content_transform == execution::ContentTransform::Ds4NoThinkV1) body = ds4_without_no_think_prefix(std::move(body));
    runtime::check_cancelled(cancel);
    TransportRequest result{op.kind, op.method, op.codec, op.path, std::move(body), {}, transport_timeout(operation, static_cast<long>(op.timeout_seconds))};
    if (original_body && op.identity && op.remove.empty() && op.set.empty() && chain.empty() && op.content_transform == execution::ContentTransform::None) result.original_body = std::string(*original_body);
    return result;
}
TransportRequest DefinitionRunner::map_stream(const std::string& path, ModelType model_type, const ExecutionSession& session,
    const std::string& body, bool sse, long timeout, utils::RequestCancelToken cancel) const {
    runtime::check_cancelled(cancel);
    if (session.executable.get() != executable_.get()) throw std::logic_error("Foreign execution session");
    const auto policy = program_.launch.records.value("direct_stream_policy", "strict");
    const bool legacy = policy == "llamacpp_legacy" || policy == "builtin_container_legacy";
    const bool passthrough = legacy || policy == "bound_passthrough";
    BackendOperation operation = BackendOperation::Count;
    if (path == "/v1/chat/completions") operation = BackendOperation::ChatCompletion;
    if (path == "/v1/completions") operation = BackendOperation::Completion;
    if (path == "/v1/responses") operation = BackendOperation::Responses;
    bool rewritten_path = false;
    if (operation == BackendOperation::Count && policy == "builtin_container_legacy" && endpoint(path)) {
        for (const auto& op : program_.operations) if (op.description.operation == BackendOperation::ChatCompletion &&
            op.description.delivery == OperationDelivery::Streaming &&
            (op.description.model_types & operation_model_type_mask(model_type)) &&
            op.rewrite_domain == execution::RewriteDomain::ChatCompletionsSubstring && path.find("chat/completions") != std::string::npos) {
            operation = BackendOperation::ChatCompletion;
            rewritten_path = true;
        }
    }
    if (operation == BackendOperation::Count) {
        if (!legacy || !endpoint(path)) throw std::invalid_argument("Streaming operation adapter is not bound");
        return {"http_sse", "POST", "openai_sse.v1", path, {}, body, timeout, sse};
    }
    const auto& op = cell(operation, OperationDelivery::Streaming, model_type);
    const auto parsed = json::parse(body, nullptr, false);
    if (passthrough && parsed.is_discarded()) return {op.kind, op.method, op.codec, rewritten_path ? path : op.path, {}, body,
        op.timeout_seconds ? static_cast<long>(op.timeout_seconds) : timeout, sse};
    auto mapped = map_request(operation, OperationDelivery::Streaming, model_type, session,
        parsed.is_discarded() ? json::object() : parsed, body, cancel);
    if (parsed.is_discarded() && !mapped.original_body) throw std::invalid_argument("Invalid JSON for mapped streaming operation");
    mapped.timeout_seconds = op.timeout_seconds ? static_cast<long>(op.timeout_seconds) : timeout;
    if (rewritten_path) mapped.path = path;
    if (passthrough) mapped.sse = sse;
    return mapped;
}
json DefinitionRunner::map_response(BackendOperation operation, ModelType model_type, const ExecutionSession& session,
    const json& request, json response, utils::RequestCancelToken cancel) const {
    runtime::check_cancelled(cancel);
    const auto& op = cell(operation, OperationDelivery::Buffered, model_type);
    auto frame = request_frame(session, request);
    frame.facts.insert(typed::Fact::Response);
    for (const auto index : slots(SlotOwnerKind::Operation, op.id, "response")) response = invoke<typed::ResponseTransform>(
        frame, index, SlotOwnerKind::Operation, op.id, "response", cancel,
        [&](auto target, auto&) { return target(std::move(response), request, session.model_name); });
    runtime::check_cancelled(cancel);
    return response;
}

void DefinitionRunner::defaults(runtime::Frame& frame, const std::string& stage) const {
    if (!program_.launch.custom_args_slot) return;
    const auto& name = program_.bindings.at(*program_.launch.custom_args_slot).public_name;
    const auto existing = frame.data.options.find(name);
    const bool normalize = stage == "runtime_options" && program_.launch.records.at("custom_args").value("runtime_input", "preserve") == "string_or_empty";
    if (!normalize && existing != frame.data.options.end() && existing->is_null()) return;
    if (!normalize && existing != frame.data.options.end() && *existing == "" && frame.explicit_options.count(name)) return;
    std::string text = existing == frame.data.options.end() || (normalize && !existing->is_string()) ? "" : existing->get<std::string>();
    const auto merge_value = frame.data.options.value("merge_args", json(true));
    const bool normalized_merge = !merge_value.is_boolean() || merge_value.get<bool>();
    for (const auto& item : program_.launch.defaults) {
        if (item.stage != stage || (item.respect_merge_args && !(normalize ? normalized_merge : frame.data.options.value("merge_args", true)))) continue;
        if (!evaluate(item.condition, frame).value_or(false).get<bool>()) continue;
        text = utils::append_runtime_arg_defaults(text, {{item.args, item.flag, item.aliases}});
    }
    frame.data.options[name] = text;
    frame.data.values["options"] = frame.data.options;
}
void DefinitionRunner::resolve_runtime_options(const ModelInfo& model, RecipeOptions& options) const {
    if (halogen_contract()) {
        const auto value = options.get_option("ctx_size");
        if (!value.is_number_integer() || value.get<int>() <= 0) options.set_option("ctx_size", 262144);
    }
    const bool runtime_hook = !slots(SlotOwnerKind::Root, "runtime_options", "runtime_options").empty();
    const bool runtime_default = std::any_of(program_.launch.defaults.begin(), program_.launch.defaults.end(),
        [](const auto& item) { return item.stage == "runtime_options"; });
    const bool normalize = program_.launch.custom_args_slot &&
        program_.launch.records.at("custom_args").value("runtime_input", "preserve") != "preserve";
    if (!runtime_hook && !runtime_default && !normalize) return;
    runtime::Frame frame(*executable_);
    frame.data.options = options.to_json();
    for (const auto& binding : program_.bindings) {
        if (options.has_explicit_option(binding.public_name)) {
            frame.data.options[binding.public_name] = options.get_explicit_option(binding.public_name);
            frame.explicit_options.insert(binding.public_name);
        } else if (!frame.data.options.contains(binding.public_name)) frame.data.options[binding.public_name] = binding.contract.at("default_value");
    }
    frame.data.values["options"] = frame.data.options;
    frame.data.values["model"]["labels"] = raw_label_facts(model);
    frame.facts = {typed::Fact::ModelLabels, typed::Fact::DraftCheckpoint};
    for (const auto index : slots(SlotOwnerKind::Root, "runtime_options", "runtime_options")) {
        std::optional<std::string> custom_args;
        if (program_.launch.custom_args_slot) {
            const auto found = frame.data.options.find(program_.bindings.at(*program_.launch.custom_args_slot).public_name);
            if (found != frame.data.options.end() && found->is_string()) custom_args = found->get<std::string>();
        }
        const auto parallel = std::find_if(program_.bindings.begin(), program_.bindings.end(),
            [](const auto& item) { return item.id == "parallel_requests"; });
        const auto parallel_requests = parallel == program_.bindings.end() ? json() : frame.data.options.value(parallel->public_name, json());
        const auto facts = invoke<typed::RuntimeOptionsHook>(frame, index, SlotOwnerKind::Root, "runtime_options", "runtime_options", {},
            [&](auto target, auto&) { return target({model.labels, model.checkpoint("draft"), custom_args, parallel_requests}); });
        frame.data.values["runtime"]["dflash"] = facts.dflash;
        frame.data.values["runtime"]["mtp"] = facts.mtp;
        if (facts.custom_args) {
            frame.data.options[program_.bindings.at(*program_.launch.custom_args_slot).public_name] = *facts.custom_args;
            frame.data.values["options"] = frame.data.options;
        }
    }
    defaults(frame, "runtime_options");
    if (program_.launch.custom_args_slot) {
        const auto& name = program_.bindings.at(*program_.launch.custom_args_slot).public_name;
        if (frame.data.options.contains(name)) options.set_option(name, frame.data.options.at(name));
    }
}

InstallParams DefinitionRunner::install_params(const InstallContext& context, runtime::InstallFactSources sources) const {
    if (context.executable_definition.get() != executable_.get() || context.spec.executable_definition.get() != executable_.get() ||
        !valid_spec_aliases(*executable_, context.spec) || context.definition || context.spec.definition || context.public_recipe != declaration()["recipe"] ||
        context.pin_recipe != context.public_recipe || context.spec.effective_public_recipe() != context.public_recipe || context.spec.effective_pin_recipe() != context.pin_recipe)
        throw std::logic_error("Install definition/spec ownership mismatch");
    if (!program_.launch.execution_cases.empty() && selected_execution_case(program_, context.backend, context.platform.os).kind == "container")
        throw std::logic_error("OCI installation is owned by the container leaf");
    if (program_.install.strategy != "github_release") throw std::logic_error("Backend has no managed release installation");
    const auto& policy = program_.install.records;
    const bool container_pin_v_tag = policy.value("version_mapping", "identity") == "container_pin_v_tag";
    std::string backend = context.backend;
    if (backend == "rocm" && !slots(SlotOwnerKind::Root, "install_context", "install_context").empty()) backend += "-" + sources.rocm_channel();
    const auto unmanaged = policy.value("unmanaged_backends", std::vector<std::string>{});
    if (std::find(unmanaged.begin(), unmanaged.end(), backend) != unmanaged.end()) return {};
    const auto has_backend = [&](const std::string& value) {
        return std::any_of(program_.install.cases.begin(), program_.install.cases.end(), [&](const auto& record) {
            const auto found = record.selectors.find("backend");
            return found == record.selectors.end() || std::find(found->second.begin(), found->second.end(), value) != found->second.end();
        });
    };
    if (!has_backend(backend) && policy.contains("backend_fallback")) backend = policy.at("backend_fallback");
    const bool full = policy.value("repository_result", "repository_only") == "full_params";
    const bool early = policy.value("fact_timing", "selected_case") == "before_platform";
    runtime::Frame frame(*executable_);
    frame.facts = {typed::Fact::BackendOptions, typed::Fact::SelectedBackend, typed::Fact::Platform, typed::Fact::VersionInputs};
    frame.data.values = {{"platform", {{"os", context.platform.os}, {"machine_arch", context.platform.machine_arch}, {"arch", context.platform.rocm_arch}}},
        {"install", {{"backend", backend}, {"requested_version", context.requested_version}, {"pinned_version", context.pinned_version}}}};
    if (context.phase == InstallPhase::Asset || full) {
        auto version = context.phase == InstallPhase::Repository ? context.pinned_version : context.resolved_version;
        if (container_pin_v_tag) {
            if (const auto pin = parse_container_pin(version)) version = "v" + pin->tag;
        }
        frame.data.values["install"]["version"] = version;
        frame.data.values["install"]["resolved_version"] = context.resolved_version;
    }
    const auto error_prefix = program_.normalized.at("install").at("strategy") == "by_execution" ? "/install/native/errors/" : "/install/errors/";
    const auto fail = [&](const std::string& axis) -> void {
        const auto& errors = policy.value("errors", json::object());
        const auto key = errors.contains(axis) ? axis : "no_case";
        if (errors.contains(key)) throw std::runtime_error(evaluate(error_prefix + key, frame).value().get<std::string>());
        throw std::invalid_argument("No matching install case: " + axis);
    };
    std::vector<const execution::InstallCase*> eligible;
    for (const auto& record : program_.install.cases) eligible.push_back(&record);
    const auto filter = [&](const std::string& axis, const std::string& value) {
        eligible.erase(std::remove_if(eligible.begin(), eligible.end(), [&](const auto* record) {
            const auto found = record->selectors.find(axis);
            return found != record->selectors.end() && std::find(found->second.begin(), found->second.end(), value) == found->second.end();
        }), eligible.end());
        if (eligible.empty()) fail(axis);
    };
    filter("backend", backend);
    for (const auto index : slots(SlotOwnerKind::Root, "backend", "backend"))
        invoke<typed::BackendSelectionOps>(frame, index, SlotOwnerKind::Root, "backend", "backend", {}, [&](const auto& target, auto& guard) {
            runtime::SelectionServices services(guard, {backend});
            return target.select_backend({backend, "stable", {backend}}, services);
        });
    const auto read_facts = [&](const execution::InstallCase& fact_case) {
        typed::InstallFactsInput input{context.phase == InstallPhase::Repository ? typed::InstallPhase::Repository : typed::InstallPhase::Asset,
            runtime::typed_platform(context.platform.os), backend, context.requested_version, context.pinned_version, context.resolved_version, {}};
        for (const auto& name : policy.value("repository_facts", std::vector<std::string>{}))
            input.repository_facts.push_back(name == "therock_version" ? typed::InstallFact::TheRockVersion :
                name == "rocm_asset_family" ? typed::InstallFact::RocmAssetFamily : typed::InstallFact::CudaArchitecture);
        for (const auto index : slots(SlotOwnerKind::Root, "install_context", "install_context")) {
            invoke<typed::InstallContextHook>(frame, index, SlotOwnerKind::Root, "install_context", "install_context", {}, [&](auto target, auto& guard) {
                typed::InstallFacts combined;
                bool invoked = false;
                const auto read = [&] {
                    runtime::InstallServices services(guard, input, sources);
                    const auto facts = target(input, services);
                    invoked = true;
                    auto& values = frame.data.values["install"];
                    if (facts.therock_version) { combined.therock_version = facts.therock_version; values["therock_version"] = *facts.therock_version; }
                    if (facts.rocm_asset_family) { combined.rocm_asset_family = facts.rocm_asset_family; values["rocm_asset_family"] = *facts.rocm_asset_family; }
                    if (facts.cuda_architecture) { combined.cuda_architecture = facts.cuda_architecture; values["cuda_architecture"] = *facts.cuda_architecture; }
                };
                const auto request = [&](const auto& self, const execution::Expression& expression) -> void {
                    using Kind = execution::Expression::Kind;
                    for (const auto& [name, fact] : std::vector<std::pair<std::string, typed::InstallFact>>{
                        {"/install/therock_version", typed::InstallFact::TheRockVersion}, {"/install/rocm_asset_family", typed::InstallFact::RocmAssetFamily},
                        {"/install/cuda_architecture", typed::InstallFact::CudaArchitecture}}) {
                        if (expression.reference == name && !frame.data.values.contains(json::json_pointer(name))) {
                            input.requested = {fact};
                            read();
                        }
                    }
                    if (expression.kind == Kind::When) {
                        self(self, expression.children.at(0));
                        if (expression.children.at(0).evaluate(frame.data, program_.bindings).value().template get<bool>()) self(self, expression.children.at(1));
                        return;
                    }
                    for (const auto& child : expression.children) {
                        self(self, child);
                        if (expression.kind == Kind::Coalesce && child.evaluate(frame.data, program_.bindings)) break;
                        if (expression.kind == Kind::All || expression.kind == Kind::Any) {
                            const bool value = child.evaluate(frame.data, program_.bindings).value().template get<bool>();
                            if (expression.kind == Kind::All && !value) break;
                            if (expression.kind == Kind::Any && value) break;
                        }
                    }
                };
                if (context.phase == InstallPhase::Asset || full) {
                    request(request, program_.expressions.at(fact_case.filename));
                    if (fact_case.version_override) request(request, program_.expressions.at(*fact_case.version_override));
                }
                if (!invoked) { input.requested.clear(); read(); }
                return combined;
            });
        }
    };
    if (early) read_facts(*eligible.front());
    filter("os", context.platform.os);
    filter("machine_arch", context.platform.machine_arch);
    filter("arch", context.platform.rocm_arch);
    const auto& selected = *eligible.front();
    if (!early) read_facts(selected);
    if (context.phase == InstallPhase::Repository && !full) return {selected.repo, "", "", ""};
    const auto filename = evaluate(selected.filename, frame);
    auto version = selected.version_override ? evaluate(*selected.version_override, frame) : std::optional<json>("");
    if (!selected.version_override && container_pin_v_tag) version = frame.data.values["install"].at("version");
    if (!filename || !version) throw std::invalid_argument("Missing selected install fact");
    return {selected.repo, filename->get<std::string>(), version->get<std::string>(), selected.sha256.value_or("")};
}

runtime::Frame DefinitionRunner::management_frame(const std::string& backend) const {
    runtime::Frame frame(*executable_);
    frame.facts = {typed::Fact::BackendOptions, typed::Fact::Platform, typed::Fact::VersionInputs, typed::Fact::SelectedBackend};
    for (const auto index : slots(SlotOwnerKind::Root, "backend", "backend"))
        invoke<typed::BackendSelectionOps>(frame, index, SlotOwnerKind::Root, "backend", "backend", {}, [&](const auto& target, auto& guard) {
            runtime::SelectionServices services(guard, {backend});
            return target.select_backend({backend, "stable", {backend}}, services);
        });
    return frame;
}
std::string DefinitionRunner::resolve_version(const std::string& backend, const std::string& file_version, runtime::ProbeSources sources, PlatformInfo platform) const {
    auto frame = management_frame(backend);
    auto version = file_version;
    if (!version.empty() && program_.install.records.value("version_mapping", "identity") == "container_pin_v_tag" &&
        !program_.launch.execution_cases.empty() && selected_execution_case(program_, backend, platform.os).kind == "native") {
        const auto recipe = declaration().at("recipe").get<std::string>();
        const auto pin = sources.backend_pin ? sources.backend_pin(recipe, backend) : BackendUtils::get_backend_version(recipe, backend);
        const auto user_pin = sources.user_pin ? sources.user_pin(recipe, backend) : BackendUtils::get_bin_config_value(recipe, backend);
        const bool follows_pin = user_pin.empty() || user_pin == "builtin" || user_pin == "latest";
        const auto parsed = parse_container_pin(pin);
        const auto release_tag = parsed ? "v" + parsed->tag : pin;
        if (follows_pin && version == release_tag) version = pin;
    }
    for (const auto index : slots(SlotOwnerKind::Root, "system", "system"))
        version = invoke<typed::SystemOps>(frame, index, SlotOwnerKind::Root, "system", "system", {}, [&](const auto& target, auto& guard) {
            runtime::SystemServices services(guard, {runtime::typed_platform(platform.os), backend, true}, sources);
            return target.resolve_version({backend, file_version}, services);
        });
    return version;
}
BackendOps::InstallCheck DefinitionRunner::check_install(const std::string& backend, bool found, runtime::ProbeSources sources, PlatformInfo platform) const {
    auto frame = management_frame(backend);
    typed::SystemInstallCheck result{found, ""};
    const typed::SystemInstallInput input{runtime::typed_platform(platform.os), backend, found};
    for (const auto index : slots(SlotOwnerKind::Root, "system", "system"))
        result = invoke<typed::SystemOps>(frame, index, SlotOwnerKind::Root, "system", "system", {}, [&](const auto& target, auto& guard) {
            runtime::SystemServices services(guard, input, sources);
            return target.check_install(input, services);
        });
    return {result.installed, result.error};
}

std::optional<double> DefinitionRunner::auto_context_kv_budget_gib(const ModelInfo& model, double available_gib, const LaunchServices& services) const {
    if (!ds4_contract()) return std::nullopt;
    if (!AuthorityInspection::permits_execution(executable_->compiled().authorized(), declaration()))
        throw std::logic_error("Unavailable automatic-context binding");
    if (!std::isfinite(available_gib) || available_gib < 0.0 || available_gib > (std::numeric_limits<int>::max)())
        throw std::invalid_argument("Invalid automatic-context available memory");
    const auto facts = ds4_memory_plan(model, services, false);
    const auto working_set = facts.at("working_set_gib").get<double>();
    if (working_set <= 0.0) return std::nullopt;
    return available_gib - facts.at("free_reserve_gb").get<int>() - working_set;
}

void DefinitionRunner::apply_artifact_metadata(ModelInfo& model, const typed::ArtifactMetadata& result) const {
    if (!ds4_contract()) model.labels = result.labels;
    if (result.header) {
        const auto& header = *result.header;
        model.max_context_window = header.context_length;
        model.gguf = {};
        model.gguf.architecture = header.architecture;
        model.gguf.context_length = header.context_length;
        model.gguf.block_count = header.block_count;
        model.gguf.embedding_length = header.embedding_length;
        model.gguf.head_count_kv = header.head_count_kv;
        model.gguf.key_length = header.key_length;
        model.gguf.key_length_swa = header.key_length_swa;
        model.gguf.swa_layer_count = header.swa_layer_count;
        model.gguf.full_attention_interval = header.full_attention_interval;
        model.gguf.caps = header.capabilities;
        model.gguf.head_count_kv_per_layer = header.head_count_kv_per_layer;
        model.gguf.sliding_window_pattern = header.sliding_window_pattern;
        model.gguf.head_count_kv_scalar = header.head_count_kv_scalar;
    }
}

void DefinitionRunner::populate_metadata(ModelInfo& model) const {
    if (halogen_contract()) { model.max_context_window = 262144; return; }
    if (program_.artifacts.empty()) return;
    const auto path = model.resolved_path("main");
    const auto file = utils::path_from_utf8(path);
    auto extension = file.extension().string();
    std::transform(extension.begin(), extension.end(), extension.begin(), [](unsigned char value) { return std::tolower(value); });
    std::error_code error;
    if (extension != ".gguf" || !std::filesystem::is_regular_file(file, error)) return;
    const auto result = artifact("main", [&](const auto& target, auto& guard) {
        runtime::ArtifactServices reads(guard, path, false);
        return target.metadata({reads.root(), utils::path_to_utf8(utils::path_from_utf8(path).filename()), model.type, model.labels}, reads);
    });
    apply_artifact_metadata(model, result);
}
std::string DefinitionRunner::validate_registration(const std::string& checkpoint) const {
    if (halogen_contract()) return "";
    if (program_.artifacts.empty()) return "";
    return artifact("main", [&](const auto& target, auto&) { return target.validate_registration(checkpoint); });
}
std::string DefinitionRunner::validate_file(const std::string& path) const {
    if (halogen_contract()) return "";
    if (program_.artifacts.empty()) return "";
    return artifact("main", [&](const auto& target, auto& guard) {
        const bool directory = std::filesystem::is_directory(utils::path_from_utf8(path));
        runtime::ArtifactServices reads(guard, path, directory);
        return target.validate_file({reads.root(), utils::path_to_utf8(utils::path_from_utf8(path).filename()), directory}, reads);
    });
}
std::string DefinitionRunner::resolve_artifact(const CheckpointResolveContext& context) const {
    if (program_.artifacts.empty()) throw std::logic_error("Configured v2 artifact consumer is unavailable");
    if (context.model_cache_path.empty()) return "";
    if (context.type == "npu_cache") return "";
    const auto role = context.type.empty() ? "main" : context.type;
    const bool declared = std::any_of(program_.artifacts.begin(), program_.artifacts.end(), [&](const auto& item) {
        return item.role == role && slots(SlotOwnerKind::Artifact, item.name, "artifacts").size() == 1;
    });
    const auto owner = declared ? role : "main";
    const auto resolved_role = !declared && role != "main" ? "mmproj" : role;
    return artifact(owner, [&](const auto& target, auto& guard) {
        runtime::ArtifactServices reads(guard, context.model_cache_path, true);
        return reads.approved_result(target.resolve_path({reads.root(), resolved_role, context.variant}, reads));
    });
}
std::string DefinitionRunner::find_imported(const std::string& path) const {
    if (halogen_contract()) return "";
    if (program_.artifacts.empty()) return "";
    return artifact("main", [&](const auto& target, auto& guard) {
        runtime::ArtifactServices reads(guard, path, true);
        return reads.approved_result(target.find_imported({reads.root()}, reads));
    });
}

PreparedExecution DefinitionRunner::prepare_load(const LoadContext& context, const BackendSpec& spec,
    LaunchServices& services, utils::RequestCancelToken cancel, runtime::EnvironmentSources environment) const {
    if (spec.executable_definition.get() != executable_.get() || !valid_spec_aliases(*executable_, spec) || spec.definition ||
        spec.effective_public_recipe() != declaration()["recipe"] || spec.effective_pin_recipe() != spec.effective_public_recipe())
        throw std::logic_error("Install definition/spec ownership mismatch");
    runtime::Frame frame(*executable_);
    auto& values = frame.data.values;
    auto& options = frame.data.options;
    options = context.options.to_json();
    if (!options.contains("ctx_size")) options["ctx_size"] = context.options.get_option("ctx_size");
    if (halogen_contract() && (!options["ctx_size"].is_number_integer() || options["ctx_size"].get<int>() <= 0)) options["ctx_size"] = 262144;
    for (const auto& binding : program_.bindings) {
        const bool has_stored = context.options.has_option(binding.public_name);
        const bool has_explicit = context.options.has_explicit_option(binding.public_name);
        if (has_explicit) frame.explicit_options.insert(binding.public_name);
        json value;
        if (has_stored) {
            value = context.options.get_option(binding.public_name);
        } else if (has_explicit) {
            value = context.options.get_explicit_option(binding.public_name);
            if (binding.id == "backend" && value.is_string() && (value == "" || value == "auto")) {
                const json resolved = context.options.get_option(binding.public_name);
                if (!resolved.is_null()) value = resolved;
            }
        } else {
            value = context.options.get_option(binding.public_name);
            if (value.is_null()) value = binding.contract.at("default_value");
        }
        if (!value.is_null()) {
            const auto error = validate_option_contract(binding.contract, value);
            if (!error.empty()) throw std::invalid_argument("Invalid option " + binding.public_name + ": " + error);
        }
        options[binding.public_name] = value;
        if (binding.id == "device" && value == "auto") {
            options[binding.public_name] = "";
        }
    }
    const auto host = services.platform();
    const auto& launch = program_.launch;
    const auto& records = launch.records;
    if (records.contains("requires")) {
        const auto& required = records["requires"];
        for (const auto& axis : {std::pair<std::string, std::string>{"os", host.os}, {"machine_arch", host.machine_arch}})
            if (required.contains(axis.first) && std::find(required[axis.first].begin(), required[axis.first].end(), axis.second) == required[axis.first].end())
                throw std::runtime_error(required.at("error"));
    }
    if (records.value("load_log_policy", "none") == "loading_and_options") {
        const auto category = program_.normalized.at("metadata").at("log_category").get<std::string>();
        LOG(INFO, category.c_str()) << "Loading model: " << context.model_name << std::endl;
        LOG(DEBUG, category.c_str()) << "Per-model settings: " << context.options.to_log_string() << std::endl;
    }
    const auto speculative_mode = context.speculative_mode ? *context.speculative_mode : context.model_info.extra<std::string>("gufo_speculative", "");
    values = {{"options", options}, {"model", {{"name", context.model_name}, {"checkpoint", context.model_info.checkpoint()}, {"type", model_type_to_string(context.model_info.type)}, {"speculative_mode", speculative_mode}, {"labels", raw_label_facts(context.model_info)}}},
        {"platform", {{"os", host.os}, {"machine_arch", host.machine_arch}, {"rocm_arch", host.rocm_arch}, {"amd_igpu_arch", host.amd_igpu_arch}, {"amd_has_dgpu", host.amd_has_dgpu}}},
        {"artifacts", json::object()}, {"launch", {{"ports", json::object()}, {"log_level", context.log_level}}}};
    frame.facts = {typed::Fact::BackendOptions, typed::Fact::Platform, typed::Fact::VersionInputs,
        typed::Fact::ModelLabels, typed::Fact::DraftCheckpoint, typed::Fact::ModelArtifacts, typed::Fact::ContextSize};
    LaunchPlan plan;
    if (!launch.diagnostics.empty()) {
        values["diagnostic_facts"] = {{"settings", context.options.to_log_string()},
            {"embedding", context.model_info.type == ModelType::EMBEDDING},
            {"reranking", context.model_info.type == ModelType::RERANKING}};
        emit_diagnostics("loading", values);
    }
    std::string backend;
    bool use_gpu = false;
    bool external_program = false;
    bool container_installed = false;
    const auto install_container = [&] {
        services.install_container_image(plan.container->image);
        container_installed = true;
    };
    const execution::ExecutionCase* execution_case = nullptr;
    std::string program_source = launch.program_source;
    std::string install_policy = launch.install_policy;
    for (const auto& phase : launch.prepare_order) {
        runtime::check_cancelled(cancel);
        if (phase == "backend") {
            backend = launch.backend_slot ? options.at(program_.bindings.at(*launch.backend_slot).public_name).get<std::string>() :
                launch.fixed_backend.is_string() ? launch.fixed_backend.get<std::string>() : launch.fixed_backend.at(host.os).get<std::string>();
            const auto schedule = slots(SlotOwnerKind::Root, "backend", "backend");
            if (!schedule.empty()) {
                for (const auto index : schedule) {
                    const auto selected = invoke<typed::BackendSelectionOps>(frame, index, SlotOwnerKind::Root, "backend", "backend", cancel,
                        [&](const auto& target, auto& guard) {
                            const auto channel = backend == "rocm" ? services.rocm_channel() : "stable";
                            runtime::SelectionServices selection(guard, [&](const auto& requested) {
                                services.validate_backend(spec.effective_public_recipe(), requested);
                            });
                            return target.select_backend({backend, channel, {}}, selection);
                        });
                    backend = selected.backend; use_gpu = selected.use_gpu;
                }
            } else {
                if (backend.empty()) {
                    const auto supported = services.supported_backends(spec.effective_public_recipe());
                    if (supported.empty()) throw std::runtime_error("No supported configured backend");
                    backend = supported.front();
                }
                if (launch.backend_slot || records.value("device_assignment", "select_backend") != "preserve") services.validate_backend(spec.effective_public_recipe(), backend);
                use_gpu = backend != "cpu";
                frame.facts.insert(typed::Fact::SelectedBackend);
            }
            values["launch"]["backend"] = backend;
            if (!launch.diagnostics.empty()) {
                values["diagnostic_facts"]["backend"] = backend;
                values["diagnostic_facts"]["gpu"] = use_gpu;
            }
            if (!launch.execution_cases.empty()) {
                execution_case = &selected_execution_case(program_, backend, host.os);
                program_source = execution_case->program.at("source");
                install_policy = execution_case->program.value("install_policy", "");
                if (execution_case->kind == "container") {
                    if (host.os != "linux") throw std::runtime_error("Container backends run on Linux");
                    plan.container = container_run_spec(program_, *execution_case, context.model_name);
                    if (halogen_contract()) check_halogen_host(*plan.container, services);
                    const auto& policy = container_policy(program_, *execution_case);
                    plan.container->image = services.container_image(policy);
                    if (!valid_container_image(policy.repository, plan.container->image))
                        throw std::invalid_argument("Container launch requires the authorized digest-only image");
                    if (!launch.diagnostics.empty()) values["diagnostic_facts"]["image"] = plan.container->image;
                }
            }
            if (records.value("device_assignment", "select_backend") == "select_backend" && context.device_selected)
                context.device_selected(use_gpu ? DEVICE_GPU : DEVICE_CPU);
            if (context.backend_selected) context.backend_selected();
        } else if (phase == "hook") {
            auto context_size = options.contains("ctx_size") && options["ctx_size"].is_number_integer() && options["ctx_size"].get<std::int64_t>() > 0 ? options["ctx_size"].get<std::uint64_t>() : 0;
            const auto floor = launch.context_floor.find(context.model_info.type);
            if (floor != launch.context_floor.end()) context_size = std::max(context_size, floor->second);
            std::string custom_args;
            if (launch.custom_args_slot) {
                const auto& value = options.at(program_.bindings.at(*launch.custom_args_slot).public_name);
                if (value.is_string()) custom_args = value.get<std::string>();
            }
            const auto merge_args = options.value("merge_args", json(true));
            const auto parallel = std::find_if(program_.bindings.begin(), program_.bindings.end(),
                [](const auto& item) { return item.id == "parallel_requests"; });
            const auto parallel_requests = parallel == program_.bindings.end() ? json() : options.at(parallel->public_name);
            for (const auto index : slots(SlotOwnerKind::Root, "launch", "launch")) {
                const auto facts = invoke<typed::PrepareHook>(frame, index, SlotOwnerKind::Root, "launch", "launch", cancel,
                    [&](auto target, auto&) { return target({context.model_info.type, context.model_info.extra<bool>("hf_load", false), use_gpu, context_size,
                        context.model_info.resolved_path("main"), context.model_info.resolved_path("mmproj"), context.model_info.resolved_path("draft"),
                        context.model_info.checkpoint("draft"), context.model_info.labels, speculative_mode, custom_args,
                        !merge_args.is_boolean() || merge_args.get<bool>(), parallel_requests}); });
                if (facts.mmproj_disabled) {
                    const auto category = program_.normalized.at("metadata").at("log_category").get<std::string>();
                    LOG(INFO, category.c_str()) << "--no-mmproj requested, loading without the vision projector" << std::endl;
                }
                llamacpp::DecisionLaunch decision;
                decision.context_size = static_cast<int>(facts.context_size);
                if (llamacpp_decision_contract()) {
                    if (const auto planned = llamacpp::plan_decision_launch(context.model_name, context.model_info, decision.context_size, custom_args))
                        decision = *planned;
                }
                values["launch"]["hook"] = {{"hf_load", facts.hf_load}, {"embedding", facts.embedding || decision.rule_head}, {"reranking", facts.reranking},
                    {"use_mmproj", facts.use_mmproj}, {"mmproj_on_cpu", facts.mmproj_on_cpu}, {"use_draft_checkpoint", facts.use_draft_checkpoint},
                    {"context_size", static_cast<std::uint64_t>(decision.context_size)}, {"speculative_mode", facts.speculative_mode},
                    {"rule_head", decision.rule_head}, {"add_batch_size", decision.add_batch_size}, {"add_ubatch_size", decision.add_ubatch_size},
                    {"batch_size", decision.batch_size}, {"max_input_tokens", decision.max_input_tokens},
                    {"total_context_size", parallel::total_llama_context(decision.context_size, facts.parallel_requests)},
                    {"parallel_requests", facts.parallel_requests}, {"add_parallel", facts.parallel_requests > 0},
                    {"default_parallel", facts.default_parallel}, {"separate_kv", facts.separate_kv}};
            }
        } else if (phase == "artifacts") {
            const auto bundle = halogen_contract() ? halogen_bundle(context.model_name, context.model_info, services) : std::map<std::string, std::string>{};
            for (const auto& artifact : program_.artifacts) {
                auto path = bundle.count(artifact.role) ? bundle.at(artifact.role) : context.model_info.resolved_path(artifact.role);
                if (artifact.records.contains("checkpoint_consumer") && (path.empty() || !services.exists(path))) {
                    const auto checkpoint = context.model_info.checkpoint(artifact.role);
                    if (!checkpoint.empty() && std::filesystem::path(checkpoint).is_absolute() && services.exists(checkpoint))
                        path = checkpoint;
                }
                values["artifacts"][artifact.name] = path;
                const bool required = evaluate(artifact.required_when, frame).value_or(true).get<bool>();
                if (required && (path.empty() || (artifact.records.value("check", "exists") != "nonempty" && !services.exists(path))))
                    throw std::runtime_error(evaluate(artifact.missing_error, frame).value().get<std::string>());
            }
            if (execution_case && execution_case->memory_plan == execution::MemoryPlanPolicy::Ds4RocmV1)
                values["memory"] = ds4_memory_plan(context.model_info, services);
        } else if (phase == "custom_args") {
            if (launch.custom_args_slot) {
                const auto& value = options.at(program_.bindings.at(*launch.custom_args_slot).public_name);
                const auto text = value.is_null() ? "" : value.get<std::string>();
                const auto error = utils::validate_custom_args(text, records["custom_args"]["reserved"].get<std::set<std::string>>());
                if (!error.empty()) throw std::invalid_argument(records["custom_args"]["error_prefix"].get<std::string>() + error);
            }
        } else if (phase == "install") {
            if (plan.container && records.contains("diagnostics")) {
                install_container();
            }
            if (plan.container && !container_installed && records.contains("pre_install_refusal")) {
                install_container();
            }
            if (plan.container && !container_installed && execution_case &&
                execution_case->memory_plan == execution::MemoryPlanPolicy::Ds4RocmAfterPortsV1)
                install_container();
            if (plan.container) continue;
            if (program_.install.strategy == "external_only") throw std::logic_error("External-only backend cannot be downloaded");
            if (install_policy == "always" || services.external_binary(spec, backend).empty()) services.install_backend(spec.effective_public_recipe(), backend);
            if (context.installed_context) {
                if (const auto resolved = context.installed_context(backend)) {
                    options["ctx_size"] = *resolved;
                    values["options"]["ctx_size"] = *resolved;
                }
            }
        } else if (phase == "program") {
            if (plan.container) {
                if (program_.normalized.at("install").at("strategy") != "oci" && program_.normalized.at("install").at("strategy") != "by_execution")
                    throw std::logic_error("Container execution requires OCI installation");
                plan.command.program = program_source == "image_command" ? execution_case->program.at("name").get<std::string>() : "";
                frame.facts.insert(typed::Fact::ResolvedProgram);
                continue;
            }
            if (program_source == "external_or_managed" || program_.install.strategy == "external_only")
                plan.command.program = services.external_binary(spec, backend);
            external_program = !plan.command.program.empty();
            if (plan.command.program.empty()) {
                if (program_.install.strategy == "external_only") throw std::runtime_error("External backend executable is required");
                plan.command.program = services.managed_binary(spec, backend);
            }
            if (plan.command.program.empty() || (program_source != "managed" && !services.exists(plan.command.program)))
                throw std::runtime_error("Configured backend executable is missing");
            values["launch"]["executable"] = plan.command.program;
            values["launch"]["executable_directory"] = utils::path_to_utf8(utils::path_from_utf8(plan.command.program).parent_path());
            frame.facts.insert(typed::Fact::ResolvedProgram);
        } else if (phase == "ports") {
            for (const auto& port : launch.ports) {
                int number = 0;
                if (port.strategy == "offset") number = values["launch"]["ports"].at(port.base).get<int>() + port.offset;
                else if (port.strategy == "probe") {
                    int start = 8001;
                    for (unsigned attempt = 0; attempt < port.attempts; ++attempt) {
                        runtime::check_cancelled(cancel);
                        const int candidate = services.find_free_port(start);
                        if (candidate <= 0 || candidate > 65535 - static_cast<int>(port.span)) break;
                        unsigned free = 1;
                        while (free < port.span && services.find_free_port(candidate + free) == candidate + static_cast<int>(free)) ++free;
                        if (free == port.span) { number = candidate; break; }
                        start = candidate + 1;
                    }
                } else number = services.allocate_port();
                if (number < 0 || (number == 0 && port.reject_zero) || number > 65535) throw std::runtime_error(port.error.empty() ? "Invalid configured port" : port.error);
                values["launch"]["ports"][port.name] = number;
            }
            if (execution_case && execution_case->memory_plan == execution::MemoryPlanPolicy::Ds4RocmAfterPortsV1)
                values["memory"] = ds4_memory_plan(context.model_info, services);
        }
        if (!launch.diagnostics.empty() && (phase == "backend" || phase == "artifacts")) {
            if (phase == "artifacts") {
                const auto main = context.model_info.resolved_path("main");
                const auto artifact = std::find_if(program_.artifacts.begin(), program_.artifacts.end(), [](const auto& item) { return item.role == "main"; });
                values["diagnostic_facts"]["main"] = artifact == program_.artifacts.end() ? main : values["artifacts"].at(artifact->name).get<std::string>();
                values["diagnostic_facts"]["main_present"] = !values["diagnostic_facts"]["main"].get<std::string>().empty();
            }
            emit_diagnostics(phase, values);
        }
        if (phase == "backend" && plan.container && records.contains("pre_install_refusal") && context.model_info.extra<bool>("hf_load", false))
            throw std::runtime_error("Model '" + context.model_name + "' has llama-server download its own weights, which llamacpp:" +
                backend + " cannot do from its container's private network. Load it on a llamacpp backend that runs on the host.");
        if (context.phase_prepared) context.phase_prepared(phase, values);
    }
    if (records.contains("checks")) for (std::size_t i = 0; i < records["checks"].size(); ++i) {
        const auto pointer = "/launch/checks/" + std::to_string(i);
        if (!evaluate(pointer + "/require", frame).value().get<bool>())
            throw std::invalid_argument(evaluate(pointer + "/error", frame).value().get<std::string>());
    }
    if (plan.container) materialize_container_mounts(program_, frame, plan, [&](const auto& expression) { return evaluate(expression, frame); });
    const auto device_binding_it = std::find_if(program_.bindings.begin(), program_.bindings.end(),
        [](const auto& item) { return item.id == "device"; });
    const std::string requested_device = device_binding_it == program_.bindings.end()
        ? std::string() : options.at(device_binding_it->public_name).template get<std::string>();
    const bool resolve_windows_rocm_pci = host.os == "windows" && !plan.container &&
        (backend == "rocm-stable" || backend == "rocm-nightly") &&
        requested_device.find(':') != std::string::npos;
    for (const auto index : slots(SlotOwnerKind::Root, "backend", "backend")) {
        if (resolve_windows_rocm_pci) continue;
        invoke<typed::BackendSelectionOps>(frame, index, SlotOwnerKind::Root, "backend", "backend", cancel,
            [&](const auto& target, auto& guard) {
                const auto validation_api = execution_case ? execution_case->device_validation_backend : execution::DeviceValidationBackend::Selected;
                const auto validation_backend = validation_api == execution::DeviceValidationBackend::Rocm ? "rocm" :
                    validation_api == execution::DeviceValidationBackend::Vulkan ? "vulkan" : backend;
                runtime::SelectionServices selection(guard, {validation_backend});
                const auto checked = target.validate_device({validation_backend, requested_device}, selection);
                if (!checked.supported) throw std::invalid_argument(checked.error);
                return true;
            });
    }
    std::optional<std::pair<std::string, CudaDeviceSelection>> cuda_selection;
    if (backend == "cuda" && !plan.container) {
        const auto binding = std::find_if(program_.bindings.begin(), program_.bindings.end(),
            [](const auto& item) { return item.id == "device"; });
        const auto device = binding == program_.bindings.end() ? std::string() : options.at(binding->public_name).get<std::string>();
        if (has_cuda_uuid_selection(device)) {
            cuda_selection.emplace(device, services.cuda_device_selection(device));
            values["launch"]["device"] = cuda_selection->second.llama_devices;
        }
    }
    defaults(frame, "launch");
    std::string custom;
    if (launch.custom_args_slot) {
        const auto& value = options.at(program_.bindings.at(*launch.custom_args_slot).public_name);
        if (!value.is_null()) custom = value.get<std::string>();
    }
    std::set<std::string> reserved;
    if (records.contains("custom_args")) for (const auto& flag : records["custom_args"]["reserved"]) reserved.insert(flag);
    std::vector<std::string> trailing;
    const auto custom_tokens = utils::parse_custom_args(custom);
    const auto named_by_custom = [&](const execution::Argument& arg) {
        if (utils::custom_args_has_flag(custom_tokens, *arg.flag)) return true;
        return std::any_of(arg.aliases.begin(), arg.aliases.end(),
            [&](const auto& alias) { return utils::custom_args_has_flag(custom_tokens, alias); });
    };
    for (const auto& arg : launch.argv) {
        const bool enabled = evaluate(arg.condition, frame).value_or(true).get<bool>();
        if (arg.flag && (arg.reserve == "always" || (arg.reserve == "when_active" && enabled))) {
            reserved.insert(*arg.flag); reserved.insert(arg.aliases.begin(), arg.aliases.end());
        }
        if (!enabled || arg.emit == "never" || (arg.emit == "unless_custom_args" && named_by_custom(arg))) continue;
        auto& target = arg.emit == "after_custom_args" ? trailing : plan.command.args;
        if (arg.flag) target.push_back(*arg.flag);
        for (const auto& expression : arg.values) target.push_back(scalar(evaluate(expression, frame).value()));
    }
    if (!launch.diagnostics.empty()) {
        values["diagnostic_facts"]["mmproj_cpu"] = values["launch"].contains("hook") ? values["launch"]["hook"].value("mmproj_on_cpu", false) :
            !use_gpu && !context.model_info.resolved_path("mmproj").empty() && !context.model_info.extra<bool>("hf_load", false);
        emit_diagnostics("arguments", values);
    }
    const auto error = utils::validate_custom_args(custom, reserved);
    if (!error.empty()) throw std::invalid_argument(records.contains("custom_args") ? records["custom_args"]["error_prefix"].get<std::string>() + error : error);
    if (!launch.diagnostics.empty()) {
        values["diagnostic_facts"]["custom"] = custom;
        values["diagnostic_facts"]["custom_present"] = !custom.empty();
        emit_diagnostics("custom_args", values);
    }
    plan.command.args.insert(plan.command.args.end(), custom_tokens.begin(), custom_tokens.end());
    plan.command.args.insert(plan.command.args.end(), trailing.begin(), trailing.end());
    for (const auto index : slots(SlotOwnerKind::Root, "environment", "environment")) {
        plan.command.env = invoke<typed::EnvironmentHook>(frame, index, SlotOwnerKind::Root, "environment", "environment", cancel,
            [&](auto target, auto& guard) {
                std::optional<typed::StagingScope> scope;
                std::string destination;
                if (host.os == "windows" && backend == "rocm-stable" && (!external_program ||
                    executable_->compiled().authorized().definition().key.space == DefinitionNamespace::Builtin)) {
                    destination = services.staging_directory(plan.command.program);
                    scope = external_program ? typed::StagingScope::BuiltinExternalTheRock : typed::StagingScope::ManagedTheRock;
                }
                runtime::EnvironmentServices service(guard, environment, destination, scope);
                const auto device_binding = std::find_if(program_.bindings.begin(), program_.bindings.end(),
                    [](const auto& item) { return item.id == "device"; });
                const auto device = device_binding == program_.bindings.end() ? std::string() : options.at(device_binding->public_name).template get<std::string>();
                auto plan = target({runtime::typed_platform(host.os), backend, device,
                    values["launch"].value("executable_directory", std::string()), service.capability()}, service);
                return runtime::StagingConsumer::execute(service.seal(std::move(plan)));
            });
    }
    if (cuda_selection) {
        const auto& [device, selection] = *cuda_selection;
        plan.command.env.insert(plan.command.env.begin(), {"CUDA_VISIBLE_DEVICES", selection.visible_devices});
        const auto category = program_.normalized.at("metadata").at("log_category").get<std::string>();
        LOG(INFO, category.c_str()) << "Selecting " << device << " via CUDA_VISIBLE_DEVICES=" << selection.visible_devices
                                    << " --device " << selection.llama_devices << std::endl;
    }
    if (resolve_windows_rocm_pci) {
        try {
            const auto runtime_device = services.windows_rocm_pci_device(
                requested_device, plan.command.program, plan.command.env);
            const auto category = program_.normalized.at("metadata").at("log_category").get<std::string>();
            LOG(INFO, category.c_str()) << "Resolved ROCm PCI device " << requested_device
                                        << " to " << runtime_device << std::endl;
            bool replaced = false;
            for (std::size_t i = 0; i + 1 < plan.command.args.size(); ++i) {
                if (plan.command.args[i] == "--device" && plan.command.args[i + 1] == requested_device) {
                    plan.command.args[i + 1] = runtime_device;
                    replaced = true;
                    break;
                }
            }
            if (!replaced) {
                plan.command.args.push_back("--device");
                plan.command.args.push_back(runtime_device);
            }
        } catch (const std::exception& e) {
            throw ConfigurationException(std::string("Windows ROCm PCI resolution failed: ") + e.what());
        }
    }
    for (const auto& assignment : launch.environment_set) {
        if (assignment.condition && !evaluate(*assignment.condition, frame).value().get<bool>()) continue;
        const auto value = evaluate(assignment.expression, frame).value().get<std::string>();
        auto found = std::find_if(plan.command.env.begin(), plan.command.env.end(), [&](const auto& item) { return item.first == assignment.name; });
        if (found == plan.command.env.end()) plan.command.env.emplace_back(assignment.name, value);
        else if (launch.environment_order != "set_first") found->second = value;
    }
    const auto& readiness = records["readiness"];
    plan.command.port = values["launch"]["ports"].at(readiness["port"].get<std::string>());
    plan.command.ready_endpoint = readiness["path"];
    plan.readiness_timeout_seconds = readiness["timeout"] == "global" ? services.default_timeout_seconds() :
        readiness["timeout"].is_object() ? std::max(services.default_timeout_seconds(), readiness["timeout"].at("floor_seconds").get<long>()) : readiness["timeout"].get<long>();
    if (plan.container) {
        for (const auto& [name, value] : plan.command.env) {
            if (name == "HOME" || name == "PATH" || name == "LD_PRELOAD" || name == "LD_LIBRARY_PATH" ||
                name == "HIP_VISIBLE_DEVICES" || name == "ROCR_VISIBLE_DEVICES" || name == "CUDA_VISIBLE_DEVICES")
                throw std::invalid_argument("Protected container environment");
        }
        const auto rewrite = [&](std::string& value) {
            const auto found = plan.container_path_rewrites.find(value);
            if (found != plan.container_path_rewrites.end()) value = found->second;
        };
        for (auto& value : plan.command.args) rewrite(value);
        for (auto& item : plan.command.env) rewrite(item.second);
        supply_container_gpu(*plan.container, plan.command.env, services);
        if (!container_installed) install_container();
    }
    plan.watchdog_enabled = records["watchdog"]["policy"] == "standard";
    if (launch.working_directory.at(host.os) == "executable_directory") plan.working_directory = utils::path_to_utf8(utils::path_from_utf8(plan.command.program).parent_path());
    const auto& levels = records["output"]["inherit_levels"];
    plan.output = {std::find(levels.begin(), levels.end(), context.log_level) != levels.end(), records["output"]["filter"].get<bool>()};
    runtime::check_cancelled(cancel);
    auto session = std::make_shared<const ExecutionSession>(ExecutionSession{executable_, frame.data, frame.facts, frame.produced, context.model_name});
    return {std::move(plan), std::move(session)};
}

}
