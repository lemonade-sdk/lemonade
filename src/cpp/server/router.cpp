#include "lemon/router.h"
#include "lemon/cloud_provider_registry.h"
#include "lemon/backends/backend_ops.h"
#include "lemon/backends/backend_registry.h"
#include "lemon/backends/cloud/cloud_server.h"
#include "lemon/backends/configured/backend_builtin_sources.h"
#include "lemon/backends/fastflowlm/fastflowlm_server.h"
#include "lemon/backends/whispercpp/whispercpp_server.h"
#include "lemon/backends/sdcpp/sdcpp_server.h"
#include "lemon/backends/vllm/vllm_server.h"
#include "lemon/server_capabilities.h"
#include "lemon/streaming_proxy.h"
#include "lemon/chat_context.h"
#include "lemon/parallel_requests.h"
#include "lemon/error_types.h"
#include "lemon/model_types.h"
#include "lemon/recipe_options.h"
#include "lemon/auto_tune.h"
#include "telemetry.h"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <iostream>
#include <lemon/model_manager.h>
#include <mutex>
#include <queue>
#include <stdexcept>
#include <thread>
#include "lemon/utils/aixlog.hpp"
#include "lemon/global_vram_monitor.h"
#include "lemon/eviction_engine.h"
#include "lemon/suspend_inhibitor.h"
#include "lemon/utils/http_client.h"
#include "lemon/utils/recipe_arg_resolver.h"

