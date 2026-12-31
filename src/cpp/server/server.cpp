#include "lemon/server.h"

#include <lemon/utils/aixlog.hpp>

#include <condition_variable>
#include <future>

#include "lemon/backend_manager.h"
#include "lemon/backends/backend_utils.h"
#include "lemon/cloud_provider_registry.h"
#include "lemon/jobs/job_manager.h"
#include "lemon/model_manager.h"
#include "lemon/models/registry_types.h"
#include "lemon/router.h"
#include "lemon/runtime_config.h"
#include "lemon/server/config_effects.h"
#include "lemon/server/download_manager.h"
#include "lemon/server/http_listener.h"
#include "lemon/server/job_ops.h"
#include "lemon/server/model_json.h"
#include "lemon/server/model_loader.h"
#include "lemon/server/request_middleware.h"
#include "lemon/server/route_registry.h"
#include "lemon/server/router_dispatch.h"
#include "lemon/server/web_ui.h"
#include "lemon/system_metrics_platform.h"
#include "lemon/utils/http_client.h"
#include "lemon/version.h"
#include "telemetry.h"

namespace lemon {

class ModelSourceMonitor {
public:
    explicit ModelSourceMonitor(std::function<void()> on_change)
        : on_change_(std::move(on_change)) {}

    ~ModelSourceMonitor() { stop(); }

    void configure(const RuntimeConfig& config) {
        std::lock_guard<std::mutex> lock(mutex_);
        configure_locked(config.default_model_source() == "auto" && !config.offline());
    }

    std::string preferred_source() const {
        return source_name(preferred_.load());
    }

    std::string default_pull_source(const RuntimeConfig& config) {
        std::unique_lock<std::mutex> lock(mutex_);
        for (;;) {
            if (stopping_) throw std::runtime_error("The server is shutting down");
            const std::string source = config.default_model_source();
            configure_locked(source == "auto" && !config.offline());
            if (!enabled_) return source == "auto" ? preferred_source() : source;
            if (!probe_) {
                if (preferred_ != Source::Unknown) return preferred_source();
                probe_ = std::make_shared<Probe>();
                changed_.notify_all();
            }
            const auto probe = probe_;
            const auto generation = generation_.load();
            changed_.wait(lock, [this, &probe, generation] {
                return generation != generation_ || probe->complete;
            });
            if (generation != generation_) continue;
            if (probe->source == Source::Unknown) {
                throw std::runtime_error(
                    "Neither Hugging Face nor ModelScope responded. Try the pull again.");
            }
            return source_name(probe->source);
        }
    }

    void stop() {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            stopping_ = true;
            ++generation_;
        }
        changed_.notify_all();
        if (worker_.joinable()) worker_.join();
    }

private:
    enum class Source { Unknown, HuggingFace, ModelScope };

    struct Probe {
        bool complete = false;
        Source source = Source::Unknown;
    };

    static const char* source_name(Source source) {
        return source == Source::ModelScope ? "modelscope" : "huggingface";
    }

    void configure_locked(bool enabled) {
        if (stopping_ || enabled_ == enabled) return;
        if (enabled && !worker_.joinable()) {
            worker_ = std::thread([this] { run(); });
        }
        enabled_ = enabled;
        ++generation_;
        preferred_ = Source::Unknown;
        probe_ = enabled ? std::make_shared<Probe>() : nullptr;
        changed_.notify_all();
    }

    void run() {
        std::unique_lock<std::mutex> lock(mutex_);
        while (!stopping_) {
            changed_.wait(lock, [this] { return stopping_ || probe_; });
            if (stopping_) return;

            const auto probe = probe_;
            const auto generation = generation_.load();
            lock.unlock();
            utils::CancelToken cancel;
            cancel.should_cancel = [this, generation] { return generation_ != generation; };
            auto modelscope = std::async(std::launch::async, [&cancel] {
                return probe_model_registry(models::modelscope_descriptor().id, 10, cancel);
            });
            const bool huggingface_reachable =
                probe_model_registry(models::huggingface_descriptor().id, 10, cancel);
            const bool modelscope_reachable = !huggingface_reachable && modelscope.get();
            const Source source = huggingface_reachable ? Source::HuggingFace
                : modelscope_reachable ? Source::ModelScope : Source::Unknown;
            lock.lock();

            if (generation == generation_) {
                if (preferred_.exchange(source) != source) {
                    lock.unlock();
                    LOG(INFO, "ModelRegistry") << "Auto model source selected "
                        << source_name(source) << std::endl;
                    on_change_();
                    lock.lock();
                }
                if (generation == generation_) {
                    probe->source = source;
                    probe->complete = true;
                    probe_.reset();
                    changed_.notify_all();
                }
            }
            if (modelscope.valid()) {
                lock.unlock();
                modelscope.wait();
                lock.lock();
            }
        }
    }

