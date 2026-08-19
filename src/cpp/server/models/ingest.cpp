#include <lemon/models/artifact_ref.h>
#include <lemon/models/ingest.h>
#include <lemon/models/ingest_collections.h>

#include <lemon/backends/backend_registry.h>
#include <lemon/routing_policy.h>
#include <lemon/routing_policy_parser.h>
#include <lemon/canonical_id.h>
#include <lemon/cost_metadata.h>
#include <lemon/models/model_errors.h>
#include <lemon/models/model_info.h>
#include <lemon/models/registry_types.h>
#include <lemon/model_types.h>
#include <lemon/models/artifact_resolver.h>
#include <lemon/models/artifact_store.h>
#include <lemon/models/artifact_transfer.h>
#include <lemon/models/artifact_layout.h>
#include <lemon/models/change_notifier.h>
#include <lemon/models/download_markers.h>
#include <lemon/models/fetchable_repository.h>
#include <lemon/models/json_catalog.h>
#include <lemon/models/registry_descriptors.h>
#include <lemon/models/routing_parse_options.h>
#include <lemon/models/registry_documents.h>
#include <lemon/models/store.h>
#include <lemon/registry_files.h>
#include <lemon/runtime_config.h>
#include <lemon/system_info.h>
#include <lemon/utils/aixlog.hpp>
#include <lemon/utils/backend_args.h>
#include <lemon/utils/http_client.h>
#include <lemon/utils/json_file.h>
#include <lemon/utils/json_utils.h>
#include <lemon/utils/path_utils.h>
#include <lemon/utils/safe_fs.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <set>
#include <stdexcept>
#include <thread>
#include <utility>
#include <vector>

namespace fs = std::filesystem;
using namespace lemon::utils;

