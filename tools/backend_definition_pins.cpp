#include "backend_definition_authorization_internal.h"
#include "backend_definition_exports_internal.h"
#include "lemon/backends/configured/backend_definition_resolver.h"

#include <iostream>
#include <memory>
#include <stdexcept>
#include <string_view>

namespace {
using namespace lemon::backends;

nlohmann::json pins(std::vector<BuiltinExportContract> contracts, DefinitionResolver& resolver,
                    const std::shared_ptr<const DefinitionSourceSnapshot>& sources) {
    auto definitions = nlohmann::json::object();
    for (auto& contract : contracts) {
        const auto result = resolver.resolve(
            {DefinitionNamespace::Builtin, contract.key.id, contract.key.contract});
        if (!result.definition) {
            throw std::runtime_error("Could not resolve " + contract.key.id);
        }
        contract.expected_source_digest = result.definition->policy_source_digest;
        contract.expected_definition_hash = result.definition->policy_definition_hash;
        contract.expected_dependency_digest = result.definition->policy_dependency_digest;
        contract.owner_graph_digest = v2::owner_graph_digest(contract.owners);
        contract.policy_digest = v2::export_policy_digest(contract);
        definitions[contract.key.id] = {
            {"source_digest", contract.expected_source_digest},
            {"definition_hash", contract.expected_definition_hash},
            {"dependency_digest", contract.expected_dependency_digest},
            {"owner_graph_digest", contract.owner_graph_digest},
            {"policy_digest", contract.policy_digest},
            {"full_source_digest", result.definition->source_digest},
            {"full_definition_hash", result.definition->definition_hash},
            {"full_dependency_digest", result.definition->dependency_digest},
        };
    }

    const auto& abis = installed_hook_abis();
    const auto registry = v2::export_registry_digest(contracts, abis);
    const auto audit = v2::audit_export_contracts(contracts, sources, abis, registry, DefinitionLimits{});
    if (audit.truncated || !audit.entries.empty()) {
        for (const auto& diagnostic : audit.entries) {
            std::cerr << diagnostic.definition << ' ' << diagnostic.code << ' ' << diagnostic.pointer << '\n';
        }
        throw std::runtime_error("The updated digests do not satisfy the compiled policy");
    }
    return {{"registry_digest", registry}, {"definitions", definitions}};
}
}

int main(int argc, char** argv) {
    try {
        const bool show_owners = argc > 1 && std::string_view(argv[1]) == "--container-owners";
        if (argc > 1 && std::string_view(argv[1]) == "--export-policy") {
            auto contract = llamacpp_external_contract();
            auto slots = nlohmann::json::array();
            for (auto& slot : contract.slots) {
                slot.mutation_policy_digest = v2::mutation_policy_digest(slot);
                slots.push_back(slot.mutation_policy_digest);
            }
            contract.owner_graph_digest = v2::owner_graph_digest(contract.owners);
            std::cout << nlohmann::json{{"slots", slots}, {"owner_graph", contract.owner_graph_digest},
                {"policy", v2::export_policy_digest(contract)}}.dump(2) << '\n';
            return 0;
        }
        const auto sources = make_v2_source_snapshot(embedded_v2_sources());
        DefinitionResolver resolver(sources.snapshot, DefinitionLimits{});
        if (show_owners) {
            auto owners = nlohmann::json::object();
            for (const auto& contract : fixed_builtin_v2_policies().leaves) {
                const auto resolved = resolver.resolve(
                    {DefinitionNamespace::Builtin, contract.key.id, contract.key.contract});
                if (!resolved.definition || !container_capable(resolved.definition->declaration)) continue;
                const auto semantics = container_execution_owner(resolved.definition->declaration);
                owners[contract.key.id] = {
                    {"digest", v2::identity("lemonade.backend-container-owner.v1\n", semantics)},
                    {"semantics", semantics},
                };
            }
            std::cout << owners.dump(2) << '\n';
            return 0;
        }
        const nlohmann::json result = {
            {"builtin", pins(fixed_builtin_v2_policies().leaves, resolver, sources.snapshot)},
            {"external_export", pins({llamacpp_external_contract()}, resolver, sources.snapshot)},
        };
        std::cout << result.dump(2) << '\n';
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
