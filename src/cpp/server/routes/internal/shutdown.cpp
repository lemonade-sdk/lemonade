#include <chrono>
#include <cstdlib>
#include <thread>

#include <lemon/utils/aixlog.hpp>

#include "lemon/jobs/job_manager.h"
#include "lemon/router.h"
#include "lemon/server.h"
#include "lemon/server/api_route.h"
#include "lemon/server/download_manager.h"
#include "lemon/server/http_listener.h"

namespace lemon {
namespace {

using json = nlohmann::json;
using ordered_json = nlohmann::ordered_json;

class ShutdownRoute : public ApiRoute {
public:
    using ApiRoute::ApiRoute;

    RouteSpec spec() const override {
        RouteSpec s;
        s.id = "internal.shutdown";
        s.methods = {"POST"};
        s.paths = {"shutdown"};
        s.prefixes = Prefixes::Internal;
        s.summary = "Unload every model and stop `lemond`";
        s.description = "Unloads every model, answers, and then stops `lemond`.";
        s.notes = {
            "Backend processes such as `llama-server` have exited by the time the caller reads "
            "the answer. `lemond` then cancels its downloads and exits about 100 ms later.",
        };

        RouteResponse response;
        response.format = ResponseFormat::Json;
        response.schema = ordered_json::parse(R"({
            "type": "object",
            "required": ["status"],
            "properties": {
                "status": {"const": "shutting down", "description": "Always `shutting down`."}
            }
        })");
        s.responses = {response};

        RouteExample example;
        example.format = ResponseFormat::Json;
        example.args = json::object();
        s.examples = {example};
        return s;
    }

    void handle(RouteRequest&, httplib::Response& res) override {
        LOG(INFO, "Server") << "Shutdown request received" << std::endl;

        // Child processes (llama-server, etc.) must be gone before the caller proceeds,
        // or they outlive lemond as zombies.
        ctx_.job_manager->shutdown();
        LOG(INFO, "Server") << "Unloading models and stopping backend servers..." << std::endl;
        try {
            ctx_.router->unload_model();
            LOG(INFO, "Server") << "All models unloaded" << std::endl;
        } catch (const std::exception& e) {
            LOG(ERROR, "Server") << "Error during unload: " << e.what() << std::endl;
        }

        res.set_content(json{{"status", "shutting down"}}.dump(), "application/json");

        // Stopping from this thread would cut off the response, so request shutdown shortly after it.
        ServerContext* ctx = &ctx_;
        std::thread([ctx]() {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
            ctx->downloads->cancel_all();
            ctx->listener->set_shutdown_requested(true);
        }).detach();
    }
};

} // namespace

std::unique_ptr<ApiRoute> make_shutdown_route(ServerContext& ctx) {
    return std::make_unique<ShutdownRoute>(ctx);
}

} // namespace lemon
