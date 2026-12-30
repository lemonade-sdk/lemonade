#include "video_shared.h"
#include "lemon/jobs/job_manager.h"
#include "lemon/server/api_route.h"
#include "lemon/server/server_context.h"
#include "lemon/server/video_store.h"

namespace lemon {
namespace {

using json = nlohmann::json;
using ordered_json = nlohmann::ordered_json;

class VideosListRoute : public ApiRoute {
public:
    using ApiRoute::ApiRoute;

    RouteSpec spec() const override {
        RouteSpec s;
        s.id = "lemonade.videos_list";
        s.methods = {"GET"};
        s.paths = {"videos"};
        s.summary = "List videos";
        s.experimental = true;
        s.description =
            "Returns every video not deleted or evicted, newest first, each as "
            "[`GET /v1/videos/{id}`](#get-v1videosid) reports it.";
        s.notes = {
            "Videos are jobs, and the job store holds 50 jobs: a new job evicts the oldest "
            "finished one, with its clip.",
        };

        RouteResponse response;
        response.format = ResponseFormat::Json;
        ordered_json schema = ordered_json::parse(R"({
            "type": "object",
            "required": ["videos"],
            "properties": {"videos": {"type": "array", "description": "The videos, newest first."}}
        })");
        schema["properties"]["videos"]["items"] = video_schema();
        response.schema = std::move(schema);
        s.responses = {response};

        RouteExample example;
        example.format = ResponseFormat::Json;
        example.setup = {{"lemonade.videos_create", ""}};
        example.args = json::object();
        s.examples = {example};
        return s;
    }

    void handle(RouteRequest&, httplib::Response& res) override {
        json videos = json::array();
        for (const auto& summary : ctx_.job_manager->list()) {
            const auto job = find_video(ctx_, summary.value("id", ""));
            if (job) videos.push_back(video_json(*job));
        }
        res.set_content(json{{"videos", std::move(videos)}}.dump(), "application/json");
    }
};

} // namespace

std::unique_ptr<ApiRoute> make_videos_list_route(ServerContext& ctx) {
    return std::make_unique<VideosListRoute>(ctx);
}

} // namespace lemon
