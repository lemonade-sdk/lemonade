#include "lemon/backends/sglang/sglang_server.h"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <map>
#include <optional>
#include <random>
#include <sstream>
#include <stdexcept>
#include <thread>

#ifdef __linux__
#include <csignal>
#include <sys/types.h>
#ifdef __GLIBC__
#include <gnu/libc-version.h>
#endif
#endif

#include "lemon/backends/hf_cache_util.h"
#include "lemon/backends/sglang/sglang.h"
#include "lemon/backends/sglang/sglang_launch.h"
#include "lemon/backends/sglang/sglang_profile.h"
#include "lemon/chat_context.h"
#include "lemon/error_types.h"
#include "lemon/model_manager.h"
#include "lemon/model_types.h"
#include "lemon/models/registry_types.h"
#include "lemon/runtime_config.h"
#include "lemon/system_info.h"
#include "lemon/utils/http_client.h"
#include "lemon/utils/json_utils.h"
#include "lemon/utils/path_utils.h"
#include "lemon/utils/process_manager.h"
#include <lemon/utils/aixlog.hpp>

namespace fs = std::filesystem;
using namespace lemon::utils;

namespace lemon {
namespace backends {

namespace {

constexpr const char* kTag = "SGLang";
constexpr const char* kProfileEnv = "LEMONADE_SGLANG_ROCM_PROFILE";
constexpr int kInstallSteps = 4;
// A cold start compiles Triton kernels for the GPU, as vLLM does.
constexpr long kStartupTimeoutSeconds = 1800;
constexpr int kProbeTimeoutSeconds = 900;

bool starts_with(const std::string& text, const std::string& prefix) {
    return text.compare(0, prefix.size(), prefix) == 0;
}

json load_profiles_resource() {
    return JsonUtils::load_from_file(get_resource_path("resources/sglang_rocm_profiles.json"));
}

// Outside the install tree, so uninstalling sglang:rocm keeps it.
fs::path local_wheel_dir() {
    return path_from_utf8(get_cache_dir()) / "sglang-local";
}

std::string local_profile_path() {
    const char* value = std::getenv(kProfileEnv);
    if (value && *value) return value;
    std::error_code ec;
    const fs::path dir = local_wheel_dir();
    return fs::is_regular_file(dir / sglang::kLocalProfileFile, ec) ? path_to_utf8(dir) : "";
}

void require_glibc(const std::string& minimum) {
    if (minimum.empty()) return;
#ifdef __GLIBC__
    const std::string host = gnu_get_libc_version();
    if (!python_env::version_at_least(host, minimum)) {
        throw std::runtime_error("This SGLang build needs glibc " + minimum + " or newer; the system has " +
                                 host);
    }
#else
    throw std::runtime_error("This SGLang build needs glibc " + minimum);
#endif
}

python_env::Layout layout_for(const std::string& backend) {
    return {path_from_utf8(BackendUtils::get_install_directory(sglang::descriptor.recipe, backend))};
}

void require_supported_host() {
#if !defined(__linux__) || !(defined(__x86_64__) || defined(_M_X64))
    throw std::runtime_error("sglang:rocm runs on Linux x86_64 only");
#endif
}

sglang::DeviceChoice device_for(const std::string& requested) {
    return sglang::choose_device(
        requested, sglang::amd_gpus_from_system_info(SystemInfoCache::get_system_info_with_cache()),
        sglang::inherited_gpu_visibility());
}

std::string host_target() {
    const std::string arch = SystemInfo::get_rocm_arch();
    const auto& targets = sglang::supported_targets();
    return std::find(targets.begin(), targets.end(), arch) != targets.end() ? arch : targets.front();
}

void report_ready(const DownloadProgressCallback& progress_cb) {
    python_env::InstallProgress(progress_cb, kInstallSteps, 0).complete("sglang:rocm");
}

std::string registry_repo_id(const std::string& checkpoint) {
    const auto separator = checkpoint.find(':');
    return separator == std::string::npos ? checkpoint : checkpoint.substr(0, separator);
}

#ifdef __linux__
struct ProcStat {
    char state = '?';
    int ppid = 0;
    unsigned long long start_time = 0;
};

using ProcessId = std::pair<int, unsigned long long>;

std::optional<ProcStat> read_proc_stat(int pid) {
    std::ifstream file("/proc/" + std::to_string(pid) + "/stat");
    std::string line;
    if (!std::getline(file, line)) return std::nullopt;
    const size_t comm_end = line.rfind(')');
    if (comm_end == std::string::npos || comm_end + 2 >= line.size()) return std::nullopt;
    std::istringstream fields(line.substr(comm_end + 2));
    std::string state;
    ProcStat stat;
    fields >> state >> stat.ppid;
    std::string skipped;
    for (int field = 5; field < 22; ++field) fields >> skipped;
    fields >> stat.start_time;
    if (!fields || state.empty()) return std::nullopt;
    stat.state = state[0];
    return stat;
}

bool still_running(const ProcessId& process) {
    const auto stat = read_proc_stat(process.first);
    return stat && stat->start_time == process.second && stat->state != 'Z';
}

void for_each_pid(const std::function<void(int)>& visit) {
    std::error_code ec;
    for (fs::directory_iterator it("/proc", ec), end; !ec && it != end; it.increment(ec)) {
        const std::string name = it->path().filename().string();
        if (!name.empty() && std::all_of(name.begin(), name.end(), ::isdigit)) {
            visit(std::stoi(name));
        }
    }
}

// Every process below `root`, each with its start time so a recycled PID is
// never signalled.
std::vector<ProcessId> process_descendants(int root) {
    std::multimap<int, ProcessId> children;
    for_each_pid([&](int pid) {
        if (auto stat = read_proc_stat(pid)) children.insert({stat->ppid, {pid, stat->start_time}});
    });
    std::vector<ProcessId> found;
    std::vector<int> pending = {root};
    while (!pending.empty()) {
        const int parent = pending.back();
        pending.pop_back();
        auto range = children.equal_range(parent);
        for (auto it = range.first; it != range.second; ++it) {
            found.push_back(it->second);
            pending.push_back(it->second.first);
        }
    }
    return found;
}

// Every process whose environment holds `entry` (NAME=value). Processes keep
// it after their parent dies, unlike their place in the process tree.
std::vector<ProcessId> processes_with_env_entry(const std::string& entry) {
    const std::string needle = entry + '\0';
    std::vector<ProcessId> found;
    for_each_pid([&](int pid) {
        std::ifstream file("/proc/" + std::to_string(pid) + "/environ", std::ios::binary);
        if (!file) return;
        const std::string environ_block((std::istreambuf_iterator<char>(file)),
                                        std::istreambuf_iterator<char>());
        if (environ_block.compare(0, needle.size(), needle) != 0 &&
            environ_block.find('\0' + needle) == std::string::npos) {
            return;
        }
        if (auto stat = read_proc_stat(pid)) found.push_back({pid, stat->start_time});
    });
    return found;
}
#endif

constexpr const char* kInstanceVar = "LEMONADE_SGLANG_INSTANCE";

std::string random_token() {
    std::random_device random;
    std::ostringstream token;
    token << std::hex << random() << random() << random() << random();
    return token.str();
}

// SGLang runs its scheduler and detokenizer as child processes. Stopping the
// launcher normally takes them down too. Whatever survives is found by a
// per-launch marker in its environment, which also covers processes left
// behind by a launcher that crashed, and is killed before the environment
// is released.
class SGLangProcess : public NativeProcess {
public:
    SGLangProcess(ProcessOutput output, fs::path env_dir)
        : NativeProcess(output, path_to_utf8(env_dir)), env_dir_(std::move(env_dir)) {}

