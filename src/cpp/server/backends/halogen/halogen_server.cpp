#include "lemon/backends/halogen/halogen_server.h"

#include "lemon/backend_manager.h"
#include "lemon/backends/backend_ops.h"
#include "lemon/backends/backend_utils.h"
#include "lemon/backends/halogen/halogen.h"
#include "lemon/backends/hf_cache_util.h"
#include "lemon/model_manager.h"
#include "lemon/models/artifact_ref.h"
#include "lemon/models/artifact_store.h"
#include "lemon/models/fetchable_repository.h"
#include "lemon/models/registry_types.h"
#include "lemon/runtime_config.h"
#include "lemon/system_info.h"
#include "lemon/utils/container_manager.h"
#include "lemon/utils/http_client.h"
#include "lemon/utils/json_utils.h"
#include "lemon/utils/path_utils.h"
#include "lemon/utils/safe_fs.h"

#include <lemon/utils/aixlog.hpp>

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <map>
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

// Registering a 62 GiB checkpoint with the GPU is bounded by storage
// bandwidth, not by anything global_timeout describes, so it gets its own
// floor; a larger global_timeout still raises it.
constexpr long kStartupTimeoutSeconds = 1800;

bool complete_file(const fs::path& path) {
    std::error_code ec;
    return fs::is_regular_file(path, ec) &&
           models::ModelArtifactStore::path_complete(utils::path_to_utf8(path));
}

// Verified local-dir copies, per model, beside the model's repository cache in
// models_dir: {"models": {name: {"dir": ..., "files": {variant: {size, mtime}}}}}.
constexpr const char* kLocalDirRecord = ".lemonade_local_dir.json";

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

