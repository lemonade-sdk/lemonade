#include "video_shared.h"

#include <optional>
#include <string>

#include <lemon/utils/aixlog.hpp>

#include "lemon/jobs/job_manager.h"
#include "lemon/model_manager.h"
#include "lemon/model_types.h"
#include "lemon/nexus_manager.h"
#include "lemon/server/api_route.h"
#include "lemon/server/shared_args.h"
#include "lemon/server/video_store.h"

namespace lemon {
namespace {

using json = nlohmann::json;
using ordered_json = nlohmann::ordered_json;

const RouteError kShuttingDown{503, "", "The server is shutting down"};
const RouteError kJobLimit{429, "", "All 50 jobs in the store are still active or resumable"};

const RouteArg kPrompt{"prompt", ArgIn::JsonBody, {{"type", "string"}}, false, Support::Available,
                       "Text describing the video. Required without an image; image-only requests "
                       "use the default prompt: Animate the image."};
const RouteArg kNegativePrompt{"negative_prompt", ArgIn::JsonBody, {{"type", "string"}}, false,
                               Support::Available, "Text describing what to avoid."};
const RouteArg kImage{"image", ArgIn::JsonBody, {{"type", "string"}}, false, Support::Available,
                      "Optional start image as raw base64 (no data URL, maximum 8 MiB encoded); "
                      "requires a video model with the `image-to-video` label."};
const RouteArg kReferences{"references", ArgIn::JsonBody,
                           {{"type", "array"},
                            {"maxItems", video_store::kMaxReferences},
                            {"items", {{"type", "object"},
                                       {"required", json::array({"media"})},
                                       {"properties", {{"media", {{"type", "string"}}},
                                                       {"role", {{"enum", json::array({"reference", "first_frame",
                                                                                       "last_frame", "control"})}}},
                                                       {"frame", {{"type", "integer"}}}}}}}},
                           false, Support::Available,
                           "Media the clip is conditioned on. Each item has `media`, a file as raw base64, and "
                           "an optional `role`: `first_frame` or `last_frame` (an image the clip starts or ends "
                           "on; both need the `image-to-video` label, and `last_frame` also needs a first frame), "
                           "`control` (a source video the clip follows; needs the `video-edit` label, or "
                           "`ref-to-video` on TheNoise, which takes it as the first reference) or `reference` (the "
                           "default: what the clip should look like; needs the `ref-to-video` label). On TheNoise, "
                           "`frame` pins a reference to a frame, negative from the end; stable-diffusion.cpp takes "
                           "one reference, without a frame. An item is at most 96 MiB encoded (72 MiB decoded), and "
                           "the whole request at most 100 MiB. A model that cannot take an item answers 400."};
const RouteArg kConditioningStrength{"conditioning_strength", ArgIn::JsonBody, {{"type", "number"}, {"minimum", 0}},
                                     false, Support::Available,
                                     "How closely the clip follows the control video, on stable-diffusion.cpp "
                                     "only. Defaults to 1."};
const RouteArg kVideoFrames{"video_frames", ArgIn::JsonBody,
                            {{"type", "integer"}, {"minimum", 1}, {"maximum", video_store::kMaxVideoFrames}}, false,
                            Support::Available,
                            "Number of frames to generate. Defaults to the model's `video_frames` recipe "
                            "option, else the backend default."};
const RouteArg kFps{"fps", ArgIn::JsonBody, {{"type", "integer"}, {"minimum", 1}, {"maximum", video_store::kMaxFps}},
                    false, Support::Available,
                    "Frames per second of the returned clip. Defaults to the model's `fps` recipe option, "
                    "else the backend default."};
const RouteArg kDuration{"duration", ArgIn::JsonBody,
                         {{"type", "number"}, {"minimum", 0}, {"maximum", video_store::kMaxDuration}}, false,
                         Support::Available,
                         "Length of the clip in seconds. Approximate: it is converted to frames at `fps` and "
                         "rounded to the nearest count the model takes, which is 4n+1 for Wan. "
                         "`video_frames` wins when both are given."};
const RouteArg kWidth{"width", ArgIn::JsonBody,
                      {{"type", "integer"}, {"minimum", 1}, {"maximum", video_store::kMaxDimension}}, false,
                      Support::Available,
                      "Output width in pixels. Video models are sensitive to resolutions they were not "
                      "trained on. Defaults to the model's own."};
const RouteArg kHeight{"height", ArgIn::JsonBody,
                       {{"type", "integer"}, {"minimum", 1}, {"maximum", video_store::kMaxDimension}}, false,
                       Support::Available,
                       "Output height in pixels. Defaults to the model's own."};
const RouteArg kCfgScale{"cfg_scale", ArgIn::JsonBody, {{"type", "number"}}, false, Support::Available,
                         "Classifier-free guidance scale. Defaults to the model's own."};
const RouteArg kSamplingMethod{"sampling_method", ArgIn::JsonBody, {{"type", "string"}}, false,
                               Support::Available, "Sampler name, such as `euler`. Defaults to the model's own."};
const RouteArg kFlowShift{"flow_shift", ArgIn::JsonBody, {{"type", "number"}}, false, Support::Available,
                          "Flow shift, used by flow-matching models such as Wan. Defaults to the model's own."};
const RouteArg kVideoSteps{"steps", ArgIn::JsonBody,
                           {{"type", "integer"}, {"minimum", 1}, {"maximum", video_store::kMaxSteps}}, false,
                           Support::Available, "Number of sampling steps. Defaults to the model's own."};
const RouteArg kOutputFormat{"output_format", ArgIn::JsonBody, {{"enum", json::array({"webm", "webp", "avi", "mp4"})}},
                             false, Support::Available,
                             "Container format: `webm` (default), `webp` or `avi` (stable-diffusion.cpp), "
                             "or `mp4` (TheNoise)."};

class VideosCreateRoute : public ApiRoute {
public:
    using ApiRoute::ApiRoute;

