#include "lemon/backends/halogen/halogen_server.h"

#include "lemon/backend_manager.h"
#include "lemon/backends/backend_ops.h"
#include "lemon/backends/backend_utils.h"
#include "lemon/backends/halogen/halogen.h"
#include "lemon/model_manager.h"
#include "lemon/models/artifact_ref.h"
#include "lemon/models/artifact_store.h"
#include "lemon/runtime_config.h"
#include "lemon/system_info.h"
#include "lemon/utils/container_manager.h"
#include "lemon/utils/http_client.h"
#include "lemon/utils/path_utils.h"
#include "lemon/utils/safe_fs.h"

#include <lemon/utils/aixlog.hpp>

#include <algorithm>
#include <filesystem>
#include <map>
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

fs::path local_dir_copy(const ModelInfo& info) {
    const std::string main = models::variant_from_checkpoint(info.checkpoint("main"));
    if (main.empty() || !info.source.empty()) return {};
    std::string extra;
    try {
        if (const RuntimeConfig* config = RuntimeConfig::global()) {
            extra = config->extra_models_dir();
        }
    } catch (const std::exception&) {
        // A config without the key has no extra models directory.
    }
    if (extra.empty()) return {};

    const fs::path root = utils::path_from_utf8(extra);
    std::vector<fs::path> dirs;
    std::error_code ec;
    for (fs::directory_iterator it(root, utils::safe_dir_options, ec), end; !ec && it != end;
         it.increment(ec)) {
        std::error_code type_ec;
        if (it->is_directory(type_ec)) dirs.push_back(it->path());
    }
    std::sort(dirs.begin(), dirs.end());
    dirs.insert(dirs.begin(), root);
    for (const auto& dir : dirs) {
        if (complete_file(dir / utils::path_from_utf8(main))) return dir;
    }
    return {};
}

fs::path local_dir_file(const ModelInfo& info, const fs::path& dir, const std::string& type) {
    if (dir.empty()) return {};
    const std::string repo = models::repo_id_from_checkpoint(info.checkpoint("main"));
    const auto variant_of = [&](const std::string& checkpoint) -> fs::path {
        if (models::repo_id_from_checkpoint(checkpoint) != repo) return {};
        const fs::path variant = utils::path_from_utf8(models::variant_from_checkpoint(checkpoint));
        for (const auto& part : variant) {
            if (!utils::is_safe_path_component(utils::path_to_utf8(part))) return {};
        }
        return variant;
    };
    const fs::path variant = variant_of(info.checkpoint(type));
    if (variant.empty() || !complete_file(dir / variant)) return {};
    if (variant.has_parent_path()) {
        for (const auto& [other_type, other] : info.checkpoints) {
            (void)other_type;
            const fs::path sibling = variant_of(other);
            if (sibling.parent_path() == variant.parent_path() && !complete_file(dir / sibling)) {
                return {};
            }
        }
    }
    return (dir / variant).lexically_normal();
}

class HalogenOps : public BackendOps {
public:
    std::string resolve_checkpoint_path(const ModelInfo& info,
                                        const CheckpointResolveContext& ctx) const override {
        const std::string cached = BackendOps::resolve_checkpoint_path(info, ctx);
        if (!cached.empty() && models::ModelArtifactStore::path_complete(cached)) return cached;
        const fs::path copy = local_dir_file(info, local_dir_copy(info), ctx.type);
        return copy.empty() ? cached : utils::path_to_utf8(copy);
    }

    // Files the operator's copy holds are read where they are; only the rest is
    // fetched, so a release that adds one file downloads that file.
    void download_model(const ModelInfo& info, bool do_not_upgrade,
                        DownloadProgressCallback progress,
                        const BackendOpsContext& ctx) const override {
        const fs::path dir = local_dir_copy(info);
        ModelInfo missing = info;
        missing.checkpoints.clear();
        missing.resolved_paths.clear();
        for (const auto& [type, checkpoint] : info.checkpoints) {
            if (local_dir_file(info, dir, type).empty()) missing.checkpoints[type] = checkpoint;
        }
        if (missing.checkpoints.size() == info.checkpoints.size()) {
            BackendOps::download_model(info, do_not_upgrade, std::move(progress), ctx);
            return;
        }
        LOG(INFO, "Halogen") << "Reusing " << info.checkpoints.size() - missing.checkpoints.size()
                             << " of " << info.checkpoints.size() << " files of "
                             << info.model_name << " from " << utils::path_to_utf8(dir)
                             << std::endl;
        if (missing.checkpoints.empty()) return;
        // The fetch plans the repository from its main checkpoint, and the copy
        // has that file, so a file it lacks stands in.
        if (missing.checkpoints.count("main") == 0) {
            const auto first = missing.checkpoints.begin();
            const std::string checkpoint = first->second;
            missing.checkpoints.erase(first);
            missing.checkpoints["main"] = checkpoint;
        }
        BackendOps::download_model(missing, do_not_upgrade, std::move(progress), ctx);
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
