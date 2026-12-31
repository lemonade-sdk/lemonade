#include "video_shared.h"

#include "lemon/jobs/job_manager.h"
#include "lemon/server/api_route.h"
#include "lemon/server/server_context.h"
#include "lemon/server/video_store.h"

namespace lemon {

namespace video_routes {
const RouteArg kId{"id", ArgIn::Path, {{"type", "string"}}, true, Support::Available,
                   "Video id, from [`POST /v1/videos`](#post-v1videos)."};
} // namespace video_routes

const RouteError kUnknownVideo{404, "", "`id` names no video, or a deleted one"};
const RouteError kVideoNotActive{
    404, "", "`id` names no video, a deleted one, or one that is not queued or running"};
const RouteError kVideoNotReady{409, "", "the video's status is not yet `completed`"};
const RouteError kVideoNoOutput{500, "", "the video completed without an encoded clip"};

std::optional<nlohmann::json> find_video(ServerContext& ctx, const std::string& id) {
    const auto job = ctx.job_manager->get(id);
    if (!job) return std::nullopt;
    nlohmann::json record = job->to_api_json();
    if (!video_store::is_video_job(record)) return std::nullopt;
    return record;
}

void prune_video_files(ServerContext& ctx) {
    video_store::clean_up([&ctx] {
        video_store::CleanupSnapshot snapshot;
        for (const auto& summary : ctx.job_manager->list()) {
            const auto found = ctx.job_manager->get(summary.value("id", ""));
            if (!found) continue;
            snapshot.live_jobs.insert(found->id);
            for (const auto& step : found->steps) {
                for (const auto* record : {&step.params, &step.output}) {
                    if (record->is_object() && record->contains("clip_file") &&
                        (*record)["clip_file"].is_string())
                        snapshot.referenced.insert((*record)["clip_file"].get<std::string>());
                }
                if (step.op == "generate_video")
                    video_store::collect_input_files(step.params, snapshot.referenced);
            }
        }
        return snapshot;
    });
}

void write_unknown_video(httplib::Response& res) {
    write_plain_error(res, kUnknownVideo, "unknown video");
}

nlohmann::json video_json(const nlohmann::json& job) {
    using json = nlohmann::json;
    json out = {{"id", job.value("id", "")}, {"status", video_store::video_status(job)}};
    if (job.contains("created_at")) out["created_at"] = job["created_at"];
    if (job.contains("started_at")) out["started_at"] = job["started_at"];
    const std::string status = out["status"].get<std::string>();
    if (job.contains("finished_at")) {
        out["completed_at"] = job["finished_at"];
    } else if ((status == "canceled" || status == "failed" || status == "completed") &&
               job.contains("stopped_at")) {
        out["completed_at"] = job["stopped_at"];
    }
    if (job.contains("steps") && job["steps"].is_array() && !job["steps"].empty()) {
        const auto& step = job["steps"][0];
        if (step.contains("params") && step["params"].is_object())
            out["model"] = step["params"].value("model", "");
        if (step.contains("error") && !step["error"].empty()) {
            out["error"] = step["error"];
        } else if (job.contains("error") && !job["error"].empty()) {
            out["error"] = job["error"];
        }
        // The status payload drops the encoded bytes; they come from the content route.
        if (step.contains("output") && step["output"].is_object()) {
            for (const char* key : {"mime_type", "output_format", "frame_count", "fps"}) {
                if (step["output"].contains(key)) out[key] = step["output"][key];
            }
            if (out.contains("frame_count") && out["frame_count"].is_number() &&
                out.contains("fps") && out["fps"].is_number() && out["fps"].get<double>() > 0) {
                out["duration"] = out["frame_count"].get<double>() / out["fps"].get<double>();
            }
        }
    }
    if (status == "running") {
        const json progress = video_store::progress(out["id"].get<std::string>());
        if (!progress.is_null()) out["progress"] = progress;
    }
    return out;
}

nlohmann::ordered_json video_schema() {
    return nlohmann::ordered_json::parse(R"({
            "type": "object",
            "required": ["id", "status"],
            "properties": {
                "id": {"type": "string", "description": "The video's id."},
                "status": {"enum": ["queued", "running", "paused", "canceled", "completed", "failed"], "description": "The video's state: `queued`, `running`, `canceled`, `completed` or `failed`, or `paused` when paused through the job routes."},
                "model": {"type": "string", "description": "The model generating the video."},
                "created_at": {"type": "string", "description": "When the job was created, as an ISO 8601 UTC time."},
                "started_at": {"type": "string", "description": "When generation started, as an ISO 8601 UTC time."},
                "completed_at": {"type": "string", "description": "When the video completed, failed or was canceled, as an ISO 8601 UTC time."},
                "error": {"type": "string", "description": "Why generation failed, present after a failure, including a server restart during generation."},
                "mime_type": {"type": "string", "description": "The clip's media type, present once completed."},
                "output_format": {"type": "string", "description": "The clip's container format, present once completed."},
                "frame_count": {"type": "integer", "description": "Frames in the clip, present once completed."},
                "fps": {"type": "integer", "description": "The clip's frame rate, present once completed."},
                "duration": {"type": "number", "description": "The clip's length in seconds, `frame_count` over `fps`, present once completed."},
                "progress": {
                    "type": "object",
                    "description": "How far a running video has got, present when its backend reports it. On stable-diffusion.cpp each sampling pass counts from zero, so a two-stage model such as Wan2.2 A14B counts its steps twice.",
                    "required": ["stage", "completed", "total"],
                    "properties": {
                        "stage": {"type": "string", "description": "The backend's name for the current stage, such as `sampling`."},
                        "completed": {"type": ["integer", "null"], "description": "Units done in the current stage, or `null` when the stage is not counted."},
                        "total": {"type": ["integer", "null"], "description": "Units in the current stage, or `null` when the stage is not counted."}
                    }
                }
            }
        })");
}

} // namespace lemon
