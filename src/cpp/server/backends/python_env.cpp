#include "lemon/backends/python_env.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdlib>
#include <fstream>
#include <random>
#include <regex>
#include <sstream>
#include <system_error>
#include <thread>

#include <openssl/evp.h>

#include "lemon/backends/backend_utils.h"
#include "lemon/error_types.h"
#include "lemon/utils/http_client.h"
#include "lemon/utils/json_utils.h"
#include "lemon/utils/long_path.h"
#include "lemon/utils/path_utils.h"
#include "lemon/utils/process_manager.h"
#include <lemon/utils/aixlog.hpp>

#ifdef _WIN32
#include <windows.h>
#else
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
#ifdef __GLIBC__
#include <gnu/libc-version.h>
#endif
#endif

namespace fs = std::filesystem;
using json = nlohmann::json;
using namespace lemon::utils;

namespace lemon {
namespace backends {
namespace python_env {

namespace {

std::string required_string(const json& object, const char* key, const std::string& where,
                            const std::string& what) {
    if (!object.contains(key) || !object[key].is_string() || object[key].get<std::string>().empty()) {
        throw std::invalid_argument(what + ": " + where + " needs a non-empty string '" + key + "'");
    }
    return object[key].get<std::string>();
}

// A requirements line is parsed by uv, so a URL must not be able to carry a
// second option or requirement.
bool is_safe_url(const std::string& url) {
    return std::all_of(url.begin(), url.end(), [](char c) {
        const auto u = static_cast<unsigned char>(c);
        return u > 0x20 && u < 0x7f && c != '#' && c != '\\' && c != '"' && c != '\'' &&
               c != '`' && c != '<' && c != '>' && c != '?';
    });
}

std::string url_host(const std::string& url) {
    const auto scheme_end = url.find("://");
    if (scheme_end == std::string::npos) return "";
    const auto host_start = scheme_end + 3;
    const auto host_end = url.find('/', host_start);
    return url.substr(host_start, host_end == std::string::npos ? std::string::npos
                                                                : host_end - host_start);
}

bool ends_with(const std::string& value, const std::string& suffix) {
    return value.size() >= suffix.size() &&
           value.compare(value.size() - suffix.size(), suffix.size(), suffix) == 0;
}

bool starts_with(const std::string& text, const std::string& prefix) {
    return text.compare(0, prefix.size(), prefix) == 0;
}

bool is_plain_name(const std::string& name) {
    return !name.empty() && name != "." && name != ".." &&
           name.find_first_of("/\\") == std::string::npos;
}

bool is_bare_wheel_name(const std::string& url) {
    return is_plain_name(url) && url.find(':') == std::string::npos;
}

std::string file_url(const fs::path& absolute) {
    static const char* hex = "0123456789ABCDEF";
    std::string path = path_to_utf8(absolute);
#ifdef _WIN32
    std::replace(path.begin(), path.end(), '\\', '/');
    if (!starts_with(path, "/")) path = "/" + path;
#endif
    std::string out = "file://";
    for (char c : path) {
        const auto u = static_cast<unsigned char>(c);
        if (std::isalnum(u) || c == '/' || c == ':' || c == '-' || c == '.' || c == '_' || c == '~' ||
            c == '+') {
            out += c;
        } else {
            out += '%';
            out += hex[u >> 4];
            out += hex[u & 0x0f];
        }
    }
    return out;
}

std::string string_field(const std::optional<json>& object, const char* key) {
    if (!object || !object->is_object()) return "";
    const auto it = object->find(key);
    return it != object->end() && it->is_string() ? it->get<std::string>() : "";
}

}  // namespace

std::string normalize_name(const std::string& name) {
    std::string out;
    bool separator = false;
    for (char c : name) {
        if (c == '-' || c == '_' || c == '.') {
            separator = true;
            continue;
        }
        if (separator && !out.empty()) out += '-';
        separator = false;
        out += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return out;
}

bool is_sha256_hex(const std::string& value) {
    return value.size() == 64 && std::all_of(value.begin(), value.end(), [](char c) {
        return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
    });
}

std::string sha256_hex(const std::string& data) {
    unsigned char digest[EVP_MAX_MD_SIZE] = {};
    unsigned int length = 0;
    if (EVP_Digest(data.data(), data.size(), digest, &length, EVP_sha256(), nullptr) != 1) {
        throw std::runtime_error("SHA-256 failed");
    }
    static const char* hex = "0123456789abcdef";
    std::string out;
    for (unsigned int i = 0; i < length; ++i) {
        out += hex[digest[i] >> 4];
        out += hex[digest[i] & 0x0f];
    }
    return out;
}

bool version_at_least(const std::string& have, const std::string& need) {
    std::istringstream a(have), b(need);
    std::string x, y;
    while (true) {
        const bool more_a = static_cast<bool>(std::getline(a, x, '.'));
        const bool more_b = static_cast<bool>(std::getline(b, y, '.'));
        if (!more_a && !more_b) return true;
        long left = 0, right = 0;
        try {
            left = more_a ? std::stol(x) : 0;
            right = more_b ? std::stol(y) : 0;
        } catch (const std::exception&) {
            return false;
        }
        if (left != right) return left > right;
    }
}

std::vector<LockedWheel> parse_wheels(const json& packages, bool local, const std::string& what,
                                      const WheelCheck& check) {
    auto fail = [&](const std::string& message) { throw std::invalid_argument(what + ": " + message); };
    if (!packages.is_array() || packages.empty()) fail("packages must be a non-empty array");
    static const std::regex name_re(R"(^[A-Za-z0-9]([A-Za-z0-9._-]*[A-Za-z0-9])?$)");
    std::vector<LockedWheel> wheels;
    for (const auto& entry : packages) {
        if (!entry.is_object()) fail("each package must be an object");
        LockedWheel wheel;
        const std::string raw_name = required_string(entry, "name", "package", what);
        if (!std::regex_match(raw_name, name_re)) fail("invalid package name '" + raw_name + "'");
        wheel.name = normalize_name(raw_name);
        const std::string where = "package '" + wheel.name + "'";
        wheel.version = required_string(entry, "version", where, what);
        wheel.url = required_string(entry, "url", where, what);
        wheel.sha256 = required_string(entry, "sha256", where, what);
        if (!entry.contains("size") || !entry["size"].is_number_integer() ||
            entry["size"].get<int64_t>() <= 0) {
            fail(where + " needs a positive integer 'size'");
        }
        wheel.size = entry["size"].get<uint64_t>();

        if (find_wheel(wheels, wheel.name)) fail("duplicate " + where);
        if (wheel.version.find_first_of(" \t\r\n") != std::string::npos) {
            fail(where + " has an invalid version");
        }
        if (!is_sha256_hex(wheel.sha256)) fail(where + " needs a lowercase hex sha256");
        if (!is_safe_url(wheel.url) || !ends_with(wheel.url, ".whl")) {
            fail(where + " must name a .whl URL without spaces, quotes, query or fragment");
        }
        const bool https = starts_with(wheel.url, "https://");
        const bool file = starts_with(wheel.url, "file:///");
        if (!https && !(local && (file || is_bare_wheel_name(wheel.url)))) {
            fail(where + (local ? " must use an https:// or file:/// URL or a wheel file name"
                                : " must use an https:// URL"));
        }
        const std::string host = url_host(wheel.url);
        if (host.find('@') != std::string::npos) fail(where + " URL must not carry credentials");
        if (check) {
            try {
                check(wheel, host);
            } catch (const std::invalid_argument& e) {
                fail(e.what());
            }
        }
        wheels.push_back(std::move(wheel));
    }
    std::sort(wheels.begin(), wheels.end(),
              [](const LockedWheel& a, const LockedWheel& b) { return a.name < b.name; });
    return wheels;
}

void require_rocm_wheel(const LockedWheel& wheel, const std::string& host) {
    for (const char* prefix : {"nvidia-", "cuda-", "cupy-cuda"}) {
        if (starts_with(wheel.name, prefix)) throw std::invalid_argument("CUDA package " + wheel.name);
    }
    static const std::set<std::string> torch_stack = {"torch", "torchvision", "torchaudio", "triton",
                                                      "pytorch-triton-rocm"};
    std::string hostname = host.substr(0, host.find(':'));
    std::transform(hostname.begin(), hostname.end(), hostname.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    if (torch_stack.count(wheel.name) && (hostname == "files.pythonhosted.org" || hostname == "pypi.org")) {
        throw std::invalid_argument("package '" + wheel.name +
                                    "' from PyPI is a CUDA build; use the ROCm wheel");
    }
}

const LockedWheel* find_wheel(const std::vector<LockedWheel>& wheels, const std::string& name) {
    for (const auto& wheel : wheels) {
        if (wheel.name == name) return &wheel;
    }
    return nullptr;
}

std::string requirements_text(const std::vector<LockedWheel>& wheels) {
    std::string text;
    for (const auto& w : wheels) {
        text += w.name + " @ " + w.url + " --hash=sha256:" + w.sha256 + "\n";
    }
    return text;
}

uint64_t download_bytes(const std::vector<LockedWheel>& wheels) {
    uint64_t total = 0;
    for (const auto& w : wheels) total += w.size;
    return total;
}

// uv would also refuse a missing or truncated wheel, but only after
// downloading the rest of the environment.
void resolve_local_wheels(std::vector<LockedWheel>& wheels, const fs::path& dir) {
    for (auto& wheel : wheels) {
        if (!is_bare_wheel_name(wheel.url)) continue;
        const fs::path file = dir / path_from_utf8(wheel.url);
        std::error_code ec;
        if (!fs::is_regular_file(file, ec)) {
            throw std::invalid_argument("wheel " + wheel.url + " is not in " + path_to_utf8(dir));
        }
        const auto size = fs::file_size(file, ec);
        if (ec || size != wheel.size) {
            throw std::invalid_argument("wheel " + wheel.url + " has " +
                                        std::to_string(ec ? 0 : size) + " bytes, the lock says " +
                                        std::to_string(wheel.size));
        }
        wheel.url = file_url(fs::absolute(file, ec).lexically_normal());
    }
}

std::optional<json> read_json(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in.is_open()) return std::nullopt;
    try {
        return json::parse(in);
    } catch (const json::exception&) {
        return std::nullopt;
    }
}

void write_file_atomically(const fs::path& path, const std::string& content) {
    fs::path tmp = path;
    tmp += ".tmp";
    {
        std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
        out << content;
        out.flush();
        if (!out.good()) {
            throw std::runtime_error("Could not write " + path_to_utf8(tmp));
        }
    }
    fs::rename(tmp, path);
}

// ---------------------------------------------------------------------------
// Shared uv resources

UvPin parse_uv_pin(const json& j) {
    const std::string what = "uv pin";
    if (!j.is_object()) throw std::invalid_argument("uv pin must be an object");
    UvPin pin;
    pin.version = required_string(j, "version", "uv", what);
    pin.url = required_string(j, "url", "uv", what);
    pin.sha256 = required_string(j, "sha256", "uv", what);
    static const std::regex version_re(R"(^\d+\.\d+\.\d+$)");
    if (!std::regex_match(pin.version, version_re)) {
        throw std::invalid_argument("uv version must be X.Y.Z");
    }
    if (!starts_with(pin.url, "https://") || !is_safe_url(pin.url)) {
        throw std::invalid_argument("uv url must be https");
    }
    static const std::regex file_re(R"(^[A-Za-z0-9][A-Za-z0-9._-]*$)");
    if (!std::regex_match(pin.url.substr(pin.url.rfind('/') + 1), file_re)) {
        throw std::invalid_argument("uv url must end in the archive's file name");
    }
    if (!is_sha256_hex(pin.sha256)) throw std::invalid_argument("uv sha256 must be lowercase hex");
    if (!j.contains("size") || !j["size"].is_number_integer() || j["size"].get<int64_t>() <= 0) {
        throw std::invalid_argument("uv size must be a positive integer");
    }
    pin.size = j["size"].get<uint64_t>();
    return pin;
}

std::string host_platform() {
#if defined(__linux__) && defined(__x86_64__)
    return "linux-x86_64";
#elif defined(_WIN32) && (defined(_M_X64) || defined(__x86_64__)) && !defined(_M_ARM64EC)
    return "windows-x86_64";
#else
    return "";
#endif
}

UvPin shipped_uv_pin() {
    const json resource = JsonUtils::load_from_file(get_resource_path("resources/uv.json"));
    const json uv = resource.value("uv", json::object());
    const auto build = uv.find(host_platform());
    if (build == uv.end() || !build->is_object()) {
        throw std::runtime_error("resources/uv.json pins no uv for this system");
    }
    json pin = *build;
    pin["version"] = uv.value("version", "");
    return parse_uv_pin(pin);
}

SharedTools shared_tools() {
    return {path_from_utf8(get_downloaded_bin_dir()) / "uv"};
}

EnvVars uv_env(const SharedTools& tools) {
    return {
        {"UV_NO_CONFIG", "1"},
        {"UV_NO_PROGRESS", "1"},
        {"UV_PYTHON_DOWNLOADS", "automatic"},
        // Stores equal files of different wheels once, such as those of two ROCm releases.
        {"UV_PREVIEW_FEATURES", "content-addressed-cache"},
        {"UV_CACHE_DIR", path_to_utf8(tools.cache())},
        {"UV_PYTHON_INSTALL_DIR", path_to_utf8(tools.pythons())},
    };
}

// ---------------------------------------------------------------------------
// Install progress and steps

InstallProgress::InstallProgress(DownloadProgressCallback callback, int steps,
                                 uint64_t download_bytes)
    : callback_(std::move(callback)), steps_(steps), download_bytes_(download_bytes) {}

void InstallProgress::step(int index, const std::string& file, int percent) {
    if (!send(index, file, 0, 0, percent, false)) throw InstallCancelled();
}

bool InstallProgress::bytes(int index, const std::string& file, size_t done, size_t total) {
    const int percent = total > 0 ? static_cast<int>(5 * done / total) : 0;
    return send(index, file, done, total, percent, false);
}

void InstallProgress::complete(const std::string& file) { send(steps_, file, 0, 0, 100, true); }

std::function<void()> InstallProgress::heartbeat(int index, const std::string& file, int percent) {
    return [this, index, file, percent] { step(index, file, percent); };
}

bool InstallProgress::send(int index, const std::string& file, size_t done, size_t total,
                           int percent, bool complete) {
    if (!callback_) return true;
    DownloadProgress p;
    p.file = file;
    p.file_index = index;
    p.total_files = steps_;
    p.bytes_downloaded = done;
    p.bytes_total = total;
    p.total_download_size = static_cast<size_t>(download_bytes_);
    p.percent = percent;
    p.complete = complete;
    return callback_(p);
}

void run_step(const fs::path& program, const std::vector<std::string>& args, const EnvVars& env,
              const fs::path& working_dir, const std::function<void()>& heartbeat,
              const std::string& what, const std::string& tag, int timeout_seconds) {
    LOG(INFO, tag) << "Running " << what << std::endl;
    const ProcessHandle handle = ProcessManager::start_process(
        path_to_utf8(program), args, path_to_utf8(working_dir), true, true, env);
    if (handle.pid <= 0) {
        throw std::runtime_error("Could not start " + what);
    }
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(timeout_seconds);
    int code = -1;
    while (true) {
        code = ProcessManager::wait_for_exit(handle, 1);
        if (code >= 0) {
#ifdef _WIN32
            // Unlike waitpid, the wait leaves the process handle open.
            ProcessManager::reap_process(handle);
#endif
            break;
        }
        if (!ProcessManager::is_running(handle)) {
            code = ProcessManager::reap_process(handle);
            break;
        }
        if (timeout_seconds > 0 && std::chrono::steady_clock::now() >= deadline) {
            ProcessManager::kill_process(handle);
            throw std::runtime_error(what + " did not finish within " +
                                     std::to_string(timeout_seconds) + " seconds");
        }
        try {
            heartbeat();
        } catch (...) {
            ProcessManager::kill_process(handle);
            throw;
        }
    }
    if (code != 0) {
        throw std::runtime_error(what + " failed with exit code " + std::to_string(code) +
                                 "; see the server log");
    }
}

namespace {

bool uv_reports_version(const fs::path& uv, const std::string& version) {
    std::error_code ec;
    if (!fs::is_regular_file(uv, ec)) return false;
    try {
        std::vector<std::string> lines;
        const int code = ProcessManager::run_process_with_output(
            path_to_utf8(uv), {"--version"},
            [&](const std::string& line) {
                lines.push_back(line);
                return true;
            },
            path_to_utf8(uv.parent_path()), 30, true, {});
        if (code != 0) return false;
        const std::string expected = "uv " + version;
        return !lines.empty() && starts_with(lines.front(), expected) &&
               (lines.front().size() == expected.size() || lines.front()[expected.size()] == ' ');
    } catch (const std::exception&) {
        return false;
    }
}

// Waits for the shared tools lock, which an install of another backend may hold
// while it extracts the same uv.
std::unique_ptr<FileLock> lock_tools(const SharedTools& tools, InstallProgress& progress,
                                     int step_index, const std::string& label) {
    fs::create_directories(tools.root);
    while (true) {
        if (auto lock = FileLock::try_acquire(tools.lock_file(), true)) return lock;
        progress.step(step_index, label, 0);
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
    }
}

}  // namespace

fs::path ensure_uv(const SharedTools& tools, const UvPin& pin, InstallProgress& progress,
                   int step_index, const std::string& tag) {
    const fs::path uv = tools.uv(pin.version);
    if (uv_reports_version(uv, pin.version)) return uv;

    const std::string label = "uv " + pin.version;
    auto lock = lock_tools(tools, progress, step_index, label);
    if (uv_reports_version(uv, pin.version)) return uv;

    const fs::path archive = path_from_utf8(get_downloaded_bin_dir()) / ".downloads" /
                             ("uv-" + pin.version) / pin.url.substr(pin.url.rfind('/') + 1);
    fs::create_directories(archive.parent_path());
    std::error_code ec;
    std::string digest_error;
    const bool cached = fs::is_regular_file(archive, ec) && fs::file_size(archive, ec) == pin.size &&
                        HttpClient::verify_file_digest(path_to_utf8(archive), "sha256", pin.sha256,
                                                       digest_error);
    if (!cached) {
        DownloadOptions options;
        options.expected_hash = pin.sha256;
        options.expected_hash_algorithm = "sha256";
        const auto result = HttpClient::download_file(
            pin.url, path_to_utf8(archive),
            [&](size_t done, size_t total) {
                return progress.bytes(step_index, label, done, total > 0 ? total : pin.size);
            },
            {}, options);
        if (result.cancelled) throw InstallCancelled();
        if (!result.success) {
            throw std::runtime_error("Could not download " + label + ": " + result.error_message);
        }
        if (fs::file_size(archive, ec) != pin.size) {
            fs::remove(archive, ec);
            throw std::runtime_error("Downloaded " + label + " has an unexpected size");
        }
    }

    const fs::path staging = tools.root / (".uv-" + pin.version + "-staging");
    remove_all_retrying(staging, ec);
    if (!BackendUtils::extract_archive(path_to_utf8(archive), path_to_utf8(staging), tag)) {
        remove_all_retrying(staging, ec);
        throw std::runtime_error("Could not extract " + label);
    }
    const std::string extracted =
        BackendUtils::find_executable_in_install_dir(path_to_utf8(staging), "uv");
    if (extracted.empty()) {
        remove_all_retrying(staging, ec);
        throw std::runtime_error(label + " archive has no uv executable");
    }
    remove_all_retrying(uv.parent_path(), ec);
    fs::create_directories(uv.parent_path());
    fs::rename(path_from_utf8(extracted), uv);
    remove_all_retrying(staging, ec);
    if (!uv_reports_version(uv, pin.version)) {
        throw std::runtime_error("The extracted uv does not report version " + pin.version);
    }
    return uv;
}

fs::path env_python(const fs::path& env_dir) {
#ifdef _WIN32
    return env_dir / kVenvDir / "Scripts" / "python.exe";
#else
    return env_dir / kVenvDir / "bin" / "python";
#endif
}

void create_venv(const fs::path& uv, const SharedTools& tools, const fs::path& env_dir,
                 const std::string& python_version, const std::function<void()>& heartbeat,
                 const std::string& tag) {
    run_step(uv,
             {"venv", path_to_utf8(env_dir / kVenvDir), "--managed-python", "--python", python_version},
             uv_env(tools), env_dir, heartbeat, "uv venv", tag);
}

void install_wheels(const fs::path& uv, const SharedTools& tools, const fs::path& env_dir,
                    const std::vector<LockedWheel>& wheels, const std::function<void()>& heartbeat,
                    const std::string& tag) {
    const fs::path requirements = env_dir / "requirements.txt";
    write_file_atomically(requirements, requirements_text(wheels));
    // Hard links share a file with the cache and with every other environment
    // that has the same file. At run time packages only add files
    // (bytecode, JIT builds), which are never shared.
    run_step(uv,
             {"pip", "install", "--python", path_to_utf8(env_python(env_dir)), "--no-deps",
              "--require-hashes", "--no-index", "--no-build", "--link-mode", "hardlink", "-r",
              path_to_utf8(requirements)},
             uv_env(tools), env_dir, heartbeat, "uv pip install", tag);
}

void pip_check(const fs::path& uv, const SharedTools& tools, const fs::path& env_dir,
               const std::function<void()>& heartbeat, const std::string& tag) {
    run_step(uv, {"pip", "check", "--python", path_to_utf8(env_python(env_dir))}, uv_env(tools),
             env_dir, heartbeat, "uv pip check", tag);
}

std::optional<fs::path> site_packages(const fs::path& env_dir) {
    std::error_code ec;
#ifdef _WIN32
    const fs::path site = env_dir / kVenvDir / "Lib" / "site-packages";
    if (fs::is_directory(site, ec)) return site;
#else
    const fs::path lib = env_dir / kVenvDir / "lib";
    for (fs::directory_iterator it(lib, ec), end; !ec && it != end; it.increment(ec)) {
        if (path_to_utf8(it->path().filename()).rfind("python3.", 0) != 0) continue;
        const fs::path site = it->path() / "site-packages";
        std::error_code exists_ec;
        if (fs::is_directory(site, exists_ec)) return site;
    }
#endif
    return std::nullopt;
}

std::optional<fs::path> rocm_sdk_core_root(const fs::path& env_dir) {
    const auto site = site_packages(env_dir);
    std::error_code ec;
    if (!site || !fs::is_directory(*site / "_rocm_sdk_core" / "bin", ec)) return std::nullopt;
    return *site / "_rocm_sdk_core";
}

void append_rocm_env(EnvVars& env, const fs::path& env_dir) {
    // The ROCm wheels resolve libraries through RUNPATH, which LD_LIBRARY_PATH
    // overrides, and tools such as rocminfo are found through PATH, ROCM_PATH and
    // then /opt/rocm. Pin all of them to the environment's SDK.
    std::string path = path_to_utf8(env_python(env_dir).parent_path());
    if (const char* inherited = std::getenv("PATH"); inherited && *inherited) {
        path += std::string(":") + inherited;
    }
    env.emplace_back("PATH", path);
    env.emplace_back("LD_LIBRARY_PATH", "");
    if (const auto core = rocm_sdk_core_root(env_dir)) {
        env.emplace_back("ROCM_PATH", path_to_utf8(*core));
        env.emplace_back("ROCM_HOME", path_to_utf8(*core));
    }
}

// ---------------------------------------------------------------------------
// Environment store

std::optional<ActiveEnv> read_active_env(const Layout& layout) {
    const auto active = read_json(layout.active_file());
    const std::string id = string_field(active, "id");
    const std::string env = string_field(active, "env");
    if (id.empty() || !is_plain_name(env)) return std::nullopt;

    const fs::path dir = layout.envs() / env;
    std::error_code ec;
    auto record = read_json(dir / kReadyMarker);
    if (string_field(record, "id") != id || !fs::exists(env_python(dir), ec)) {
        return std::nullopt;
    }
    return ActiveEnv{id, dir, std::move(*record)};
}

std::unique_ptr<FileLock> FileLock::try_acquire(const fs::path& path, bool exclusive) {
#ifdef _WIN32
    auto fail = [&](const char* what, DWORD error) {
        throw std::runtime_error(std::string("Cannot ") + what + " lock file " + path_to_utf8(path) +
                                 ": " + std::system_category().message(static_cast<int>(error)));
    };
    const HANDLE file = CreateFileW(long_path(path).c_str(), GENERIC_READ | GENERIC_WRITE,
                                    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                                    OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) fail("open", GetLastError());
    OVERLAPPED range{};
    const DWORD flags = LOCKFILE_FAIL_IMMEDIATELY | (exclusive ? LOCKFILE_EXCLUSIVE_LOCK : 0);
    if (!LockFileEx(file, flags, 0, 1, 0, &range)) {
        const DWORD error = GetLastError();
        CloseHandle(file);
        if (error == ERROR_LOCK_VIOLATION || error == ERROR_IO_PENDING) return nullptr;
        fail("take", error);
    }
    return std::unique_ptr<FileLock>(new FileLock(reinterpret_cast<intptr_t>(file)));
#else
    auto fail = [&](const char* what) {
        throw std::runtime_error(std::string("Cannot ") + what + " lock file " + path_to_utf8(path) +
                                 ": " + std::strerror(errno));
    };
    int fd;
    do {
        fd = ::open(path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0644);
    } while (fd < 0 && errno == EINTR);
    if (fd < 0) fail("open");
    int locked;
    do {
        locked = ::flock(fd, (exclusive ? LOCK_EX : LOCK_SH) | LOCK_NB);
    } while (locked != 0 && errno == EINTR);
    if (locked != 0) {
        const int error = errno;
        ::close(fd);
        if (error == EWOULDBLOCK) return nullptr;
        errno = error;
        fail("take");
    }
    // Whoever held the lock may have removed or replaced the file before this
    // flock got it. A lock on a file no longer at `path` protects nothing.
    struct stat held {};
    struct stat current {};
    if (::fstat(fd, &held) != 0 || ::stat(path.c_str(), &current) != 0 ||
        held.st_dev != current.st_dev || held.st_ino != current.st_ino) {
        ::close(fd);
        return nullptr;
    }
    return std::unique_ptr<FileLock>(new FileLock(fd));
#endif
}

FileLock::~FileLock() {
#ifdef _WIN32
    CloseHandle(reinterpret_cast<HANDLE>(handle_));
#else
    if (handle_ >= 0) ::close(static_cast<int>(handle_));
#endif
}

namespace {

fs::path create_env_dir(const Layout& layout, const std::string& id) {
    std::random_device random;
    std::uniform_int_distribution<unsigned int> dist(0, 0xFFFFFF);
    for (int attempt = 0; attempt < 16; ++attempt) {
        std::ostringstream name;
#ifdef _WIN32
        (void)id;  // too long, see kEnvsDir
        name << std::hex << (dist(random) & 0xFFFF);
#else
        name << id << "-" << std::hex << dist(random);
#endif
        const fs::path dir = layout.envs() / name.str();
        std::error_code ec;
        if (fs::create_directory(dir, ec)) return dir;
    }
    throw std::runtime_error("Could not create an environment directory under " +
                             path_to_utf8(layout.envs()));
}

void commit_active_env(const Layout& layout, const std::string& id, const fs::path& env_dir) {
    const json active = {{"id", id}, {"env", path_to_utf8(env_dir.filename())}};
    write_file_atomically(layout.active_file(), active.dump(2) + "\n");
}

// active.json decides what runs; version.txt only mirrors it for readers of
// installed versions, so failing to write it cannot fail an active install.
void record_version(const Layout& layout, const std::string& id) {
    try {
        write_file_atomically(layout.version_file(), id);
    } catch (const std::exception& e) {
        LOG(WARNING, "PythonEnv") << "Could not record " << id << " in "
                                  << path_to_utf8(layout.version_file()) << ": " << e.what() << std::endl;
    }
}

}  // namespace

InstallOutcome install_env(const Layout& layout, const std::string& id, bool force,
                           const InstallSteps& steps) {
    fs::create_directories(layout.envs());
    auto lock = FileLock::try_acquire(layout.lock_file(), true);
    if (!lock) {
        throw std::runtime_error("Another install into " + path_to_utf8(layout.root) +
                                 " is running; retry when it has finished");
    }

    if (!force) {
        if (auto active = read_active_env(layout); active && active->id == id) {
            record_version(layout, id);
            return InstallOutcome::AlreadyInstalled;
        }
    }

    const fs::path env_dir = create_env_dir(layout, id);
    try {
        steps.create_env(env_dir);
        steps.install_packages(env_dir);
        json record = steps.validate(env_dir);
        if (!record.is_object()) record = json::object();
        record["id"] = id;
        write_file_atomically(env_dir / kReadyMarker, record.dump(2) + "\n");
        commit_active_env(layout, id, env_dir);
    } catch (...) {
        std::error_code ec;
        remove_all_retrying(env_dir, ec);
        throw;
    }
    // The environment is active from here on, so the install has succeeded.
    record_version(layout, id);
    try {
        remove_inactive_envs(layout);
    } catch (const std::exception& e) {
        LOG(WARNING, "PythonEnv") << "Could not remove old environments: " << e.what() << std::endl;
    }
    return InstallOutcome::Installed;
}

void remove_inactive_envs(const Layout& layout) {
    static const std::string kRemoving = ".removing-";
    const auto active = read_active_env(layout);
    std::vector<fs::path> candidates;
    std::error_code ec;
    for (fs::directory_iterator it(layout.envs(), ec), end; !ec && it != end; it.increment(ec)) {
        if (it->is_directory() && !(active && it->path() == active->dir)) {
            candidates.push_back(it->path());
        }
    }
    for (const fs::path& dir : candidates) {
        const std::string name = path_to_utf8(dir.filename());
        fs::path doomed = dir;
        if (name.rfind(kRemoving, 0) != 0) {
            // Moved aside under the exclusive lock, so a server that starts
            // later cannot open the lock at the old path and fails instead of
            // running from a half-deleted tree.
            std::unique_ptr<FileLock> lock;
            try {
                lock = FileLock::try_acquire(dir / kInUseLock, true);
            } catch (const std::runtime_error& e) {
                LOG(WARNING, "PythonEnv") << "Keeping " << path_to_utf8(dir) << ": " << e.what()
                                          << std::endl;
            }
            if (!lock) continue;
#ifdef _WIN32
            // A directory with an open file cannot be renamed, which guards
            // against such a server just as well.
            lock.reset();
#endif
            doomed = dir.parent_path() / (kRemoving + name);
            std::error_code rename_ec;
            fs::rename(dir, doomed, rename_ec);
            if (rename_ec) continue;
        }
        std::error_code remove_ec;
        remove_all_retrying(doomed, remove_ec);
    }
}

void remove_store(const Layout& layout) {
    std::error_code ec;
    if (!fs::exists(layout.root, ec)) return;
    auto install = FileLock::try_acquire(layout.lock_file(), true);
    if (!install) {
        throw std::runtime_error("An install into " + path_to_utf8(layout.root) +
                                 " is running; uninstall when it has finished");
    }
    // Every lock is taken before anything is removed, so a refusal leaves the
    // store as it was, and no server can start from an environment meanwhile.
    std::vector<fs::path> envs;
    std::vector<std::unique_ptr<FileLock>> held;
    for (fs::directory_iterator it(layout.envs(), ec), end; !ec && it != end; it.increment(ec)) {
        if (!it->is_directory()) continue;
        if (path_to_utf8(it->path().filename()).rfind(".removing-", 0) == 0) continue;
        auto lock = FileLock::try_acquire(it->path() / kInUseLock, true);
        if (!lock) {
            throw std::runtime_error("The environment " + path_to_utf8(it->path()) +
                                     " is in use by a running server; unload its models first");
        }
        envs.push_back(it->path());
        held.push_back(std::move(lock));
    }
    if (ec && ec != std::errc::no_such_file_or_directory) {
        throw std::runtime_error("Cannot list " + path_to_utf8(layout.envs()) + ": " + ec.message());
    }
    fs::remove(layout.active_file(), ec);
    // hold_env refuses an environment without its marker, also once its lock is
    // free again.
    for (const fs::path& env : envs) {
        remove_all_retrying(env / kReadyMarker, ec);
        if (ec) throw std::runtime_error("Failed to remove " + path_to_utf8(env) + ": " + ec.message());
    }
#ifdef _WIN32
    // An open file cannot be relied on to be removable.
    held.clear();
#endif
    std::vector<fs::path> entries;
    for (fs::directory_iterator it(layout.root, ec), end; !ec && it != end; it.increment(ec)) {
        if (it->path() != layout.lock_file()) entries.push_back(it->path());
    }
    if (ec) throw std::runtime_error("Cannot list " + path_to_utf8(layout.root) + ": " + ec.message());
    // Once the lock file is gone another process may install here again. It goes
    // last, and a root that is in use again by then stays.
    entries.push_back(layout.lock_file());
    for (const fs::path& entry : entries) {
        remove_all_retrying(entry, ec);
        if (ec) throw std::runtime_error("Failed to remove " + path_to_utf8(entry) + ": " + ec.message());
    }
    install.reset();
    fs::remove(layout.root, ec);
}

// ---------------------------------------------------------------------------
// One environment

namespace {

constexpr int kProbeTimeoutSeconds = 900;

void require_glibc(const std::string& product, const std::string& minimum) {
    if (minimum.empty()) return;
#ifdef __GLIBC__
    const std::string host = gnu_get_libc_version();
    if (!version_at_least(host, minimum)) {
        throw std::runtime_error("This " + product + " build needs glibc " + minimum +
                                 " or newer; the system has " + host);
    }
#else
    throw std::runtime_error("This " + product + " build needs glibc " + minimum);
#endif
}

}  // namespace

InstallOutcome build_env(const Layout& layout, const EnvPlan& plan, bool force,
                         InstallProgress& progress) {
    require_glibc(plan.product, plan.min_glibc);
    const UvPin uv_pin = shipped_uv_pin();
    const SharedTools tools = shared_tools();
    const std::string& tag = plan.product;
    fs::path uv;

    InstallSteps steps;
    steps.create_env = [&](const fs::path& env_dir) {
        uv = ensure_uv(tools, uv_pin, progress, 1, tag);
        const std::string file = "Python " + plan.python;
        progress.step(2, file, 5);
        create_venv(uv, tools, env_dir, plan.python, progress.heartbeat(2, file, 5), tag);
    };
    steps.install_packages = [&](const fs::path& env_dir) {
        const std::string file = std::to_string(plan.packages.size()) + " wheels for " + plan.label;
        progress.step(3, file, 15);
        install_wheels(uv, tools, env_dir, plan.packages, progress.heartbeat(3, file, 15), tag);
    };
    steps.validate = [&](const fs::path& env_dir) {
        const std::string file = "Checking the " + tag + " environment";
        progress.step(4, file, 90);
        pip_check(uv, tools, env_dir, progress.heartbeat(4, file, 90), tag);

        const fs::path script = env_dir / "probe.py";
        const fs::path result = env_dir / "probe-result.txt";
        write_file_atomically(script, plan.probe_script);
        run_step(env_python(env_dir), {"-I", path_to_utf8(script), path_to_utf8(result)},
                 plan.probe_env(env_dir), env_dir, progress.heartbeat(4, file, 92),
                 tag + " environment probe", tag, kProbeTimeoutSeconds);
        std::ifstream result_file(result);
        std::string line;
        if (!std::getline(result_file, line)) {
            throw std::runtime_error(tag + " environment probe wrote no result");
        }
        json record = plan.check_probe(line);
        // The probe may exit between two heartbeats after a cancel.
        progress.step(4, file, 99);
        return record;
    };

    const auto outcome = install_env(layout, plan.id, force, steps);
    LOG(INFO, tag) << (outcome == InstallOutcome::Installed ? "Installed " : "Already installed: ")
                   << plan.id << std::endl;
    return outcome;
}

const std::string& gpu_probe() {
    static const std::string script = R"PY(
# is_available() can return False without exposing the HIP or CUDA initialization error.
result["gpu"] = None
try:
    torch.cuda.init()
    gpu = torch.cuda.get_device_properties(0)
    result["gpu"] = getattr(gpu, "gcnArchName", None) or gpu.name
except Exception as error:
    result["gpu_error"] = f"{type(error).__name__}: {error}"
    keys = ("ROCR_VISIBLE_DEVICES", "HIP_VISIBLE_DEVICES", "CUDA_VISIBLE_DEVICES",
            "GPU_DEVICE_ORDINAL", "HSA_OVERRIDE_GFX_VERSION")
    result["visibility"] = {key: os.environ[key] for key in keys if key in os.environ}
    result["device_access"] = {}
    nodes = []
    if os.name == "posix":
        nodes = (sorted(glob.glob("/dev/nvidia*")) if torch.version.cuda
                 else ["/dev/kfd", *sorted(glob.glob("/dev/dri/renderD*"))])
    for node in nodes:
        try:
            fd = os.open(node, os.O_RDWR | os.O_CLOEXEC)
        except OSError as exc:
            result["device_access"][node] = str(exc)
        else:
            os.close(fd)
            result["device_access"][node] = "ok"
)PY";
    return script;
}

std::unique_ptr<FileLock> hold_env(const std::string& product, const fs::path& env_dir) {
    std::unique_ptr<FileLock> lock;
    try {
        lock = FileLock::try_acquire(env_dir / kInUseLock, false);
    } catch (const std::runtime_error& e) {
        throw ConfigurationException(e.what());
    }
    std::error_code ec;
    if (!lock || !fs::exists(env_dir / kReadyMarker, ec)) {
        throw ConfigurationException("The " + product + " environment " + path_to_utf8(env_dir) +
                                     " is being replaced; load the model again");
    }
    return lock;
}

}  // namespace python_env
}  // namespace backends
}  // namespace lemon
