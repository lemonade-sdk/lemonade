#include "video_shared.h"
#include "lemon/server/api_route.h"

namespace lemon {
namespace {

using ordered_json = nlohmann::ordered_json;

class VideosGetRoute : public ApiRoute {
public:
    using ApiRoute::ApiRoute;

    RouteSpec spec() const override {
        RouteSpec s;
        s.id = "lemonade.videos_get";
        s.methods = {"GET"};
        s.paths = {"videos/{id}"};
        s.summary = "Read a video's status";
        s.experimental = true;
        s.description =
            "Returns a video's status, and once it completes, the clip's format and length. The clip "
            "itself is served by [`GET /v1/videos/{id}/content`](#get-v1videosidcontent).";
        s.args = {video_routes::kId};

        RouteResponse response;
        response.format = ResponseFormat::Json;
        response.schema = video_schema();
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
        const auto job = find_video(ctx_, req.value(video_routes::kId, std::string()));
        if (!job) {
            write_unknown_video(res);
            return;
        }
        res.set_content(video_json(*job).dump(), "application/json");
    }
};

} // namespace

std::unique_ptr<ApiRoute> make_videos_get_route(ServerContext& ctx) {
    return std::make_unique<VideosGetRoute>(ctx);
}

} // namespace lemon