    ~SGLangProcess() override { SGLangProcess::stop(); }

    std::string start(const ServerCommand& command) override {
        try {
            in_use_ = python_env::FileLock::try_acquire(env_dir_ / python_env::kInUseLock, false);
        } catch (const std::runtime_error& e) {
            throw ConfigurationException(e.what());
        }
        if (!in_use_) {
            throw ConfigurationException("The SGLang environment " + path_to_utf8(env_dir_) +
                                         " is being replaced; load the model again");
        }
        const std::string token = random_token();
        instance_entry_ = std::string(kInstanceVar) + "=" + token;
        ServerCommand tagged = command;
        tagged.env.emplace_back(kInstanceVar, token);
        return NativeProcess::start(tagged);
    }

    void stop() override {
#ifdef __linux__
        const int pid = handle().pid;
        auto leftovers = pid > 0 ? process_descendants(pid) : std::vector<ProcessId>{};
        ServerProcess::stop();
        if (!instance_entry_.empty()) {
            const auto tagged = processes_with_env_entry(instance_entry_);
            leftovers.insert(leftovers.end(), tagged.begin(), tagged.end());
        }
        for (const auto& process : leftovers) {
            if (still_running(process)) {
                LOG(WARNING, kTag) << "Killing leftover SGLang process " << process.first << std::endl;
                ::kill(process.first, SIGKILL);
            }
        }
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (std::any_of(leftovers.begin(), leftovers.end(), still_running) &&
               std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
#else
        ServerProcess::stop();
#endif
        instance_entry_.clear();
        in_use_.reset();
    }

private:
    fs::path env_dir_;
    std::string instance_entry_;
    std::unique_ptr<python_env::FileLock> in_use_;
};

}  // namespace

InstallParams SGLangServer::get_install_params(const std::string& backend, const std::string& version) {
    (void)version;
    if (backend != "rocm") {
        throw std::runtime_error("SGLang backend '" + backend + "' is not supported. Supported: rocm");
    }
    require_supported_host();
    const auto choice = sglang::choose_profile(load_profiles_resource(), host_target(), local_profile_path());
    if (!choice.profile) {
        throw std::runtime_error(choice.unavailable_reason);
    }
    for (const auto& package : choice.profile->packages) {
        if (package.name == "sglang") {
            InstallParams params;
            params.filename = package.url.substr(package.url.rfind('/') + 1);
            params.url = package.url;
            return params;
        }
    }
    throw std::runtime_error("SGLang profile has no sglang wheel");
}

void SGLangServer::install(const std::string& backend, bool force,
                           DownloadProgressCallback progress_cb) {
    if (backend != "rocm") {
        throw std::runtime_error("SGLang backend '" + backend + "' is not supported. Supported: rocm");
    }
    require_supported_host();
    const sglang::DeviceChoice device = device_for("");
    if (device.target == "gfx1151" && needs_gfx1151_cwsr_fix()) {
        throw std::runtime_error("sglang:rocm needs a Linux kernel with the gfx1151 CWSR fix; see "
                                 "https://lemonade-server.ai/gfx1151_linux.html");
    }
    const python_env::Layout layout = layout_for(backend);
    const std::string pin = BackendUtils::get_backend_version(sglang::descriptor.recipe, backend);
    const json resource = load_profiles_resource();
    const auto choice = sglang::choose_profile(resource, device.target, local_profile_path());
    const auto active = python_env::read_active_env(layout);

    if (!choice.profile) {
        if (!force && active && sglang::active_env_serves(choice, active->id, pin, device.target)) {
            LOG(WARNING, kTag) << "Using installed environment " << active->id << "; "
                               << choice.unavailable_reason << std::endl;
            report_ready(progress_cb);
            return;
        }
        throw std::runtime_error(choice.unavailable_reason);
    }
    const sglang::Profile& profile = *choice.profile;
    require_glibc(profile.min_glibc);
    if (profile.local) {
        LOG(INFO, kTag) << "Installing local SGLang profile " << profile.label << std::endl;
    }
    const std::string id = sglang::installed_id(pin, profile);

    if (auto* cfg = RuntimeConfig::global(); cfg && (cfg->offline() || cfg->no_fetch_executables())) {
        if (!force && active && starts_with(active->id, pin + "-" + device.target + "-")) {
            if (active->id != id) {
                LOG(WARNING, kTag) << "Using installed environment " << active->id << " instead of "
                                   << id << ": fetching is disabled" << std::endl;
            }
            report_ready(progress_cb);
            return;
        }
        throw std::runtime_error(cfg->offline()
                                     ? "Cannot install sglang:rocm: offline mode"
                                     : "Fetching executable artifacts is disabled for sglang:rocm");
    }

    const python_env::UvPin uv_pin = python_env::shipped_uv_pin();
    const python_env::SharedTools tools = python_env::shared_tools();
    python_env::InstallProgress progress(progress_cb, kInstallSteps,
                                         python_env::download_bytes(profile.packages));
    fs::path uv;

    python_env::InstallSteps steps;
    steps.create_env = [&](const fs::path& env_dir) {
        uv = python_env::ensure_uv(tools, uv_pin, progress, 1, kTag);
        const std::string file = "Python " + profile.python;
        progress.step(2, file, 5);
        python_env::create_venv(uv, tools, env_dir, profile.python, progress.heartbeat(2, file, 5),
                                kTag);
    };
    steps.install_packages = [&](const fs::path& env_dir) {
        const std::string file = std::to_string(profile.packages.size()) + " wheels for " + profile.label;
        progress.step(3, file, 15);
        python_env::install_wheels(uv, tools, env_dir, profile.packages,
                                   progress.heartbeat(3, file, 15), kTag);
    };
    steps.validate = [&](const fs::path& env_dir) {
        const std::string file = "Checking the SGLang environment";
        progress.step(4, file, 90);
        python_env::pip_check(uv, tools, env_dir, progress.heartbeat(4, file, 90), kTag);

        const fs::path result = env_dir / "probe-result.txt";
        python_env::run_step(python_env::env_python(env_dir),
                             {"-I", "-c", sglang::probe_script(), path_to_utf8(result)},
                             sglang::runtime_env(device.target, env_dir, device.env), env_dir,
                             progress.heartbeat(4, file, 92), "SGLang environment probe", kTag,
                             kProbeTimeoutSeconds);
        std::optional<json> probe;
        std::ifstream result_file(result);
        for (std::string line; std::getline(result_file, line);) {
            if (auto parsed = sglang::parse_probe_line(line)) probe = std::move(parsed);
        }
        if (!probe) {
            throw std::runtime_error("SGLang environment probe wrote no result");
        }
        sglang::check_probe(*probe, profile);
        // The probe may exit between two heartbeats after a cancel.
        progress.step(4, file, 99);
        return json{{"profile", profile.label}, {"local", profile.local}, {"probe", *probe}};
    };

    const auto outcome = python_env::install_env(layout, id, force, steps);
    LOG(INFO, kTag) << (outcome == python_env::InstallOutcome::Installed ? "Installed " : "Already installed: ")
                    << id << std::endl;
    progress.complete("sglang:rocm");
}

void SGLangServer::uninstall(const std::string& backend) {
    if (backend != "rocm") {
        throw std::runtime_error("SGLang backend '" + backend + "' is not supported. Supported: rocm");
    }
    python_env::remove_store(layout_for(backend));
}

SGLangServer::SGLangServer(const std::string& log_level, ModelManager* model_manager,
                           BackendManager* backend_manager)
    : WrappedServer("sglang-server", log_level, model_manager, backend_manager) {}

SGLangServer::~SGLangServer() {
    unload();
}

void SGLangServer::load(const std::string& model_name,
                        const ModelInfo& model_info,
                        const RecipeOptions& options,
                        bool do_not_upgrade) {
    (void)do_not_upgrade;
    chat_context_capacity_ = 0;
    LOG(INFO, kTag) << "Loading model: " << model_name << std::endl;

    PreparedLaunch prepared;
    try {
        prepared = prepare_launch(model_name, model_info, options);
    } catch (const ConfigurationException&) {
        throw;
    } catch (const std::invalid_argument&) {
        throw;
    } catch (const std::exception& e) {
        if (load_cancelled()) throw;
        // Nothing before the server starts depends on free memory, so unloading
        // other models cannot fix it; the router reads that from this type.
        throw ConfigurationException(e.what());
    }
    if (load_cancelled()) throw std::runtime_error("Load of " + model_name + " was cancelled");

    LOG(INFO, kTag) << "Starting SGLang " << prepared.env_id << " on port " << prepared.port
                    << (prepared.gpu.empty() ? std::string(" with inherited GPU visibility")
                                             : " on " + prepared.gpu)
                    << std::endl;
    try {
        launch(prepared.plan, model_name, prepared.port, kStartupTimeoutSeconds);
    } catch (const std::runtime_error& e) {
        if (load_cancelled()) throw;
        std::string error = e.what();
        if (needs_gfx1151_cwsr_fix()) {
            error += ". Your kernel may be missing the gfx1151 CWSR fix; see "
                     "https://lemonade-server.ai/gfx1151_linux.html";
        }
        throw std::runtime_error(error);
    }
}

SGLangServer::PreparedLaunch SGLangServer::prepare_launch(const std::string& model_name,
                                                          const ModelInfo& model_info,
                                                          const RecipeOptions& options) {
    std::string backend = options.get_option("sglang_backend");
    const std::string user_args = options.get_option("sglang_args");
    const std::string requested_device = options.get_option("sglang_device");
    const int ctx_size = options.get_option("ctx_size");

    RuntimeConfig::validate_backend_choice("sglang", backend);
    const auto supported = SystemInfo::get_supported_backends("sglang");
    if (backend.empty() || backend == "auto") {
        if (supported.backends.empty()) {
            throw std::runtime_error("No supported SGLang backend: " + supported.not_supported_error);
        }
        backend = supported.backends.front();
    } else if (std::find(supported.backends.begin(), supported.backends.end(), backend) ==
               supported.backends.end()) {
        throw std::runtime_error("sglang:" + backend + " is not supported on this system: " +
                                 supported.not_supported_error);
    }

    const sglang::DeviceChoice device = device_for(requested_device);
    // Refuse managed flags before a long install.
    (void)sglang::parse_user_args(user_args);

    if (backend_manager_ == nullptr) {
        throw std::runtime_error("Backend manager is unavailable while installing sglang:" + backend);
    }
    backend_manager_->install_backend(sglang::descriptor.recipe, backend, false, nullptr,
                                      load_cancel_flag());
    const auto active = python_env::read_active_env(layout_for(backend));
    if (!active) {
        throw std::runtime_error("sglang:" + backend + " is not installed");
    }

    const std::string checkpoint = model_info.checkpoint();
    if (checkpoint.empty()) {
        throw std::runtime_error("Model checkpoint (registry ID) not found for: " + model_name);
    }
    if (model_manager_ == nullptr) {
        throw std::runtime_error("Model manager is unavailable while resolving a local snapshot");
    }
    const fs::path repo_cache = path_from_utf8(model_manager_->get_hf_cache_dir()) /
        hf_cache::repo_id_to_cache_dir_name(registry_repo_id(checkpoint), model_info.registry_source);
    const fs::path snapshot = hf_cache::active_snapshot_path(repo_cache);
    std::error_code ec;
    if (snapshot.empty() || !fs::exists(snapshot, ec)) {
        throw std::runtime_error("Local snapshot is not downloaded or refs/main is invalid for: " +
                                 model_name);
    }

    sglang::LaunchInputs inputs;
    inputs.env_dir = active->dir;
    inputs.model_path = path_to_utf8(snapshot);
    inputs.served_model_name = model_name;
    inputs.port = choose_port();
    inputs.ctx_size = ctx_size;
    inputs.target = device.target;
    inputs.user_args = user_args;
    const json merge_args = options.get_option("merge_args");
    inputs.mtp = has_label(model_info.labels, "mtp") &&
                 (!merge_args.is_boolean() || merge_args.get<bool>());

    PreparedLaunch prepared;
    prepared.plan = sglang::build_launch_plan(inputs, device.env);
    prepared.port = inputs.port;
    prepared.env_id = active->id;
    prepared.gpu = device.selection;
    return prepared;
}

void SGLangServer::launch(const sglang::LaunchPlan& plan, const std::string& served_model_name,
                          int port, long timeout_seconds) {
    ServerCommand command;
    command.program = plan.program;
    command.args = plan.args;
    command.env = plan.env;
    command.port = port;
    command.ready_endpoint = "/health";

    served_model_name_ = served_model_name;
    const bool inherit_output = log_level_ == "info" || is_debug();
    start_server(std::make_unique<SGLangProcess>(ProcessOutput{inherit_output, true}, plan.working_dir),
                 command, timeout_seconds);
    chat_context_capacity_ = chat_context::model_capacity(read_context_metadata("/v1/models"),
                                                          served_model_name, "max_model_len");
}

void SGLangServer::unload() {
    stop_server();
}

json SGLangServer::with_served_model_name(const json& request) const {
    json modified = request;
    modified["model"] = served_model_name_;
    return modified;
}

json SGLangServer::chat_completion(const json& request) {
    return forward_request("/v1/chat/completions",
                           JsonUtils::with_legacy_max_tokens_alias(with_served_model_name(request)));
}

json SGLangServer::completion(const json& request) {
    return forward_request("/v1/completions",
                           JsonUtils::with_legacy_max_tokens_alias(with_served_model_name(request)));
}

json SGLangServer::responses(const json& request) {
    return forward_request("/v1/responses", with_served_model_name(request));
}

void SGLangServer::forward_streaming_request(const std::string& endpoint,
                                             const std::string& request_body,
                                             httplib::DataSink& sink,
                                             bool sse,
                                             long timeout_seconds,
                                             TelemetryCallback telemetry_callback) {
    std::string body = request_body;
    try {
        json request = with_served_model_name(json::parse(request_body));
        if (sse && (endpoint == "/v1/chat/completions" || endpoint == "/v1/completions")) {
            request = JsonUtils::with_legacy_max_tokens_alias(request);
            json& stream_options = request["stream_options"];
            if (!stream_options.is_object()) {
                stream_options = json::object();
            }
            stream_options["include_usage"] = true;
        }
        body = request.dump();
    } catch (const json::exception&) {
        // SGLang reports the malformed body itself.
    }
    WrappedServer::forward_streaming_request(endpoint, body, sink, sse, timeout_seconds,
                                             std::move(telemetry_callback));
}

}  // namespace backends
}  // namespace lemon

namespace lemon {
namespace backends {
namespace sglang {

class SGLangOps : public BackendOps {
public:
    // An environment counts as installed only while load() would run it, so a
    // broken configured profile shows as action required, not as installed.
    InstallCheck check_install(const std::string& backend, bool binary_found) const override {
        (void)binary_found;
        const auto active = read_active_env(layout_for(backend));
        if (!active) return {false, ""};
        try {
            const std::string target = host_target();
            const auto choice = choose_profile(load_profiles_resource(), target, local_profile_path());
            const std::string pin = BackendUtils::get_backend_version(descriptor.recipe, backend);
            if (choice.profile || active_env_serves(choice, active->id, pin, target)) return {true, ""};
            return {false, choice.unavailable_reason};
        } catch (const std::exception& e) {
            return {false, e.what()};
        }
    }

