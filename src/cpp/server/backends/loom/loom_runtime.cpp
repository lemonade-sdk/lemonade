#include "lemon/backend_manager.h"
#include "lemon/backends/backend_source.h"
#include "lemon/backends/backend_utils.h"
#include "lemon/backends/loom/loom_bundle.h"
#include "lemon/runtime_config.h"
#include "lemon/server/download_manager.h"
#include "lemon/system_info.h"
#include "lemon/utils/github_api.h"
#include "lemon/utils/http_client.h"
#include "lemon/utils/path_utils.h"
#include "lemon/utils/process_manager.h"

#include <filesystem>
#include <fstream>
#include <iterator>
#include <set>
#include <sstream>

namespace lemon {
namespace {

using backends::BackendUtils;
using backends::loom::SdkPin;
namespace fs = std::filesystem;

const std::string kRepo = "ROCm/hrx-system";
const std::string kApi = "https://api.github.com/repos/" + kRepo;
#ifdef _WIN32
constexpr const char* kBinary = "loom-serve.exe";
bool platform_artifact(const std::string& name) {
    return name == "loom-sdk-wheel-windows-Release" || name == "loom-sdk-wheel-windows";
}
#else
constexpr const char* kBinary = "loom-serve";
bool platform_artifact(const std::string& name) {
    return name == "loom-sdk-wheel-linux-Release";
}
#endif

struct Artifact {
    std::string url;
    std::string sha256;
    std::set<std::string> wheel_hashes;
};

json metadata(const std::string& url, bool github) {
    const auto response = github ? utils::github_api::get(url) : utils::HttpClient::get(url);
    if (response.status_code != 200) {
        throw std::runtime_error("Loom SDK metadata returned HTTP " +
                                 std::to_string(response.status_code) + " for " + url);
    }
    return json::parse(response.body);
}

bool release_wheel(const std::string& filename, const std::string& version) {
    const std::string prefix = "hrx_loom-" + version + "-py3-none-";
    return filename.rfind(prefix, 0) == 0 && filename.size() > prefix.size() + 4 &&
           filename.compare(filename.size() - 4, 4, ".whl") == 0;
}

void require_wheel_hash(const SdkPin& sdk, const std::set<std::string>& hashes) {
    if (!sdk.wheel_sha256.empty() && !hashes.count(sdk.wheel_sha256)) {
        throw std::runtime_error("Loom SDK " + sdk.version + " does not match the package's wheel_sha256");
    }
}

Artifact resolve_artifact(const SdkPin& sdk, const std::string& wheel) {
    if (sdk.source == "ci") {
        const std::string url = kApi + "/actions/artifacts/" + sdk.artifact_id;
        const json artifact = metadata(url, true);
        const auto& run = artifact.at("workflow_run");
        if (artifact.at("expired") || !platform_artifact(artifact.at("name")) ||
            run.at("head_branch") != "main" || run.at("head_repository_id") != run.at("repository_id")) {
            throw std::runtime_error("Loom CI artifact " + sdk.artifact_id +
                                     " must be an unexpired upstream main wheel for this platform");
        }
        const json workflow = metadata(kApi + "/actions/runs/" + run.at("id").dump(), true);
        if (workflow.at("event") != "push" || workflow.at("path") != ".github/workflows/ci_iree.yml") {
            throw std::runtime_error("Untrusted build workflow for Loom CI artifact " + sdk.artifact_id);
        }
        return {url + "/zip", artifact.at("digest").get<std::string>(), {}};
    }

    const bool pypi = sdk.source == "pypi";
    const std::string tag = sdk.branch.empty() ? "v" + sdk.version : sdk.branch;
    const json release = pypi ? metadata("https://pypi.org/pypi/hrx-loom/" + sdk.version + "/json", false)
                              : metadata(kApi + "/releases/tags/" + tag, true);
    Artifact artifact;
    for (const auto& asset : release.at(pypi ? "urls" : "assets")) {
        const std::string name = asset.at(pypi ? "filename" : "name");
        if (!release_wheel(name, sdk.version)) continue;
        const std::string digest = pypi ? "sha256:" + asset.at("digests").at("sha256").get<std::string>()
                                        : asset.at("digest").get<std::string>();
        if (digest.rfind("sha256:", 0) != 0) continue;
        artifact.wheel_hashes.insert(digest.substr(7));
        if (name != wheel) continue;
        artifact.sha256 = digest;
        artifact.url = pypi ? asset.at("url").get<std::string>()
                            : backend_source::release_asset_url(BackendUtils::effective_backend_source(),
                                  utils::get_environment_variable_utf8("MODELSCOPE_ENDPOINT"), kRepo, tag, wheel);
    }
    if (artifact.url.empty() || (pypi && artifact.url.rfind("https://files.pythonhosted.org/", 0) != 0)) {
        throw std::runtime_error("No published " + wheel + " for the Loom SDK from " + sdk.source);
    }
    require_wheel_hash(sdk, artifact.wheel_hashes);
    return artifact;
}

std::string build_key(const SdkPin& sdk) {
    if (sdk.source == "ci") return "ci-" + sdk.artifact_id + "-" + sdk.version;
    if (sdk.source == "release") return "release-" + (sdk.branch.empty() ? "v" + sdk.version : sdk.branch) +
                                        "-" + sdk.version;
    return "pypi-" + sdk.version;
}

fs::path runtime_root() {
    return BackendUtils::get_install_directory("loom", "runtimes");
}

struct ExternalRuntime {
    std::string binary;
    std::string version;
    std::string commit;
};

ExternalRuntime external_runtime() {
    const auto path = BackendUtils::find_external_backend_binary("loom", "hrx");
    if (path.empty()) return {};
    ExternalRuntime result;
    const int rc = utils::ProcessManager::run_process_with_output(path, {"--version"},
        [&](const std::string& line) {
            std::istringstream fields(line);
            std::string name, version, label, commit;
            if (fields >> name >> version >> label >> commit && name == "loom-serve" &&
                label == "(commit" && commit.size() == 41 && commit.back() == ')' &&
                commit.find_first_not_of("0123456789abcdef") == 40) {
                result = {path, version, commit.substr(0, 40)};
            }
            return true;
        }, "", 2);
    return rc == 0 ? result : ExternalRuntime{};
}

std::string installed_version(const fs::path& dir) {
    std::string version;
    if (fs::is_regular_file(dir / kBinary)) std::getline(std::ifstream(dir / "version.txt"), version);
    return version;
}

}  // namespace

std::string BackendManager::installed_loom_versions() {
    std::set<std::string> versions;
    versions.insert(installed_version(BackendUtils::get_install_directory("loom", "hrx")));
    const auto external = external_runtime();
    if (!external.version.empty()) versions.insert("v" + external.version);
    std::error_code ec;
    for (fs::directory_iterator it(runtime_root(), ec), end; !ec && it != end; it.increment(ec)) {
        const auto& dir = it->path();
        if (dir.extension() == ".staging" || dir.extension() == ".old") continue;
        versions.insert(installed_version(dir));
    }
    versions.erase("");
    std::string result;
    for (const auto& version : versions) {
        if (!result.empty()) result += ", ";
        result += version;
    }
    return result;
}

std::string BackendManager::ensure_loom_runtime(const SdkPin& sdk, DownloadProgressCallback progress,
                                                std::atomic<bool>* cancel) {
    const std::string key = build_key(sdk);
    const fs::path dir = runtime_root() / key;
    const std::string version = "v" + sdk.version;
    if (sdk.source != "ci") {
        const auto external = external_runtime();
        if (external.version == sdk.version &&
            ((!sdk.commit.empty() && sdk.commit == external.commit) ||
             (sdk.commit.empty() && sdk.wheel_sha256.empty() &&
              (sdk.branch.empty() || sdk.branch == version)))) {
            return external.binary;
        }
    }
    const auto cached = [&]() -> std::string {
        if (installed_version(dir) == version) {
            std::ifstream receipt(dir / "wheel-sha256.txt");
            const std::set<std::string> hashes{std::istream_iterator<std::string>(receipt), {}};
            require_wheel_hash(sdk, hashes);
            return utils::path_to_utf8(dir / kBinary);
        }
        // Older installs extracted the published release wheel directly into hrx.
        const fs::path legacy = BackendUtils::get_install_directory("loom", "hrx");
        if ((sdk.source == "pypi" || (sdk.source == "release" &&
             (sdk.branch.empty() || sdk.branch == version))) && installed_version(legacy) == version) {
            const auto checksums = json::json_pointer("/checksums/github/ROCm~1hrx-system/" + version);
            std::set<std::string> hashes;
            if (backend_versions_.contains(checksums)) {
                for (const auto& [name, digest] : backend_versions_.at(checksums).items()) {
                    if (release_wheel(name, sdk.version) && digest.is_string()) {
                        const auto value = digest.get<std::string>();
                        if (value.rfind("sha256:", 0) == 0) hashes.insert(value.substr(7));
                    }
                }
            }
            if (!hashes.empty() && (sdk.wheel_sha256.empty() || hashes.count(sdk.wheel_sha256))) {
                return utils::path_to_utf8(legacy / kBinary);
            }
        }
        return "";
    };
    if (const auto binary = cached(); !binary.empty()) return binary;
    if (!progress && download_manager_) {
        const std::string name = "loom:" + key;
        download_manager_->run_tracked("backend:" + name, "backend", name,
            backend_source::carry_to_worker([this, sdk](DownloadProgressCallback report, utils::CancelToken) {
                ensure_loom_runtime(sdk, std::move(report));
            }), cancel);
        if (const auto binary = cached(); !binary.empty()) return binary;
        throw std::runtime_error("Missing Loom runtime after installation: " + key);
    }

    std::lock_guard<std::mutex> lock(loom_install_mutex_);
    if (const auto binary = cached(); !binary.empty()) return binary;
    if (auto* cfg = RuntimeConfig::global(); cfg && (cfg->offline() || cfg->no_fetch_executables())) {
        throw std::runtime_error("Loom runtime " + key + " is missing and executable downloads are disabled");
    }
    const auto* spec = backends::try_get_spec_for_recipe("loom");
    const auto params = spec->install_params_fn("hrx", version);
    Artifact artifact;
    const bool mirror = backend_source::is_modelscope(BackendUtils::effective_backend_source());
    if (mirror && sdk.source != "ci") {
        const std::string tag = sdk.source == "release" && !sdk.branch.empty() ? sdk.branch : version;
        const json::json_pointer checksums("/checksums/modelscope/github/ROCm~1hrx-system/" + tag);
        if (backend_versions_.contains(checksums)) {
            for (const auto& [name, digest] : backend_versions_.at(checksums).items()) {
                if (!release_wheel(name, sdk.version) || !digest.is_string()) continue;
                const std::string value = digest.get<std::string>();
                if (value.rfind("sha256:", 0) != 0) continue;
                artifact.wheel_hashes.insert(value.substr(7));
                if (name == params.filename) artifact.sha256 = value;
            }
        }
        artifact.sha256 = backend_source::require_pinned_hash(backend_source::kModelScope,
                                            artifact.sha256, kRepo + "@" + tag + "/" + params.filename);
        artifact.url = backend_source::release_asset_url(backend_source::kModelScope,
                           utils::get_environment_variable_utf8("MODELSCOPE_ENDPOINT"), kRepo, tag, params.filename);
        require_wheel_hash(sdk, artifact.wheel_hashes);
    } else {
        artifact = resolve_artifact(sdk, params.filename);
    }
    if (artifact.sha256.size() != 71 || artifact.sha256.compare(0, 7, "sha256:") != 0 ||
        artifact.sha256.find_first_not_of("0123456789abcdefABCDEF", 7) != std::string::npos) {
        throw std::runtime_error("Missing official SHA-256 for Loom runtime " + key);
    }
    const bool ci = sdk.source == "ci";
    const auto prepare = [&](const std::string& stage) {
        auto hashes = artifact.wheel_hashes;
        if (ci) {
            const std::string wheel = BackendUtils::find_executable_in_install_dir(stage, params.filename);
            if (wheel.empty()) throw std::runtime_error("Missing " + params.filename + " in Loom CI artifact");
            hashes.insert(utils::HttpClient::file_sha256(wheel));
            require_wheel_hash(sdk, hashes);
            if (!BackendUtils::extract_zip(wheel, stage, spec->log_name())) {
                throw std::runtime_error("Failed to extract " + params.filename);
            }
        }
        const fs::path scripts = fs::path(stage) / params.archive_subdir;
        if (!fs::is_regular_file(scripts / kBinary)) throw std::runtime_error("Missing loom-serve in " + params.filename);
        std::ofstream receipt(scripts / "wheel-sha256.txt");
        for (const auto& hash : hashes) receipt << hash << '\n';
        receipt.close();
        if (!receipt) throw std::runtime_error("Failed to record Loom wheel digests");
    };
    const backends::VerifiedArchive archive{dir.string(), artifact.sha256,
        ci ? utils::github_api::headers() : std::map<std::string, std::string>{}, prepare};
    BackendUtils::install_from_github(*spec, version, kRepo, ci ? key + ".zip" : params.filename,
                                      key, progress, params.archive_subdir, artifact.url, &archive);
    SystemInfoCache::invalidate_recipes();
    return utils::path_to_utf8(dir / kBinary);
}

}  // namespace lemon
