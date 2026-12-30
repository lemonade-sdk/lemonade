#include "video_shared.h"
#include "lemon/jobs/job_manager.h"
#include "lemon/server/api_route.h"
#include "lemon/server/server_context.h"

namespace lemon {
namespace {

using ordered_json = nlohmann::ordered_json;

class VideosDeleteRoute : public ApiRoute {
public:
    using ApiRoute::ApiRoute;

    RouteSpec spec() const override {
        RouteSpec s;
        s.id = "lemonade.videos_delete";
        s.methods = {"DELETE"};
        s.paths = {"videos/{id}"};
        s.summary = "Delete a video";
        s.experimental = true;
        s.description =
            "Removes a video's record, its clip and its stored inputs. A queued or running video "
            "is cancelled first, as [`POST /v1/videos/{id}/cancel`](#post-v1videosidcancel) does.";
        s.args = {video_routes::kId};

        RouteResponse response;
        response.format = ResponseFormat::Json;
        response.schema = ordered_json::parse(R"({
            "type": "object",
            "required": ["status"],
            "properties": {"status": {"const": "deleted", "description": "Always `deleted`."}}
        })");
        s.responses = {response};

        RouteExample example;
        example.format = ResponseFormat::Json;
        example.setup = {{"lemonade.videos_create", ""}};
        example.args = {{"id", "$lemonade.videos_create/id"}};
        s.examples = {example};
        s.errors = {kUnknownVideo};
        return s;
    }

    void handle(RouteRequest& req, httplib::Response& res) override {
        const std::string id = req.value(video_routes::kId, std::string());
        bool active = false;
        if (!find_video(ctx_, id) || !ctx_.job_manager->remove(id, active)) {
            write_unknown_video(res);
            return;
        }
        prune_video_files(ctx_);
        res.set_content(R"({"status":"deleted"})", "application/json");
    }
};

} // namespace

std::unique_ptr<ApiRoute> make_videos_delete_route(ServerContext& ctx) {
    return std::make_unique<VideosDeleteRoute>(ctx);
}

} // namespace lemon