// Line two of the .metadata `hf download --local-dir` writes: the file's LFS
// sha256, or its git blob id, as the Hub lists it.
std::string hf_local_dir_etag(const fs::path& dir, const fs::path& variant) {
    std::ifstream in(dir / ".cache" / "huggingface" / "download" /
                     utils::path_from_utf8(utils::path_to_utf8(variant) + ".metadata"));
    std::string commit, etag;
    if (!std::getline(in, commit) || !std::getline(in, etag)) return "";
    etag.erase(etag.find_last_not_of(" \t\r\n") + 1);
    std::transform(etag.begin(), etag.end(), etag.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return etag;
}

json read_local_dir_record(const fs::path& repo_cache) {
    const fs::path path = repo_cache / kLocalDirRecord;
    if (repo_cache.empty() || !utils::safe_exists(path)) return json::object();
    try {
        json record = utils::JsonUtils::load_from_file(utils::path_to_utf8(path));
        if (record.is_object() && record.contains("models") && record["models"].is_object()) {
            return record;
        }
    } catch (const std::exception&) {
        // An unreadable record verifies nothing; the next pull rewrites it.
    }
    return json::object();
}

void write_local_dir_entry(const fs::path& repo_cache, const std::string& model_name,
                           const json& entry) {
    json record = read_local_dir_record(repo_cache);
    if (!record.contains("models")) record["models"] = json::object();
    if (entry.is_null()) {
        record["models"].erase(model_name);
    } else {
        record["models"][model_name] = entry;
    }
    const fs::path path = repo_cache / kLocalDirRecord;
    std::error_code ec;
    if (record["models"].empty()) {
        fs::remove(path, ec);
        return;
    }
    fs::create_directories(repo_cache, ec);
    utils::JsonUtils::save_to_file(record, utils::path_to_utf8(path));
}

// The copy a pull verified, as long as each file of the set is still the one
// verified: same size and modification time.
fs::path recorded_copy(const ModelInfo& info, const fs::path& repo_cache, const std::string& type) {
    const json record = read_local_dir_record(repo_cache);
    const auto model = record.find("models");
    if (model == record.end()) return {};
    const auto entry = model->find(info.model_name);
    if (entry == model->end() || !entry->is_object() || !entry->contains("dir") ||
        !(*entry)["dir"].is_string() || !entry->contains("files")) {
        return {};
    }
    const fs::path dir = utils::path_from_utf8((*entry)["dir"].get<std::string>());
    const json& files = (*entry)["files"];
    for (const std::string& sibling : sibling_types(info, type)) {
        const fs::path variant = main_repo_variant(info, info.checkpoint(sibling));
        if (variant.empty()) return {};
        const auto file = files.find(variant.generic_string());
        if (file == files.end() || !file->is_object()) return {};
        const fs::path path = dir / variant;
        std::error_code ec;
        if (!complete_file(path) ||
            fs::file_size(path, ec) != file->value("size", std::uint64_t{0}) || ec ||
            mtime_of(path) != file->value("mtime", 0LL)) {
            return {};
        }
    }
    const fs::path variant = main_repo_variant(info, info.checkpoint(type));
    return variant.empty() ? fs::path{} : (dir / variant).lexically_normal();
}

struct VerifiedCopy {
    fs::path dir;
    std::vector<std::string> types;
};

// The folder under extra_models_dir (or extra_models_dir itself) whose files
// match the repository as the registry lists it now. A file proves itself by
// the hash `hf` recorded for it or, without one, by its size; a file of the same
// name from another repository or release does not match.
VerifiedCopy verify_local_copy(const ModelInfo& info, const models::RepoListing& listing) {
    VerifiedCopy best;
    const std::string extra = extra_models_root();
    if (extra.empty()) return best;

    std::map<std::string, const models::RegistryFile*> upstream;
    for (const auto& file : listing.files) {
        if (!file.directory) upstream[file.path] = &file;
    }

    const fs::path root = utils::path_from_utf8(extra);
    std::vector<fs::path> dirs{root};
    std::error_code ec;
    for (fs::directory_iterator it(root, utils::safe_dir_options, ec), end; !ec && it != end;
         it.increment(ec)) {
        std::error_code type_ec;
        if (it->is_directory(type_ec)) dirs.push_back(it->path());
    }
    std::sort(dirs.begin() + 1, dirs.end());

    for (const auto& dir : dirs) {
        std::set<std::string> matched;
        for (const auto& [type, checkpoint] : info.checkpoints) {
            const fs::path variant = main_repo_variant(info, checkpoint);
            if (variant.empty()) continue;
            const fs::path path = dir / variant;
            const auto listed = upstream.find(variant.generic_string());
            if (listed == upstream.end() || !complete_file(path)) continue;
            std::error_code size_ec;
            const std::uint64_t size = fs::file_size(path, size_ec);
            if (size_ec || (listed->second->size > 0 && size != listed->second->size)) continue;
            const std::string etag = hf_local_dir_etag(dir, variant);
            std::string hash = listed->second->hash;
            std::transform(hash.begin(), hash.end(), hash.begin(),
                           [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            if (!etag.empty() && !hash.empty() && etag != hash) continue;
            matched.insert(type);
        }
        std::vector<std::string> types;
        for (const std::string& type : matched) {
            const auto siblings = sibling_types(info, type);
            if (std::all_of(siblings.begin(), siblings.end(),
                            [&](const std::string& s) { return matched.count(s) != 0; })) {
                types.push_back(type);
            }
        }
        if (types.size() > best.types.size()) best = {dir, std::move(types)};
    }
    return best;
}

bool path_inside(const fs::path& path, const fs::path& root) {
    const fs::path relative = path.lexically_normal().lexically_relative(root.lexically_normal());
    return !relative.empty() && *relative.begin() != "..";
}

class HalogenOps : public BackendOps {
public:
    std::string resolve_checkpoint_path(const ModelInfo& info,
                                        const CheckpointResolveContext& ctx) const override {
        const std::string cached = BackendOps::resolve_checkpoint_path(info, ctx);
        if (!cached.empty() && models::ModelArtifactStore::path_complete(cached)) return cached;
        if (!info.source.empty()) return cached;
        const fs::path copy =
            recorded_copy(info, utils::path_from_utf8(ctx.model_cache_path), ctx.type);
        return copy.empty() ? cached : utils::path_to_utf8(copy);
    }

    // A pull reads what an `hf download --local-dir` copy holds where it is,
    // once the copy matches the repository, and fetches only the rest; a file
    // already complete in models_dir is updated there as usual.
    void download_model(const ModelInfo& info, bool do_not_upgrade,
                        DownloadProgressCallback progress,
                        const BackendOpsContext& ctx) const override {
        if (!info.source.empty() || ctx.fetch == nullptr || ctx.artifacts == nullptr ||
            extra_models_root().empty()) {
            BackendOps::download_model(info, do_not_upgrade, std::move(progress), ctx);
            return;
        }
        const std::string repo = models::repo_id_from_checkpoint(info.checkpoint("main"));
        models::ArtifactRef ref;
        ref.registry = ctx.fetch->download_source_for(info);
        ref.repo_id = repo;
        ref.checkpoint_type = "main";
        const auto repository = ctx.fetch->repository_for(ref);
        const models::RepoListing listing = repository->list(repo);

        const VerifiedCopy copy = verify_local_copy(info, listing);
        const std::string models_root = ctx.artifacts->root();
        const fs::path repo_cache = repo_cache_in(info, models_root);

        ModelInfo missing = info;
        missing.checkpoints.clear();
        missing.resolved_paths.clear();
        json files = json::object();
        for (const auto& [type, checkpoint] : info.checkpoints) {
            const std::string resolved = info.resolved_path(type);
            const bool managed = !resolved.empty() &&
                                 path_inside(utils::path_from_utf8(resolved),
                                             utils::path_from_utf8(models_root)) &&
                                 models::ModelArtifactStore::path_complete(resolved);
            const bool in_copy =
                std::find(copy.types.begin(), copy.types.end(), type) != copy.types.end();
            if (in_copy && !managed) {
                const fs::path path = copy.dir / main_repo_variant(info, checkpoint);
                std::error_code ec;
                files[main_repo_variant(info, checkpoint).generic_string()] = {
                    {"size", static_cast<std::uint64_t>(fs::file_size(path, ec))},
                    {"mtime", mtime_of(path)}};
                continue;
            }
            missing.checkpoints[type] = checkpoint;
            if (managed) missing.resolved_paths[type] = resolved;
        }

        if (files.empty()) {
            write_local_dir_entry(repo_cache, info.model_name, nullptr);
            BackendOps::download_model(info, do_not_upgrade, std::move(progress), ctx);
            return;
        }
        write_local_dir_entry(repo_cache, info.model_name,
                              {{"dir", utils::path_to_utf8(copy.dir)}, {"files", files}});
        LOG(INFO, "Halogen") << "Reusing " << files.size() << " of " << info.checkpoints.size()
                             << " files of " << info.model_name << " from "
                             << utils::path_to_utf8(copy.dir) << std::endl;

        if (!missing.checkpoints.empty()) {
            // The fetch plans the repository from its main checkpoint, and the copy
            // has that file, so a file it lacks stands in.
            if (missing.checkpoints.count("main") == 0) {
                const auto first = missing.checkpoints.begin();
                const std::string type = first->first;
                const std::string checkpoint = first->second;
                missing.checkpoints.erase(first);
                missing.checkpoints["main"] = checkpoint;
                const auto resolved = missing.resolved_paths.find(type);
                if (resolved != missing.resolved_paths.end()) {
                    missing.resolved_paths["main"] = resolved->second;
                    missing.resolved_paths.erase(type);
                }
            }
            BackendOps::download_model(missing, do_not_upgrade, std::move(progress), ctx);
        }

        // What this model processed is the whole selection at this revision, not
        // the stand-in the fetch planned with, so the update check settles.
        std::error_code ec;
        fs::create_directories(repo_cache, ec);
        const std::string revision =
            listing.revision.id.empty() ? listing.download_revision : listing.revision.id;
        ctx.artifacts->record_processed_model(
            repo_cache, info,
            models::Provenance{registry_source_of(info), repo, listing.download_revision,
                               ctx.artifacts->active_snapshot_ref(repo_cache), revision},
            "main");
    }

    std::vector<std::string> external_copies(const ModelInfo& info,
                                             const std::string& models_root) const override {
        std::vector<std::string> paths;
        const fs::path repo_cache = repo_cache_in(info, models_root);
        for (const auto& [type, checkpoint] : info.checkpoints) {
            (void)checkpoint;
            const fs::path copy = recorded_copy(info, repo_cache, type);
            if (!copy.empty()) paths.push_back(utils::path_to_utf8(copy));
        }
        return paths;
    }

    void forget_external_copies(const ModelInfo& info,
                                const std::string& models_root) const override {
        const fs::path repo_cache = repo_cache_in(info, models_root);
        if (repo_cache.empty()) return;
        write_local_dir_entry(repo_cache, info.model_name, nullptr);
        // A repository cache that only ever recorded the copy holds no bytes.
        std::error_code ec;
        if (!fs::exists(repo_cache / "snapshots", ec) && !fs::exists(repo_cache / kLocalDirRecord, ec)) {
            fs::remove_all(repo_cache, ec);
        }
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
    port_ = choose_port();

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
                 (std::max)(kStartupTimeoutSeconds, utils::HttpClient::get_default_timeout()));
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
