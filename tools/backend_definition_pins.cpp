#include "backend_definition_exports_internal.h"
#include "lemon/backends/configured/backend_definition_resolver.h"

#include <iostream>
#include <memory>
#include <stdexcept>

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
        contract.expected_source_digest = result.definition->source_digest;
        contract.expected_definition_hash = result.definition->definition_hash;
        contract.expected_dependency_digest = result.definition->dependency_digest;
        contract.policy_digest = v2::export_policy_digest(contract);
        definitions[contract.key.id] = {
            {"source_digest", contract.expected_source_digest},
            {"definition_hash", contract.expected_definition_hash},
            {"dependency_digest", contract.expected_dependency_digest},
            {"policy_digest", contract.policy_digest},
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

int main() {
    try {
        const auto sources = make_v2_source_snapshot(embedded_v2_sources());
        DefinitionResolver resolver(sources.snapshot, DefinitionLimits{});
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
