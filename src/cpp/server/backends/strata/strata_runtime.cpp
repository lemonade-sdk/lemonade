#include "../configured/configured_vllm_sdcpp_thenoise_runtime_internal.h"
#include "lemon/backend_manager.h"
#include "lemon/backends/backend_registry.h"
#include "lemon/backends/configured/backend_hook_registry.h"
#include "lemon/backends/strata/strata_runtime.h"
#include "lemon/error_types.h"
#include "lemon/gguf_reader.h"
#include "lemon/models/host_availability.h"
#include "lemon/runtime_config.h"
#include "lemon/system_info.h"
#include "lemon/utils/aixlog.hpp"
#include "lemon/utils/custom_args.h"
#include "lemon/utils/http_client.h"
#include "lemon/utils/json_utils.h"
#include "lemon/utils/path_utils.h"
#include "lemon/utils/process_manager.h"
#include "lemon/utils/safe_fs.h"
#include "lemon/wrapped_server.h"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <random>
#include <regex>
#include <sstream>
#include <stdexcept>
#include <utility>

namespace fs = std::filesystem;

namespace lemon::backends::strata {
namespace {

constexpr const char* k_repository = "Niko1221/Strata";

std::string platform() {
#if defined(_WIN32) && defined(_M_X64)
    return "windows-x86_64";
#elif defined(__linux__) && defined(__x86_64__)
    return "linux-x86_64";
#elif defined(__linux__) && defined(__aarch64__)
    return "linux-aarch64";
#elif defined(__APPLE__) && defined(__aarch64__)
    return "macos-arm64";
#else
    throw std::runtime_error("Unsupported Strata platform");
#endif
}

std::string python_binary() {
#ifdef _WIN32
    return "python/python.exe";
#else
    return "python/bin/python3";
#endif
}

bool platform_supports_backend(const std::string& backend) {
#if defined(_WIN32) && defined(_M_X64)
    return backend == "cuda" || backend == "rocm";
#elif defined(__linux__) && defined(__x86_64__)
    return backend == "cuda" || backend == "rocm" || backend == "sycl";
#elif defined(__linux__) && defined(__aarch64__)
    return backend == "cuda";
#elif defined(__APPLE__) && defined(__aarch64__)
    return backend == "metal";
#else
    return false;
#endif
}

const std::vector<std::string>& control_files() {
    static const std::vector<std::string> files{
        python_binary(), "serve/server.py", "setup.py", "tools/strata_tokenizer.py", "tools/iq_pack.py"};
    return files;
}

json release_assets(const std::string& version) {
    if (!utils::is_safe_path_component(version)) {
        throw std::invalid_argument("Invalid Strata release tag: " + version);
    }
    static std::mutex mutex;
    static std::map<std::string, json> cache;
    std::lock_guard<std::mutex> lock(mutex);
    if (const auto it = cache.find(version); it != cache.end()) return it->second;
    const auto fetch = [&](const std::string& filename) {
        const std::string url = std::string("https://github.com/") + k_repository + "/releases/download/" +
            version + "/" + filename;
        try {
            const auto response = utils::HttpClient::get(
                url, {}, 30, utils::HttpSecurityPolicy::ExternalHttpsOnly, 256 * 1024);
            if (response.status_code < 200 || response.status_code >= 300) {
                throw NetworkException("Strata release metadata returned HTTP " +
                                       std::to_string(response.status_code) + ": " + url);
            }
            return response.body;
        } catch (const std::runtime_error& e) {
            throw NetworkException("Failed to fetch Strata release metadata from " + url + ": " + e.what());
        }
    };
    json assets = json::object();
    for (const std::string filename : {"SHA256SUMS.txt", "install-manifest.txt"}) {
        std::istringstream manifest(fetch(filename));
        std::string line;
        while (std::getline(manifest, line)) {
            if (line.empty()) continue;
            std::istringstream row(line);
            std::string name, hash;
            if (filename == "install-manifest.txt") {
                std::string target, component_version;
                row >> target >> component_version >> name >> hash;
            } else {
                row >> hash >> name;
                if (name.rfind("strata-engine-", 0) != 0) continue;
            }
            if (!row || !utils::is_safe_path_component(name) ||
                !std::regex_match(hash, std::regex("[0-9a-f]{64}")) || assets.contains(name)) {
                throw std::invalid_argument("Invalid or duplicate Strata release asset in " + filename + ": " + name);
            }
            assets[name] = "sha256:" + hash;
        }
    }
    cache.emplace(version, assets);
    return assets;
}

std::string select_asset(const json& assets, const std::string& prefix, const std::string& suffix) {
    std::string result;
    for (const auto& [name, hash] : assets.items()) {
        if (name.compare(0, prefix.size(), prefix) != 0 || name.size() < suffix.size() ||
            name.compare(name.size() - suffix.size(), suffix.size(), suffix) != 0) continue;
        if (!result.empty()) {
            throw std::invalid_argument("Multiple Strata release assets for " + prefix + suffix);
        }
        result = name;
    }
    if (result.empty()) {
        throw std::invalid_argument("Missing Strata release asset for " + prefix + suffix);
    }
    return result;
}

const BackendOps& gguf_ops() {
    static const BackendOps* ops =
        installed_backend_hooks().target<ArtifactHook>("llamacpp.gguf", HookStage::Artifacts)();
    return *ops;
}

class StrataOps : public BackendOps {
public:
    std::string device_family(const std::string& family, const std::string& name) const override {
        std::string lower = name;
        std::transform(lower.begin(), lower.end(), lower.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        if (family == "gfx120X") {
            if (lower.find("9060") != std::string::npos) return "gfx1200";
            if (lower.find("9070") != std::string::npos ||
                lower.find("r9700") != std::string::npos) return "gfx1201";
        }
        if (family == "gfx110X") {
            std::smatch match;
            if (std::regex_search(lower, match, std::regex(R"(rx\s*(7600|7700|7800|7900)(\s|$))"))) {
                if (match[1] == "7600") return "gfx1102";
                if (match[1] == "7900") return "gfx1100";
                return "gfx1101";
            }
        }
        return family;
    }

    void populate_metadata(ModelInfo& info, const BackendOpsContext& ctx) const override {
        const auto selection = checkpoint_selection(info.checkpoint());
        if (selection.value("format", "") != "ready") {
            gguf_ops().populate_metadata(info, ctx);
        }
    }

    std::string find_imported_checkpoint(const std::string& dir) const override {
        return gguf_ops().find_imported_checkpoint(dir);
    }

    std::string validate_registration_checkpoint(const std::string& checkpoint) const override {
        const auto selection = checkpoint_selection(checkpoint);
        if (checkpoint.find("-00001-of-") != std::string::npos ||
            selection.value("format", "") == "ready") {
            return "Use the Strata catalog entry for this model to include all required checkpoints";
        }
        return !selection.empty() ? "" :
            "Strata requires a GGUF or ready-made pack from its supported model catalog";
    }

    std::string validate_checkpoint_file(const std::string& path) const override {
        return gguf_ops().validate_checkpoint_file(path);
    }

    std::string validate_load(const ModelInfo& info) const override {
        const auto selection = checkpoint_selection(info.checkpoint());
        if (selection.empty()) {
            return "Unsupported Strata checkpoint: " + info.checkpoint();
        }
        if (model_backends(info)->empty()) return "No compatible Strata backend for this model on this machine";
        return "";
    }

    std::optional<std::vector<std::string>> model_backends(const ModelInfo& info) const override {
        const auto selection = checkpoint_selection(info.checkpoint());
        std::vector<std::string> result;
        if (selection.empty()) return result;
        const auto allowed = selection.at("backends").get<std::vector<std::string>>();
        const auto system_info = SystemInfoCache::get_system_info_with_cache();
        for (const auto& backend : SystemInfo::get_supported_backends("strata").backends) {
            if (std::find(allowed.begin(), allowed.end(), backend) == allowed.end()) continue;
            if (system_info.at("recipes").at("strata").at("backends").at(backend)
                    .value("state", "") == "action_required") continue;
            result.push_back(backend);
        }
        return result;
    }

    std::optional<double> streaming_memory_pool_gb(
        const ModelInfo& info, double system_ram_gb, double) const override {
        const auto* config = RuntimeConfig::global();
        return strata::streaming_memory_pool_gb(
            SystemInfoCache::get_system_info_with_cache().at("devices"),
            model_backends(info).value(), system_ram_gb, config && config->enable_dgpu_gtt());
    }

    std::string checkpoint_revision(const ModelInfo& info, const std::string& type) const override {
        const auto selection = checkpoint_selection(info.checkpoint());
        return selection.contains("revisions") ? selection.at("revisions").value(type, "") :
            selection.value("revision", "");
    }

    InstallCheck check_install(const std::string& backend, bool binary_found) const override {
        if (!platform_supports_backend(backend)) {
            return {false, "Strata " + backend + " is not supported on this platform"};
        }
        const auto root = BackendUtils::get_install_directory("strata", backend);
        const auto& files = control_files();
        const bool complete = binary_found && std::all_of(files.begin(), files.end(),
            [&](const std::string& file) { return fs::is_regular_file(fs::path(root) / "control" / file); });
        return {complete, complete ? "" : "Strata engine or bundled Python server is missing"};
    }

    std::optional<UnavailableState> classify_unavailable(
        const std::string& backend, const std::string& install_error,
        const std::string&) const override {
        if (!platform_supports_backend(backend)) {
            return UnavailableState{"unsupported", install_error, ""};
        }
        return std::nullopt;
    }
};

class RuntimeDirectory {
public:
    explicit RuntimeDirectory(fs::path path) : path_(std::move(path)) {}
    ~RuntimeDirectory() {
        if (path_.empty()) return;
        std::error_code ec;
        fs::remove_all(path_, ec);
        if (ec) LOG(WARNING, "Strata") << "Cannot remove runtime directory: " << ec.message() << std::endl;
    }
    RuntimeDirectory(const RuntimeDirectory&) = delete;
    RuntimeDirectory& operator=(const RuntimeDirectory&) = delete;
    fs::path release() { return std::exchange(path_, fs::path()); }

private:
    fs::path path_;
};

}

LaunchPaths launch_paths(const fs::path& install, const fs::path& executable, const fs::path& cache) {
    const fs::path control = fs::absolute(install) / "control";
    fs::path engine = fs::absolute(executable);
    const fs::path executable_relative_to_control = engine.lexically_relative(control);
    if (!executable_relative_to_control.empty() && *executable_relative_to_control.begin() != "..") {
#ifdef _WIN32
        const fs::path packaged_engine = fs::absolute(install) / "strata.exe";
#else
        const fs::path packaged_engine = fs::absolute(install) / "strata";
#endif
        if (fs::is_regular_file(packaged_engine)) {
            engine = packaged_engine;
        }
    }
    return {control, control / python_binary(), engine, fs::absolute(cache)};
}

ServerCommand server_command(const LaunchPaths& paths, const fs::path& config, int port) {
    ServerCommand command;
    command.program = utils::path_to_utf8(paths.python);
    command.port = port;
    command.args = {"-E", "-s", utils::path_to_utf8(paths.control / "serve" / "server.py"),
                    "--engine", "strata", "--config", utils::path_to_utf8(config),
                    "--host", "127.0.0.1", "--port", std::to_string(port),
                    "--api-key", "none", "--offline"};
    const char* inherited_key = std::getenv("STRATA_API_KEY");
    if (inherited_key && std::string(inherited_key).find_first_not_of(" \t\r\n\v\f") == std::string::npos) {
        command.env = {{"STRATA_API_KEY", "none"}};
    }
    return command;
}

double streaming_memory_pool_gb(const json& devices, const std::vector<std::string>& backends,
                                double system_ram_gb, bool assume_dgpu_gtt) {
    const auto allowed = [&](const std::string& backend) {
        return std::find(backends.begin(), backends.end(), backend) != backends.end();
    };
    if (allowed("metal") && devices.contains("metal") && devices.at("metal").value("available", false)) {
        return system_ram_gb;
    }
    bool integrated = false;
    bool discrete = false;
    double device_pool_gb = 0.0;
    for (const auto& [backend, device_type] : std::map<std::string, std::string>{
            {"cuda", "nvidia_gpu"}, {"rocm", "amd_gpu"}, {"sycl", "intel_gpu"}}) {
        if (!allowed(backend)) continue;
        for (const auto& gpu : devices.value(device_type, json::array())) {
            if (!gpu.value("available", false)) continue;
            if (backend == "rocm" && gpu.value("integrated", false)) {
                integrated = true;
            } else {
                discrete = true;
                device_pool_gb = std::max(device_pool_gb,
                    models::device_memory_pool_gb(device_type, gpu, assume_dgpu_gtt));
            }
        }
    }
    return integrated && !discrete ? system_ram_gb : device_pool_gb;
}

std::string engine_variant(const std::string& target, const std::string& backend, const std::string& arch) {
    if (target == "macos-arm64" && backend == "metal") return "metal";
    if (target == "linux-aarch64" && backend == "cuda") return "cuda-cuda13";
    if (target != "windows-x86_64" && target != "linux-x86_64") {
        throw std::invalid_argument("Unsupported Strata platform/backend: " + target + "/" + backend);
    }
    if (backend == "cuda") return arch == "sm_120" || arch == "sm_121" ? "cuda-cuda13" : "cuda-cuda12";
    if (backend == "sycl" && target == "linux-x86_64") return "sycl";
    if (backend == "rocm") {
        if (arch == "gfx1030" || arch == "gfx1031") {
            return target == "windows-x86_64" ? "hip-rdna2" : "hip-rx6000";
        }
        if (arch == "gfx1200" || arch == "gfx1201") return "hip-rx9070";
        if (arch == "gfx1100" || arch == "gfx1101" || arch == "gfx1102") {
            return target == "windows-x86_64" ? "hip-rdna3" : "hip-rx7900";
        }
        if (arch == "gfx1151") return target == "windows-x86_64" ? "hip-rdna3" : "hip-halo";
        throw std::invalid_argument("Unsupported Strata AMD GPU: " + arch);
    }
    throw std::invalid_argument("Unsupported Strata backend: " + backend);
}

std::string resolve_backend_arch(const std::string& backend) {
    if (backend == "cuda") return SystemInfo::get_cuda_arch();
    if (backend == "rocm") {
        std::string arch = SystemInfo::get_rocm_arch();
        if (arch == "gfx110X" || arch == "gfx120X") {
            auto devices = SystemInfoCache::get_system_info_with_cache().at("devices").at("amd_gpu");
            for (auto& gpu : devices) {
                gpu["family"] = engine_ops()->device_family(gpu.value("family", ""), gpu.value("name", ""));
            }
            arch = SystemInfo::select_rocm_arch(devices);
        }
        return arch;
    }
    return "";
}

std::string engine_asset(const std::string& target, const std::string& backend,
                         const std::string& arch, const json& assets) {
    const std::string variant = engine_variant(target, backend, arch);
    return select_asset(assets, "strata-engine-", "-" + target + "-" + variant + ".tar.gz");
}

InstallParams install_params(const std::string& backend, const std::string& /*version*/) {
    if (!platform_supports_backend(backend)) {
        throw std::invalid_argument("Strata " + backend + " is not supported on this platform");
    }
    const std::string target = platform();
    const std::string variant = engine_variant(target, backend, resolve_backend_arch(backend));
    return {k_repository, "strata-engine-*-" + target + "-" + variant + ".tar.gz", ""};
}

std::string resolve_engine_asset(const std::string& backend, const std::string& version,
                                 const std::string& /*asset_pattern*/) {
    if (!platform_supports_backend(backend)) {
        throw std::invalid_argument("Strata " + backend + " is not supported on this platform");
    }
    return engine_asset(platform(), backend, resolve_backend_arch(backend), release_assets(version));
}

std::vector<BackendAsset> additional_assets(const std::string&, const std::string& version) {
    const auto target = platform();
    std::vector<BackendAsset> assets{{select_asset(release_assets(version), "strata-control-", "-" + target +
             (target == "windows-x86_64" ? ".zip" : ".tar.gz")), "control",
             control_files()}};
    return assets;
}

std::string asset_hash(const std::string& version, const std::string& filename) {
    return release_assets(version).at(filename).get<std::string>();
}

json checkpoint_selection(const std::string& checkpoint) {
    static const json catalog = utils::JsonUtils::load_from_file(
        utils::get_resource_path("resources/server_models.json"));
    const auto basename = [](const std::string& value) {
        return value.substr(value.find_last_of(":/\\") + 1);
    };
    for (const auto& row : catalog) {
        if (row.value("recipe", "") != "strata" || !row.contains("strata")) continue;
        const std::string main = row.contains("checkpoint") ? row.at("checkpoint").get<std::string>() :
            row.at("checkpoints").at("main").get<std::string>();
        if (checkpoint == main ||
            (row.at("strata").value("format", "gguf") == "gguf" && basename(checkpoint) == basename(main))) {
            return row.at("strata");
        }
    }
    return json::object();
}

void validate_options(int ctx_size, const std::string& custom_args, int parallel, bool embedded_mtp) {
    if (ctx_size < 256) throw std::invalid_argument("Strata context size must be at least 256");
    if (parallel < 1 || parallel > 8) {
        throw std::invalid_argument("Strata parallel slots must be between 1 and 8");
    }
    const auto error = utils::validate_custom_args(custom_args, {
        "--native", "--model", "--pack", "--max-context", "--ctx", "--serve", "--batch", "--slots",
        "--tokens", "--force", "--emb", "--bench-pp", "--bench-tg",
        "--max-new", "--n", "--greedy",
        "--dump-full-logits", "--help", "-h",
    });
    if (!error.empty()) throw std::invalid_argument(error);
    if (!embedded_mtp) return;
    const auto custom_map = utils::build_custom_args_map(utils::parse_custom_args(custom_args));
    for (const auto& [flag, occurrences] : custom_map) {
        if (flag != "--mtp" && flag != "--prefill" && flag != "--chunk") continue;
        const int maximum = flag == "--mtp" ? 7 : 4096;
        for (const auto& values : occurrences) {
            if (values.size() == 1 && flag != "--mtp" && values[0] == "auto") continue;
            if (values.size() != 1 || values[0].empty() ||
                values[0].find_first_not_of("0123456789") != std::string::npos ||
                values[0].size() > 4 || std::stoi(values[0]) > maximum) {
                throw std::invalid_argument("Strata " + flag + " must be between 0 and " +
                                            std::to_string(maximum) +
                                            (flag == "--mtp" ? "" : " (or auto)"));
            }
        }
    }
}

json slots(const std::string& slots_path, const std::function<json(const std::string&)>& get) {
    auto slots = get(slots_path);
    if (slots.contains("error")) return slots;
    if (!slots.is_array()) {
        return ErrorResponse::from_exception(BackendException("strata", "Invalid /slots response"));
    }
    if (slots.empty()) return slots;

    const auto metrics = get("/metrics");
    if (metrics.contains("error")) return metrics;
    const auto live = metrics.find("live");
    if (live == metrics.end() || !live->is_object()) {
        return ErrorResponse::from_exception(BackendException("strata", "Invalid /metrics live telemetry"));
    }
    const auto parallel = live->find("slots");
    if (parallel != live->end() && !parallel->is_array()) {
        return ErrorResponse::from_exception(BackendException("strata", "Invalid /metrics slot telemetry"));
    }
    for (auto& slot : slots) {
        const json* progress = nullptr;
        if (parallel != live->end()) {
            const auto row = std::find_if(parallel->begin(), parallel->end(), [&](const json& entry) {
                return entry.is_object() && entry.value("slot", json()) == slot.at("id");
            });
            if (row != parallel->end()) progress = &*row;
        } else if (slots.size() == 1) {
            progress = &*live;
        }
        if (!progress) {
            return ErrorResponse::from_exception(BackendException("strata", "Missing /metrics slot telemetry"));
        }
        const auto state = progress->at("state").get<std::string>();
        const bool active = state == "reading" || state == "generating" || state == "decoding";
        slot["state"] = state;
        slot["is_processing"] = active;
        const auto generated = progress->find("generated");
        if (active && generated != progress->end() && generated->is_number_integer()) {
            slot["n_decoded"] = *generated;
        }
        const auto prefill_rate = progress->find("prefill_tok_s_mean");
        if (state == "reading" && prefill_rate != progress->end() && prefill_rate->is_number()) {
            slot["timings"]["prompt_per_second"] = *prefill_rate;
        }
    }
    return slots;
}

const BackendOps* engine_ops() { return single_ops<StrataOps>(); }

runtime::PreparedProfileLaunch prepare_launch(const runtime::ProfileLaunchRequest& request, std::uint64_t instance_id) {
    const auto& model_info = request.model_info;
    const auto& options = request.options;
    const auto* ops = engine_ops();
    const auto error = ops->validate_load(model_info);
    if (!error.empty()) throw std::invalid_argument(error);
    const std::string gguf = model_info.resolved_path();
    const auto selection = checkpoint_selection(model_info.checkpoint());
    if (selection.at("family") == "qwen36") {
        GgufMetadata metadata;
        read_gguf_metadata(metadata, gguf);
        if (metadata.architecture != "qwen35moe") {
            throw std::invalid_argument("Strata requires a Qwen3.6 qwen35moe GGUF");
        }
    }
    const auto supported = *ops->model_backends(model_info);
    std::string backend = options.get_option("strata_backend");
    if (backend.empty() || backend == "auto") {
        backend = supported.front();
    }
    if (std::find(supported.begin(), supported.end(), backend) == supported.end()) {
        throw std::invalid_argument("Strata " + backend + " does not support this model on this machine");
    }
    RuntimeConfig::validate_backend_choice("strata", backend);
    request.backend_manager->install_backend("strata", backend);
    const auto paths = launch_paths(
        utils::path_from_utf8(BackendUtils::get_install_directory("strata", backend)),
        utils::path_from_utf8(BackendUtils::get_backend_binary_path(request.spec, backend)),
        utils::path_from_utf8(utils::get_cache_dir()));
    const fs::path& control = paths.control;
    const std::string python = utils::path_to_utf8(paths.python);
    if (!fs::is_regular_file(utils::path_from_utf8(python))) {
        throw std::runtime_error("Strata's bundled Python is missing");
    }

    const fs::path runtime = fs::absolute(utils::path_from_utf8(utils::get_runtime_dir())) /
        ("strata-" + std::to_string(instance_id) + "-" + std::to_string(std::random_device{}()));
    if (!fs::create_directory(runtime)) {
        throw std::runtime_error("Cannot create Strata runtime directory");
    }
    RuntimeDirectory owned(runtime);
    const std::string runtime_dir = utils::path_to_utf8(runtime);
    const fs::path config_path = runtime / "config.json";
    const int ctx_size = options.get_option("ctx_size");
    const std::string custom_args = options.get_option("strata_args");
    const int parallel = options.get_option("strata_parallel");
    validate_options(ctx_size, custom_args, parallel, selection.at("family") == "qwen36");
    std::ifstream version_file(utils::path_from_utf8(
        BackendUtils::get_installed_version_file(request.spec, backend)));
    std::string version;
    if (!std::getline(version_file, version) || !utils::is_safe_path_component(version)) {
        throw std::runtime_error("Cannot read the installed Strata version");
    }
    const fs::path cache = paths.cache / "strata" / backend / version /
        std::to_string(std::hash<std::string>{}(gguf + (fs::is_regular_file(utils::path_from_utf8(gguf))
            ? std::to_string(fs::file_size(utils::path_from_utf8(gguf))) +
              std::to_string(static_cast<long long>(
                  fs::last_write_time(utils::path_from_utf8(gguf)).time_since_epoch().count()))
            : "")));
    const fs::path request_path = runtime / "prepare.json";
    const std::string vision_device_type =
        backend == "cuda" ? "nvidia_gpu" : backend == "rocm" ? "amd_gpu" :
        backend == "sycl" ? "intel_gpu" : backend == "metal" ? "metal" : "";
    double vision_vram_gb = 0.0;
    if (!vision_device_type.empty()) {
        json entries = SystemInfoCache::get_system_info_with_cache()
                           .value("devices", json::object())
                           .value(vision_device_type, json::object());
        if (!entries.is_array()) entries = json::array({entries});
        for (const auto& gpu : entries) {
            if (gpu.value("available", false)) {
                vision_vram_gb = std::max(vision_vram_gb, gpu.value("vram_gb", 0.0));
            }
        }
    }
    utils::JsonUtils::save_to_file({
        {"selection", selection}, {"paths", model_info.resolved_paths},
        {"output", runtime_dir}, {"cache", utils::path_to_utf8(cache)},
        {"mtp_cache", utils::path_to_utf8(paths.cache / "strata" / "mtp" / version)},
        {"offline", RuntimeConfig::global() && RuntimeConfig::global()->offline()},
        {"backend", backend}, {"context", ctx_size}, {"parallel", parallel},
        {"executable", utils::path_to_utf8(paths.executable)}, {"name", request.model_name},
        {"vram_gb", vision_vram_gb}, {"gpu_make", backend == "sycl" ? "intel" : ""},
        {"args", utils::parse_custom_args(custom_args)}, {"config", utils::path_to_utf8(config_path)},
    }, utils::path_to_utf8(request_path));
    {
        static std::mutex preparation_mutex;
        std::lock_guard<std::mutex> lock(preparation_mutex);
        const fs::path prepare_script = control / "strata_prepare.py";
        fs::copy_file(utils::path_from_utf8(utils::get_resource_path("resources/strata_prepare.py")),
                      prepare_script, fs::copy_options::overwrite_existing);
        const int result = utils::ProcessManager::run_process_with_output(
            python, {"-E", "-s", utils::path_to_utf8(prepare_script),
                     "--control", utils::path_to_utf8(control), "--request", utils::path_to_utf8(request_path)},
            [](const std::string& line) { LOG(INFO, "Strata") << line << std::endl; return true; },
            utils::path_to_utf8(control), 3600);
        if (result != 0) throw std::runtime_error("Strata model preparation failed: " + std::to_string(result));
    }

    const auto& launch = request.definition.records.at("launch");
    const auto& port_record = launch.at("ports").at(0);
    const int port = request.choose_port();
    if (port == 0 && port_record.value("reject_zero", false)) {
        throw std::runtime_error(port_record.at("error").get<std::string>());
    }
    const auto& levels = launch.at("output").at("inherit_levels");
    const auto& timeout = launch.at("readiness").at("timeout");
    runtime::PreparedProfileLaunch prepared;
    prepared.backend = backend;
    prepared.plan.command = server_command(paths, config_path, port);
    prepared.plan.command.ready_endpoint = launch.at("readiness").at("path").get<std::string>();
    prepared.plan.output = {std::find(levels.begin(), levels.end(), request.log_level) != levels.end(),
                            launch.at("output").at("filter").get<bool>()};
    prepared.plan.working_directory = utils::path_to_utf8(control);
    prepared.plan.readiness_timeout_seconds =
        timeout.is_number_integer() ? timeout.get<long>() : WrappedServer::kDefaultStartupTimeoutSeconds;
    prepared.plan.watchdog_enabled = launch.at("watchdog").at("policy") == "standard";
    prepared.temp_dir = owned.release();
    return prepared;
}

}
