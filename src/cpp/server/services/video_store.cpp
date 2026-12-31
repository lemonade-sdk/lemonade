#include "lemon/server/video_store.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <limits>
#include <fstream>
#include <iterator>
#include <map>
#include <mutex>
#include <random>
#include <sstream>
#include <stdexcept>
#include <system_error>

#include <lemon/utils/aixlog.hpp>

#include "lemon/utils/path_utils.h"

namespace lemon {
namespace video_store {

namespace fs = std::filesystem;

namespace {
const std::string kPrefix = "video-";
constexpr size_t kHexLength = 32;

std::mutex& reservation_mutex() {
    static std::mutex m;
    return m;
}

// File name -> the job it was reserved for. An empty id means the input is
// being staged before a job id exists; its staging guard owns the reservation.
std::map<std::string, std::string>& reserved() {
    static std::map<std::string, std::string> names;
    return names;
}

std::mutex& progress_mutex() {
    static std::mutex m;
    return m;
}

std::map<std::string, nlohmann::json>& running_progress() {
    static std::map<std::string, nlohmann::json> jobs;
    return jobs;
}

const std::string kImageSuffix = ".image.b64";
const std::string kReferenceSuffix = ".ref.b64";

bool has_input_suffix(const std::string& name, const std::string& suffix) {
    return name.size() == kPrefix.size() + kHexLength + suffix.size() &&
           name.compare(name.size() - suffix.size(), suffix.size(), suffix) == 0 &&
           is_valid_file_name(name.substr(0, name.size() - suffix.size()));
}

bool is_image_file_name(const std::string& name) {
    return has_input_suffix(name, kImageSuffix);
}

bool is_input_file_name(const std::string& name) {
    return has_input_suffix(name, kImageSuffix) || has_input_suffix(name, kReferenceSuffix);
}

std::string mib(std::size_t bytes) {
    return std::to_string(bytes / (1024 * 1024)) + " MiB";
}

std::string validate_base64(const std::string& value, const std::string& field, std::size_t limit) {
    const std::string quoted = "'" + field + "'";
    if (value.compare(0, 5, "data:") == 0)
        return quoted + " must be raw base64; data URLs are not accepted";
    if (value.size() > limit)
        return quoted + " exceeds the " + mib(limit) + " encoded limit";
    if (value.empty() || value.size() % 4 != 0)
        return quoted + " must be non-empty raw base64 (not a URL or path)";
    const auto pad = value.find('=');
    const auto data_size = pad == std::string::npos ? value.size() : pad;
    if (data_size < 2 || value.size() - data_size > 2 ||
        !std::all_of(value.begin(), value.begin() + data_size, [](unsigned char c) {
            return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                   (c >= '0' && c <= '9') || c == '+' || c == '/';
        }) ||
        !std::all_of(value.begin() + data_size, value.end(), [](char c) { return c == '='; }))
        return quoted + " must be raw base64 (not a URL or path)";
    return {};
}

std::string validate_image(const std::string& image) {
    return validate_base64(image, "image", kMaxImageBase64Bytes);
}

const char* const kRoles[] = {"reference", "first_frame", "last_frame", "control"};

// Expects an item normalize_request() checked.
std::string role_of(const nlohmann::json& item) {
    const auto role = item.find("role");
    return role == item.end() || role->is_null() ? "reference" : role->get<std::string>();
}

bool is_expression(const nlohmann::json& value) {
    return value.is_string() && value.get_ref<const std::string&>().find("${") != std::string::npos;
}

bool has_role(const nlohmann::json& request, const std::string& role) {
    const auto refs = request.find("references");
    if (refs == request.end() || !refs->is_array()) return false;
    return std::any_of(refs->begin(), refs->end(),
                       [&](const nlohmann::json& item) { return item.is_object() && role_of(item) == role; });
}

// Returns an error suffix such as "is missing", or an empty string.
std::string read_input_file(const std::string& name, std::size_t limit, std::string& out) {
    std::ifstream input(dir() / name, std::ios::binary | std::ios::ate);
    if (!input) return "is missing";
    const auto size = input.tellg();
    if (size <= 0 || size > static_cast<std::streamoff>(limit))
        return "is empty or exceeds the " + mib(limit) + " encoded limit";
    out.assign(static_cast<std::size_t>(size), '\0');
    input.seekg(0);
    if (!input.read(out.data(), static_cast<std::streamsize>(out.size()))) return "could not be read";
    return {};
}

std::string too_many_references() {
    return "'references' takes at most " + std::to_string(kMaxReferences) + " items";
}

std::string normalize_references(nlohmann::json& request) {
    for (const char* internal : {"end_image", "control_video", "reference_media"}) {
        if (request.contains(internal))
            return std::string("'") + internal + "' is reserved for the server; use 'references'";
    }
    const auto refs = request.find("references");
    const bool has_strength = request.contains("conditioning_strength") && !request["conditioning_strength"].is_null();
    if (refs == request.end() || refs->is_null()) {
        if (has_strength) return "'conditioning_strength' needs a reference with the control role";
        return {};
    }
    if (!refs->is_array()) return "'references' must be an array";
    if (refs->empty()) return "'references' must not be empty";
    if (refs->size() > kMaxReferences) return too_many_references();
    std::set<std::string> single_roles;
    for (std::size_t i = 0; i < refs->size(); ++i) {
        auto& item = (*refs)[i];
        const std::string field = "references[" + std::to_string(i) + "]";
        if (!item.is_object()) return "'" + field + "' must be an object";
        for (const auto& entry : item.items()) {
            const auto& key = entry.key();
            if (key != "media" && key != "media_file" && key != "role" && key != "frame")
                return "'" + field + "." + key + "' is not a reference field";
        }
        if (item.contains("role") && !item["role"].is_null()) {
            if (!item["role"].is_string() ||
                std::none_of(std::begin(kRoles), std::end(kRoles),
                             [&](const char* role) { return item["role"] == role; }))
                return "'" + field + ".role' must be reference, first_frame, last_frame or control";
        }
        const std::string role = role_of(item);
        if (role != "reference" && !single_roles.insert(role).second)
            return "'references' takes one " + role + " item";
        if (item.contains("frame") && !item["frame"].is_null()) {
            if (role != "reference") return "'" + field + ".frame' is only for the reference role";
            const auto& frame = item["frame"];
            // An unsigned value above INT64_MAX would turn negative in get<int64_t>().
            const bool in_range = frame.is_number_unsigned()
                ? frame.get<uint64_t>() < static_cast<uint64_t>(kMaxVideoFrames)
                : frame.is_number_integer() && frame.get<int64_t>() >= -kMaxVideoFrames &&
                      frame.get<int64_t>() < kMaxVideoFrames;
            if (!in_range)
                return "'" + field + ".frame' must be an integer from -" + std::to_string(kMaxVideoFrames) +
                       " to " + std::to_string(kMaxVideoFrames - 1);
        }
        const bool has_media = item.contains("media") && !item["media"].is_null();
        const bool has_file = item.contains("media_file") && !item["media_file"].is_null();
        if (!has_media && !has_file) return "'" + field + ".media' is required";
        if (has_media && has_file) return "'" + field + ".media_file' is reserved for the server";
        if (has_file) {
            if (!item["media_file"].is_string() ||
                !has_input_suffix(item["media_file"].get<std::string>(), kReferenceSuffix))
                return "invalid stored video reference";
        } else {
            if (!item["media"].is_string()) return "'" + field + ".media' must be a base64 string";
            if (!is_expression(item["media"])) {
                const auto error = validate_base64(item["media"].get_ref<const std::string&>(),
                                                   field + ".media", kMaxReferenceBase64Bytes);
                if (!error.empty()) return error;
            }
        }
    }
    const bool has_image = (request.contains("image") && !request["image"].is_null()) || request.contains("image_file");
    if (single_roles.count("first_frame") && has_image)
        return "'image' and a first_frame reference are the same input; send one";
    if (single_roles.count("last_frame") && !single_roles.count("first_frame") && !has_image)
        return "a last_frame reference needs a first_frame reference or 'image'";
    if (has_strength) {
        if (!single_roles.count("control"))
            return "'conditioning_strength' needs a reference with the control role";
        const auto& strength = request["conditioning_strength"];
        if (!strength.is_number() || !std::isfinite(strength.get<double>()) || strength.get<double>() < 0)
            return "'conditioning_strength' must be a number of at least 0";
    }
    return {};
}
} // namespace

fs::path dir() {
    return utils::path_from_utf8(utils::get_cache_dir()) / "videos";
}

std::string new_file_name() {
    std::random_device device;
    std::seed_seq seed{device(), device(), device(), device()};
    std::mt19937_64 engine(seed);
    std::ostringstream name;
    name << kPrefix << std::hex;
    for (int i = 0; i < 2; ++i) {
        name.width(16);
        name.fill('0');
        name << engine();
    }
    return name.str();
}

bool is_valid_file_name(const std::string& name) {
    if (name.size() != kPrefix.size() + kHexLength || name.compare(0, kPrefix.size(), kPrefix) != 0)
        return false;
    return std::all_of(name.begin() + kPrefix.size(), name.end(),
                       [](unsigned char c) { return std::isxdigit(c) && !std::isupper(c); });
}

namespace {
void write_bytes(const std::string& name, const std::string& bytes) {
    std::error_code ec;
    fs::create_directories(dir(), ec);
    std::ofstream out(dir() / name, std::ios::binary | std::ios::trunc);
    out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    out.close();
    if (!out) throw std::runtime_error("could not write video file to " + utils::path_to_utf8(dir()));
}
} // namespace

void write(const std::string& name, const std::string& bytes) {
    if (!is_valid_file_name(name)) throw std::runtime_error("invalid video file name");
    write_bytes(name, bytes);
}

bool read(const std::string& name, std::string& bytes) {
    if (!is_valid_file_name(name)) return false;
    std::ifstream in(dir() / name, std::ios::binary);
    if (!in) return false;
    bytes.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    return true;
}

bool exists(const std::string& name) {
    std::error_code ec;
    return is_valid_file_name(name) && fs::exists(dir() / name, ec);
}

std::string reserve_file_name(const std::string& preferred, const std::string& job_id) {
    std::lock_guard<std::mutex> lock(reservation_mutex());
    std::string name = preferred;
    while (!is_valid_file_name(name) || reserved().count(name) || exists(name)) name = new_file_name();
    reserved()[name] = job_id;
    return name;
}

void release(const std::string& name) {
    std::lock_guard<std::mutex> lock(reservation_mutex());
    reserved().erase(name);
}

StagedImages::~StagedImages() {
    for (const auto& name : names_) release(name);
}

std::string StagedImages::stage_file(const std::string& base64, const std::string& field,
                                     std::size_t limit, const std::string& suffix) {
    if (const auto error = validate_base64(base64, field, limit); !error.empty())
        throw std::invalid_argument(error);
    std::string name;
    {
        std::lock_guard<std::mutex> lock(reservation_mutex());
        do {
            name = new_file_name() + suffix;
        } while (reserved().count(name) || fs::exists(dir() / name));
        names_.push_back(name);
        reserved()[name] = "";
    }
    // The backend needs base64, so keep the encoded bytes on disk and do not
    // decode/re-encode them. The job record contains only the short file name.
    write_bytes(name, base64);
    return name;
}

std::string StagedImages::stage(const std::string& base64) {
    return stage_file(base64, "image", kMaxImageBase64Bytes, kImageSuffix);
}

void StagedImages::stage_references(nlohmann::json& references) {
    if (!references.is_array()) return;
    if (references.size() > kMaxReferences) throw std::invalid_argument(too_many_references());
    for (std::size_t i = 0; i < references.size(); ++i) {
        auto& item = references[i];
        if (!item.is_object() || !item.contains("media") || !item["media"].is_string() ||
            is_expression(item["media"]))
            continue;
        item["media_file"] = stage_file(item["media"].get_ref<const std::string&>(),
                                        "references[" + std::to_string(i) + "].media",
                                        kMaxReferenceBase64Bytes, kReferenceSuffix);
        item.erase("media");
    }
}

std::string restore_image(nlohmann::json& request) {
    const auto ref = request.find("image_file");
    if (ref == request.end()) return {};
    if (!ref->is_string() || !is_image_file_name(ref->get_ref<const std::string&>()))
        return "invalid stored video image reference";
    if (request.contains("image") && !request["image"].is_null())
        return "conflicting inline and stored video image";

    std::ifstream input(dir() / ref->get<std::string>(), std::ios::binary | std::ios::ate);
    if (!input) return "stored video image is missing";
    const auto size = input.tellg();
    if (size <= 0 || size > static_cast<std::streamoff>(kMaxImageBase64Bytes))
        return "stored video image is empty or exceeds the 8 MiB encoded limit";
    std::string image(static_cast<std::size_t>(size), '\0');
    input.seekg(0);
    if (!input.read(image.data(), static_cast<std::streamsize>(image.size())))
        return "could not read stored video image";
    request.erase("image_file");
    request["image"] = std::move(image);
    return {};
}

std::string restore_references(nlohmann::json& request) {
    const auto refs = request.find("references");
    if (refs == request.end()) return {};
    nlohmann::json items = std::move(*refs);
    request.erase("references");
    if (items.is_null()) return {};
    nlohmann::json reference_media = nlohmann::json::array();
    for (auto& item : items) {
        const std::string role = role_of(item);
        std::string media;
        if (item.contains("media_file") && !item["media_file"].is_null()) {
            const auto error = read_input_file(item["media_file"].get<std::string>(), kMaxReferenceBase64Bytes, media);
            if (!error.empty()) return "stored video reference " + error;
        } else {
            media = item["media"].get<std::string>();
        }
        if (role == "first_frame") {
            request["image"] = std::move(media);
        } else if (role == "last_frame") {
            request["end_image"] = std::move(media);
        } else if (role == "control") {
            request["control_video"] = std::move(media);
        } else {
            nlohmann::json entry = {{"media", std::move(media)}};
            if (item.contains("frame") && !item["frame"].is_null()) entry["frame"] = item["frame"];
            reference_media.push_back(std::move(entry));
        }
    }
    if (!reference_media.empty()) request["reference_media"] = std::move(reference_media);
    return {};
}

std::string reject_server_fields(const nlohmann::json& request) {
    if (!request.is_object()) return {};
    if (request.contains("image_file")) return "'image_file' is reserved for the server";
    const auto refs = request.find("references");
    if (refs == request.end()) return {};
    if (is_expression(*refs)) return "'references' must be an array, not a job expression";
    if (!refs->is_array()) return {};
    for (std::size_t i = 0; i < refs->size(); ++i) {
        const auto& item = (*refs)[i];
        if (is_expression(item))
            return "'references[" + std::to_string(i) + "]' must be an object, not a job expression";
        if (item.is_object() && item.contains("media_file"))
            return "'references[].media_file' is reserved for the server";
    }
    return {};
}

std::string reject_media_expressions(const nlohmann::json& request) {
    const auto refs = request.find("references");
    if (refs == request.end() || !refs->is_array()) return {};
    for (std::size_t i = 0; i < refs->size(); ++i) {
        const auto& item = (*refs)[i];
        if (item.is_object() && item.contains("media") && is_expression(item["media"]))
            return "'references[" + std::to_string(i) + "].media' must be raw base64 (not a job expression)";
    }
    return {};
}

std::string check_model_inputs(const nlohmann::json& request, const std::string& model,
                               const std::vector<std::string>& labels, const std::string& recipe) {
    const auto has = [&](const char* label) {
        return std::find(labels.begin(), labels.end(), label) != labels.end();
    };
    const bool image = (request.contains("image") && !request["image"].is_null()) ||
                       request.contains("image_file") || has_role(request, "first_frame");
    if ((image || has_role(request, "last_frame")) && !has("image-to-video"))
        return "model '" + model + "' must be an available video model with the image-to-video label";
    const bool thenoise = recipe == "thenoise";
    // TheNoise takes a control video as its first reference.
    const char* control_label = thenoise ? "ref-to-video" : "video-edit";
    if (has_role(request, "control") && !has(control_label))
        return "model '" + model + "' takes no control video; it needs the " + control_label + " label";
    if (has_role(request, "reference") && !has("ref-to-video"))
        return "model '" + model + "' takes no reference role; it needs the ref-to-video label";
    if (thenoise && request.contains("conditioning_strength") && !request["conditioning_strength"].is_null())
        return "model '" + model + "' takes no conditioning_strength";
    if (has_role(request, "reference") && !thenoise) {
        // stable-diffusion.cpp's VACE takes one reference image, through init_image.
        std::size_t count = 0;
        bool pinned = false;
        for (const auto& item : request["references"]) {
            if (role_of(item) != "reference") continue;
            ++count;
            pinned = pinned || (item.contains("frame") && !item["frame"].is_null());
        }
        if (count > 1 || pinned)
            return "model '" + model + "' takes one reference, without a frame";
        if (image) return "model '" + model + "' takes a reference or a start image, not both";
    }
    return {};
}

void collect_input_files(const nlohmann::json& params, std::set<std::string>& names) {
    if (!params.is_object()) return;
    if (params.contains("image_file") && params["image_file"].is_string())
        names.insert(params["image_file"].get<std::string>());
    const auto refs = params.find("references");
    if (refs == params.end() || !refs->is_array()) return;
    for (const auto& item : *refs) {
        if (item.is_object() && item.contains("media_file") && item["media_file"].is_string())
            names.insert(item["media_file"].get<std::string>());
    }
}

void clean_up(const std::function<CleanupSnapshot()>& snapshot) {
    std::lock_guard<std::mutex> lock(reservation_mutex());
    const CleanupSnapshot now = snapshot();
    for (auto it = reserved().begin(); it != reserved().end();) {
        const bool published = !it->second.empty() && now.referenced.count(it->first) > 0;
        const bool job_gone = !it->second.empty() && !now.live_jobs.count(it->second);
        it = (published || job_gone) ? reserved().erase(it) : std::next(it);
    }
    std::error_code ec;
    for (fs::directory_iterator it(dir(), ec), end; !ec && it != end; it.increment(ec)) {
        const std::string name = utils::path_to_utf8(it->path().filename());
        if ((!is_valid_file_name(name) && !is_input_file_name(name)) ||
            now.referenced.count(name) || reserved().count(name)) continue;
        std::error_code rm;
        fs::remove(it->path(), rm);
        if (rm) LOG(WARNING, "Videos") << "Could not remove " << name << ": " << rm.message() << std::endl;
    }
}

std::string normalize_request(nlohmann::json& request) {
    if (const auto error = normalize_references(request); !error.empty()) return error;
    if (request.contains("image") && !request["image"].is_null() && !request["image"].is_string())
        return "'image' must be a base64 string";
    if (request.contains("image") && !request["image"].is_null()) {
        if (const auto error = validate_image(request["image"].get_ref<const std::string&>()); !error.empty())
            return error;
    }
    if ((request.contains("image") && !request["image"].is_null()) || has_role(request, "first_frame")) {
        // TheNoise requires a non-blank prompt even for image-conditioned video.
        const auto prompt = request.find("prompt");
        if (prompt != request.end() && !prompt->is_null() && !prompt->is_string())
            return "'prompt' must be a string";
        if (prompt == request.end() || prompt->is_null() ||
            prompt->get_ref<const std::string&>().find_first_not_of(" \t\r\n") == std::string::npos)
            request["prompt"] = "Animate the image.";
    }
    struct IntegerField {
        const char* name;
        int64_t min;
        int64_t max;
    };
    const IntegerField integers[] = {
        {"video_frames", 1, kMaxVideoFrames},
        {"fps", 1, kMaxFps},
        {"width", 1, kMaxDimension},
        {"height", 1, kMaxDimension},
        {"steps", 1, kMaxSteps},
        {"seed", std::numeric_limits<int64_t>::min(), std::numeric_limits<int64_t>::max()},
    };
    // 2^63 is exact as a double, while INT64_MAX is not: a double compared against
    // (double)INT64_MAX would let 2^63 itself through to an undefined cast.
    constexpr double kTwoPow63 = 9223372036854775808.0;
    for (const auto& field : integers) {
        if (!request.contains(field.name) || request[field.name].is_null()) continue;
        auto& value = request[field.name];
        const std::string out_of_range = std::string("'") + field.name + "' is out of range";
        if (!value.is_number()) return std::string("'") + field.name + "' must be an integer";
        int64_t number = 0;
        if (value.is_number_unsigned()) {
            const uint64_t unsigned_number = value.get<uint64_t>();
            if (unsigned_number > static_cast<uint64_t>(std::numeric_limits<int64_t>::max()))
                return out_of_range;
            number = static_cast<int64_t>(unsigned_number);
        } else if (value.is_number_integer()) {
            number = value.get<int64_t>();
        } else {
            const double floating = value.get<double>();
            if (!std::isfinite(floating) || std::floor(floating) != floating)
                return std::string("'") + field.name + "' must be an integer";
            if (floating < -kTwoPow63 || floating >= kTwoPow63) return out_of_range;
            number = static_cast<int64_t>(floating);
        }
        if (number < field.min || number > field.max) return out_of_range;
        value = number;
    }
    struct NumberField {
        const char* name;
        double min;
        double max;
    };
    const NumberField numbers[] = {
        {"duration", 0, kMaxDuration},
        {"cfg_scale", -std::numeric_limits<double>::max(), std::numeric_limits<double>::max()},
        {"flow_shift", -std::numeric_limits<double>::max(), std::numeric_limits<double>::max()},
    };
    for (const auto& field : numbers) {
        if (!request.contains(field.name) || request[field.name].is_null()) continue;
        const auto& value = request[field.name];
        if (!value.is_number() || !std::isfinite(value.get<double>()))
            return std::string("'") + field.name + "' must be a number";
        if (value.get<double>() < field.min || value.get<double>() > field.max)
            return std::string("'") + field.name + "' is out of range";
    }
    return "";
}

bool is_video_job(const nlohmann::json& job) {
    if (!job.is_object() || !job.contains("steps") || !job["steps"].is_array() ||
        job["steps"].size() != 1) {
        return false;
    }
    const auto& step = job["steps"][0];
    return step.is_object() && step.value("op", std::string()) == "generate_video";
}

std::string video_status(const nlohmann::json& job) {
    const std::string status = job.value("status", std::string());
    if (status == "paused" && is_video_job(job) &&
        job["steps"][0].value("status", std::string()) == "completed") {
        return "completed";
    }
    if (status != "interrupted") return status;
    return job.value("error", std::string()).empty() ? "canceled" : "failed";
}

void set_progress(const std::string& job_id, const nlohmann::json& progress) {
    if (job_id.empty()) return;
    std::lock_guard<std::mutex> lock(progress_mutex());
    running_progress()[job_id] = progress;
}

void clear_progress(const std::string& job_id) {
    std::lock_guard<std::mutex> lock(progress_mutex());
    running_progress().erase(job_id);
}

nlohmann::json progress(const std::string& job_id) {
    std::lock_guard<std::mutex> lock(progress_mutex());
    const auto it = running_progress().find(job_id);
    return it == running_progress().end() ? nlohmann::json(nullptr) : it->second;
}

} // namespace video_store
} // namespace lemon
