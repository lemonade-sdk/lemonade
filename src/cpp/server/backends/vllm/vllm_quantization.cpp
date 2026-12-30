#include "lemon/backends/vllm/vllm_quantization.h"

#include <lemon/utils/aixlog.hpp>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <exception>
#include <fstream>
#include <optional>
#include <sstream>

namespace fs = std::filesystem;

namespace lemon {
namespace backends {
namespace {

std::optional<std::string> parse_quant_method(const std::string& body) {
    const auto config = nlohmann::json::parse(body, nullptr, false);
    if (!config.is_object()) return std::nullopt;
    const auto quant = config.find("quantization_config");
    if (quant != config.end() && quant->is_object()) {
        const auto method = quant->find("quant_method");
        if (method != quant->end() && method->is_string()) {
            return method->get<std::string>();
        }
    }
    // A valid config without quantization metadata is normal for FP16 models.
    return std::string();
}

std::optional<std::string> read_quant_method(const fs::path& snapshot) {
    if (snapshot.empty()) return std::nullopt;
    std::ifstream file(snapshot / "config.json");
    if (!file) return std::nullopt;
    std::stringstream body;
    body << file.rdbuf();
    return parse_quant_method(body.str());
}

bool is_cache_relative_revision(const std::string& revision) {
    if (revision.empty() || revision.find_first_of("\\:") != std::string::npos ||
        std::any_of(revision.begin(), revision.end(), [](unsigned char c) {
            return c < 0x20 || c == 0x7f;
        })) {
        return false;
    }
    const fs::path relative = fs::u8path(revision);
    if (relative.has_root_path()) return false;
    for (const auto& component : relative) {
        if (component.empty() || component == "." || component == "..") return false;
    }
    return true;
}

std::optional<std::string> read_revision_quant_method(const fs::path& repo_cache,
                                                     const std::string& revision) {
    if (repo_cache.empty() || !is_cache_relative_revision(revision)) return std::nullopt;
    if (auto method = read_quant_method(repo_cache / "snapshots" / fs::u8path(revision))) {
        return method;
    }
    std::ifstream ref(repo_cache / "refs" / fs::u8path(revision));
    std::string commit;
    if (!std::getline(ref, commit)) return std::nullopt;
    const auto first = commit.find_first_not_of(" \t\r\n");
    if (first == std::string::npos) return std::nullopt;
    commit = commit.substr(first, commit.find_last_not_of(" \t\r\n") - first + 1);
    if (!is_cache_relative_revision(commit) || commit.find('/') != std::string::npos) {
        return std::nullopt;
    }
    return read_quant_method(repo_cache / "snapshots" / fs::u8path(commit));
}

bool env_enabled(const char* name) {
    const char* value = std::getenv(name);
    if (value == nullptr) return false;
    std::string normalized(value);
    std::transform(normalized.begin(), normalized.end(), normalized.begin(),
                   [](unsigned char c) { return static_cast<char>(std::toupper(c)); });
    return normalized == "1" || normalized == "TRUE" || normalized == "YES" ||
           normalized == "ON";
}

} // namespace

std::string detect_vllm_quant_method(
    const fs::path& local_snapshot,
    const fs::path& repo_cache,
    bool offline,
    const std::function<std::string()>& fetch_config,
    const std::string& revision) {
    if (!revision.empty()) {
        // Other revisions may use different weights and quantization formats.
        if (auto method = read_revision_quant_method(repo_cache, revision)) return *method;
    } else {
        if (auto method = read_quant_method(local_snapshot)) return *method;

        if (!repo_cache.empty()) {
            std::error_code ec;
            fs::directory_iterator snapshots(repo_cache / "snapshots",
                                            fs::directory_options::skip_permission_denied, ec);
            for (fs::directory_iterator end; !ec && snapshots != end; snapshots.increment(ec)) {
                if (auto method = read_quant_method(snapshots->path())) return *method;
            }
        }
    }

    if (offline || env_enabled("LEMONADE_OFFLINE") || env_enabled("HF_HUB_OFFLINE") ||
        env_enabled("TRANSFORMERS_OFFLINE") || !fetch_config) {
        return "";
    }

    try {
        return parse_quant_method(fetch_config()).value_or("");
    } catch (const std::exception& e) {
        LOG(DEBUG, "vLLM") << "Could not fetch config.json; skipping quant detection: "
                           << e.what() << std::endl;
        return "";
    }
}

} // namespace backends
} // namespace lemon
