#include "lemon_tray/tray_ui.h"
#include <lemon/nexus_user_key.h>
#include <lemon/utils/path_utils.h>
#include <lemon/version.h>

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <iostream>
#include <sstream>
#include <thread>
#ifdef LEMONADE_TRAY_NEXUS_CARRIER
#include <LemonadeNexusSDK/lemonade_nexus.h>
#endif

#ifdef _WIN32
#include "lemon_tray/platform/windows_tray.h"
#include <shellapi.h>
#include <winsock2.h>
#include <windows.h>
#else
#include <cstdlib>
#include <fcntl.h>
#include <signal.h>
#include <sys/select.h>
#include <sys/wait.h>
#include <unistd.h>
#endif


namespace fs = std::filesystem;

namespace lemon_tray {

namespace {
constexpr const char* kLoopbackAddress = "127.0.0.1";
constexpr const char* kEnvAdminApiKey = "LEMONADE_ADMIN_API_KEY";
constexpr const char* kEnvApiKey = "LEMONADE_API_KEY";
constexpr const char* kAuthorizationHeader = "Authorization";
constexpr const char* kBearerPrefix = "Bearer ";
constexpr const char* kJsonContentType = "application/json";
#ifdef LEMONADE_TRAY_NEXUS_CARRIER
namespace access = lemon::nexus_access;
constexpr int kControllerConnectTimeoutSeconds = 2;
constexpr int kControllerReadTimeoutSeconds = 30;
// A store that refuses or a controller that is not ready is asked again later, not
// on every tick: a locked keystore may prompt the user each time.
constexpr std::chrono::seconds kKeyRetryAfterDelivery{5};
constexpr std::chrono::seconds kKeyRetryAfterFailure{30};
constexpr const char* kNexusTitle = "Nexus";
constexpr const char* kMenuUnlockNexus = "Unlock Nexus with my device key";
constexpr const char* kMsgKeyBusy = "The device key is being delivered. Please wait.";
constexpr const char* kMsgServerUnreachable = "Lemonade Server is not reachable or has no Nexus support.";
constexpr const char* kMsgMeshOff = "Turn on the mesh in the Lemonade app first.";
constexpr const char* kStatusNoController = "Nexus: no local controller reported by Lemonade Server";
constexpr const char* kStatusKeyUnavailable = "Nexus: device key unavailable: ";
constexpr const char* kStatusHandoffRefused = "Nexus: Lemonade Server refused the key hand-off (HTTP ";
constexpr const char* kStatusSealFailed = "Nexus: the key hand-off request was invalid";
constexpr const char* kStatusUnlocked = "Nexus: unlocked with your device key";
constexpr const char* kStatusWaitingForNetwork = "Nexus: device key delivered; waiting for the network";
constexpr const char* kStatusUnlockRefused = "Nexus: unlock refused";
constexpr const char* kLogKeyPrefix = "Nexus device key: ";
constexpr const char* kLogHandoffRefused = "hand-off request refused (HTTP ";
constexpr const char* kLogSealFailed = "the hand-off request could not be sealed";
constexpr const char* kLogHandoffAnswered = " from the user store, hand-off answered HTTP ";
// How the device key reached the hand-off: loaded from the user store, created there,
// or created after the revoked key was removed.
enum class KeyOrigin { Loaded, Replaced, Created };
const char* name(KeyOrigin origin) {
    switch (origin) {
    case KeyOrigin::Loaded: return "loaded";
    case KeyOrigin::Replaced: return "replaced";
    case KeyOrigin::Created: return "created";
    }
    return "";
}
#endif
}

volatile std::sig_atomic_t TrayUI::g_quit_requested = 0;

// ---------------------------------------------------------------------------
// Helpers
// ---------------------------------------------------------------------------

std::string TrayUI::get_connect_host() const {
    if (is_ssl_) {
        if (host_.empty() || host_ == "0.0.0.0") {
            return kLoopbackAddress;
        }
        return host_;
    }
    if (host_.empty() || host_ == "0.0.0.0" || host_ == "localhost") {
        return kLoopbackAddress;
    }
    return host_;
}

// ---------------------------------------------------------------------------
// Construction / destruction
// ---------------------------------------------------------------------------

TrayUI::TrayUI(const TrayUIOptions& options)
    : port_(options.port)
    , host_(options.host)
    , is_ssl_(options.is_ssl)
    , silent_(options.silent)
    , launch_app_(options.launch_app)
    , server_initially_connected_(options.server_initially_connected)
    , recipe_options_(nlohmann::json::object())
{
    std::string clean_host;
    int clean_port = port_;
    bool clean_is_ssl = is_ssl_;
    lemon::utils::parse_target_url(host_, clean_host, clean_port, clean_is_ssl, false);
    host_ = clean_host;
    port_ = clean_port;
    is_ssl_ = clean_is_ssl;


}

TrayUI::~TrayUI() {
}

// ---------------------------------------------------------------------------
// Lifecycle
// ---------------------------------------------------------------------------

bool TrayUI::initialize() {
    tray_ = create_tray();
    if (!tray_) {
        std::cerr << "Error: Failed to create tray for this platform" << std::endl;
        return false;
    }

    tray_->set_ready_callback([this]() {
        // Only announce the server if it was reachable at startup; when the tray
        // starts in disconnected mode the periodic refresher notifies on reconnect.
        if (server_initially_connected_) {
            if (!silent_) {
                show_notification("Woohoo!", "Lemonade Server is running! Right-click the tray icon to access options.");
            }
            if (launch_app_) {
                open_desktop_app();
            }
        }
    });

#ifdef _WIN32
    if (auto* windows_tray = dynamic_cast<WindowsTray*>(tray_.get())) {
        windows_tray->set_menu_update_callback([this]() {
            refresh_menu();
        });
    }
#endif

    std::string icon_path = find_icon_path();

    if (!tray_->initialize("Lemonade Server", icon_path)) {
        std::cerr << "Error: Failed to initialize tray" << std::endl;
        return false;
    }

#ifdef LEMONADE_TRAY_NEXUS_CARRIER
    offer_device_key_if_needed();
#endif
    build_menu();
    return true;
}

void TrayUI::run() {
    if (!tray_) return;

    // On POSIX, a background thread refreshes the menu so the tray reflects
    // server state and recovers if it goes offline and later comes back
    // (disconnected mode), and polls g_quit_requested to quit cleanly on
    // SIGINT/SIGTERM. This thread is non-Windows only: Windows already refreshes
    // on its UI thread via set_menu_update_callback, and WindowsTray::set_menu
    // mutates Win32 menu handles without synchronization, so it must only be
    // called from the UI thread. On Linux/macOS set_menu marshals to the UI
    // thread (g_idle_add / dispatch_async), so cross-thread calls are safe.
#ifndef _WIN32
    std::thread refresher([this]() {
        auto last_tick = std::chrono::steady_clock::now();
        bool notified_reconnect = server_initially_connected_;
        while (!stop_refresh_) {
            if (g_quit_requested) {
                stop();
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
            auto now = std::chrono::steady_clock::now();
            if (std::chrono::duration_cast<std::chrono::seconds>(now - last_tick).count() >= 5) {
#ifdef LEMONADE_TRAY_NEXUS_CARRIER
                offer_device_key_if_needed();
#endif
                refresh_menu();
                if (!notified_reconnect) {
                    if (fetch_server_state().has_value()) {
                        notified_reconnect = true;
                        if (!silent_) {
                            show_notification("Lemonade Server", "Lemonade Server is now available.");
                        }
                        if (launch_app_) {
                            open_desktop_app();
                        }
                    }
                }
                last_tick = now;
            }
        }
    });
#endif

    tray_->run();  // Blocks in platform event loop

#ifndef _WIN32
    stop_refresh_ = true;
    if (refresher.joinable()) refresher.join();
#endif
}

void TrayUI::stop() {
    if (tray_) {
        tray_->stop();
    }
}

// ---------------------------------------------------------------------------
// HTTP helpers
// ---------------------------------------------------------------------------

httplib::Client TrayUI::make_client(const std::string& host, int port, bool is_ssl) const {
#ifndef LEMONADE_HTTPLIB_HAS_TLS
    if (is_ssl) {
        throw std::runtime_error("HTTPS support is not compiled in this client.");
    }
#endif
    std::string format_host = lemon::utils::bracket_host_if_ipv6(host);
    std::string scheme = is_ssl ? "https" : "http";
    std::string url = scheme + "://" + format_host + ":" + std::to_string(port);
    auto client = httplib::Client(url);
#ifdef LEMONADE_HTTPLIB_HAS_TLS
    const char* skip_verify = std::getenv("LEMONADE_SKIP_VERIFY");
    if (skip_verify && std::string(skip_verify) == "1") {
        client.enable_server_certificate_verification(false);
    }
#endif
    return client;
}

httplib::Client TrayUI::make_client() const {
    return make_client(get_connect_host(), port_, is_ssl_);
}

httplib::Headers TrayUI::api_key_headers() const {
    const char* admin_api_key = std::getenv(kEnvAdminApiKey);
    const char* api_key = admin_api_key ? admin_api_key : std::getenv(kEnvApiKey);
    httplib::Headers headers;
    if (api_key && api_key[0]) headers.emplace(kAuthorizationHeader, std::string(kBearerPrefix) + api_key);
    return headers;
}

std::string TrayUI::http_get(const std::string& endpoint) {
    try {
        auto cli = make_client();
        cli.set_connection_timeout(2);
        cli.set_read_timeout(5);

        auto res = cli.Get(endpoint, api_key_headers());
        if (res && res->status == 200) {
            return res->body;
        }
    } catch (...) {}
    return "";
}

std::string TrayUI::http_post(const std::string& endpoint, const std::string& body) {
    try {
        auto cli = make_client();
        cli.set_connection_timeout(2);
        cli.set_read_timeout(30);

        auto res = cli.Post(endpoint, api_key_headers(), body, kJsonContentType);
        if (res && (res->status == 200 || res->status == 204)) {
            return res->body;
        }
    } catch (...) {}
    return "";
}

// ---------------------------------------------------------------------------
// Data fetchers
// ---------------------------------------------------------------------------

std::optional<std::vector<LoadedModelInfo>> TrayUI::fetch_server_state() {
    try {
        std::string body = http_get("/v1/health");
        if (body.empty()) return std::nullopt;

        auto health = nlohmann::json::parse(body);
        std::vector<LoadedModelInfo> loaded_models;
        if (health.contains("all_models_loaded") && health["all_models_loaded"].is_array()) {
            for (const auto& model : health["all_models_loaded"]) {
                LoadedModelInfo info;
                info.model_name = model.value("model_name", "");
                info.checkpoint = model.value("checkpoint", "");
                info.last_use = model.value("last_use", 0.0);
                info.type = model.value("type", "llm");
                info.device = model.value("device", "");
                info.backend_url = model.value("backend_url", "");
                if (!info.model_name.empty()) {
                    loaded_models.push_back(info);
                }
            }
        }
        return loaded_models;
    } catch (...) {
        return std::nullopt;
    }
}

std::vector<LoadedModelInfo> TrayUI::get_all_loaded_models() {
    return fetch_server_state().value_or(std::vector<LoadedModelInfo>{});
}

void TrayUI::fetch_runtime_config() {
    try {
        std::string body = http_get("/internal/config");
        if (body.empty()) return;
        auto config = nlohmann::json::parse(body);
        if (config.contains("max_loaded_models") && config["max_loaded_models"].is_number_integer()) {
            max_loaded_models_ = config["max_loaded_models"].get<int>();
        }
        if (config.contains("ctx_size") && config["ctx_size"].is_number_integer()) {
            recipe_options_["ctx_size"] = config["ctx_size"].get<int>();
        }
    } catch (...) {
        // Leave defaults in place if parsing fails
    }
}

std::vector<ModelInfo> TrayUI::get_downloaded_models() {
    try {
        std::string body = http_get("/v1/models");
        if (body.empty()) return {};

        auto models_json = nlohmann::json::parse(body);
        std::vector<ModelInfo> models;

        if (models_json.contains("data") && models_json["data"].is_array()) {
            for (const auto& model : models_json["data"]) {
                const auto labels = model.value("labels", nlohmann::json::array());
                if (labels.is_array() && std::any_of(labels.begin(), labels.end(), [](const auto& label) {
                    return label == "on-demand";
                })) continue;
                ModelInfo info;
                info.id = model.value("id", "");
                info.checkpoint = model.value("checkpoint", "");
                info.recipe = model.value("recipe", "");
                if (!info.id.empty()) {
                    models.push_back(info);
                }
            }
        }
        return models;
    } catch (...) {
        return {};
    }
}

// ---------------------------------------------------------------------------
// Menu building
// ---------------------------------------------------------------------------

void TrayUI::build_menu() {
    if (!tray_) return;

    // Fetch once, use for both the menu and the cache
    auto server_state = fetch_server_state();
    bool reachable = server_state.has_value();
    auto loaded_models = server_state.value_or(std::vector<LoadedModelInfo>{});
    auto available_models = get_downloaded_models();
    if (reachable) fetch_runtime_config();

    Menu menu = create_menu(loaded_models, available_models);
    tray_->set_menu(menu);

    std::lock_guard<std::mutex> lock(state_mutex_);
    last_menu_server_reachable_ = reachable;
    last_menu_loaded_models_ = std::move(loaded_models);
    last_menu_available_models_ = std::move(available_models);
#ifdef LEMONADE_TRAY_NEXUS_CARRIER
    last_menu_nexus_key_status_ = nexus_key_status_;
#endif
}

void TrayUI::refresh_menu() {
    if (!tray_) return;
    if (menu_needs_refresh()) {
        build_menu();
    }
}

bool TrayUI::menu_needs_refresh() {
    // Fetch outside the lock to avoid blocking other threads during HTTP calls
    auto server_state = fetch_server_state();
    bool reachable = server_state.has_value();
    auto loaded = server_state.value_or(std::vector<LoadedModelInfo>{});
    auto current_available = get_downloaded_models();

    std::lock_guard<std::mutex> lock(state_mutex_);
    if (reachable != last_menu_server_reachable_) return true;
    if (loaded != last_menu_loaded_models_) return true;
    if (current_available != last_menu_available_models_) return true;
#ifdef LEMONADE_TRAY_NEXUS_CARRIER
    if (nexus_key_status_ != last_menu_nexus_key_status_) return true;
#endif
    return false;
}

Menu TrayUI::create_menu(const std::vector<LoadedModelInfo>& loaded_models,
                         const std::vector<ModelInfo>& available_models) {
    Menu menu;

    // Open app — uses lemonade:// protocol, falls back to web app
    menu.add_item(MenuItem::Action("Open Lemonade App", [this]() { open_desktop_app(); }));
    menu.add_separator();

    // Use pre-fetched data (passed from build_menu to avoid redundant HTTP calls)
    std::set<std::string> loaded_model_names;
    for (const auto& m : loaded_models) {
        loaded_model_names.insert(m.model_name);
    }

    if (is_loading_model_) {
        std::lock_guard<std::mutex> lock(loading_mutex_);
        menu.add_item(MenuItem::Action("Loading: " + loading_model_name_ + "...", nullptr, false));
    } else if (!loaded_models.empty()) {
        for (const auto& model : loaded_models) {
            std::string text = "Loaded: " + model.model_name;
            if (!model.type.empty() && model.type != "llm") {
                text += " (" + model.type + ")";
            }
            menu.add_item(MenuItem::Action(text, nullptr, false));
        }
    } else {
        menu.add_item(MenuItem::Action("No models loaded", nullptr, false));
    }

    // Unload submenu
    auto unload_submenu = std::make_shared<Menu>();
    if (loaded_models.empty()) {
        unload_submenu->add_item(MenuItem::Action("No models loaded", nullptr, false));
    } else {
        for (const auto& model : loaded_models) {
            std::string text = model.model_name;
            if (!model.type.empty() && model.type != "llm") {
                text += " (" + model.type + ")";
            }
            unload_submenu->add_item(MenuItem::Action(
                text,
                [this, name = model.model_name]() { on_unload_specific_model(name); }
            ));
        }
        if (loaded_models.size() > 1) {
            unload_submenu->add_separator();
            unload_submenu->add_item(MenuItem::Action("Unload all", [this]() { on_unload_model(); }));
        }
    }
    menu.add_item(MenuItem::Submenu("Unload Model", unload_submenu));

    // Load submenu
    auto load_submenu = std::make_shared<Menu>();
    if (available_models.empty()) {
        load_submenu->add_item(MenuItem::Action("No models available: Use the Model Manager", nullptr, false));
    } else {
        for (const auto& model : available_models) {
            bool is_loaded = loaded_model_names.count(model.id) > 0;
            load_submenu->add_item(MenuItem::Checkable(
                model.id,
                [this, id = model.id]() { on_load_model(id); },
                is_loaded
            ));
        }
    }
    menu.add_item(MenuItem::Submenu("Load Model", load_submenu));

    // Port submenu
    auto port_submenu = std::make_shared<Menu>();
    std::vector<std::pair<int, std::string>> ports = {
        {13305, "Port 13305"}, {8000, "Port 8000"}, {8020, "Port 8020"}, {8040, "Port 8040"},
        {8060, "Port 8060"}, {8080, "Port 8080"}, {9000, "Port 9000"},
        {11434, "Port 11434 (Ollama)"},
    };
    for (const auto& [port, label] : ports) {
        port_submenu->add_item(MenuItem::Checkable(
            label,
            [this, p = port]() { on_change_port(p); },
            port == port_
        ));
    }
    menu.add_item(MenuItem::Submenu("Port", port_submenu));

    // Context Size submenu
    auto ctx_submenu = std::make_shared<Menu>();
    std::vector<std::pair<std::string, int>> ctx_sizes = {
        {"4K", 4096}, {"8K", 8192}, {"16K", 16384},
        {"32K", 32768}, {"64K", 65536}, {"128K", 131072},
        {"256K", 262144}
    };
    for (const auto& [label, size] : ctx_sizes) {
        bool is_current = recipe_options_.contains("ctx_size") &&
                          (size == recipe_options_["ctx_size"]);
        ctx_submenu->add_item(MenuItem::Checkable(
            "Context size " + label,
            [this, s = size]() { on_change_context_size(s); },
            is_current
        ));
    }
    menu.add_item(MenuItem::Submenu("Context Size", ctx_submenu));

    // Max Loaded Models submenu
    auto max_models_submenu = std::make_shared<Menu>();
    std::vector<std::pair<std::string, int>> max_models_options = {
        {"1 (default)", 1}, {"2", 2}, {"3", 3}, {"5", 5}, {"7", 7}, {"Unlimited", -1},
    };
    for (const auto& [label, value] : max_models_options) {
        max_models_submenu->add_item(MenuItem::Checkable(
            label,
            [this, v = value]() { on_change_max_loaded_models(v); },
            value == max_loaded_models_
        ));
    }
    menu.add_item(MenuItem::Submenu("Max Loaded Models", max_models_submenu));

    menu.add_separator();
#ifdef LEMONADE_TRAY_NEXUS_CARRIER
    if (const auto key_status = nexus_key_status(); !key_status.empty()) {
        menu.add_item(MenuItem::Action(key_status, nullptr, false));
    }
    menu.add_item(MenuItem::Action(kMenuUnlockNexus, [this]() { on_unlock_nexus(); }));
    menu.add_separator();
#endif
    menu.add_item(MenuItem::Action("Documentation", [this]() { on_open_documentation(); }));
    menu.add_item(MenuItem::Action("Show Logs", [this]() { on_show_logs(); }));

    menu.add_separator();
    menu.add_item(MenuItem::Action("Quit Lemonade", [this]() { on_quit(); }));

    return menu;
}

// ---------------------------------------------------------------------------
// Menu actions
// ---------------------------------------------------------------------------

void TrayUI::on_load_model(const std::string& model_name) {
    std::string name_copy = model_name;

    if (is_loading_model_) {
        show_notification("Model Loading", "A model is already being loaded. Please wait.");
        return;
    }

    {
        std::lock_guard<std::mutex> lock(loading_mutex_);
        is_loading_model_ = true;
        loading_model_name_ = name_copy;
    }
    build_menu();

    std::thread([this, name_copy]() {
        nlohmann::json body;
        body["model_name"] = name_copy;
        std::string result = http_post("/v1/load", body.dump());

        {
            std::lock_guard<std::mutex> lock(loading_mutex_);
            is_loading_model_ = false;
        }
        build_menu();

        if (!result.empty()) {
            show_notification("Model Loaded", "Successfully loaded " + name_copy);
        } else {
            show_notification("Load Failed", "Failed to load " + name_copy);
        }
    }).detach();
}

void TrayUI::on_unload_model() {
    if (is_loading_model_) {
        show_notification("Model Loading", "Please wait for the current model to finish loading.");
        return;
    }
    http_post("/v1/unload");
    build_menu();
}

void TrayUI::on_unload_specific_model(const std::string& model_name) {
    std::string name_copy = model_name;

    if (is_loading_model_) {
        show_notification("Model Loading", "Please wait for the current model to finish loading.");
        return;
    }

    std::thread([this, name_copy]() {
        nlohmann::json body;
        body["model_name"] = name_copy;
        http_post("/v1/unload", body.dump());
        build_menu();
    }).detach();
}

void TrayUI::on_change_port(int new_port) {
    nlohmann::json body;
    body["port"] = new_port;
    std::string result = http_post("/internal/set", body.dump());
    if (!result.empty()) {
        port_ = new_port;
        build_menu();
        show_notification("Port Changed", "Lemonade Server is now running on port " + std::to_string(new_port));
    }
}

void TrayUI::on_change_context_size(int new_ctx_size) {
    recipe_options_["ctx_size"] = new_ctx_size;
    nlohmann::json body;
    body["ctx_size"] = new_ctx_size;
    http_post("/internal/set", body.dump());
    build_menu();

    std::string label = (new_ctx_size >= 1024)
        ? std::to_string(new_ctx_size / 1024) + "K"
        : std::to_string(new_ctx_size);
    show_notification("Context Size Changed", "Lemonade Server context size is now " + label);
}

void TrayUI::on_change_max_loaded_models(int new_max) {
    nlohmann::json body;
    body["max_loaded_models"] = new_max;
    std::string result = http_post("/internal/set", body.dump());
    if (!result.empty()) {
        max_loaded_models_ = new_max;
        build_menu();
        std::string label = (new_max == -1) ? "Unlimited" : std::to_string(new_max);
        show_notification("Max Loaded Models Changed",
                          "Lemonade Server max loaded models is now " + label);
    }
}

void TrayUI::on_show_logs() {
    open_desktop_app("view=logs");
}

void TrayUI::on_open_documentation() {
    open_url("https://lemonade-server.ai/docs/");
}

void TrayUI::on_quit() {
    std::cout << "Quitting application..." << std::endl;
    stop();
}

#ifdef LEMONADE_TRAY_NEXUS_CARRIER
void TrayUI::set_nexus_key_status(const std::string& text) {
    std::lock_guard<std::mutex> lock(state_mutex_);
    nexus_key_status_ = text;
}

std::string TrayUI::nexus_key_status() {
    std::lock_guard<std::mutex> lock(state_mutex_);
    return nexus_key_status_;
}

std::pair<int, std::string> TrayUI::controller_request(int port, bool post, const std::string& path, const std::string& body) {
    try {
        auto cli = make_client(kLoopbackAddress, port, false);
        cli.set_connection_timeout(kControllerConnectTimeoutSeconds);
        cli.set_read_timeout(kControllerReadTimeoutSeconds);
        const auto headers = api_key_headers();
        auto res = post ? cli.Post(path, headers, body, kJsonContentType) : cli.Get(path, headers);
        if (res) return {res->status, res->body};
    } catch (...) {}
    return {0, ""};
}

void TrayUI::offer_device_key_if_needed() {
    if (nexus_key_busy_ || std::chrono::steady_clock::now() < nexus_key_retry_at_) return;
    const std::string body = http_get(access::nexus_route(access::Operation::Status));
    if (body.empty()) return;
    const auto status = nlohmann::json::parse(body, nullptr, false);
    if (!lemon::nexus_user_key::wants_device_key(status)) {
        set_nexus_key_status("");
        return;
    }
    nexus_key_busy_ = true;
    const bool delivered = offer_device_key(status);
    nexus_key_busy_ = false;
    nexus_key_retry_at_ = std::chrono::steady_clock::now() + (delivered ? kKeyRetryAfterDelivery : kKeyRetryAfterFailure);
}

void TrayUI::on_unlock_nexus() {
    if (nexus_key_busy_) {
        show_notification(kNexusTitle, kMsgKeyBusy);
        return;
    }
    std::thread([this]() {
        const std::string body = http_get(access::nexus_route(access::Operation::Status));
        const auto status = body.empty() ? nlohmann::json() : nlohmann::json::parse(body, nullptr, false);
        if (!status.is_object() || !status.value(access::field::available, false)) {
            show_notification(kNexusTitle, kMsgServerUnreachable);
            return;
        }
        if (!status.value(access::field::enabled, false)) {
            show_notification(kNexusTitle, kMsgMeshOff);
            return;
        }
        nexus_key_busy_ = true;
        offer_device_key(status);
        nexus_key_busy_ = false;
        nexus_key_retry_at_ = std::chrono::steady_clock::now() + kKeyRetryAfterDelivery;
        show_notification(kNexusTitle, nexus_key_status());
        build_menu();
    }).detach();
}

bool TrayUI::offer_device_key(const nlohmann::json& status) {
    namespace user_key = lemon::nexus_user_key;
    const int port = user_key::controller_port(status);
    if (port == 0) {
        set_nexus_key_status(kStatusNoController);
        return false;
    }
    ln_error_t code = LN_OK;
    std::unique_ptr<ln_identity_t, decltype(&ln_identity_destroy)> identity(ln_identity_user_load(&code), ln_identity_destroy);
    auto origin = KeyOrigin::Loaded;
    if (identity) {
        // lemond names the key the network revoked: it never authenticates again, so
        // the store makes a new one instead of handing the same key back.
        char* loaded_key = ln_identity_pubkey(identity.get());
        const bool revoked = user_key::key_revoked(status, loaded_key ? loaded_key : "");
        ln_free(loaded_key);
        if (revoked) {
            identity.reset();
            code = ln_identity_user_remove() == LN_OK ? LN_ERR_NOT_FOUND : LN_ERR_REJECTED;
            origin = KeyOrigin::Replaced;
        }
    }
    if (!identity && code == LN_ERR_NOT_FOUND) {
        identity.reset(ln_identity_user_create(&code));
        origin = KeyOrigin::Created;
    }
    if (!identity) {
        const auto reason = user_key::store_failure_text(code);
        std::cerr << kLogKeyPrefix << reason << std::endl;
        set_nexus_key_status(kStatusKeyUnavailable + reason);
        return false;
    }
    const auto request = controller_request(port, false, access::nexus_route(access::Operation::KeyHandoff), "");
    if (request.first != 200) {
        identity.reset();
        std::cerr << kLogKeyPrefix << kLogHandoffRefused << request.first << ")" << std::endl;
        set_nexus_key_status(kStatusHandoffRefused + std::to_string(request.first) + ")");
        return false;
    }
    char* sealed = ln_identity_handoff_seal(identity.get(), request.second.c_str());
    identity.reset();
    if (!sealed) {
        std::cerr << kLogKeyPrefix << kLogSealFailed << std::endl;
        set_nexus_key_status(kStatusSealFailed);
        return false;
    }
    // No defer_join: lemond joins the identity's network when it has one and otherwise
    // waits for the user to create a network or join one with an invite.
    const nlohmann::json unlock = {{access::field::identity_envelope, std::string(sealed)}};
    ln_free(sealed);
    const auto delivered = controller_request(port, true, access::nexus_route(access::Operation::KeyUnlock), unlock.dump());
    const auto reply = nlohmann::json::parse(delivered.second, nullptr, false);
    const auto error = reply.is_object() ? reply.value(access::field::error, std::string()) : std::string();
    std::cerr << kLogKeyPrefix << name(origin) << kLogHandoffAnswered << delivered.first << std::endl;
    if (delivered.first == 200) {
        set_nexus_key_status(kStatusUnlocked);
        return true;
    }
    if (delivered.first == 503 && reply.is_object() && reply.value(access::field::retryable, false)) {
        set_nexus_key_status(kStatusWaitingForNetwork);
        return true;
    }
    set_nexus_key_status(kStatusUnlockRefused + (error.empty() ? std::string() : ": " + error));
    return false;
}
#endif

// ---------------------------------------------------------------------------
// App launch helpers
// ---------------------------------------------------------------------------

// Open a URL via the OS without invoking a shell (avoids shell injection).
// On macOS/Linux, we fork+execlp the opener directly.
#ifndef _WIN32
static int exec_open_url_tray(const char* opener, const std::string& url, bool wait) {
    pid_t pid = fork();
    if (pid < 0) return -1;
    if (pid == 0) {
        // Child: redirect stdout/stderr to /dev/null
        int devnull = open("/dev/null", O_WRONLY);
        if (devnull >= 0) { dup2(devnull, STDOUT_FILENO); dup2(devnull, STDERR_FILENO); close(devnull); }
        execlp(opener, opener, url.c_str(), nullptr);
        _exit(127);  // execlp failed
    }
    if (wait) {
        int status = 0;
        waitpid(pid, &status, 0);
        return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
    }
    return 0;  // fire-and-forget
}
#endif

void TrayUI::open_url(const std::string& url) {
#ifdef _WIN32
    ShellExecuteA(nullptr, "open", url.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
#elif defined(__APPLE__)
    exec_open_url_tray("open", url, false);
#else
    exec_open_url_tray("xdg-open", url, false);
#endif
}

bool TrayUI::try_open_lemonade_url(const std::string& lemonade_url) {
    // Ask the OS to open the lemonade:// URL.
    // Returns true if the OS reports success (handler registered).
#ifdef _WIN32
    // Check registry before calling ShellExecuteA — Windows shows a "Get an app"
    // dialog for unregistered URI schemes and still returns > 32 (success).
    HKEY hKey = nullptr;
    if (RegOpenKeyExA(HKEY_CLASSES_ROOT, "lemonade", 0, KEY_READ, &hKey) != ERROR_SUCCESS) {
        return false;
    }
    RegCloseKey(hKey);
    HINSTANCE result = ShellExecuteA(nullptr, "open", lemonade_url.c_str(),
                                     nullptr, nullptr, SW_SHOWNORMAL);
    return reinterpret_cast<intptr_t>(result) > 32;
#elif defined(__APPLE__)
    return exec_open_url_tray("open", lemonade_url, true) == 0;
#else
    return exec_open_url_tray("xdg-open", lemonade_url, true) == 0;
#endif
}

void TrayUI::open_desktop_app(const std::string& route) {
    // Construct lemonade:// URL
    std::string url = "lemonade://open";
    if (!route.empty()) {
        url += "?" + route;
    }

    // Try lemonade:// protocol first; fall back to web app
    if (!try_open_lemonade_url(url)) {
        open_web_app(route);
    }
}

void TrayUI::open_web_app(const std::string& route) {
    std::string scheme = is_ssl_ ? "https" : "http";
    std::string formatted_host = lemon::utils::bracket_host_if_ipv6(get_connect_host());
    std::string url = scheme + "://" + formatted_host + ":" + std::to_string(port_) + "/";
    if (!route.empty()) {
        url += "?" + route;
    }
    open_url(url);
}

// ---------------------------------------------------------------------------
// Icon discovery
// ---------------------------------------------------------------------------

std::string TrayUI::find_icon_path() {
    fs::path exe_dir = lemon::utils::get_executable_dir();

#ifdef __APPLE__
    std::string path = "/Library/Application Support/lemonade/resources/static/favicon.ico";
    if (fs::exists(path)) return path;
#elif defined(__linux__)
    // Search XDG data directories
    std::vector<std::string> data_dirs;
    const char* xdg_data_home = getenv("XDG_DATA_HOME");
    if (xdg_data_home && xdg_data_home[0]) {
        data_dirs.push_back(xdg_data_home);
    } else {
        const char* home = getenv("HOME");
        if (home && home[0]) data_dirs.push_back(std::string(home) + "/.local/share");
    }
    const char* xdg_data_dirs = getenv("XDG_DATA_DIRS");
    if (xdg_data_dirs && xdg_data_dirs[0]) {
        std::istringstream ss(xdg_data_dirs);
        std::string d;
        while (std::getline(ss, d, ':')) {
            if (!d.empty()) data_dirs.push_back(d);
        }
    } else {
        data_dirs.push_back("/usr/local/share");
        data_dirs.push_back("/usr/share");
        data_dirs.push_back("/opt/lemonade/share");
    }
    for (const auto& d : data_dirs) {
        auto svg_clean = fs::path(d) / "icons/hicolor/scalable/apps/ai.lemonadeserver.Lemonade.svg";
        if (fs::exists(svg_clean)) return svg_clean.string();
        auto svg = fs::path(d) / "icons/hicolor/scalable/apps/ai.lemonade_server.Lemonade.svg";
        if (fs::exists(svg)) return svg.string();
        auto ico = fs::path(d) / "lemonade-server/resources/static/favicon.ico";
        if (fs::exists(ico)) return ico.string();
    }
#endif

    // Common fallbacks: relative to exe directory
    if (!exe_dir.empty()) {
        std::vector<fs::path> paths = {
            exe_dir / "resources" / "static" / "favicon.ico",
            exe_dir / "resources" / "favicon.ico",
        };
        for (const auto& p : paths) {
            if (fs::exists(p)) return p.string();
        }
    }

    // CWD fallback
    if (fs::exists("resources/static/favicon.ico")) {
        return "resources/static/favicon.ico";
    }

    return "";
}

// ---------------------------------------------------------------------------
// Notifications
// ---------------------------------------------------------------------------

void TrayUI::show_notification(const std::string& title, const std::string& message) {
    if (tray_) {
        tray_->show_notification(title, message);
    }
}

} // namespace lemon_tray
