#pragma once

#include "backend_definition_authorization_internal.h"
#include "backend_definition_v2_internal.h"
#include "backend_hook_contracts_internal.h"
#include "lemon/backends/configured/backend_definition_execution.h"

#include <map>

namespace lemon::backends::execution {

using Json = nlohmann::json;

inline constexpr unsigned compiler_revision = 6;
inline constexpr unsigned defaults_revision = 2;
inline constexpr unsigned binding_revision = 1;
inline constexpr unsigned adapter_revision = 2;

struct Failure {
    std::string code;
    std::string pointer;
};

struct Budget {
    ExecutionCompileLimits limits;
    ExecutionCompileMetrics metrics;
    void work(std::size_t bytes, std::size_t visits = 1);
    void keep(std::size_t bytes);
    void copy(const Json& value);
};

#ifdef LEMONADE_BINDING_TEST
struct Counters {
    std::size_t declaration_copies = 0;
};
extern thread_local Counters counters;
#endif

struct InvocationFrame {
    Json values = Json::object();
    Json options = Json::object();
};

struct Expression {
    enum class Kind { Literal, Ref, Option, Concat, String, Coalesce, Present, Eq, Gt,
        All, Any, Not, When, ParentPath, PathJoin };
    Kind kind = Kind::Literal;
    Json literal;
    std::string reference;
    std::string type;
    std::optional<Json> default_value;
    std::size_t slot = 0;
    std::optional<std::size_t> producer;
    std::optional<std::size_t> fact_field;
    std::vector<Expression> children;
    std::optional<Json> evaluate(const InvocationFrame& frame, const std::vector<OptionBinding>& bindings) const;
};

struct Argument {
    std::string id;
    std::optional<std::string> flag;
    std::string emit = "before_custom_args";
    std::string reserve;
    std::vector<std::string> aliases;
    std::string condition;
    std::vector<std::string> values;
};

struct CustomDefault {
    std::string id;
    std::string args;
    std::string flag;
    std::string stage;
    std::string condition;
    bool respect_merge_args = true;
    std::vector<std::string> aliases;
};

struct Port {
    std::string name;
    std::string strategy;
    bool reject_zero = false;
    std::string error;
    unsigned span = 1;
    unsigned attempts = 1;
    std::string base;
    unsigned offset = 0;
};

struct InstallCase {
    std::string id;
    std::string repo;
    std::map<std::string, std::vector<std::string>> selectors;
    std::string filename;
    std::optional<std::string> version_override;
    std::optional<std::string> sha256;
};

struct InstallProgram {
    std::string strategy;
    std::vector<InstallCase> cases;
    Json records;
};

struct ArtifactProgram {
    std::string name;
    std::string role;
    std::string required_when;
    std::string missing_error;
    Json records;
};

struct EnvironmentAssignment {
    std::string name;
    std::string expression;
    std::optional<std::string> condition;
};

enum class DeviceValidationBackend { Selected, Rocm, Vulkan };
enum class MemoryPlanPolicy { None, Ds4RocmV1, Ds4RocmAfterPortsV1 };
enum class ContentTransform { None, Ds4NoThinkV1 };
enum class RewriteDomain { CanonicalPath, ChatCompletionsSubstring };

struct ExecutionCase {
    std::string id;
    std::vector<std::string> backends;
    std::vector<std::string> os;
    std::string kind;
    std::string container;
    Json program;
    DeviceValidationBackend device_validation_backend = DeviceValidationBackend::Selected;
    MemoryPlanPolicy memory_plan = MemoryPlanPolicy::None;
};

struct MountProgram {
    std::string id;
    std::string artifact;
    std::string expand;
    std::string destination;
    std::string layout;
    std::optional<std::string> condition;
};

struct LaunchProgram {
    std::vector<Json> diagnostics;
    std::vector<ExecutionCase> execution_cases;
    std::vector<MountProgram> mounts;
    std::vector<std::string> prepare_order;
    std::vector<Port> ports;
    std::string program_source;
    std::string install_policy;
    Json fixed_backend;
    std::string environment_preset;
    std::string environment_order;
    std::vector<EnvironmentAssignment> environment_set;
    std::optional<std::size_t> backend_slot;
    std::optional<std::size_t> custom_args_slot;
    std::vector<Argument> argv;
    std::vector<CustomDefault> defaults;
    std::map<ModelType, std::uint64_t> context_floor;
    std::map<std::string, std::string> working_directory;
    Json records;
};

struct OperationProgram {
    OperationDescription description;
    std::string id;
    std::string kind;
    std::string method;
    std::string path;
    std::string port;
    std::string codec;
    std::uint64_t timeout_seconds = 0;
    bool identity = false;
    ContentTransform content_transform = ContentTransform::None;
    RewriteDomain rewrite_domain = RewriteDomain::CanonicalPath;
    bool omit_missing = false;
    std::vector<std::string> remove;
    std::map<std::string, std::string> set;
};

struct FactInput {
    typed::Fact fact;
    std::size_t index;
    std::optional<std::size_t> producer;
    bool operator==(const FactInput& other) const {
        return fact == other.fact && index == other.index && producer == other.producer;
    }
};

struct HookShape {
    typed::Contract contract;
    const char* id;
    const char* stage;
    unsigned abi_revision = 1;
    unsigned implementation_revision = 1;
    std::vector<typed::Effect> effects;
    std::vector<typed::Fact> requires;
    std::vector<typed::Fact> provides;
};

struct SymbolicHook {
    std::size_t grant_ordinal;
    typed::Contract contract;
    LogicalHookSlot slot;
    std::string pointer;
    std::size_t order;
    std::string parameter_digest;
    std::string owner_digest;
    std::string policy_digest;
    unsigned abi_revision;
    unsigned implementation_revision;
    std::vector<typed::Effect> effects;
    std::vector<FactInput> inputs;
    std::vector<typed::Fact> provides;
    std::vector<std::size_t> dependencies;
};

enum class ModelContract { None, HalogenHgnV1, Ds4RocmV1, LlamaCppDecisionV1 };

struct Program {
    ModelContract model_contract = ModelContract::None;
    std::vector<SymbolicHook> hooks;
    Json normalized;
    std::vector<OptionBinding> bindings;
    std::map<std::string, std::size_t> slots;
    std::map<std::string, Expression> expressions;
    LaunchProgram launch;
    InstallProgram install;
    std::vector<ArtifactProgram> artifacts;
    std::vector<OperationProgram> operations;
    std::vector<OperationDescription> descriptions;
};

using SchemaVisitor = std::function<void(const Json&, const std::string&, const std::string&)>;
void schema_walk(const Json& value, const Json& rule, const std::string& pointer,
    Budget& budget, const SchemaVisitor& visitor);
void bind_options(Program& program, Budget& budget);
HookShape hook_shape(typed::Contract contract);
void compile_hooks(const AuthorizedDefinition& token, Program& program, Budget& budget);
bool same_slot(const LogicalHookSlot& left, const LogicalHookSlot& right);
void verify_symbol(const AuthorizedDefinition& token, const SymbolicHook& hook);
std::vector<FactInput> fact_inputs(const Program& program, const SymbolicHook& hook);
std::vector<std::size_t> slot_dependencies(const AuthorizedDefinition& token, const Program& program, const SymbolicHook& hook);
std::pair<std::size_t, std::size_t> model_fact(const std::string& reference, const Program& program);
void compile_expressions(Program& program, Budget& budget);
void compile_programs(Program& program, Budget& budget);
std::string compilation_identity(const ResolvedDefinition& source, const Program& program,
    Budget& budget, unsigned revision = compiler_revision);
ModelType model_type(const std::string& name);
bool type_matches(const Json& value, const std::string& type);
void require(bool condition, const std::string& code, const std::string& pointer);

struct Inspection {
    static const Program& program(const CompiledDefinition& definition);
#ifdef LEMONADE_BINDING_TEST
    static std::shared_ptr<const CompiledDefinition> test_program(const CompiledDefinition& definition, Program program);
#endif
};

}
