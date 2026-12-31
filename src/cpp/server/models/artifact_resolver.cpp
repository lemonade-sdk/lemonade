#include <lemon/models/artifact_ref.h>
#include <lemon/models/artifact_resolver.h>

#include <lemon/backends/backend_ops.h>
#include <lemon/backends/backend_registry.h>
#include <lemon/models/artifact_store.h>
#include <lemon/models/model_info.h>
#include <lemon/models/registry_types.h>
#include <lemon/models/fetchable_repository.h>

#include <optional>

namespace lemon {
namespace models {

namespace {

constexpr const char FILE_SCHEME[] = "file://";

std::optional<LocalPathArtifactSource::Origin> origin_of(const std::string& source) {
    if (source == local_origin::path) {
        return LocalPathArtifactSource::Origin::LocalPath;
    }
    if (source == local_origin::upload) {
        return LocalPathArtifactSource::Origin::LocalUpload;
    }
    if (source == local_origin::extra_models_dir) {
        return LocalPathArtifactSource::Origin::ExtraModelsDir;
    }
    return std::nullopt;
}

ArtifactRef ref_for(const ModelInfo& info, const std::string& checkpoint_type, bool required) {
    ArtifactRef ref;
    ref.checkpoint_type = checkpoint_type;
    ref.required = required;
    return ref;
}

const RegistryDescriptor* host_of_scheme_prefix(const std::string& checkpoint, RegistryId& id) {
    for (const auto& descriptor : all_registry_descriptors()) {
        const std::string prefix = descriptor.scheme_prefix + "://";
        if (checkpoint.rfind(prefix, 0) == 0) {
            id = descriptor.id;
            return &descriptor;
        }
    }
    return nullptr;
}

}  // namespace

ArtifactSourceResolver::ArtifactSourceResolver(Hooks hooks) : hooks_(std::move(hooks)) {}

RegistryId ArtifactSourceResolver::default_host() const {
    if (hooks_.default_registry_id != nullptr) {
        const std::string configured = hooks_.default_registry_id();
        if (!configured.empty()) {
            return parse_remote_registry_source(configured);
        }
    }
    return huggingface_descriptor().id;
}

FileValidator ArtifactSourceResolver::validator_for(const std::string& recipe) const {
    return [recipe](const std::string& path) {
        return backends::ops_for(recipe)->validate_checkpoint_file(path);
    };
}

std::unique_ptr<ArtifactSource> ArtifactSourceResolver::open_repository(
    const RegistryId& host, const ArtifactRef& ref, const SourcePlacement& placement) const {
    ArtifactRef bound = ref;
    bound.registry = host;
    return repository_for(bound, placement);
}

std::vector<ArtifactRef> ArtifactSourceResolver::refs_for(const ModelInfo& info) const {
    const auto source = parse_remote_registry_source(registry_source_of(info));
    const auto ops = backends::ops_for(info.recipe);

    std::vector<ArtifactRef> refs;

    // Registration strips a scheme; a row that kept one would download from a
    // repository named after the scheme, so it is refused in words instead.
    for (const auto& [type, checkpoint] : info.checkpoints) {
        RegistryId scheme_host;
        if (host_of_scheme_prefix(checkpoint, scheme_host) != nullptr) {
            throw RegistrationError("the '" + type + "' checkpoint '" + checkpoint +
                                    "' keeps its registry scheme; register it as "
                                    "'org/repo:file' with that registry as its source");
        }
    }

    ArtifactRef main_ref;
    main_ref.registry = source;
    main_ref.checkpoint_type = "main";
    main_ref.repo_id = repo_id_from_checkpoint(info.checkpoint("main"));
    main_ref.variant = variant_from_checkpoint(info.checkpoint("main"));
    main_ref.revision = ops->checkpoint_revision(info, "main");
    if (main_ref.repo_id.empty()) {
        throw RegistrationError("model checkpoint does not contain a repository id");
    }
    refs.push_back(std::move(main_ref));

    // Auxiliary checkpoints inherit the model's host: a registration has one provenance and
    // one update domain. A malformed one is refused here, loudly — the update check skips it
    // silently, which is the difference a user sees as a missing file.
    for (const auto& [type, checkpoint] : info.checkpoints) {
        if (type == "main" || ops->acquires_lazily(type)) continue;
        ArtifactRef ref;
        ref.registry = source;
        ref.checkpoint_type = type;
        ref.repo_id = repo_id_from_checkpoint(checkpoint);
        ref.variant = variant_from_checkpoint(checkpoint);
        ref.revision = ops->checkpoint_revision(info, type);
        if (ref.repo_id.empty() || ref.variant.empty()) {
            throw RegistrationError("Additional checkpoints must contain an exact repository variant");
        }
        refs.push_back(std::move(ref));
    }
    return refs;
}

std::unique_ptr<FetchableRepository> ArtifactSourceResolver::repository_for(
    const ArtifactRef& ref, const SourcePlacement& placement) const {
    const RegistryId host = ref.registry.value_or(default_host());
    std::unique_ptr<FetchableRepository> repository =
        hooks_.repository_for != nullptr ? hooks_.repository_for(host, ref, placement)
                                         : create_repository(host, ref, placement);
    if (repository == nullptr) {
        throw RegistrationError("no repository for host '" + host.str() + "' repository '" +
                                ref.repo_id + "'");
    }
    return repository;
}

SourcePlacement ArtifactSourceResolver::placement_for(const ModelInfo& info,
                                                      const std::string& checkpoint_type) const {
    SourcePlacement placement;
    placement.layout = &layout_for(info, checkpoint_type);
    placement.recipe = info.recipe;
    placement.resolved = info.resolved_path(checkpoint_type);
    if (placement.layout != &hf_hub_layout()) {
        placement.sibling = info.resolved_path("main");
    }
    return placement;
}

const ArtifactLayout& ArtifactSourceResolver::layout_for(const ModelInfo& info,
                                                         const std::string& checkpoint_type) const {
    const ArtifactLayout* layout = backends::ops_for(info.recipe)->checkpoint_layout(
        CheckpointRef{info.model_name, checkpoint_type});
    return layout != nullptr ? *layout : hf_hub_layout();
}

std::unique_ptr<ArtifactSource> ArtifactSourceResolver::source_for(
    const ModelInfo& info, const std::string& checkpoint_type) const {
    const std::string checkpoint = info.checkpoint(checkpoint_type);
    const bool required =
        !backends::ops_for(info.recipe)->acquires_lazily(checkpoint_type);

    const backends::DownloadPolicy policy =
        hooks_.download_policy != nullptr ? hooks_.download_policy(info)
                                          : backends::DownloadPolicy::Repository;

    if (policy == backends::DownloadPolicy::None) {
        return std::make_unique<NoArtifactsSource>(ArtifactRef{});
    }

    if (policy == backends::DownloadPolicy::SelfManaged) {
        ArtifactRef ref = ref_for(info, checkpoint_type, required);
        ref.repo_id = checkpoint;
        // The delegate answers for the model and composition already asked it; a probe
        // here would run the delegate's tool once per checkpoint per listing.
        const bool recorded = info.downloaded;
        const std::string recorded_path = info.resolved_path(checkpoint_type);
        const std::string delegate = info.recipe;
        SelfManagedArtifactSource::PresenceProbe probe =
            [recorded, recorded_path, delegate](const ArtifactRef&) {
                return Presence{recorded, recorded_path,
                                recorded ? std::string()
                                         : delegate + " reports the model as not installed"};
            };
        return std::make_unique<SelfManagedArtifactSource>(std::move(ref), info.recipe,
                                                          std::move(probe));
    }

    if (const auto origin = origin_of(info.source)) {
        const std::string path =
            info.resolved_path(checkpoint_type).empty() ? checkpoint
                                                        : info.resolved_path(checkpoint_type);
        ArtifactRef ref = ref_for(info, checkpoint_type, required);
        ref.repo_id = path;
        return std::make_unique<LocalPathArtifactSource>(std::move(ref), path, *origin,
                                                         validator_for(info.recipe));
    }

    RegistryId scheme_host;
    if (host_of_scheme_prefix(checkpoint, scheme_host) != nullptr) {
        ArtifactRef ref = ref_for(info, checkpoint_type, required);
        ref.registry = scheme_host;
        ref.repo_id = checkpoint.substr(checkpoint.find("://") + 3);
        ref.variant = variant_from_checkpoint(ref.repo_id);
        ref.repo_id = repo_id_from_checkpoint(ref.repo_id);
        // No layout opinion here, unlike the registry-id path below, but the recipe
        // still decides which files of the repository the model wants.
        SourcePlacement placement;
        placement.recipe = info.recipe;
        placement.resolved = info.resolved_path(checkpoint_type);
        return open_repository(scheme_host, ref, placement);
    }

    if (checkpoint.rfind(FILE_SCHEME, 0) == 0) {
        const std::string path = checkpoint.substr(sizeof(FILE_SCHEME) - 1);
        ArtifactRef ref = ref_for(info, checkpoint_type, required);
        ref.repo_id = path;
        return std::make_unique<LocalPathArtifactSource>(
            std::move(ref), path, LocalPathArtifactSource::Origin::LocalPath,
            validator_for(info.recipe));
    }

// Before the repo-id heuristic: it cannot tell a path from an org/repo.
    if (names_local_path(checkpoint) && exists_on_disk(checkpoint)) {
        ArtifactRef ref = ref_for(info, checkpoint_type, required);
        ref.repo_id = checkpoint;
        return std::make_unique<LocalPathArtifactSource>(
            std::move(ref), checkpoint, LocalPathArtifactSource::Origin::LocalPath,
            validator_for(info.recipe));
    }

    if (checkpoint_looks_like_repo_id(checkpoint)) {
        ArtifactRef ref = ref_for(info, checkpoint_type, required);
        ref.repo_id = repo_id_from_checkpoint(checkpoint);
        ref.variant = variant_from_checkpoint(checkpoint);

// registry_id_from() reads an absent spelling as the default host, so ask first.
        std::optional<RegistryId> host;
        if (is_remote_registry_source(info.registry_source)) {
            host = registry_id_from(info.registry_source);
        } else if (is_remote_registry_source(info.source)) {
            host = registry_id_from(info.source);
        } else if (hooks_.default_registry_id != nullptr &&
                   !hooks_.default_registry_id().empty()) {
            host = registry_id_from(hooks_.default_registry_id());
        }
        if (host == std::nullopt) {
            throw RegistrationError("Model '" + info.model_name + "' checkpoint '" +
                                    checkpoint_type +
                                    "' names no host and no default registry is configured");
        }
        ref.registry = host;

        return open_repository(*host, ref, placement_for(info, checkpoint_type));
    }

    throw RegistrationError("Model '" + info.model_name + "' checkpoint '" + checkpoint_type +
                            "' binds to no artifact source: '" + checkpoint +
                            "' is neither a repository, a host scheme nor a file on disk");
}

}  // namespace models
}  // namespace lemon
