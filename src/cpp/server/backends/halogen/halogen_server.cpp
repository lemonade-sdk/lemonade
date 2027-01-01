#include "lemon/backends/halogen/halogen_server.h"

#include "lemon/backend_manager.h"
#include "lemon/backends/backend_ops.h"
#include "lemon/backends/backend_utils.h"
#include "lemon/backends/halogen/halogen.h"
#include "lemon/backends/hf_cache_util.h"
#include "lemon/model_manager.h"
#include "lemon/models/artifact_ref.h"
#include "lemon/models/artifact_store.h"
#include "lemon/models/artifact_transfer.h"
#include "lemon/models/fetchable_repository.h"
#include "lemon/models/registry_id.h"
#include "lemon/models/registry_types.h"
#include "lemon/runtime_config.h"
#include "lemon/system_info.h"
#include "lemon/utils/container_manager.h"
#include "lemon/utils/http_client.h"
#include "lemon/utils/json_file.h"
#include "lemon/utils/path_utils.h"
#include "lemon/utils/safe_fs.h"

#include <lemon/utils/aixlog.hpp>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

namespace fs = std::filesystem;

namespace lemon {
namespace backends {

namespace {

constexpr const char* kBackend = "rocm";
constexpr int kNativeContext = 262144;

// Registering a 62 GiB checkpoint with the GPU can take longer than
// the generic backend startup deadline.
constexpr long kStartupTimeoutSeconds = 1800;

bool complete_file(const fs::path& path) {
    std::error_code ec;
    return fs::is_regular_file(path, ec) &&
           models::ModelArtifactStore::path_complete(utils::path_to_utf8(path));
}

// Folders under extra_models_dir that a pull verified, per model:
// {"models": {name: {"dir": ..., "files": {variant: {size, mtime}}}}}. It is kept
// in the cache directory, which no model's delete removes.
constexpr const char* kLocalDirRecord = "halogen_local_dirs.json";
std::mutex g_local_dir_record_mutex;

std::string extra_models_root() {
    try {
        if (const RuntimeConfig* config = RuntimeConfig::global()) {
            return config->extra_models_dir();
        }
    } catch (const std::exception&) {
        // A config without the key has no extra models directory.
    }
    return "";
}

fs::path repo_cache_in(const ModelInfo& info, const std::string& models_root) {
    const std::string repo = models::repo_id_from_checkpoint(info.checkpoint("main"));
    if (repo.empty() || models_root.empty()) return {};
    return utils::path_from_utf8(models_root) /
           utils::path_from_utf8(hf_cache::repo_id_to_cache_dir_name(
               repo, registry_source_of(info)));
}

// The file a checkpoint names inside the main repository, or empty for another
// repository or a path that would leave the folder.
fs::path main_repo_variant(const ModelInfo& info, const std::string& checkpoint) {
    if (models::repo_id_from_checkpoint(checkpoint) !=
        models::repo_id_from_checkpoint(info.checkpoint("main"))) {
        return {};
    }
    const fs::path variant = utils::path_from_utf8(models::variant_from_checkpoint(checkpoint));
    for (const auto& part : variant) {
        if (!utils::is_safe_path_component(utils::path_to_utf8(part))) return {};
    }
    return variant;
}

// Files under one subdirectory (tokenizer/) are read as a set: Halogen is
// handed the directory, so all of them must come from the same place.
std::vector<std::string> sibling_types(const ModelInfo& info, const std::string& type) {
    const fs::path variant = main_repo_variant(info, info.checkpoint(type));
    if (!variant.has_parent_path()) return {type};
    std::vector<std::string> siblings;
    for (const auto& [other_type, other] : info.checkpoints) {
        if (main_repo_variant(info, other).parent_path() == variant.parent_path()) {
            siblings.push_back(other_type);
        }
    }
    return siblings;
}

long long mtime_of(const fs::path& path) {
    std::error_code ec;
    const auto time = fs::last_write_time(path, ec);
    return ec ? 0 : static_cast<long long>(time.time_since_epoch().count());
}

std::string lowercase(std::string text) {
    std::transform(text.begin(), text.end(), text.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return text;
}

fs::path normalized_dir(const fs::path& dir) {
    fs::path path = dir.lexically_normal();
    if (!path.has_filename() && path.has_parent_path()) path = path.parent_path();
    return path;
}

fs::path comparable_dir(const fs::path& dir) {
    std::error_code ec;
    const fs::path real = fs::weakly_canonical(dir, ec);
    return normalized_dir(ec ? dir : real);
}

// By text, or, where the filesystem ignores case or follows a link, as the same
// folder on disk.
bool same_dir(const fs::path& a, const fs::path& b) {
    if (a == b) return true;
    std::error_code ec;
    return fs::equivalent(a, b, ec) && !ec;
}

// extra_models_dir may be models_dir itself, or lie inside one of its repository
// caches, and everything in a repository cache there is Lemonade's to delete
// with the model, so no folder in one is read as a user's copy. A folder
// anywhere else is read whatever its name.
bool inside_repo_cache(const fs::path& dir, const fs::path& models_root) {
    if (dir.empty() || models_root.empty()) return false;
    const fs::path root = comparable_dir(models_root);
    for (fs::path path = comparable_dir(dir); path.has_parent_path() && path != path.parent_path();
         path = path.parent_path()) {
        if (!same_dir(path.parent_path(), root)) continue;
        const std::string name = utils::path_to_utf8(path.filename());
        std::vector<std::string> prefixes = {"datasets--", "spaces--"};
        for (const auto& descriptor : models::all_registry_descriptors()) {
            if (!descriptor.cache_dir_prefix.empty()) {
                prefixes.push_back(descriptor.cache_dir_prefix);
            }
        }
        return std::any_of(prefixes.begin(), prefixes.end(), [&name](const std::string& prefix) {
            return name.rfind(prefix, 0) == 0;
        });
    }
    return false;
}

// extra_models_dir itself or a folder directly under it: where a pull looks.
bool local_dir_allowed(const fs::path& dir, const fs::path& extra_root,
                       const fs::path& models_root) {
    if (dir.empty() || extra_root.empty()) return false;
    const fs::path candidate = normalized_dir(dir);
    const fs::path root = normalized_dir(extra_root);
    return (same_dir(candidate, root) || same_dir(candidate.parent_path(), root)) &&
           !inside_repo_cache(candidate, models_root);
}

// The folders a pull looks in, in order: the one the last pull read, then
// extra_models_dir itself, then the folders under it.
std::vector<fs::path> candidate_dirs(const fs::path& extra_root, const fs::path& models_root,
                                     const fs::path& recorded_dir) {
    std::vector<fs::path> dirs;
    if (extra_root.empty()) return dirs;
    if (local_dir_allowed(recorded_dir, extra_root, models_root)) {
        dirs.push_back(normalized_dir(recorded_dir));
    }
    std::vector<fs::path> children;
    std::error_code ec;
    for (fs::directory_iterator it(extra_root, utils::safe_dir_options, ec), end;
         !ec && it != end; it.increment(ec)) {
        std::error_code type_ec;
        if (it->is_directory(type_ec)) children.push_back(normalized_dir(it->path()));
    }
    std::sort(children.begin(), children.end());
    children.insert(children.begin(), normalized_dir(extra_root));
    for (const auto& dir : children) {
        if (std::find(dirs.begin(), dirs.end(), dir) != dirs.end() ||
            inside_repo_cache(dir, models_root)) {
            continue;
        }
        dirs.push_back(dir);
    }
    return dirs;
}

void throw_if_cancelled(const utils::CancelToken& cancel) {
    if (cancel.cancelled()) throw models::TransferError("Download cancelled", true);
}

double unix_seconds(fs::file_time_type time) {
    const auto system = std::chrono::time_point_cast<std::chrono::system_clock::duration>(
        time - fs::file_time_type::clock::now() + std::chrono::system_clock::now());
    return std::chrono::duration<double>(system.time_since_epoch()).count();
}

// The hash `hf download --local-dir` recorded for the file: line two of its
// .metadata, the LFS sha256 or git blob id the Hub lists. Empty when there is
// none, or when the file is newer than the record (line three), which is how hf
// itself tells a file edited after the download.
std::string hf_local_dir_etag(const fs::path& dir, const fs::path& variant) {
    std::ifstream in(dir / ".cache" / "huggingface" / "download" /
                     utils::path_from_utf8(utils::path_to_utf8(variant) + ".metadata"));
    std::string commit, etag, timestamp;
    if (!std::getline(in, commit) || !std::getline(in, etag) || !std::getline(in, timestamp)) {
        return "";
    }
    double written = 0;
    try {
        written = std::stod(timestamp);
    } catch (const std::exception&) {
        return "";
    }
    std::error_code ec;
    const auto modified = fs::last_write_time(dir / variant, ec);
    if (ec || !std::isfinite(written) || unix_seconds(modified) - 1 > written) return "";
    etag.erase(etag.find_last_not_of(" \t\r\n") + 1);
    return lowercase(etag);
}

std::optional<halogen::FileObservation> observe(const fs::path& path) {
    if (!complete_file(path)) return std::nullopt;
    std::error_code ec;
    const std::uint64_t size = fs::file_size(path, ec);
    if (ec) return std::nullopt;
    return halogen::FileObservation{size, mtime_of(path)};
}

// The folder's file as it was while it proved to be the one the listing names:
// by the hash hf recorded while that record is current, else by hashing the
// file, else, when the registry lists no hash, by size. A file that changes
// while it is checked proves nothing.
std::optional<halogen::FileObservation> verify_listed(const fs::path& dir, const fs::path& variant,
                                                      const models::RegistryFile& listed,
                                                      const halogen::FileObservation* known,
                                                      const utils::CancelToken& cancel) {
    const fs::path path = dir / variant;
    if (listed.hash.empty() && listed.size == 0) return std::nullopt;
    auto before = observe(path);
    if (!before || (listed.size > 0 && before->size != listed.size)) return std::nullopt;
    bool ok = true;
    if (!listed.hash.empty()) {
        const std::string hash = lowercase(listed.hash);
        before->hash = hash;
        const std::string etag = hf_local_dir_etag(dir, variant);
        if (known != nullptr && known->size == before->size && known->mtime == before->mtime &&
            lowercase(known->hash) == hash) {
            return before;
        }
        if (!etag.empty()) {
            ok = etag == hash;
        } else {
            throw_if_cancelled(cancel);
            std::string algorithm = listed.hash_algorithm;
            if (algorithm.empty()) algorithm = hash.size() == 40 ? "git-sha1" : "sha256";
            LOG(INFO, "Halogen") << "Hashing " << utils::path_to_utf8(path)
                                 << ", which has no current hf download record" << std::endl;
            std::string error;
            try {
                ok = utils::HttpClient::verify_file_digest(utils::path_to_utf8(path), algorithm,
                                                           hash, error, cancel);
            } catch (const utils::HttpClientCancellationException&) {
                throw models::TransferError("Download cancelled", true);
            }
            if (!ok) {
                LOG(INFO, "Halogen") << utils::path_to_utf8(path)
                                     << " does not match the repository: " << error << std::endl;
            }
        }
    }
    const auto after = observe(path);
    if (!ok || !after || after->size != before->size || after->mtime != before->mtime) {
        return std::nullopt;
    }
    return before;
}

fs::path local_dir_record_path() {
    return utils::path_from_utf8(utils::get_cache_dir()) / kLocalDirRecord;
}

// Every resolve reads the record, so the parsed record is kept until the file
// changes. Guarded by g_local_dir_record_mutex.
struct CachedRecord {
    fs::path path;
    fs::file_time_type mtime{};
    std::uintmax_t size = 0;
    json record = json::object();
};
std::optional<CachedRecord> g_record_cache;

// The caller holds g_local_dir_record_mutex.
json read_local_dir_records() {
    const fs::path path = local_dir_record_path();
    std::error_code ec;
    const auto mtime = fs::last_write_time(path, ec);
    const std::uintmax_t size = ec ? 0 : fs::file_size(path, ec);
    if (ec) {
        g_record_cache.reset();
        return json::object();
    }
    if (g_record_cache && g_record_cache->path == path && g_record_cache->mtime == mtime &&
        g_record_cache->size == size) {
        return g_record_cache->record;
    }
    std::ifstream in(path);
    json record = json::parse(in, nullptr, /*allow_exceptions=*/false);
    if (!record.is_object() || !record.contains("models") || !record["models"].is_object()) {
        record = json::object();
    }
    g_record_cache = CachedRecord{path, mtime, size, record};
    return record;
}

json local_dir_entry(const std::string& model_name) {
    std::lock_guard<std::mutex> lock(g_local_dir_record_mutex);
    const json record = read_local_dir_records();
    const auto models = record.find("models");
    if (models == record.end()) return nullptr;
    const auto entry = models->find(model_name);
    if (entry == models->end() || !entry->is_object() || !entry->contains("dir") ||
        !(*entry)["dir"].is_string() || !entry->contains("files") ||
        !(*entry)["files"].is_object()) {
        return nullptr;
    }
    return *entry;
}

fs::path dir_of(const json& entry) {
    return entry.is_null() ? fs::path{} : utils::path_from_utf8(entry["dir"].get<std::string>());
}

// The caller holds g_local_dir_record_mutex.
void store_local_dir_entry(json record, const std::string& model_name, const json& entry) {
    // A write within the clock's resolution keeps the old time, so the cache
    // cannot tell; the next read parses again.
    g_record_cache.reset();
    if (!record.contains("models")) record["models"] = json::object();
    if (entry.is_null()) {
        record["models"].erase(model_name);
    } else {
        record["models"][model_name] = entry;
    }
    const fs::path path = local_dir_record_path();
    std::error_code ec;
    if (record["models"].empty()) {
        fs::remove(path, ec);
        if (ec) {
            throw std::runtime_error("Could not remove " + utils::path_to_utf8(path) + ": " +
                                     ec.message());
        }
        return;
    }
    fs::create_directories(path.parent_path(), ec);
    utils::save_json_atomic(utils::path_to_utf8(path), record);
}

void write_local_dir_entry(const std::string& model_name, const json& entry) {
    std::lock_guard<std::mutex> lock(g_local_dir_record_mutex);
    store_local_dir_entry(read_local_dir_records(), model_name, entry);
}

// Puts back what a failed pull replaced, unless a delete or another pull has
// written the entry since.
void restore_local_dir_entry(const std::string& model_name, const json& written,
                             const json& previous) {
    std::lock_guard<std::mutex> lock(g_local_dir_record_mutex);
    json record = read_local_dir_records();
    const auto models = record.find("models");
    if (models == record.end()) return;
    const auto current = models->find(model_name);
    if (current == models->end() || *current != written) return;
    store_local_dir_entry(std::move(record), model_name, previous);
}

// A record holds for the repository it was verified against, so a model
// registered again under the same name from another one is checked anew.
bool entry_for(const json& entry, const ModelInfo& info) {
    return !entry.is_null() &&
           entry.value("repo", "") == models::repo_id_from_checkpoint(info.checkpoint("main")) &&
           entry.value("source", "") == registry_source_of(info);
}

// The copy a pull verified, while its folder is still one a pull would look in
// and each file of the set is still the one verified: same size and
// modification time.
fs::path recorded_copy(const ModelInfo& info, const std::string& type,
                       const std::string& models_root) {
    const json entry = local_dir_entry(info.model_name);
    if (!entry_for(entry, info)) return {};
    const fs::path dir = dir_of(entry);
    if (!local_dir_allowed(dir, utils::path_from_utf8(extra_models_root()),
                           utils::path_from_utf8(models_root))) {
        return {};
    }
    const json& files = entry["files"];
    for (const std::string& sibling : sibling_types(info, type)) {
        const fs::path variant = main_repo_variant(info, info.checkpoint(sibling));
        if (variant.empty()) return {};
        const auto file = files.find(variant.generic_string());
        if (file == files.end() || !file->is_object()) return {};
        const auto now = observe(dir / variant);
        if (!now || now->size != file->value("size", std::uint64_t{0}) ||
            now->mtime != file->value("mtime", 0LL)) {
            return {};
        }
    }
    const fs::path variant = main_repo_variant(info, info.checkpoint(type));
    return variant.empty() ? fs::path{} : (dir / variant).lexically_normal();
}

// Set on the subset a pull fetches beside a verified copy, so the fetch reads the
// revision the copy was verified against instead of listing the repository again.

// Files of one tokenizer/ set found complete in models_dir, but in different
// snapshots, are no set Halogen can be handed.
bool one_directory(const std::vector<std::string>& paths) {
    for (const auto& path : paths) {
        if (utils::path_from_utf8(path).parent_path() !=
            utils::path_from_utf8(paths.front()).parent_path()) {
            return false;
        }
    }
    return true;
}

class HalogenOps : public BackendOps {
public:
    std::string resolve_checkpoint_path(const ModelInfo& info,
                                        const CheckpointResolveContext& ctx) const override {
        const std::string cached = BackendOps::resolve_checkpoint_path(info, ctx);
        if (!info.source.empty()) return cached;
        std::vector<std::string> managed;
        for (const std::string& sibling : sibling_types(info, ctx.type)) {
            std::string path = cached;
            if (sibling != ctx.type) {
                CheckpointResolveContext other = ctx;
                other.type = sibling;
                other.checkpoint = info.checkpoint(sibling);
                other.variant = models::variant_from_checkpoint(other.checkpoint);
                path = BackendOps::resolve_checkpoint_path(info, other);
            }
            if (path.empty() || !models::ModelArtifactStore::path_complete(path)) break;
            managed.push_back(path);
        }
        if (managed.size() == sibling_types(info, ctx.type).size() && one_directory(managed)) {
            return cached;
        }
        const fs::path copy = recorded_copy(info, ctx.type, ctx.hf_cache);
        return copy.empty() ? cached : utils::path_to_utf8(copy);
    }

    std::string checkpoint_revision(const ModelInfo& info, const std::string& type) const override {
        const auto pin = info.extras.find(models::kFetchRevision);
        if (pin == info.extras.end() || !pin->second.is_object() ||
            !pin->second.value("pinned", false) ||
            models::repo_id_from_checkpoint(info.checkpoint(type)) !=
                pin->second.value("repo", "")) {
            return "";
        }
        return pin->second.value("revision", "");
    }

    // A pull reads what an `hf download --local-dir` copy holds where it is,
    // once the copy matches the repository, and fetches only the rest; a file
    // already complete in models_dir is updated there as usual. The record of
    // the copy changes only once the fetch succeeds, so a failed or cancelled
    // update leaves the model reading what it read before.
    void download_model(const ModelInfo& info, bool do_not_upgrade,
                        DownloadProgressCallback progress,
                        const BackendOpsContext& ctx) const override {
        if (!info.source.empty() || ctx.fetch == nullptr || ctx.artifacts == nullptr) {
            BackendOps::download_model(info, do_not_upgrade, std::move(progress), ctx);
            return;
        }
        const json previous = local_dir_entry(info.model_name);
        const fs::path extra = utils::path_from_utf8(extra_models_root());
        const std::string models_root = ctx.artifacts->root();
        const bool recorded = entry_for(previous, info);
        const fs::path recorded_dir = recorded ? dir_of(previous) : fs::path{};
        // Only a folder that has the main file can be read, and that needs no
        // listing to see, so a pull with no copy lists the repository once.
        const fs::path main_variant = main_repo_variant(info, info.checkpoint("main"));
        const auto dirs =
            candidate_dirs(extra, utils::path_from_utf8(models_root), recorded_dir);
        if (main_variant.empty() ||
            std::none_of(dirs.begin(), dirs.end(), [&](const fs::path& dir) {
                return complete_file(dir / main_variant);
            })) {
            BackendOps::download_model(info, do_not_upgrade, std::move(progress), ctx);
            if (!previous.is_null()) write_local_dir_entry(info.model_name, nullptr);
            return;
        }

        const std::string repo = models::repo_id_from_checkpoint(info.checkpoint("main"));
        models::ArtifactRef ref;
        ref.registry = ctx.fetch->download_source_for(info);
        ref.repo_id = repo;
        ref.checkpoint_type = "main";
        const auto repository = ctx.fetch->repository_for(ref);
        const models::RepoListing listing = repository->list(repo);
        throw_if_cancelled(ctx.cancel);

        // A recorded copy can sit inside models_dir when extra_models_dir
        // overlaps it, so only a repository cache there counts as managed.
        std::set<std::string> managed_complete;
        for (const auto& [type, checkpoint] : info.checkpoints) {
            (void)checkpoint;
            const std::string resolved = info.resolved_path(type);
            if (!resolved.empty() &&
                inside_repo_cache(utils::path_from_utf8(resolved),
                                  utils::path_from_utf8(models_root)) &&
                models::ModelArtifactStore::path_complete(resolved)) {
                managed_complete.insert(type);
            }
        }
        for (const auto& [type, checkpoint] : info.checkpoints) {
            (void)checkpoint;
            const auto group = sibling_types(info, type);
            std::vector<std::string> paths;
            for (const auto& sibling : group) {
                if (managed_complete.count(sibling) != 0) paths.push_back(info.resolved_path(sibling));
            }
            if (paths.size() == group.size() && !one_directory(paths)) {
                for (const auto& sibling : group) managed_complete.erase(sibling);
            }
        }
        std::map<std::string, halogen::FileObservation> recorded_files;
        if (recorded) {
            for (const auto& [variant, file] : previous["files"].items()) {
                if (!file.is_object()) continue;
                recorded_files[variant] = {file.value("size", std::uint64_t{0}),
                                           file.value("mtime", 0LL), file.value("hash", "")};
            }
        }
        const halogen::LocalCopyPlan plan = halogen::plan_local_copy(
            info, listing, extra, utils::path_from_utf8(models_root), recorded_dir,
            managed_complete, recorded_files, ctx.cancel);

        if (plan.reused.empty()) {
            BackendOps::download_model(info, do_not_upgrade, std::move(progress), ctx);
            if (!previous.is_null()) write_local_dir_entry(info.model_name, nullptr);
            return;
        }

        json files = json::object();
        for (const std::string& type : plan.reused) {
            const halogen::FileObservation& seen = plan.observed.at(type);
            files[main_repo_variant(info, info.checkpoint(type)).generic_string()] = {
                {"size", seen.size}, {"mtime", seen.mtime}, {"hash", seen.hash}};
        }
        LOG(INFO, "Halogen") << "Reusing " << plan.reused.size() << " of "
                             << info.checkpoints.size() << " files of " << info.model_name
                             << " from " << utils::path_to_utf8(plan.dir) << std::endl;

        const std::string revision =
            listing.revision.id.empty() ? listing.download_revision : listing.revision.id;
        if (!plan.download.empty()) {
            // The fetch plans the whole model, leaves out what the copy has, and
            // fails before any byte moves if the repository is no longer at the
            // revision the copy was checked against.
            ModelInfo rest = info;
            rest.extras[models::kFetchSkipTypes] = plan.reused;
            rest.extras[models::kFetchRevision] = {
                {"repo", repo},
                {"revision", revision},
                {"pinned", listing.revision.pinned && !listing.revision.id.empty()}};
            BackendOps::download_model(rest, do_not_upgrade, std::move(progress), ctx);
        }
        throw_if_cancelled(ctx.cancel);

        const fs::path repo_cache = repo_cache_in(info, models_root);
        const json written = {{"dir", utils::path_to_utf8(plan.dir)},
                              {"repo", repo},
                              {"source", registry_source_of(info)},
                              {"files", files}};
        write_local_dir_entry(info.model_name, written);
        // What this model processed is the whole selection at this revision, so
        // the update check settles.
        try {
            std::error_code ec;
            fs::create_directories(repo_cache, ec);
            ctx.artifacts->record_processed_model(
                repo_cache, info,
                models::Provenance{registry_source_of(info), repo, listing.download_revision,
                                   ctx.artifacts->active_snapshot_ref(repo_cache), revision},
                "main");
        } catch (...) {
            try {
                restore_local_dir_entry(info.model_name, written, previous);
            } catch (const std::exception& e) {
                LOG(WARNING, "Halogen") << "Could not restore the previous record of "
                                        << info.model_name << ": " << e.what() << std::endl;
            }
            throw;
        }
    }

    std::vector<std::string> external_copies(const ModelInfo& info,
                                             const std::string& models_root) const override {
        std::vector<std::string> paths;
        for (const auto& [type, checkpoint] : info.checkpoints) {
            (void)checkpoint;
            const fs::path copy = recorded_copy(info, type, models_root);
            if (!copy.empty()) paths.push_back(utils::path_to_utf8(copy));
        }
        return paths;
    }

    void forget_external_copies(const ModelInfo& info,
                                const std::string& models_root) const override {
        if (local_dir_entry(info.model_name).is_null()) return;
        write_local_dir_entry(info.model_name, nullptr);
        // A repository cache that holds only what this model processed from the
        // copy holds no bytes. Anything else in it stays.
        const fs::path repo_cache = repo_cache_in(info, models_root);
        if (repo_cache.empty()) return;
        std::error_code ec;
        fs::directory_iterator it(repo_cache, utils::safe_dir_options, ec);
        if (ec) return;
        const fs::path provenance = repo_cache / ".lemonade_registry.json";
        for (const fs::directory_iterator end; it != end; it.increment(ec)) {
            if (ec || it->path() != provenance) return;
        }
        std::ifstream in(provenance);
        const json processed = json::parse(in, nullptr, /*allow_exceptions=*/false);
        if (processed.is_object() && processed.contains("processed_models") &&
            processed["processed_models"].is_object()) {
            for (const auto& [name, entry] : processed["processed_models"].items()) {
                (void)entry;
                if (name != info.model_name) return;
            }
        }
        in.close();
        fs::remove(provenance, ec);
        fs::remove(repo_cache, ec);
    }

    std::string validate_load(const ModelInfo& info) const override {
        // HALOGEN_TOKENIZER names the directory, not the individual files.
        const auto directory = fs::path(info.resolved_path("tokenizer")).parent_path();
        return validate_companion_directory(info, directory.string(),
                                            {"chat_template", "generation_config", "merges",
                                             "tokenizer_config", "vocab"});
    }

    void populate_metadata(ModelInfo& info, const BackendOpsContext& ctx) const override {
        (void)ctx;
        info.max_context_window = kNativeContext;
    }

    // Halogen sizes its KV pool itself and maps the checkpoint in place, so the
    // router's automatic context, which charges every .hgn file as resident
    // weights, would refuse loads that fit. An automatic ctx_size becomes the
    // native context before the router sees it.
    void resolve_runtime_options(const ModelInfo& info, RecipeOptions& options) const override {
        (void)info;
        const json ctx_size = options.get_option("ctx_size");
        if (!ctx_size.is_number_integer() || ctx_size.get<int>() <= 0) {
            options.set_option("ctx_size", kNativeContext);
        }
    }

    std::optional<utils::SetupFailure> check_container_host(
        const std::string& backend) const override {
        (void)backend;
        const std::string properties = kfd_gpu_properties("gfx1151");
        if (properties.empty()) return std::nullopt;
        return halogen::check_kfd_node(properties);
    }
};

std::map<std::string, unsigned long long> parse_kfd_properties(const std::string& properties) {
    std::map<std::string, unsigned long long> values;
    std::istringstream lines(properties);
    std::string key;
    unsigned long long value = 0;
    while (lines >> key >> value) {
        values[key] = value;
    }
    return values;
}

}  // namespace

namespace halogen {

LocalCopyPlan plan_local_copy(const ModelInfo& info, const models::RepoListing& listing,
                              const fs::path& extra_root, const fs::path& models_root,
                              const fs::path& recorded_dir,
                              const std::set<std::string>& managed_complete,
                              const std::map<std::string, FileObservation>& recorded_files,
                              const utils::CancelToken& cancel) {
    std::map<std::string, const models::RegistryFile*> upstream;
    for (const auto& file : listing.files) {
        if (!file.directory) upstream[file.path] = &file;
    }
    // Hashing a file can take minutes, so each answer is kept.
    std::map<std::pair<std::string, std::string>, std::optional<FileObservation>> verified;
    const auto check = [&](const fs::path& dir, const std::string& type) {
        const auto key = std::make_pair(utils::path_to_utf8(dir), type);
        const auto cached = verified.find(key);
        if (cached != verified.end()) return cached->second;
        const fs::path variant = main_repo_variant(info, info.checkpoint(type));
        const auto listed =
            variant.empty() ? upstream.end() : upstream.find(variant.generic_string());
        const FileObservation* known = nullptr;
        if (!recorded_dir.empty() && same_dir(dir, normalized_dir(recorded_dir))) {
            const auto entry = recorded_files.find(variant.generic_string());
            if (entry != recorded_files.end()) known = &entry->second;
        }
        std::optional<FileObservation> seen;
        if (listed != upstream.end()) {
            seen = verify_listed(dir, variant, *listed->second, known, cancel);
        }
        verified[key] = seen;
        return seen;
    };

    LocalCopyPlan plan;
    if (!extra_root.empty()) {
        const bool recorded = local_dir_allowed(recorded_dir, extra_root, models_root);
        // The main file names the model, and only a copy of this model has its
        // hash, so it picks the folder. When none matches, as after a release
        // that replaced it, the folder the last pull read still holds the rest.
        for (const auto& dir : candidate_dirs(extra_root, models_root, recorded_dir)) {
            if (check(dir, "main")) {
                plan.dir = dir;
                break;
            }
        }
        if (plan.dir.empty() && recorded) plan.dir = normalized_dir(recorded_dir);
    }

    std::set<std::string> placed;
    for (const auto& [type, checkpoint] : info.checkpoints) {
        (void)checkpoint;
        if (placed.count(type) != 0) continue;
        const std::vector<std::string> group = sibling_types(info, type);
        placed.insert(group.begin(), group.end());
        const bool managed = std::all_of(group.begin(), group.end(), [&](const std::string& s) {
            return managed_complete.count(s) != 0;
        });
        const bool from_copy =
            !managed && !plan.dir.empty() &&
            std::all_of(group.begin(), group.end(),
                        [&](const std::string& s) { return check(plan.dir, s).has_value(); });
        if (from_copy) {
            for (const auto& s : group) plan.observed[s] = *check(plan.dir, s);
        }
        auto& target = from_copy ? plan.reused : plan.download;
        target.insert(target.end(), group.begin(), group.end());
    }
    throw_if_cancelled(cancel);
    if (plan.reused.empty()) plan.dir.clear();
    return plan;
}

std::optional<utils::SetupFailure> check_kfd_node(const std::string& properties) {
    auto values = parse_kfd_properties(properties);
    if ((values["capability"] & 0x08000000ULL) == 0) {
        return utils::SetupFailure{
            "kernel_svm", "capability & 0x08000000 is 0",
            {"Install Linux 6.18.4 or newer, built with CONFIG_HSA_AMD_SVM"}, ""};
    }
    const bool reported = values.count("cwsr_size") && values.count("ctl_stack_size") &&
                          values.count("simd_count");
    if (!reported || values["cwsr_size"] !=
                         values["ctl_stack_size"] + (values["simd_count"] / 2) * 479232ULL) {
        return utils::SetupFailure{
            "kernel_cwsr", "cwsr_size is not ctl_stack_size + (simd_count / 2) * 479232",
            {"Install Linux 6.18.4 or newer"}, ""};
    }
    return std::nullopt;
}

}  // namespace halogen

HalogenServer::HalogenServer(const std::string& log_level, ModelManager* model_manager,
                             BackendManager* backend_manager)
    : WrappedServer("halogen", log_level, model_manager, backend_manager) {}

HalogenServer::~HalogenServer() {
    unload();
}

void HalogenServer::load(const std::string& model_name, const ModelInfo& model_info,
                         const RecipeOptions& options, bool do_not_upgrade) {
    (void)do_not_upgrade;  // install_backend() is a no-op once the pinned image is present
    backend_manager_->install_backend(halogen::descriptor.recipe, kBackend);

    const std::string checkpoint = model_info.resolved_path("main");
    if (checkpoint.empty() || !fs::exists(checkpoint)) {
        throw std::runtime_error("halogen: HGN checkpoint not found for model '" + model_name +
                                 "' (checkpoint: " + model_info.checkpoint() + ")");
    }

    const std::string lookup_table = model_info.resolved_path("lookup_table");
    const std::string tokenizer =
        fs::path(model_info.resolved_path("tokenizer")).parent_path().string();
    const std::string vision = model_info.resolved_path("vision_tower");
    // Halogen finds a draft head by its file name beside the checkpoint, and
    // each model file is mounted side by side under the same directory.
    const std::string draft = model_info.resolved_path("draft");

    const json ctx_option = options.get_option("ctx_size");
    const int ctx_size = ctx_option.is_number_integer() && ctx_option.get<int>() > 0
                             ? ctx_option.get<int>()
                             : kNativeContext;

    device_type_ = DEVICE_GPU;
    port_ = choose_port(halogen::descriptor.container_for(kBackend));

    ServerCommand command;
    command.model_files = {checkpoint, lookup_table, draft, tokenizer, vision};
    command.env = {
        {"HALOGEN_CHECKPOINT", checkpoint},
        {"HALOGEN_NGRAM_TABLE", lookup_table},
        {"HALOGEN_TOKENIZER", tokenizer},
    };
    if (!vision.empty()) {
        command.env.push_back({"HALOGEN_VISION_TOWER", vision});
    }
    command.env.insert(command.env.end(), {
        {"HALOGEN_API_PORT", std::to_string(port_)},
        {"HALOGEN_CTX", std::to_string(ctx_size)},
    });
    command.port = port_;
    command.ready_endpoint = "/health";

    LOG(INFO, "Halogen") << "Starting " << model_name << " on port " << port_ << std::endl;
    const bool inherit_output = (log_level_ == "info") || is_debug();
    start_server(std::make_unique<ContainerProcess>(
                     ProcessOutput{inherit_output, true}, halogen::descriptor.recipe, kBackend,
                     model_name, *halogen::descriptor.container_for(kBackend),
                     BackendUtils::get_backend_image(halogen::descriptor.recipe, kBackend)),
                 command,
                 kStartupTimeoutSeconds);
}

void HalogenServer::unload() {
    stop_server();
}

json HalogenServer::chat_completion(const json& request) {
    return forward_request("/v1/chat/completions", request);
}

json HalogenServer::completion(const json& request) {
    return forward_request("/v1/completions", request);
}

json HalogenServer::responses(const json& request) {
    return forward_request("/v1/responses", request);
}

namespace halogen {

std::unique_ptr<WrappedServer> create(const BackendContext& ctx) {
    return make_server<HalogenServer>(ctx);
}

const BackendSpec* spec() {
    static const BackendSpec kSpec(descriptor.recipe, descriptor.binary);
    return &kSpec;
}

const BackendOps* ops() {
    return single_ops<HalogenOps>();
}

}  // namespace halogen
}  // namespace backends
}  // namespace lemon