    std::function<void()> on_change_;
    std::atomic<Source> preferred_{Source::Unknown};
    std::atomic<uint64_t> generation_{0};
    std::mutex mutex_;
    std::condition_variable changed_;
    std::shared_ptr<Probe> probe_;
    bool enabled_ = false;
    bool stopping_ = false;
    std::thread worker_;
};

// Each route folder's routes.cpp adds its routes in the order httplib should match them.
void register_openai_text_routes(RouteRegistry& registry, ServerContext& ctx);
void register_openai_audio_routes(RouteRegistry& registry, ServerContext& ctx);
void register_openai_images_routes(RouteRegistry& registry, ServerContext& ctx);
void register_lemonade_models_routes(RouteRegistry& registry, ServerContext& ctx);
void register_openai_models_routes(RouteRegistry& registry, ServerContext& ctx);
void register_lemonade_load_routes(RouteRegistry& registry, ServerContext& ctx);
void register_lemonade_downloads_routes(RouteRegistry& registry, ServerContext& ctx);
void register_lemonade_inference_routes(RouteRegistry& registry, ServerContext& ctx);
void register_lemonade_backends_routes(RouteRegistry& registry, ServerContext& ctx);
void register_lemonade_system_routes(RouteRegistry& registry, ServerContext& ctx);
void register_lemonade_jobs_routes(RouteRegistry& registry, ServerContext& ctx);
void register_lemonade_videos_routes(RouteRegistry& registry, ServerContext& ctx);
void register_llamacpp_routes(RouteRegistry& registry, ServerContext& ctx);
void register_router_routes(RouteRegistry& registry, ServerContext& ctx);
void register_internal_routes(RouteRegistry& registry, ServerContext& ctx);
void register_ollama_routes(RouteRegistry& registry, ServerContext& ctx);
void register_anthropic_routes(RouteRegistry& registry, ServerContext& ctx);
void register_mcp_routes(RouteRegistry& registry, ServerContext& ctx);