    RouteSpec spec() const override {
        RouteSpec s;
        s.id = "lemonade.videos_create";
        s.methods = {"POST"};
        s.paths = {"videos"};
        s.summary = "Generate a video from text, images or a source video";
        s.experimental = true;
        s.description =
            "Starts generating a video from a text prompt, optionally conditioned on images or a source video, and "
            "returns a handle at once. Generation "
            "runs for minutes, so it is a job rather than a held connection: poll "
            "[`GET /v1/videos/{id}`](#get-v1videosid), then fetch the clip from "
            "[`GET /v1/videos/{id}/content`](#get-v1videosidcontent). It serves "
            "[stable-diffusion.cpp](https://github.com/leejet/stable-diffusion.cpp) and "
            "[TheNoise](https://github.com/lemonade-sdk/thenoise) video models and is a Lemonade extension.";
        s.notes = {
            "The model loads when the job starts, not during this request.",
            "Input images and clips are kept on disk under the cache directory. Generating another video "
            "removes files of deleted or evicted jobs.",
            "stable-diffusion.cpp reads a control video in AVI, animated WebP or WebM whose VP8 frames are all "
            "keyframes by itself. Other formats, such as a WebM recorded in a browser or an MP4, need FFmpeg "
            "on the server's `PATH` or in `SD_FFMPEG_PATH`; without it the video fails.",
            "stable-diffusion.cpp generates a single frame when no frame count is given, and video "
            "models need a few dozen frames before they animate rather than drift, so Lemonade sends "
            "33 by default.",
            "A video is an ordinary job, so it is also listed under [`GET /v1/jobs`](#get-v1jobs) and "
            "accepts the job control routes.",
            "GPU only, in practice. With `Wan2.1-T2V-1.3B` on a Radeon AI PRO R9700, a 33-frame 832x480 clip "
            "takes about 140 s and peaks at about 14 GB of VRAM.",
        };
        s.args = {
            kPrompt, model_loading::kModel, kNegativePrompt, kImage, kReferences, kConditioningStrength,
            kDuration, kVideoFrames, kFps,
            kWidth, kHeight, kVideoSteps, kCfgScale, kSamplingMethod, kFlowShift, inference::kSeed, kOutputFormat
        };

        RouteResponse response;
        response.format = ResponseFormat::Json;
        response.schema = ordered_json::parse(R"({
            "type": "object",
            "required": ["id", "status", "model"],
            "properties": {
                "id": {"type": "string", "description": "The video's id."},
                "status": {"enum": ["queued", "running"], "description": "The job's state: `queued` or `running`."},
                "model": {"type": "string", "description": "The model generating the video."},
                "created_at": {"type": "string", "description": "When the job was created, as an ISO 8601 UTC time."}
            }
        })");
        s.responses = {response};

