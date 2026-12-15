#include "model_registry.h"

#include "lemon/models/model_info.h"
#include "lemon/models/registry_id.h"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <initializer_list>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <utility>

#include "lemon/utils/http_client.h"
#include "lemon/utils/json_utils.h"
#include "lemon/utils/path_utils.h"

namespace lemon {
namespace {

using lemon::utils::HttpClient;
using lemon::utils::JsonUtils;
using json = nlohmann::json;

constexpr const char kModelScopeEndpoint[] = "https://modelscope.cn";

std::string lower_copy(std::string value) {
    std::transform(value.begin(), value.end(), value.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return value;
}

std::string strip_query_fragment(std::string value) {
    const size_t pos = value.find_first_of("?#");
    if (pos != std::string::npos) value.resize(pos);
    while (!value.empty() && value.back() == '/') value.pop_back();
    return value;
}

std::string first_two_path_segments(const std::string& path) {
    const size_t slash = path.find('/');
    if (slash == std::string::npos) return path;
    const size_t second = path.find('/', slash + 1);
    return second == std::string::npos ? path : path.substr(0, second);
}

bool is_unreserved(unsigned char c) {
    return std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~';
}

std::string percent_encode(const std::string& value, bool keep_slash = false) {
    std::ostringstream out;
    out << std::uppercase << std::hex;
    for (unsigned char c : value) {
        if (is_unreserved(c) || (keep_slash && c == '/')) {
            out << static_cast<char>(c);
        } else {
            out << '%' << std::setw(2) << std::setfill('0') << static_cast<int>(c);
        }
    }
    return out.str();
}

std::string env_string(const char* name) {
    const char* value = std::getenv(name);
    return (value && value[0]) ? std::string(value) : std::string();
}

std::filesystem::path huggingface_token_path() {
    const std::string explicit_path = lemon::utils::get_environment_variable_utf8("HF_TOKEN_PATH");
    if (!explicit_path.empty()) return lemon::utils::path_from_utf8(explicit_path);
    const std::string hf_home = lemon::utils::get_environment_variable_utf8("HF_HOME");
    if (!hf_home.empty()) return lemon::utils::path_from_utf8(hf_home) / "token";
    try {
        return lemon::utils::path_from_utf8(lemon::utils::default_hf_cache_dir()).parent_path() / "token";
    } catch (const std::exception&) {
        return {};
    }
}

// Same precedence as huggingface_hub: HF_TOKEN, then the token file that
// `hf auth login` writes. Read per call so a new login applies without a restart.
std::string huggingface_token() {
    std::string token = env_string("HF_TOKEN");
    if (token.empty()) {
        std::ifstream file(huggingface_token_path());
        if (file) std::getline(file, token);
    }
    const auto first = token.find_first_not_of(" \t\r\n");
    if (first == std::string::npos) return std::string();
    const auto last = token.find_last_not_of(" \t\r\n");
    return token.substr(first, last - first + 1);
}

std::string trim_trailing_slash(std::string value) {
    while (!value.empty() && value.back() == '/') value.pop_back();
    return value;
}

std::uint64_t fnv1a64(const std::string& text, std::uint64_t hash = 14695981039346656037ull) {
    for (unsigned char c : text) {
        hash ^= static_cast<std::uint64_t>(c);
        hash *= 1099511628211ull;
    }
    return hash;
}

std::string safe_revision_component(std::string revision) {
    if (revision.empty()) revision = "default";
    for (char& c : revision) {
        const unsigned char uc = static_cast<unsigned char>(c);
        if (!std::isalnum(uc) && c != '-' && c != '_' && c != '.') c = '-';
    }
    if (revision.size() > 48) revision.resize(48);
    return revision;
}

std::string tree_snapshot_id(const std::string& prefix,
                             const std::string& revision,
                             std::vector<RegistryFile> files) {
    std::sort(files.begin(), files.end(), [](const RegistryFile& a, const RegistryFile& b) {
        return a.path < b.path;
    });
    std::uint64_t hash = fnv1a64(revision);
    for (const auto& file : files) {
        hash = fnv1a64(file.path, hash);
        hash = fnv1a64("\n" + std::to_string(file.size) + "\n", hash);
        hash = fnv1a64(file.hash_algorithm + ":" + file.hash + "\n", hash);
    }
    std::ostringstream out;
    out << prefix << '-' << safe_revision_component(revision) << '-'
        << std::hex << std::setw(16) << std::setfill('0') << hash;
    return out.str();
}

std::uint64_t json_size(const json& entry) {
    for (const char* key : {"size", "Size", "FileSize", "file_size"}) {
        auto it = entry.find(key);
        if (it == entry.end()) continue;
        if (it->is_number_unsigned()) return it->get<std::uint64_t>();
        if (it->is_number_integer()) {
            const auto value = it->get<std::int64_t>();
            return value > 0 ? static_cast<std::uint64_t>(value) : 0;
        }
        if (it->is_string()) {
            try { return static_cast<std::uint64_t>(std::stoull(it->get<std::string>())); }
            catch (...) { return 0; }
        }
    }
    return 0;
}

std::string first_string(const json& entry,
                         std::initializer_list<const char*> keys) {
    for (const char* key : keys) {
        auto it = entry.find(key);
        if (it != entry.end() && it->is_string()) return it->get<std::string>();
    }
    return "";
}

std::uint64_t first_uint64(const json& entry,
                           std::initializer_list<const char*> keys,
                           std::uint64_t fallback = 0) {
    for (const char* key : keys) {
        auto it = entry.find(key);
        if (it == entry.end()) continue;
        if (it->is_number_unsigned()) return it->get<std::uint64_t>();
        if (it->is_number_integer()) {
            const auto value = it->get<std::int64_t>();
            return value > 0 ? static_cast<std::uint64_t>(value) : 0;
        }
        if (it->is_string()) {
            try { return static_cast<std::uint64_t>(std::stoull(it->get<std::string>())); }
            catch (...) { continue; }
        }
    }
    return fallback;
}

std::vector<std::string> first_string_array(
    const json& entry,
    std::initializer_list<const char*> keys) {
    for (const char* key : keys) {
        auto it = entry.find(key);
        if (it == entry.end()) continue;
        if (it->is_string()) return {it->get<std::string>()};
        if (!it->is_array()) continue;
        std::vector<std::string> values;
        for (const auto& value : *it) {
            if (value.is_string()) values.push_back(value.get<std::string>());
        }
        return values;
    }
    return {};
}

bool contains_gguf(const std::string& value) {
    return lower_copy(value).find("gguf") != std::string::npos;
}

std::string compact_search_text(const std::string& value) {
    std::string compact;
    compact.reserve(value.size());
    for (unsigned char c : value) {
        if (std::isalnum(c)) compact.push_back(static_cast<char>(std::tolower(c)));
    }
    return compact;
}

std::int64_t registry_search_rank(const std::string& query,
                                  const RegistrySearchResult& model) {
    const std::string query_lower = lower_copy(query);
    const std::string query_compact = compact_search_text(query);
    const std::string id_lower = lower_copy(model.repo_id);
    const auto slash = id_lower.find_last_of('/');
    const std::string name_lower = slash == std::string::npos
        ? id_lower : id_lower.substr(slash + 1);
    const std::string id_compact = compact_search_text(id_lower);
    const std::string name_compact = compact_search_text(name_lower);

    std::int64_t score = 0;
    if (name_lower == query_lower || name_compact == query_compact) {
        score += 100000;
    } else if (name_lower.rfind(query_lower, 0) == 0 ||
               name_compact.rfind(query_compact, 0) == 0) {
        score += 70000;
    } else if (name_lower.find(query_lower) != std::string::npos ||
               name_compact.find(query_compact) != std::string::npos) {
        score += 50000;
    } else if (id_lower.find(query_lower) != std::string::npos ||
               id_compact.find(query_compact) != std::string::npos) {
        score += 35000;
    }

    if (model.has_gguf) score += 12000;
    score += static_cast<std::int64_t>(std::min<std::uint64_t>(model.downloads, 1000));
    return score;
}

bool has_gguf_metadata(const std::string& repo_id,
                       const std::vector<std::string>& tags,
                       const json& metadata) {
    if (contains_gguf(repo_id)) return true;
    if (std::any_of(tags.begin(), tags.end(), contains_gguf)) return true;
    for (const char* key : {"model_type", "ModelType", "format", "Format"}) {
        const std::string value = first_string(metadata, {key});
        if (!value.empty() && contains_gguf(value)) return true;
    }
    return false;
}

bool task_in(const std::string& task, std::initializer_list<const char*> tasks) {
    return std::any_of(tasks.begin(), tasks.end(),
                       [&task](const char* candidate) { return task == candidate; });
}

// ModelScope spells some tasks its own way (`text-to-image-synthesis`,
// `auto-speech-recognition`), so the narrow kinds accept both spellings.
bool excluded_generation_task(const std::string& task, RegistrySearchKind kind) {
    if (task.empty()) return false;
    const std::string normalized = lower_copy(task);
    switch (kind) {
    case RegistrySearchKind::Llm:
        return task_in(normalized, {
            "automatic-speech-recognition", "text-to-speech", "audio-text-to-text",
            "text-to-audio", "audio-to-audio", "voice-activity-detection",
            "text-to-image", "image-to-image", "image-to-video", "image-to-3d",
            "image-text-to-image", "image-text-to-video", "unconditional-image-generation",
            "image-segmentation", "object-detection", "depth-estimation", "mask-generation",
            "zero-shot-object-detection", "text-to-video", "text-to-3d", "video-to-video",
        });
    case RegistrySearchKind::Image:
        return !task_in(normalized, {
            "text-to-image", "image-to-image", "image-text-to-image",
            "unconditional-image-generation", "text-to-image-synthesis",
        });
    case RegistrySearchKind::Transcription:
        return !task_in(normalized, {"automatic-speech-recognition", "auto-speech-recognition"});
    case RegistrySearchKind::Tts:
        return !task_in(normalized, {"text-to-speech"});
    case RegistrySearchKind::All:
        return false;
    }
    return false;
}

// Hugging Face takes a single `pipeline_tag`, so a narrow kind costs the same
// one request as an unfiltered search.
const char* huggingface_pipeline_facet(RegistrySearchKind kind) {
    switch (kind) {
    case RegistrySearchKind::Image: return "text-to-image";
    case RegistrySearchKind::Transcription: return "automatic-speech-recognition";
    case RegistrySearchKind::Tts: return "text-to-speech";
    case RegistrySearchKind::Llm:
    case RegistrySearchKind::All: return nullptr;
    }
    return nullptr;
}

int retry_after_seconds(const std::map<std::string, std::string>& headers) {
    const auto it = headers.find("retry-after");
    if (it == headers.end()) return 0;
    try {
        const long seconds = std::stol(it->second);
        return seconds > 0 ? static_cast<int>(std::min<long>(seconds, 24 * 60 * 60)) : 0;
    } catch (const std::exception&) {
        // An HTTP-date is legal too; the cache then applies its own default.
        return 0;
    }
}

const json* registry_search_items(const json& body) {
    const json* payload = &body;
    if (body.is_object()) {
        if (auto it = body.find("data"); it != body.end()) payload = &*it;
        else if (auto it = body.find("Data"); it != body.end()) payload = &*it;
    }
    if (payload->is_array()) return payload;
    if (!payload->is_object()) return nullptr;
    for (const char* key : {"models", "Models", "items", "Items", "results", "Results", "list", "List"}) {
        auto it = payload->find(key);
        if (it != payload->end() && it->is_array()) return &*it;
    }
    return nullptr;
}

std::uint64_t registry_search_total(const json& body, std::uint64_t fallback) {
    if (!body.is_object()) return fallback;
    std::uint64_t total = first_uint64(body, {"total_count", "TotalCount", "total", "Total"}, fallback);
    if (auto it = body.find("data"); it != body.end() && it->is_object()) {
        total = first_uint64(*it, {"total_count", "TotalCount", "total", "Total"}, total);
    } else if (auto it = body.find("Data"); it != body.end() && it->is_object()) {
        total = first_uint64(*it, {"total_count", "TotalCount", "total", "Total"}, total);
    }
    return total;
}

std::string registry_search_status_message(RegistryId source,
                                           int status_code,
                                           const std::string& response_body) {
    std::string message;
    const json body = json::parse(response_body, nullptr, false);
    if (body.is_object()) {
        if (auto it = body.find("error"); it != body.end()) {
            if (it->is_string()) message = it->get<std::string>();
            else if (it->is_object()) {
                message = first_string(*it, {"message", "Message", "detail", "Detail"});
            }
        }
        if (message.empty()) {
            message = first_string(body, {"message", "Message", "detail", "Detail"});
        }
    }

    std::string result = remote_registry_display_name(source) +
        " search returned HTTP " + std::to_string(status_code);
    if (!message.empty()) result += ": " + message;
    return result;
}

bool is_modelscope_not_found_or_access_error(const std::string& code_text,
                                              const std::string& message) {
    const std::string code = lower_copy(code_text);
    if (code == "401" || code == "403" || code == "404" ||
        code == "e3001" || code == "e3002" || code == "e3020") {
        return true;
    }

    const std::string normalized_message = lower_copy(message);
    for (const char* marker : {
             "not found",
             "does not exist",
             "not exist",
             "permission denied",
             "access denied",
             "not accessible",
             "unauthorized",
             "authentication failed",
         }) {
        if (normalized_message.find(marker) != std::string::npos) {
            return true;
        }
    }

    return false;
}

void ensure_modelscope_success(const json& body, const std::string& repo_id) {
    if (!body.is_object()) return;

    bool failed = false;
    std::string code_text;
    const json* code_value = nullptr;
    if (auto it = body.find("Code"); it != body.end()) code_value = &*it;
    else if (auto it = body.find("code"); it != body.end()) code_value = &*it;
    if (code_value) {
        if (code_value->is_number_integer()) {
            const auto code = code_value->get<long long>();
            failed = code != 0 && code != 200;
            code_text = std::to_string(code);
        } else if (code_value->is_string()) {
            code_text = code_value->get<std::string>();
            const std::string normalized = lower_copy(code_text);
            failed = normalized != "0" && normalized != "200" &&
                     normalized != "ok" && normalized != "success";
        }
    }
    const json* success_value = nullptr;
    if (auto it = body.find("Success"); it != body.end()) success_value = &*it;
    else if (auto it = body.find("success"); it != body.end()) success_value = &*it;
    if (success_value && success_value->is_boolean()) {
        failed = failed || !success_value->get<bool>();
    }
    if (!failed) return;

    std::string message = first_string(body, {"Message", "message", "Msg", "msg"});
    if (message.empty()) {
        message = "ModelScope API rejected the request";
    }

    std::string detail = message;
    if (!code_text.empty()) {
        detail += " (code " + code_text + ")";
    }

    if (is_modelscope_not_found_or_access_error(code_text, message)) {
        throw RegistryNotFoundError(
            "ModelScope repository not found or not accessible: " +
            repo_id + " (" + detail + ")");
    }

    throw std::runtime_error(detail + " for " + repo_id);
}

class HuggingFaceRegistry final : public ModelRegistry {
public:
    RegistryId source() const override {
        return models::huggingface_descriptor().id;
    }

    std::string default_revision() const override { return "main"; }

    std::map<std::string, std::string> auth_headers() const override {
        std::map<std::string, std::string> headers;
        const std::string token = huggingface_token();
        if (!token.empty()) headers["Authorization"] = "Bearer " + token;
        return headers;
    }

    RegistryRepository fetch_repository(const std::string& repo_id,
                                        const std::string& requested_revision) const override {
        const std::string revision = requested_revision.empty() ? default_revision() : requested_revision;
        std::string endpoint = trim_trailing_slash(env_string("HF_ENDPOINT"));
        if (endpoint.empty()) endpoint = models::huggingface_descriptor().endpoint_default;

        std::string url = huggingface_repository_api_url(
            endpoint,
            repo_id,
            !requested_revision.empty() && revision != "main" ? revision : "");
        url += "?blobs=true";

        const auto response = HttpClient::get(url, auth_headers());
        if (response.status_code == 404 || response.status_code == 401 || response.status_code == 403) {
            throw RegistryNotFoundError("Hugging Face repository not found or not accessible: " + repo_id);
        }
        if (response.status_code == 429 || response.status_code >= 500) {
            // HttpClient::get() does not surface response headers, so this is
            // our own default rather than the upstream Retry-After value.
            throw RegistryRateLimitError(response.status_code, 30,
                                         "Hugging Face API returned status " +
                                         std::to_string(response.status_code) +
                                         " for " + repo_id);
        }
        if (response.status_code != 200) {
            throw std::runtime_error("Hugging Face API returned status " +
                                     std::to_string(response.status_code) +
                                     " for " + repo_id);
        }

        json metadata = JsonUtils::parse(response.body);
        if (!metadata.contains("siblings") || !metadata["siblings"].is_array()) {
            throw std::runtime_error("Hugging Face response for " + repo_id +
                                     " is missing the siblings array");
        }

        RegistryRepository result;
        result.repo_id = repo_id;
        result.revision = revision;
        result.raw_metadata = metadata;
        result.snapshot_id = metadata.value("sha", std::string());
        if (result.snapshot_id.empty()) result.snapshot_id = revision;
        // Resolve downloads against the immutable commit whenever HF provides it.
        result.revision = result.snapshot_id;

        for (const auto& sibling : metadata["siblings"]) {
            if (!sibling.is_object()) continue;
            RegistryFile file;
            file.path = first_string(sibling, {"rfilename", "path", "name"});
            if (file.path.empty()) continue;
            file.size = json_size(sibling);
            if (sibling.contains("lfs") && sibling["lfs"].is_object()) {
                file.hash = first_string(sibling["lfs"], {"oid", "sha256"});
                if (!file.hash.empty()) file.hash_algorithm = "sha256";
                if (file.size == 0) file.size = json_size(sibling["lfs"]);
            }
            if (file.hash.empty()) {
                file.hash = first_string(sibling, {"blobId", "oid"});
                if (!file.hash.empty()) file.hash_algorithm = "git-sha1";
            }
            result.files.push_back(std::move(file));
        }
        return result;
    }

    std::string resolve_file_url(const std::string& repo_id,
                                 const std::string& revision,
                                 const std::string& file_path) const override {
        std::string endpoint = trim_trailing_slash(env_string("HF_ENDPOINT"));
        if (endpoint.empty()) endpoint = models::huggingface_descriptor().endpoint_default;
        return endpoint + "/" + percent_encode(repo_id, true) + "/resolve/" +
               percent_encode(revision.empty() ? default_revision() : revision, true) + "/" +
               percent_encode(file_path, true);
    }
};

class ModelScopeRegistry final : public ModelRegistry {
public:
    RegistryId source() const override {
        return models::modelscope_descriptor().id;
    }

    std::string default_revision() const override { return "master"; }

    std::map<std::string, std::string> auth_headers() const override {
        std::map<std::string, std::string> headers;
        std::string token = env_string("MODELSCOPE_API_TOKEN");
        if (token.empty()) token = env_string("MODELSCOPE_ACCESS_TOKEN");
        if (!token.empty()) {
            headers["Authorization"] = "Bearer " + token;
            // Legacy ModelScope endpoints historically authenticate private repos
            // with this session cookie. Sending both is accepted by current APIs.
            headers["Cookie"] = "m_session_id=" + token;
        }
        return headers;
    }

    RegistryRepository fetch_repository(const std::string& repo_id,
                                        const std::string& requested_revision) const override {
        const std::string revision = requested_revision.empty() ? default_revision() : requested_revision;
        const std::string endpoint = base_endpoint();
        const std::string url = endpoint + "/api/v1/models/" +
            percent_encode(repo_id, true) + "/repo/files?Revision=" +
            percent_encode(revision) + "&Recursive=True";

        const auto response = HttpClient::get(url, auth_headers());
        if (response.status_code == 404 || response.status_code == 401 || response.status_code == 403) {
            throw RegistryNotFoundError("ModelScope repository not found or not accessible: " + repo_id);
        }
        if (response.status_code != 200) {
            throw std::runtime_error("ModelScope API returned status " +
                                     std::to_string(response.status_code) +
                                     " for " + repo_id);
        }

        json body = JsonUtils::parse(response.body);
        ensure_modelscope_success(body, repo_id);
        json files_json;
        if (body.is_array()) {
            files_json = body;
        } else if (body.is_object()) {
            json data = body.contains("Data") ? body["Data"] : body;
            if (data.is_array()) {
                files_json = data;
            } else if (data.is_object()) {
                if (data.contains("Files")) files_json = data["Files"];
                else if (data.contains("files")) files_json = data["files"];
            }
        }
        if (!files_json.is_array()) {
            throw std::runtime_error("ModelScope response for " + repo_id +
                                     " does not contain a file list");
        }

        RegistryRepository result;
        result.repo_id = repo_id;
        result.revision = revision;
        result.raw_metadata = body;
        for (const auto& entry : files_json) {
            if (!entry.is_object()) continue;
            RegistryFile file;
            file.path = first_string(entry, {"Path", "path", "Name", "name"});
            if (file.path.empty()) continue;
            const std::string type = lower_copy(first_string(entry, {"Type", "type"}));
            file.directory = type == "tree" || type == "dir" || type == "directory";
            file.size = json_size(entry);
            file.hash = first_string(entry, {"Sha256", "sha256", "SHA256"});
            if (!file.hash.empty()) file.hash_algorithm = "sha256";
            result.files.push_back(std::move(file));
        }
        result.snapshot_id = registry_tree_snapshot_id(source(), revision, result.files);
        return result;
    }

    std::string resolve_file_url(const std::string& repo_id,
                                 const std::string& revision,
                                 const std::string& file_path) const override {
        return base_endpoint() + "/api/v1/models/" + percent_encode(repo_id, true) +
               "/repo?Revision=" + percent_encode(
                   revision.empty() ? default_revision() : revision) +
               "&FilePath=" + percent_encode(file_path);
    }

private:
    static std::string base_endpoint() {
        std::string endpoint = trim_trailing_slash(env_string("MODELSCOPE_ENDPOINT"));
        if (endpoint.empty()) endpoint = kModelScopeEndpoint;
        return endpoint;
    }
};

}  // namespace

RegistrySearchResult normalize_registry_search_result(
    RegistryId source,
    const nlohmann::json& metadata) {
    RegistrySearchResult result;
    result.source = source;
    if (!metadata.is_object()) return result;

    result.repo_id = first_string(metadata, {
        "id", "Id", "repo_id", "repoId", "model_id", "modelId"
    });
    if (result.repo_id.empty()) {
        const std::string path = first_string(metadata, {"Path", "path"});
        if (path.find('/') != std::string::npos) {
            result.repo_id = path;
        } else {
            const std::string owner = first_string(metadata, {
                "owner", "Owner", "namespace", "Namespace", "Path", "path"
            });
            const std::string name = first_string(metadata, {
                "name", "Name", "repo_name", "repoName", "model_name", "modelName"
            });
            if (!owner.empty() && !name.empty()) result.repo_id = owner + "/" + name;
        }
    }

    result.display_name = first_string(metadata, {
        "display_name", "displayName", "ChineseName", "name", "Name"
    });
    if (result.display_name.empty()) {
        const auto slash = result.repo_id.find('/');
        result.display_name = slash == std::string::npos
            ? result.repo_id : result.repo_id.substr(slash + 1);
    }
    result.description = first_string(metadata, {
        "description", "Description", "summary", "Summary"
    });
    result.task = first_string(metadata, {
        "pipeline_tag", "pipelineTag", "task", "Task"
    });
    if (result.task.empty()) {
        const auto tasks = first_string_array(metadata, {"tasks", "Tasks"});
        if (!tasks.empty()) result.task = tasks.front();
    }
    result.tags = first_string_array(metadata, {
        "tags", "Tags", "custom_tags", "customTags"
    });
    if (result.task.empty()) {
        for (const auto& tag : result.tags) {
            const std::string normalized_tag = lower_copy(tag);
            if (normalized_tag.rfind("task:", 0) == 0 && tag.size() > 5) {
                result.task = tag.substr(5);
                break;
            }
        }
    }
    result.downloads = first_uint64(metadata, {
        "downloads", "Downloads", "download_count", "downloadCount", "DownloadCount"
    });
    result.likes = first_uint64(metadata, {
        "likes", "Likes", "like_count", "likeCount", "LikeCount"
    });
    result.has_gguf = has_gguf_metadata(result.repo_id, result.tags, metadata);
    return result;
}

RegistrySearchResponse normalize_registry_search_response(
    RegistryId source,
    const nlohmann::json& body,
    std::size_t limit,
    RegistrySearchKind kind) {
    limit = std::clamp<std::size_t>(limit, 1, 50);
    if (source == models::modelscope_descriptor().id) {
        ensure_modelscope_success(body, "model search");
    }

    const json* items = registry_search_items(body);
    if (!items) {
        throw std::runtime_error(
            remote_registry_display_name(source) + " search response is missing a model list");
    }

    RegistrySearchResponse result;
    result.total = registry_search_total(body, items->size());
    result.results.reserve(std::min<std::size_t>(items->size(), limit));
    for (const auto& item : *items) {
        RegistrySearchResult normalized = normalize_registry_search_result(source, item);
        if (normalized.repo_id.empty() || registry_task_is_excluded(normalized.task, kind)) continue;
        // Provider list metadata is only a hint here. The request-specific
        // format filter is applied by search_registry_models below, while
        // /pull/variants remains the authoritative file compatibility check.
        result.results.push_back(std::move(normalized));
        if (result.results.size() >= limit) break;
    }
    return result;
}

bool registry_task_is_excluded(const std::string& task, RegistrySearchKind kind) {
    return excluded_generation_task(task, kind);
}

std::optional<RegistrySearchKind> parse_registry_search_kind(const std::string& name) {
    for (const auto kind : {RegistrySearchKind::Llm, RegistrySearchKind::Image,
                            RegistrySearchKind::Transcription, RegistrySearchKind::Tts,
                            RegistrySearchKind::All}) {
        if (name == registry_search_kind_name(kind)) return kind;
    }
    return std::nullopt;
}

const char* registry_search_kind_name(RegistrySearchKind kind) {
    switch (kind) {
    case RegistrySearchKind::Llm: return "llm";
    case RegistrySearchKind::Image: return "image";
    case RegistrySearchKind::Transcription: return "transcription";
    case RegistrySearchKind::Tts: return "tts";
    case RegistrySearchKind::All: return "all";
    }
    return "llm";
}

bool is_official_huggingface_endpoint(const std::string& endpoint) {
    return trim_trailing_slash(endpoint) == models::huggingface_descriptor().endpoint_default;
}

std::string huggingface_repository_api_url(
    const std::string& endpoint,
    const std::string& repo_id,
    const std::string& revision) {
    std::string url = trim_trailing_slash(endpoint) +
                      "/api/models/" + percent_encode(repo_id, true);
    if (!revision.empty()) {
        url += "/revision/" + percent_encode(revision, true);
    }
    return url;
}

std::optional<json> parse_huggingface_compatibility_response(
    int status_code,
    const std::string& body,
    bool metadata_required) {
    if (status_code != 200) {
        const bool mirror_does_not_support_metadata =
            !metadata_required &&
            (status_code == 400 || status_code == 404 ||
             status_code == 405 || status_code == 422);
        if (mirror_does_not_support_metadata) {
            return std::nullopt;
        }
        throw std::runtime_error(
            "Hugging Face compatibility metadata returned status " +
            std::to_string(status_code));
    }
    try {
        json metadata = JsonUtils::parse(body);
        if (metadata_required &&
            (!metadata.is_object() || !metadata.contains("gguf") ||
             !metadata["gguf"].is_object())) {
            throw std::runtime_error(
                "Hugging Face compatibility response is missing GGUF metadata");
        }
        return metadata;
    } catch (const std::exception&) {
        if (metadata_required) throw;
        return std::nullopt;
    }
}

std::optional<json> fetch_huggingface_compatibility_metadata(
    const std::string& repo_id,
    const std::string& revision) {
    std::string endpoint = trim_trailing_slash(env_string("HF_ENDPOINT"));
    if (endpoint.empty()) endpoint = models::huggingface_descriptor().endpoint_default;
    const std::string url = huggingface_repository_api_url(
        endpoint, repo_id, revision) +
        "?expand%5B%5D=gguf&expand%5B%5D=pipeline_tag";
    const auto response = HttpClient::get(
        url, model_registry(models::huggingface_descriptor().id).auth_headers());
    return parse_huggingface_compatibility_response(
        response.status_code,
        response.body,
        is_official_huggingface_endpoint(endpoint));
}

bool probe_model_registry(RegistryId source, long timeout_seconds,
                          const utils::CancelToken& cancel) {
    const bool huggingface = source == models::huggingface_descriptor().id;
    std::string endpoint = trim_trailing_slash(env_string(
        huggingface ? "HF_ENDPOINT" : "MODELSCOPE_ENDPOINT"));
    if (endpoint.empty()) {
        endpoint = huggingface ? models::huggingface_descriptor().endpoint_default
                               : kModelScopeEndpoint;
    }
    const std::string path = huggingface ? "/api/models?limit=1"
        : "/openapi/v1/models?page_number=1&page_size=1&sort=downloads";
    try {
        const auto response = HttpClient::get(endpoint + path,
            model_registry(source).auth_headers(), timeout_seconds,
            utils::HttpSecurityPolicy::ExternalHttpsOnly, 64 * 1024, cancel);
        if (response.status_code != 200) return false;
        const auto body = JsonUtils::parse(response.body);
        if (huggingface) return body.is_array();
        normalize_registry_search_response(source, body, 1);
        return true;
    } catch (const std::exception&) {
        return false;
    }
}

RegistrySearchResponse search_registry_models(RegistryId source,
                                              const std::string& query,
                                              std::size_t limit,
                                              RegistrySearchFormat format,
                                              RegistrySearchKind kind) {
    if (query.empty()) throw std::invalid_argument("Search query must not be empty");
    limit = std::clamp<std::size_t>(limit, 1, 50);
    const bool gguf_only = format == RegistrySearchFormat::Gguf;
    if (format == RegistrySearchFormat::Loom && source != models::huggingface_descriptor().id) {
        throw std::invalid_argument("Loom bundles are searched on Hugging Face only");
    }

    struct SearchRequest {
        std::string url;
        bool gguf_hint = false;
        bool optional = false;
    };

    std::string endpoint;
    std::vector<SearchRequest> requests;
    if (source == models::huggingface_descriptor().id) {
        endpoint = trim_trailing_slash(env_string("HF_ENDPOINT"));
        if (endpoint.empty()) endpoint = models::huggingface_descriptor().endpoint_default;
        std::string url = endpoint + "/api/models?search=" + percent_encode(query) +
                          "&sort=downloads&direction=-1&limit=" + std::to_string(limit);
        if (gguf_only) url += "&filter=gguf";
        if (format == RegistrySearchFormat::Loom) url += "&filter=loom-serve";
        if (const char* facet = huggingface_pipeline_facet(kind)) {
            url += "&pipeline_tag=" + percent_encode(facet);
        }
        requests.push_back({std::move(url), gguf_only, false});
    } else {
        endpoint = trim_trailing_slash(env_string("MODELSCOPE_ENDPOINT"));
        if (endpoint.empty()) endpoint = kModelScopeEndpoint;

        // ModelScope tokenizes version-like names broadly (Qwen3.6 may match
        // Qwen3-0.6B). Ask for a moderately larger candidate page and rank it
        // locally before the renderer performs the authoritative file-tree
        // check through /pull/variants.
        const std::size_t candidate_page_size = std::min<std::size_t>(
            50, std::max<std::size_t>(24, limit * 2));
        const std::string base = endpoint +
            "/openapi/v1/models?sort=downloads&page_number=1&page_size=" +
            std::to_string(candidate_page_size);

        if (gguf_only) {
            // Start with the explicit GGUF query. The library facet is only a
            // fallback when that first response does not provide enough
            // candidates; older code always made both calls and also issued a
            // third unfiltered request, adding avoidable latency.
            requests.push_back({
                base + "&search=" + percent_encode(query + " GGUF"),
                true,
                false,
            });
            requests.push_back({
                base + "&search=" + percent_encode(query) + "&filter.library=gguf",
                true,
                true,
            });
        } else {
            requests.push_back({base + "&search=" + percent_encode(query), false, false});
        }
    }

    RegistrySearchResponse merged;
    for (const auto& request : requests) {
        if (source == models::modelscope_descriptor().id && gguf_only && request.optional) {
            const std::size_t confirmed = static_cast<std::size_t>(std::count_if(
                merged.results.begin(), merged.results.end(),
                [](const RegistrySearchResult& model) { return model.has_gguf; }));
            if (confirmed >= std::min<std::size_t>(limit, 8)) break;
        }

        const auto response = HttpClient::get(
            request.url, model_registry(source).auth_headers());
        if (response.status_code != 200) {
            if (request.optional && !merged.results.empty()) continue;
            throw RegistrySearchError(
                response.status_code,
                registry_search_status_message(source, response.status_code, response.body),
                retry_after_seconds(response.headers));
        }

        RegistrySearchResponse page;
        try {
            page = normalize_registry_search_response(
                source, JsonUtils::parse(response.body), 50, kind);
        } catch (...) {
            if (request.optional && !merged.results.empty()) continue;
            throw;
        }
        merged.total = std::max(merged.total, page.total);
        for (auto& model : page.results) {
            // An explicit GGUF query or provider library facet is a useful
            // ranking hint but not proof; /pull/variants remains the only
            // compatibility authority.
            if (request.gguf_hint) model.has_gguf = true;

            const bool duplicate = std::any_of(
                merged.results.begin(), merged.results.end(),
                [&model](const RegistrySearchResult& existing) {
                    return existing.source == model.source &&
                           existing.repo_id == model.repo_id;
                });
            if (!duplicate) merged.results.push_back(std::move(model));
        }
    }

    std::stable_sort(
        merged.results.begin(), merged.results.end(),
        [&query](const RegistrySearchResult& lhs,
                 const RegistrySearchResult& rhs) {
            const auto lhs_rank = registry_search_rank(query, lhs);
            const auto rhs_rank = registry_search_rank(query, rhs);
            if (lhs_rank != rhs_rank) return lhs_rank > rhs_rank;
            if (lhs.downloads != rhs.downloads) return lhs.downloads > rhs.downloads;
            return lhs.repo_id < rhs.repo_id;
        });
    if (merged.results.size() > limit) merged.results.resize(limit);
    return merged;
}

// Everything reaching this point has already resolved its spelling, so an id
// with no descriptor is a caller that invented one.
const models::RegistryDescriptor& require_descriptor(const RegistryId& id) {
    const models::RegistryDescriptor* descriptor = models::descriptor_for(id);
    if (descriptor == nullptr) {
        throw std::invalid_argument("Unsupported model source '" + id.str() + "'");
    }
    return *descriptor;
}

RegistryId parse_remote_registry_source(const std::string& source) {
    const auto id = models::registry_id_from(source);
    if (id == models::huggingface_descriptor().id) {
        return models::huggingface_descriptor().id;
    }
    if (id == models::modelscope_descriptor().id) {
        return models::modelscope_descriptor().id;
    }
    throw std::invalid_argument("Unsupported model source '" + source +
                                "' (expected 'huggingface' or 'modelscope')");
}

std::string remote_registry_source_name(RegistryId source) {
    return require_descriptor(source).id.str();
}

std::string registry_source_of(const ModelInfo& info) {
    return remote_registry_source_name(parse_remote_registry_source(info.registry_source));
}

std::string remote_registry_display_name(RegistryId source) {
    return require_descriptor(source).display_name;
}

std::string remote_registry_scheme_prefix(RegistryId source) {
    return require_descriptor(source).scheme_prefix;
}

bool is_local_origin(const std::string& source) {
    static const std::vector<std::string> kTokens = {
        local_origin::upload, local_origin::path, local_origin::extra_models_dir};
    return std::find(kTokens.begin(), kTokens.end(), source) != kTokens.end();
}

const std::vector<std::string>& local_origin_tokens() {
    static const std::vector<std::string> kTokens = {
        local_origin::upload, local_origin::path, local_origin::extra_models_dir};
    return kTokens;
}

bool is_remote_registry_source(const std::string& source) {
    // Unlike parse, which reads an absent source as the default host, this asks
    // whether the caller named one.
    return !source.empty() && models::registry_id_from(source).has_value();
}

bool detect_registry_url(const std::string& value,
                         RegistryId& out_source,
                         std::string& out_repo_id) {
    static const std::initializer_list<std::pair<const char*, RegistryId>> prefixes = {
        {"https://huggingface.co/", models::huggingface_descriptor().id},
        {"http://huggingface.co/", models::huggingface_descriptor().id},
        {"https://modelscope.cn/models/", models::modelscope_descriptor().id},
        {"https://www.modelscope.cn/models/", models::modelscope_descriptor().id},
        {"http://modelscope.cn/models/", models::modelscope_descriptor().id},
        {"http://www.modelscope.cn/models/", models::modelscope_descriptor().id},
        {"https://modelscope.ai/models/", models::modelscope_descriptor().id},
        {"https://www.modelscope.ai/models/", models::modelscope_descriptor().id},
    };
    for (const auto& [prefix, source] : prefixes) {
        const std::string prefix_str(prefix);
        if (value.rfind(prefix_str, 0) != 0) continue;
        out_source = source;
        out_repo_id = first_two_path_segments(
            strip_query_fragment(value.substr(prefix_str.size())));
        return true;
    }
    return false;
}

bool checkpoint_looks_like_repo_id(const std::string& checkpoint) {
    // A rooted path, such as /models/r.gguf, is a file, never owner/repo.
    if (!checkpoint.empty() && (checkpoint.front() == '/' || checkpoint.front() == '\\')) {
        return false;
    }
    // Registry repo ids never contain ':', so the portion before the first ':'
    // is the repo. An owner/repo id carries a '/'; FLM tags (`gemma3:4b`) do not.
    const size_t colon = checkpoint.find(':');
    const std::string repo =
        colon == std::string::npos ? checkpoint : checkpoint.substr(0, colon);
    return repo.find('/') != std::string::npos;
}

namespace {

// `hf://org/repo:file` names its host the way a URL does, but keeps its variant.
// The download path splits a checkpoint at its first ':', so the scheme must go.
bool detect_registry_scheme(const std::string& value, RegistryId& out_source,
                            std::string& out_checkpoint) {
    for (const auto& descriptor : models::all_registry_descriptors()) {
        if (descriptor.scheme_prefix.empty()) continue;
        const std::string prefix = descriptor.scheme_prefix + "://";
        if (value.rfind(prefix, 0) != 0) continue;
        out_source = descriptor.id;
        out_checkpoint = value.substr(prefix.size());
        return true;
    }
    return false;
}

// Returns the caller's explicitly named remote registry, if any. Non-registry
// `source` values (local_upload/local_path/…) are ignored so only genuine
// registry provenance participates in provider-URL conflict checks.
std::optional<RegistryId> explicit_registry_source(const json& request_json) {
    if (request_json.contains("registry_source") &&
        request_json["registry_source"].is_string()) {
        return parse_remote_registry_source(
            request_json["registry_source"].get<std::string>());
    }
    if (request_json.contains("source") && request_json["source"].is_string()) {
        const std::string source = request_json["source"].get<std::string>();
        if (is_remote_registry_source(source)) {
            return parse_remote_registry_source(source);
        }
    }
    return std::nullopt;
}

}  // namespace

void apply_default_pull_source(json& request_json, const std::string& default_source) {
    apply_default_pull_source(request_json, [&default_source] { return default_source; });
}

void apply_default_pull_source(json& request_json,
                               const std::function<std::string()>& default_source) {
    if (request_json.value("local_import", false)) return;

    // Explicit source fields must be strings when present; reject non-string
    // values (e.g. `source: 123`) up front so a provider URL cannot later hide
    // them by overwriting with the URL's registry. A JSON null is treated as
    // absent so it falls back to the configured default like an omitted field.
    for (const char* field : {"source", "registry_source"}) {
        if (!request_json.contains(field)) continue;
        if (request_json[field].is_null()) {
            request_json.erase(field);
        } else if (!request_json[field].is_string()) {
            throw std::invalid_argument(std::string("'") + field +
                                        "' must be a string");
        }
    }

    // Validate explicit registry source values before any URL normalization
    // so that invalid values (like "nexus" with an HF URL) are rejected up
    // front rather than silently overwritten by a provider URL.
    if (request_json.contains("registry_source") &&
        request_json["registry_source"].is_string()) {
        (void)parse_remote_registry_source(
            request_json["registry_source"].get<std::string>());
    }
    if (request_json.contains("source") && request_json["source"].is_string()) {
        const auto& src = request_json["source"].get<std::string>();
        if (!is_remote_registry_source(src) && !is_local_origin(src)) {
            throw std::invalid_argument(
                "Unsupported model source '" + src +
                "' (expected remote registry or local import type)");
        }
    }

    // Follow the ModelManager precedence: multi-component bodies carry every
    // checkpoint under `checkpoints` (primary in `main`); single-checkpoint
    // bodies use `checkpoint`. When `checkpoints` is present it is authoritative,
    // even if a stray top-level `checkpoint` also exists.
    std::vector<std::string*> checkpoint_slots;
    std::string* primary_slot = nullptr;
    if (request_json.contains("checkpoints") &&
        request_json["checkpoints"].is_object()) {
        for (auto& [role, value] : request_json["checkpoints"].items()) {
            if (!value.is_string()) continue;
            std::string* slot = value.get_ptr<std::string*>();
            checkpoint_slots.push_back(slot);
            if (role == "main") primary_slot = slot;
        }
    } else if (request_json.contains("checkpoint") &&
               request_json["checkpoint"].is_string()) {
        primary_slot = request_json["checkpoint"].get_ptr<std::string*>();
        checkpoint_slots.push_back(primary_slot);
    }
    if (primary_slot == nullptr || primary_slot->empty()) return;

    std::optional<RegistryId> explicit_source =
        explicit_registry_source(request_json);

    // A provider URL is authoritative for its registry. Normalize every
    // registry-backed checkpoint to owner/repo, enforce a single registry across
    // the whole model, and reject a URL that contradicts an explicit source.
    std::optional<RegistryId> url_source;
    for (std::string* slot : checkpoint_slots) {
        RegistryId detected;
        std::string repo_id;
        if (!detect_registry_url(*slot, detected, repo_id) &&
            !detect_registry_scheme(*slot, detected, repo_id)) {
            continue;
        }
        *slot = repo_id;
        if (url_source && *url_source != detected) {
            throw std::invalid_argument(
                "All checkpoints in one model must use the same remote registry");
        }
        url_source = detected;
        if (explicit_source && *explicit_source != detected) {
            throw std::invalid_argument(
                "checkpoint URL uses " + remote_registry_source_name(detected) +
                " but source was set to " +
                remote_registry_source_name(*explicit_source));
        }
    }

    if (url_source && explicit_source && *explicit_source != *url_source) {
        throw std::invalid_argument(
            "checkpoint URL uses " + remote_registry_source_name(*url_source) +
            " but source was set to " +
            remote_registry_source_name(*explicit_source));
    }

    // If registry_source is set (and source is empty), validate against the
    // URL as well.
    if (url_source && !explicit_source &&
        request_json.contains("registry_source") &&
        request_json["registry_source"].is_string()) {
        RegistryId registry_parsed =
            parse_remote_registry_source(
                request_json["registry_source"].get<std::string>());
        if (*url_source != registry_parsed) {
            throw std::invalid_argument(
                "checkpoint URL uses " + remote_registry_source_name(*url_source) +
                " but registry_source was set to " +
                remote_registry_source_name(registry_parsed));
        }
    }

    if (url_source) {
        if (!explicit_source) {
            request_json["source"] = remote_registry_source_name(*url_source);
        }
        return;
    }

    if (explicit_source ||
        request_json.contains("source") || request_json.contains("registry_source")) {
        return;
    }

    // Self-managed backends own their checkpoints; those are not registry ids
    // even when they happen to contain a '/' (e.g. cloud model identifiers).
    const std::string recipe = request_json.value("recipe", "");
    if (recipe == "flm" || recipe == "cloud") return;

    if (!checkpoint_looks_like_repo_id(*primary_slot)) return;

    request_json["source"] = default_source();
}

std::string registry_tree_snapshot_id(RegistryId source,
                                      const std::string& revision,
                                      const std::vector<RegistryFile>& files) {
    return tree_snapshot_id(remote_registry_source_name(source), revision, files);
}

std::string registry_repo_cache_dir_name(const std::string& repo_id,
                                         RegistryId source) {
    std::string cache_dir_name = require_descriptor(source).cache_dir_prefix;
    for (char c : repo_id) {
        // Windows reads '\' as a separator too.
        cache_dir_name += (c == '/' || c == '\\') ? "--" : std::string(1, c);
    }
    return cache_dir_name;
}

const ModelRegistry& model_registry(RegistryId source) {
    static const HuggingFaceRegistry huggingface;
    static const ModelScopeRegistry modelscope;
    return source == models::modelscope_descriptor().id
        ? static_cast<const ModelRegistry&>(modelscope)
        : static_cast<const ModelRegistry&>(huggingface);
}

const ModelRegistry& model_registry(const std::string& source) {
    return model_registry(parse_remote_registry_source(source));
}

}  // namespace lemon
