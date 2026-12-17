#include "lemon/backends/backend_option_contract.h"
#include "lemon/backends/configured/configured_backend_entry.h"
#include "lemon/backends/configured/configured_server.h"
#include "lemon/backends/configured/install_context.h"

namespace lemon::backends {
namespace {
BackendDescriptor descriptor_from(const BackendDefinition& definition) {
    const auto& metadata = definition.records.at("metadata");
    BackendDescriptor descriptor;
    descriptor.recipe = definition.recipe;
    descriptor.display_name = metadata.at("display_name");
    const auto& binary = metadata.at("binary");
    descriptor.binary = binary.is_string() ? binary.get<std::string>() : binary.at(native_platform().os).get<std::string>();
    descriptor.config_section = metadata.value("config_section", "");
    const auto device = metadata.value("default_device", "gpu");
    descriptor.default_device = device == "cpu" ? DEVICE_CPU : device == "npu" ? DEVICE_NPU : device == "none" ? DEVICE_NONE : DEVICE_GPU;
    const auto policy = metadata.value("slot_policy", "standard");
    descriptor.slot_policy = policy == "exclusive_npu" ? SlotPolicy::ExclusiveNpu : policy == "coexist_by_type" ? SlotPolicy::CoexistByType : policy == "unmetered" ? SlotPolicy::Unmetered : SlotPolicy::Standard;
    descriptor.selectable_backend = metadata.value("selectable_backend", false);
    descriptor.uses_ctx_size = metadata.value("uses_ctx_size", false);
    descriptor.dynamic_models = metadata.value("dynamic_models", false);
    for (const auto& option : metadata.at("options")) descriptor.options.push_back({option["name"], option.value("cli_flag", ""), option["default_value"], option.value("type_name", ""), option.value("help", ""), option.value("group", ""), option.value("user_configurable", true)});
    const auto host_arch = native_platform().machine_arch;
    for (const auto& row : metadata.value("support", json::array())) {
        if (row.contains("machine_arch")) {
            const auto arches = row["machine_arch"].get<std::vector<std::string>>();
            if (std::find(arches.begin(), arches.end(), host_arch) == arches.end()) continue;
        }
        BackendSupport support;
        support.backend = row["backend"];
        const auto tier = row["tier"].get<std::string>();
        const auto format = row["format"].get<std::string>();
        support.tier = tier == "core" ? BackendTier::Core : tier == "experimental" ? BackendTier::Experimental : BackendTier::Guest;
        support.format = format == "native" ? BackendFormat::Native : format == "python" ? BackendFormat::Python : BackendFormat::Container;
        support.supported_os = row["supported_os"].get<std::set<std::string>>();
        support.devices = row["devices"].get<DeviceConstraints>();
        support.device_summary = row["device_summary"];
        const auto gates = row.value("arch_gates", json::object());
        for (const auto& [arch, gate] : gates.items()) support.arch_gates.emplace(arch, ArchInstallGate{gate["os"].get<std::set<std::string>>(), gate["channels"].get<std::set<std::string>>()});
        support.excluded_families = row.value("excluded_families", json::object()).get<DeviceConstraints>();
        descriptor.support.push_back(std::move(support));
    }
    descriptor.supported_modes = metadata.value("supported_modes", std::vector<std::string>{"chat"});
    const auto requirements = metadata.value("mode_capability_requirements", json::object());
    for (const auto& [mode, capabilities] : requirements.items()) {
        descriptor.mode_capability_requirements.emplace_back(mode, capabilities.get<std::vector<std::string>>());
    }
    descriptor.required_checkpoints = metadata.value("required_checkpoints", std::vector<std::string>{"main"});
    descriptor.optional_checkpoints = metadata.value("optional_checkpoints", std::vector<std::string>{});
    descriptor.default_capabilities = metadata.value("default_capabilities", std::vector<std::string>{});
    descriptor.web_display_name = metadata.value("web_display_name", "");
    descriptor.rocm_channels = metadata.value("rocm_channels", std::vector<std::string>{});
    descriptor.exposes_prometheus_metrics = metadata.value("exposes_prometheus_metrics", false);
    descriptor.rocm_requires_cwsr_fix = metadata.value("rocm_requires_cwsr_fix", false);
    descriptor.version_policy = metadata.value("version_policy", "exact") == "exact" ? VersionPolicy::Exact : VersionPolicy::AtLeast;
    descriptor.self_manages_downloads = metadata.value("self_manages_downloads", false);
    descriptor.takes_args = metadata.value("takes_args", false);
    descriptor.arg_variants = metadata.value("arg_variants", std::vector<std::string>{});
    descriptor.bin_variants = metadata.value("bin_variants", std::vector<std::string>{});
    descriptor.config_extra = metadata.value("config_extra", json::object());
    descriptor.streams_model_from_storage = metadata.value("streams_model_from_storage", false);
    descriptor.common_gpu_visibility = metadata.value("common_gpu_visibility", false);
    descriptor.rocm_bundles_runtime = metadata.value("rocm_bundles_runtime", false);
    if (definition.origin == DefinitionOrigin::External) for (const auto& option : metadata.at("options")) {
        const std::string name = option["name"];
        const std::string key = backend_option_config_key(name);
        descriptor.config_extra[key] = option["default_value"];
    }
    return descriptor;
}
BackendSpec configured_spec(const std::shared_ptr<const BackendDefinition>& definition, const std::string& binary,
                            const std::shared_ptr<const ConfiguredBackendOps>& ops) {
    const auto& install = definition->records["install"];
    BackendSpec spec(install.value("install_recipe", definition->recipe), binary,
                     install.value("supports_split_archive", false), definition->recipe,
                     install.value("pin_recipe", definition->recipe), definition,
                     install.value("strategy", std::string()) == "none"
                         ? std::function<InstallParams(const InstallContext&)>{}
                         : std::function<InstallParams(const InstallContext&)>(
                               [ops](const InstallContext& context) { return ops->install_params(context); }));
    spec.build_matches = ops->build_matches();
    spec.resolve_asset_fn = ops->resolve_asset_fn();
    spec.additional_assets_fn = ops->additional_assets_fn();
    spec.asset_hash_fn = ops->asset_hash_fn();
    return spec;
}
}

struct ConfiguredBackendEntry::FactoryState {
    std::weak_ptr<const ConfiguredBackendEntry> owner;
};
std::shared_ptr<const ConfiguredBackendEntry> ConfiguredBackendEntry::make(std::shared_ptr<const BackendDefinition> definition, TrustedCompatibility compatibility, BuiltinLaunchCompatibility launch_compatibility) {
    auto entry = std::make_shared<ConfiguredBackendEntry>(std::move(definition), compatibility, launch_compatibility);
    entry->factory_state_->owner = entry;
    return entry;
}

ConfiguredBackendEntry::ConfiguredBackendEntry(std::shared_ptr<const BackendDefinition> input, TrustedCompatibility trusted, BuiltinLaunchCompatibility launch)
    : factory_state_(std::make_shared<FactoryState>()), definition(std::move(input)), descriptor(descriptor_from(*definition)),
      bindings(configured_operation_bindings(*definition, trusted)),
      ops(std::make_shared<ConfiguredBackendOps>(definition)),
      spec(configured_spec(definition, descriptor.binary, ops)),
      compatibility(trusted), launch_compatibility(launch),
      factory([state = factory_state_](const BackendContext& context) -> std::unique_ptr<WrappedServer> {
          auto owner = state->owner.lock();
          if (!owner) throw std::logic_error("Configured factory entry has expired");
          return std::make_unique<ConfiguredServer>(std::move(owner), context);
      }) {
    if ((trusted != TrustedCompatibility::None || launch.device_on_backend_selection || launch.posix_executable_loader_path || launch.load_log) && definition->origin != DefinitionOrigin::Builtin) throw std::invalid_argument("External definitions cannot attach compiled compatibility");
}

}