        RouteExample example;
        example.format = ResponseFormat::Json;
        example.args = ordered_json::parse(R"({
            "model": "Wan2.1-T2V-1.3B",
            "prompt": "a lovely cat walking through tall grass",
            "video_frames": 33,
            "fps": 16
        })");
        s.examples = {example};
        s.errors = {kBodyNotJson, kArgMissing, kArgInvalid, kJobLimit, kShuttingDown, kUnexpectedException};
        s.error_format = ErrorFormat::OpenAi;
        s.request_format = RequestFormat::Json;
        return s;
    }

    void handle(RouteRequest& req, httplib::Response& res) override {
        try {
            const std::string model =
                canonical_model_name(ctx_, req.arg(model_loading::kModel).get<std::string>());
            req.body[model_loading::kModel.name] = model;
            if (const std::string error = video_store::reject_server_fields(req.body); !error.empty()) {
                write_openai_error(res, kArgInvalid, error);
                return;
            }
            if (const std::string error = video_store::reject_media_expressions(req.body); !error.empty()) {
                write_openai_error(res, kArgInvalid, error);
                return;
            }
            if (const std::string error = video_store::normalize_request(req.body); !error.empty()) {
                write_openai_error(res, kArgInvalid, error);
                return;
            }
            if (!req.body.contains(kPrompt.name) || !req.body[kPrompt.name].is_string() ||
                req.body[kPrompt.name].get_ref<const std::string&>().find_first_not_of(" \t\r\n") == std::string::npos) {
                write_openai_error(res, kArgInvalid, "Provide a prompt or an image");
                return;
            }
            const bool has_image = req.body.contains(kImage.name) && !req.body[kImage.name].is_null();
            const bool has_references = req.body.contains(kReferences.name) && !req.body[kReferences.name].is_null();
            if (has_image || has_references) {
                std::optional<ModelInfo> info;
                try {
                    info = ctx_.model_manager->get_model_info(model);
                } catch (const std::exception&) {
                }
                if (!info || get_model_type_from_labels(info->labels) != ModelType::VIDEO) {
                    write_openai_error(res, kArgInvalid, "model '" + model + "' must be an available video model" +
                                                             (has_image ? " with the image-to-video label" : ""));
                    return;
                }
                if (const std::string error =
                        video_store::check_model_inputs(req.body, model, info->labels, info->recipe);
                    !error.empty()) {
                    write_openai_error(res, kArgInvalid, error);
                    return;
                }
            }

            prune_video_files(ctx_);
            video_store::StagedImages staged;
            if (has_image) {
                const auto file = staged.stage(req.body[kImage.name].get_ref<const std::string&>());
                req.body.erase(kImage.name);
                req.body["image_file"] = file;
            }
            if (has_references) staged.stage_references(req.body[kReferences.name]);
            // Set here, never taken from the client. The job records the preferred
            // output name before the worker reserves and writes the clip.
            req.body["clip_file"] = video_store::new_file_name();

            lemon::jobs::StepRecord step;
            step.id = "video";
            step.op = "generate_video";
            step.params = lemon::jobs::json::parse(req.body.dump());
            std::vector<lemon::jobs::StepRecord> steps;
            steps.push_back(std::move(step));
            const std::string id =
                ctx_.job_manager->create("video", std::move(steps), lemon::jobs::json::object(),
                                         nexus_access::request_from_mesh_peer());

            const auto job = ctx_.job_manager->get(id);
            json body = {{"id", id},
                         {"status", "queued"},
                         {"model", model}};
            if (job) body["created_at"] = job->created_at;
            res.status = 202;
            res.set_content(body.dump(), "application/json");
        } catch (const std::exception& e) {
            const auto* job_error = dynamic_cast<const lemon::jobs::JobError*>(&e);
            if (job_error && job_error->status == kShuttingDown.status) {
                write_openai_error(res, kShuttingDown, e.what(), "server_error");
                return;
            }
            if (job_error && job_error->status == kJobLimit.status) {
                write_openai_error(res, kJobLimit, e.what(), "rate_limit_error");
                return;
            }
            LOG(ERROR, "Server") << "ERROR in videos_create: " << e.what() << std::endl;
            write_openai_error(res, kUnexpectedException, e.what(), "internal_error");
        }
    }

};

} // namespace

std::unique_ptr<ApiRoute> make_videos_create_route(ServerContext& ctx) {
    return std::make_unique<VideosCreateRoute>(ctx);
}

} // namespace lemon