namespace lemon {

namespace {

// Waits like cv.wait(lock, ready), but in short slices when there is a cancel flag, so
// a canceled caller stops waiting instead of blocking until another client's load
// finishes. Returns false when canceled; the load being waited on is not affected.
template <class Ready>
bool wait_unless_canceled(std::condition_variable& cv, std::unique_lock<std::mutex>& lock,
                          Ready ready, std::atomic<bool>* cancel) {
    if (!cancel) {
        cv.wait(lock, ready);
        return true;
    }
    while (!ready()) {
        if (cancel->load()) return false;
        cv.wait_for(lock, std::chrono::milliseconds(25));
    }
    return true;
}

// RAII: holds a suspend-inhibitor refcount for the duration of one inference,
// but only when the feature is enabled in config. Released on scope exit so all
// early-return/exception paths are covered.
class InhibitGuard {
public:
    InhibitGuard(SuspendInhibitor* inhibitor, bool enabled)
        : inhibitor_(enabled ? inhibitor : nullptr) {
        if (inhibitor_) inhibitor_->acquire();
    }
    ~InhibitGuard() {
        if (inhibitor_) inhibitor_->release();
    }
    InhibitGuard(const InhibitGuard&) = delete;
    InhibitGuard& operator=(const InhibitGuard&) = delete;

private:
    SuspendInhibitor* inhibitor_;
};

// Only OpenAI output-delta events count. Generic SSE payloads, keepalives,
// request state, usage and complete/cumulative "response" fields are not tokens.
void observe_stream_content(LiveThroughput::Request& live, const json& event) {
    if (!event.is_object()) return;

    const auto object = event.value("object", std::string{});
    if (object == "chat.completion.chunk" || object == "text_completion") {
        if (!event.contains("choices") || !event["choices"].is_array()) return;
        for (const auto& choice : event["choices"]) {
            if (!choice.is_object()) continue;
            if (object == "text_completion") {
                if (choice.contains("text") && choice["text"].is_string())
                    live.observe(choice["text"].get_ref<const std::string&>());
                continue;
            }
            if (!choice.contains("delta") || !choice["delta"].is_object()) continue;
            const auto& delta = choice["delta"];
            for (const auto* field : {"content", "reasoning_content", "thinking"}) {
                if (delta.contains(field) && delta[field].is_string())
                    live.observe(delta[field].get_ref<const std::string&>());
            }
            if (delta.contains("tool_calls") && delta["tool_calls"].is_array()) {
                for (const auto& call : delta["tool_calls"]) {
                    if (call.is_object() && call.contains("function") && call["function"].is_object()) {
                        const auto& function = call["function"];
                        if (function.contains("arguments") && function["arguments"].is_string())
                            live.observe(function["arguments"].get_ref<const std::string&>());
                    }
                }
            }
        }
        return;
    }

    const auto type = event.value("type", std::string{});
    if (type == "response.output_text.delta" || type == "response.reasoning_text.delta" ||
        type == "response.function_call_arguments.delta") {
        if (event.contains("delta") && event["delta"].is_string())
            live.observe(event["delta"].get_ref<const std::string&>());
    }
}

// Backends can serve images, videos and meshes, so the IImageServer cast alone
// is not sufficient. Returns an error to send back, or null to go ahead.
json reject_video_or_mesh_model(const WrappedServer* server) {
    const auto type = server->get_model_type();
    if (type != ModelType::VIDEO && type != ModelType::MESH) {
        return nullptr;
    }
    return ErrorResponse::from_exception(InvalidRequestException(
        "model '" + server->get_model_name() + "' is a " + model_type_to_string(type) +
        " model, not an image model"));
}

} // namespace

Router::Router(RuntimeConfig* config, ModelManager* model_manager, BackendManager* backend_manager)
    : config_(config), model_manager_(model_manager), backend_manager_(backend_manager) {

    int max = config_->max_loaded_models();
    if (max == -1) {
    LOG(DEBUG, "Router") << "Max loaded models per type: unlimited" << std::endl;
    } else {
    LOG(DEBUG, "Router") << "Max loaded models per type: " << max << std::endl;
    }

    vram_monitor_ = std::make_unique<GlobalVramMonitor>();
    eviction_engine_ = std::make_unique<EvictionEngine>(this, vram_monitor_.get());
    suspend_inhibitor_ = create_suspend_inhibitor();
    reclaim_executor_ = std::make_shared<RoutingHelperReclaimExecutor>(
        [this](const std::string& model_name) { reclaim_stale_helper_if_idle(model_name); });

    // Always start the monitor/engine threads; they are cheap no-ops until the
    // user opts in. The monitor skips the VRAM poll when auto_evict is disabled,
    // and the engine's per-server check skips models that haven't opted in.
    // (auto_evict can be toggled at runtime via /internal/set, so we cannot gate
    // thread creation on the construction-time config value.)
    vram_monitor_->start();
    eviction_engine_->start();
}

Router::~Router() {
    LOG(DEBUG, "Router") << "Destructor: stopping monitors and unloading all models" << std::endl;
    if (eviction_engine_) eviction_engine_->stop();
    if (vram_monitor_) vram_monitor_->stop();
    // Wake any reclaim task blocked waiting for the residency slot, then join the
    // executor before we tear down the state its tasks touch.
    {
        std::lock_guard<std::mutex> lock(load_mutex_);
        reclaim_shutdown_ = true;
    }
    load_cv_.notify_all();
    if (reclaim_executor_) reclaim_executor_->stop();
    unload_model("");  // Unload all
}

void Router::set_cloud_registry(CloudProviderRegistry* registry) {
    cloud_registry_ = registry;
}

WrappedServer* Router::find_server_by_model_name(const std::string& model_name) const {
    WrappedServer* unavailable_match = nullptr;
    for (const auto& server : loaded_servers_) {
        if (server->get_model_name() != model_name) {
            continue;
        }
        if (server->is_backend_alive()) {
            return server.get();
        }
        if (!unavailable_match) {
            unavailable_match = server.get();
        }
    }
    return unavailable_match;
}

std::string Router::resolve_model_name(const std::string& model_name) const {
    return model_name.empty() ? model_name : model_manager_->resolve_model_name(model_name);
}

std::uint64_t Router::models_generation() const { return model_manager_->models_generation(); }

std::optional<ModelInfo> Router::try_get_model_info(const std::string& model_name) const {
    if (model_name.empty()) {
        return std::nullopt;
    }
    try {
        if (!model_manager_->model_exists(model_name)) {
            return std::nullopt;
        }
        return model_manager_->get_model_info(model_name);
    } catch (...) {
        return std::nullopt;
    }
}

WrappedServer* Router::get_most_recent_server() const {
    auto most_recent_in_class = [this](ResidencyClass residency_class) {
        WrappedServer* most_recent = nullptr;
        for (const auto& server : loaded_servers_) {
            if (!server->is_backend_alive() ||
                server->get_residency_class() != residency_class) {
                continue;
            }
            if (!most_recent ||
                server->get_last_access_time() > most_recent->get_last_access_time()) {
                most_recent = server.get();
            }
        }
        return most_recent;
    };

    // Internal routing dependencies must not become the implicit user-facing
    // model merely because the classifier ran immediately before dispatch.
    if (auto* standard = most_recent_in_class(ResidencyClass::Standard)) {
        return standard;
    }
    return most_recent_in_class(ResidencyClass::RoutingHelper);
}

void Router::prune_unavailable_servers_locked() {
    std::vector<WrappedServer*> unavailable;
    for (const auto& server : loaded_servers_) {
        if (!server->is_backend_alive()) {
            unavailable.push_back(server.get());
        }
    }

    for (auto* server : unavailable) {
        LOG(WARNING, "Router") << "Pruning unavailable backend for model: "
                                << server->get_model_name()
                                << " (state=" << server->get_backend_health_state() << ")"
                                << std::endl;
        evict_server(server);
    }
}

bool Router::is_watchdog_reset_response(const json& response) const {
    if (!response.is_object() || !response.contains("error") || !response["error"].is_object()) {
        return false;
    }

    const auto& error = response["error"];
    if (error.contains("code") && error["code"] == "backend_watchdog_reset") {
        return true;
    }
    if (error.contains("details") && error["details"].is_object() &&
        error["details"].contains("code") &&
        error["details"]["code"] == "backend_watchdog_reset") {
        return true;
    }

    if (error.contains("message") && error["message"].is_string()) {
        std::string message = error["message"].get<std::string>();
        std::string lowered = message;
        std::transform(lowered.begin(), lowered.end(), lowered.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        if (lowered.find("compute error") != std::string::npos ||
            lowered.find("gpu hang") != std::string::npos) {
            return true;
        }
    }

    return false;
}

bool Router::reload_model_after_watchdog_reset(const std::string& requested_model, const RecipeOptions& options, uint64_t failed_instance_id) {
    try {
        LOG(WARNING, "Router") << "Reloading model after backend watchdog reset: "
                                << requested_model << std::endl;
        const std::string canonical_model_name = resolve_model_name(requested_model);
        auto info = model_manager_->get_model_info(canonical_model_name);
        bool was_pinned = false;
        ResidencyClass was_residency_class = ResidencyClass::Standard;
        {
            std::unique_lock<std::mutex> lock(load_mutex_);
            while (is_loading_) {
                load_cv_.wait(lock);
            }
            auto* existing = find_server_by_model_name(canonical_model_name);
            if (existing) {
                if (failed_instance_id != 0 && existing->get_instance_id() != failed_instance_id) {
                    LOG(INFO, "Router") << "Model '" << requested_model
                                        << "' already reloaded by another thread. Skipping reload."
                                        << std::endl;
                    return true;
                }
                was_pinned = existing->is_pinned();
                was_residency_class = existing->get_residency_class();
            }
        }
        load_model(canonical_model_name, info, options, true, false, was_pinned,
                   load_purpose_for_residency_class(was_residency_class));
        return true;
    } catch (const std::exception& e) {
        LOG(ERROR, "Router") << "Automatic reload after watchdog reset failed for "
                              << requested_model << ": " << e.what() << std::endl;
        return false;
    }
}

// Slot/eviction policy for a recipe, from its descriptor (default Standard).
// This is the recipe-static policy used for pre-load slot decisions.
static SlotPolicy slot_policy_for_recipe(const std::string& recipe) {
    if (const auto* desc = backends::descriptor_for(recipe)) {
        return desc->slot_policy;
    }
    return SlotPolicy::Standard;
}

static bool is_unmetered_recipe(const std::string& recipe) {
    return slot_policy_for_recipe(recipe) == SlotPolicy::Unmetered;
}

// Non-streaming responses report counts and speed in backend-specific places: llama.cpp in a
// "timings" block, FLM and OpenAI-style backends inside "usage".
static nlohmann::json usage_and_speed(const json& response, telemetry::InferenceSpan& span) {
    auto perf = StreamingProxy::extract_telemetry(response);
    if (perf.time_to_first_token > 0) {
        span.set_attribute("llm.performance.time_to_first_token", perf.time_to_first_token);
    }
    if (perf.tokens_per_second > 0) {
        span.set_attribute("llm.performance.tokens_per_second", perf.tokens_per_second);
    }
    return StreamingProxy::usage_payload(perf);
}

int Router::count_servers_in_pool(ModelType type,
                                  ResidencyClass residency_class,
                                  const std::string& model_name) const {
    int count = 0;
    for (const auto& server : loaded_servers_) {
        // Unmetered backends (cloud) consume no local memory and therefore do
        // not consume either a standard or routing-helper capacity slot.
        if (is_unmetered_recipe(server->get_recipe_options().get_recipe())) {
            continue;
        }
        if (server->is_backend_alive() &&
            same_residency_pool(server->get_model_type(),
                                server->get_residency_class(),
                                server->get_model_name(),
                                type,
                                residency_class,
                                model_name)) {
            count++;
        }
    }
    return count;
}

WrappedServer* Router::find_lru_server_in_pool(
    ModelType type,
    ResidencyClass residency_class,
    const std::string& model_name) const {
    WrappedServer* lru = nullptr;

    for (const auto& server : loaded_servers_) {
        // Unmetered backends (cloud) are not eviction candidates; they have no
        // local memory cost and retain provider/upstream bindings while warm.
        if (is_unmetered_recipe(server->get_recipe_options().get_recipe())) {
            continue;
        }
        if (server->is_backend_alive() &&
            same_residency_pool(server->get_model_type(),
                                server->get_residency_class(),
                                server->get_model_name(),
                                type,
                                residency_class,
                                model_name)) {
            if (server->is_pinned()) {
                continue;
            }
            if (!lru || server->get_last_access_time() < lru->get_last_access_time()) {
                lru = server.get();
            }
        }
    }

    return lru;
}

void Router::ensure_residency_capacity(
    ModelType type,
    ResidencyClass residency_class,
    const std::string& model_name) {
    const int limit = residency_limit(residency_class, config_->max_loaded_models());
    if (limit == -1 || count_servers_in_pool(type, residency_class, model_name) < limit) {
        return;
    }

    WrappedServer* lru = find_lru_server_in_pool(type, residency_class, model_name);
    if (!lru) {
        throw SlotsPinnedException(residency_pool_to_string(type, residency_class));
    }

    LOG(INFO, "Router") << "Slot limit reached for pool "
                         << residency_pool_to_string(type, residency_class)
                         << ", evicting LRU: " << lru->get_model_name() << std::endl;
    evict_server(lru);
}

void Router::transition_server_residency_locked(
    WrappedServer* server,
    ResidencyClass requested_residency_class) {
    if (!server || server->get_residency_class() == requested_residency_class) {
        return;
    }

    if (requested_residency_class == ResidencyClass::RoutingHelper &&
        server->get_residency_class() == ResidencyClass::Standard &&
        active_policy_helper_models_.count(server->get_model_name()) == 0) {
        return;
    }

    if (!is_unmetered_recipe(server->get_recipe_options().get_recipe())) {
        // Admit into the destination pool before changing the live role. Standard
        // admission remains type-wide; helper admission is keyed by model name.
        ensure_residency_capacity(
            server->get_model_type(), requested_residency_class,
            server->get_model_name());
    }

    const ResidencyClass previous = server->get_residency_class();
    server->set_residency_class(requested_residency_class);

    LOG(INFO, "Router") << "Changed loaded model " << server->get_model_name()
                         << " residency from "
                         << residency_class_to_string(previous)
                         << " to "
                         << residency_class_to_string(requested_residency_class)
                         << std::endl;
}

bool Router::ensure_loaded_model_residency(
    const std::string& model_name,
    LoadPurpose load_purpose,
    std::atomic<bool>* cancel) {
    return ensure_loaded_model_residency_canonical(
        resolve_model_name(model_name), load_purpose, cancel);
}

bool Router::ensure_loaded_model_residency_canonical(
    const std::string& canonical_model_name,
    LoadPurpose load_purpose,
    std::atomic<bool>* cancel) {
    const ResidencyClass requested_residency_class =
        residency_class_for_load_purpose(load_purpose);

    std::unique_lock<std::mutex> lock(load_mutex_);
    WrappedServer* reusable = nullptr;
    const bool ready = wait_unless_canceled(load_cv_, lock, [&] {
        if (exclusive_active_ && exclusive_owner_ != std::this_thread::get_id()) {
            return false;
        }
        if (!is_loading_) return true;

        auto* existing = find_server_by_model_name(canonical_model_name);
        if (existing && existing->is_backend_alive() &&
            existing->get_residency_class() == requested_residency_class) {
            reusable = existing;
            return true;
        }
        return false;
    }, cancel);
    if (!ready) throw std::runtime_error("load cancelled");

    if (reusable) {
        reusable->update_access_time();
        return true;
    }

    prune_unavailable_servers_locked();

    WrappedServer* existing =
        find_server_by_model_name(canonical_model_name);
    if (!existing || !existing->is_backend_alive()) {
        return false;
    }

    transition_server_residency_locked(
        existing, requested_residency_class);
    existing->update_access_time();
    return true;
}

void Router::reconcile_routing_helpers(const std::set<std::string>& needed_helper_models,
                                       uint64_t generation) {
    // Canonicalize the policy-authored names outside the lock so they match the
    // (already-canonical) live WrappedServer::get_model_name() during eviction.
    std::set<std::string> needed;
    for (const auto& model : needed_helper_models) {
        needed.insert(resolve_model_name(model));
    }
    apply_routing_helper_reconcile(std::move(needed), generation);
}

Router::RoutingHelperLease::RoutingHelperLease(
    Router* router, std::set<std::string> model_names)
    : router_(router), model_names_(std::move(model_names)) {}

Router::RoutingHelperLease::~RoutingHelperLease() {
    reset();
}

Router::RoutingHelperLease::RoutingHelperLease(
    RoutingHelperLease&& other) noexcept
    : router_(other.router_), model_names_(std::move(other.model_names_)) {
    other.router_ = nullptr;
}

Router::RoutingHelperLease& Router::RoutingHelperLease::operator=(
    RoutingHelperLease&& other) noexcept {
    if (this != &other) {
        reset();
        router_ = other.router_;
        model_names_ = std::move(other.model_names_);
        other.router_ = nullptr;
    }
    return *this;
}

void Router::RoutingHelperLease::reset() noexcept {
    if (router_) {
        router_->release_transient_routing_helpers(model_names_);
        router_ = nullptr;
        model_names_.clear();
    }
}

Router::RoutingHelperLease Router::lease_transient_routing_helpers(
    const std::vector<std::string>& model_names) {
    std::set<std::string> canonical_models;
    for (const auto& model : model_names) {
        canonical_models.insert(resolve_model_name(model));
    }

    return lease_transient_routing_helpers_canonical(std::move(canonical_models));
}

Router::RoutingHelperLease Router::lease_transient_routing_helpers_canonical(
    std::set<std::string> canonical_models) {
    if (canonical_models.empty()) {
        return {};
    }

    {
        std::lock_guard<std::mutex> lock(load_mutex_);
        for (const auto& model : canonical_models) {
            ++transient_helper_refcounts_[model];
            WrappedServer* server = find_server_by_model_name(model);
            if (server && server->get_residency_class() == ResidencyClass::RoutingHelper) {
                server->clear_pending_stale();
            }
        }
        rebuild_needed_helper_models_locked();
    }

    return RoutingHelperLease(this, std::move(canonical_models));
}

void Router::release_transient_routing_helpers(
    const std::set<std::string>& model_names) noexcept {
    try {
        std::vector<std::string> no_longer_needed;
        std::shared_ptr<RoutingHelperReclaimExecutor> executor;
        {
            std::unique_lock<std::mutex> lock(load_mutex_);
            for (const auto& model : model_names) {
                auto it = transient_helper_refcounts_.find(model);
                if (it == transient_helper_refcounts_.end()) {
                    continue;
                }
                if (--it->second == 0) {
                    transient_helper_refcounts_.erase(it);
                    if (active_policy_helper_models_.count(model) == 0) {
                        no_longer_needed.push_back(model);
                    }
                }
            }
            rebuild_needed_helper_models_locked();

            if (!is_loading_ &&
                (!exclusive_active_ || exclusive_owner_ == std::this_thread::get_id())) {
                prune_stale_routing_helpers_locked();
            } else {
                executor = reclaim_executor_;
            }
        }

        if (executor) {
            for (const auto& model : no_longer_needed) {
                executor->post(model);
            }
        }
    } catch (const std::exception& e) {
        LOG(ERROR, "Router") << "Failed to release transient routing helpers: "
                              << e.what() << std::endl;
    } catch (...) {
        LOG(ERROR, "Router") << "Failed to release transient routing helpers"
                              << std::endl;
    }
}

void Router::rebuild_needed_helper_models_locked() {
    // Reconciliation and active transient leases share one authoritative needed set.
    needed_helper_models_ = active_policy_helper_models_;
    for (const auto& [model, refcount] : transient_helper_refcounts_) {
        if (refcount > 0) {
            needed_helper_models_.insert(model);
        }
    }
}

void Router::apply_routing_helper_reconcile(std::set<std::string> needed, uint64_t generation) {
    std::unique_lock<std::mutex> lock(load_mutex_);

    // Discard a notification that lost a race to a newer one. Policy callbacks can
    // run concurrently and finish out of order; republishing an older set would
    // resurrect helpers a newer policy already dropped (or drop ones it re-added).
    // The newest generation always carries the final registry state, so keeping
    // only the highest generation converges on the authoritative set.
    if (generation <= last_reconcile_generation_) {
        return;
    }
    last_reconcile_generation_ = generation;

    // Publish the authoritative set immediately, even while a load is in flight.
    // A helper's backend loads with load_mutex_ released, so a concurrent load
    // re-acquires the lock at completion and validates against this fresh set
    // (see load_model) — closing the load-versus-policy-change race without a
    // timer. Deferring the publish behind the wait below would let that load
    // commit an already-obsolete helper.
    active_policy_helper_models_ = std::move(needed);
    rebuild_needed_helper_models_locked();

    // Only the eviction pass must wait for a quiet slot: evict_server mutates
    // loaded_servers_ and blocks on request drain, neither of which is safe to
    // interleave with an in-flight load.
    load_cv_.wait(lock, [&] {
        return !is_loading_ &&
               (!exclusive_active_ ||
                exclusive_owner_ == std::this_thread::get_id());
    });
    prune_stale_routing_helpers_locked();
}

void Router::prune_stale_routing_helpers_locked() {
    // Collect first; evict_server mutates loaded_servers_.
    std::vector<WrappedServer*> stale;
    for (const auto& server : loaded_servers_) {
        if (!server->is_backend_alive() ||
            server->get_residency_class() != ResidencyClass::RoutingHelper) {
            continue;
        }
        if (reclaim_or_defer_helper_locked(server.get())) {
            stale.push_back(server.get());
        }
    }

    for (auto* server : stale) {
        LOG(INFO, "Router") << "Routing helper " << server->get_model_name()
                            << " referenced by no policy or validation request, evicting"
                            << std::endl;
        evict_server(server);
    }
}

bool Router::reclaim_or_defer_helper_locked(WrappedServer* server) {
    // A user pin is an explicit "keep" and a policy re-adding the model both
    // cancel a pending reclaim; only a still-stale helper is a candidate.
    if (!routing_helper_no_longer_needed(server->get_model_name(),
                                         ResidencyClass::RoutingHelper,
                                         server->is_pinned())) {
        server->clear_pending_stale();
        return false;
    }
    // Atomically: if the helper is still busy, arm the release-triggered reclaim
    // (evicting now would block on the request drain); if it went idle in the
    // meantime, report so the caller evicts it directly. Doing both under one
    // state lock closes the check-then-arm lost-wakeup race.
    if (server->mark_pending_stale_if_busy()) {
        return false;
    }
    return true;
}

void Router::reclaim_stale_helper_if_idle(const std::string& model_name) {
    std::unique_lock<std::mutex> lock(load_mutex_);

    while (true) {
        // Wait for the residency slot to clear rather than giving up and relying
        // on a later prune (not guaranteed to run when the load / exclusive
        // session ends). The wait is broken on shutdown so the executor worker
        // can drain and join.
        load_cv_.wait(lock, [&] {
            return reclaim_shutdown_ ||
                   (!is_loading_ &&
                    (!exclusive_active_ || exclusive_owner_ == std::this_thread::get_id()));
        });
        if (reclaim_shutdown_) {
            return;
        }

        WrappedServer* server = find_server_by_model_name(model_name);
        if (!server || !server->is_backend_alive() ||
            server->get_residency_class() != ResidencyClass::RoutingHelper) {
            return;
        }

        // Rescued (pin / re-added) or still busy: the shared helper cancels or
        // re-arms the reclaim and reports there is nothing to evict right now.
        if (!reclaim_or_defer_helper_locked(server)) {
            return;
        }

        // Stale and idle at the decision above. Commit the eviction atomically; a
        // request that slipped in between rescues the model and this returns false.
        if (server->try_evict_if_idle()) {
            server->clear_pending_stale();
            LOG(INFO, "Router") << "Routing helper " << model_name
                                << " released and referenced by no policy or validation request, evicting"
                                << std::endl;
            evict_server(server);
            return;
        }

        // A request rescued the model between the idle decision and the commit.
        // This reclaim already consumed the pending intent when it was dispatched,
        // so we must restore it: re-arm if the helper is busy again. If it went
        // idle within this window, mark_pending_stale_if_busy reports so and we
        // retry the commit immediately instead of opening a fresh check/arm gap.
        if (server->mark_pending_stale_if_busy()) {
            return;
        }
    }
}

void Router::install_reclaim_notifier(WrappedServer* server) {
    std::weak_ptr<RoutingHelperReclaimExecutor> weak_executor = reclaim_executor_;
    std::string model_name = server->get_model_name();
    server->set_reclaim_notifier([weak_executor, model_name] {
        if (auto executor = weak_executor.lock()) {
            executor->post(model_name);
        }
    });
}

bool Router::is_needed_helper_locked(const std::string& canonical_model_name) const {
    return needed_helper_models_.count(canonical_model_name) != 0;
}

bool Router::routing_helper_no_longer_needed(const std::string& canonical_model_name,
                                             ResidencyClass requested_residency_class,
                                             bool pinned) const {
    // Only routing helpers are subject to policy churn; a pin is an explicit
    // "keep" that outranks it. Any other backend is never considered stale.
    if (requested_residency_class != ResidencyClass::RoutingHelper || pinned) {
        return false;
    }
    return !is_needed_helper_locked(canonical_model_name);
}

bool Router::should_skip_nuclear_retry_for_transient_helper_locked(
    const std::string& canonical_model_name,
    ResidencyClass requested_residency_class) const {
    if (requested_residency_class != ResidencyClass::RoutingHelper) {
        return false;
    }

    auto transient = transient_helper_refcounts_.find(canonical_model_name);
    return active_policy_helper_models_.count(canonical_model_name) == 0 &&
           transient != transient_helper_refcounts_.end() && transient->second > 0;
}

bool Router::has_npu_server() const {
    for (const auto& server : loaded_servers_) {
        if (server->is_backend_alive() && (server->get_device_type() & DEVICE_NPU)) {
            return true;
        }
    }
    return false;
}

WrappedServer* Router::find_npu_server() const {
    for (const auto& server : loaded_servers_) {
        if (server->is_backend_alive() && (server->get_device_type() & DEVICE_NPU)) {
            return server.get();
        }
    }
    return nullptr;
}

WrappedServer* Router::find_npu_server_by_recipe(const std::string& recipe) const {
    for (const auto& server : loaded_servers_) {
        if (server->is_backend_alive() &&
            (server->get_device_type() & DEVICE_NPU) &&
            server->get_recipe_options().get_recipe() == recipe) {
            return server.get();
        }
    }
    return nullptr;
}

WrappedServer* Router::find_coexisting_server_by_type(ModelType type) const {
    for (const auto& server : loaded_servers_) {
        if (server->is_backend_alive() &&
            slot_policy_for_recipe(server->get_recipe_options().get_recipe()) ==
                SlotPolicy::CoexistByType &&
            server->get_model_type() == type) {
            return server.get();
        }
    }
    return nullptr;
}

// Helper: Evict all NPU servers
void Router::evict_all_npu_servers() {
    std::vector<WrappedServer*> npu_servers;
    for (const auto& server : loaded_servers_) {
        if (server->is_backend_alive() && (server->get_device_type() & DEVICE_NPU)) {
            npu_servers.push_back(server.get());
        }
    }
    for (auto* server : npu_servers) {
        LOG(INFO, "Router") << "Evicting NPU server: " << server->get_model_name() << std::endl;
        evict_server(server);
    }
}

void Router::enforce_host_exclusivity_locked(SlotPolicy incoming, const std::string& model, ResidencyClass residency) {
    if (incoming == SlotPolicy::Unmetered) return;
    std::vector<WrappedServer*> displaced;
    for (const auto& server : loaded_servers_) {
        if (!server->is_backend_alive()) continue;
        const auto policy = server->effective_slot_policy(server->get_recipe_options());
        if (policy == SlotPolicy::Unmetered ||
            (incoming != SlotPolicy::ExclusiveHost && policy != SlotPolicy::ExclusiveHost)) continue;
        if (server->is_busy() || should_reject_residency_displacement(residency, server->get_residency_class()))
            throw RouterResidencyConflictException(model, server->get_model_name(), "backend requires exclusive host access");
        displaced.push_back(server.get());
    }
    for (auto* server : displaced) {
        evict_server(server, EVICTION_TIMEOUT);
        if (std::any_of(loaded_servers_.begin(), loaded_servers_.end(),
            [server](const auto& item) { return item.get() == server; }))
            throw std::runtime_error("Host-exclusive admission could not evict resident model");
    }
}

void Router::evict_server(WrappedServer* server, int timeout_seconds) {
    if (!server) return;

    std::string model_name = server->get_model_name();
    LOG(INFO, "Router") << "Evicting model: " << model_name << std::endl;

    // Wait for any ongoing inference to complete. For watchdog-reset/dead
    // backends the wait is bounded so recovery can continue, but the object must
    // not be destroyed while a request thread may still be using this raw
    // pointer. In that case we leave a tombstoned server in loaded_servers_;
    // future prune/load calls will remove it once the request unwinds.
    const int wait_timeout = server->is_backend_alive() ? timeout_seconds : EVICTION_TIMEOUT;
    const bool idle = server->wait_until_not_busy(wait_timeout);
    if (!idle) {
        LOG(WARNING, "Router") << "Deferring eviction for model " << model_name
                                << " because requests are still unwinding after "
                                << EVICTION_TIMEOUT << "s (state="
                                << server->get_backend_health_state() << ")"
                                << std::endl;
        return;
    }

    server->unload();

    // Remove from vector
    loaded_servers_.erase(
        std::remove_if(loaded_servers_.begin(), loaded_servers_.end(),
                      [server](const std::unique_ptr<WrappedServer>& s) {
                          return s.get() == server;
                      }),
        loaded_servers_.end()
    );

    LOG(INFO, "Router") << "Evicted model: " << model_name << std::endl;
}

void Router::evict_all_servers() {
    LOG(INFO, "Router") << "Evicting all models (" << loaded_servers_.size() << " total)" << std::endl;

    // Copy raw pointers first; evict_server may erase entries and move
    // unique_ptrs inside the vector, but the pointed-to WrappedServer objects
    // remain stable until their individual eviction completes. Busy/dead
    // servers are safely left as tombstones for a later prune pass.
    std::vector<WrappedServer*> servers;
    servers.reserve(loaded_servers_.size());
    for (const auto& server : loaded_servers_) {
        servers.push_back(server.get());
    }

    for (auto* server : servers) {
        evict_server(server, EVICTION_TIMEOUT);
    }

    LOG(INFO, "Router") << "Evict all completed. Remaining tombstoned models: "
                         << loaded_servers_.size() << std::endl;
}

void Router::simulate_vram_pressure(double pct) {
    if (vram_monitor_) {
        vram_monitor_->simulate_pressure(pct);
    }
}

std::unique_ptr<WrappedServer> Router::create_backend_server(const ModelInfo& model_info, const RecipeOptions* options) {
    std::string log_level = config_->log_level();

    backends::BackendContext ctx;
    ctx.log_level = log_level;
    ctx.model_manager = model_manager_;
    ctx.backend_manager = backend_manager_;
    ctx.cloud_registry = cloud_registry_;
    ctx.model_info = &model_info;
    if (model_info.recipe == "llamacpp" && options) {
        const auto backend = options->get_option("llamacpp_backend");
        if (backend.is_string()) ctx.backend_selector = backend.get<std::string>();
    }

    // The backend registry binds each recipe to its create() (see LEMON_BACKENDS).
    std::unique_ptr<WrappedServer> new_server = backends::create_server(model_info.recipe, ctx);
    if (new_server) {
        LOG(DEBUG, "Router") << "Created backend for recipe '" << model_info.recipe
                             << "' via registry" << std::endl;
        return new_server;
    }

    if (backends::builtin_source_declares_recipe(model_info.recipe))
        throw std::logic_error("Builtin backend recipe has no registration: " + model_info.recipe);

    // Unknown recipe: fall back to llamacpp, preserving the historical default.
    LOG(DEBUG, "Router") << "No registered backend for recipe '" << model_info.recipe
                         << "', defaulting to LlamaCpp" << std::endl;
    auto fallback = backends::create_server("llamacpp", ctx);
    if (!fallback) throw std::logic_error("Finalized llama.cpp backend unavailable");
    return fallback;
}

bool Router::begin_exclusive(std::atomic<bool>* cancel) {
    std::unique_lock<std::mutex> lock(load_mutex_);
    exclusive_active_ = true;
    exclusive_owner_ = std::this_thread::get_id();
    while (true) {
        if (cancel && cancel->load()) {
            exclusive_active_ = false;
            exclusive_owner_ = std::thread::id{};
            exclusive_cv_.notify_all();
            load_cv_.notify_all();
            return false;
        }
        if (is_loading_) {
            load_cv_.wait_for(lock, std::chrono::milliseconds(25));
            continue;
        }
        bool busy = false;
        for (const auto& server : loaded_servers_) {
            if (server->is_busy()) {
                busy = true;
                break;
            }
        }
        if (!busy) break;
        lock.unlock();
        std::this_thread::sleep_for(std::chrono::milliseconds(25));
        lock.lock();
    }
    exclusive_cv_.notify_all();
    load_cv_.notify_all();
    return true;
}

void Router::end_exclusive() {
    std::lock_guard<std::mutex> lock(load_mutex_);
    exclusive_active_ = false;
    exclusive_owner_ = std::thread::id{};
    exclusive_cv_.notify_all();
    load_cv_.notify_all();
}

void Router::wait_for_slot_clearance(std::unique_lock<std::mutex>& lock) {
    exclusive_cv_.wait(lock, [&] {
        return !exclusive_active_ || exclusive_owner_ == std::this_thread::get_id();
    });
}

std::map<std::string, bool> Router::snapshot_loaded_models() const {
    std::lock_guard<std::mutex> lock(load_mutex_);
    std::map<std::string, bool> models;
    for (const auto& server : loaded_servers_)
        if (server->is_backend_alive()) models[server->get_model_name()] = server->is_pinned();
    return models;
}

std::map<std::string, json> Router::unload_job_models(const std::map<std::string, int>& owned_live,
                                                      const std::map<std::string, bool>& snapshot_pins) {
    std::unique_lock<std::mutex> lock(load_mutex_);
    wait_for_slot_clearance(lock);
    std::map<std::string, int> resolved_owned;
    for (const auto& kv : owned_live) resolved_owned[resolve_model_name(kv.first)] = kv.second;
    std::map<std::string, json> captured;
    std::vector<WrappedServer*> victims;
    for (const auto& server : loaded_servers_) {
        if (!server->is_backend_alive()) continue;
        const std::string name = server->get_model_name();
        auto pin_it = snapshot_pins.find(name);
        if (pin_it != snapshot_pins.end()) {
            if (server->is_pinned() != pin_it->second) server->set_pinned(pin_it->second);
            continue;
        }
        auto own_it = resolved_owned.find(name);
        if (own_it == resolved_owned.end()) continue;
        if (server->get_process_id() != own_it->second) continue;
        captured[name] = {{"options", server->get_recipe_options().to_json()},
                          {"pinned", server->is_pinned()}};
        victims.push_back(server.get());
    }
    for (auto* victim : victims) {
        if (victim->is_pinned()) victim->set_pinned(false);
        LOG(INFO, "Router") << "Reconcile-unload of job-loaded model: "
                            << victim->get_model_name() << std::endl;
        evict_server(victim);
    }
    return captured;
}

int Router::loaded_model_pid(const std::string& model_name) const {
    std::lock_guard<std::mutex> lock(load_mutex_);
    WrappedServer* server = find_server_by_model_name(resolve_model_name(model_name));
    return server && server->is_backend_alive() ? server->get_process_id() : -1;
}

std::string Router::canonical_model_name(const std::string& model_name) const {
    std::lock_guard<std::mutex> lock(load_mutex_);
    return resolve_model_name(model_name);
}

void Router::load_model(const std::string& model_name,
                        const ModelInfo& model_info,
                        RecipeOptions options,
                        bool do_not_upgrade,
                        bool allow_reload_on_option_change,
                        std::optional<bool> pinned,
                        LoadPurpose load_purpose,
                        std::atomic<bool>* cancel_flag) {
    if (!is_router_collection_recipe(model_info.recipe) &&
        has_label(model_info.labels, "on-demand")) {
        throw ModelLoadRefusedException("On-demand models do not support persistent loading");
    }
    const std::string canonical_model_name = resolve_model_name(model_name);
    const ResidencyClass requested_residency_class =
        residency_class_for_load_purpose(load_purpose);
    RecipeOptions effective_options = resolve_effective_options(model_info, options);

    if (const auto* ops = backends::ops_for(model_info.recipe)) {
        const std::string refusal = ops->validate_load(model_info);
        if (!refusal.empty()) {
            throw ModelLoadRefusedException(refusal);
        }
    }

    // LOAD SERIALIZATION STRATEGY (from spec: point #2 in Additional Considerations)
    std::unique_lock<std::mutex> lock(load_mutex_);

    const bool ready = wait_unless_canceled(load_cv_, lock, [&] {
        return !is_loading_
               && (!exclusive_active_ || exclusive_owner_ == std::this_thread::get_id());
    }, cancel_flag);
    if (!ready) throw std::runtime_error("load cancelled");

    is_loading_ = true;

    LOG(DEBUG, "Router") << "Loading model: " << canonical_model_name
            << " (checkpoint: " << model_info.checkpoint()
            << ", recipe: " << model_info.recipe
            << ", type: " << model_type_to_string(model_info.type)
            << ", device: " << device_type_to_string(model_info.device)
            << ", residency: "
            << residency_class_to_string(requested_residency_class) << ")" << std::endl;

    try {
        WrappedServer* existing_pre = find_server_by_model_name(canonical_model_name);
        bool final_pinned = false;
        if (pinned.has_value()) {
            final_pinned = pinned.value();
        } else if (existing_pre) {
            final_pinned = existing_pre->is_pinned();
        } else {
            final_pinned = (effective_options.get_option("pinned").is_boolean() && effective_options.get_option("pinned").get<bool>());
        }

        prune_unavailable_servers_locked();

        // Reclaim any idle routing helper a policy change already dropped from
        // the needed set (e.g. one that was busy during the triggering
        // reconcile). Cheap and non-blocking; runs before every load path.
        prune_stale_routing_helpers_locked();

        // If no policy or request lease needs this helper, abandon the load
        // before any destructive side effect
        // (NPU/FLM eviction, capacity making room, or the nuclear retry below).
        // Committing it would only be undone at load-completion anyway.
        if (routing_helper_no_longer_needed(canonical_model_name,
                                            requested_residency_class, final_pinned)) {
            LOG(INFO, "Router") << "Skipping load of routing helper "
                                << canonical_model_name
                                << "; referenced by no policy or validation request"
                                << std::endl;
            is_loading_ = false;
            load_cv_.notify_all();
            return;
        }

        // Check if model is already loaded. Watchdog-reset or otherwise dead
        // entries are evicted first so auto-load performs a real lazy restart.
        WrappedServer* existing = find_server_by_model_name(canonical_model_name);
        if (existing && (!existing->is_backend_alive() || existing->was_watchdog_triggered())) {
            LOG(WARNING, "Router") << "Existing backend for " << canonical_model_name
                                    << " is unavailable or watchdog triggered, evicting before reload" << std::endl;
            evict_server(existing);
            existing = nullptr;
        }
        if (existing) {
            if (allow_reload_on_option_change &&
                should_reload_for_option_change(*existing, effective_options, model_info.recipe)) {
                LOG(INFO, "Router") << "Options changed, reloading model: " << canonical_model_name << std::endl;
                evict_server(existing);
                // Fall through to create and load with new options
            } else {
                // Residency follows the current use of the live process. Promotion
                // and demotion both reuse the process and obey destination-pool
                // admission and pinning rules.
                transition_server_residency_locked(
                    existing, requested_residency_class);
                LOG(DEBUG, "Router") << "Model already loaded, updating access time and pinned status" << std::endl;
                existing->set_pinned(final_pinned);
                existing->update_access_time();
                is_loading_ = false;
                load_cv_.notify_all();
                return;
            }
        }

        // Determine model type and device
        ModelType model_type = model_info.type;
        DeviceType device_type = model_info.device;

        enforce_host_exclusivity_locked(slot_policy_for_recipe(model_info.recipe), canonical_model_name, requested_residency_class);

        // NPU EXCLUSIVITY CHECK — driven by the backend's slot policy (descriptor).
        //   ExclusiveNpu (ryzenai-llm, whisper-on-npu): lock the entire NPU,
        //                evicting ALL NPU servers first.
        //   CoexistByType (flm): coexist with other FLM types (max 1 per type),
        //                but evict exclusive-NPU peers.
        // Standard/Unmetered backends share no device exclusivity.
        switch (slot_policy_for_recipe(model_info.recipe)) {
            case SlotPolicy::ExclusiveNpu: {
                // Hardware exclusivity is stronger than count-based pools. Never
                // alternate a router helper and its candidate across the same NPU:
                // reject the cross-residency combination deterministically instead.
                for (const auto& server : loaded_servers_) {
                    if (server->is_backend_alive() &&
                        (server->get_device_type() & DEVICE_NPU) &&
                        should_reject_residency_displacement(
                            requested_residency_class,
                            server->get_residency_class())) {
                        throw RouterResidencyConflictException(
                            canonical_model_name,
                            server->get_model_name(),
                            model_info.recipe + " requires exclusive NPU access");
                    }
                }
                if (has_npu_server()) {
                    LOG(INFO, "Router") << model_info.recipe
                              << " requires exclusive NPU access, evicting all NPU servers..." << std::endl;
                    evict_all_npu_servers();
                }
                break;
            }
            case SlotPolicy::CoexistByType: {
                // 1. Evict every NPU holder that is not itself a coexisting (FLM)
                //    backend — i.e. exclusive-NPU peers like ryzenai-llm and
                //    whisper-on-npu. Collect first; evict_server mutates loaded_servers_.
                std::vector<WrappedServer*> exclusive_peers;
                for (const auto& server : loaded_servers_) {
                    if (server->is_backend_alive() && (server->get_device_type() & DEVICE_NPU) &&
                        slot_policy_for_recipe(server->get_recipe_options().get_recipe()) !=
                            SlotPolicy::CoexistByType) {
                        if (should_reject_residency_displacement(
                                requested_residency_class,
                                server->get_residency_class())) {
                            throw RouterResidencyConflictException(
                                canonical_model_name,
                                server->get_model_name(),
                                "FLM cannot coexist with the resident exclusive-NPU backend");
                        }
                        exclusive_peers.push_back(server.get());
                    }
                }
                for (auto* peer : exclusive_peers) {
                    LOG(INFO, "Router") << "FLM cannot coexist with "
                              << peer->get_recipe_options().get_recipe()
                              << ", evicting: " << peer->get_model_name() << std::endl;
                    evict_server(peer);
                }
                // 2. Evict FLM of the SAME model type (max 1 per type: 1 LLM, 1 transcription, 1 embed)
                WrappedServer* same_type_flm = find_coexisting_server_by_type(model_type);
                if (same_type_flm) {
                    if (should_reject_residency_displacement(
                            requested_residency_class,
                            same_type_flm->get_residency_class())) {
                        throw RouterResidencyConflictException(
                            canonical_model_name,
                            same_type_flm->get_model_name(),
                            "FLM supports only one resident model per ModelType");
                    }
                    LOG(INFO, "Router") << "FLM " << model_type_to_string(model_type)
                              << " slot occupied by: " << same_type_flm->get_model_name()
                              << ", evicting..." << std::endl;
                    evict_server(same_type_flm);
                }
                break;
            }
            case SlotPolicy::Standard:
            case SlotPolicy::Unmetered:
            case SlotPolicy::ExclusiveHost:
                break;
        }

        // Count-based LRU is scoped to (ModelType, ResidencyClass). A local
        // routing helper therefore does not consume or evict a normal candidate
        // slot of the same ModelType. Cloud remains unmetered and outside both pools.
        const bool is_unmetered_load = is_unmetered_recipe(model_info.recipe);
        if (!is_unmetered_load) {
            ensure_residency_capacity(model_type, requested_residency_class,
                                      canonical_model_name);
        }

        // Auto-tune: resolve ctx_size = -1 → computed from memory + arch metadata
        // Done AFTER eviction so that freed VRAM/RAM is visible to the memory query.
        int64_t auto_ctx = per_request_auto_ctx_size(effective_options, model_info,
                                                     /*allow_cuda_install=*/true);
        const bool ctx_size_auto = auto_ctx != -2;
        if (auto_ctx > 0) {
            LOG(INFO, "Router") << "Auto-tune ctx_size resolved to " << auto_ctx << std::endl;
        }
        if (auto_ctx > 0 || auto_ctx == -1) {
            effective_options.set_option("ctx_size", auto_ctx);
        }

        // NPU models on memory-constrained systems: when auto-tune can only
        // reserve the fallback ctx_size, the NPU driver's own runtime overhead
        // will push the system past its memory limit during first inference,
        // causing the backend to hang. Reject early with a clear error.
        //
        // AUTO_CTX_FALLBACK is also returned when memory cannot be determined at
        // all (get_available_memory_gb() == 0, e.g. some Windows NPU/iGPU
        // systems), so gate on known-low memory to avoid rejecting large models
        // on high-memory machines where the driver overhead would fit fine.
        if (auto_ctx == AUTO_CTX_FALLBACK
            && (model_info.device & DEVICE_NPU)
            && model_info.size > 10.0
            && get_available_memory_gb(model_info.device) > 0) {
            throw std::runtime_error(
                "Not enough memory to load " + canonical_model_name
                + " (" + std::to_string(static_cast<int>(model_info.size))
                + " GB). The NPU driver needs additional working memory beyond"
                + " model weights. Free up memory or try a smaller model.");
        }

        LOG(DEBUG, "Router") << "Effective settings: " << effective_options.to_log_string() << std::endl;

        // Create new backend server
        std::unique_ptr<WrappedServer> new_server = create_backend_server(model_info, &effective_options);

        // Set model metadata
        new_server->set_model_metadata(canonical_model_name, model_info.checkpoint(), model_type, device_type, effective_options);
        new_server->set_ctx_size_auto(ctx_size_auto);
        new_server->set_residency_class(requested_residency_class);
        new_server->set_pinned(final_pinned);
        new_server->update_access_time();

        // CRITICAL: Release lock before slow backend startup
        lock.unlock();

        // Load the backend (this can take 30-60 seconds)
        LOG(DEBUG, "Router") << "Starting backend (this may take a moment)..." << std::endl;
        bool load_success = false;
        bool unrecoverable_config = false;
        std::string error_message;
        auto load_start = std::chrono::steady_clock::now();

        new_server->set_load_cancel_flag(cancel_flag);

        try {
            new_server->load(canonical_model_name, model_info, effective_options, do_not_upgrade);
            load_success = true;
            auto load_end = std::chrono::steady_clock::now();
            new_server->set_load_duration_ms(std::chrono::duration_cast<std::chrono::milliseconds>(load_end - load_start).count());
            LOG(DEBUG, "Router") << "Backend started successfully in " << new_server->get_load_duration_ms() << "ms" << std::endl;
        } catch (const ConfigurationException& e) {
            error_message = e.what();
            load_success = false;
            unrecoverable_config = true;
            LOG(ERROR, "Router") << "Backend load failed: " << error_message << std::endl;
        } catch (const std::invalid_argument& e) {
            error_message = e.what();
            load_success = false;
            unrecoverable_config = true;
            LOG(ERROR, "Router") << "Backend load failed: " << error_message << std::endl;
        } catch (const std::exception& e) {
            error_message = e.what();
            load_success = false;
            LOG(ERROR, "Router") << "Backend load failed: " << error_message << std::endl;
        }

        new_server->set_load_cancel_flag(nullptr);

        lock.lock();

        if (load_success) {
            // A policy change may have dropped this helper while its backend was
            // starting (the load ran with load_mutex_ released). Now that we hold
            // the lock again, validate against the authoritative needed set so a
            // helper no policy or request lease needs is never committed.
            if (routing_helper_no_longer_needed(canonical_model_name,
                                                requested_residency_class,
                                                new_server->is_pinned())) {
                LOG(INFO, "Router") << "Routing helper " << canonical_model_name
                          << " no longer needed by any policy or request lease; "
                          << "discarding freshly loaded backend" << std::endl;
                new_server->unload();
                is_loading_ = false;
                load_cv_.notify_all();
                return;
            }

            // Success: Refresh access time so this model is returned by
            // get_most_recent_server() (the pre-load timestamp from line 316
            // may have been overtaken by other models serving requests while
            // the lock was released during the slow backend load).
            new_server->update_access_time();
            new_server->set_state(ModelState::READY);

            // Add to loaded servers
            install_reclaim_notifier(new_server.get());
            loaded_servers_.push_back(std::move(new_server));

            is_loading_ = false;
            load_cv_.notify_all();

            LOG(INFO, "Router") << "Model loaded successfully. Total loaded: "
                      << loaded_servers_.size() << std::endl;
        } else {
            // ERROR HANDLING (from spec: Error Handling section)
            // Check if error is "file not found" (exception to nuclear policy)
            bool is_file_not_found = (error_message.find("not found") != std::string::npos ||
                                     error_message.find("does not exist") != std::string::npos ||
                                     error_message.find("No such file") != std::string::npos);

            is_loading_ = false;
            load_cv_.notify_all();

            if (cancel_flag && cancel_flag->load()) {
                LOG(INFO, "Router") << "Load cancelled, skipping nuclear retry" << std::endl;
                throw std::runtime_error("load cancelled");
            }

            // Checked before the substring sniff below: the exception type is
            // a stronger signal than prose that happens to contain "not found",
            // and it is what keeps the type intact for the caller.
            if (unrecoverable_config) {
                LOG(ERROR, "Router") << "Configuration error, NOT evicting other models" << std::endl;
                throw ConfigurationException(error_message);
            }

            if (is_file_not_found) {
                LOG(ERROR, "Router") << "File not found error, NOT evicting other models" << std::endl;
                throw std::runtime_error(error_message);
            }

            // A policy change may have dropped this helper during the failed
            // load. Don't unleash the nuclear eviction on behalf of a backend we
            // would immediately discard at commit time anyway.
            if (routing_helper_no_longer_needed(canonical_model_name,
                                                requested_residency_class, final_pinned)) {
                LOG(INFO, "Router") << "Routing helper " << canonical_model_name
                          << " no longer needed by any policy or request lease; "
                          << "abandoning nuclear retry" << std::endl;
                load_cv_.notify_all();
                return;
            }

            if (should_skip_nuclear_retry_for_transient_helper_locked(
                    canonical_model_name, requested_residency_class)) {
                LOG(ERROR, "Router") << "Transient routing helper "
                                      << canonical_model_name
                                      << " failed to load; preserving resident models"
                                      << std::endl;
                throw std::runtime_error(error_message);
            }

            // Nuclear option: evict all models and retry
            LOG(WARNING, "Router") << "Load failed with non-file-not-found error, "
                      << "evicting all models and retrying..." << std::endl;

            evict_all_servers();

            // The eviction freed memory the first auto-tune could not count.
            if (ctx_size_auto) {
                effective_options.set_option("ctx_size", -1);
                const int64_t retry_ctx = per_request_auto_ctx_size(effective_options, model_info);
                if (retry_ctx > 0) {
                    LOG(INFO, "Router") << "Auto-tune ctx_size resolved to " << retry_ctx
                                        << " for the retry" << std::endl;
                    effective_options.set_option("ctx_size", retry_ctx);
                }
            }

            // Mark loading again for retry
            is_loading_ = true;

            // Create new server for retry
            std::unique_ptr<WrappedServer> retry_server = create_backend_server(model_info, &effective_options);
            retry_server->set_model_metadata(canonical_model_name, model_info.checkpoint(), model_type, device_type, effective_options);
            retry_server->set_ctx_size_auto(ctx_size_auto);
            retry_server->set_residency_class(requested_residency_class);
            retry_server->set_pinned(final_pinned);
            retry_server->update_access_time();
            retry_server->set_load_cancel_flag(cancel_flag);

            lock.unlock();

            LOG(DEBUG, "Router") << "Retrying backend load..." << std::endl;
            try {
                auto retry_start = std::chrono::steady_clock::now();
                retry_server->load(canonical_model_name, model_info, effective_options, do_not_upgrade);
                auto retry_end = std::chrono::steady_clock::now();
                retry_server->set_load_duration_ms(std::chrono::duration_cast<std::chrono::milliseconds>(retry_end - retry_start).count());

                lock.lock();

                retry_server->set_load_cancel_flag(nullptr);

                // Same policy-churn guard as the initial load: a helper the
                // active policy dropped while this retry backend was starting
                // must be discarded, not committed.
                if (routing_helper_no_longer_needed(canonical_model_name,
                                                    requested_residency_class,
                                                    retry_server->is_pinned())) {
                    LOG(INFO, "Router") << "Routing helper " << canonical_model_name
                              << " no longer needed by any policy or request lease; "
                              << "discarding freshly loaded backend" << std::endl;
                    retry_server->unload();
                    is_loading_ = false;
                    load_cv_.notify_all();
                    return;
                }

                retry_server->set_state(ModelState::READY);
                const auto retry_duration_ms = retry_server->get_load_duration_ms();
                install_reclaim_notifier(retry_server.get());
                loaded_servers_.push_back(std::move(retry_server));
                is_loading_ = false;
                load_cv_.notify_all();

                LOG(DEBUG, "Router") << "Retry successful in " << retry_duration_ms << "ms!" << std::endl;
            } catch (const std::exception& retry_error) {
                retry_server->set_load_cancel_flag(nullptr);
                lock.lock();
                is_loading_ = false;
                load_cv_.notify_all();

                LOG(ERROR, "Router") << "Retry also failed: " << retry_error.what() << std::endl;
                throw;
            }
        }

    } catch (const std::exception& e) {
        LOG(ERROR, "Router") << "Failed to load model: " << e.what() << std::endl;

        if (!lock.owns_lock()) {
            lock.lock();
        }
        is_loading_ = false;
        load_cv_.notify_all();

        throw;
    }
}

bool Router::should_reload_for_option_change(const WrappedServer& existing,
                                             const RecipeOptions& requested_options,
                                             const std::string& recipe) {
    return should_reload_for_option_change(
        existing,
        existing.get_recipe_options().to_resolved_json(),
        requested_options,
        requested_options.to_resolved_json(),
        recipe);
}

bool Router::should_reload_for_option_change(const WrappedServer& existing,
                                             json existing_opts,
                                             const RecipeOptions& requested_options,
                                             json requested_opts,
                                             const std::string& recipe) {
    // Compare resolved rather than stored sets: a request that spells
    // out an option the running process left to its default (e.g. a
    // replayed `effective` from /v1/models/{id}/options) is the same
    // load, not an option change.
    const RecipeOptions existing_stored = existing.get_recipe_options();
    existing_opts.erase("pinned");
    requested_opts.erase("pinned");
    // An auto-sized process holds the number auto-tune picked, which no
    // request can spell. Asking for auto again asks for what is running.
    if (existing.ctx_size_is_auto() &&
        requested_opts.value("ctx_size", json(nullptr)) == -1) {
        existing_opts.erase("ctx_size");
        requested_opts.erase("ctx_size");
    }
    const std::string backend_option = recipe + "_backend";
    const std::string active_backend = existing.get_active_backend();
    if (!active_backend.empty()) {
        const bool existing_explicit_backend = existing_stored.has_option(backend_option);
        const bool requested_explicit_backend = requested_options.has_option(backend_option);
        if (!requested_explicit_backend && !existing_explicit_backend) {
            const std::string requested_default =
                requested_opts.contains(backend_option) &&
                        requested_opts[backend_option].is_string()
                    ? requested_opts[backend_option].get<std::string>()
                    : std::string();
            // Auto selection can fall back from "system" to a managed backend
            // (e.g. loom:hrx), so reuse the live process when auto still
            // prefers system or already resolves to the active backend.
            if (active_backend == requested_default || requested_default == "system") {
                existing_opts.erase(backend_option);
                requested_opts.erase(backend_option);
            } else {
                existing_opts[backend_option] = active_backend;
            }
        } else if (!requested_explicit_backend && existing_explicit_backend &&
                   active_backend == "system") {
            // Explicit system selection bypasses automatic SDK compatibility
            // checks; switching back to auto must reload so automatic policy runs.
            existing_opts[backend_option] = active_backend;
            requested_opts[backend_option] = "auto";
        } else {
            existing_opts[backend_option] = active_backend;
        }
    }
    return existing_opts != requested_opts;
}

void Router::unload_model(const std::string& model_name) {
    std::unique_lock<std::mutex> lock(load_mutex_);
    wait_for_slot_clearance(lock);

    if (model_name.empty()) {
        // Unload all models
        LOG(INFO, "Router") << "Unload all models called" << std::endl;
        evict_all_servers();
    } else {
        // Unload specific model
        LOG(INFO, "Router") << "Unload model called: " << model_name << std::endl;
        std::string canonical_model_name = resolve_model_name(model_name);
        WrappedServer* server = find_server_by_model_name(canonical_model_name);
        if (!server) {
            throw std::runtime_error("Model not loaded: " + model_name);
        }
        evict_server(server);
    }
}

void Router::unload_models_for_backend(const std::string& recipe, const std::string& backend) {
    std::unique_lock<std::mutex> lock(load_mutex_);
    wait_for_slot_clearance(lock);

    std::vector<WrappedServer*> victims;
    const std::string backend_option_key = recipe + "_backend";
    for (const auto& server : loaded_servers_) {
        if (!server->is_backend_alive()) {
            continue;
        }
        const RecipeOptions opts = server->get_recipe_options();
        if (opts.get_recipe() != recipe) {
            continue;
        }
        std::string model_backend = server->get_active_backend();
        if (model_backend.empty()) {
            const json stored_opts = opts.to_json();
            if (stored_opts.contains(backend_option_key)) {
                model_backend = stored_opts.value(backend_option_key, "");
            }
        }
        if (!model_backend.empty() && model_backend != backend) {
            continue;
        }
        victims.push_back(server.get());
    }

    for (auto* server : victims) {
        LOG(INFO, "Router") << "Unloading model " << server->get_model_name()
                            << " before uninstalling " << recipe << ":" << backend << std::endl;
        evict_server(server);
    }
}

void Router::evict_if_committed(const std::string& model_name) {
    std::lock_guard<std::mutex> lock(load_mutex_);

    WrappedServer* server = find_server_by_model_name(model_name);
    if (!server) {
        return;  // Already gone
    }

    // An exclusive session may have started (and re-pinned this model via the
    // job snapshot reconcile) since the EVICTING mark was set. Neither state
    // was known when the eviction was decided, so abandon it.
    if (exclusive_active_ || server->is_pinned()) {
        server->rescue_from_eviction();
        LOG(INFO, "Router") << "Eviction of " << model_name << " cancelled ("
                            << (server->is_pinned() ? "pinned" : "exclusive session active")
                            << ")" << std::endl;
        return;
    }

    // Atomically confirm the model is still idle and EVICTING. If a request
    // rescued it (now IN_USE) this returns false and reverts it to READY, so we
    // leave it loaded — no crashed generation, no talking to a dead subprocess.
    if (!server->try_commit_eviction()) {
        LOG(INFO, "Router") << "Eviction of " << model_name
                            << " cancelled (rescued by in-flight request)" << std::endl;
        return;
    }

    evict_server(server);
}

std::string Router::get_loaded_model() const {
    std::lock_guard<std::mutex> lock(load_mutex_);
    WrappedServer* server = get_most_recent_server();
    return server ? model_manager_->get_public_model_name(server->get_model_name()) : "";
}

std::string Router::get_loaded_recipe() const {
    std::lock_guard<std::mutex> lock(load_mutex_);
    WrappedServer* server = get_most_recent_server();
    if (!server) return "";

    // Get the actual recipe from the server's recipe options
    return server->get_recipe_options().get_recipe();
}

std::string Router::get_sole_loaded_model_of_type(ModelType type) const {
    std::lock_guard<std::mutex> lock(load_mutex_);

    WrappedServer* standard_match = nullptr;
    WrappedServer* helper_match = nullptr;
    bool helper_ambiguous = false;
    for (const auto& server : loaded_servers_) {
        if (!server->is_backend_alive() || server->get_model_type() != type) {
            continue;
        }
        if (server->get_residency_class() == ResidencyClass::Standard) {
            if (standard_match) return "";  // multiple user-facing models
            standard_match = server.get();
        } else if (helper_match) {
            helper_ambiguous = true;
        } else {
            helper_match = server.get();
        }
    }

    // A single standard model remains an unambiguous default even while an
    // internal router/classifier model of the same ModelType is resident.
    WrappedServer* match = standard_match
        ? standard_match
        : (helper_ambiguous ? nullptr : helper_match);
    return match ? model_manager_->get_public_model_name(match->get_model_name()) : "";
}

json Router::get_all_loaded_models(bool include_backend_execution) const {
    std::lock_guard<std::mutex> lock(load_mutex_);

    json result = json::array();

    for (const auto& server : loaded_servers_) {
        const bool backend_alive = server->is_backend_alive();
        if (!backend_alive) {
            continue;
        }

        json model_info;
        model_info["model_name"] = model_manager_->get_public_model_name(server->get_model_name());
        model_info["checkpoint"] = server->get_checkpoint();
        model_info["type"] = model_type_to_string(server->get_model_type());
        model_info["residency_class"] = residency_class_to_string(server->get_residency_class());
        model_info["slot_pool"] = is_unmetered_recipe(
            server->get_recipe_options().get_recipe())
            ? "unmetered"
            : residency_pool_to_string(
                  server->get_model_type(), server->get_residency_class());
        model_info["device"] = device_type_to_string(server->get_device_type());
        model_info["backend_url"] = server->get_address();  // For debugging port issues
        const WrappedServer::ProcessInfo process_info = server->get_process_info(include_backend_execution);
        model_info["pid"] = process_info.pid;
        // pid is the podman/docker client, not the server inside the container.
        if (process_info.in_container) model_info["memory_used_bytes"] = nullptr;
        if (!process_info.backend_execution.empty()) {
            model_info["backend_execution"] = process_info.backend_execution;
        }
        if (!process_info.launch_command.empty()) {
            model_info["launch_command"] = process_info.launch_command;
        }
        model_info["status"] = model_state_to_string(server->get_state());
        model_info["backend_alive"] = true;
        model_info["backend_health"] = server->get_backend_health_state();
        model_info["loaded"] = true;
        model_info["watchdog_reset"] = server->was_watchdog_triggered();
        std::string watchdog_reason = server->get_watchdog_reset_reason();
        if (!watchdog_reason.empty()) {
            model_info["watchdog_reset_reason"] = watchdog_reason;
        }
        model_info["pinned"] = server->is_pinned();
        RecipeOptions recipe_options =  server->get_recipe_options();
        model_info["recipe"] = recipe_options.get_recipe();
        model_info["recipe_options"] = recipe_options.to_json();
        const auto reasoning_efforts = server->get_reasoning_effort_levels();
        if (!reasoning_efforts.empty()) model_info["reasoning_effort_levels"] = reasoning_efforts;
        model_info["is_busy"] = server->is_busy();
        model_info["is_streaming"] = server->is_streaming();
        if (const json parallel = server->parallel_report(); !parallel.empty()) {
            model_info["parallel"] = parallel;
        }

        // Static metadata from the registry entry. Cloud models carry the
        // provider-reported context window + per-million-token cost (recorded
        // at discovery by ModelManager::refresh_cloud_models); local models
        // surface their runtime context via recipe_options instead.
        try {
            const ModelInfo reg_info = model_manager_->get_model_info(server->get_model_name());
            if (reg_info.max_context_window > 0) {
                model_info["max_context_window"] = reg_info.max_context_window;
            }
            if (reg_info.cost_input_per_million >= 0) {
                model_info["cost_input_per_million"] = reg_info.cost_input_per_million;
            }
            if (reg_info.cost_output_per_million >= 0) {
                model_info["cost_output_per_million"] = reg_info.cost_output_per_million;
            }
        } catch (...) {
            // Registry entry not found (raced with a delete) — skip static metadata.
        }

        // Convert timestamp to milliseconds since epoch
        auto time_point = server->get_last_access_time();
        auto duration = time_point.time_since_epoch();
        auto millis = std::chrono::duration_cast<std::chrono::milliseconds>(duration).count();
        model_info["last_use"] = millis;

        result.push_back(model_info);
    }

    return result;
}

json Router::get_max_model_limits() const {
    int max = config_->max_loaded_models();
    return {
        {"llm", max},
        {"embedding", max},
        {"reranking", max},
        {"transcription", max},
        {"image", max},
        {"tts", max},
        {"classification", max}
    };
}

bool Router::is_model_loaded() const {
    std::lock_guard<std::mutex> lock(load_mutex_);
    for (const auto& server : loaded_servers_) {
        if (server->is_backend_alive()) {
            return true;
        }
    }
    return false;
}

bool Router::is_model_loaded(const std::string& model_name) const {
    std::lock_guard<std::mutex> lock(load_mutex_);
    auto* server = find_server_by_model_name(resolve_model_name(model_name));
    return server != nullptr && server->is_backend_alive();
}

std::optional<Router::RunningAutoContext> Router::running_auto_context(
    const std::string& model_name, const RecipeOptions& requested_options) const {
    std::lock_guard<std::mutex> lock(load_mutex_);
    const auto* server = find_server_by_model_name(resolve_model_name(model_name));
    if (server == nullptr || !server->is_backend_alive() || !server->ctx_size_is_auto()) {
        return std::nullopt;
    }
    const json ctx_size = server->get_recipe_options().get_option("ctx_size");
    if (!ctx_size.is_number_integer() || ctx_size.get<int64_t>() <= 0) return std::nullopt;
    return RunningAutoContext{ctx_size.get<int64_t>(),
                              !should_reload_for_option_change(*server, requested_options,
                                                               requested_options.get_recipe())};
}

RecipeOptions Router::resolve_effective_options(const ModelInfo& model_info,
                                                const RecipeOptions& request_options) const {
    const std::string backend_option = model_info.recipe + "_backend";

    RecipeOptions tentative = request_options.inherit(model_info.recipe_options.inherit(
        RecipeOptions(model_info.recipe, config_->recipe_options(""))));
    json backend_json = tentative.get_option(backend_option);
    const std::string backend = backend_json.is_string() ? backend_json.get<std::string>() : "";

    RecipeOptions default_opt(model_info.recipe, config_->recipe_options(backend));
    RecipeOptions arch_opts(model_info.recipe,
                            model_manager_->get_architecture_defaults(model_info.gguf.architecture));
    RecipeOptions effective =
        request_options.inherit(model_info.recipe_options.inherit(arch_opts.inherit(default_opt)));

    const json model_json = model_info.recipe_options.to_json();
    const json model_defaults_json =
        model_manager_->options(model_info.model_name)["defaults"];
    const json arch_json = arch_opts.to_json();
    const json backend_defaults_json = default_opt.to_json();
    const json merge_value = effective.get_option("merge_args");
    const bool merge_args = merge_value.is_boolean() ? merge_value.get<bool>() : true;

    auto args_value = [](const json& layer, const std::string& key) {
        auto it = layer.find(key);
        return it != layer.end() && it->is_string() ? it->get<std::string>() : "";
    };

    for (const auto& key : RecipeOptions::keys_for_recipe(model_info.recipe)) {
        if (!utils::is_custom_args_option(key)) continue;

        utils::CustomArgsRequestState request_state =
            utils::CustomArgsRequestState::Omitted;
        std::string request_args;
        if (request_options.has_explicit_option(key)) {
            const json raw_request = request_options.get_explicit_option(key);
            if (raw_request.is_null()) {
                request_state = utils::CustomArgsRequestState::Tombstone;
            } else if (raw_request.is_string()) {
                request_state = utils::CustomArgsRequestState::Value;
                request_args = raw_request.get<std::string>();
            } else {
                throw std::invalid_argument("'" + key + "' must be a string or null");
            }
        }

        const std::string resolved_args =
            utils::resolve_scoped_custom_args({
                args_value(backend_defaults_json, key),
                args_value(arch_json, key),
                args_value(model_defaults_json, key),
                args_value(model_json, key),
                request_state,
                request_args,
                merge_args,
            });
        // Keep empty results: explicit "" is a meaningful clear value and the
        // effective layer is also used as replayable load input.
        effective.set_option(key, resolved_args);
    }

    if (const auto* ops = backends::ops_for(model_info.recipe)) {
        ops->resolve_runtime_options(model_info, effective);
    }
    return effective;
}

RecipeOptions Router::get_model_recipe_options(const std::string& model_name) const {
    std::lock_guard<std::mutex> lock(load_mutex_);
    auto* server = find_server_by_model_name(resolve_model_name(model_name));
    if (server && server->is_backend_alive()) return server->get_recipe_options();
    return RecipeOptions();
}

ModelType Router::get_model_type(const std::string& model_name) const {
    std::lock_guard<std::mutex> lock(load_mutex_);
    WrappedServer* server = model_name.empty()
        ? get_most_recent_server()
        : find_server_by_model_name(resolve_model_name(model_name));
    return (server && server->is_backend_alive()) ? server->get_model_type() : ModelType::LLM;
}

std::string Router::get_backend_address() const {
    std::lock_guard<std::mutex> lock(load_mutex_);
    WrappedServer* server = get_most_recent_server();
    return (server && server->is_backend_alive()) ? server->get_address() : "";
}

std::string Router::get_streaming_transcription_address(const std::string& model_name) const {
    std::lock_guard<std::mutex> lock(load_mutex_);
    WrappedServer* server = nullptr;
    if (!model_name.empty()) {
        // Route by the session's requested model, like the normal inference
        // path — most-recent would misroute multi-model setups (e.g. a
        // Whisper session connecting to Moonshine's stream)
        server = find_server_by_model_name(resolve_model_name(model_name));
    } else {
        server = get_most_recent_server();
    }
    if (!server) {
        return "";
    }
    auto* streaming = operation_adapter<IStreamingTranscriptionServer>(
        *server, BackendOperation::StreamingTranscription, OperationDelivery::Realtime, server->get_model_type());
    return streaming ? streaming->get_streaming_address() : "";
}

template<typename Func>
auto Router::execute_inference(const json& request, Func&& inference_func) -> decltype(inference_func(nullptr)) {
    std::string requested_model;
    if (request.contains("model") && request["model"].is_string()) {
        requested_model = request["model"].get<std::string>();
    }

    if (requested_model.empty()) {
        return ErrorResponse::from_exception(InvalidRequestException("No model specified in request"));
    }

    // A watchdog reset should be transparent for non-streaming calls when the
    // backend died before any response was returned. Retry exactly once after a
    // lazy reload; streaming paths deliberately do not retry after partial data.
    for (int attempt = 0; attempt < 2; ++attempt) {
        WrappedServer* server = nullptr;
        RecipeOptions restart_options;
        std::string restart_model_name;
        bool should_reload_before_request = false;
        uint64_t failed_instance_id = 0;

        {
            std::unique_lock<std::mutex> lock(load_mutex_);
            wait_for_slot_clearance(lock);
            server = find_server_by_model_name(resolve_model_name(requested_model));
            if (!server) {
                return ErrorResponse::from_exception(ModelNotLoadedException(requested_model));
            }

            failed_instance_id = server->get_instance_id();

            if (server->was_watchdog_triggered() || !server->is_backend_alive()) {
                restart_options = server->get_recipe_options();
                restart_model_name = server->get_model_name();
                should_reload_before_request = true;
            } else {
                if (!server->acquire_for_inference()) {
                    return ErrorResponse::from_exception(ModelNotLoadedException(requested_model));
                }
                server->update_access_time();
            }
        } // Lock released here

        if (should_reload_before_request) {
            if (restart_model_name.empty()) {
                restart_model_name = requested_model;
            }
            if (attempt == 0 && reload_model_after_watchdog_reset(restart_model_name, restart_options, failed_instance_id)) {
                continue;
            }
            return ErrorResponse::create(
                "Backend for model '" + requested_model + "' is unavailable",
                ErrorType::BACKEND_ERROR,
                {{"code", "backend_unavailable"}, {"retryable", true}}
            );
        }

        InhibitGuard inhibit_guard(suspend_inhibitor_.get(), config_->inhibit_suspend());

        try {
            auto response = inference_func(server);

            if (!server->was_watchdog_triggered() && is_watchdog_reset_response(response)) {
                server->request_backend_reset_from_watchdog("GPU Hang / compute error detected");
            }

            const bool watchdog_reset =
                server->was_watchdog_triggered() || is_watchdog_reset_response(response);

            if (attempt == 0 && watchdog_reset) {
                restart_options = server->get_recipe_options();
                restart_model_name = server->get_model_name();
                failed_instance_id = server->get_instance_id();
            }

            server->release_inference();

            if (attempt == 0 && watchdog_reset) {
                if (restart_model_name.empty()) {
                    restart_model_name = requested_model;
                }
                if (reload_model_after_watchdog_reset(restart_model_name, restart_options, failed_instance_id)) {
                    continue;
                }
            }

            return response;
        } catch (...) {
            server->release_inference();
            throw;
        }
    }

    return ErrorResponse::create(
        "Backend watchdog reset recovery failed for model '" + requested_model + "'",
        ErrorType::BACKEND_ERROR,
        {{"code", "backend_watchdog_reset"}, {"retryable", true}}
    );
}

// Template method for streaming execution
template<typename Func>
void Router::execute_streaming(const std::string& request_body, httplib::DataSink& sink, Func&& streaming_func, std::shared_ptr<telemetry::InferenceSpan> span) {
    std::string requested_model;

    try {
        json request = json::parse(request_body);
        if (request.contains("model") && request["model"].is_string()) {
            requested_model = request["model"].get<std::string>();
        }
    } catch (...) {
        LOG(DEBUG, "Router") << "Failed to parse request body for model extraction" << std::endl;
    }

    if (requested_model.empty()) {
        LOG(ERROR, "Router") << "No model specified in streaming request" << std::endl;
        json error = ErrorResponse::from_exception(InvalidRequestException("No model specified in request"));
        std::string error_msg = "data: " + error.dump() + "\n\n";
        sink.write(error_msg.c_str(), error_msg.size());
        sink.done();
        return;
    }

    for (int attempt = 0; attempt < 2; ++attempt) {
        WrappedServer* server = nullptr;
        RecipeOptions restart_options;
        std::string restart_model_name;
        bool should_reload_before_request = false;
        uint64_t failed_instance_id = 0;

        {
            std::unique_lock<std::mutex> lock(load_mutex_);
            wait_for_slot_clearance(lock);
            server = find_server_by_model_name(resolve_model_name(requested_model));
            if (!server) {
                json error = ErrorResponse::from_exception(ModelNotLoadedException(requested_model));
                std::string error_msg = "data: " + error.dump() + "\n\n";
                sink.write(error_msg.c_str(), error_msg.size());
                sink.done();
                return;
            }

            failed_instance_id = server->get_instance_id();

            if (server->was_watchdog_triggered() || !server->is_backend_alive()) {
                restart_options = server->get_recipe_options();
                restart_model_name = server->get_model_name();
                should_reload_before_request = true;
            } else {
                if (!server->acquire_for_inference()) {
                    std::string error_msg =
                        "data: {\"error\":{\"message\":\"Model evicted: " + requested_model +
                        "\",\"type\":\"model_not_loaded\"}}\n\n";
                    sink.write(error_msg.c_str(), error_msg.size());
                    sink.done();
                    return;
                }
                server->update_access_time();
            }
        } // Lock released here

        if (should_reload_before_request) {
            if (restart_model_name.empty()) {
                restart_model_name = requested_model;
            }
            if (attempt == 0 && reload_model_after_watchdog_reset(restart_model_name, restart_options, failed_instance_id)) {
                continue;
            }

            json error = ErrorResponse::create(
                "Backend for model '" + requested_model + "' is unavailable",
                ErrorType::BACKEND_ERROR,
                {{"code", "backend_unavailable"}, {"retryable", true}}
            );
            std::string error_msg = "data: " + error.dump() + "\n\n";
            sink.write(error_msg.c_str(), error_msg.size());
            sink.done();
            return;
        }

        InhibitGuard inhibit_guard(suspend_inhibitor_.get(), config_->inhibit_suspend());

        try {
            streaming_func(server);
            const bool watchdog_reset = server->was_watchdog_triggered();

            if (watchdog_reset) {
                restart_options = server->get_recipe_options();
                restart_model_name = server->get_model_name();
                failed_instance_id = server->get_instance_id();
            }

            server->release_inference();

            // Do not replay a streaming response after bytes may have reached the
            // client. Reload immediately so the next request does not see a
            // stale tombstone, then return the stream outcome as-is.
            if (watchdog_reset) {
                if (restart_model_name.empty()) {
                    restart_model_name = requested_model;
                }
                reload_model_after_watchdog_reset(restart_model_name, restart_options, failed_instance_id);
            }
            return;
        } catch (const BackendStreamRetryableReset& e) {
            restart_options = server->get_recipe_options();
            restart_model_name = server->get_model_name();
            failed_instance_id = server->get_instance_id();

            server->release_inference();

            if (restart_model_name.empty()) {
                restart_model_name = requested_model;
            }
            if (attempt == 0 && reload_model_after_watchdog_reset(restart_model_name, restart_options, failed_instance_id)) {
                continue;
            }

            if (span) {
                span->end_with_error(e.what());
            }

            json error = ErrorResponse::create(
                std::string("Backend for model '") + requested_model +
                    "' crashed before streaming started and could not be reloaded: " + e.what(),
                ErrorType::BACKEND_ERROR,
                {{"code", "backend_watchdog_reset"}, {"retryable", true}}
            );
            std::string error_msg = "data: " + error.dump() + "\n\n";
            sink.write(error_msg.c_str(), error_msg.size());
            sink.done();
            return;
        } catch (...) {
            server->release_inference();
            throw;
        }
    }
}

json Router::chat_completion(const json& request, std::atomic<bool>* cancel) {
    std::string requested_model = request.value("model", "");
    std::shared_ptr<telemetry::InferenceSpan> span = telemetry::TelemetryTracker::start_span("LLM", "chat.completions", requested_model, request);
    if (span) telemetry::apply_route_attributes(*span);

    std::optional<WrappedServer::RequestCancelScope> cancel_scope;
    if (cancel) {
        cancel_scope.emplace(utils::RequestCancelToken{cancel});
    }

    try {
        // The server can be unloaded once execute_inference releases it.
        std::string metrics_url;
        std::function<std::map<std::string, nlohmann::json>(const std::string&)> metrics_parser;
        json response = execute_inference(request, [&](WrappedServer* server) {
            ModelTelemetryIdentity identity = get_telemetry_identity(server);
            if (span) {
                metrics_url = server->get_additional_telemetry_url();
                metrics_parser = server->get_additional_telemetry_parser();
                span->set_attribute("llm.backend", identity.recipe);
                span->set_attribute("llm.device_type", identity.device);
                span->set_attribute("llm.checkpoint", identity.checkpoint);
                span->set_attribute("llm.recipe", identity.recipe);
                if (request.contains("temperature")) span->set_attribute("llm.config.temperature", request["temperature"]);
                if (request.contains("top_p")) span->set_attribute("llm.config.top_p", request["top_p"]);
                if (request.contains("max_tokens")) span->set_attribute("llm.config.max_tokens", request["max_tokens"]);
                if (request.contains("max_completion_tokens")) span->set_attribute("llm.config.max_completion_tokens", request["max_completion_tokens"]);
            }
            json body = request;
            chat_context::Response context(body, identity.recipe, server->chat_context_capacity(), false);
            auto result = server->dispatch_completion_operation(BackendOperation::ChatCompletion, body);
            context.observe(result);
            context.attach(result);
            return result;
        });

        if (span) {
            if (response.contains("error")) {
                std::string error_msg = "Request failed";
                if (response["error"].contains("message") && response["error"]["message"].is_string()) {
                    error_msg = response["error"]["message"].get<std::string>();
                }
                if (WrappedServer::current_request_cancel_context().cancelled()) {
                    span->end_aborted();
                } else {
                    span->end_with_error(error_msg);
                }
            } else {
                nlohmann::json usage_payload = usage_and_speed(response, *span);
                std::string text_output = "";

                std::vector<telemetry::ToolCall> tool_calls;
                if (span->wants_content() && response.contains("choices") && response["choices"].is_array() &&
                    !response["choices"].empty()) {
                    auto choice = response["choices"][0];
                    std::string reasoning_output = "";
                    if (choice.contains("message")) {
                        auto msg = choice["message"];
                        if (msg.contains("reasoning_content") && msg["reasoning_content"].is_string()) {
                            reasoning_output = msg["reasoning_content"].get<std::string>();
                        } else if (msg.contains("thinking") && msg["thinking"].is_string()) {
                            reasoning_output = msg["thinking"].get<std::string>();
                        }
                        if (msg.contains("content") && msg["content"].is_string()) {
                            text_output = msg["content"].get<std::string>();
                        }
                        if (msg.contains("tool_calls") && msg["tool_calls"].is_array()) {
                            for (const auto& tc : msg["tool_calls"]) {
                                telemetry::ToolCall item;
                                if (tc.contains("id") && tc["id"].is_string()) item.id = tc["id"].get<std::string>();
                                if (tc.contains("function") && tc["function"].is_object()) {
                                    auto fn = tc["function"];
                                    if (fn.contains("name") && fn["name"].is_string()) item.function_name = fn["name"].get<std::string>();
                                    if (fn.contains("arguments")) {
                                        if (fn["arguments"].is_string()) {
                                            item.function_arguments = fn["arguments"].get<std::string>();
                                        } else {
                                            item.function_arguments = fn["arguments"].dump();
                                        }
                                    }
                                }
                                tool_calls.push_back(std::move(item));
                            }
                        }
                    }
                    if (!reasoning_output.empty()) {
                        text_output = "<think>\n" + reasoning_output + "\n</think>\n" + text_output;
                    }
                }

                telemetry::end_llm_span_async(span, metrics_url, metrics_parser, usage_payload, text_output, tool_calls);
            }
        }
        return response;
    } catch (const std::exception& e) {
        if (span) span->end_with_error(e.what());
        throw;
    }
}

json Router::completion(const json& request) {
    std::string requested_model = request.value("model", "");
    std::shared_ptr<telemetry::InferenceSpan> span = telemetry::TelemetryTracker::start_span("LLM", "completions", requested_model, request);
    if (span) telemetry::apply_route_attributes(*span);

    try {
        std::string metrics_url;
        std::function<std::map<std::string, nlohmann::json>(const std::string&)> metrics_parser;
        json response = execute_inference(request, [&](WrappedServer* server) {
            ModelTelemetryIdentity identity = get_telemetry_identity(server);
            if (span) {
                metrics_url = server->get_additional_telemetry_url();
                metrics_parser = server->get_additional_telemetry_parser();
                span->set_attribute("llm.backend", identity.recipe);
                span->set_attribute("llm.device_type", identity.device);
                span->set_attribute("llm.checkpoint", identity.checkpoint);
                span->set_attribute("llm.recipe", identity.recipe);
                if (request.contains("temperature")) span->set_attribute("llm.config.temperature", request["temperature"]);
                if (request.contains("top_p")) span->set_attribute("llm.config.top_p", request["top_p"]);
                if (request.contains("max_tokens")) span->set_attribute("llm.config.max_tokens", request["max_tokens"]);
            }
            return server->dispatch_completion_operation(BackendOperation::Completion, request);
        });

        if (span) {
            if (response.contains("error")) {
                std::string error_msg = "Request failed";
                if (response["error"].contains("message") && response["error"]["message"].is_string()) {
                    error_msg = response["error"]["message"].get<std::string>();
                }
                if (WrappedServer::current_request_cancel_context().cancelled()) {
                    span->end_aborted();
                } else {
                    span->end_with_error(error_msg);
                }
            } else {
                nlohmann::json usage_payload = usage_and_speed(response, *span);
                std::string text_output = "";

                if (span->wants_content() && response.contains("choices") && response["choices"].is_array() &&
                    !response["choices"].empty()) {
                    auto choice = response["choices"][0];
                    if (choice.contains("text") && choice["text"].is_string()) {
                        text_output = choice["text"].get<std::string>();
                    }
                }

                telemetry::end_llm_span_async(span, metrics_url, metrics_parser, usage_payload, text_output);
            }
        }
        return response;
    } catch (const std::exception& e) {
        if (span) span->end_with_error(e.what());
        throw;
    }
}

json Router::embeddings(const json& request) {
    std::string requested_model = request.value("model", "");
    std::shared_ptr<telemetry::InferenceSpan> span = telemetry::TelemetryTracker::start_span("EMBEDDING", "embeddings", requested_model, request);

    try {
        json response = execute_inference(request, [&](WrappedServer* server) {
            ModelTelemetryIdentity identity = get_telemetry_identity(server);
            if (span) {
                span->set_attribute("embedding.backend", identity.recipe);
                span->set_attribute("embedding.device_type", identity.device);
                span->set_attribute("embedding.checkpoint", identity.checkpoint);
                span->set_attribute("embedding.recipe", identity.recipe);
            }
            auto embeddings_server = operation_adapter<IEmbeddingsServer>(
                *server, BackendOperation::Embeddings, OperationDelivery::Buffered, server->get_model_type());
            if (!embeddings_server) {
                embeddings_server = operation_rejection_adapter<IEmbeddingsServer>(
                    *server, BackendOperation::Embeddings, OperationDelivery::Buffered, server->get_model_type());
            }
            if (!embeddings_server) {
                return ErrorResponse::from_exception(
                    UnsupportedOperationException("Embeddings", device_type_to_string(server->get_device_type()))
                );
            }
            return embeddings_server->embeddings(request);
        });

        if (span) {
            if (response.contains("error")) {
                std::string error_msg = "Request failed";
                if (response["error"].contains("message") && response["error"]["message"].is_string()) {
                    error_msg = response["error"]["message"].get<std::string>();
                }
                span->end_with_error(error_msg);
            } else {
                nlohmann::json usage_payload = nlohmann::json::object();
                if (response.contains("usage") && response["usage"].is_object()) {
                    auto usage = response["usage"];
                    if (usage.contains("prompt_tokens")) {
                        usage_payload["prompt_tokens"] = usage["prompt_tokens"].get<int>();
                    } else if (usage.contains("input_tokens")) {
                        usage_payload["prompt_tokens"] = usage["input_tokens"].get<int>();
                    }
                    if (usage.contains("total_tokens")) usage_payload["total_tokens"] = usage["total_tokens"].get<int>();
                }
                std::string output_dump = "";
                if (response.contains("data") && response["data"].is_array()) {
                    output_dump = "Embeddings data with " + std::to_string(response["data"].size()) + " vectors.";
                } else {
                    output_dump = response.dump();
                }
                span->end_with_success(usage_payload, output_dump);
            }
        }
        return response;
    } catch (const std::exception& e) {
        if (span) span->end_with_error(e.what());
        throw;
    }
}

json Router::reranking(const json& request) {
    std::string requested_model = request.value("model", "");
    std::shared_ptr<telemetry::InferenceSpan> span = telemetry::TelemetryTracker::start_span("RERANKER", "reranking", requested_model, request);

    try {
        json response = execute_inference(request, [&](WrappedServer* server) {
            ModelTelemetryIdentity identity = get_telemetry_identity(server);
            if (span) {
                span->set_attribute("reranker.backend", identity.recipe);
                span->set_attribute("reranker.device_type", identity.device);
                span->set_attribute("reranker.checkpoint", identity.checkpoint);
                span->set_attribute("reranker.recipe", identity.recipe);
            }
            auto reranking_server = operation_adapter<IRerankingServer>(
                *server, BackendOperation::Reranking, OperationDelivery::Buffered, server->get_model_type());
            if (!reranking_server) {
                return ErrorResponse::from_exception(
                    UnsupportedOperationException("Reranking", device_type_to_string(server->get_device_type()))
                );
            }
            return reranking_server->reranking(request);
        });

        if (span) {
            if (response.contains("error")) {
                std::string error_msg = "Request failed";
                if (response["error"].contains("message") && response["error"]["message"].is_string()) {
                    error_msg = response["error"]["message"].get<std::string>();
                }
                span->end_with_error(error_msg);
            } else {
                nlohmann::json usage_payload = nlohmann::json::object();
                if (response.contains("usage") && response["usage"].is_object()) {
                    auto usage = response["usage"];
                    if (usage.contains("prompt_tokens")) {
                        usage_payload["prompt_tokens"] = usage["prompt_tokens"].get<int>();
                    } else if (usage.contains("input_tokens")) {
                        usage_payload["prompt_tokens"] = usage["input_tokens"].get<int>();
                    }
                    if (usage.contains("total_tokens")) usage_payload["total_tokens"] = usage["total_tokens"].get<int>();
                }
                span->end_with_success(usage_payload, response.dump());
            }
        }
        return response;
    } catch (const std::exception& e) {
        if (span) span->end_with_error(e.what());
        throw;
    }
}

json Router::classify(const json& request) {
    return json(classifier_inference(
        request, "classify", false, [&](WrappedServer* server) -> nlohmann::ordered_json {
        auto classification_server = operation_adapter<IClassificationServer>(
            *server, BackendOperation::Classification, OperationDelivery::Buffered, server->get_model_type());
        if (!classification_server) {
            return ErrorResponse::from_exception(
                UnsupportedOperationException("Classification", device_type_to_string(server->get_device_type()))
            );
        }
        return classification_server->classify(request);
    }));
}

nlohmann::ordered_json Router::systemone(const nlohmann::ordered_json& request) {
    return classifier_inference(
        json(request), "systemone", true, [&](WrappedServer* server) -> nlohmann::ordered_json {
        auto systemone_server = dynamic_cast<ISystemOneServer*>(server);
        if (!systemone_server) {
            return ErrorResponse::from_exception(
                UnsupportedOperationException("SystemOne", device_type_to_string(server->get_device_type()))
            );
        }
        return systemone_server->systemone(request);
    });
}

nlohmann::ordered_json Router::classifier_inference(
        const json& request, const std::string& operation, bool report_usage,
        const std::function<nlohmann::ordered_json(WrappedServer*)>& call) {
    std::string requested_model = request.value("model", "");
    std::shared_ptr<telemetry::InferenceSpan> span = telemetry::TelemetryTracker::start_span("CLASSIFIER", operation, requested_model, request);

    try {
        nlohmann::ordered_json response = execute_inference(
            request, [&](WrappedServer* server) -> nlohmann::ordered_json {
            ModelTelemetryIdentity identity = get_telemetry_identity(server);
            if (span) {
                span->set_attribute("classifier.backend", identity.recipe);
                span->set_attribute("classifier.device_type", identity.device);
                span->set_attribute("classifier.checkpoint", identity.checkpoint);
                span->set_attribute("classifier.recipe", identity.recipe);
            }
            return call(server);
        });

        if (span) {
            if (response.contains("error")) {
                std::string error_msg = "Request failed";
                if (response["error"].contains("message") && response["error"]["message"].is_string()) {
                    error_msg = response["error"]["message"].get<std::string>();
                }
                span->end_with_error(error_msg);
            } else {
                // Scores and answers judge user content; keep them out of telemetry.
                nlohmann::json usage_payload = nlohmann::json::object();
                if (report_usage && response.contains("usage") && response["usage"].is_object() &&
                    response["usage"].contains("input_tokens") &&
                    response["usage"]["input_tokens"].is_number_integer()) {
                    usage_payload["prompt_tokens"] = response["usage"]["input_tokens"].get<int>();
                }
                span->end_with_success(usage_payload, "");
            }
        }
        return response;
    } catch (const std::exception& e) {
        if (span) span->end_with_error(e.what());
        throw;
    }
}

json Router::get_slots() {
    WrappedServer* server = nullptr;
    ISlotsServer* slots_server = nullptr;

    {
        std::unique_lock<std::mutex> lock(load_mutex_);
        wait_for_slot_clearance(lock);
        server = get_most_recent_server();
        if (!server) {
            return ErrorResponse::from_exception(
                ModelNotLoadedException("No models loaded")
            );
        }

        // Check if server supports slots capability
        slots_server = operation_adapter<ISlotsServer>(
            *server, BackendOperation::Slots, OperationDelivery::Buffered, server->get_model_type());
        if (!slots_server) {
            return ErrorResponse::from_exception(
                UnsupportedOperationException("Slots", device_type_to_string(server->get_device_type()))
            );
        }

        // Mark as busy and update access time
        if (!server->acquire_for_inference()) {
            return ErrorResponse::from_exception(ModelNotLoadedException("No models loaded"));
        }
        server->update_access_time();
    } // Lock released here

    // Execute without holding lock (but busy flag prevents eviction)
    try {
        auto response = slots_server->get_slots();
        server->release_inference();
        return response;
    } catch (...) {
        server->release_inference();
        throw;
    }
}

json Router::slots_action(int slot_id, const std::string& action, const json& request_body) {
    WrappedServer* server = nullptr;
    ISlotsServer* slots_server = nullptr;

    {
        std::unique_lock<std::mutex> lock(load_mutex_);
        wait_for_slot_clearance(lock);
        server = get_most_recent_server();
        if (!server) {
            return ErrorResponse::from_exception(
                ModelNotLoadedException("No models loaded")
            );
        }

        // Check if server supports slots capability
        slots_server = operation_adapter<ISlotsServer>(
            *server, BackendOperation::SlotAction, OperationDelivery::Buffered, server->get_model_type());
        if (!slots_server) {
            return ErrorResponse::from_exception(
                UnsupportedOperationException("Slots", device_type_to_string(server->get_device_type()))
            );
        }

        // Mark as busy and update access time
        if (!server->acquire_for_inference()) {
            return ErrorResponse::from_exception(ModelNotLoadedException("No models loaded"));
        }
        server->update_access_time();
    } // Lock released here

    // Execute without holding lock (but busy flag prevents eviction)
    try {
        auto response = slots_server->slots_action(slot_id, action, request_body);
        server->release_inference();
        return response;
    } catch (...) {
        server->release_inference();
        throw;
    }
}

json Router::tokenize(const json& request_body) {
    WrappedServer* server = nullptr;
    ITokenizerServer* tokenizer_server = nullptr;

    {
        std::unique_lock<std::mutex> lock(load_mutex_);
        wait_for_slot_clearance(lock);
        server = get_most_recent_server();
        if (!server) {
            return ErrorResponse::from_exception(
                ModelNotLoadedException("No models loaded")
            );
        }

        // Check if server supports tokenize capability
        tokenizer_server = operation_adapter<ITokenizerServer>(
            *server, BackendOperation::Tokenize, OperationDelivery::Buffered, server->get_model_type());
        if (!tokenizer_server) {
            return ErrorResponse::from_exception(
                UnsupportedOperationException("Tokenization", device_type_to_string(server->get_device_type()))
            );
        }

        // Mark as busy and update access time
        if (!server->acquire_for_inference()) {
            return ErrorResponse::from_exception(ModelNotLoadedException("No models loaded"));
        }
        server->update_access_time();
    } // Lock released here

    // Execute without holding lock (but busy flag prevents eviction)
    try {
        auto response = tokenizer_server->tokenize(request_body);
        server->release_inference();
        return response;
    } catch (...) {
        server->release_inference();
        throw;
    }
}

static std::string responses_output_text(const json& response) {
    std::string text;
    if (!response.contains("output") || !response["output"].is_array()) return text;
    for (const auto& item : response["output"]) {
        if (!item.is_object() || !item.contains("content") || !item["content"].is_array()) continue;
        for (const auto& part : item["content"]) {
            if (part.is_object() && part.contains("type") && part["type"] == "output_text" &&
                part.contains("text") && part["text"].is_string()) {
                text += part["text"].get<std::string>();
            }
        }
    }
    return text;
}

json Router::responses(const json& request) {
    std::string requested_model = request.value("model", "");
    std::shared_ptr<telemetry::InferenceSpan> span = telemetry::TelemetryTracker::start_span("LLM", "responses", requested_model, request);

    try {
        std::string metrics_url;
        std::function<std::map<std::string, nlohmann::json>(const std::string&)> metrics_parser;
        json response = execute_inference(request, [&](WrappedServer* server) {
            ModelTelemetryIdentity identity = get_telemetry_identity(server);
            if (span) {
                span->set_attribute("llm.backend", identity.recipe);
                span->set_attribute("llm.device_type", identity.device);
                span->set_attribute("llm.checkpoint", identity.checkpoint);
                span->set_attribute("llm.recipe", identity.recipe);
                if (request.contains("temperature")) span->set_attribute("llm.config.temperature", request["temperature"]);
                if (request.contains("top_p")) span->set_attribute("llm.config.top_p", request["top_p"]);
                if (request.contains("max_output_tokens")) span->set_attribute("llm.config.max_output_tokens", request["max_output_tokens"]);
                metrics_url = server->get_additional_telemetry_url();
                metrics_parser = server->get_additional_telemetry_parser();
            }
            return server->dispatch_completion_operation(BackendOperation::Responses, request);
        });

        if (span) {
            if (response.contains("error") && !response["error"].is_null()) {
                std::string error_msg = "Request failed";
                if (response["error"].is_object() && response["error"].contains("message") &&
                    response["error"]["message"].is_string()) {
                    error_msg = response["error"]["message"].get<std::string>();
                }
                if (WrappedServer::current_request_cancel_context().cancelled()) {
                    span->end_aborted();
                } else {
                    span->end_with_error(error_msg);
                }
            } else {
                auto perf = StreamingProxy::extract_telemetry(response);
                if (perf.time_to_first_token > 0) {
                    span->set_attribute("llm.performance.time_to_first_token", perf.time_to_first_token);
                }
                if (perf.tokens_per_second > 0) {
                    span->set_attribute("llm.performance.tokens_per_second", perf.tokens_per_second);
                }

                telemetry::end_llm_span_async(span, metrics_url, metrics_parser, StreamingProxy::usage_payload(perf),
                                              span->wants_content() ? responses_output_text(response) : "");
            }
        }
        return response;
    } catch (const std::exception& e) {
        if (span) span->end_with_error(e.what());
        throw;
    }
}

json Router::audio_transcriptions(const json& request) {
    return execute_inference(request, [&](WrappedServer* server) {
        auto transcription_server = operation_adapter<ITranscriptionServer>(
            *server, BackendOperation::Transcription, OperationDelivery::Buffered, server->get_model_type());
        if (!transcription_server) {
            transcription_server = operation_rejection_adapter<ITranscriptionServer>(
                *server, BackendOperation::Transcription, OperationDelivery::Buffered, server->get_model_type());
        }
        if (!transcription_server) {
            return ErrorResponse::from_exception(
                UnsupportedOperationException("Audio transcription", device_type_to_string(server->get_device_type()))
            );
        }
        return transcription_server->audio_transcriptions(request);
    });
}

void Router::audio_speech(const json& request, httplib::DataSink& sink, OperationDelivery delivery) {
    execute_streaming(request.dump(), sink, [&](WrappedServer* server) {
        if (server->get_model_type() != ModelType::TTS) {
            throw InvalidRequestException(
                "model '" + server->get_model_name() +
                "' is not a text-to-speech model");
        }
        auto tts_server = operation_adapter<ITextToSpeechServer>(
            *server, BackendOperation::TextToSpeech, delivery, server->get_model_type());
        if (!tts_server) {
            throw UnsupportedOperationException("Text to speech", device_type_to_string(server->get_device_type()));
        }
        tts_server->audio_speech(request, sink);
    });
}

std::vector<std::string> Router::audio_speech_supported_formats(const std::string& model_name) {
    std::lock_guard<std::mutex> lock(load_mutex_);
    auto tts_server = operation_metadata_adapter<ITextToSpeechServer>(
        find_server_by_model_name(resolve_model_name(model_name)), BackendOperation::TextToSpeech,
        OperationDelivery::Buffered);
    return tts_server ? tts_server->supported_audio_formats() : std::vector<std::string>{};
}

std::vector<std::string> Router::audio_speech_supported_streaming_formats(const std::string& model_name) {
    std::lock_guard<std::mutex> lock(load_mutex_);
    auto tts_server = operation_metadata_adapter<ITextToSpeechServer>(
        find_server_by_model_name(resolve_model_name(model_name)), BackendOperation::TextToSpeech,
        OperationDelivery::Streaming);
    return tts_server ? tts_server->supported_streaming_audio_formats() : std::vector<std::string>{};
}

AudioFormatMetadata Router::audio_speech_format_metadata(
    const std::string& model_name, const std::string& response_format, OperationDelivery delivery) {
    std::lock_guard<std::mutex> lock(load_mutex_);
    auto* server = find_server_by_model_name(resolve_model_name(model_name));
    if (!server || server->get_model_type() != ModelType::TTS) {
        return {};
    }
    auto* tts_server = operation_adapter<ITextToSpeechServer>(
        *server, BackendOperation::TextToSpeech, delivery, server->get_model_type());
    return tts_server ? tts_server->audio_format_metadata(response_format)
                      : AudioFormatMetadata{};
}

json Router::image_generations(const json& request, std::atomic<bool>* cancel) {
    std::optional<WrappedServer::RequestCancelScope> cancel_scope;
    if (cancel) {
        cancel_scope.emplace(utils::RequestCancelToken{cancel});
    }
    return execute_inference(request, [&](WrappedServer* server) {
        json rejected = reject_video_or_mesh_model(server);
        if (!rejected.is_null()) {
            return rejected;
        }
        auto image_server = operation_adapter<IImageServer>(
            *server, BackendOperation::ImageGeneration, OperationDelivery::Buffered, server->get_model_type());
        if (!image_server) {
            return ErrorResponse::from_exception(
                UnsupportedOperationException("Image generation", device_type_to_string(server->get_device_type()))
            );
        }
        return image_server->image_generations(request);
    });
}

json Router::video_generations(const json& request, std::atomic<bool>* cancel,
                               const IVideoServer::ProgressFn& progress) {
    return execute_inference(request, [&](WrappedServer* server) {
        if (server->get_model_type() != ModelType::VIDEO) {
            return ErrorResponse::from_exception(InvalidRequestException(
                "model '" + server->get_model_name() + "' is not a video model"));
        }
        auto video_server = dynamic_cast<IVideoServer*>(server);
        if (!video_server) {
            return ErrorResponse::from_exception(
                UnsupportedOperationException("Video generation", device_type_to_string(server->get_device_type()))
            );
        }
        return video_server->video_generations(request, cancel, progress);
    });
}

json Router::image_edits(const json& request, std::atomic<bool>* cancel) {
    std::optional<WrappedServer::RequestCancelScope> cancel_scope;
    if (cancel) {
        cancel_scope.emplace(utils::RequestCancelToken{cancel});
    }
    return execute_inference(request, [&](WrappedServer* server) {
        json rejected = reject_video_or_mesh_model(server);
        if (!rejected.is_null()) {
            return rejected;
        }
        auto image_server = operation_adapter<IImageServer>(
            *server, BackendOperation::ImageEdits, OperationDelivery::Buffered, server->get_model_type());
        if (!image_server) {
            return ErrorResponse::from_exception(
                UnsupportedOperationException("Image editing", device_type_to_string(server->get_device_type()))
            );
        }
        return image_server->image_edits(request);
    });
}

json Router::image_variations(const json& request, std::atomic<bool>* cancel) {
    std::optional<WrappedServer::RequestCancelScope> cancel_scope;
    if (cancel) {
        cancel_scope.emplace(utils::RequestCancelToken{cancel});
    }
    return execute_inference(request, [&](WrappedServer* server) {
        json rejected = reject_video_or_mesh_model(server);
        if (!rejected.is_null()) {
            return rejected;
        }
        auto image_server = operation_adapter<IImageServer>(
            *server, BackendOperation::ImageVariations, OperationDelivery::Buffered, server->get_model_type());
        if (!image_server) {
            image_server = operation_rejection_adapter<IImageServer>(
                *server, BackendOperation::ImageVariations, OperationDelivery::Buffered, server->get_model_type());
        }
        if (!image_server) {
            return ErrorResponse::from_exception(
                UnsupportedOperationException("Image variations", device_type_to_string(server->get_device_type()))
            );
        }
        return image_server->image_variations(request);
    });
}

void Router::audio_generations(const json& request, httplib::DataSink& sink) {
    execute_streaming(request.dump(), sink, [&](WrappedServer* server) {
        if (server->get_model_type() != ModelType::AUDIO_GENERATION) {
            throw InvalidRequestException(
                "model '" + server->get_model_name() +
                "' is not an audio-generation model");
        }
        auto audio_server = operation_adapter<IAudioGenerationServer>(
            *server, BackendOperation::AudioGeneration, OperationDelivery::Buffered, server->get_model_type());
        if (!audio_server) {
            throw UnsupportedOperationException("Audio generation", device_type_to_string(server->get_device_type()));
        }
        audio_server->audio_generations(request, sink);
    });
}

std::vector<std::string> Router::audio_generation_supported_formats(const std::string& model_name) {
    std::lock_guard<std::mutex> lock(load_mutex_);
    auto audio_server = operation_metadata_adapter<IAudioGenerationServer>(
        find_server_by_model_name(resolve_model_name(model_name)), BackendOperation::AudioGeneration,
        OperationDelivery::Buffered);
    return audio_server ? audio_server->supported_audio_formats() : std::vector<std::string>{};
}

AudioFormatMetadata Router::audio_generation_format_metadata(
    const std::string& model_name, const std::string& response_format) {
    std::lock_guard<std::mutex> lock(load_mutex_);
    auto* server = find_server_by_model_name(resolve_model_name(model_name));
    if (!server || server->get_model_type() != ModelType::AUDIO_GENERATION) {
        return {};
    }
    auto* audio_server = operation_adapter<IAudioGenerationServer>(
        *server, BackendOperation::AudioGeneration, OperationDelivery::Buffered, server->get_model_type());
    return audio_server ? audio_server->audio_format_metadata(response_format)
                        : AudioFormatMetadata{};
}

void Router::model_3d_generations(const json& request, httplib::DataSink& sink) {
    execute_streaming(request.dump(), sink, [&](WrappedServer* server) {
        auto model_server = operation_adapter<IModel3DServer>(
            *server, BackendOperation::Model3DGeneration, OperationDelivery::Buffered, server->get_model_type());
        if (!model_server) {
            throw UnsupportedOperationException("3D generation", device_type_to_string(server->get_device_type()));
        }
        model_server->model_3d_generations(request, sink);
    });
}

json Router::get_stats() const {
    std::lock_guard<std::mutex> lock(telemetry_mutex_);
    json stats = aggregate_telemetry_.to_json();
    stats["routing_decisions_total"] = routing_decisions_total_;
    stats["routing_switches_total"] = routing_switches_total_;
    const auto live = live_throughput_.snapshot();
    stats["live"] = {{"active_requests", live.active_requests},
                     {"estimated_tokens_per_second", live.estimated_tokens_per_second}};
    return stats;
}

json Router::collect_engine_telemetry(std::chrono::milliseconds budget) const {
    // Each worker owns its server pin and releases it when get_additional_telemetry() returns,
    // even if this call stops waiting after budget expires.
    struct Call {
        std::mutex m;
        std::condition_variable cv;
        bool done = false;
        std::map<std::string, json> data;
        std::string error;
    };
    std::vector<std::pair<std::string, std::shared_ptr<Call>>> calls;
    {
        std::lock_guard<std::mutex> lock(load_mutex_);
        for (const auto& owned : loaded_servers_) {
            WrappedServer* server = owned.get();
            if (!server || !server->is_backend_alive() || !server->try_pin_ready()) {
                continue;
            }
            auto call = std::make_shared<Call>();
            const std::string model_name = model_manager_
                ? model_manager_->get_public_model_name(server->get_model_name())
                : server->get_model_name();
            calls.emplace_back(model_name, call);
            try {
                std::thread([server, call] {
                    std::map<std::string, json> data;
                    std::string error;
                    try {
                        data = server->get_additional_telemetry();
                    } catch (const std::exception& e) {
                        error = e.what();
                    } catch (...) {
                        error = "unknown error";
                    }
                    server->release_inference();
                    std::lock_guard<std::mutex> guard(call->m);
                    call->data = std::move(data);
                    call->error = std::move(error);
                    call->done = true;
                    call->cv.notify_all();
                }).detach();
            } catch (...) {
                server->release_inference();
                calls.pop_back();
            }
        }
    }

    json out = json::object();
    const auto deadline = std::chrono::steady_clock::now() + budget;
    for (auto& [model, call] : calls) {
        std::unique_lock<std::mutex> lock(call->m);
        if (!call->cv.wait_until(lock, deadline, [&] { return call->done; })) {
            out[model] = {{"error", "telemetry timed out"}};
        } else if (!call->error.empty()) {
            out[model] = {{"error", call->error}};
        } else if (!call->data.empty()) {
            json entry = json::object();
            for (auto& [key, value] : call->data) {
                entry[key] = std::move(value);
            }
            out[model] = std::move(entry);
        }
    }
    return out;
}

json Router::get_metrics_snapshot() const {
    json result;
    result["loaded_models"] = json::array();
    result["model_metrics"] = json::array();
    result["totals"] = {
        {"requests", 0},
        {"input_tokens", 0},
        {"output_tokens", 0},
        {"prompt_tokens", 0},
        {"cache_tokens", 0},
        {"routing_decisions", 0},
        {"routing_switches", 0}
    };

    std::map<std::string, ModelTelemetryIdentity> loaded_identities;

    {
        std::lock_guard<std::mutex> lock(load_mutex_);
        for (const auto& server : loaded_servers_) {
            ModelTelemetryIdentity identity = get_telemetry_identity(server.get());
            loaded_identities[identity.key()] = identity;

            json model_info;
            model_info["model_name"] = model_manager_->get_public_model_name(identity.model_name);
            model_info["checkpoint"] = identity.checkpoint;
            model_info["type"] = identity.type;
            model_info["device"] = identity.device;
            model_info["backend_url"] = server->get_address();
            model_info["pid"] = server->get_process_id();
            model_info["recipe"] = identity.recipe;
            result["loaded_models"].push_back(model_info);
        }
    }

    {
        std::lock_guard<std::mutex> lock(telemetry_mutex_);
        for (const auto& item : telemetry_by_model_) {
            const auto& record = item.second;
            json model_info;
            model_info["model_name"] = model_manager_->get_public_model_name(record.identity.model_name);
            model_info["checkpoint"] = record.identity.checkpoint;
            model_info["type"] = record.identity.type;
            model_info["device"] = record.identity.device;
            model_info["recipe"] = record.identity.recipe;
            model_info["loaded"] = loaded_identities.find(item.first) != loaded_identities.end();
            model_info["telemetry"] = record.telemetry.to_json();
            result["model_metrics"].push_back(model_info);
        }

        for (const auto& item : loaded_identities) {
            if (telemetry_by_model_.find(item.first) != telemetry_by_model_.end()) {
                continue;
            }
            const auto& identity = item.second;
            json model_info;
            model_info["model_name"] = model_manager_->get_public_model_name(identity.model_name);
            model_info["checkpoint"] = identity.checkpoint;
            model_info["type"] = identity.type;
            model_info["device"] = identity.device;
            model_info["recipe"] = identity.recipe;
            model_info["loaded"] = true;
            model_info["telemetry"] = Telemetry().to_json();
            result["model_metrics"].push_back(model_info);
        }

        result["totals"]["requests"] = aggregate_telemetry_.request_count_total;
        result["totals"]["input_tokens"] = aggregate_telemetry_.input_tokens_total;
        result["totals"]["output_tokens"] = aggregate_telemetry_.output_tokens_total;
        result["totals"]["prompt_tokens"] = aggregate_telemetry_.prompt_tokens_total;
        result["totals"]["cache_tokens"] = aggregate_telemetry_.cache_tokens_total;
        result["totals"]["routing_decisions"] = routing_decisions_total_;
        result["totals"]["routing_switches"] = routing_switches_total_;
    }

    return result;
}

ModelTelemetryIdentity Router::get_telemetry_identity(WrappedServer* server) const {
    if (!server) {
        return {};
    }

    RecipeOptions recipe_options = server->get_recipe_options();
    return {
        server->get_model_name(),
        server->get_checkpoint(),
        model_type_to_string(server->get_model_type()),
        device_type_to_string(server->get_device_type()),
        recipe_options.get_recipe()
    };
}

void Router::record_request_telemetry_for_model(const ModelTelemetryIdentity& identity,
                                                const StreamingProxy::TelemetryData& telemetry) {
    if (identity.model_name.empty()) {
        return;
    }

    // One request = one atomic update under a single lock hold, so concurrent
    // requests can interleave whole updates but never mix fields of two
    // requests (e.g. one request's cache reset landing on another's value).
    const int prompt_tokens = telemetry.prompt_tokens >= 0
        ? telemetry.prompt_tokens
        : (telemetry.input_tokens > 0 ? telemetry.input_tokens : -1);

    std::lock_guard<std::mutex> lock(telemetry_mutex_);
    ModelTelemetryRecord& record = telemetry_by_model_[identity.key()];
    record.identity = identity;

    for (Telemetry* t : {&record.telemetry, &aggregate_telemetry_}) {
        t->input_tokens = telemetry.input_tokens;
        t->output_tokens = telemetry.output_tokens;
        t->time_to_first_token = telemetry.time_to_first_token;
        t->tokens_per_second = telemetry.tokens_per_second;
        t->cache_tokens = telemetry.cache_tokens >= 0 ? telemetry.cache_tokens : -1;
        t->request_count_total++;
        if (prompt_tokens >= 0) {
            t->prompt_tokens = prompt_tokens;
        }
        if (telemetry.input_tokens > 0) {
            t->input_tokens_total += static_cast<uint64_t>(telemetry.input_tokens);
        }
        if (telemetry.output_tokens > 0) {
            t->output_tokens_total += static_cast<uint64_t>(telemetry.output_tokens);
        }
        if (prompt_tokens > 0) {
            t->prompt_tokens_total += static_cast<uint64_t>(prompt_tokens);
        }
        if (telemetry.cache_tokens > 0) {
            t->cache_tokens_total += static_cast<uint64_t>(telemetry.cache_tokens);
        }
    }
}

void Router::note_route_decision(uint64_t conversation_fingerprint, const std::string& route_to) {
    static constexpr size_t kRouteFingerprintCapacity = 1024;

    std::lock_guard<std::mutex> lock(telemetry_mutex_);
    routing_decisions_total_++;

    auto it = route_last_target_.find(conversation_fingerprint);
    if (it != route_last_target_.end()) {
        if (it->second.first != route_to) {
            routing_switches_total_++;
            it->second.first = route_to;
        }
        route_fingerprint_lru_.splice(route_fingerprint_lru_.begin(),
                                      route_fingerprint_lru_, it->second.second);
        return;
    }

    route_fingerprint_lru_.push_front(conversation_fingerprint);
    route_last_target_[conversation_fingerprint] = {route_to, route_fingerprint_lru_.begin()};
    if (route_last_target_.size() > kRouteFingerprintCapacity) {
        route_last_target_.erase(route_fingerprint_lru_.back());
        route_fingerprint_lru_.pop_back();
    }
}

void Router::update_request_telemetry(const std::string& model_name,
                                      const StreamingProxy::TelemetryData& telemetry) {
    ModelTelemetryIdentity identity;
    {
        std::lock_guard<std::mutex> lock(load_mutex_);
        WrappedServer* server = model_name.empty()
            ? get_most_recent_server()
            : find_server_by_model_name(resolve_model_name(model_name));
        identity = get_telemetry_identity(server);
    }
    record_request_telemetry_for_model(identity, telemetry);
}

void Router::chat_completion_stream(const std::string& request_body, httplib::DataSink& sink) {
    json request_json;
    try {
        request_json = json::parse(request_body);
    } catch (...) {}
    std::string requested_model = request_json.value("model", "");

    std::shared_ptr<telemetry::InferenceSpan> span = telemetry::TelemetryTracker::start_span("LLM", "chat.completions", requested_model, request_json);
    if (span) telemetry::apply_route_attributes(*span);
    auto live_request = live_throughput_.start();

    bool hide_outputs = !span || !span->wants_content();
    bool hide_thinking = hide_outputs;
    if (auto* config = RuntimeConfig::global()) {
        hide_outputs = hide_outputs || config->telemetry_hide_outputs();
        hide_thinking = hide_thinking || config->telemetry_hide_thinking();
    }

    auto accumulated_text = std::make_shared<std::string>();
    auto accumulated_reasoning = std::make_shared<std::string>();
    auto accumulated_tool_calls = std::make_shared<std::map<int, telemetry::ToolCall>>();
    auto line_buffer = std::make_shared<std::string>();

    httplib::DataSink telemetry_sink;
    telemetry_sink.write = [accumulated_text, accumulated_reasoning, accumulated_tool_calls, line_buffer, &sink, hide_outputs, hide_thinking, &live_request](const char* data, size_t len) -> bool {
        bool success = false;
        if (sink.write) {
            success = sink.write(data, len);
        }
        line_buffer->append(data, len);
        StreamingProxy::process_sse_lines(*line_buffer, [accumulated_text, accumulated_reasoning, accumulated_tool_calls, hide_outputs, hide_thinking, &live_request](const std::string& line) {
            if (line.rfind("data: ", 0) == 0) {
                std::string json_str = line.substr(6);
                if (json_str.find("[DONE]") == std::string::npos) {
                    try {
                        auto parsed = json::parse(json_str);
                        observe_stream_content(live_request, parsed);
                        if (parsed.contains("choices") && parsed["choices"].is_array() && !parsed["choices"].empty()) {
                            auto delta = parsed["choices"][0]["delta"];
                            if (!hide_thinking) {
                                if (delta.contains("reasoning_content") && delta["reasoning_content"].is_string()) {
                                    *accumulated_reasoning += delta["reasoning_content"].get<std::string>();
                                } else if (delta.contains("thinking") && delta["thinking"].is_string()) {
                                    *accumulated_reasoning += delta["thinking"].get<std::string>();
                                }
                            }
                            if (!hide_outputs) {
                                if (delta.contains("content") && delta["content"].is_string()) {
                                    *accumulated_text += delta["content"].get<std::string>();
                                }
                                if (delta.contains("tool_calls") && delta["tool_calls"].is_array()) {
                                    for (const auto& tc : delta["tool_calls"]) {
                                        int idx = tc.value("index", 0);
                                        auto& entry = (*accumulated_tool_calls)[idx];
                                        if (tc.contains("id") && tc["id"].is_string()) {
                                            entry.id = tc["id"].get<std::string>();
                                        }
                                        if (tc.contains("function") && tc["function"].is_object()) {
                                            auto fn = tc["function"];
                                            if (fn.contains("name") && fn["name"].is_string()) {
                                                entry.function_name += fn["name"].get<std::string>();
                                            }
                                            if (fn.contains("arguments") && fn["arguments"].is_string()) {
                                                entry.function_arguments += fn["arguments"].get<std::string>();
                                            }
                                        }
                                    }
                                }
                            }
                        }
                    } catch (...) {}
                }
            }
        });
        return success;
    };

    telemetry_sink.is_writable = [&sink]() -> bool {
        return sink.is_writable ? sink.is_writable() : true;
    };

    telemetry_sink.done = [&sink]() {
        if (sink.done) {
            sink.done();
        }
    };

    telemetry_sink.done_with_trailer = [&sink](const httplib::Headers& trailer) {
        if (sink.done_with_trailer) {
            sink.done_with_trailer(trailer);
        } else if (sink.done) {
            sink.done();
        }
    };

    try {
        execute_streaming(request_body, telemetry_sink, [&](WrappedServer* server) {
            ModelTelemetryIdentity identity = get_telemetry_identity(server);

            if (span) {
                span->set_attribute("llm.backend", identity.recipe);
                span->set_attribute("llm.device_type", identity.device);
                span->set_attribute("llm.checkpoint", identity.checkpoint);
                span->set_attribute("llm.recipe", identity.recipe);
                if (request_json.contains("temperature")) span->set_attribute("llm.config.temperature", request_json["temperature"]);
                if (request_json.contains("top_p")) span->set_attribute("llm.config.top_p", request_json["top_p"]);
                if (request_json.contains("max_tokens")) span->set_attribute("llm.config.max_tokens", request_json["max_tokens"]);
                if (request_json.contains("max_completion_tokens")) span->set_attribute("llm.config.max_completion_tokens", request_json["max_completion_tokens"]);
            }

            // The context belongs to this backend attempt, never to the model's
            // global latest-request telemetry or to a subsequently reused slot.
            json body = request_json;
            chat_context::Response context(body, identity.recipe, server->chat_context_capacity(), true);
            chat_context::Stream stream(context, [&](const char* data, std::size_t length) {
                return telemetry_sink.write(data, length);
            });
            httplib::DataSink context_sink;
            context_sink.write = [&](const char* data, std::size_t length) {
                return stream.write(data, length);
            };
            context_sink.is_writable = telemetry_sink.is_writable;
            context_sink.done = [&]() {
                stream.finish();
                telemetry_sink.done();
            };
            context_sink.done_with_trailer = [&](const httplib::Headers& trailer) {
                stream.finish();
                telemetry_sink.done_with_trailer(trailer);
            };
            const std::string forwarded = context.hides_usage() || context.hides_verbose()
                ? body.dump() : request_body;
            server->dispatch_streaming_operation(BackendOperation::ChatCompletion, forwarded,
                context.enabled() ? context_sink : telemetry_sink, true, utils::HttpClient::kNoTimeout,
                [this, identity, span, accumulated_text, accumulated_reasoning, accumulated_tool_calls, server](
                    const StreamingProxy::TelemetryData& telemetry) {
                    if (!telemetry.error_message.empty()) {
                        if (span && telemetry.client_disconnected) {
                            span->end_aborted(telemetry.output_chunks);
                        } else if (span) {
                            span->end_with_error(telemetry.error_message);
                        }
                        return;
                    }
                    record_request_telemetry_for_model(identity, telemetry);

                    if (span) {
                        nlohmann::json usage_payload = StreamingProxy::usage_payload(telemetry);
                        span->set_attribute("llm.performance.time_to_first_token", telemetry.time_to_first_token);
                        span->set_attribute("llm.performance.tokens_per_second", telemetry.tokens_per_second);
                        std::string final_output = *accumulated_text;
                        if (!accumulated_reasoning->empty()) {
                            final_output = "<think>\n" + *accumulated_reasoning + "\n</think>\n" + final_output;
                        }

                        std::vector<telemetry::ToolCall> tool_calls;
                        for (auto& [_, tc] : *accumulated_tool_calls) {
                            tool_calls.push_back(std::move(tc));
                        }

                        std::string url;
                        std::function<std::map<std::string, nlohmann::json>(const std::string&)> parser;
                        if (server) {
                            url = server->get_additional_telemetry_url();
                            parser = server->get_additional_telemetry_parser();
                        }
                        telemetry::end_llm_span_async(span, url, parser, usage_payload, final_output, tool_calls);
                    }
                });
        }, span);
    } catch (const std::exception& e) {
        if (span) span->end_with_error(e.what());
        throw;
    } catch (...) {
        if (span) span->end_with_error("Unknown error during streaming");
        throw;
    }
}

void Router::completion_stream(const std::string& request_body, httplib::DataSink& sink) {
    json request_json;
    try {
        request_json = json::parse(request_body);
    } catch (...) {}
    std::string requested_model = request_json.value("model", "");

    std::shared_ptr<telemetry::InferenceSpan> span = telemetry::TelemetryTracker::start_span("LLM", "completions", requested_model, request_json);
    if (span) telemetry::apply_route_attributes(*span);
    auto live_request = live_throughput_.start();

    bool hide_outputs = !span || !span->wants_content();
    if (auto* config = RuntimeConfig::global()) {
        hide_outputs = hide_outputs || config->telemetry_hide_outputs();
    }

    auto accumulated_text = std::make_shared<std::string>();
    auto line_buffer = std::make_shared<std::string>();

    httplib::DataSink telemetry_sink;
    telemetry_sink.write = [accumulated_text, line_buffer, &sink, hide_outputs, &live_request](const char* data, size_t len) -> bool {
        bool success = false;
        if (sink.write) {
            success = sink.write(data, len);
        }
        line_buffer->append(data, len);
        StreamingProxy::process_sse_lines(*line_buffer, [accumulated_text, hide_outputs, &live_request](const std::string& line) {
            if (line.rfind("data: ", 0) == 0) {
                std::string json_str = line.substr(6);
                if (json_str.find("[DONE]") == std::string::npos) {
                    try {
                        auto parsed = json::parse(json_str);
                        observe_stream_content(live_request, parsed);
                        if (parsed.contains("choices") && parsed["choices"].is_array() && !parsed["choices"].empty()) {
                            auto choice = parsed["choices"][0];
                            if (!hide_outputs) {
                                if (choice.contains("text") && choice["text"].is_string()) {
                                    *accumulated_text += choice["text"].get<std::string>();
                                }
                            }
                        }
                    } catch (...) {}
                }
            }
        });
        return success;
    };

    telemetry_sink.is_writable = [&sink]() -> bool {
        return sink.is_writable ? sink.is_writable() : true;
    };

    telemetry_sink.done = [&sink]() {
        if (sink.done) {
            sink.done();
        }
    };

    telemetry_sink.done_with_trailer = [&sink](const httplib::Headers& trailer) {
        if (sink.done_with_trailer) {
            sink.done_with_trailer(trailer);
        } else if (sink.done) {
            sink.done();
        }
    };

    try {
        execute_streaming(request_body, telemetry_sink, [&](WrappedServer* server) {
            ModelTelemetryIdentity identity = get_telemetry_identity(server);

            if (span) {
                span->set_attribute("llm.backend", identity.recipe);
                span->set_attribute("llm.device_type", identity.device);
                span->set_attribute("llm.checkpoint", identity.checkpoint);
                span->set_attribute("llm.recipe", identity.recipe);
                if (request_json.contains("temperature")) span->set_attribute("llm.config.temperature", request_json["temperature"]);
                if (request_json.contains("top_p")) span->set_attribute("llm.config.top_p", request_json["top_p"]);
                if (request_json.contains("max_tokens")) span->set_attribute("llm.config.max_tokens", request_json["max_tokens"]);
            }

            server->dispatch_streaming_operation(BackendOperation::Completion, request_body, telemetry_sink, true, utils::HttpClient::kNoTimeout,
                [this, identity, span, accumulated_text, server](
                    const StreamingProxy::TelemetryData& telemetry) {
                    if (!telemetry.error_message.empty()) {
                        if (span && telemetry.client_disconnected) {
                            span->end_aborted(telemetry.output_chunks);
                        } else if (span) {
                            span->end_with_error(telemetry.error_message);
                        }
                        return;
                    }
                    record_request_telemetry_for_model(identity, telemetry);

                    if (span) {
                        nlohmann::json usage_payload = StreamingProxy::usage_payload(telemetry);
                        span->set_attribute("llm.performance.time_to_first_token", telemetry.time_to_first_token);
                        span->set_attribute("llm.performance.tokens_per_second", telemetry.tokens_per_second);

                        std::string url;
                        std::function<std::map<std::string, nlohmann::json>(const std::string&)> parser;
                        if (server) {
                            url = server->get_additional_telemetry_url();
                            parser = server->get_additional_telemetry_parser();
                        }
                        telemetry::end_llm_span_async(span, url, parser, usage_payload, *accumulated_text);
                    }
                });
        }, span);
    } catch (const std::exception& e) {
        if (span) span->end_with_error(e.what());
        throw;
    } catch (...) {
        if (span) span->end_with_error("Unknown error during streaming");
        throw;
    }
}

void Router::responses_stream(const std::string& request_body, httplib::DataSink& sink) {
    json request_json;
    try {
        request_json = json::parse(request_body);
    } catch (...) {}
    std::string requested_model = request_json.value("model", "");

    std::shared_ptr<telemetry::InferenceSpan> span = telemetry::TelemetryTracker::start_span("LLM", "responses", requested_model, request_json);
    if (span) telemetry::apply_route_attributes(*span);
    auto live_request = live_throughput_.start();

    bool hide_outputs = !span || !span->wants_content();
    if (auto* config = RuntimeConfig::global()) {
        hide_outputs = hide_outputs || config->telemetry_hide_outputs();
    }

    auto accumulated_text = std::make_shared<std::string>();
    auto line_buffer = std::make_shared<std::string>();

    httplib::DataSink telemetry_sink;
    telemetry_sink.write = [accumulated_text, line_buffer, &sink, hide_outputs, &live_request](const char* data, size_t len) -> bool {
        bool success = false;
        if (sink.write) {
            success = sink.write(data, len);
        }
        line_buffer->append(data, len);
        StreamingProxy::process_sse_lines(*line_buffer, [accumulated_text, hide_outputs, &live_request](const std::string& line) {
            if (line.rfind("data: ", 0) == 0) {
                std::string json_str = line.substr(6);
                if (json_str.find("[DONE]") == std::string::npos) {
                    try {
                        auto parsed = json::parse(json_str);
                        observe_stream_content(live_request, parsed);
                        if (!hide_outputs) {
                            StreamingProxy::accumulate_responses_delta(parsed, *accumulated_text);
                        }
                    } catch (...) {}
                }
            }
        });
        return success;
    };

    telemetry_sink.is_writable = [&sink]() -> bool {
        return sink.is_writable ? sink.is_writable() : true;
    };

    telemetry_sink.done = [&sink]() {
        if (sink.done) {
            sink.done();
        }
    };

    telemetry_sink.done_with_trailer = [&sink](const httplib::Headers& trailer) {
        if (sink.done_with_trailer) {
            sink.done_with_trailer(trailer);
        } else if (sink.done) {
            sink.done();
        }
    };

    try {
        execute_streaming(request_body, telemetry_sink, [&](WrappedServer* server) {
            ModelTelemetryIdentity identity = get_telemetry_identity(server);

            if (span) {
                span->set_attribute("llm.backend", identity.recipe);
                span->set_attribute("llm.device_type", identity.device);
                span->set_attribute("llm.checkpoint", identity.checkpoint);
                span->set_attribute("llm.recipe", identity.recipe);
                if (request_json.contains("temperature")) span->set_attribute("llm.config.temperature", request_json["temperature"]);
                if (request_json.contains("top_p")) span->set_attribute("llm.config.top_p", request_json["top_p"]);
                if (request_json.contains("max_tokens")) span->set_attribute("llm.config.max_tokens", request_json["max_tokens"]);
            }

            server->dispatch_streaming_operation(BackendOperation::Responses, request_body, telemetry_sink, true, utils::HttpClient::kNoTimeout,
                [this, identity, span, accumulated_text, server](
                    const StreamingProxy::TelemetryData& telemetry) {
                    if (!telemetry.error_message.empty()) {
                        if (span && telemetry.client_disconnected) {
                            span->end_aborted(telemetry.output_chunks);
                        } else if (span) {
                            span->end_with_error(telemetry.error_message);
                        }
                        return;
                    }
                    record_request_telemetry_for_model(identity, telemetry);

                    if (span) {
                        nlohmann::json usage_payload = StreamingProxy::usage_payload(telemetry);
                        span->set_attribute("llm.performance.time_to_first_token", telemetry.time_to_first_token);
                        span->set_attribute("llm.performance.tokens_per_second", telemetry.tokens_per_second);

                        std::string url;
                        std::function<std::map<std::string, nlohmann::json>(const std::string&)> parser;
                        if (server) {
                            url = server->get_additional_telemetry_url();
                            parser = server->get_additional_telemetry_parser();
                        }
                        telemetry::end_llm_span_async(span, url, parser, usage_payload, *accumulated_text);
                    }
                });
        }, span);
    } catch (const std::exception& e) {
        if (span) span->end_with_error(e.what());
        throw;
    } catch (...) {
        if (span) span->end_with_error("Unknown error during streaming");
        throw;
    }
}

int Router::count_pinned_servers_in_pool(
    ModelType type,
    ResidencyClass residency_class) const {
    int count = 0;
    for (const auto& server : loaded_servers_) {
        if (is_unmetered_recipe(server->get_recipe_options().get_recipe())) {
            continue;
        }
        if (server->is_backend_alive() &&
            server->get_model_type() == type &&
            server->get_residency_class() == residency_class &&
            server->is_pinned()) {
            count++;
        }
    }
    return count;
}

json Router::get_pinned_model_counts() const {
    std::lock_guard<std::mutex> lock(load_mutex_);
    return {
        {"llm", count_pinned_servers_in_pool(ModelType::LLM, ResidencyClass::Standard)},
        {"embedding", count_pinned_servers_in_pool(ModelType::EMBEDDING, ResidencyClass::Standard)},
        {"reranking", count_pinned_servers_in_pool(ModelType::RERANKING, ResidencyClass::Standard)},
        {"transcription", count_pinned_servers_in_pool(ModelType::TRANSCRIPTION, ResidencyClass::Standard)},
        {"image", count_pinned_servers_in_pool(ModelType::IMAGE, ResidencyClass::Standard)},
        {"tts", count_pinned_servers_in_pool(ModelType::TTS, ResidencyClass::Standard)},
        {"classification", count_pinned_servers_in_pool(ModelType::CLASSIFICATION, ResidencyClass::Standard)}
    };
}

json Router::get_pinned_helper_counts() const {
    std::lock_guard<std::mutex> lock(load_mutex_);
    return {
        {"llm", count_pinned_servers_in_pool(ModelType::LLM, ResidencyClass::RoutingHelper)},
        {"embedding", count_pinned_servers_in_pool(ModelType::EMBEDDING, ResidencyClass::RoutingHelper)},
        {"reranking", count_pinned_servers_in_pool(ModelType::RERANKING, ResidencyClass::RoutingHelper)},
        {"transcription", count_pinned_servers_in_pool(ModelType::TRANSCRIPTION, ResidencyClass::RoutingHelper)},
        {"image", count_pinned_servers_in_pool(ModelType::IMAGE, ResidencyClass::RoutingHelper)},
        {"tts", count_pinned_servers_in_pool(ModelType::TTS, ResidencyClass::RoutingHelper)},
        {"classification", count_pinned_servers_in_pool(ModelType::CLASSIFICATION, ResidencyClass::RoutingHelper)}
    };
}

void Router::set_model_pinned(const std::string& model_name, bool pinned) {
    std::unique_lock<std::mutex> lock(load_mutex_);
    wait_for_slot_clearance(lock);
    WrappedServer* server = find_server_by_model_name(model_name);
    if (!server) {
        throw std::runtime_error("Model not loaded: " + model_name);
    }
    server->set_pinned(pinned);
}

} // namespace lemon