namespace lemon {
namespace models {

namespace {

// The cached attestation is only an optimization for an already hashed file.
// A missing/changed metadata entry always falls back to a full digest check.
bool verified_file_metadata(const fs::path& path, std::uintmax_t& size,
                            std::string& mtime_ticks) {
    std::error_code ec;
    if (!fs::is_regular_file(path, ec) || ec) return false;
    size = fs::file_size(path, ec);
    if (ec) return false;
    const auto mtime = fs::last_write_time(path, ec);
    if (ec) return false;
    // Preserve subsecond precision without overflowing an epoch-relative int64.
    mtime_ticks = file_time_cache_stamp(mtime);
    return true;
}

// Null when the file cannot be attested.
json verified_file_entry(const fs::path& path, const std::string& algorithm,
                         const std::string& hash) {
    std::uintmax_t size = 0;
    std::string mtime_ticks;
    if (safe_exists(path_from_utf8(path_to_utf8(path) + ".partial")) ||
        !verified_file_metadata(path, size, mtime_ticks)) {
        return nullptr;
    }
    return {
        {"path", path_to_utf8(path.lexically_normal())},
        {"algorithm", algorithm},
        {"hash", hash},
        {"size", size},
        {"mtime_ticks", mtime_ticks},
    };
}

constexpr char kRegistryProvenance[] = ".lemonade_registry.json";
// A self-managed bundle has no registry provenance to keep its attestations in.
constexpr char kBundleVerification[] = ".lemonade_verified.json";

json verified_registry_files(const fs::path& cache, const char* file_name) {
    const fs::path provenance = cache / file_name;
    if (!safe_exists(provenance)) return json::object();
    try {
        const json state = JsonUtils::load_from_file(path_to_utf8(provenance));
        if (state.contains("verified_files") && state["verified_files"].is_object()) {
            return state["verified_files"];
        }
    } catch (const std::exception&) {
        // Fail closed: a missing/corrupt cache merely costs one hash scan.
    }
    return json::object();
}

bool registry_verification_matches(const fs::path& path, const std::string& name,
                                   const std::string& algorithm, const std::string& hash,
                                   const json& verified_files) {
    const auto it = verified_files.find(name);
    if (it == verified_files.end() || !it->is_object()) return false;
    const json& prior = *it;
    auto equals_string = [&](const char* key, const std::string& expected) {
        const auto field = prior.find(key);
        return field != prior.end() && field->is_string() &&
               field->get<std::string>() == expected;
    };
    if (!equals_string("algorithm", algorithm) || !equals_string("hash", hash) ||
        !equals_string("path", path_to_utf8(path.lexically_normal()))) return false;
    if (!prior.contains("size") || !prior["size"].is_number_unsigned() ||
        !prior.contains("mtime_ticks") || !prior["mtime_ticks"].is_string()) return false;
    if (safe_exists(path_from_utf8(path_to_utf8(path) + ".partial"))) return false;
    std::uintmax_t size = 0;
    std::string mtime_ticks;
    return verified_file_metadata(path, size, mtime_ticks) &&
           size == prior["size"].get<std::uintmax_t>() &&
           mtime_ticks == prior["mtime_ticks"].get<std::string>();
}

bool is_http_download(const std::string& url) {
    return url.rfind("https://", 0) == 0 || url.rfind("http://", 0) == 0;
}

// A pull plans every file of its bundle, so the new attestations replace the old ones.
void record_bundle_verification(const fs::path& cache, const json& updates) {
    json files = json::object();
    for (const auto& [name, entry] : updates.items()) {
        if (!entry.is_null()) files[name] = entry;
    }
    try {
        save_json_atomic(path_to_utf8(cache / kBundleVerification),
                         {{"verified_files", std::move(files)}});
    } catch (const std::exception& error) {
        LOG(DEBUG, "ModelManager") << "The next pull verifies this bundle again: " << error.what()
                                   << std::endl;
    }
}

}  // namespace

ModelIngest::ModelIngest(Deps deps) : deps_(std::move(deps)) {
    collections_ = std::make_unique<IngestCollections>(deps_, *this);
}

// Defined here so the unique_ptr sees a complete IngestCollections.
ModelIngest::~ModelIngest() = default;

const ModelArtifactStore& ModelIngest::artifacts() const { return *deps_.artifacts; }

std::optional<std::string> ModelIngest::validate_collection(const std::string& model_name,
                                                            const json& model_data) {
    return collections_->validate(model_name, model_data);
}

void ModelIngest::populate_from_cached_manifest(ModelInfo& info) {
    collections_->populate_from_cached_manifest(info);
}

ModelInfo ModelIngest::require_info(const std::string& name) const {
    return *deps_.store->info(name);
}

bool ModelIngest::registered_anywhere(const std::string& name) const {
    const RegistryDocuments::Pin registries = deps_.registries->pin();
    if (find_registry_row(registries, name)) {
        return true;
    }
    return static_cast<bool>(find_registry_row(registries, deps_.store->resolve_name(name)));
}

void ModelIngest::persist_size(const std::string& canonical_model_name) const {
    const std::shared_ptr<const ModelInfo> model = deps_.store->find(canonical_model_name);
    if (model == nullptr) {
        return;
    }
    const double size = model->size;
    const bool wrote = deps_.registries->update_user([&](json& user_models) {
        auto entry = user_models.find(strip_user_model_prefix(canonical_model_name));
        if (entry == user_models.end()) {
            return false;
        }
        (*entry)["size"] = size;
        return true;
    });
    if (wrote) {
        deps_.store->invalidate();
    }
}

std::string bare_component_name(const std::string& name) {
    return is_user_model_name(name) ? strip_user_model_prefix(name) : name;
}

// Fails an inline import closed rather than persisting a half-defined component.
bool collection_component_def_is_valid(const json& def) {
    if (!def.is_object() || !def.contains("recipe") || !def["recipe"].is_string()) {
        return false;
    }
    if (def["recipe"].get<std::string>().empty()) {
        return false;
    }
    if (def.contains("checkpoint") && def["checkpoint"].is_string() &&
        !def["checkpoint"].get<std::string>().empty()) {
        return true;
    }
    if (def.contains("checkpoints") && def["checkpoints"].is_object()) {
        for (const auto& [_, value] : def["checkpoints"].items()) {
            if (value.is_string() && !value.get<std::string>().empty()) {
                return true;
            }
        }
    }
    return false;
}

namespace {

static bool all_checkpoints_local(const ArtifactSourceResolver& resolver, const ModelInfo& info) {
    if (info.checkpoints.empty()) return false;
    for (const auto& [type, checkpoint] : info.checkpoints) {
        (void)checkpoint;
        if (resolver.source_for(info, type)->kind() != ArtifactKind::Local) return false;
    }
    return true;
}

// What a listing says about each selected file, in the form the snapshot
// comparison reads: a listing comes through the repository, so the comparison
// asks nothing a pull did not already ask.
static std::map<std::string, registry_files::HfFileMetadata> listed_file_metadata(
    const std::string& repo_id, const std::vector<RegistryFile>& files,
    const std::vector<std::string>& selected) {
    const std::set<std::string> wanted(selected.begin(), selected.end());
    std::map<std::string, registry_files::HfFileMetadata> metadata;
    for (const auto& file : files) {
        if (file.directory || wanted.count(file.path) == 0) continue;
        registry_files::HfFileMetadata entry;
        entry.size = static_cast<std::size_t>(file.size);
        entry.hash_algorithm = file.hash_algorithm;
        entry.hash_value = file.hash;
        if (!file.hash.empty()) {
            entry.content_id = (file.hash_algorithm == "sha256" ? "lfs:" : "git:") + file.hash;
        }
        metadata[registry_files::hf_file_metadata_key(repo_id, file.path)] = std::move(entry);
    }
    return metadata;
}

static std::string join_conflict_parts(const std::vector<std::string>& parts) {
    std::string result;
    for (size_t i = 0; i < parts.size(); ++i) {
        if (i > 0) result += "; ";
        result += parts[i];
    }
    return result;
}

static std::string requested_registry_source(const json& requested) {
    const std::string public_source = requested.value("source", std::string());
    const std::string explicit_source = requested.value("registry_source", std::string());

    std::string normalized_explicit;
    if (!explicit_source.empty()) {
        normalized_explicit = remote_registry_source_name(
            parse_remote_registry_source(explicit_source));
    }

    if (is_remote_registry_source(public_source)) {
        const std::string normalized_public = remote_registry_source_name(
            parse_remote_registry_source(public_source));
        if (!normalized_explicit.empty() && normalized_explicit != normalized_public) {
            throw std::invalid_argument(
                "Model source and registry_source identify different registries");
        }
        return normalized_public;
    }

    return normalized_explicit;
}

static std::string describe_registration_conflict(const ModelInfo& existing,
                                                  const json& requested) {
    std::vector<std::string> diffs;

    auto add_diff = [&diffs](const std::string& field,
                             const std::string& current_value,
                             const std::string& requested_value) {
        if (!requested_value.empty() && requested_value != current_value) {
            diffs.push_back(field + " (existing='" + current_value +
                            "', requested='" + requested_value + "')");
        }
    };

    std::string requested_main;
    if (requested.contains("checkpoints") && requested["checkpoints"].is_object()) {
        requested_main = requested["checkpoints"].value("main", std::string());
        for (const auto& [role, value] : requested["checkpoints"].items()) {
            if (!value.is_string()) continue;
            add_diff("checkpoint[" + role + "]",
                     existing.checkpoint(role),
                     value.get<std::string>());
        }
    } else {
        requested_main = requested.value("checkpoint", std::string());
        add_diff("checkpoint", existing.checkpoint(), requested_main);
    }

    const std::string requested_recipe = requested.value("recipe", std::string());
    add_diff("recipe", existing.recipe, requested_recipe);

    const std::string requested_source = requested_registry_source(requested);
    add_diff("source", registry_source_of(existing), requested_source);

    const std::string requested_mmproj = requested.value("mmproj", std::string());
    if (!requested_mmproj.empty()) {
        const std::string main_for_mmproj = requested_main.empty()
            ? existing.checkpoint()
            : requested_main;
        add_diff("mmproj",
                 existing.checkpoint("mmproj"),
                 models::legacy_mmproj_to_checkpoint(main_for_mmproj, requested_mmproj));
    }

    return join_conflict_parts(diffs);
}

// Load-bearing differences between a local entry and the copy the manifest
// carries, empty when they agree.
}  // namespace

RegistryId ModelIngest::download_source_for(const ModelInfo& info) const {
    if (!info.registry_source.empty()) {
        return parse_remote_registry_source(info.registry_source);
    }
    if (deps_.default_registry_source) {
        if (const auto configured = deps_.default_registry_source()) {
            return *configured;
        }
    }
    return models::huggingface_descriptor().id;
}

void ModelIngest::fetch_registry_artifacts(const ModelInfo& info,
                                           DownloadProgressCallback progress,
                                           const utils::CancelToken& cancel,
                                           RegistryPlanProvider* provider) {
    if (provider) {
        ModelInfo current = info;
        artifacts().resolve_all(current);
        download_from_registry(current, progress, cancel, provider);
    } else {
        download_from_registry(info, progress, cancel, nullptr);
    }
}

std::unique_ptr<FetchableRepository> ModelIngest::repository_for(const ArtifactRef& ref) const {
    return deps_.resolver->repository_for(ref, {});
}

// Always queries the registry for the current file tree: offline and
// do_not_upgrade policy are the caller's, settled before this runs.
void ModelIngest::download_from_registry(const ModelInfo& info,
                                         DownloadProgressCallback progress_callback,
                                         const utils::CancelToken& cancel,
                                         RegistryPlanProvider* provider) const {
    const std::string main_repo_id = repo_id_from_checkpoint(info.checkpoint("main"));
    const std::string main_variant = variant_from_checkpoint(info.checkpoint("main"));

    const std::string source_name = registry_source_of(info);
    const auto source = parse_remote_registry_source(source_name);
    const std::string source_display = remote_registry_display_name(source);

    // Selection is the resolver's, and it is asked before anything touches the filesystem:
    // a model whose checkpoint names no repository fails here, not after a directory.
    const std::vector<ArtifactRef> refs = deps_.resolver->refs_for(info);

    const fs::path cache_root = path_from_utf8(artifacts().root());
    ensure_create_directories(cache_root);

    // One placement for the whole pull: every checkpoint here belongs to the same model,
    // so the same recipe decides the file selection of every repository it reads.
    SourcePlacement placement;
    placement.recipe = info.recipe;

    std::map<std::string, std::unique_ptr<FetchableRepository>> repositories;
    std::map<std::string, RepoListing> listings;
    for (const auto& ref : refs) {
        if (listings.count(ref.repo_id)) continue;
        std::unique_ptr<FetchableRepository> repository =
            deps_.resolver->repository_for(ref, placement);
        listings.emplace(ref.repo_id, provider && ref.checkpoint_type == "main"
            ? backends::ops_for(info.recipe)->latest_listing(*repository, ref.repo_id)
            : repository->list(ref.repo_id, ref.revision));
        repositories.emplace(ref.repo_id, std::move(repository));
    }

    if (const auto expect = info.extras.find(kFetchRevision);
        expect != info.extras.end() && expect->second.is_object()) {
        const std::string repo = expect->second.value("repo", "");
        const std::string expected = expect->second.value("revision", "");
        const auto listing = listings.find(repo);
        if (!expected.empty() && listing != listings.end()) {
            const std::string listed = listing->second.revision.id.empty()
                ? listing->second.download_revision
                : listing->second.revision.id;
            if (listed != expected) {
                throw std::runtime_error("The repository " + repo + " changed while " +
                                         info.model_name + " was pulled. Pull it again.");
            }
        }
    }
    std::set<std::pair<std::string, std::string>> skipped;  // (repository, name)
    if (const auto skip = info.extras.find(kFetchSkipTypes);
        skip != info.extras.end() && skip->second.is_array()) {
        for (const auto& type : skip->second) {
            if (!type.is_string()) continue;
            const std::string checkpoint = info.checkpoint(type.get<std::string>());
            if (checkpoint.empty()) continue;
            skipped.emplace(repo_id_from_checkpoint(checkpoint),
                            variant_from_checkpoint(checkpoint));
        }
    }

    // The existence rule stays the pull's own: its words tell the user which
    // host refused, where the plan builder's generic words do not.
    for (const auto& ref : refs) {
        if (ref.checkpoint_type == "main") continue;
        const auto& listing = listings.at(ref.repo_id);
        const bool exists = std::any_of(listing.files.begin(), listing.files.end(),
            [&](const RegistryFile& file) { return !file.directory && file.path == ref.variant; });
        if (!exists) {
            throw MissingCheckpointError("Additional checkpoint file not found on " +
                                             source_display + ": " + ref.repo_id + ":" +
                                             ref.variant,
                                         ref.checkpoint_type);
        }
    }

    auto headers = repositories.at(main_repo_id)->auth_headers();
    // Credentials and implicit refreshes must stay off a potentially shared mount.
    const bool managed_only = provider && (provider->managed_only() || !headers.empty());
    struct PlannedFile {
        std::string repo_id;
        DownloadFile file;
    };
    std::vector<PlannedFile> selected;
    std::set<std::pair<std::string, std::string>> seen;  // (repository, name)
    std::set<std::string> repo_ids;
    for (const auto& ref : refs) {
        if (provider && ref.checkpoint_type == "main") {
            repo_ids.insert(ref.repo_id);
            continue;
        }
        if (skipped.count({ref.repo_id, ref.variant}) != 0) {
            if (ref.repo_id == main_repo_id) repo_ids.insert(ref.repo_id);
            continue;
        }
        const FetchableRepository& repository = *repositories.at(ref.repo_id);
        const RepoListing& listing = listings.at(ref.repo_id);
        Placement where;
        where.cache_dir = path_to_utf8(
            artifacts().repo_cache_dir(info, ref.repo_id, repository.cache_dir_name(ref.repo_id)));
        where.revision =
            listing.revision.id.empty() ? listing.download_revision : listing.revision.id;
        const DownloadPlan part =
            registry_download_plan(repository, ref, hf_hub_layout(), where, listing);
        for (const DownloadFile& file : part.files) {
            if (skipped.count({ref.repo_id, file.name}) != 0) continue;
            if (seen.insert({ref.repo_id, file.name}).second) {
                selected.push_back(PlannedFile{ref.repo_id, file});
                repo_ids.insert(ref.repo_id);
            }
        }
    }

    if (repo_ids.empty()) {
        throw std::runtime_error("No files selected for download from " + source_display +
                                 " repository " + main_repo_id);
    }

    std::map<std::string, fs::path> repo_cache_paths;
    std::map<std::string, std::string> repo_previous_refs;
    std::map<std::string, std::string> repo_snapshot_paths;
    std::map<std::string, std::string> repo_snapshot_ids;
    std::map<std::string, std::string> repo_download_paths;

    for (const auto& repo_id : repo_ids) {
        FetchableRepository& repository = *repositories.at(repo_id);
        const RepoListing& listing = listings.at(repo_id);
        const std::string dir_name = repository.cache_dir_name(repo_id);
        const fs::path repo_cache = managed_only ? cache_root / dir_name
                                                 : artifacts().repo_cache_dir(info, repo_id, dir_name);
        if (repo_cache != cache_root / dir_name) {
            // Falling back to the managed cache would silently move the model off
            // the disk its owner chose for it, so an unwritable copy fails instead.
            const auto refuse = [&](const std::string& reason) {
                throw std::runtime_error(
                    "Cannot update '" + info.model_name + "' in place: its files are in " +
                    path_to_utf8(repo_cache) + " (extra_models_dir), which the Lemonade "
                    "server cannot write to (" + reason + "). Grant the server write "
                    "access to that directory, or delete the model there and pull it again "
                    "to download it into the models directory.");
            };
            try {
                ensure_create_directories(repo_cache);
            } catch (const std::exception& e) {
                refuse(e.what());
            }
            if (const std::error_code ec = utils::probe_directory_writable(repo_cache)) {
                refuse(ec.message());
            }
            LOG(INFO, "ModelManager") << "Updating " << repo_id << " in place in extra_models_dir: "
                                      << path_to_utf8(repo_cache) << std::endl;
        }
        ensure_create_directories(repo_cache);
        const std::string previous_ref = artifacts().active_snapshot_ref(repo_cache);
        const std::string snapshot_id =
            listing.revision.id.empty() ? listing.download_revision : listing.revision.id;
        const auto snapshot = hf_hub_layout().directory({path_to_utf8(repo_cache), snapshot_id, ""});
        if (snapshot.empty()) throw std::runtime_error("Invalid revision for " + repo_id);
        if (provider && (!path_inside(path_from_utf8(snapshot), repo_cache) ||
                         fs::is_symlink(path_from_utf8(snapshot)))) {
            throw std::runtime_error("Unsafe repository revision directory: " + snapshot);
        }
        ensure_create_directories(path_from_utf8(snapshot));

        repo_cache_paths[repo_id] = repo_cache;
        repo_previous_refs[repo_id] = previous_ref;
        repo_snapshot_paths[repo_id] = snapshot;
        repo_snapshot_ids[repo_id] = snapshot_id;
        repo_download_paths[repo_id] = snapshot;
    }

    std::map<std::string, json> verified_by_repo;
    std::map<std::string, json> verified_updates_by_repo;
    for (const auto& repo_id : repo_ids) {
        verified_by_repo.emplace(repo_id, verified_registry_files(
            repo_cache_paths.at(repo_id), provider ? kBundleVerification : kRegistryProvenance));
        verified_updates_by_repo.emplace(repo_id, json::object());
    }
    const DigestCheck verify_digest = [&](const std::string& name, const fs::path& path,
                                          const std::string& algorithm, const std::string& hash,
                                          std::string& error, bool* mismatch) {
        json& updates = verified_updates_by_repo.at(main_repo_id);
        const json& prior = verified_by_repo.at(main_repo_id);
        if (registry_verification_matches(path, name, algorithm, hash, updates)) return true;
        if (registry_verification_matches(path, name, algorithm, hash, prior)) {
            updates[name] = prior.at(name);
            return true;
        }
        const json before = verified_file_entry(path, algorithm, hash);
        if (!HttpClient::verify_file_digest(path_to_utf8(path), algorithm, hash, error, cancel,
                                            mismatch)) {
            return false;
        }
        // A file written to while it was read keeps no attestation.
        updates[name] = verified_file_entry(path, algorithm, hash) == before ? before : json();
        return true;
    };

    const auto& snapshot = repo_snapshot_paths.at(main_repo_id);
    const fs::path target = path_from_utf8(snapshot);
    const fs::path manifest_path = target / kDownloadManifest;
    std::error_code ec;
    const bool refreshing = provider && !info.resolved_path().empty() &&
                            fs::equivalent(path_from_utf8(info.resolved_path()), target, ec);
    if (provider) {
        const auto& repository = *repositories.at(main_repo_id);
        const RegistryPlanContext context{
            repository, listings.at(main_repo_id), snapshot,
            info.resolved_path(),
            repo_cache_paths.at(main_repo_id) == cache_root / repository.cache_dir_name(main_repo_id),
            cancel, verify_digest};
        const auto reserve_target = [&](const DownloadFile& file) {
            auto root = file.name.substr(0, file.name.find_first_of("/\\"));
            std::transform(root.begin(), root.end(), root.begin(),
                           [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            if (root == kDownloadManifest || !seen.emplace(main_repo_id, file.name).second) {
                throw std::runtime_error("Duplicate download target: " + file.name);
            }
        };
        const auto metadata = provider->metadata(context);
        for (const auto& file : metadata.files) reserve_target(file);
        // A card and lock alone can make a revision discoverable when weights are cached.
        if (!refreshing) {
            const auto status = fs::symlink_status(manifest_path);
            if (fs::exists(status) &&
                (!fs::is_regular_file(status) || fs::hard_link_count(manifest_path) > 1)) {
                throw std::runtime_error("Unsafe download manifest: " + path_to_utf8(manifest_path));
            }
            if (!fs::exists(status)) {
                save_json_atomic(path_to_utf8(manifest_path), {{"model_name", info.model_name}});
            }
        }
        ArtifactTransfer::with_default_transfers().execute(metadata, headers, nullptr, cancel);
        const auto payload = provider->payload(context);
        for (const auto& file : payload.files) {
            reserve_target(file);
            selected.push_back({main_repo_id, file});
        }
    }

    const int total_files = static_cast<int>(selected.size());
    LOG(INFO, "ModelManager") << "Identified files to download:" << std::endl;
    for (const auto& planned : selected) {
        LOG(INFO, "ModelManager") << "  - " << source_name << ':' << planned.repo_id
                                  << ':' << planned.file.name << std::endl;
    }

    // Unchanged artifacts keep refs/main on the previous snapshot; ModelScope has no
    // commit pin, so its snapshots advance with the tree.
    std::set<std::string> repos_reusing_previous_snapshot;
    // refs/main still names the previous snapshot, so nothing reads these links
    // yet; left behind by a failed pull they would outlive a delete of the
    // model. The next pull links them again.
    std::vector<fs::path> linked_this_run;
    struct RemoveLinksUnlessFetched {
        std::vector<fs::path>& links;
        bool fetched = false;
        ~RemoveLinksUnlessFetched() {
            if (fetched) return;
            for (const auto& link : links) {
                std::error_code ec;
                fs::remove(link, ec);
            }
        }
    } link_cleanup{linked_this_run};
    // A repository comparison cannot account for dependencies pinned by a manifest.
    if (!provider && source == models::huggingface_descriptor().id) {
        for (const auto& repo_id : repo_ids) {
            const std::string current_ref = repo_snapshot_ids.at(repo_id);
            const std::string previous_ref = repo_previous_refs.at(repo_id);
            if (previous_ref.empty() || previous_ref == current_ref) continue;

            // Union with the previous revision's listing so a file it dropped
            // isn't missed; the selection itself stays current-revision-only.
            // Merge, not replace: the selection also carries same-repo aux checkpoints.
            std::vector<std::string> comparison_files;
            for (const auto& planned : selected) {
                if (planned.repo_id == repo_id) comparison_files.push_back(planned.file.name);
            }
            RepoListing previous_listing;
            try {
                previous_listing = repositories.at(repo_id)->list(repo_id, previous_ref);
            } catch (const std::exception& e) {
                LOG(DEBUG, "ModelManager")
                    << "Could not list " << repo_id << " at " << previous_ref
                    << ", re-downloading: " << e.what() << std::endl;
                continue;
            } catch (...) {
                LOG(DEBUG, "ModelManager")
                    << "Could not list " << repo_id << " at " << previous_ref
                    << ", re-downloading" << std::endl;
                continue;
            }
            if (repo_id == main_repo_id) {
                std::vector<std::string> previous_repo_files;
                for (const auto& file : previous_listing.files) {
                    if (!file.directory) previous_repo_files.push_back(file.path);
                }
                std::vector<std::string> main_repo_files;
                for (const auto& file : listings.at(repo_id).files) {
                    if (!file.directory) main_repo_files.push_back(file.path);
                }
                comparison_files = registry_files::merge_reuse_comparison_files(
                    comparison_files, repo_id, main_variant, previous_repo_files,
                    main_repo_files);
            }

            const auto current_metadata =
                listed_file_metadata(repo_id, listings.at(repo_id).files, comparison_files);
            const auto previous_metadata =
                listed_file_metadata(repo_id, previous_listing.files, comparison_files);
            const fs::path previous_snapshot =
                repo_cache_paths.at(repo_id) / "snapshots" / previous_ref;
            if (registry_files::can_reuse_previous_hf_snapshot(
                    repo_id, comparison_files, previous_snapshot, current_metadata,
                    previous_metadata)) {
                repo_download_paths[repo_id] = path_to_utf8(previous_snapshot);
                repos_reusing_previous_snapshot.insert(repo_id);
                LOG(INFO, "ModelManager") << "Keeping active Hugging Face snapshot for "
                    << repo_id << " at " << previous_ref
                    << " because selected artifacts are unchanged in " << current_ref
                    << std::endl;
                continue;
            }

            // Some files changed. Carry the unchanged ones over so the update
            // fetches only the difference instead of the whole model again.
            std::vector<std::string> planned_files;
            for (const auto& planned : selected) {
                if (planned.repo_id == repo_id) planned_files.push_back(planned.file.name);
            }
            const std::vector<std::string> unchanged = registry_files::unchanged_previous_hf_files(
                repo_id, planned_files, previous_snapshot, current_metadata, previous_metadata);
            if (!unchanged.empty()) {
                const std::size_t linked = registry_files::link_previous_hf_files(
                    previous_snapshot, path_from_utf8(repo_snapshot_paths.at(repo_id)), unchanged,
                    &linked_this_run);
                LOG(INFO, "ModelManager") << "Reusing " << linked << " of " << planned_files.size()
                    << " files of " << repo_id << " unchanged since " << previous_ref
                    << std::endl;
            }
        }
    }

    // The manifest is the merged plan, written for the resume and collection
    // paths, then handed to the one place a plan is executed.
    json manifest;
    manifest["repo_id"] = main_repo_id;
    manifest["model_name"] = info.model_name;
    manifest["registry_source"] = source_name;
    manifest["commit_hash"] = repo_snapshot_ids.at(main_repo_id);
    manifest["download_path"] = repo_snapshot_paths.at(main_repo_id);
    manifest["files_count"] = total_files;
    manifest["files"] = json::array();

    for (auto& planned : selected) {
        planned.file.download_path = repo_download_paths.at(planned.repo_id);
        json entry;
        entry["name"] = planned.file.name;
        entry["url"] = planned.file.url;
        entry["download_path"] = planned.file.download_path;
        entry["size"] = planned.file.size;
        if (!planned.file.expected_hash.empty()) {
            entry["hash"] = {
                {"algorithm", planned.file.expected_hash_algorithm},
                {"value", planned.file.expected_hash}
            };
            // A snapshot with unchanged remote artifacts is NOT evidence that
            // the local bytes were ever verified. Only attested files skip.
            const fs::path existing = path_from_utf8(planned.file.download_path) /
                                      path_from_utf8(planned.file.name);
            if (is_http_download(planned.file.url) &&
                registry_verification_matches(existing, planned.file.name,
                    planned.file.expected_hash_algorithm, planned.file.expected_hash,
                    verified_by_repo.at(planned.repo_id))) {
                entry["verify_existing_hash"] = false;
                const json& cached = verified_by_repo.at(planned.repo_id).at(planned.file.name);
                entry["verified_existing_size"] = cached.at("size");
                entry["verified_existing_mtime_ticks"] = cached.at("mtime_ticks");
                LOG(DEBUG, "ModelManager") << "Skipping repeat hash scan for: "
                                            << planned.file.name << std::endl;
            }
        }
        manifest["files"].push_back(std::move(entry));
    }

    // Capture the file's verified state before the next transfer can change it.
    const auto file_completed = [&](const DownloadFile& file, std::size_t index,
                                    std::uint64_t bytes_moved) {
        const PlannedFile& planned = selected.at(index);
        if (planned.file.name != file.name ||
            planned.file.download_path != file.download_path ||
            planned.file.expected_hash != file.expected_hash) {
            throw std::logic_error("Download plan changed during verification");
        }
        json& updates = verified_updates_by_repo.at(planned.repo_id);
        const fs::path path = path_from_utf8(file.download_path) / path_from_utf8(file.name);
        // HTTP checks the digest of a file it finds in place. A local copy does not.
        const bool digest_checked = !file.expected_hash.empty() &&
                                    (is_http_download(file.url) || bytes_moved > 0);
        if (digest_checked) {
            updates[file.name] =
                verified_file_entry(path, file.expected_hash_algorithm, file.expected_hash);
        } else if (!registry_verification_matches(path, file.name, file.expected_hash_algorithm,
                                                  file.expected_hash, updates)) {
            updates[file.name] = nullptr;
        }
    };

    if (!refreshing) save_json_atomic(path_to_utf8(manifest_path), manifest);
    download_from_manifest(manifest, headers, progress_callback, cancel, file_completed);
    if (provider) {
        try {
            provider->verify(snapshot, verify_digest);
        } catch (const ArtifactIntegrityError&) {
            if (refreshing) save_json_atomic(path_to_utf8(manifest_path), manifest);
            throw;
        }
        if (cancel.cancelled()) throw TransferError("Download cancelled", true);
    }
    link_cleanup.fetched = true;

    for (const auto& [repo_id, snapshot_id] : repo_snapshot_ids) {
        const fs::path& cache_path = repo_cache_paths.at(repo_id);
        const bool reusing_previous_snapshot =
            repos_reusing_previous_snapshot.count(repo_id) != 0;
        const std::string active_snapshot_id = reusing_previous_snapshot
            ? repo_previous_refs.at(repo_id)
            : snapshot_id;

        artifacts().write_active_snapshot(cache_path, active_snapshot_id);
        if (repo_id == main_repo_id && !refreshing) fs::remove(manifest_path);
        if (reusing_previous_snapshot) {
            artifacts().remove_unused_snapshot(
                cache_path, repo_snapshot_paths.at(repo_id), active_snapshot_id);
        }

        // For self-managed bundles the active snapshot already identifies the processed revision.
        if (provider) {
            record_bundle_verification(cache_path, verified_updates_by_repo.at(repo_id));
            continue;
        }

        const RepoListing& listing = listings.at(repo_id);
        std::string checkpoint_type = "main";
        if (repo_id != main_repo_id) {
            for (const auto& ref : refs) {
                if (ref.repo_id == repo_id && ref.checkpoint_type != "main") {
                    checkpoint_type = ref.checkpoint_type;
                    break;
                }
            }
        }
        artifacts().record_processed_model(cache_path, info, models::Provenance{
            source_name,
            repo_id,
            listing.download_revision,
            active_snapshot_id,
            snapshot_id,
            verified_updates_by_repo.at(repo_id),
        }, checkpoint_type);
    }

    std::vector<fs::path> replaced;
    for (const auto& [repo_id, snapshot_id] : repo_snapshot_ids) {
        const std::string& previous_ref = repo_previous_refs.at(repo_id);
        if (repos_reusing_previous_snapshot.count(repo_id) || previous_ref.empty() ||
            previous_ref == snapshot_id) {
            continue;
        }
        const fs::path previous_snapshot = repo_cache_paths.at(repo_id) / "snapshots" / previous_ref;
        for (const auto& planned : selected) {
            if (planned.repo_id == repo_id) {
                replaced.push_back(previous_snapshot / path_from_utf8(planned.file.name));
            }
        }
    }
    for (const auto& [type, path] : info.resolved_paths) {
        (void)type;
        if (!path.empty()) replaced.push_back(path_from_utf8(path));
    }
    // Self-managed bundles own their old snapshots, including files outside the listing.
    if (!provider && !replaced.empty()) {
        const auto published = deps_.store->read();
        KnownModels known = published->models;
        if (published->reasons) {
            known.insert(published->reasons->hidden.begin(), published->reasons->hidden.end());
        }
        const SupersededReport removed = artifacts().remove_superseded_files(replaced, known);
        if (removed.removed > 0 || removed.failed > 0) {
            LOG(INFO, "ModelManager")
                << "Removed " << removed.removed << " file(s) ("
                << (removed.bytes / (1024 * 1024)) << " MB) of the previous version of "
                << info.model_name << "; kept " << removed.kept_in_use
                << " still used by other models; " << removed.failed << " could not be removed"
                << std::endl;
        }
    }

    if (progress_callback) {
        DownloadProgress progress;
        progress.complete = true;
        progress.file_index = total_files;
        progress.total_files = total_files;
        progress.percent = 100;
        (void)progress_callback(progress);
    }

    LOG(INFO, "ModelManager") << "All files downloaded and validated from "
                               << source_display << std::endl;
    LOG(INFO, "ModelManager") << "Download location: "
        << repo_download_paths.at(main_repo_id) << std::endl;
}

void ModelIngest::download_from_manifest(const json& manifest,
                                         std::map<std::string, std::string>& headers,
                                         DownloadProgressCallback progress_callback,
                                         const utils::CancelToken& cancel,
                                         const FileCompletedCallback& file_completed) const {
    const DownloadPlan plan = download_plan_from_manifest(manifest);
    ArtifactTransfer transfer = ArtifactTransfer::with_default_transfers();
    transfer.execute(plan, headers, progress_callback, cancel, file_completed);
}


void ModelIngest::register_model(const std::string& model_name,
                                 const json& model_data,
                                 bool allow_missing_checkpoint,
                                 bool replace_existing, bool allow_backend_args) {
    std::set<std::string> visited;
    pull(model_name, model_data, true, nullptr, visited,
         true, allow_missing_checkpoint, replace_existing, utils::CancelToken(),
         allow_backend_args);
}

void ModelIngest::pull(const std::string& model_name,
                                 const json& model_data,
                                 bool do_not_upgrade,
                                 DownloadProgressCallback progress_callback,
                                 const utils::CancelToken& cancel, bool allow_backend_args) {
    std::set<std::string> visited;
    pull(model_name, model_data, do_not_upgrade, progress_callback, visited,
         false, false, false, cancel, allow_backend_args);
}

void ModelIngest::pull(const std::string& model_name,
                                 const json& model_data,
                                 bool do_not_upgrade,
                                 DownloadProgressCallback progress_callback,
                                 std::set<std::string>& visited,
                                 bool register_only,
                                 bool allow_missing_checkpoint,
                                 bool replace_existing,
                                 const utils::CancelToken& cancel, bool allow_backend_args) {
    // Keep a mutable registration payload so legacy re-pulls that omit the
    // registry retain the source recorded on the existing model. The original
    // request remains untouched for validation and download semantics.
    json registration_data = model_data;
    std::string actual_checkpoint;

    if (model_data.contains("checkpoints")) {
        json checkpoints = model_data["checkpoints"];
        if (!checkpoints.is_object() || !checkpoints.contains("main")) {
            throw std::runtime_error("If present, the `checkpoints` property must be an object and must contain `main`");
        }

        actual_checkpoint = checkpoints.value("main", "");
    } else {
        actual_checkpoint = model_data.value("checkpoint", "");
    }

    std::string actual_recipe = model_data.value("recipe", "");

    // The resolver already reads an untagged path that exists as a local file, but
    // the store resolves a checkpoint by its source, so record what the path is.
    if (!model_data.contains("source") && !model_data.contains("registry_source") &&
        !is_model_collection_recipe(actual_recipe) &&
        actual_checkpoint.find("://") == std::string::npos) {
        const fs::path path = path_from_utf8(actual_checkpoint);
        std::error_code ec;
        if (!actual_checkpoint.empty() && path.has_root_directory() && fs::exists(path, ec)) {
            registration_data["source"] = local_origin::path;
        }
    }

    // Either field means the caller is defining an entry, which needs the namespace.
    if (!actual_checkpoint.empty() || !actual_recipe.empty()) {
        if (!is_user_model_name(model_name)) {
            throw std::runtime_error(
                "When providing 'checkpoint' or 'recipe', the model name must include the "
                "`user.` prefix, for example `user.Phi-4-Mini-GGUF`. Received: " +
                model_name
            );
        }
    }

    // Check if model exists in registry
    bool model_registered = deps_.store->exists(model_name);

    if (!model_registered) {
        // First, check if the model exists but was filtered out (unsupported recipe)
        if (registered_anywhere(model_name)) {
            // Model exists in registry but is not available on this system
            std::string filter_reason = deps_.store->rejection_reason(model_name);
            throw std::runtime_error(
                "Model '" + model_name + "' is not available on this system. " +
                filter_reason
            );
        }

        // Model not in registry - this must be a user model registration
        // Validate it has the "user." prefix
        if (!is_user_model_name(model_name)) {
            // See UnknownModelError contract in models/model_errors.h.
            throw UnknownModelError(
                "When registering a new model, the model name must include the "
                "`user` namespace, for example `user.Phi-4-Mini-GGUF`. Received: " +
                model_name
            );
        }

        if (is_model_collection_recipe(actual_recipe)) {
            if (auto err = collections_->validate(model_name, model_data)) {
                throw std::runtime_error(*err);
            }
            LOG(INFO, "ModelManager") << "Registering new collection: " << model_name << std::endl;
        } else {
            if (actual_recipe.empty()) {
                throw std::runtime_error(
                    "Model " + model_name + " is not registered with Lemonade Server. "
                    "To register it, provide the `recipe` argument."
                );
            }
            if (actual_checkpoint.empty() && !allow_missing_checkpoint) {
                throw std::runtime_error(
                    "Model " + model_name + " is not registered with Lemonade Server. "
                    "To register and install it, provide the `checkpoint` and `recipe` "
                    "arguments."
                );
            }

            // Backend-specific checkpoint validation (llamacpp: GGUF needs :variant).
            if (!actual_checkpoint.empty()) {
                if (auto err = backends::ops_for(actual_recipe)->validate_registration_checkpoint(
                        actual_checkpoint);
                    !err.empty()) {
                    throw std::runtime_error(err);
                }
            }

            LOG(INFO, "ModelManager") << "Registering new user model: " << model_name << std::endl;
        }
    } else {
        // An idempotent re-pull of the same entry is allowed; silently replacing a
        // user's own with a different remote source is what made an installed GGUF
        // variant disappear when another variant reused its generated name.
        auto info = require_info(model_name);
        if (!registration_data.contains("source") &&
            !registration_data.contains("registry_source")) {
            registration_data["source"] = registry_source_of(info);
        }

        const bool explicit_definition =
            !actual_recipe.empty() || !actual_checkpoint.empty() ||
            model_data.contains("checkpoints") || model_data.contains("components");
        if (register_only && replace_existing &&
            is_user_model_name(model_name) && explicit_definition) {
            if (is_model_collection_recipe(actual_recipe)) {
                if (auto err = collections_->validate(model_name, model_data)) {
                    throw std::runtime_error(*err);
                }
            }
            model_registered = false;
            LOG(INFO, "ModelManager") << "Replacing user model definition: "
                                      << model_name << std::endl;
        } else {
            bool is_collection_overwrite = is_model_collection_recipe(actual_recipe) &&
                                            model_data.contains("components");
            if (is_collection_overwrite) {
                // Validate the original user-authored request, not registration_data:
                // the latter is enriched with the persisted registry source, which is
                // not part of the public routing-policy document the parser accepts.
                if (auto err = collections_->validate(model_name, model_data)) {
                    throw std::runtime_error(*err);
                }
                model_registered = false;
                LOG(INFO, "ModelManager") << "Overwriting collection: "
                                          << model_name << std::endl;
            } else if (actual_checkpoint.empty()) {
                actual_checkpoint = info.checkpoint();
                actual_recipe = info.recipe;
            } else {
                std::string conflict = describe_registration_conflict(info, registration_data);
                if (!conflict.empty()) {
                    throw std::runtime_error(
                        "Model '" + model_name + "' is already registered with different "
                        "model metadata: " + conflict + ". Choose a different model name "
                        "for this registry checkpoint."
                    );
                }
                if (actual_recipe.empty()) {
                    actual_recipe = info.recipe;
                } else {
                    model_registered = false;
                }
            }
        }
    }

    // Parse checkpoint
    std::string repo_id = actual_checkpoint;
    std::string variant = "";

    size_t colon_pos = actual_checkpoint.find(':');
    if (colon_pos != std::string::npos) {
        repo_id = actual_checkpoint.substr(0, colon_pos);
        variant = actual_checkpoint.substr(colon_pos + 1);
    }

    const bool inline_collection = is_model_collection_recipe(actual_recipe) &&
        model_data.contains("models") && model_data["models"].is_array() &&
        model_data.contains("components") && model_data["components"].is_array();
    std::vector<std::string> inline_components;
    bool collection_registered_this_call = false;
    if (inline_collection) {
        inline_components = collections_->register_components(model_data["components"], model_data["models"],
            requested_registry_source(registration_data), allow_backend_args,
            model_name, registration_data);
        model_registered = true;
    } else if (is_model_collection_recipe(actual_recipe) &&
               is_user_model_name(model_name) && !model_registered) {
        register_user_model(model_name, registration_data, "", allow_backend_args);
        model_registered = true;
        collection_registered_this_call = true;
    }

    if (register_only && is_model_collection_recipe(actual_recipe)) {
        return;
    }

    const std::string download_source = requested_registry_source(model_data);
    std::optional<ModelInfo> requested_info;
    bool defer_default_source = false;
    if (!register_only && model_registered) {
        auto model_info = require_info(model_name);
        if ((artifacts().download_policy(model_info) == backends::DownloadPolicy::Repository ||
             (is_model_collection_recipe(model_info.recipe) && !model_info.checkpoint().empty())) &&
            (!download_source.empty() || !do_not_upgrade || !model_info.downloaded ||
             (!is_model_collection_recipe(model_info.recipe) && !artifacts().complete(model_info)))) {
            const auto documents = deps_.registries->pin();
            const auto entry = find_registry_row(documents, model_info.model_name);
            if (entry && entry->document == RegistryDocument::Builtin) {
                json authored = *documents.row(entry->document, entry->key);
                apply_default_pull_source(authored, "");
                ModelInfo original;
                parse_model_source_fields(original, authored);
                parse_checkpoints(original, authored);
                // model_info carries the checkpoints its row implies, so the
                // authored row must too, or the two never compare equal.
                original.recipe = model_info.recipe;
                original.labels = model_info.labels;
                backends::ops_for(original.recipe)->add_implied_checkpoints(original);
                if (original.source.empty() && original.registry_source.empty() &&
                    original.checkpoints == model_info.checkpoints &&
                    authored.value("recipe", "") == model_info.recipe) {
                    const auto* runtime_config = RuntimeConfig::global();
                    defer_default_source = download_source.empty() && !is_model_collection_recipe(model_info.recipe) &&
                                           runtime_config && runtime_config->offline();
                    const bool automatic = deps_.automatic_model_source && deps_.automatic_model_source();
                    const bool keep_downloaded = (automatic || (!is_model_collection_recipe(model_info.recipe) &&
                        !model_info.extra<bool>("hf_load", false))) && download_source.empty() &&
                        !model_info.registry_source.empty() && model_info.downloaded &&
                        (is_model_collection_recipe(model_info.recipe) || artifacts().complete(model_info));
                    const std::string default_source = (automatic && !download_source.empty()) || keep_downloaded
                        ? "" : remote_registry_source_name(download_source_for(ModelInfo{}));
                    const std::string selected = !download_source.empty() ? download_source
                        : keep_downloaded ? model_info.registry_source : default_source;
                    const std::string source_policy = automatic ? "auto"
                        : download_source.empty() ? "" : default_source;
                    if (!defer_default_source && (model_info.registry_source != selected ||
                        model_info.pull_source_default != source_policy)) {
                        {
                            ModelStore::Write write(*deps_.store);
                            if (auto it = write.draft().find(model_info.model_name);
                                it != write.draft().end() && it->second.recipe == model_info.recipe &&
                                it->second.checkpoints == model_info.checkpoints) {
                                it->second.registry_source = selected;
                                it->second.pull_source_default = source_policy;
                                write.invalidate_cache();
                            }
                        }
                        model_info = require_info(model_name);
                        if (model_info.registry_source != selected) {
                            model_info.registry_source = selected;
                            if (is_model_collection_recipe(model_info.recipe)) {
                                model_info.components.clear();
                                collections_->populate_from_cached_manifest(model_info);
                            }
                            artifacts().resolve_all(model_info);
                        }
                    }
                    requested_info = std::move(model_info);
                }
            }
        }
    }

    // A collection has no backend of its own, so each member is fetched on its own.
    //
    // One persistence rule, uniform across entries: a registry row stores what was
    // *authored locally*; anything *fetched* lives in the shared model-hub cache and
    // is rebuilt on lookup. An ordinary entry keeps what it points at, not its
    // bytes; an inline collection keeps its own list; a registry-backed one keeps
    // only its pointer, the list rebuilt from the cached manifest. The one
    // exception: a fetched manifest adds its members as user models so they are
    // routable.
    if (is_model_collection_recipe(actual_recipe)) {
        // Cycle guard: re-entering the same collection on the current call
        // chain means the user registered a circular reference (e.g. user.A
        // includes user.B which includes user.A). Without this, the fan-out
        // would recurse until the stack or HTTP timeout gives out.
        if (!visited.insert(model_name).second) {
            throw std::runtime_error(
                "Cycle detected in collection components: '" + model_name +
                "' transitively references itself. Edit the offending collection "
                "in user_models.json to remove the cycle."
            );
        }

        auto info = requested_info ? *requested_info : require_info(model_name);
        std::vector<std::string> components = inline_collection ? inline_components : info.components;

        try {
            if (!inline_collection && !repo_id.empty() &&
                (components.empty() || !do_not_upgrade)) {
                components = collections_->resolve_from_manifest(
                    repo_id, registry_source_of(info), do_not_upgrade);
            }
            if (components.empty()) {
                throw std::runtime_error("Collection '" + model_name + "' has no components defined");
            }
        } catch (...) {
            if (collection_registered_this_call) {
                LOG(WARNING, "ModelManager") << "Component resolution failed; unregistering "
                    << "collection: " << model_name << std::endl;
                unregister_user_model(model_name);
            }
            throw;
        }
        LOG(INFO, "ModelManager") << "Downloading " << components.size()
                                  << " component(s) for collection: " << model_name << std::endl;

        // Wrap the callback so recursive per-component downloads don't each
        // emit a "complete" event - the SSE stream should only see one final
        // completion after every component finishes.
        //
        // Capture progress_callback by value (not by reference) so `forward`
        // owns a copy of the std::function. This keeps the callback usable
        // even if `forward` is ever copied or outlives this stack frame;
        // today it's only consumed synchronously below, but the defensive
        // copy is free (std::function is copyable) and removes a latent
        // dangling-reference hazard if the recursion pattern changes.
        DownloadProgressCallback forward = nullptr;
        if (progress_callback) {
            forward = [progress_callback](const DownloadProgress& p) -> bool {
                if (p.complete) return true;
                return progress_callback(p);
            };
        }

        for (const auto& component : components) {
            if (!deps_.store->exists(component)) {
                LOG(WARNING, "ModelManager") << "Skipping unknown component: " << component << std::endl;
                continue;
            }
            auto comp_info = require_info(component);
            if (comp_info.downloaded && do_not_upgrade) {
                LOG(INFO, "ModelManager") << "Component already downloaded: " << component << std::endl;
                continue;
            }
            LOG(INFO, "ModelManager") << "Downloading component: " << component << std::endl;
            json comp_data = json::object();
            pull(component, comp_data, do_not_upgrade, forward, visited, false, false, false,
                 cancel, allow_backend_args);
        }

        // A startup build saw no manifest and published an empty list with no
        // bytes; drop that so the next read rebuilds from the manifest just
        // cached instead of staying wrong until a restart.
        if (!repo_id.empty()) {
            deps_.store->invalidate();
            const auto current = require_info(model_name);
            if (registry_source_of(current) != registry_source_of(info)) {
                throw std::runtime_error("Model source changed during download; retry the pull");
            }
            if (!current.downloaded) {
                throw std::runtime_error("Downloaded collection is unavailable; retry the pull");
            }
        }

        // Emit a single completion event for the whole collection
        if (progress_callback) {
            DownloadProgress progress;
            progress.complete = true;
            progress.percent = 100;
            (void)progress_callback(progress);
        }
        // Scope cycle detection to the current recursion stack: a sibling branch
        // that legitimately revisits this collection (DAG, e.g. A->{B,C}->D
        // where D is itself a collection) must not be misread as a cycle.
        visited.erase(model_name);
        return;
    }

    // Check if this recipe is supported on the current system
    bool disable_filtering = false;
    if (auto* cfg = RuntimeConfig::global()) {
        disable_filtering = cfg->disable_model_filtering();
    }
    std::string unsupported_reason = SystemInfo::check_recipe_supported(actual_recipe);
    if (!unsupported_reason.empty() && !disable_filtering) {
        throw std::runtime_error(
            "Model '" + model_name + "' cannot be used on this system (recipe: " + actual_recipe + "): " +
            unsupported_reason
        );
    }

    // Persist registration and recipe options BEFORE the cache-first shortcut
    // below. A registration/import/overwrite that targets an already-downloaded
    // model must still update user_models.json and recipe_options.json. The
    // do_not_upgrade fast return only skips the remote-registry download/update
    // check — it must never skip the metadata the caller asked us to record,
    // otherwise an import that reports success would silently leave the old
    // checkpoints/options in place.
    if (is_user_model_name(model_name) && !model_registered) {
        register_user_model(model_name, registration_data, "", allow_backend_args);
    }

    auto model_info = requested_info ? *requested_info : require_info(model_name);

    if (!download_source.empty() &&
        artifacts().download_policy(model_info) == backends::DownloadPolicy::SelfManaged) {
        model_info.registry_source = download_source;
    }

    if (model_data.contains("recipe_options")) {
        // On top of everything the model already resolves to, so an import's own
        // overrides win without discarding the layers underneath (e.g. sdcpp_args).
        json merged = model_info.recipe_options.to_json();
        for (auto& [key, value] : model_data["recipe_options"].items()) {
            merged[key] = value;
        }
        model_info.recipe_options = RecipeOptions(model_info.recipe, merged);
        deps_.save_options(model_info, allow_backend_args);
    }

    if (register_only) {
        return;
    }

    if (deps_.resolver == nullptr || !all_checkpoints_local(*deps_.resolver, model_info)) {
        LOG(INFO, "ModelManager") << "Downloading model: " << repo_id;
        if (!variant.empty()) {
            LOG(INFO, "ModelManager") << " (variant: " << variant << ")";
        }
        LOG(INFO, "ModelManager") << std::endl;
    }

    // Check if offline mode
    if (auto* cfg = RuntimeConfig::global()) {
        if (defer_default_source || cfg->offline()) {
            LOG(INFO, "ModelManager") << "Offline mode enabled, skipping download" << std::endl;
            if (defer_default_source || (requested_info && download_source.empty())) {
                const auto current = require_info(model_name);
                if (!current.downloaded || !artifacts().complete(current)) {
                    throw std::runtime_error("Offline mode interrupted model download; retry the pull when online");
                }
            }
            return;
        }
    }

    // CRITICAL: If do_not_upgrade=true AND model is already downloaded, skip the
    // remote-registry update check. Registration and recipe options were already
    // persisted above, so an import/overwrite still takes effect on disk.
    // The do_not_upgrade flag means:
    //   - Load/inference endpoints: Don't check the remote registry for updates (use cache if available)
    //   - Pull endpoint: Always check the recorded registry for the latest version (do_not_upgrade=false)
    if (do_not_upgrade && deps_.store->is_downloaded(artifacts(), model_name)) {
        LOG(INFO, "ModelManager") << "Model already downloaded and do_not_upgrade=true, using cached version" << std::endl;
        return;
    }

    const auto resolved_paths_before = deps_.store->resolved_paths_for(model_info.model_name);

    fetch_model(model_info, do_not_upgrade, progress_callback, cancel);

    const auto resolved_paths_after = deps_.store->resolved_paths_for(model_info.model_name);

    if (resolved_paths_before != resolved_paths_after) {
        deps_.notifier->model_updated(model_name);
    }

}

void ModelIngest::fetch_model(const ModelInfo& info, bool do_not_upgrade,
                                 DownloadProgressCallback progress_callback,
                                 const utils::CancelToken& cancel,
                                 RegistryPlanProvider* provider) {
    // The registry download reads every checkpoint as `repo:file`, so a path on
    // this machine would become a repository named after its drive or folder.
    if (deps_.resolver != nullptr && all_checkpoints_local(*deps_.resolver, info)) {
        for (const auto& [type, checkpoint] : info.checkpoints) {
            (void)checkpoint;
            if (backends::ops_for(info.recipe)->acquires_lazily(type)) continue;
            const Presence presence = deps_.resolver->source_for(info, type)->present();
            if (!presence.complete) {
                throw MissingCheckpointError("model '" + info.model_name + "' uses files on this "
                                             "machine, and its '" + type + "' file is unusable: " +
                                             presence.reason,
                                             type);
            }
        }
        LOG(INFO, "ModelManager") << "Model " << info.model_name
                                  << " uses files on this machine; nothing to download" << std::endl;
        deps_.store->patch_download(*deps_.artifacts, info.model_name, true, &info);
        return;
    }

    // Serialize downloads per checkpoint repo. A second request for the same
    // repo (e.g. a client that timed out and retried /pull while the first
    // download is still running) must wait for the in-flight download instead
    // of writing the same .partial files concurrently, which corrupts them and
    // sends the hash verification into an endless retry-from-scratch loop.
    std::shared_ptr<std::mutex> repo_lock;
    {
        std::lock_guard<std::mutex> guard(download_locks_mutex_);
        auto& slot = download_locks_[
            registry_source_of(info) + ":" +
            repo_id_from_checkpoint(info.checkpoint("main"))];
        if (!slot) slot = std::make_shared<std::mutex>();
        repo_lock = slot;
    }
    // A canceled job must not sit behind another request's download of the same repo.
    std::unique_lock<std::mutex> download_lock(*repo_lock, std::defer_lock);
    while (!download_lock.try_lock()) {
        if (cancel.cancelled()) {
            throw TransferError("Download cancelled", true);
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    if (cancel.cancelled()) {
        throw TransferError("Download cancelled", true);
    }

    // The backend's ops own the download (shared registry engine by default; flm pulls
    // via the flm CLI; cloud is a no-op).
    backends::BackendOpsContext octx;
    octx.fetch = this;
    octx.artifacts = deps_.artifacts;
    octx.cancel = cancel;
    const bool repository_download =
        artifacts().download_policy(info) == backends::DownloadPolicy::Repository;
    DownloadProgress completion;
    DownloadProgressCallback forward = progress_callback;
    if (repository_download && progress_callback) {
        // Acquired bytes are not complete until the current model can use them.
        forward = [&](const DownloadProgress& progress) -> bool {
            if (progress.complete) {
                completion = progress;
                return true;
            }
            return progress_callback(progress);
        };
    }
    if (provider) {
        fetch_registry_artifacts(info, forward, cancel, provider);
    } else {
        backends::ops_for(info.recipe)->download_model(info, do_not_upgrade, forward, octx);
    }

    // Update cache after successful download
    deps_.store->patch_download(*deps_.artifacts, info.model_name, true, &info);
    if (repository_download) {
        const auto current = require_info(info.model_name);
        if (registry_source_of(current) != registry_source_of(info) ||
            !current.downloaded || !artifacts().complete(current)) {
            throw std::runtime_error("Downloaded model is unavailable under the current source; retry the pull");
        }
    }

    const std::string canonical_model_name = deps_.store->resolve_name(info.model_name);
    if (is_user_model_name(canonical_model_name)) {
        persist_size(canonical_model_name);
    }
    if (completion.complete && progress_callback) {
        (void)progress_callback(completion);
    }
}


static const std::vector<std::string> USER_DEFINED_MODEL_PROPS = [] {
    std::vector<std::string> props{
        "checkpoints", "checkpoint", "recipe", "mmproj", "size",
        "components", "recipe_options",
        "routing", "system_prompt", "version", "source", "registry_source",
        "auto_update"
    };
    props.insert(props.end(), kCostMetadataKeys.begin(), kCostMetadataKeys.end());
    return props;
}();

static bool user_entry_is_router_collection(const json& user_models,
                                            const std::string& key) {
    if (!user_models.is_object() || !user_models.contains(key)) {
        return false;
    }
    return is_router_collection_recipe(
        user_models.at(key).value("recipe", std::string()));
}

void ModelIngest::register_user_model(const std::string& model_name,
                                      const json& model_data,
                                      const std::string& source, bool allow_backend_args) {
    register_user_models({{model_name, model_data}}, source, allow_backend_args);
}

static std::pair<std::string, json> user_model_entry(const std::string& model_name,
                                                    const json& model_data,
                                                    const std::string& source) {
    const std::string recipe = model_data.value("recipe", std::string());

    // Remove "user." prefix if present
    std::string clean_name = model_name;
    if (is_user_model_name(clean_name)) {
        clean_name = strip_user_model_prefix(clean_name);
    }

    // Filter only known, user-definable model props
    json model_entry;
    for (const std::string& prop : USER_DEFINED_MODEL_PROPS) {
        if (model_data.contains(prop)) {
            model_entry[prop] = model_data[prop];
        }
    }

    // A registration may still carry a retired option block; rows this server
    // writes name only `recipe_options`.
    if (const json authored = row_recipe_options(model_data); authored.is_object()) {
        model_entry["recipe_options"] = authored;
    }

    // Every registration path funnels through here — direct registration, an
    // imported collection's inline components, re-registration — so this is the
    // one gate that refuses an illegal set of mode labels. Loading an
    // already-persisted entry does not come through here; it is checked again on
    // load, where an entry written by an older version is skipped rather than
    // blocking startup.
    std::string illegal;
    std::set<std::string> labels = normalized_definition_labels(model_data, &illegal);
    if (!illegal.empty()) {
        throw InvalidModelDefinitionError(describe_illegal_labels(model_name, illegal));
    }

    // Unusable values are saved as given and only dropped when read, which
    // would otherwise go unnoticed.
    for (const std::string& key : unusable_cost_metadata(model_entry)) {
        LOG(WARNING, "ModelManager") << "Model '" << model_name << "': " << key << " = "
                                     << model_entry[key].dump()
                                     << " is ignored by routing (expected "
                                     << (key == kCostTierKey ? "free, low, medium or high"
                                                             : "a non-negative number")
                                     << ")" << std::endl;
    }

    model_entry["labels"] = labels;
    model_entry["suggested"] = true; // Always set suggested=true for user models

    if (!source.empty()) {
        model_entry["source"] = source;
    }

    // A registry-backed collection persists only its repo pointer, so a refreshed
    // manifest cannot be shadowed by a stale local list.
    if (is_model_collection_recipe(recipe)) {
        std::string pointer = model_entry.value("checkpoint", std::string());
        if (pointer.empty() && model_entry.contains("checkpoints") &&
            model_entry["checkpoints"].is_object()) {
            pointer = model_entry["checkpoints"].value("main", std::string());
        }
        if (!pointer.empty()) {
            model_entry.erase("components");
        }
    }

    return {clean_name, model_entry};
}

void ModelIngest::register_user_models(
    const std::vector<std::pair<std::string, json>>& models,
    const std::string& source, bool allow_backend_args) {
    if (models.empty()) return;
    std::vector<std::pair<std::string, json>> entries;
    for (const auto& [name, data] : models) {
        entries.push_back(user_model_entry(name, data, source));
    }
    bool router_changed = false;
    {
        ModelStore::Write store_write(*deps_.store);
        deps_.registries->update_user([&](json& user_models) {
            for (const auto& [clean_name, model_entry] : entries) {
                const json previous = user_models.contains(clean_name)
                    ? row_recipe_options(user_models[clean_name]) : json::object();
                if (!allow_backend_args &&
                    utils::backend_arg_options(previous) !=
                        utils::backend_arg_options(row_recipe_options(model_entry))) {
                    throw BackendArgsAuthorizationError(
                        "Admin authorization is required to change registered backend arguments");
                }
            }
            for (const auto& [clean_name, model_entry] : entries) {
                router_changed = router_changed ||
                    user_entry_is_router_collection(user_models, clean_name) ||
                    is_router_collection_recipe(model_entry.value("recipe", std::string()));
                user_models[clean_name] = model_entry;
            }
            return true;
        });
        store_write.invalidate_cache();
    }

    // A router collection's policy also retires when a plain recipe replaces it, and
    // only a reconcile notices that. An ordinary model — the collection's own component
    // included — must not trigger one.
    if (router_changed) {
        deps_.notifier->models_changed(deps_.store->current()->generation);
    }
}

void ModelIngest::unregister_user_model(const std::string& model_name) {
    std::string clean_name = model_name;
    if (is_user_model_name(clean_name)) {
        clean_name = strip_user_model_prefix(clean_name);
    }

    bool was_router_collection = false;
    {
        ModelStore::Write store_write(*deps_.store);
        const bool wrote = deps_.registries->update_user([&](json& user_models) {
            if (!user_models.contains(clean_name)) {
                return false;
            }
            was_router_collection =
                user_entry_is_router_collection(user_models, clean_name);
            user_models.erase(clean_name);
            return true;
        });
        if (!wrote) {
            return;
        }
        store_write.invalidate_cache();
    }

    if (was_router_collection) {
        deps_.notifier->models_changed(deps_.store->current()->generation);
    }
}

// Drop the model's own registration, if it has one. Rows the catalog re-creates
// have none.
void ModelIngest::forget_registered_model(const std::string& canonical_model_name) {
    if (!is_user_model_name(canonical_model_name)) {
        return;
    }
    ModelStore::Write store_write(*deps_.store);
    deps_.registries->update_user([&](json& user_models) {
        user_models.erase(strip_user_model_prefix(canonical_model_name));
        return true;
    });
    store_write.invalidate_cache();
    LOG(INFO, "ModelIngest") << "\u2713 Removed from user_models.json" << std::endl;
}

}  // namespace models
}  // namespace lemon