Server::Server(std::shared_ptr<RuntimeConfig> config,
               const std::string& cache_dir,
               const std::string& config_dir)
    : config_(config), config_dir_(config_dir),
      model_source_monitor_(std::make_unique<ModelSourceMonitor>([this] {
          model_manager_->invalidate_models_cache();
      })) {
    ctx_.server = this;
    ctx_.config = config_.get();

    config_effects_ = std::make_unique<ConfigEffects>(ctx_);
    ctx_.config_effects = config_effects_.get();
    utils::HttpClient::set_download_rate_limit(config_->download_rate_limit_bytes_per_second());
    utils::HttpClient::set_legacy_global_timeout_seconds(config_->legacy_global_timeout_seconds());
    utils::HttpClient::set_inference_io_idle_timeout_seconds(
        config_->inference_io_idle_timeout_seconds());

    cloud_registry_ = std::make_unique<CloudProviderRegistry>();
    // Seed installed providers from config.json. Runtime keys stay empty
    // until either an env var resolves them per-request or a client POSTs
    // /v1/cloud/auth — by design we never persist secrets to disk.
    {
        nlohmann::json snap = config_->snapshot();
        if (snap.contains("cloud_providers")) {
            cloud_registry_->load_from_config(snap["cloud_providers"]);
        }
    }

    ModelManagerConfig manager_config;
    manager_config.cache_dir = cache_dir;
    manager_config.extra_models_dir = config_->extra_models_dir();
    manager_config.cloud_providers = cloud_registry_.get();
    manager_config.default_model_source = [this]() { return effective_default_model_source(); };
    manager_config.automatic_model_source = [this]() {
        return config_->default_model_source() == "auto";
    };
    manager_config.default_pull_source = [this]() { return wait_for_default_model_source(); };
    manager_config.model_catalogs = [this]() { return config_->model_catalogs(); };
    model_manager_ = std::make_unique<ModelManager>(std::move(manager_config));

    backend_manager_ = std::make_unique<BackendManager>();
    BackendManager::set_global(backend_manager_.get());
    BackendManager::adopt_unchanneled_rocm_installs();

    router_ = std::make_unique<Router>(config_.get(),
                                       model_manager_.get(),
                                       backend_manager_.get());
    router_->set_cloud_registry(cloud_registry_.get());

    // When a router collection is added, edited, or removed (via the API or an
    // on-disk edit), reclaim any routing helper no remaining policy references.
    model_manager_->on_models_changed([this](uint64_t generation) {
        router_->reconcile_routing_helpers(model_manager_->active_helper_models(), generation);
    });

    // Reconcile once at startup so a helper loaded before the first policy
    // change still validates against an authoritative set (see
    // Router::load_model). The helper set and its generation come from one
    // published snapshot, so they cannot disagree the way two separate reads
    // could.
    model_manager_->notify_models_changed();

    model_manager_->on_model_updated([this](const std::string& model_name) {
        if (router_ && router_->is_model_loaded(model_name)) {
            LOG(INFO, "Server") << "Evicting updated model from memory: " << model_name << std::endl;
            router_->unload_model(model_name);
        }
    });

    metrics_platform_ = create_metrics_platform();
    model_json_ = std::make_unique<ModelJson>(model_manager_.get(), router_.get());
    model_loader_ = std::make_unique<ModelLoader>(router_.get(), model_manager_.get());
    downloads_ = std::make_unique<DownloadManager>();
    backend_manager_->set_download_manager(downloads_.get());

    ctx_.router = router_.get();
    ctx_.model_manager = model_manager_.get();
    ctx_.backend_manager = backend_manager_.get();
    ctx_.cloud_registry = cloud_registry_.get();
    ctx_.metrics = metrics_platform_.get();
    ctx_.model_json = model_json_.get();
    ctx_.model_loader = model_loader_.get();
    ctx_.downloads = downloads_.get();

    job_manager_ = std::make_unique<lemon::jobs::JobManager>(
        cache_dir, config_dir, lemon::jobs::build_op_registry(JobOps::build(ctx_)));
    ctx_.job_manager = job_manager_.get();

    LOG(DEBUG, "Server") << "Debug logging enabled - subprocess output will be visible" << std::endl;

    registry_ = std::make_unique<RouteRegistry>();
    ctx_.registry = registry_.get();
    // Pages list routes in registration order. lemonade/models adds the 405 answers for
    // GET models/register and models/check-updates, which must precede openai/models'
    // models/{id} pattern.
    register_openai_text_routes(*registry_, ctx_);
    register_openai_audio_routes(*registry_, ctx_);
    register_openai_images_routes(*registry_, ctx_);
    register_lemonade_models_routes(*registry_, ctx_);
    register_openai_models_routes(*registry_, ctx_);
    register_lemonade_load_routes(*registry_, ctx_);
    register_lemonade_downloads_routes(*registry_, ctx_);
    register_lemonade_inference_routes(*registry_, ctx_);
    register_lemonade_backends_routes(*registry_, ctx_);
    register_lemonade_system_routes(*registry_, ctx_);
    register_lemonade_jobs_routes(*registry_, ctx_);
    register_lemonade_videos_routes(*registry_, ctx_);
    register_llamacpp_routes(*registry_, ctx_);
    register_router_routes(*registry_, ctx_);
    register_internal_routes(*registry_, ctx_);
    register_ollama_routes(*registry_, ctx_);
    register_anthropic_routes(*registry_, ctx_);
    register_mcp_routes(*registry_, ctx_);

    middleware_ = std::make_unique<RequestMiddleware>(config_.get(), registry_.get());
    ctx_.middleware = middleware_.get();
    web_ui_ = std::make_unique<WebUi>(ctx_);
    nexus_manager_ = std::make_unique<NexusManager>(
        config_dir,
        [this](httplib::Server& server) { middleware_->install(server); },
        [this](httplib::Server& server, const std::string& bridge_token) {
            middleware_->install(server, /*mesh_ingress=*/true, bridge_token);
            // Mesh peers arrive on loopback, so the /internal/* control routes must not
            // exist on this listener rather than rely on an admin key that is usually unset.
            registry_->apply_without_internal(server);
            web_ui_->register_routes(server);
        },
        nexus_access::kMeshPort,
        nexus_access::service_catalog(registry_->list(), LEMON_VERSION_STRING), std::nullopt,
        [this](httplib::Server& server) { registry_->apply_without_internal(server); },
        nexus_access::route_permissions(registry_->list()));
    listener_ = std::make_unique<HttpListener>(
        config_.get(), router_.get(),
        [this](httplib::Server& server) {
            middleware_->install(server);
            nexus_manager_->register_routes(server);
            registry_->apply(server);
            web_ui_->register_routes(server);
            middleware_->install_not_found_routes(server);
        },
        [this]() { stop(); }, middleware_->api_key_set(), middleware_->admin_api_key_set());
    ctx_.listener = listener_.get();

    refresh_model_source();
    start_model_cache_warmup();
}

Server::~Server() {
    downloads_->cancel_all();
    model_manager_->cancel_sync();
    stop();
}

std::string Server::effective_default_model_source() const {
    const std::string source = config_->default_model_source();
    return source == "auto" ? model_source_monitor_->preferred_source() : source;
}

std::string Server::wait_for_default_model_source() {
    return model_source_monitor_->default_pull_source(*config_);
}

