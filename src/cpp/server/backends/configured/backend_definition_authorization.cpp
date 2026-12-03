#include "backend_catalog_admission_internal.h"
#include "backend_catalog_ledger_internal.h"
#include "backend_definition_authorization_internal.h"
#include "backend_definition_policy_internal.h"

#include <algorithm>
#include <map>
#include <set>
#include <utility>

namespace lemon::backends {

struct FrozenDefinitionSnapshot::Impl {
    std::shared_ptr<const DefinitionSourceSnapshot> sources;
    std::shared_ptr<const BuiltinExportRegistry> registry;
    std::shared_ptr<const BuiltinExecutionPolicies> builtin_policies;
    DefinitionLimits limits;
};

namespace {
using namespace v2;

void require(bool condition, const std::string& code, const SourceLocation& source) {
    if (!condition) throw AuthorizationFailure{code, source};
}

std::string slot_key(const LogicalHookSlot& slot, Budget& budget) {
    const auto bytes = checked_sum(slot.owner_id.size(), checked_sum(slot.stage.size(), slot.hook_id.size()));
    budget.keep(checked_sum(checked_product(bytes, 3), sizeof(Json) * 12));
    budget.work(checked_product(bytes, 3), 12);
    return slot_json(slot).dump();
}

const Json* at_path(const Json& value, const std::vector<std::string>& tokens, Budget& budget) {
    const auto* current = &value;
    for (const auto& token : tokens) {
        budget.work(token.size(), 1);
        if (!current->is_object() || !current->contains(token)) return nullptr;
        current = &current->at(token);
    }
    return current;
}

const Json* policy_value(const Json& declaration, const DefinitionTarget& target, Budget& budget) {
    const auto* value = at_path(declaration, pointer_tokens(target.path, budget.limits), budget);
    if (value && target.match) {
        if (!value->is_array()) return nullptr;
        const auto field = target.match->field == RecordKey::Field::Id ? "id" : "name";
        const Json* found = nullptr;
        for (const auto& record : *value) {
            budget.work(0, 1);
            if (record.is_object() && record.value(field, Json()) == target.match->value) {
                require(!found, "ambiguous_authority", {{}, ""});
                found = &record;
            }
        }
        value = found ? at_path(*found, pointer_tokens(target.at, budget.limits), budget) : nullptr;
    }
    return value;
}

const Json* owner(const Json& declaration, const LogicalHookSlot& slot, Budget& budget) {
    if (slot.owner_kind == SlotOwnerKind::Operation)
        return policy_value(declaration, {"/operations", RecordKey{RecordKey::Field::Id, slot.owner_id}, ""}, budget);
    if (slot.owner_kind == SlotOwnerKind::Artifact)
        return policy_value(declaration, {"/artifacts/" + pointer_token(slot.owner_id), {}, ""}, budget);
    return &declaration;
}

bool hook_position(const std::vector<std::string>& path) {
    if (path.size() >= 2 && path[0] == "hooks") return true;
    if (path.size() >= 2 && path[0] == "install" && path[1] == "hook") return true;
    if (path.size() >= 3 && path[0] == "artifacts" && path[2] == "hook") return true;
    if (path.size() >= 3 && path[0] == "operations") {
        if (path[2] == "handler") return true;
        if (path.size() >= 4 && (path[2] == "request" || path[2] == "response") && path[3] == "hooks") return true;
    }
    return false;
}

void inspect_value(const Json& value, std::vector<std::string>& path, SourceLocation source, Budget& budget) {
    budget.work(source.pointer.size(), 1);
    require(!hook_position(path), "authored_hook_selection", source);
    if (!path.empty() && (path.size() == 1 || (path.size() == 2 && path[0] == "metadata")))
        for (const auto* field : {"origin", "authority", "grants", "compatibility", "trusted_compatibility", "builtin_launch"})
            require(path.back() != field, "forbidden_authority_control", source);
    if (path.size() <= 1 && value.is_object()) for (const auto* field : {"origin", "authority", "grants", "compatibility", "trusted_compatibility", "builtin_launch"})
        require(!value.contains(field), "forbidden_authority_control", {source.document, source.pointer + "/" + field});
    // Literal expression payloads do not introduce definition control syntax.
    const bool descend = path.empty() || (path.size() == 1 &&
        (path[0] == "hooks" || path[0] == "install" || path[0] == "artifacts" || path[0] == "operations")) ||
        (path.size() == 2 && (path[0] == "operations" || path[0] == "artifacts")) ||
        (path.size() == 3 && path[0] == "operations" && (path[2] == "request" || path[2] == "response"));
    if (!descend || !value.is_structured()) return;
    for (auto it = value.begin(); it != value.end(); ++it) {
        const auto token = value.is_object() ? it.key() : std::to_string(it - value.begin());
        path.push_back(token);
        auto child = source;
        child.pointer = join_pointer(child.pointer, token, budget.limits);
        inspect_value(it.value(), path, std::move(child), budget);
        path.pop_back();
    }
}

void inspect_owner_value(const Json* value, std::vector<std::string>& path, const NodePtr& root,
    const BuiltinExportContract* contract, const SourceLocation& source, Budget& budget, std::string operation_id = "") {
    if (!contract) return;
    budget.work(0, 1);
    if (path.size() >= 2 && path[0] == "operations" && operation_id.empty()) {
        if (path.size() == 2 && value && value->is_object() && value->contains("id")) operation_id = value->at("id").get<std::string>();
        else {
            const auto record = effective_node(root, "/operations/" + pointer_token(path[1]), budget.limits);
            if (record && record->object.count("id")) operation_id = record->object.at("id")->scalar.get<std::string>();
        }
    }
    if (path.size() >= 3 && path[0] == "operations") for (const auto& policy : contract->owners)
        if (policy.id == operation_id)
            for (const auto& field : policy.sealed_fields)
                require(path[2] != field, "authored_owner_change", source);
    if (path.size() >= 3 && path[0] == "artifacts") for (const auto& policy : contract->slots)
        if (policy.slot.owner_kind == SlotOwnerKind::Artifact && policy.slot.owner_id == path[1])
            require(path[2] == "hook", "authored_owner_change", source);
    const bool descend = path.empty() || (path.size() == 1 && (path[0] == "operations" || path[0] == "artifacts")) ||
        (path.size() == 2 && (path[0] == "operations" || path[0] == "artifacts"));
    if (!value || !value->is_structured() || !descend) return;
    for (auto it = value->begin(); it != value->end(); ++it) {
        const auto name = value->is_object() ? it.key() : std::to_string(it - value->begin());
        path.push_back(name);
        inspect_owner_value(&it.value(), path, root, contract, source, budget, operation_id);
        path.pop_back();
    }
}

void erase_target(Json& declaration, const DefinitionTarget& target, Budget& budget) {
    auto tokens = pointer_tokens(target.path, budget.limits);
    Json* current = &declaration;
    if (target.match) {
        for (const auto& token : tokens) {
            if (!current->is_object() || !current->contains(token)) return;
            current = &current->at(token);
        }
        if (!current->is_array()) return;
        const auto field = target.match->field == RecordKey::Field::Id ? "id" : "name";
        Json* record = nullptr;
        for (auto& item : *current) if (item.value(field, Json()) == target.match->value) record = &item;
        if (!record) return;
        current = record;
        tokens = pointer_tokens(target.at, budget.limits);
    }
    if (tokens.empty()) return;
    for (std::size_t i = 0; i + 1 < tokens.size(); ++i) {
        if (!current->is_object() || !current->contains(tokens[i])) return;
        current = &current->at(tokens[i]);
    }
    if (current->is_object()) current->erase(tokens.back());
}

Json data_projection(const Json& declaration, const Json& base, const ExportSlotPolicy& policy,
    const BuiltinExportContract& contract, const Json& final_declaration, Budget& budget, bool shared = false) {
    const auto metrics = measure(declaration, budget);
    budget.keep(checked_sum(metrics.bytes, checked_product(metrics.nodes, sizeof(Json))));
    budget.work(metrics.bytes, metrics.nodes);
    auto result = declaration;
    for (const auto* field : {"id", "recipe", "schema_version", "rationale", "hooks"}) result.erase(field);
    if (result.contains("install")) result["install"].erase("hook");
    if (shared) {
        for (const auto& slot : contract.slots) for (const auto& rule : slot.mutable_inputs) erase_target(result, rule.target, budget);
        mask_fragments(result, contract.mutable_fragments, budget);
    } else {
        for (const auto& rule : policy.mutable_inputs) erase_target(result, rule.target, budget);
        mask_fragments(result, policy.mutable_fragments, budget);
    }
    if (!final_declaration.value("hooks", Json::object()).contains("launch") && result.contains("launch")) {
        auto& order = result["launch"]["prepare_order"];
        order.erase(std::remove(order.begin(), order.end(), Json("hook")), order.end());
    }
    Json operations = Json::object();
    if (result.contains("operations")) for (const auto& source_operation : result["operations"]) {
        const auto operation_metrics = measure(source_operation, budget);
        budget.keep(checked_sum(operation_metrics.bytes, checked_product(operation_metrics.nodes, sizeof(Json))));
        auto operation = source_operation;
        const auto id = operation.at("id").get<std::string>();
        const LogicalHookSlot slot{SlotOwnerKind::Operation, id, "", ""};
        if (!owner(base, slot, budget)) continue;
        operation.erase("handler");
        for (const auto* stage : {"request", "response"}) if (operation.contains(stage)) {
            operation[stage].erase("hooks");
            if (operation[stage].empty()) operation.erase(stage);
        }
        operations[id] = std::move(operation);
    }
    result["operations"] = std::move(operations);
    if (result.contains("artifacts")) for (auto& artifact : result["artifacts"]) artifact.erase("hook");
    for (const auto& removed : contract.slots) if (removed.removal == SlotRemoval::WithOwner && !owner(final_declaration, removed.slot, budget)) {
        const auto& slot = removed.slot;
        if (slot.owner_kind == SlotOwnerKind::Operation) result["operations"].erase(slot.owner_id);
        if (slot.owner_kind == SlotOwnerKind::Artifact && result.contains("artifacts")) result["artifacts"].erase(slot.owner_id);
    }
    for (const auto& removed : contract.owners) if (removed.allow_removal &&
        !owner(final_declaration, {SlotOwnerKind::Operation, removed.id, "", ""}, budget)) result["operations"].erase(removed.id);
    return result;
}

bool same_source(const SourceLocation& left, const SourceLocation& right) {
    return key_string(left.document) == key_string(right.document) && left.pointer == right.pointer;
}

void verify_provenance(const NodePtr& before, const NodePtr& after, const SourceLocation& source, Budget& budget,
    const std::string& code = "hook_provenance_changed") {
    budget.work(0, 1);
    require(before && after && before->kind == after->kind && same_source(location(before->origin), location(after->origin)),
        code, source);
    require(before->object.size() == after->object.size() && before->array.size() == after->array.size(), code, source);
    for (const auto& [name, child] : before->object) {
        const auto found = after->object.find(name);
        require(found != after->object.end(), code, source);
        verify_provenance(child, found->second, source, budget, code);
    }
    for (std::size_t i = 0; i < before->array.size(); ++i) verify_provenance(before->array[i], after->array[i], source, budget, code);
}

void verify_owner_aliases(const Json& declaration, const Json& base, const ExportSlotPolicy& policy, Budget& budget, const SourceLocation& source) {
    const auto& slot = policy.slot;
    const auto* original = owner(base, slot, budget);
    if (slot.owner_kind == SlotOwnerKind::Artifact && declaration.contains("artifacts")) for (const auto& [name, artifact] : declaration["artifacts"].items()) {
        budget.work(0, 1);
        if (name == slot.owner_id) continue;
        require(artifact.value("role", Json()) != original->value("role", Json()), "protected_owner_recreated", source);
    }
}

NodePtr operation_owner_node(const NodePtr& root, const std::string& id, Budget& budget) {
    const auto operations = effective_node(root, "/operations", budget.limits);
    if (!operations) return {};
    for (const auto& operation : operations->array) {
        budget.work(0, 1);
        const auto found = operation->object.find("id");
        if (found != operation->object.end() && found->second->scalar == id) return operation;
    }
    return {};
}

void verify_operation_owners(const ResolvedDefinition& definition, const ResolvedDefinition& parent,
    const BuiltinExportContract& contract, const std::set<std::string>& selected,
    const NodePtr& parent_root, const NodePtr& current_root, Budget& budget) {
    const SourceLocation source{definition.key, "/operations"};
    std::set<std::string> surviving;
    for (const auto& policy : contract.owners) {
        const LogicalHookSlot slot{SlotOwnerKind::Operation, policy.id, "", ""};
        const auto* current = owner(definition.declaration, slot, budget);
        if (!current) continue;
        require(owner(parent.declaration, slot, budget) != nullptr, "owner_reintroduced", source);
        require(operation_owner_semantics(*current, budget) == policy.semantics, "owner_semantics_changed", source);
        const auto before = operation_owner_node(parent_root, policy.id, budget);
        const auto after = operation_owner_node(current_root, policy.id, budget);
        require(before && after, "owner_provenance_changed", source);
        for (const auto& field : policy.sealed_fields) {
            const auto a = before->object.find(field), b = after->object.find(field);
            require((a == before->object.end()) == (b == after->object.end()), "owner_provenance_changed", source);
            if (a != before->object.end()) verify_provenance(a->second, b->second, source, budget, "owner_provenance_changed");
        }
        for (const auto& dependency : policy.required_owners)
            require(owner(definition.declaration, {SlotOwnerKind::Operation, dependency, "", ""}, budget) != nullptr, "required_owner_removed", source);
        for (const auto* stage : {"request", "response", "handler"}) {
            const auto& chain = std::string_view(stage) == "request" ? policy.request_hooks :
                std::string_view(stage) == "response" ? policy.response_hooks : policy.handler_hooks;
            std::vector<std::string> expected;
            for (const auto& hook : chain) {
                const auto abi_stage = std::string_view(stage) != "handler" ? std::string(stage) :
                    current->at("delivery") == "streaming" ? "sink_operation" :
                    current->at("delivery") == "realtime" ? "realtime_operation" : "operation";
                if (selected.count(slot_key({SlotOwnerKind::Operation, policy.id, abi_stage, hook}, budget))) {
                    budget.keep(checked_sum(sizeof(std::string), hook.size()));
                    expected.push_back(hook);
                }
            }
            require(operation_hook_chain(*current, stage, budget) == expected, "owner_chain_changed", source);
        }
        budget.keep(checked_sum(sizeof(std::string), policy.id.size()));
        require(surviving.insert(policy.id).second, "ambiguous_authority", source);
    }
    for (const auto& operation : definition.declaration.at("operations")) {
        if (surviving.count(operation.at("id").get<std::string>())) continue;
        for (const auto& protected_owner : contract.owners)
            require(!operation_owners_collide(operation, protected_owner.semantics, budget), "protected_owner_recreated", source);
    }
}

}

namespace v2 {

void verify_slot_shape(const HookSelection& selection, const ExportSlotPolicy& policy,
    const SourceLocation& source, Budget& budget) {
    const auto* abi = find_hook_abi(selection.slot.hook_id);
    require(abi && abi->stage == selection.slot.stage && abi->revision == policy.hook_abi_revision &&
        (abi->operations.empty() || std::find(abi->operations.begin(), abi->operations.end(), selection.operation) != abi->operations.end()),
        "hook_abi_changed", source);
    require(digest("lemonade.backend-hook-parameters.v1\n", selection.parameters, budget) == policy.parameter_digest, "hook_parameters_changed", source);
    require(digest("lemonade.backend-hook-owner.v1\n", selection.owner_semantics, budget) == policy.owner_semantics_digest, "hook_owner_changed", source);
    require(selection.ordered_hooks == policy.ordered_hooks, "hook_order_changed", source);
}

std::vector<LogicalHookSlot> verify_surviving_grants(const ResolvedDefinition& definition,
    const ResolvedDefinition& parent, const ResolvedDefinition& base, const BuiltinExportContract* contract,
    const std::vector<LogicalHookSlot>& inherited_slots, const NodePtr& parent_root, const NodePtr& current_root,
    Budget& budget) {
    const auto& key = definition.key;
    const auto& limits = budget.limits;
    if (contract) for (const auto& policy : contract->owners)
        require(policy.allow_removal || owner(definition.declaration, {SlotOwnerKind::Operation, policy.id, "", ""}, budget),
            "mandatory_owner_removed", {key, "/operations"});
    const auto selections = hook_selections(definition.declaration, budget);
    std::set<std::string> selected;
    std::vector<LogicalHookSlot> surviving;
    for (const auto& selection : selections) {
        const SourceLocation source{key, selection.pointer};
        const auto name = slot_key(selection.slot, budget);
        require(selected.insert(name).second, "ambiguous_authority", source);
        const auto inherited = std::find_if(inherited_slots.begin(), inherited_slots.end(),
            [&](const auto& grant) { return slot_key(grant, budget) == name; });
        require(inherited != inherited_slots.end(), "grant_growth", source);
        require(contract != nullptr, "invalid_authority_graph", source);
        const auto& export_contract = *contract;
        const auto found_policy = std::find_if(export_contract.slots.begin(), export_contract.slots.end(),
            [&](const auto& policy) { return slot_key(policy.slot, budget) == name; });
        require(found_policy != export_contract.slots.end(), "invalid_authority_graph", source);
        const auto& policy = *found_policy;
        verify_slot_shape(selection, policy, source, budget);
        const auto parent_selections = hook_selections(parent.declaration, budget);
        const auto original = std::find_if(parent_selections.begin(), parent_selections.end(),
            [&](const auto& item) { return slot_key(item.slot, budget) == name; });
        require(original != parent_selections.end(), "grant_growth", source);
        verify_provenance(effective_node(parent_root, original->pointer, limits),
            effective_node(current_root, selection.pointer, limits), source, budget);
        for (const auto& target : policy.sealed_inputs) {
            const auto* before = policy_value(base.declaration, target, budget);
            const auto* after = policy_value(definition.declaration, target, budget);
            require(before && after && *before == *after, "sealed_input_changed", source);
        }
        for (const auto& rule : policy.mutable_inputs) require(accepts_mutable_value(rule,
            policy_value(definition.declaration, rule.target, budget), budget), "invalid_mutable_input", source);
        validate_fragments(policy.mutable_fragments, definition.declaration, base.declaration, budget);
        require(data_projection(definition.declaration, base.declaration, policy, export_contract, definition.declaration, budget) ==
            data_projection(base.declaration, base.declaration, policy, export_contract, definition.declaration, budget), "sealed_data_changed", source);
        surviving.push_back(selection.slot);
    }
    if (contract) for (const auto& policy : contract->slots) {
        const SourceLocation source{key, "/edits"};
        const auto exists = selected.count(slot_key(policy.slot, budget));
        if (!exists) {
            const auto* retained_owner = owner(definition.declaration, policy.slot, budget);
            require(policy.removal == SlotRemoval::Independent ||
                (policy.removal == SlotRemoval::WithOwner && !retained_owner), "mandatory_slot_removed", source);
        } else {
            for (const auto& required : policy.required_slots) require(selected.count(slot_key(required, budget)), "required_slot_removed", source);
            for (const auto& phase : policy.required_phases) require(definition.declaration.value("hooks", Json::object()).contains(phase), "required_phase_removed", source);
        }
        if (policy.removal != SlotRemoval::Independent && policy.slot.owner_kind == SlotOwnerKind::Artifact)
            verify_owner_aliases(definition.declaration, base.declaration, policy, budget, source);
    }
    if (contract) verify_operation_owners(definition, parent, *contract, selected, parent_root, current_root, budget);
    if (contract && !contract->mutable_fragments.empty()) {
        validate_fragments(contract->mutable_fragments, definition.declaration, base.declaration, budget);
        ExportSlotPolicy envelope{};
        require(data_projection(definition.declaration, base.declaration, envelope, *contract, definition.declaration, budget, true) ==
            data_projection(base.declaration, base.declaration, envelope, *contract, definition.declaration, budget, true), "fragment_scope_escape", {key, ""});
    }
    return surviving;

}

}

struct ResolvedAuthority::Impl {
    using GrantIdentity = SealedHookGrant;
    std::shared_ptr<const FrozenDefinitionSnapshot> snapshot;
    std::shared_ptr<const ResolvedDefinition> resolved;
    std::shared_ptr<const ResolvedDefinition> base;
    const BuiltinExportContract* contract = nullptr;
    std::string registry_digest;
    std::uint32_t authorization_revision = 2;
    bool builtin = false;
    std::vector<GrantIdentity> grants;
    std::optional<SealedExecutionOwner> execution_owner;
};

FrozenDefinitionSnapshotResult BuiltinCatalogLoader::freeze_sources(const std::vector<DefinitionSourceView>& sources,
    std::shared_ptr<const BuiltinExportRegistry> registry, const DefinitionLimits& limits, std::size_t* retained,
    std::shared_ptr<const BuiltinExecutionPolicies> builtin_policies) {
    FrozenDefinitionSnapshotResult result;
    const auto input = make_v2_source_snapshot_accounted(sources, limits, retained);
    result.diagnostics = input.diagnostics;
    if (!input.snapshot) return result;
    const auto audit = audit_export_contracts(registry->exports(), input.snapshot, installed_hook_abis(), registry->digest(), limits);
    result.diagnostics = audit;
    if (!audit.entries.empty() || audit.truncated) return result;
    if (builtin_policies) {
        const auto builtin_audit = audit_export_contracts(builtin_policies->leaves, input.snapshot,
            installed_hook_abis(), builtin_policies->digest, limits);
        result.diagnostics = builtin_audit;
        if (!builtin_audit.entries.empty() || builtin_audit.truncated) return result;
    }
    accounting::owned(sizeof(FrozenDefinitionSnapshot::Impl) + sizeof(FrozenDefinitionSnapshot) + 128);
    auto impl = std::make_shared<FrozenDefinitionSnapshot::Impl>();
    impl->sources = input.snapshot;
    impl->registry = std::move(registry);
    impl->builtin_policies = std::move(builtin_policies);
    impl->limits = limits;
    auto snapshot = std::shared_ptr<FrozenDefinitionSnapshot>(new FrozenDefinitionSnapshot());
    snapshot->impl_ = std::move(impl);
    result.snapshot = std::move(snapshot);
    return result;
}

FrozenDefinitionSnapshotResult BuiltinCatalogLoader::freeze(const std::vector<DefinitionSourceView>& external_sources,
    const DefinitionLimits& limits) {
    for (const auto& source : external_sources) if (source.key.space != DefinitionNamespace::External || source.key.contract != 0) {
        FrozenDefinitionSnapshotResult result;
        if (limits.diagnostics) result.diagnostics.entries.push_back({"origin_promotion", source.key.id, "", "External intake requires external origin", {}, {}, {}});
        else result.diagnostics.truncated = true;
        return result;
    }
    const auto builtins = freeze_embedded(limits);
    if (!builtins.snapshot) return builtins;
    std::size_t retained = 0;
    try { return compose(builtins.snapshot, external_sources, limits, retained); }
    catch (const LimitExceeded&) {
        FrozenDefinitionSnapshotResult result;
        if (limits.diagnostics) result.diagnostics.entries.push_back({"limit_exceeded", "", "", "Definition snapshot exceeds limits", {}, {}, {}});
        else result.diagnostics.truncated = true;
        return result;
    }
}

const BuiltinExportRegistry& BuiltinCatalogLoader::selected_exports() {
    return installed_exports();
}

FrozenDefinitionSnapshotResult BuiltinCatalogLoader::freeze_embedded(const DefinitionLimits& limits) {
    for (const auto& source : embedded_v2_sources())
        require(source.key.space == DefinitionNamespace::Builtin && source.key.contract != 0,
            "invalid_builtin_source", {source.key, ""});
    return freeze_sources(embedded_v2_sources(), std::make_shared<const BuiltinExportRegistry>(selected_exports()),
        limits, nullptr, std::make_shared<const BuiltinExecutionPolicies>(embedded_v2_policies()));
}

std::vector<DefinitionKey> BuiltinCatalogLoader::builtin_leaves(const FrozenDefinitionSnapshot& snapshot) {
    std::vector<DefinitionKey> result;
    if (snapshot.impl_->builtin_policies) for (const auto& policy : snapshot.impl_->builtin_policies->leaves)
        result.push_back({DefinitionNamespace::Builtin, policy.key.id, policy.key.contract});
    return result;
}

std::vector<std::shared_ptr<const ResolvedDefinition>> CatalogAdmissionBuilder::builtin_definitions(const FrozenDefinitionSnapshot& snapshot) {
    std::vector<std::shared_ptr<const ResolvedDefinition>> result;
    DefinitionResolver resolver(snapshot.impl_->sources, snapshot.impl_->limits);
    for (const auto& key : BuiltinCatalogLoader::builtin_leaves(snapshot)) {
        const auto resolved = resolver.resolve(key);
        if (!resolved.definition) throw std::logic_error("Invalid builtin leaf");
        result.push_back(resolved.definition);
    }
    return result;
}

DefinitionAuthorizationResult BuiltinCatalogLoader::authorize_builtin(std::shared_ptr<const FrozenDefinitionSnapshot> snapshot,
    const DefinitionKey& leaf, std::size_t* retained) {
    return DefinitionAuthorizer(std::move(snapshot)).authorize_impl(leaf, retained, true);
}

FrozenDefinitionSnapshotResult BuiltinCatalogLoader::compose(std::shared_ptr<const FrozenDefinitionSnapshot> builtins,
    const std::vector<DefinitionSourceView>& external_sources, const DefinitionLimits& limits, std::size_t& retained) {
    std::vector<DefinitionSourceView> sources;
    accounting::owned(checked_product(checked_sum(external_sources.size(), builtins->impl_->sources->sources.size()),
        sizeof(DefinitionSourceView) + sizeof(DefinitionKey)));
    charge(retained, checked_product(checked_sum(external_sources.size(), builtins->impl_->sources->sources.size()),
        sizeof(DefinitionSourceView) + sizeof(DefinitionKey)), limits.retained_logical_bytes);
    for (const auto& [key, source] : builtins->impl_->sources->sources)
        if (source.key.space == DefinitionNamespace::Builtin) sources.push_back({source.key, source.bytes, ""});
    for (const auto& source : external_sources) {
        require(source.key.space == DefinitionNamespace::External && source.key.contract == 0, "origin_promotion", {source.key, ""});
        sources.push_back(source);
    }
    return freeze_sources(sources, builtins->impl_->registry, limits, &retained, builtins->impl_->builtin_policies);
}

#ifdef LEMON_BACKEND_EXPORT_TESTING
FrozenDefinitionSnapshotResult BuiltinCatalogLoader::test_freeze(const std::vector<DefinitionSourceView>& sources,
    std::shared_ptr<const BuiltinExportRegistry> registry, const DefinitionLimits& limits) {
    return freeze_sources(sources, std::move(registry), limits);
}

FrozenDefinitionSnapshotResult BuiltinCatalogLoader::test_freeze_builtins(const std::vector<DefinitionSourceView>& sources,
    const BuiltinExecutionPolicies& policies, const DefinitionLimits& limits) {
    for (const auto& source : sources) if (source.key.space != DefinitionNamespace::Builtin || source.key.contract == 0)
        return {nullptr, {limits.diagnostics ? std::vector<CompositionDiagnostic>{{"invalid_builtin_source", source.key.id, "", "Invalid embedded source", {}, {}, {}}} :
            std::vector<CompositionDiagnostic>{}, limits.diagnostics == 0}};
    const auto empty = test_exports({}, nullptr, installed_hook_abis(),
        v2::export_registry_digest({}, installed_hook_abis()));
    return freeze_sources(sources, empty, limits,
        nullptr, std::make_shared<const BuiltinExecutionPolicies>(policies));
}
#endif

FrozenDefinitionSnapshotResult load_v2_authority_snapshot(const std::vector<DefinitionSourceView>& external_sources,
    const DefinitionLimits& limits) {
    return BuiltinCatalogLoader::freeze(external_sources, limits);
}

#ifdef LEMON_BACKEND_EXPORT_TESTING
void CatalogAdmissionBuilder::test_detach_ticket(const AuthorizedDefinition& token) {
    const_cast<AuthorizedDefinition&>(token).ticket_.reset();
}

std::shared_ptr<const AuthorizedDefinition> CatalogAdmissionBuilder::test_clone_token(const AuthorizedDefinition& token) {
    auto copy = std::shared_ptr<AuthorizedDefinition>(new AuthorizedDefinition());
    copy->definition_ = token.definition_;
    copy->authority_ = token.authority_;
    copy->ticket_ = token.ticket_;
    return copy;
}

std::shared_ptr<const FrozenBuiltinCatalog> CatalogAdmissionBuilder::test_with_seeds(
    std::shared_ptr<const FrozenBuiltinCatalog> builtins, const std::vector<BuiltinRegistrationSeed>& seeds) {
    auto copy = std::shared_ptr<FrozenBuiltinCatalog>(new FrozenBuiltinCatalog(*builtins));
    copy->seeds_ = &seeds;
    return copy;
}

std::shared_ptr<const FrozenBuiltinCatalog> CatalogAdmissionBuilder::test_builtins(
    std::shared_ptr<const FrozenDefinitionSnapshot> authority, const std::vector<DefinitionSourceView>& sources) {
    auto value = std::shared_ptr<FrozenBuiltinCatalog>(new FrozenBuiltinCatalog());
    value->authority_ = std::move(authority);
    value->identity_ = value->authority_->impl_->registry->digest();
    std::set<std::string> seen;
    for (const auto& source : sources) if (seen.insert(source.key.id).second) {
        value->ids_.insert(source.key.id);
        ++value->definitions_;
        value->source_bytes_ = checked_sum(value->source_bytes_, source.bytes.size());
    }
    value->logical_bytes_ = value->authority_->impl_->sources->logical_bytes;
    const DefinitionLimits limits;
    Budget budget{limits, {}, value->logical_bytes_};
    budget.keep(sizeof(FrozenBuiltinCatalog) + sizeof(FrozenDefinitionSnapshot::Impl));
    for (const auto& contract : value->authority_->impl_->registry->exports()) {
        const auto policy = export_policy_json(contract);
        const auto metrics = measure(policy, budget);
        budget.keep(checked_sum(metrics.bytes, checked_product(metrics.nodes, sizeof(Json) * 4)));
    }
    return value;
}

#endif

std::string CatalogAdmissionBuilder::authority_identity(const AuthorizedDefinition& definition) {
    const auto& authority = *definition.authority_.impl_;
    Json grants = Json::array();
    for (const auto& grant : authority.grants) grants.push_back({{"builtin", grant.base_id},
        {"contract", grant.contract_major}, {"slot", slot_json(grant.slot)}});
    Json value = {{"revision", authority.authorization_revision},
        {"registry", authority.registry_digest}, {"definition", authority.resolved->definition_hash},
        {"dependencies", authority.resolved->dependency_digest}, {"grants", grants}};
    if (authority.execution_owner) value["execution_owner"] = authority.execution_owner->digest;
    if (authority.builtin) {
        value["builtin_policy"] = authority.contract->policy_digest;
        value["builtin_registry"] = authority.snapshot->impl_->builtin_policies->digest;
        value["source"] = authority.resolved->source_digest;
    }
    return identity("lemonade.backend-authorization.v1\n", value);
}

const ResolvedDefinition& AuthorizedDefinition::definition() const noexcept { return *definition_; }
const ResolvedAuthority& AuthorizedDefinition::authority() const noexcept { return authority_; }

#ifdef LEMON_BACKEND_EXPORT_TESTING
std::shared_ptr<const AuthorizedDefinition> AuthorityInspection::test_without_grants(const AuthorizedDefinition& token) {
    auto clone = std::shared_ptr<AuthorizedDefinition>(new AuthorizedDefinition());
    clone->definition_ = token.definition_;
    clone->ticket_ = token.ticket_;
    auto authority = std::make_shared<ResolvedAuthority::Impl>(*token.authority_.impl_);
    authority->grants.clear();
    clone->authority_.impl_ = std::move(authority);
    return clone;
}
#endif

bool container_capable(const nlohmann::json& declaration) {
    return declaration.value("kind", "local") != "local" || declaration.contains("containers") ||
        declaration.at("launch").contains("execution");
}

nlohmann::json container_execution_owner(const nlohmann::json& declaration) {
    const auto& launch = declaration.at("launch");
    nlohmann::json artifacts = nlohmann::json::object();
    const auto artifact_records = declaration.value("artifacts", nlohmann::json::object());
    for (const auto& [name, artifact] : artifact_records.items()) {
        artifacts[name] = artifact;
        artifacts[name].erase("hook");
        if (!artifacts[name].contains("required_when")) artifacts[name]["required_when"] = true;
    }
    auto install = declaration.at("install");
    if (!install.contains("cases")) install["cases"] = nlohmann::json::array();
    auto environment = launch.at("environment");
    if (!environment.contains("set")) environment["set"] = nlohmann::json::array();
    if (!environment.contains("order")) environment["order"] = "preset_first";
    nlohmann::json result = {{"kind", declaration.at("kind")}, {"recipe", declaration.at("recipe")},
        {"containers", declaration.value("containers", nlohmann::json::object())},
        {"install", install}, {"artifacts", artifacts},
        {"backend", launch.at("backend")}, {"execution", launch.at("execution")},
        {"mounts", launch.at("mounts")}, {"address", launch.at("address")},
        {"environment", environment}, {"working_directory", launch.at("working_directory")},
        {"protected_environment", {"HOME", "LD_PRELOAD", "LD_LIBRARY_PATH", "PATH", "HIP_VISIBLE_DEVICES", "ROCR_VISIBLE_DEVICES", "CUDA_VISIBLE_DEVICES"}},
        {"confinement", "lemonade-isolated-v1"}};
    if (declaration.contains("model_contract")) {
        result["model_contract"] = declaration.at("model_contract");
        result["slot_policy"] = declaration.at("metadata").at("slot_policy");
    }
    nlohmann::json transforms = nlohmann::json::array();
    for (const auto& operation : declaration.at("operations")) {
        if (operation.contains("request") && operation.at("request").contains("content_transform"))
            transforms.push_back({{"id", operation.at("id")}, {"transform", operation.at("request").at("content_transform")}});
        if (operation.at("request").contains("rewrite_domain"))
            transforms.push_back({{"id", operation.at("id")}, {"rewrite_domain", operation.at("request").at("rewrite_domain")}});
    }
    if (!transforms.empty()) result["content_transforms"] = std::move(transforms);
    if (launch.contains("diagnostics")) {
        auto custom = launch.value("custom_args", nlohmann::json());
        if (custom.is_object()) {
            if (!custom.contains("defaults")) custom["defaults"] = nlohmann::json::array();
            for (auto& record : custom["defaults"]) {
                if (!record.contains("when")) record["when"] = true;
                if (!record.contains("aliases")) record["aliases"] = nlohmann::json::array();
            }
        }
        auto options = declaration.at("metadata").value("options", nlohmann::json::array());
        for (auto& option : options) {
            if (option.is_object()) {
                option.erase("help");
                option.erase("group");
                option.erase("ui");
            }
        }
        result["diagnostics"] = {{"records", launch.at("diagnostics")}, {"prepare_order", launch.at("prepare_order")},
            {"category", declaration.at("metadata").value("log_category", declaration.at("metadata").at("server_name"))},
            {"load_log_policy", launch.value("load_log_policy", "none")},
            {"options", std::move(options)},
            {"custom_args", custom},
            {"ports", launch.at("ports")}, {"readiness", launch.at("readiness")}};
    }
    if (launch.contains("pre_install_refusal"))
        result["pre_install_refusal"] = {{"policy", launch.at("pre_install_refusal")}, {"prepare_order", launch.at("prepare_order")}};
    if (launch.contains("builtin_load_log"))
        result["builtin_load_log"] = {{"binding", launch.at("builtin_load_log")},
            {"model_contract", declaration.value("model_contract", "")},
            {"category", declaration.at("metadata").value("log_category", declaration.at("metadata").at("server_name"))}};
    if (launch.value("direct_stream_policy", "strict") == "builtin_container_legacy") {
        auto operations = declaration.at("operations");
        for (auto& operation : operations) {
            auto& request = operation.at("request");
            if (!request.contains("remove")) request["remove"] = nlohmann::json::array();
            if (!request.contains("set")) request["set"] = nlohmann::json::object();
            if (!request.contains("omit_missing")) request["omit_missing"] = false;
            if (operation.contains("transport")) {
                auto& transport = operation.at("transport");
                if (transport.at("kind") == "http_json" && !transport.contains("response_codec")) transport["response_codec"] = "json.v1";
                if (transport.at("kind") == "http_sse" && !transport.contains("stream_codec")) transport["stream_codec"] = "openai_sse.v1";
            }
        }
        result["direct_stream"] = {{"policy", "builtin_container_legacy"}, {"operations", operations}};
    }
    return result;
}

bool AuthorityInspection::permits_execution(const AuthorizedDefinition& token, const nlohmann::json& declaration) {
    const auto& authority = *token.authority().impl_;
    const auto& owner = authority.execution_owner;
    if (!container_capable(declaration)) return !owner;
    return authority.builtin && owner && token.definition().key.space == DefinitionNamespace::Builtin &&
        v2::key_string(owner->leaf) == v2::key_string(token.definition().key) &&
        owner->semantics == container_execution_owner(declaration) &&
        owner->digest == v2::identity("lemonade.backend-container-owner.v1\n", owner->semantics);
}

std::size_t AuthorityInspection::policy_count(const AuthorizedDefinition& token) noexcept {
    const auto* contract = token.authority().impl_->contract;
    return contract ? contract->slots.size() : 0;
}
std::size_t AuthorityInspection::grant_count(const AuthorizedDefinition& token) noexcept {
    return token.authority().impl_->grants.size();
}
const SealedHookGrant& AuthorityInspection::grant(const AuthorizedDefinition& token, std::size_t ordinal) {
    return token.authority().impl_->grants.at(ordinal);
}
const ExportSlotPolicy& AuthorityInspection::policy(const AuthorizedDefinition& token, std::size_t ordinal) {
    const auto& authority = *token.authority().impl_;
    const auto& slot = authority.grants.at(ordinal).slot;
    if (authority.contract) for (const auto& policy : authority.contract->slots) {
        const auto& candidate = policy.slot;
        if (slot.owner_kind == candidate.owner_kind && slot.owner_id == candidate.owner_id &&
            slot.stage == candidate.stage && slot.hook_id == candidate.hook_id) return policy;
    }
    throw std::logic_error("Sealed grant has no retained policy");
}

DefinitionAuthorizer::DefinitionAuthorizer(std::shared_ptr<const FrozenDefinitionSnapshot> snapshot) : snapshot_(std::move(snapshot)) {}

DefinitionAuthorizationResult DefinitionAuthorizer::authorize(const DefinitionKey& leaf) const {
    return authorize_accounted(leaf, nullptr);
}

DefinitionAuthorizationResult DefinitionAuthorizer::authorize_accounted(const DefinitionKey& leaf, std::size_t* shared_retained) const {
    return authorize_impl(leaf, shared_retained, false);
}

DefinitionAuthorizationResult DefinitionAuthorizer::authorize_impl(const DefinitionKey& leaf, std::size_t* shared_retained, bool builtin) const {
    DefinitionAuthorizationResult result;
    const auto limits = snapshot_ ? snapshot_->impl_->limits : DefinitionLimits{};
    const auto error = [&](const std::string& code, const SourceLocation& source) {
        if (result.diagnostics.entries.size() < limits.diagnostics)
            result.diagnostics.entries.push_back({code, source.document.id, source.pointer, "Definition authorization failed", {}, source, {}});
        else result.diagnostics.truncated = true;
    };
    try {
        require(snapshot_ != nullptr, "invalid_authority_snapshot", {leaf, ""});
        require(builtin ? leaf.space == DefinitionNamespace::Builtin && leaf.contract != 0 :
            leaf.space == DefinitionNamespace::External && leaf.contract == 0, "origin_promotion", {leaf, ""});
        const auto& frozen = *snapshot_->impl_;
        DefinitionResolver resolver(frozen.sources, limits, shared_retained);
        const auto resolved = resolver.resolve(leaf);
        if (!resolved.definition) {
            auto current = leaf;
            std::set<std::string> seen;
            while (seen.insert(key_string(current)).second && seen.size() <= limits.chain_documents) {
                const auto found = frozen.sources->sources.find(key_string(current));
                if (found == frozen.sources->sources.end() || !found->second.header.contains("extends")) break;
                const auto& dependency = found->second.header["extends"];
                if (dependency.contains("builtin")) {
                    require(frozen.registry->find(dependency["builtin"].get<std::string>(), dependency["contract"].get<std::uint32_t>()) != nullptr,
                        std::any_of(frozen.registry->exports().begin(), frozen.registry->exports().end(), [&](const auto& contract) {
                            return contract.key.id == dependency["builtin"];
                        }) ? "contract_mismatch" : "unexported_builtin", {current, "/extends"});
                    break;
                }
                current = {DefinitionNamespace::External, dependency["external"], 0};
            }
            result.diagnostics = resolved.diagnostics;
            return result;
        }
        result.resolved = true;
        const auto& declaration = resolved.definition->declaration;
        require(builtin || (declaration.at("kind") == "local" && !declaration.contains("containers") &&
            !declaration.at("launch").contains("execution")), "container_execution_unavailable", {leaf, "/launch/execution"});
        std::size_t retained = resolved.definition->metrics.retained_logical_bytes;
        Budget budget{limits, resolved.definition->metrics, shared_retained ? *shared_retained : retained};
        std::vector<DefinitionKey> chain;
        for (const auto& dependency : resolved.definition->dependencies) chain.push_back(dependency.document);
        chain.push_back(leaf);
        std::shared_ptr<const ResolvedDefinition> parent;
        std::shared_ptr<ResolvedAuthority::Impl> authority;
        if (builtin) {
            require(frozen.builtin_policies != nullptr, "unregistered_builtin", {leaf, ""});
            const auto& policies = frozen.builtin_policies->leaves;
            const auto found = std::find_if(policies.begin(), policies.end(), [&](const auto& policy) {
                return policy.key.id == leaf.id && policy.key.contract == leaf.contract;
            });
            require(found != policies.end(), "unregistered_builtin", {leaf, ""});
            for (const auto& key : chain) require(key.space == DefinitionNamespace::Builtin,
                "external_builtin_dependency", {key, "/extends"});
            budget.keep(sizeof(ResolvedAuthority::Impl));
            authority = std::make_shared<ResolvedAuthority::Impl>();
            authority->builtin = true;
            authority->authorization_revision = 3;
            authority->base = resolved.definition;
            authority->contract = &*found;
            for (const auto& owner : frozen.builtin_policies->execution_owners) if (owner.key.id == leaf.id && owner.key.contract == leaf.contract) {
                require(!authority->execution_owner && container_capable(declaration) &&
                    owner.semantics == container_execution_owner(declaration) &&
                    owner.digest == identity("lemonade.backend-container-owner.v1\n", owner.semantics),
                    "sealed_execution_owner_mismatch", {leaf, "/launch/execution"});
                const auto metrics = measure(owner.semantics, budget);
                budget.keep(checked_sum(metrics.bytes, checked_product(metrics.nodes, sizeof(Json))));
                authority->execution_owner = SealedExecutionOwner{leaf, owner.semantics, owner.digest};
            }
            for (const auto& policy : found->slots) {
                slot_key(policy.slot, budget);
                budget.keep(checked_sum(sizeof(ResolvedAuthority::Impl::GrantIdentity), checked_sum(leaf.id.size(), 512)));
                authority->grants.push_back({leaf.id, leaf.contract, resolved.definition->source_digest,
                    resolved.definition->definition_hash, resolved.definition->dependency_digest,
                    policy.slot, policy.hook_abi_revision, policy.parameter_digest, policy.mutation_policy_digest});
            }
        }
        for (std::size_t index = 0; !builtin && index < chain.size(); ++index) {
            const auto& key = chain[index];
            const auto layer = key_string(key) == key_string(leaf) ? resolved : resolver.resolve(key);
            require(layer.definition != nullptr, "invalid_authority_graph", {key, ""});
            budget.keep(sizeof(ResolvedAuthority::Impl));
            const auto& definition = *layer.definition;
            require(!container_capable(definition.declaration), "container_execution_unavailable", {key, "/launch/execution"});
            const auto& record = frozen.sources->sources.at(key_string(key));
            if (key.space == DefinitionNamespace::Builtin) {
                if (index + 1 < chain.size() && chain[index + 1].space == DefinitionNamespace::Builtin) {
                    parent = layer.definition;
                    continue;
                }
                const auto* contract = frozen.registry->find(key.id, key.contract);
                require(contract != nullptr, "unexported_builtin", {key, ""});
                authority = std::make_shared<ResolvedAuthority::Impl>();
                authority->base = layer.definition;
                authority->contract = contract;
                for (const auto& policy : contract->slots) {
                    slot_key(policy.slot, budget);
                    budget.keep(checked_sum(sizeof(ResolvedAuthority::Impl::GrantIdentity), checked_sum(key.id.size(), 512)));
                    authority->grants.push_back({key.id, key.contract, definition.source_digest, definition.definition_hash,
                        definition.dependency_digest, policy.slot, policy.hook_abi_revision, policy.parameter_digest, policy.mutation_policy_digest});
                }
                parent = layer.definition;
                continue;
            }
            if (!authority) authority = std::make_shared<ResolvedAuthority::Impl>();
            budget.work(record.bytes.size(), record.nodes);
            budget.keep(checked_sum(record.bytes.size(), checked_product(record.nodes, sizeof(Json))));
            const auto envelope = Json::parse(record.bytes);
            LayerState inspection;
            if (parent) inspection.root = parent->provenance->impl_->root;
            apply_layer(inspection, envelope, key, budget,
                [&](const NodePtr& root, const std::string& pointer, DefinitionEditKind kind, const Json* value, const SourceLocation& source) {
                    auto path = pointer_tokens(pointer, limits);
                    if (value) inspect_value(*value, path, source, budget);
                    inspect_owner_value(value, path, root, authority->contract, source, budget);
                    if (authority->contract) {
                        inspect_fragment_write(authority->contract->mutable_fragments, root, pointer, kind, value, source, budget);
                        const auto selections = hook_selections(definition.declaration, budget);
                        for (const auto& policy : authority->contract->slots) if (std::any_of(selections.begin(), selections.end(), [&](const auto& item) {
                            return slot_key(item.slot, budget) == slot_key(policy.slot, budget);
                        })) {
                            inspect_fragment_write(policy.mutable_fragments, root, pointer, kind, value, source, budget);
                        }
                    }
                });
            std::vector<LogicalHookSlot> inherited;
            for (const auto& grant : authority->grants) {
                const auto bytes = measure(slot_json(grant.slot), budget).bytes;
                budget.keep(checked_sum(sizeof(ResolvedAuthority::Impl::GrantIdentity) * 2, checked_sum(bytes * 2, 1024)));
                inherited.push_back(grant.slot);
            }
            const auto slots = verify_surviving_grants(definition, parent ? *parent : definition,
                authority->base ? *authority->base : definition, authority->contract, inherited,
                parent ? parent->provenance->impl_->root : NodePtr{}, definition.provenance->impl_->root, budget);
            std::vector<ResolvedAuthority::Impl::GrantIdentity> surviving;
            for (const auto& slot : slots) for (const auto& grant : authority->grants)
                if (slot_key(slot, budget) == slot_key(grant.slot, budget)) surviving.push_back(grant);
            authority->grants = std::move(surviving);
            parent = layer.definition;
        }
        authority->snapshot = snapshot_;
        authority->resolved = resolved.definition;
        authority->registry_digest = frozen.registry->digest();
        budget.keep(sizeof(AuthorizedDefinition) + sizeof(ResolvedAuthority));
        auto authorized = std::shared_ptr<AuthorizedDefinition>(new AuthorizedDefinition());
        authorized->definition_ = resolved.definition;
        authorized->authority_.impl_ = std::move(authority);
        result.definition = std::move(authorized);
    } catch (const AuthorizationFailure& failure) { error(failure.code, failure.source); }
    catch (const LimitExceeded&) { error("limit_exceeded", {leaf, ""}); }
    catch (const std::exception&) { error("invalid_authority_graph", {leaf, ""}); }
    return result;
}

}