    std::string resolve_version(const std::string& backend,
                                const std::string& file_version) const override {
        const auto active = read_active_env(layout_for(backend));
        return active ? active->id : file_version;
    }

    // Only asked once the host has passed the gfx1151 support check, so the
    // backend stays listed, with the reason it cannot be installed yet and a
    // guide, instead of disappearing as unsupported.
    std::optional<UnavailableState> classify_unavailable(
        const std::string& backend, const std::string& install_error,
        const std::string& default_install_command) const override {
        (void)backend;
        (void)default_install_command;
        static const std::string kGuide = "https://lemonade-server.ai/docs/guide/configuration/sglang/";
        if (!install_error.empty() && needs_gfx1151_cwsr_fix()) {
            return UnavailableState{"action_required", install_error,
                                    "https://lemonade-server.ai/gfx1151_linux.html", false};
        }
        json resource;
        try {
            resource = load_profiles_resource();
        } catch (const std::exception& e) {
            return UnavailableState{"action_required", e.what(), kGuide, false};
        }
        std::string reason;
        for (const auto& target : supported_targets()) {
            const auto choice = choose_profile(resource, target, local_profile_path());
            if (choice.profile) return std::nullopt;
            reason = choice.unavailable_reason;
        }
        return UnavailableState{"action_required", reason, kGuide, false};
    }

    std::optional<std::string> expected_install_version(const std::string& backend) const override {
        if (backend != "rocm") return std::nullopt;
        try {
            const std::string pin = BackendUtils::get_backend_version(descriptor.recipe, backend);
            const auto choice = choose_profile(load_profiles_resource(), host_target(), local_profile_path());
            if (choice.profile) return installed_id(pin, *choice.profile);
            if (choice.unresolved) return installed_id(pin, *choice.unresolved);
            return std::nullopt;
        } catch (const std::exception&) {
            return std::nullopt;
        }
    }
};

std::unique_ptr<WrappedServer> create(const BackendContext& ctx) {
    return make_server<SGLangServer>(ctx);
}

const BackendSpec* spec() {
    static const BackendSpec kSpec = [] {
        BackendSpec spec(descriptor.recipe, descriptor.binary, SGLangServer::get_install_params);
        spec.custom_install_fn = SGLangServer::install;
        spec.custom_uninstall_fn = SGLangServer::uninstall;
        return spec;
    }();
    return &kSpec;
}

const BackendOps* ops() { return single_ops<SGLangOps>(); }

}  // namespace sglang
}  // namespace backends
}  // namespace lemon