void Server::refresh_model_source() {
    model_source_monitor_->configure(*config_);
}

void Server::start_model_cache_warmup() {
    if (model_cache_warmup_thread_.joinable()) {
        return;
    }

    try {
        if (backends::BackendUtils::ensure_runtime_pin() != backends::BackendUtils::RuntimePin::Held) {
            LOG(WARNING, "Server") << "Could not lock the pinned TheRock runtime" << std::endl;
        }
    } catch (const std::exception& e) {
        LOG(WARNING, "Server") << "Could not lock the pinned TheRock runtime: " << e.what() << std::endl;
    }

    model_cache_warmup_thread_ = std::thread([this]() {
        try {
            backends::BackendUtils::cleanup_old_therock_versions();
        } catch (const std::exception& e) {
            LOG(WARNING, "Server") << "Old TheRock cleanup failed: " << e.what() << std::endl;
        } catch (...) {
            LOG(WARNING, "Server") << "Old TheRock cleanup failed with unknown error" << std::endl;
        }

        try {
            LOG(DEBUG, "Server") << "Warming model list cache..." << std::endl;
            model_manager_->snapshot();
            LOG(DEBUG, "Server") << "Model list cache warmup complete" << std::endl;
        } catch (const std::exception& e) {
            LOG(WARNING, "Server") << "Model list cache warmup failed: " << e.what() << std::endl;
        } catch (...) {
            LOG(WARNING, "Server") << "Model list cache warmup failed with unknown error" << std::endl;
        }

        if (config_->auto_check_model_updates()) {
            try {
                LOG(DEBUG, "Server") << "Checking downloaded models for updates..." << std::endl;
                auto check_res = model_manager_->check_updates();
                LOG(DEBUG, "Server") << "Model update check complete" << std::endl;

                for (const auto& [model_name, err] : check_res.failed_models) {
                    LOG(WARNING, "Server") << "Model update check failed for " << model_name << ": " << err << std::endl;
                }

                std::vector<std::string> auto_update_targets;
                for (const auto& public_name : check_res.updated_models) {
                    try {
                        std::string canonical_name = model_manager_->resolve_model_name(public_name);
                        ModelInfo info = model_manager_->get_model_info(canonical_name);
                        if (model_manager_->should_auto_update(info)) {
                            auto_update_targets.push_back(public_name);
                        }
                    } catch (...) {}
                }

                if (!auto_update_targets.empty()) {
                    LOG(INFO, "Server") << "Auto-updating " << auto_update_targets.size() << " model(s)..." << std::endl;
                    (void)model_manager_->sync_models(auto_update_targets, /*dry_run=*/false);
                }
            } catch (const std::exception& e) {
                LOG(WARNING, "Server") << "Model update check failed: " << e.what() << std::endl;
            } catch (...) {
                LOG(WARNING, "Server") << "Model update check failed with unknown error" << std::endl;
            }
        } else {
            LOG(DEBUG, "Server")
                << "Automatic model update checks are disabled" << std::endl;
        }

        update_check_done_ = true;
    });
}

void Server::run() {
    listener_->start();
}

void Server::stop() {
    std::lock_guard<std::mutex> lock(stop_mutex_);
    nexus_manager_->stop();
    model_source_monitor_->stop();
    if (listener_->stop()) {
        job_manager_->shutdown();
        LOG(INFO, "Server") << "Unloading models and stopping backend servers..." << std::endl;
        try {
            router_->unload_model();
        } catch (const std::exception& e) {
            LOG(ERROR, "Server") << "Error during cleanup: " << e.what() << std::endl;
        }

        LOG(INFO, "Server") << "Shutting down telemetry queue..." << std::endl;
        lemon::telemetry::shutdown();

        LOG(INFO, "Server") << "Cleanup complete" << std::endl;
    }

    model_manager_->cancel_sync();

    if (model_cache_warmup_thread_.joinable()) {
        model_cache_warmup_thread_.join();
    }

    model_manager_->wait_until_sync_idle();
}

double Server::get_cpu_usage() {
    return metrics_platform_->get_cpu_usage(cpu_stats_mutex_,
                                            last_cpu_stats_.total,
                                            last_cpu_stats_.total_idle);
}

bool Server::should_shutdown() const {
    return listener_->shutdown_requested();
}

void Server::set_shutdown_requested(bool requested) {
    listener_->set_shutdown_requested(requested);
}

bool Server::is_running() const {
    return listener_->is_running();
}

bool Server::startup_failed() const {
    return listener_->startup_failed();
}

void Server::handle_request(const httplib::Request& req, httplib::Response& res) {
    if (!registry_->dispatch(req, res)) {
        res.status = 404;
    }
}

} // namespace lemon
