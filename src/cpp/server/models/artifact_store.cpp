#include <lemon/models/artifact_ref.h>
#include <lemon/models/artifact_store.h>

#include <lemon/backends/backend_ops.h>
#include <lemon/backends/backend_registry.h>
#include <lemon/backends/hf_cache_util.h>
#include <lemon/gguf_reader.h>
#include <lemon/canonical_id.h>
#include <lemon/gguf_shard_utils.h>
#include <lemon/hf_variants.h>
#include <lemon/models/registry_types.h>
#include <lemon/models/artifact_source.h>
#include <lemon/models/repository_provenance.h>
#include <lemon/utils/aixlog.hpp>
#include <lemon/utils/json_utils.h>
#include <lemon/utils/path_utils.h>
#include <lemon/utils/safe_fs.h>

#include <algorithm>
#include <cctype>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>

namespace fs = std::filesystem;
using lemon::utils::path_inside;
using lemon::utils::path_inside_lexically;
using lemon::utils::safe_dir_options;
using lemon::utils::safe_exists;
using lemon::utils::safe_is_directory;

namespace lemon {
namespace models {

namespace {

constexpr const char* kLog = "ModelArtifactStore";
constexpr const char kProvenanceFile[] = ".lemonade_registry.json";

bool acquired_lazily(const ModelInfo& info, const std::string& type) {
    return backends::ops_for(info.recipe)->acquires_lazily(type);
}

// A checkpoint placed beside another checkpoint's file instead of in a snapshot of
// its own belongs where it is; it is never a stray copy.
bool lands_beside_main(const ModelInfo& info, const std::string& type) {
    return backends::ops_for(info.recipe)->checkpoint_layout({info.model_name, type}) != nullptr;
}

void remove_file_or_throw(const fs::path& path, const std::string& description) {
    if (!safe_exists(path)) {
        return;
    }

    LOG(INFO, kLog) << "Removing " << description << ": " << utils::path_to_utf8(path) << std::endl;
    std::error_code ec;
    fs::remove(path, ec);
    if (ec) {
        throw std::runtime_error("Failed to remove " + description + " '" +
                                 utils::path_to_utf8(path) + "': " + ec.message());
    }
}

void remove_path_or_throw(const fs::path& path, const std::string& description) {
    if (!safe_exists(path)) {
        return;
    }

    LOG(INFO, kLog) << "Removing " << description << ": " << utils::path_to_utf8(path) << std::endl;
    std::error_code ec;
    if (safe_is_directory(path)) {
        fs::remove_all(path, ec);
    } else {
        fs::remove(path, ec);
    }
    if (ec) {
        throw std::runtime_error("Failed to remove " + description + " '" +
                                 utils::path_to_utf8(path) + "': " + ec.message());
    }
}

// Remove empty parent directories up to (but not including) the stop directory.
void cleanup_empty_parents(const fs::path& path, const fs::path& stop_dir) {
    std::error_code ec;
    fs::path parent = path.parent_path();
    for (int i = 0; i < 6 && !parent.empty() && parent != stop_dir; ++i) {
        if (fs::is_empty(parent, ec) && !ec) {
            fs::remove(parent, ec);
            parent = parent.parent_path();
        } else {
            break;
        }
    }
}

bool remove_blob_if_unreferenced(const fs::path& blob_path, const fs::path& repo_dir,
                                 const fs::path& ignored);

// A snapshot entry that is a symlink into blobs/ shares that blob with every other
// entry pointing at it, so the blob may only go when nothing references it.
void cleanup_orphaned_blob(const fs::path& file_path, const fs::path& repo_dir) {
    std::error_code ec;
    if (!fs::is_symlink(file_path, ec) || ec) {
        return;
    }

    fs::path link_target = fs::read_symlink(file_path, ec);
    if (ec) return;
    fs::path blob_path = fs::canonical(file_path.parent_path() / link_target, ec);
    if (ec || !fs::exists(blob_path)) return;
    remove_blob_if_unreferenced(blob_path, repo_dir, file_path);
}

// `ignored` is an entry about to go, so it does not count as a reference. True
// when the blob was removed.
bool remove_blob_if_unreferenced(const fs::path& blob_path, const fs::path& repo_dir,
                                 const fs::path& ignored) {
    std::error_code ec;
    // A snapshot entry may link anywhere, and blobs/ may itself be a link to a
    // directory other repositories share; only a blob this repository stores is its
    // to reclaim, since the reference scan below sees no link from outside it.
    const fs::path repo_root = fs::canonical(repo_dir, ec);
    if (ec) return false;
    const fs::path blobs_root = fs::weakly_canonical(repo_dir / "blobs", ec);
    if (ec || !path_inside_lexically(blobs_root, repo_root) ||
        !path_inside_lexically(blob_path, blobs_root)) {
        return false;
    }

    fs::path snapshots_dir = repo_dir / "snapshots";
    if (!fs::exists(snapshots_dir)) return false;

    for (auto& entry : fs::recursive_directory_iterator(snapshots_dir, ec)) {
        if (ec) break;
        if (entry.path() == ignored) continue;
        if (!fs::is_symlink(entry.path(), ec) || ec) continue;

        fs::path other_target = fs::read_symlink(entry.path(), ec);
        if (ec) continue;
        if (fs::canonical(entry.path().parent_path() / other_target, ec) == blob_path) {
            return false;  // Another entry still points here.
        }
    }

    LOG(INFO, kLog) << "Removing orphaned blob: " << utils::path_to_utf8(blob_path) << std::endl;
    ec.clear();
    fs::remove(blob_path, ec);
    const bool removed = !ec;

    fs::path blobs_dir = blob_path.parent_path();
    if (fs::exists(blobs_dir) && fs::is_empty(blobs_dir, ec) && !ec) {
        fs::remove(blobs_dir, ec);
    }
    return removed;
}

void cleanup_orphaned_blobs_under(const fs::path& path, const fs::path& repo_dir) {
    if (!safe_exists(path)) {
        return;
    }

    if (!safe_is_directory(path)) {
        cleanup_orphaned_blob(path, repo_dir);
        return;
    }

    std::error_code ec;
    for (auto& entry : fs::recursive_directory_iterator(path, safe_dir_options, ec)) {
        if (ec) break;
        cleanup_orphaned_blob(entry.path(), repo_dir);
    }
}

std::string lower(std::string value) {
    std::transform(value.begin(), value.end(), value.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return value;
}

bool ends_with(const std::string& text, const std::string& suffix) {
    return text.size() >= suffix.size() &&
           text.compare(text.size() - suffix.size(), suffix.size(), suffix) == 0;
}

std::string file_name(const std::string& path) {
    return path.substr(path.find_last_of('/') + 1);
}

std::string repo_relative(const fs::path& path, const fs::path& repo_dir) {
    std::error_code ec;
    const fs::path rel = path.lexically_relative(repo_dir);
    const fs::path named =
        (ec || rel.empty() || rel.begin()->string().rfind("..", 0) == 0) ? path.filename()
                                                                        : rel;
    std::string text = utils::path_to_utf8(named);
    std::replace(text.begin(), text.end(), '\\', '/');
    return text;
}

bool inside_variant_folder(const std::string& name, const std::string& variant) {
    const size_t slash = name.find_last_of('/');
    if (slash == std::string::npos) return false;
    const std::string dir = name.substr(0, slash);
    return dir == variant || ends_with(dir, "/" + variant);
}

bool claims_whole_repo(const std::string& variant) {
    return variant.empty() || variant == "*";
}

// A download marker reduced to what identifies the checkpoint it belongs to: bare
// file name, no .partial, no shard index, no extension.
std::string marker_key(std::string name) {
    std::replace(name.begin(), name.end(), '\\', '/');
    const size_t slash = name.find_last_of('/');
    if (slash != std::string::npos) name = name.substr(slash + 1);
    if (ends_with(name, ".partial")) name.erase(name.size() - strlen(".partial"));
    std::string base;
    int total = 0;
    int index = 0;
    if (is_gguf_shard_filename(name, &base, &total, &index)) name = base;
    const size_t dot = name.find_last_of('.');
    if (dot != std::string::npos) name = name.substr(0, dot);
    return name;
}

// Whether an unfinished file is the download of `variant`. A variant may be a bare
// quantization, which is only a token inside the file name, or a repo-relative path,
// which the snapshot revision sits in front of.
bool pending_matches_variant(const std::string& name, const std::string& variant) {
    if (variant.empty()) return false;
    const std::string n = lower(name);
    const std::string v = lower(variant);
    if (n == v) return true;
    if (ends_with(n, "/" + v)) return true;
    if (inside_variant_folder(n, v)) return true;
    if (v.find('/') != std::string::npos) return false;
    const std::string key = marker_key(v);
    if (marker_key(n) == key) return true;
    const std::string token = lower(gguf_quant_token(file_name(n)));
    return !token.empty() && token == key;
}

struct ManifestFacts {
    bool readable = false;
    std::string owner;
    std::vector<std::string> files;
};

ManifestFacts read_manifest(const fs::path& path) {
    ManifestFacts facts;
    std::ifstream in(path, std::ios::binary);
    if (!in) return facts;
    const json doc = json::parse(in, nullptr, /*allow_exceptions=*/false);
    if (doc.is_discarded() || !doc.is_object()) return facts;
    facts.readable = true;
    if (doc.contains("model_name") && doc["model_name"].is_string()) {
        facts.owner = doc["model_name"].get<std::string>();
    }
    if (doc.contains("files") && doc["files"].is_array()) {
        for (const auto& entry : doc["files"]) {
            if (entry.is_string()) {
                facts.files.push_back(entry.get<std::string>());
            } else if (entry.is_object() && entry.contains("name") &&
                       entry["name"].is_string()) {
                facts.files.push_back(entry["name"].get<std::string>());
            }
        }
    }
    return facts;
}

// An interrupted download leaves .partial files and the manifest that counts them;
// a manifest on its own is still a live download.
struct DownloadMarkers {
    std::vector<fs::path> partials;
    std::vector<fs::path> manifests;
};

DownloadMarkers collect_download_markers(const fs::path& repo_dir) {
    DownloadMarkers markers;
    std::error_code ec;
    for (const auto& entry : fs::recursive_directory_iterator(repo_dir, safe_dir_options, ec)) {
        if (ec) break;
        const std::string name = entry.path().filename().string();
        if (name == ".download_manifest.json") {
            markers.manifests.push_back(entry.path());
        } else if (entry.path().extension() == ".partial") {
            markers.partials.push_back(entry.path());
        }
    }
    return markers;
}

std::vector<std::string> own_download_files(const fs::path& repo_dir,
                                            const std::string& model_name) {
    std::vector<std::string> files;
    std::error_code ec;
    for (const auto& entry : fs::recursive_directory_iterator(repo_dir, safe_dir_options, ec)) {
        if (ec) break;
        if (entry.path().filename() != ".download_manifest.json") continue;
        const ManifestFacts manifest = read_manifest(entry.path());
        if (manifest.owner != model_name) continue;
        files.insert(files.end(), manifest.files.begin(), manifest.files.end());
    }
    return files;
}

// Another model in the same registry source still reads this repository.
bool repo_shared(const std::string& repo_id, const std::string& registry_source,
                 const std::string& exclude_model, const KnownModels& all_models) {
    for (const auto& [name, info] : all_models) {
        if (name == exclude_model || !info.source.empty()) continue;
        if (registry_source_of(info) != registry_source) continue;
        for (const auto& [type, checkpoint] : info.checkpoints) {
            (void)type;
            if (repo_id_from_checkpoint(checkpoint) == repo_id) return true;
        }
    }
    return false;
}

}  // namespace

std::string repo_id_to_cache_dir_name(const std::string& repo_id,
                                      const std::string& registry_source) {
    return registry_repo_cache_dir_name(repo_id, parse_remote_registry_source(registry_source));
}

ModelArtifactStore::ModelArtifactStore(Hooks hooks) : hooks_(std::move(hooks)) {}

std::string ModelArtifactStore::root() const {
    return hooks_.cache_root ? hooks_.cache_root() : std::string();
}

std::string ModelArtifactStore::resolve_path(const ModelInfo& info, const std::string& type,
                                             const std::string& checkpoint) const {
    // Collections are virtual entries with no direct checkpoint to resolve.
    if (is_model_collection_recipe(info.recipe)) {
        return "";
    }

    // Local-path models use the checkpoint as-is (absolute path to a file).
    if (info.source == local_origin::path) {
        return checkpoint;
    }

    const std::string cache = root();

    // Local uploads: the checkpoint is a path relative to the cache root. Joined
    // rather than concatenated, so a row naming an absolute path resolves to that
    // path and the delete proof can see it is not ours to remove.
    if (info.source == local_origin::upload) {
        std::string normalized = checkpoint;
        std::replace(normalized.begin(), normalized.end(), '\\', '/');
        return utils::path_to_utf8(utils::path_from_utf8(cache) / utils::path_from_utf8(normalized));
    }

    return resolve_path_in(info, type, checkpoint, cache);
}

std::string ModelArtifactStore::resolve_path_in(const ModelInfo& info, const std::string& type,
                                                const std::string& checkpoint,
                                                const std::string& cache_root) const {
    // The backend's ops find the artifact within its repo cache dir: a .gguf file,
    // a genai_config.json directory, a .bin, and so on.
    backends::CheckpointResolveContext ctx;
    ctx.hf_cache = cache_root;
    ctx.repo_id = repo_id_from_checkpoint(checkpoint);
    ctx.main_repo_id = repo_id_from_checkpoint(info.checkpoint("main"));
    ctx.variant = variant_from_checkpoint(checkpoint);
    ctx.registry_source = registry_source_of(info);
    ctx.model_cache_path = cache_root + "/" +
        backends::hf_cache::repo_id_to_cache_dir_name(ctx.repo_id, ctx.registry_source);
    ctx.type = type;
    ctx.checkpoint = checkpoint;

    return backends::ops_for(info.recipe)->resolve_checkpoint_path(info, ctx);
}

// The same three checks every ArtifactSource::present() applies, asked of the path this
// store resolved. Asking a source instead would derive the location a second time from
// provenance, and the two derivations part company wherever the store knows something the
// provenance rules do not — see adopt_extra_cache and collect_registered_shards.
bool ModelArtifactStore::complete(const ModelInfo& info) const {
    for (const auto& [type, checkpoint] : info.checkpoints) {
        (void)checkpoint;
        // Optionality is the backend's single rule, read through the same predicate the
        // resolver uses when it sets ArtifactRef::required.
        if (acquired_lazily(info, type)) continue;

        const Presence presence = checkpoint_bytes_present(
            info.resolved_path(type),
            [recipe = info.recipe](const std::string& path) {
                return backends::ops_for(recipe)->validate_checkpoint_file(path);
            });
        if (presence.complete) continue;

        // Bytes that are there and refused are worth a line; a model simply not
        // fetched yet is not.
        if (!presence.path.empty()) {
            LOG(WARNING, kLog) << presence.reason << "; marking model as not downloaded: "
                               << presence.path << std::endl;
        }
        return false;
    }
    return true;
}

bool ModelArtifactStore::path_complete(const std::string& path_str) {
    return checkpoint_bytes_present(path_str).complete;
}

std::uint64_t ModelArtifactStore::size_bytes(const fs::path& path) {
    std::error_code ec;
    if (!safe_exists(path)) {
        return 0;
    }

    if (!safe_is_directory(path)) {
        auto size = fs::file_size(path, ec);
        return ec ? 0 : size;
    }

    std::uint64_t total = 0;
    for (const auto& entry : fs::recursive_directory_iterator(path, safe_dir_options, ec)) {
        if (ec) {
            ec.clear();
            break;
        }
        if (!entry.is_regular_file(ec)) {
            ec.clear();
            continue;
        }

        auto size = fs::file_size(entry.path(), ec);
        if (!ec) {
            total += size;
        } else {
            ec.clear();
        }
    }
    return total;
}

std::vector<ModelFileInfo> ModelArtifactStore::list_files(const ModelInfo& info) {
    std::vector<ModelFileInfo> files;
    files.reserve(info.resolved_paths.size());

    const auto has_parent_reference = [](const fs::path& path) {
        return std::find(path.begin(), path.end(), fs::path("..")) != path.end();
    };
    const auto has_unresolved_parent_reference = [&](const fs::path& path) {
#ifdef _WIN32
        // Win32 normalizes ordinary paths before lookup, but not extended-length paths.
        if (path.native().compare(0, 4, L"\\\\?\\") != 0) return false;
#endif
        fs::path prefix;
        for (const auto& component : path) {
            if (component == fs::path("..") && !prefix.empty() &&
                !safe_is_directory(prefix)) {
                return true;
            }
            prefix /= component;
        }
        return false;
    };
    const auto display_path = [&](const fs::path& path) {
        fs::path result = has_parent_reference(path) ? path : path.lexically_normal();
        if (!result.has_filename() && result != result.root_path()) result = result.parent_path();
        return result;
    };
    const auto identity_path = [&](const fs::path& path) {
        if (has_unresolved_parent_reference(path)) return path;

        std::error_code ec;
        fs::path result = fs::weakly_canonical(path, ec);
        if (ec) {
            LOG(WARNING, kLog) << "Failed to resolve model file identity for '"
                               << utils::path_to_utf8(path) << "': " << ec.message() << std::endl;
            return path;
        }
        return result;
    };
    std::map<fs::path, std::string> explicit_roles;
    for (const auto& [role, resolved_path] : info.resolved_paths) {
        if (!resolved_path.empty()) {
            explicit_roles.emplace(identity_path(utils::path_from_utf8(resolved_path)), role);
        }
    }
    std::set<fs::path> listed_paths;
    for (const auto& [role, resolved_path] : info.resolved_paths) {
        if (resolved_path.empty()) {
            continue;
        }

        const fs::path checkpoint_path = utils::path_from_utf8(resolved_path);
        auto checkpoint_files = has_unresolved_parent_reference(checkpoint_path)
                                    ? std::vector<std::string>{resolved_path}
                                    : gguf_files(resolved_path);
        std::sort(checkpoint_files.begin(), checkpoint_files.end());
        for (const auto& file_path : checkpoint_files) {
            const fs::path path = utils::path_from_utf8(file_path);
            const fs::path key = identity_path(path);
            if (!listed_paths.insert(key).second) continue;
            const fs::path metadata_path = display_path(path);
            const bool path_exists = !has_unresolved_parent_reference(path) && safe_exists(path);
            const auto explicit_role = explicit_roles.find(key);

            ModelFileInfo file;
            file.name = utils::path_to_utf8(metadata_path.filename());
            file.path = utils::path_to_utf8(metadata_path);
            file.role = explicit_role != explicit_roles.end() ? explicit_role->second : role;
            file.exists = path_exists;
            file.size_bytes = path_exists ? size_bytes(path) : 0;
            files.push_back(std::move(file));
        }
    }

    return files;
}

// A checkpoint whose source cannot be classified counts as lemond's, which is the
// safe direction: removal then has to prove the bytes sit in the managed cache.
ModelArtifactStore::Ownership ModelArtifactStore::ownership_of(const ModelInfo& info) const {
    Ownership ownership;
    for (const auto& [type, checkpoint] : info.checkpoints) {
        (void)checkpoint;

        // It is beside the file it was built for, which this pass does remove.
        if (acquired_lazily(info, type)) continue;

        Deletion::Kind kind = Deletion::Kind::CacheDir;
        try {
            kind = hooks_.source_for(info, type)->deletion().kind;
        } catch (const std::exception&) {
            kind = Deletion::Kind::CacheDir;
        }

        if (kind == Deletion::Kind::Delegate) {
            ownership.delegated_recipe = info.recipe;
        } else if (kind == Deletion::Kind::CacheDir) {
            ownership.cache_dir.push_back(type);
        }
    }
    return ownership;
}

static bool collect_registered_shards(const fs::path& resolved, const fs::path& repo_root,
                                      std::set<fs::path>& owned_paths);

namespace {

// The unfinished downloads of one repository, split into this model's own and
// somebody else's. A manifest's recorded name settles what a file name cannot, and
// reaches no further than the files that manifest lists.
struct PendingOwnership {
    std::vector<fs::path> ours;
    bool foreign = false;
};

PendingOwnership classify_pending(const fs::path& repo_dir, const std::string& variant,
                                  const std::string& model_name,
                                  const std::vector<std::string>& sibling_variants,
                                  bool unattributed_is_mine) {
    const auto claimed_by_sibling = [&sibling_variants](const std::string& name) {
        for (const auto& other : sibling_variants) {
            if (pending_matches_variant(name, other)) return true;
        }
        return false;
    };

    const DownloadMarkers markers = collect_download_markers(repo_dir);

    std::vector<ManifestFacts> manifests;
    manifests.reserve(markers.manifests.size());
    bool named_for_us = false;
    for (const fs::path& path : markers.manifests) {
        ManifestFacts facts = read_manifest(path);
        named_for_us = named_for_us || facts.owner == model_name;
        manifests.push_back(std::move(facts));
    }

    std::vector<std::string> ours_listed;
    std::vector<std::string> others_listed;
    for (const auto& manifest : manifests) {
        if (manifest.owner.empty()) continue;
        std::vector<std::string>& into =
            manifest.owner == model_name ? ours_listed : others_listed;
        into.insert(into.end(), manifest.files.begin(), manifest.files.end());
    }
    const auto listed_in = [](const std::vector<std::string>& listed,
                              const std::string& name) {
        return std::any_of(listed.begin(), listed.end(), [&name](const std::string& file) {
            return pending_matches_variant(name, file);
        });
    };

    PendingOwnership out;
    for (const fs::path& partial : markers.partials) {
        std::string target = repo_relative(partial, repo_dir);
        target.erase(target.size() - strlen(".partial"));
        const bool ours_partial =
            !listed_in(others_listed, target) &&
            (listed_in(ours_listed, target) ||
             (unattributed_is_mine && !claimed_by_sibling(target)) ||
             (pending_matches_variant(target, variant) &&
              (named_for_us || !claimed_by_sibling(target))));
        if (ours_partial) {
            out.ours.push_back(partial);
        } else {
            out.foreign = true;
        }
    }

    for (size_t i = 0; i < markers.manifests.size(); ++i) {
        const ManifestFacts& manifest = manifests[i];
        const bool ours_manifest =
            manifest.readable &&
            (manifest.owner == model_name ||
             (!manifest.files.empty() &&
              !std::any_of(manifest.files.begin(), manifest.files.end(), claimed_by_sibling) &&
              (unattributed_is_mine ||
               std::any_of(manifest.files.begin(), manifest.files.end(),
                           [&variant](const std::string& name) {
                               return pending_matches_variant(name, variant);
                           }))));
        if (ours_manifest) {
            out.ours.push_back(markers.manifests[i]);
        } else {
            out.foreign = true;
        }
    }
    return out;
}

}  // namespace

namespace {

// Revisions, blobs and the cache's own dotfiles are not one model's bytes.
// Lexical: a snapshot entry linking into blobs/ is still the model's own file.
bool is_repo_plumbing(const fs::path& path, const fs::path& repo_dir) {
    if (!path_inside_lexically(path, repo_dir)) return true;
    const std::string first = path.lexically_relative(repo_dir).begin()->string();
    if (first == "refs" || first == "blobs") return true;
    return path.filename().string().find('.') == 0;
}

bool snapshot_holds_unclaimed_file(const fs::path& repo_dir, const std::string& variant,
                                   const std::vector<std::string>& own_files) {
    if (claims_whole_repo(variant)) return false;

    const fs::path snapshots = repo_dir / "snapshots";
    if (!safe_exists(snapshots)) return false;

    std::error_code ec;
    for (const auto& entry : fs::recursive_directory_iterator(snapshots, safe_dir_options, ec)) {
        if (ec) return true;
        std::error_code file_ec;
        if (!entry.is_regular_file(file_ec) || file_ec) continue;
        const fs::path& path = entry.path();
        if (path.filename() == ".download_manifest.json" || path.extension() == ".partial") {
            continue;
        }
        if (is_repo_plumbing(path, repo_dir)) continue;

        const std::string rel = repo_relative(path, snapshots);
        if (pending_matches_variant(rel, variant)) continue;
        const bool explained =
            std::any_of(own_files.begin(), own_files.end(), [&rel](const std::string& own) {
                return pending_matches_variant(rel, own);
            });
        if (explained) continue;
        return true;
    }
    return false;
}

}  // namespace

namespace {

// Which other rows have bytes at stake in one repository. A row that only names a
// repository claims nothing: the file it resolves to is usually here because the
// model being deleted put it here. Deletion rule 2 in model-management.md states
// what earns a claim.
struct RepositoryClaims {
    std::set<fs::path> occupied;        // bytes a claimant reads here
    std::vector<std::string> variants;  // what a claimant would fetch here
};

std::vector<fs::path> repository_files(const fs::path& repo_dir) {
    std::vector<fs::path> files;
    if (!safe_exists(repo_dir)) return files;

    std::error_code ec;
    for (const auto& entry : fs::recursive_directory_iterator(repo_dir, safe_dir_options, ec)) {
        if (ec) break;
        if (!entry.is_regular_file(ec) || ec) continue;
        const fs::path& path = entry.path();
        if (is_repo_plumbing(path, repo_dir) || path.extension() == ".partial") continue;
        files.push_back(path.lexically_normal());
    }
    return files;
}

bool any_variant_matches(const std::vector<std::string>& variants, const std::string& name) {
    return std::any_of(variants.begin(), variants.end(), [&name](const std::string& variant) {
        return pending_matches_variant(name, variant);
    });
}

RepositoryClaims claims_in_repo(const ModelInfo& victim, const std::string& repo,
                                const std::string& registry_source, const fs::path& repo_dir,
                                const std::set<fs::path>& victim_named,
                                const KnownModels& all_models,
                                const std::function<void(ModelInfo&)>& resolve) {
    RepositoryClaims claims;

    const DownloadMarkers markers = collect_download_markers(repo_dir);
    std::vector<ManifestFacts> manifests;
    std::vector<std::string> resumed;
    bool markers_uncertain = false;
    for (const fs::path& path : markers.manifests) {
        ManifestFacts facts = read_manifest(path);
        markers_uncertain = markers_uncertain || !facts.readable;
        resumed.insert(resumed.end(), facts.files.begin(), facts.files.end());
        manifests.push_back(std::move(facts));
    }
    for (const fs::path& partial : markers.partials) {
        std::string target = repo_relative(partial, repo_dir);
        target.erase(target.size() - strlen(".partial"));
        resumed.push_back(target);
    }

    const std::vector<fs::path> files = repository_files(repo_dir);

    for (const auto& [name, other] : all_models) {
        if (name == victim.model_name || !other.source.empty()) continue;
        if (registry_source_of(other) != registry_source) continue;

        std::vector<std::string> variants;
        for (const auto& [type, checkpoint] : other.checkpoints) {
            (void)type;
            if (repo_id_from_checkpoint(checkpoint) == repo)
                variants.push_back(variant_from_checkpoint(checkpoint));
        }
        if (variants.empty()) continue;

        std::set<fs::path> needs;
        std::set<fs::path> own;
        ModelInfo fresh = other;
        resolve(fresh);
        for (const auto& [type, checkpoint] : other.checkpoints) {
            if (repo_id_from_checkpoint(checkpoint) != repo) continue;
            const std::string path = fresh.resolved_path(type);
            if (path.empty() || !safe_exists(path)) continue;
            std::set<fs::path> here;
            collect_registered_shards(utils::path_from_utf8(path), repo_dir, here);
            for (const fs::path& found : here) {
                if (!path_inside(found, repo_dir)) continue;
                needs.insert(found);
                if (!victim_named.count(found)) own.insert(found);
            }
        }

        // Resolution misses a file in a snapshot no manifest has committed, and a
        // repository with no refs/main resolves to nothing at all.
        for (const fs::path& file : files) {
            if (victim_named.count(file) || needs.count(file)) continue;
            if (any_variant_matches(variants, repo_relative(file, repo_dir))) own.insert(file);
        }

        if (own.empty() && !other.downloaded) {
            bool named_for_them = markers_uncertain;
            bool named_for_anyone = markers_uncertain;
            for (const auto& manifest : manifests) {
                if (manifest.owner.empty()) continue;
                named_for_anyone = true;
                named_for_them = named_for_them || manifest.owner == other.model_name;
            }
            const bool awaited =
                named_for_them ||
                (!named_for_anyone &&
                 std::any_of(resumed.begin(), resumed.end(),
                             [&variants](const std::string& target) {
                                 return any_variant_matches(variants, target);
                             }));
            if (!awaited) continue;
        }

        claims.occupied.insert(needs.begin(), needs.end());
        claims.occupied.insert(own.begin(), own.end());
        claims.variants.insert(claims.variants.end(), variants.begin(), variants.end());
    }
    return claims;
}

bool claims_cover(const std::set<fs::path>& occupied, const fs::path& path) {
    return std::any_of(occupied.begin(), occupied.end(),
                       [&path](const fs::path& claim) {
                           return path_inside_lexically(path, claim);
                       });
}

std::set<fs::path> paths_named_in(const ModelInfo& resolved, const std::string& repo,
                                  const fs::path& repo_dir) {
    std::set<fs::path> named;
    for (const auto& [type, checkpoint] : resolved.checkpoints) {
        (void)type;
        if (repo_id_from_checkpoint(checkpoint) != repo) continue;
        const std::string path = resolved.resolved_path(type);
        if (path.empty()) continue;
        collect_registered_shards(utils::path_from_utf8(path), repo_dir, named);
    }
    std::set<fs::path> normalized;
    for (const fs::path& path : named) normalized.insert(path.lexically_normal());
    return normalized;
}

}  // namespace

DeleteReport ModelArtifactStore::delete_artifacts(const ModelInfo& info,
                                                  const KnownModels& all_models) const {
    DeleteReport report;
    const Ownership ownership = ownership_of(info);

    // A backend that fetched its own weights removes them; lemond held only the
    // registration. The backend keys its files by checkpoint alone, so another row
    // naming the same one reads the same files.
    if (!ownership.delegated_recipe.empty()) {
        const bool shared =
            std::any_of(all_models.begin(), all_models.end(), [&info](const auto& entry) {
                const auto& [name, other] = entry;
                return name != info.model_name && other.downloaded &&
                       other.recipe == info.recipe && other.checkpoint() == info.checkpoint();
            });
        if (shared) {
            LOG(INFO, kLog) << "Keeping " << info.checkpoint()
                            << ", another registered model uses the same checkpoint" << std::endl;
        } else {
            backends::ops_for(ownership.delegated_recipe)->remove_self_managed_model(info);
        }
        report.delegated = true;
        return report;
    }

    // Another application can fill a shared repository at any moment, so the delete
    // resolves again rather than trusting the cached answer.
    ModelInfo current = info;
    resolve_all(current);

    // A download that never resolved can still leave resumable .partial files and
    // a manifest behind.
    const backends::BackendOps* ops = backends::ops_for(info.recipe);
    if (current.resolved_path().empty()) {
        report.cleaned_partial_download = cleanup_incomplete_download(
            current, all_models, ops->external_copies(current, root()));
        ops->forget_external_copies(info, root());
        return report;
    }

    // Nothing lemond wrote: imported bytes stay where their owner put them, and an
    // incomplete copy in a registry cache has nothing to remove.
    if (ownership.cache_dir.empty()) {
        return report;
    }

    const fs::path managed_root = utils::path_from_utf8(root());

    // A copy the backend reads in place is its owner's to keep; the delete only
    // stops reading it.
    const std::vector<std::string> external = ops->external_copies(current, root());
    const auto is_external = [&external](const std::string& path) {
        return std::find(external.begin(), external.end(), path) != external.end();
    };
    // extra_models_dir may overlap models_dir, so a repository directory can hold
    // such a copy, and removing the directory would take the copy with it.
    const auto holds_external = [&external](const fs::path& dir) {
        return std::any_of(external.begin(), external.end(), [&dir](const std::string& path) {
            return path_inside(utils::path_from_utf8(path), dir);
        });
    };

    // A registered model is refused here, before anything is removed: the error the
    // caller gets has to mean a server that did nothing.
    bool outside = false;
    for (const std::string& type : ownership.cache_dir) {
        const std::string resolved = current.resolved_path(type);
        if (!resolved.empty() && !is_external(resolved) &&
            !path_inside(utils::path_from_utf8(resolved), managed_root)) {
            outside = true;
        }
    }
    if (outside && !is_user_model_name(info.model_name)) {
        report.outside_managed_cache = true;
        return report;
    }

    for (const std::string& type : ownership.cache_dir) {
        const std::string checkpoint = info.checkpoint(type);
        const std::string resolved_str = current.resolved_path(type);
        if (resolved_str.empty() || is_external(resolved_str)) continue;
        const fs::path resolved = utils::path_from_utf8(resolved_str);

        if (!path_inside(resolved, managed_root)) {
            report.outside_managed_cache = true;
            continue;
        }

        if (info.source == local_origin::upload) {
            remove_path_or_throw(resolved, "uploaded copy");
            cleanup_empty_parents(resolved, managed_root);
            continue;
        }

        const std::string registry_source = registry_source_of(info);
        const std::string repo = repo_id_from_checkpoint(checkpoint);
        if (repo.empty()) {
            throw std::runtime_error("Cannot delete a registered model with an invalid checkpoint.");
        }
        const fs::path repo_dir = managed_root /
            backends::hf_cache::repo_id_to_cache_dir_name(repo, registry_source);

        const std::string variant = variant_from_checkpoint(checkpoint);
        const std::set<fs::path> mine = paths_named_in(current, repo, repo_dir);
        const RepositoryClaims claims = claims_in_repo(info, repo, registry_source, repo_dir,
                                                      mine, all_models,
                                                      [this](ModelInfo& row) {
                                                          resolve_all(row);
                                                      });

        // An auxiliary checkpoint is a dependency: while another model reads the
        // same file it stays. A main checkpoint is this model's own identity, so a
        // repository shared with other models still loses just its variant.
        if (type != "main" && claims_cover(claims.occupied, resolved.lexically_normal())) {
            LOG(INFO, kLog) << "Keeping " << checkpoint
                            << ", another downloaded model reads the same checkpoint"
                            << std::endl;
            continue;
        }

        const PendingOwnership pending =
            classify_pending(repo_dir, variant, info.model_name, claims.variants,
                             /*unattributed_is_mine=*/false);

        if (claims.occupied.empty() && !pending.foreign && !holds_external(repo_dir)) {
            if (safe_exists(repo_dir)) {
                LOG(INFO, kLog) << "Removing repository cache: " << utils::path_to_utf8(repo_dir)
                                << std::endl;
                std::error_code ec;
                fs::remove_all(repo_dir, ec);
                if (ec) {
                    throw std::runtime_error("Failed to remove repository cache '" +
                                             utils::path_to_utf8(repo_dir) + "': " + ec.message());
                }
            }
            continue;
        }

        LOG(INFO, kLog) << "Repository " << repo
                        << " still holds other models' bytes, removing only this model's"
                        << std::endl;

        std::set<fs::path> ours;
        if (safe_is_directory(resolved)) {
            // A checkpoint that resolves to a folder — a directory checkpoint, or a
            // repository with no refs/main — never takes the folder with it.
            std::error_code ec;
            for (const auto& entry :
                 fs::recursive_directory_iterator(resolved, safe_dir_options, ec)) {
                if (ec) break;
                if (!entry.is_regular_file(ec) || ec) continue;
                const fs::path& path = entry.path();
                if (is_repo_plumbing(path, repo_dir) || path.extension() == ".partial") continue;
                ours.insert(path);
            }
        } else {
            collect_registered_shards(resolved, repo_dir, ours);
        }

        for (const fs::path& path : ours) {
            if (claims_cover(claims.occupied, path.lexically_normal()) || !safe_exists(path) ||
                is_external(utils::path_to_utf8(path))) {
                continue;
            }
            cleanup_orphaned_blobs_under(path, repo_dir);
            remove_path_or_throw(path, "variant path");
            cleanup_empty_parents(path, repo_dir);
        }
        for (const fs::path& path : pending.ours) {
            if (!safe_exists(path)) continue;
            remove_file_or_throw(path, "incomplete model download partial");
            cleanup_empty_parents(path, repo_dir);
        }
    }

    // A model served from elsewhere can still have left its own bytes here; refusing
    // to follow it out of the managed cache is not a refusal to clean the cache.
    // A copy read in place leaves nothing resolved here to remove, but a cancelled
    // update of the rest can have left its partial files.
    if (outside || !external.empty()) {
        report.cleaned_partial_download =
            cleanup_incomplete_download(current, all_models, external);
    }
    ops->forget_external_copies(info, root());

    return report;
}

// Whatever a cancelled download left behind.
bool ModelArtifactStore::cleanup_incomplete_download(const ModelInfo& info,
                                                     const KnownModels& all_models,
                                                     const std::vector<std::string>& keep) const {
    const std::string main_checkpoint = info.checkpoint("main");
    const std::string main_repo = repo_id_from_checkpoint(main_checkpoint);
    if (main_repo.empty()) {
        return false;
    }

    const fs::path managed_root = utils::path_from_utf8(root());
    const std::string registry_source = registry_source_of(info);
    const fs::path repo_dir = managed_root /
        backends::hf_cache::repo_id_to_cache_dir_name(main_repo, registry_source);
    if (!safe_exists(repo_dir)) {
        return false;
    }

    const std::set<fs::path> mine = paths_named_in(info, main_repo, repo_dir);
    const RepositoryClaims claims = claims_in_repo(info, main_repo, registry_source, repo_dir,
                                                   mine, all_models,
                                                   [this](ModelInfo& row) {
                                                       resolve_all(row);
                                                   });
    const std::string variant = variant_from_checkpoint(main_checkpoint);
    const bool alone_here =
        !repo_shared(main_repo, registry_source, info.model_name, all_models);
    PendingOwnership pending =
        classify_pending(repo_dir, variant, info.model_name, claims.variants,
                         /*unattributed_is_mine=*/alone_here && claims_whole_repo(variant));

    if (snapshot_holds_unclaimed_file(repo_dir, variant,
                                      own_download_files(repo_dir, info.model_name))) {
        pending.foreign = true;
    }
    if (std::any_of(keep.begin(), keep.end(), [&repo_dir](const std::string& path) {
            return path_inside(utils::path_from_utf8(path), repo_dir);
        })) {
        pending.foreign = true;
    }

    if (!pending.foreign) {
        LOG(INFO, kLog) << "Removing incomplete model cache: " << utils::path_to_utf8(repo_dir)
                        << std::endl;
        std::error_code ec;
        fs::remove_all(repo_dir, ec);
        if (ec) {
            throw std::runtime_error("Failed to remove incomplete model cache '" +
                                     utils::path_to_utf8(repo_dir) + "': " + ec.message());
        }
        return true;
    }

    bool removed_any = false;
    for (const fs::path& path : pending.ours) {
        if (!safe_exists(path)) continue;
        LOG(INFO, kLog) << "Removing leftover of an interrupted download: "
                        << utils::path_to_utf8(path) << std::endl;
        if (path.extension() == ".partial") {
            remove_file_or_throw(path, "incomplete model download partial");
        } else {
            remove_file_or_throw(path, "stale download manifest");
        }
        cleanup_empty_parents(path, repo_dir);
        removed_any = true;
    }
    return removed_any;
}

CleanupReport ModelArtifactStore::cleanup_orphaned_cache(const KnownModels& all_models,
                                                         bool dry_run) const {
    CleanupReport report;
    const std::string cache = root();

    // Multi-repo models can leave a checkpoint's file inside the main repository's
    // cache instead of its own.
    for (const auto& [name, info] : all_models) {
        if (info.checkpoints.size() <= 1) continue;

        const std::string main_repo = repo_id_from_checkpoint(info.checkpoint("main"));
        const fs::path main_cache = utils::path_from_utf8(
            cache + "/" + backends::hf_cache::repo_id_to_cache_dir_name(main_repo,
                                                                        registry_source_of(info)));
        if (!safe_exists(main_cache)) continue;

        for (const auto& [type, checkpoint] : info.checkpoints) {
            // A sibling copy in the main repository is where it belongs.
            if (type == "main" || lands_beside_main(info, type)) continue;

            const std::string cp_repo = repo_id_from_checkpoint(checkpoint);
            if (cp_repo == main_repo) continue;  // Same repository, no orphan possible.

            const std::string variant = variant_from_checkpoint(checkpoint);
            if (variant.empty()) continue;

            std::error_code ec;
            for (const auto& entry : fs::recursive_directory_iterator(main_cache, safe_dir_options, ec)) {
                if (ec) break;
                if (!entry.is_regular_file()) continue;

                const std::string filename = entry.path().filename().string();
                const bool matches = (filename == variant) ||
                    (variant.find('/') != std::string::npos &&
                     utils::path_to_utf8(entry.path()).find(variant) != std::string::npos);
                if (!matches) continue;

                std::error_code size_ec;
                const auto file_size = fs::file_size(entry.path(), size_ec);
                OrphanedFile orphan;
                orphan.model = name;
                orphan.type = type;
                orphan.belongs_to = cp_repo;
                orphan.path = utils::path_to_utf8(entry.path());
                orphan.size = size_ec ? 0 : file_size;
                report.orphaned.push_back(std::move(orphan));
                report.total_bytes += orphan.size;

                if (!dry_run) {
                    LOG(INFO, kLog) << "Removing orphaned file: " << orphan.path << std::endl;
                    fs::remove(entry.path());
                }
                break;  // Found the orphan for this checkpoint.
            }
        }
    }

    return report;
}

std::string ModelArtifactStore::active_snapshot_ref(const fs::path& repo_cache_dir) const {
    return read_active_snapshot_ref(repo_cache_dir);
}

fs::path ModelArtifactStore::active_snapshot_path(const fs::path& repo_cache_dir) const {
    return read_active_snapshot_path(repo_cache_dir);
}

void ModelArtifactStore::write_active_snapshot(const fs::path& repo_cache_dir,
                                               const std::string& commit_hash) const {
    write_active_snapshot_ref(repo_cache_dir, commit_hash);
}

void ModelArtifactStore::remove_unused_snapshot(const fs::path& repo_cache_dir,
                                                const std::string& snapshot_dir,
                                                const std::string& active_ref) const {
    models::remove_unused_snapshot(repo_cache_dir, snapshot_dir, active_ref);
}

// A shard is unusable without its siblings, so a family is kept or removed whole.
static std::vector<fs::path> with_shard_family(const fs::path& file) {
    std::vector<fs::path> family{file};
    std::string base;
    int total = 0;
    if (!is_gguf_shard_filename(file.filename().string(), &base, &total)) return family;
    std::error_code ec;
    for (const auto& entry : fs::directory_iterator(file.parent_path(), safe_dir_options, ec)) {
        if (ec) break;
        const fs::path sibling = entry.path().lexically_normal();
        if (sibling != file && same_shard_family(sibling.filename().string(), base, total)) {
            family.push_back(sibling);
        }
    }
    return family;
}

SupersededReport ModelArtifactStore::remove_superseded_files(
    const std::vector<fs::path>& replaced, const KnownModels& all_models) const {
    SupersededReport report;

    std::vector<fs::path> roots{utils::path_from_utf8(root())};
    if (hooks_.extra_models_dir != nullptr) {
        const std::string extra = hooks_.extra_models_dir();
        if (!extra.empty()) roots.push_back(utils::path_from_utf8(extra));
    }

    // <root>/<repo>/snapshots/<id>/...: the repository directory, or empty when the
    // file lies anywhere else.
    const auto repo_dir_of = [&roots](const fs::path& file) -> fs::path {
        for (fs::path dir = file.parent_path(); dir.has_relative_path(); dir = dir.parent_path()) {
            if (dir.parent_path().filename() != "snapshots") continue;
            const fs::path repo = dir.parent_path().parent_path();
            std::error_code ec;
            for (const auto& root : roots) {
                if (fs::equivalent(repo.parent_path(), root, ec)) return repo;
            }
            return {};
        }
        return {};
    };

    struct Candidate {
        fs::path file;
        fs::path repo_dir;
    };
    std::vector<Candidate> candidates;
    std::set<fs::path> seen;
    std::set<std::string> repo_dir_names;
    for (const auto& path : replaced) {
        if (path.empty() || !safe_exists(path)) continue;
        const fs::path normal = path.lexically_normal();
        std::vector<fs::path> files;
        if (safe_is_directory(normal)) {
            // A directory checkpoint: what the new version dropped or renamed is only
            // found by walking the old directory.
            std::error_code ec;
            for (auto it = fs::recursive_directory_iterator(normal, safe_dir_options, ec);
                 !ec && it != fs::recursive_directory_iterator(); it.increment(ec)) {
                std::error_code type_ec;
                if (it->is_symlink(type_ec) || it->is_regular_file(type_ec)) {
                    files.push_back(it->path().lexically_normal());
                }
            }
        } else {
            files = with_shard_family(normal);
        }
        for (const auto& file : files) {
            const fs::path repo_dir = repo_dir_of(file);
            if (repo_dir.empty() || safe_is_directory(file) || !seen.insert(file).second) continue;
            // The active snapshot is the version in use: a model's companion files
            // there (config, tokenizer) are claimed by no checkpoint path, so only
            // a superseded snapshot may be cleaned. No refs/main, no proof either way.
            const std::string active = active_snapshot_ref(repo_dir);
            const fs::path relative = file.lexically_relative(repo_dir / "snapshots");
            if (active.empty() || relative.empty() ||
                *relative.begin() == utils::path_from_utf8(active)) {
                continue;
            }
            candidates.push_back({file, repo_dir});
            repo_dir_names.insert(repo_dir.filename().string());
        }
    }
    if (candidates.empty()) return report;

    const auto location_of = [](const fs::path& path) {
        std::error_code ec;
        const fs::path parent = fs::weakly_canonical(path.parent_path(), ec);
        return ec ? path.lexically_normal() : (parent / path.filename()).lexically_normal();
    };

    std::set<fs::path> in_use_hops;
    const auto record_hops = [&](fs::path path) {
        for (int hop = 0; hop < 40; ++hop) {
            const fs::path here = location_of(path);
            in_use_hops.insert(here);
            std::error_code ec;
            if (!fs::is_symlink(here, ec) || ec) return;
            const fs::path target = fs::read_symlink(here, ec);
            if (ec) return;
            path = target.is_absolute() ? target : here.parent_path() / target;
        }
    };

    // Where every model finds its bytes now. A model sharing one of these
    // repositories is resolved again, since refs/main has just moved under it.
    std::set<fs::path> in_use_files;
    std::vector<fs::path> in_use_dirs;
    for (const auto& [name, model] : all_models) {
        (void)name;
        ModelInfo current = model;
        bool shares_repo = false;
        for (const auto& [type, checkpoint] : current.checkpoints) {
            (void)type;
            const std::string repo = repo_id_from_checkpoint(checkpoint);
            if (!repo.empty() &&
                repo_dir_names.count(backends::hf_cache::repo_id_to_cache_dir_name(
                    repo, registry_source_of(current)))) {
                shares_repo = true;
                break;
            }
        }
        // A model the hardware filter hides was never resolved; it still has bytes.
        if ((shares_repo && current.source.empty()) || current.resolved_paths.empty()) {
            resolve_all(current);
        }
        for (const auto& [type, resolved] : current.resolved_paths) {
            (void)type;
            if (resolved.empty()) continue;
            const fs::path path = utils::path_from_utf8(resolved).lexically_normal();
            if (safe_is_directory(path)) {
                in_use_dirs.push_back(path);
                std::error_code ec;
                const fs::path real = fs::weakly_canonical(path, ec);
                if (!ec) in_use_dirs.push_back(real);
                continue;
            }
            for (const auto& file : with_shard_family(path)) {
                in_use_files.insert(file);
                record_hops(file);
            }
        }
    }

    for (const auto& candidate : candidates) {
        const fs::path location = location_of(candidate.file);
        const bool in_use =
            in_use_files.count(candidate.file) != 0 || in_use_hops.count(location) != 0 ||
            std::any_of(in_use_dirs.begin(), in_use_dirs.end(), [&](const fs::path& dir) {
                return path_inside_lexically(candidate.file, dir) ||
                       path_inside_lexically(location, dir);
            });
        if (in_use) {
            ++report.kept_in_use;
            continue;
        }

        std::error_code ec;
        fs::path blob;
        if (fs::is_symlink(candidate.file, ec)) {
            blob = fs::canonical(candidate.file, ec);
            if (ec) blob.clear();
        }
        // A link frees nothing itself; its bytes count only if its blob goes too.
        const std::uintmax_t size = fs::file_size(candidate.file, ec);
        std::uint64_t bytes = ec ? 0 : static_cast<std::uint64_t>(size);
        // Another name for the same bytes, such as the next snapshot's link, keeps
        // them on disk.
        const fs::path& bytes_at = blob.empty() ? candidate.file : blob;
        if (fs::hard_link_count(bytes_at, ec) > 1 && !ec) bytes = 0;

        ec.clear();
        fs::remove(candidate.file, ec);
        if (ec) {
            ++report.failed;
            LOG(WARNING, kLog) << "Could not remove the previous version's "
                               << utils::path_to_utf8(candidate.file) << " (" << ec.message()
                               << "); it stays until the model is updated or deleted again"
                               << std::endl;
            continue;
        }
        if (!blob.empty() && (in_use_hops.count(location_of(blob)) != 0 ||
                              !remove_blob_if_unreferenced(blob, candidate.repo_dir, {}))) {
            bytes = 0;
        }
        cleanup_empty_parents(candidate.file, candidate.repo_dir / "snapshots");
        ++report.removed;
        report.bytes += bytes;
    }
    return report;
}

std::string ModelArtifactStore::processed_snapshot_id(const fs::path& repo_cache_dir,
                                                      const ModelInfo& info) const {
    return models::processed_snapshot_id(repo_cache_dir, info);
}

void ModelArtifactStore::record_processed_model(const fs::path& repo_cache_dir,
                                                const ModelInfo& info,
                                                const Provenance& provenance,
                                                const std::string& checkpoint_type) const {
    models::record_processed_model(repo_cache_dir, info, provenance, checkpoint_type);
}

// Resolve the complete family of a registered sharded GGUF. A first shard
// alone is not a usable model, and its remaining shards must not be discovered
// as an unrelated extra.* model. Other quantizations remain independent.
static bool collect_registered_shards(const fs::path& resolved, const fs::path& repo_root,
                                      std::set<fs::path>& owned_paths) {
    const fs::path file = resolved.lexically_normal();
    std::string base;
    int total = 0;
    if (!is_gguf_shard_filename(file.filename().string(), &base, &total)) {
        owned_paths.insert(file);
        return true;
    }

    std::set<int> indices;
    bool complete = true;
    std::error_code ec;
    for (const auto& entry : fs::directory_iterator(file.parent_path(), safe_dir_options, ec)) {
        if (ec) return false;
        const std::string filename = entry.path().filename().string();
        if (!same_shard_family(filename, base, total)) continue;

        int index = 0;
        is_gguf_shard_filename(filename, nullptr, nullptr, &index);
        if (!entry.is_regular_file(ec) || ec ||
            !path_inside(entry.path(), repo_root)) {
            return false;
        }
        owned_paths.insert(entry.path().lexically_normal());
        const std::string path = utils::path_to_utf8(entry.path());
        if (!models::ModelArtifactStore::path_complete(path) ||
            !backends::ops_for("llamacpp")->validate_checkpoint_file(path).empty()) {
            complete = false;  // Still scan remaining siblings for discovery exclusion.
        }
        indices.insert(index);
    }
    return !ec && complete && indices.size() == static_cast<size_t>(total);
}

// Only a complete cache reclaims a registered identity; loose GGUFs stay extra.*.
bool ModelArtifactStore::adopt_extra_cache(ModelInfo& info,
                                           std::set<fs::path>* registered_paths) const {
    const std::string extra_dir =
        hooks_.extra_models_dir != nullptr ? hooks_.extra_models_dir() : std::string();
    if (extra_dir.empty() || !info.source.empty() ||
        is_model_collection_recipe(info.recipe)) return false;

    const fs::path root = utils::path_from_utf8(extra_dir);
    const std::string repo = repo_id_from_checkpoint(info.checkpoint("main"));
    if (repo.empty()) return false;
    const fs::path main_repo = root /
        backends::hf_cache::repo_id_to_cache_dir_name(repo, registry_source_of(info));
    if (!safe_is_directory(main_repo) || !path_inside(main_repo, root)) {
        return false;
    }

    ModelInfo candidate = info;
    candidate.source = local_origin::extra_models_dir;
    std::set<fs::path> matched_paths;
    const bool all_complete = [&]() -> bool {
        try {
            // Main first: a later role may invalidate the registration, and the
            // shard rule below still needs the main family to have been matched.
            for (bool main_pass : {true, false}) {
                for (const auto& [type, checkpoint] : info.checkpoints) {
                    if (acquired_lazily(info, type) || (type == "main") != main_pass) continue;
                    const std::string checkpoint_repo = repo_id_from_checkpoint(checkpoint);
                    if (checkpoint_repo.empty()) return false;
                    const fs::path expected_repo = root /
                        backends::hf_cache::repo_id_to_cache_dir_name(checkpoint_repo, registry_source_of(info));
                    candidate.resolved_paths[type] =
                        resolve_path_in(info, type, checkpoint, extra_dir);
                    const std::string& resolved = candidate.resolved_paths[type];
                    if (info.recipe == "llamacpp" && type == "main" &&
                        (safe_is_directory(utils::path_from_utf8(resolved)) ||
                         !gguf_reader_detail::ends_with_ignore_case(resolved, ".gguf"))) {
                        return false;
                    }
                    // Reject escaped refs/main entries and symlinks, including redirects
                    // into a *different* repository under the same extra models root.
                    const fs::path resolved_path = utils::path_from_utf8(resolved);
                    const bool own_repo = path_inside(expected_repo, root) &&
                        path_inside(resolved_path, expected_repo);
                    const bool legacy_main_repo = type != "main" &&
                        path_inside(resolved_path, main_repo);
                    if (resolved.empty() || (!own_repo && !legacy_main_repo) ||
                        !collect_registered_shards(resolved_path,
                            own_repo ? expected_repo : main_repo, matched_paths)) {
                        return false;
                    }
                }
            }
            return complete(candidate);
        } catch (const std::exception&) {
            return false;  // An optional directory must never break catalog discovery.
        }
    }();

    if (registered_paths) {
        for (const auto& path : matched_paths) {
            // A partial family stays excluded — see collect_registered_shards.
            if (all_complete || is_gguf_shard_filename(path.filename().string(), nullptr)) {
                registered_paths->insert(path);
            }
        }
    }
    if (!all_complete) return false;
    info.resolved_paths = std::move(candidate.resolved_paths);
    return true;
}

fs::path ModelArtifactStore::repo_cache_dir(const ModelInfo& info, const std::string& repo_id,
                                            const std::string& cache_dir_name) const {
    const fs::path managed = utils::path_from_utf8(root()) / cache_dir_name;
    const std::string extra_dir =
        hooks_.extra_models_dir != nullptr ? hooks_.extra_models_dir() : std::string();
    if (extra_dir.empty() || !info.source.empty() || repo_id.empty()) return managed;

    // Compared against the repository directory, not the extra root: the root may
    // contain the managed cache, and a managed copy must not read as adopted.
    const fs::path extra_root = utils::path_from_utf8(extra_dir);
    const fs::path extra_repo = extra_root / cache_dir_name;
    const std::string main_repo = repo_id_from_checkpoint(info.checkpoint("main"));
    const fs::path extra_main_repo = main_repo.empty() ? fs::path() :
        extra_root / backends::hf_cache::repo_id_to_cache_dir_name(main_repo, registry_source_of(info));
    for (const auto& [type, checkpoint] : info.checkpoints) {
        if (repo_id_from_checkpoint(checkpoint) != repo_id) continue;
        const fs::path resolved = utils::path_from_utf8(info.resolved_path(type));
        if (resolved.empty()) continue;
        if (resolved.parent_path() == managed / "snapshots") return managed;
        if (path_inside(resolved, extra_repo) ||
            (type != "main" && !extra_main_repo.empty() && path_inside(resolved, extra_main_repo))) {
            return extra_repo;
        }
    }
    return managed;
}

backends::DownloadPolicy ModelArtifactStore::download_policy(const ModelInfo& info) const {
    backends::BackendOpsContext ctx;
    ctx.artifacts = this;
    return backends::ops_for(info.recipe)->plan_download(info, ctx);
}

void ModelArtifactStore::resolve_all(ModelInfo& info) const {
    for (const auto& [type, checkpoint] : info.checkpoints) {
        info.resolved_paths[type] = resolve_path(info, type, checkpoint);
    }

    // The managed cache wins: a model with a complete copy of its own never looks
    // at the extra directory.
    if (download_policy(info) == backends::DownloadPolicy::Repository && !complete(info)) {
        adopt_extra_cache(info);
    }
}

// Replace the static registry size with the aggregate on-disk size once the
// files exist. The inventory expands shard families and counts shared paths once.
void ModelArtifactStore::refresh_on_disk_size(ModelInfo& info) {
    uintmax_t total_size = 0;
    for (const auto& file : list_files(info)) {
        total_size += file.size_bytes;
    }
    if (total_size == 0) {
        return;
    }
    double file_size_gb = static_cast<double>(total_size) / (1024.0 * 1024.0 * 1024.0);
    if (file_size_gb < 1.0) {
        info.size = std::round(file_size_gb * 1000) / 1000;
    } else if (file_size_gb < 10.0) {
        info.size = std::round(file_size_gb * 100) / 100;
    } else {
        info.size = std::round(file_size_gb * 10) / 10;
    }
}

}  // namespace models

}  // namespace lemon
