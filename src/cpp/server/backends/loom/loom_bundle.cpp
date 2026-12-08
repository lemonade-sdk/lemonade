#include "lemon/backends/loom/loom_bundle.h"

#include "lemon/backends/loom/loom.h"
#include "lemon/error_types.h"
#include "lemon/utils/custom_args.h"
#include "lemon/utils/image_sniff.h"
#include "lemon/utils/version_utils.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <random>
#include <set>
#include <stdexcept>
#include <vector>

namespace {

std::atomic<std::size_t> g_decoder_allocation_limit{std::size_t{512} * 1024 * 1024};

void* bounded_decoder_malloc(std::size_t size) {
    return size > g_decoder_allocation_limit.load() ? nullptr : std::calloc(1, size);
}

void* bounded_decoder_realloc(void* pointer, std::size_t size) {
    return size > g_decoder_allocation_limit.load() ? nullptr : std::realloc(pointer, size);
}

}  // namespace

#define STBI_MALLOC(size) bounded_decoder_malloc(size)
#define STBI_REALLOC(pointer, size) bounded_decoder_realloc(pointer, size)
#define STBI_FREE(pointer) std::free(pointer)
#define STB_IMAGE_IMPLEMENTATION
#define STB_IMAGE_RESIZE_IMPLEMENTATION
#include "lemon/utils/stb/stb_image.h"
#include "lemon/utils/stb/stb_image_resize.h"

namespace lemon {
namespace backends {
namespace loom {

namespace {

constexpr int kMaxImageBatchSize = 10;
// A reference is resized to the preset's geometry, so a source beyond this buys
// nothing but decoder memory.
constexpr int kMaxReferenceSide = 16384;
constexpr std::int64_t kMaxReferencePixels = 32LL * 1024 * 1024;
constexpr std::int64_t kMaxEditReferencePixels = 4096LL * 4096;

std::uint64_t little_endian(const std::string& bytes, std::size_t offset, std::size_t width) {
    std::uint64_t value = 0;
    for (std::size_t i = 0; i < width; ++i) {
        const auto byte = static_cast<unsigned char>(bytes[offset + i]);
        value |= static_cast<std::uint64_t>(byte) << (8 * i);
    }
    return value;
}

bool bmp_pixels_truncated(const std::string& bytes) {
    if (bytes.size() < 30) return false;
    const std::uint64_t offset = little_endian(bytes, 10, 4);
    const std::uint64_t header = little_endian(bytes, 14, 4);
    std::uint64_t width = 0;
    std::uint64_t height = 0;
    std::uint64_t bits = 0;
    if (header == 12) {
        width = little_endian(bytes, 18, 2);
        height = little_endian(bytes, 20, 2);
        bits = little_endian(bytes, 24, 2);
    } else {
        if (header < 40 || bytes.size() < 34) return false;
        const std::uint64_t compression = little_endian(bytes, 30, 4);
        if (compression != 0 && compression != 3) return false;
        width = little_endian(bytes, 18, 4);
        const auto signed_height = static_cast<std::int32_t>(little_endian(bytes, 22, 4));
        const std::int64_t rows = signed_height;
        height = static_cast<std::uint64_t>(rows < 0 ? -rows : rows);
        bits = little_endian(bytes, 28, 2);
    }
    const auto side_limit = static_cast<std::uint64_t>(kMaxReferenceSide);
    if (width == 0 || height == 0 || bits == 0 || width > side_limit || height > side_limit) {
        return false;
    }
    const std::uint64_t row = (width * bits + 31) / 32 * 4;
    return offset + row * height > bytes.size();
}

std::string decode_failure_reason() {
    const char* reason = stbi_failure_reason();
    return reason != nullptr ? reason : "the decoder gave no reason";
}

struct Origin {
    std::string repository;
    std::string revision;
};

std::string string_field(const json& object, const char* key) {
    if (!object.is_object()) return "";
    const auto it = object.find(key);
    return it != object.end() && it->is_string() ? it->get<std::string>() : "";
}

std::map<std::string, Origin> read_origins(const json& card, const json& lock) {
    std::map<std::string, Origin> origins;
    const auto declared = card.find("origins");
    if (declared == card.end() || !declared->is_object()) return origins;
    const json locked = lock.is_object() ? lock.value("origins", json::object()) : json::object();
    for (const auto& [name, origin] : declared->items()) {
        const std::string kind = string_field(origin, "kind");
        if (kind != "hf") {
            throw std::runtime_error("Loom origin '" + name + "' has kind '" + kind +
                                     "'; only Hugging Face origins are supported");
        }
        Origin resolved{string_field(origin, "repository"), string_field(origin, "revision")};
        if (locked.contains(name)) {
            const std::string pinned = string_field(locked[name].value("resolved", json::object()),
                                                    "revision");
            if (!pinned.empty()) resolved.revision = pinned;
        }
        if (resolved.repository.empty() || resolved.revision.empty()) {
            throw std::runtime_error("Loom origin '" + name + "' does not pin a repository revision");
        }
        origins[name] = resolved;
    }
    return origins;
}

std::map<std::string, LockedFile> read_lock_files(const json& lock) {
    std::map<std::string, LockedFile> files;
    const auto entries = lock.is_object() ? lock.find("files") : lock.end();
    if (!lock.is_object() || entries == lock.end() || !entries->is_array()) {
        throw std::runtime_error("Loom lock has no files list");
    }
    for (const auto& entry : *entries) {
        const std::string origin = string_field(entry, "origin");
        const std::string sha256 = string_field(entry, "sha256");
        if (origin.empty() || sha256.empty() || !entry.contains("size") ||
            !entry["size"].is_number_unsigned()) {
            throw std::runtime_error("Loom lock has a malformed file entry");
        }
        files[origin] = LockedFile{origin, entry["size"].get<std::uint64_t>(), sha256};
    }
    return files;
}

void visit_file_references(const json& node,
                           const std::function<void(const std::string&, const std::string&)>& visit) {
    if (node.is_object()) {
        const std::string path = string_field(node, "path");
        const std::string origin = string_field(node, "origin");
        if (!path.empty() && !origin.empty()) visit(path, origin);
        for (const auto& [key, value] : node.items()) {
            if (key != "origins") visit_file_references(value, visit);
        }
    } else if (node.is_array()) {
        for (const auto& value : node) visit_file_references(value, visit);
    }
}

bool starts_with(const std::string& text, const std::string& prefix) {
    return text.rfind(prefix, 0) == 0;
}

// info.json is bundle data, so it may only size and back the pool. A listener,
// model, device or flagfile flag from it would escape Lemonade's auth and routing.
bool is_recordable_serve_arg(const std::string& arg) {
    static const char* const kPrefixes[] = {
        "--memory_bytes=",     "--memory_prewarm_bytes=", "--parameter_idle_ms=",
        "--parameter_mode=",   "--pool_backing=",         "--state_slab_bytes=",
        "--weight_slab_bytes=", "--workspace_idle_ms=",
    };
    for (const char* prefix : kPrefixes) {
        const std::string value = arg.substr(std::min(arg.size(), std::strlen(prefix)));
        if (starts_with(arg, prefix) && !value.empty() &&
            std::all_of(value.begin(), value.end(),
                        [](char c) { return std::isalnum(static_cast<unsigned char>(c)) || c == '_'; })) {
            return true;
        }
    }
    return false;
}

bool is_repo_id_char(char c) {
    return std::isalnum(static_cast<unsigned char>(c)) || c == '-' || c == '_' || c == '.';
}

bool published_sdk(const json& pin) {
    const auto source = string_field(pin, "source");
    return !string_field(pin, "hrx_loom").empty() &&
           (source == "pypi" || (source == "release" && !string_field(pin, "wheel_sha256").empty()));
}

SdkRelease parse_release(const json& pin) {
    const auto source = pin.value("source", std::string("pypi"));
    if (source != "pypi" && source != "release") {
        throw std::runtime_error("Loom SDK source '" + source + "' is not a published release");
    }
    const auto version = string_field(pin, "hrx_loom");
    const auto branch = source == "release" ? string_field(pin, "branch") : "";
    const auto tag = branch.empty() ? "v" + version : branch;
    const auto safe = [](const std::string& value) {
        return !value.empty() && std::isalnum(static_cast<unsigned char>(value.front())) &&
               value.back() != '.' && value.find("..") == std::string::npos &&
               std::all_of(value.begin(), value.end(), [](char c) { return is_repo_id_char(c) || c == '+'; });
    };
    if (!safe(version) || !std::isdigit(static_cast<unsigned char>(version.front())) || !safe(tag)) {
        throw std::runtime_error("Invalid Loom SDK release version or tag");
    }
    return {version, tag};
}

PresetLimits execution_limits(const json& preset) {
    PresetLimits limits;
    if (!preset.is_object()) return limits;
    const auto execution = preset.find("execution");
    if (execution == preset.end() || !execution->is_object()) return limits;
    if (execution->contains("context_capacity") && (*execution)["context_capacity"].is_number_integer()) {
        const auto value = (*execution)["context_capacity"].get<std::int64_t>();
        if (value > 0) limits.context_capacity = value;
    }
    if (execution->contains("max_tokens") && (*execution)["max_tokens"].is_number_integer()) {
        const auto value = (*execution)["max_tokens"].get<std::int64_t>();
        if (value > 0) limits.max_tokens = value;
    }
    return limits;
}

}  // namespace

SdkRelease sdk_release(const json& config, const json& info) {
    if (config.contains("sdk") && !config["sdk"].empty()) return parse_release(config["sdk"]);
    const json::json_pointer generator("/generator/hrx_loom"), package("/versions/package/hrx_loom");
    if (config.contains(generator) && published_sdk(config.at(generator))) return parse_release(config.at(generator));
    if (info.contains(package) && published_sdk(info.at(package))) return parse_release(info.at(package));
    std::set<std::string> versions;
    if (info.contains("sources")) {
        for (const auto& run : info.at("sources")) {
            if (run.contains("hrx_loom") && published_sdk(run.at("hrx_loom"))) {
                versions.insert(string_field(run.at("hrx_loom"), "hrx_loom"));
            }
        }
    }
    if (versions.size() > 1) throw std::runtime_error("Loom package has conflicting SDK versions and no pin");
    // Loom's sdk_pin.py assigns pre-pin packages to the 0.1.0 release.
    return parse_release({{"hrx_loom", versions.empty() ? "0.1.0" : *versions.begin()}});
}

bool supports_card(const json& card) {
    const auto it = card.find("schema_version");
    return it != card.end() && it->is_number_integer() && it->get<int>() >= 1 &&
           it->get<int>() <= kCardSchemaVersion;
}

std::vector<std::string> sdk_tags_newest_first(const json& refs) {
    std::vector<std::string> tags;
    if (!refs.is_object() || !refs.contains("tags") || !refs["tags"].is_array()) return tags;
    for (const auto& tag : refs["tags"]) {
        const auto name = tag.is_object() ? string_field(tag, "name") : "";
        if (name.size() > 1 && name[0] == 'v' && std::isdigit(static_cast<unsigned char>(name[1]))) {
            tags.push_back(name);
        }
    }
    // A release sorts before its candidates: "v0.3.0" before "v0.3.0rc1".
    std::stable_sort(tags.begin(), tags.end(), [](const std::string& a, const std::string& b) {
        const auto va = utils::Version::parse(a), vb = utils::Version::parse(b);
        return vb < va || (va == vb && a.size() < b.size());
    });
    return tags;
}

bool is_contained_relative_path(const std::string& path) {
    if (path.empty() || path.front() == '/' || path.find('\\') != std::string::npos ||
        path.find(':') != std::string::npos) {
        return false;
    }
    std::size_t start = 0;
    while (start <= path.size()) {
        const std::size_t end = std::min(path.find('/', start), path.size());
        const std::string segment = path.substr(start, end - start);
        if (segment.empty() || segment == "." || segment == "..") return false;
        start = end + 1;
    }
    return true;
}

BundlePlan plan_bundle(const json& card, const json& lock) {
    if (!card.is_object()) throw std::runtime_error("Loom card is not a JSON object");
    BundlePlan plan;
    plan.model_id = string_field(card.value("model", json::object()), "id");
    if (plan.model_id.empty()) throw std::runtime_error("Loom card has no model.id");

    const auto origins = read_origins(card, lock);
    const auto locked = read_lock_files(lock);

    std::map<std::string, std::string> origin_by_path;
    visit_file_references(card, [&](const std::string& path, const std::string& origin) {
        if (origin.empty() || origin.front() != '@') return;
        if (!is_contained_relative_path(path)) {
            throw std::runtime_error("Loom card places a file outside its folder: " + path);
        }
        const auto [seen, inserted] = origin_by_path.emplace(path, origin);
        if (!inserted) {
            if (seen->second != origin) {
                throw std::runtime_error("Loom card maps " + path + " to two origins");
            }
            return;
        }
        const std::size_t slash = origin.find('/');
        const std::string name = origin.substr(1, slash == std::string::npos ? 0 : slash - 1);
        const std::string file = slash == std::string::npos ? "" : origin.substr(slash + 1);
        const auto source = origins.find(name);
        if (source == origins.end() || !is_contained_relative_path(file)) {
            throw std::runtime_error("Loom card names an undeclared origin: " + origin);
        }
        const auto digest = locked.find(origin);
        if (digest == locked.end()) {
            throw std::runtime_error("Loom lock has no digest for " + origin);
        }
        plan.origin_files.push_back(OriginFile{path, source->second.repository,
                                               source->second.revision, file,
                                               digest->second.size, digest->second.sha256});
    });

    for (const auto& [origin, file] : locked) {
        if (origin.front() == '@') continue;
        if (!is_contained_relative_path(origin)) {
            throw std::runtime_error("Loom lock names a file outside the bundle: " + origin);
        }
        plan.locked_files.push_back(file);
    }
    return plan;
}

std::vector<std::string> program_files(const json& card) {
    std::vector<std::string> files;
    const auto add = [&files](const json& entry) {
        // The origin/path split is defined on PresetFile; '@' origins are placed by
        // the downloader, not read from the bundle.
        std::string path = entry.is_string() ? entry.get<std::string>() : string_field(entry, "path");
        if (entry.is_object()) {
            const std::string origin = string_field(entry, "origin");
            if (!origin.empty() && origin.front() != '@') path = origin;
        }
        if (path.empty()) return;
        if (!is_contained_relative_path(path)) {
            throw std::runtime_error("Loom card names a program file outside its folder: " + path);
        }
        files.push_back(path);
    };
    const auto programs = card.is_object() ? card.find("programs") : card.end();
    if (!card.is_object() || programs == card.end() || !programs->is_object()) return files;
    for (const auto& [name, program] : programs->items()) {
        (void)name;
        if (!program.is_object()) continue;
        for (const char* role : {"inputs", "libraries"}) {
            const auto entries = program.find(role);
            if (entries == program.end() || !entries->is_array()) continue;
            for (const auto& entry : *entries) {
                add(entry);
                if (!entry.is_object()) continue;
                const auto data = entry.find("data");
                if (data == entry.end() || !data->is_array()) continue;
                for (const auto& auxiliary : *data) add(auxiliary);
            }
        }
    }
    return files;
}

static std::vector<PresetFile> collect_preset_files(const json& card,
                                                   const std::string& preset_name) {
    std::vector<PresetFile> files;
    if (!card.is_object()) return files;
    const auto add_entry = [&files](const json& entry) {
        if (!entry.is_object()) return;
        const std::string path = string_field(entry, "path");
        const std::string origin = string_field(entry, "origin");
        if (path.empty() || origin.empty() || origin.front() == '@' || origin == path) return;
        if (!is_contained_relative_path(origin) || !is_contained_relative_path(path)) {
            throw std::runtime_error("Loom card places a preset file outside its folder: " + path);
        }
        files.push_back(PresetFile{origin, path});
    };

    const auto presets = card.find("presets");
    const json empty = json::object();
    const json* preset = &empty;
    if (presets != card.end() && presets->is_object()) {
        const auto it = presets->find(preset_name);
        if (it != presets->end() && it->is_object()) preset = &*it;
    }

    const std::string programs_name = string_field(*preset, "programs");
    const auto programs = card.find("programs");
    if (!programs_name.empty() && programs != card.end() && programs->is_object()) {
        const auto set = programs->find(programs_name);
        if (set != programs->end() && set->is_object()) {
            for (const char* role : {"inputs", "libraries"}) {
                const auto entries = set->find(role);
                if (entries == set->end() || !entries->is_array()) continue;
                for (const auto& entry : *entries) {
                    add_entry(entry);
                    if (!entry.is_object()) continue;
                    const auto data = entry.find("data");
                    if (data == entry.end() || !data->is_array()) continue;
                    for (const auto& auxiliary : *data) add_entry(auxiliary);
                }
            }
        }
    }

    const std::string variant_name = string_field(*preset, "variant");
    const std::string service_name = string_field(*preset, "service");
    const auto variants = card.find("variants");
    if (variant_name.empty() || variants == card.end() || !variants->is_object()) return files;
    const auto variant = variants->find(variant_name);
    if (variant == variants->end() || !variant->is_object()) return files;
    const auto services = variant->find("services");
    if (services == variant->end() || !services->is_object()) return files;
    const json* service = &empty;
    if (!service_name.empty()) {
        const auto it = services->find(service_name);
        if (it != services->end() && it->is_object()) service = &*it;
    } else if (services->size() == 1) {
        service = &services->begin().value();
    } else {
        return files;
    }
    for (const char* key : {"tokenizers", "voices"}) {
        const auto map = service->find(key);
        if (map == service->end() || !map->is_object()) continue;
        for (const auto& [scope, entry] : map->items()) {
            (void)scope;
            add_entry(entry);
        }
    }
    const auto parameters = service->find("parameters");
    if (parameters != service->end() && parameters->is_object()) {
        for (const auto& [scope, parameter] : parameters->items()) {
            (void)scope;
            if (!parameter.is_object()) continue;
            const auto entries = parameter.find("files");
            if (entries == parameter.end() || !entries->is_array()) continue;
            for (const auto& entry : *entries) add_entry(entry);
        }
    }
    return files;
}

std::vector<PresetFile> preset_files(const json& card, const std::string& preset_name) {
    std::vector<PresetFile> files = collect_preset_files(card, preset_name);

    // Every bundle file these entries read: their own origins, and the program files
    // the card links in place. Placement writes each destination into the bundle, so a
    // destination on one of those sources replaces what a later entry reads.
    std::set<std::string> sources;
    for (const auto& path : program_files(card)) sources.insert(path);
    for (const auto& file : files) sources.insert(file.origin);
    for (const auto& file : files) {
        if (sources.count(file.path) > 0) {
            throw std::runtime_error("Loom card places " + file.origin + " over " + file.path +
                                     ", which the bundle reads");
        }
    }
    std::map<std::string, std::string> origin_by_path;
    for (const auto& file : files) {
        const auto [entry, inserted] = origin_by_path.emplace(file.path, file.origin);
        if (!inserted && entry->second != file.origin) {
            throw std::runtime_error("Loom card places " + entry->second + " and " + file.origin +
                                     " at the same path " + file.path);
        }
    }
    return files;
}

bool preset_overwrites_bundle(const json& card, const json& lock, const std::string& preset) {
    const std::vector<PresetFile> files = preset_files(card, preset);
    if (files.empty()) return false;
    const BundlePlan plan = plan_bundle(card, lock);
    std::set<std::string> read;
    for (const auto& file : plan.locked_files) read.insert(file.path);
    for (const auto& file : plan.origin_files) read.insert(file.path);
    const auto presets = card.find("presets");
    if (presets != card.end() && presets->is_object()) {
        for (const auto& [name, value] : presets->items()) {
            (void)value;
            if (name == preset) continue;
            try {
                for (const auto& other : preset_files(card, name)) read.insert(other.origin);
            } catch (const std::exception&) {
            }
        }
    }
    return std::any_of(files.begin(), files.end(),
                       [&read](const PresetFile& file) { return read.count(file.path) > 0; });
}

void validate_repo_id(const std::string& repo_id) {
    const std::size_t slash = repo_id.find('/');
    if (slash == std::string::npos || slash == 0 || slash + 1 == repo_id.size() ||
        repo_id.find('/', slash + 1) != std::string::npos ||
        !std::all_of(repo_id.begin(), repo_id.end(),
                     [](char c) { return c == '/' || is_repo_id_char(c); }) ||
        repo_id.find("..") != std::string::npos) {
        throw std::invalid_argument("Not an org/name repository id: " + repo_id);
    }
}

std::string device_target(const std::string& arch, const std::string& gpu_name, double vram_gb) {
    if (arch == "gfx1151") return kStrixHaloTarget;
    std::string lower = gpu_name;
    std::transform(lower.begin(), lower.end(), lower.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    // Windows reports only the gfx120X family; the RX 9060 (gfx1200) is not Navi 48.
    const bool navi48 = arch == "gfx1201" ||
                        (arch == "gfx120X" && lower.find("9060") == std::string::npos);
    if (!navi48) return "";
    if (vram_gb <= 0.0 || vram_gb >= 24.0) return kRadeonR9700Target;
    return vram_gb >= 14.0 ? kGfx120116gbTarget : "";
}

bool bundle_supports_target(const json& info, const std::string& target) {
    const auto devices = info.is_object() ? info.find("devices") : info.end();
    if (!info.is_object() || devices == info.end() || !devices->is_object()) return true;
    const auto entry = devices->find(target);
    if (entry == devices->end() || !entry->is_object()) return false;
    const std::string state = string_field(*entry, "state");
    return state != "unsupported" && state != "not_a_target";
}

PresetLimits preset_limits(const json& card, const std::string& preset) {
    const auto presets = card.is_object() ? card.find("presets") : card.end();
    if (!card.is_object() || presets == card.end() || !presets->is_object()) return {};
    if (!preset.empty()) {
        return presets->contains(preset) ? execution_limits((*presets)[preset]) : PresetLimits{};
    }
    if (presets->size() == 1) return execution_limits(presets->begin().value());
    return {};
}

std::string preset_image_size(const json& card, const std::string& preset) {
    const auto presets = card.is_object() ? card.find("presets") : card.end();
    if (!card.is_object() || presets == card.end() || !presets->is_object() ||
        !presets->contains(preset)) {
        return "";
    }
    const auto execution = (*presets)[preset].is_object()
                               ? (*presets)[preset].find("execution")
                               : (*presets)[preset].end();
    if (execution == (*presets)[preset].end() || !execution->is_object()) return "";
    const auto width = execution->find("width");
    const auto height = execution->find("height");
    if (width == execution->end() || height == execution->end() ||
        !width->is_number_integer() || !height->is_number_integer() ||
        width->get<std::int64_t>() <= 0 || height->get<std::int64_t>() <= 0) {
        return "";
    }
    return std::to_string(width->get<std::int64_t>()) + "x" +
           std::to_string(height->get<std::int64_t>());
}

static bool read_geometry(const json& settings, int& width, int& height) {
    if (!settings.is_object()) return false;
    const auto w = settings.find("width");
    const auto h = settings.find("height");
    if (w == settings.end() || h == settings.end() || !w->is_number_integer() ||
        !h->is_number_integer()) {
        return false;
    }
    const auto columns = w->get<std::uint64_t>();
    const auto rows = h->get<std::uint64_t>();
    if (columns == 0 || rows == 0 || columns > std::numeric_limits<int>::max() ||
        rows > std::numeric_limits<int>::max()) {
        return false;
    }
    width = static_cast<int>(columns);
    height = static_cast<int>(rows);
    return true;
}

static const json* find_preset(const json& card, const std::string& preset) {
    const auto presets = card.is_object() ? card.find("presets") : card.end();
    if (presets == card.end() || !presets->is_object()) return nullptr;
    const auto selected = presets->find(preset);
    return selected != presets->end() && selected->is_object() ? &*selected : nullptr;
}

bool preset_geometry(const json& card, const std::string& preset, int& width, int& height) {
    const auto selected = find_preset(card, preset);
    if (!selected) return false;
    const auto execution = selected->find("execution");
    return execution != selected->end() && read_geometry(*execution, width, height);
}

std::optional<EditPresetGeometry> edit_preset_geometry(const json& card, const std::string& preset) {
    const auto selected = find_preset(card, preset);
    if (!selected) return std::nullopt;
    const auto execution = selected->find("execution");
    EditPresetGeometry geometry{};
    if (execution == selected->end() || !read_geometry(*execution, geometry.width, geometry.height)) {
        return std::nullopt;
    }
    geometry.reference_width = geometry.width;
    geometry.reference_height = geometry.height;
    const auto reference = selected->find("x-reference-image");
    if (reference != selected->end()) {
        if (!read_geometry(*reference, geometry.reference_width, geometry.reference_height)) {
            return std::nullopt;
        }
        geometry.bicubic_reference = true;
    }
    if (static_cast<std::int64_t>(geometry.reference_width) * geometry.reference_height >
        kMaxEditReferencePixels) {
        return std::nullopt;
    }
    return geometry;
}

std::string edit_preset_for_target(const json& card, const std::string& target) {
    const auto targets = preset_targets(card, "edit");
    const auto it = targets.find(target);
    return it == targets.end() ? "" : it->second;
}

bool card_has_edit_preset(const json& card) {
    return !preset_targets(card, "edit").empty();
}

std::set<std::string> edit_targets(const json& card, const std::set<std::string>& targets) {
    std::set<std::string> editable;
    if (!card_has_edit_preset(card)) return editable;
    for (const auto& target : targets) {
        if (edit_preset_geometry(card, edit_preset_for_target(card, target))) {
            editable.insert(target);
        }
    }
    return editable;
}

std::string hex_encode(const unsigned char* data, std::size_t size) {
    static const char kDigits[] = "0123456789abcdef";
    std::string out;
    out.resize(size * 2);
    for (std::size_t i = 0; i < size; ++i) {
        out[i * 2] = kDigits[data[i] >> 4];
        out[i * 2 + 1] = kDigits[data[i] & 0x0f];
    }
    return out;
}

std::string pack_edit_prompt(const std::string& image_bytes, int width, int height,
                             const std::string& instruction, bool bicubic) {
    if (width <= 0 || height <= 0 ||
        static_cast<std::int64_t>(width) * height > kMaxEditReferencePixels) {
        throw std::runtime_error("The edit preset's reference size is out of range");
    }
    const utils::SniffedImage sniffed = utils::sniff_image(image_bytes);
    if (!sniffed.ok()) {
        throw std::runtime_error("The reference image must be a PNG, JPEG, GIF or BMP");
    }
    if (sniffed.mime == "image/bmp" && bmp_pixels_truncated(image_bytes)) {
        throw std::runtime_error("The reference image is truncated");
    }
    int src_width = 0;
    int src_height = 0;
    int channels = 0;
    // The decoded raster is the uploader's to choose, so the size is read from the
    // header and refused before the decoder allocates it.
    if (!stbi_info_from_memory(reinterpret_cast<const stbi_uc*>(image_bytes.data()),
                               static_cast<int>(image_bytes.size()), &src_width, &src_height,
                               &channels)) {
        throw std::runtime_error(std::string("Cannot read the reference image: ") +
                                 decode_failure_reason());
    }
    if (src_width > kMaxReferenceSide || src_height > kMaxReferenceSide ||
        static_cast<std::int64_t>(src_width) * src_height > kMaxReferencePixels) {
        throw std::runtime_error(
            "The reference image is too large: at most " + std::to_string(kMaxReferenceSide) +
            " pixels on a side and " + std::to_string(kMaxReferencePixels) + " pixels in total");
    }
    static const bool cgbi_as_rgb = (stbi_convert_iphone_png_to_rgb(1), true);
    (void)cgbi_as_rgb;
    const std::unique_ptr<stbi_uc, void (*)(void*)> pixels(
        stbi_load_from_memory(reinterpret_cast<const stbi_uc*>(image_bytes.data()),
                              static_cast<int>(image_bytes.size()), &src_width, &src_height,
                              &channels, 3),
        &stbi_image_free);
    if (!pixels) {
        throw std::runtime_error(std::string("Cannot decode the reference image: ") +
                                 decode_failure_reason());
    }
    const std::size_t count = static_cast<std::size_t>(width) * static_cast<std::size_t>(height) * 3;
    std::vector<stbi_uc> resized;
    const stbi_uc* rgb = pixels.get();
    if (src_width != width || src_height != height) {
        resized.resize(count);
        const auto filter = bicubic ? STBIR_FILTER_CATMULLROM : STBIR_FILTER_DEFAULT;
        const bool ok = stbir_resize_uint8_generic(
            pixels.get(), src_width, src_height, 0, resized.data(), width, height, 0, 3,
            STBIR_ALPHA_CHANNEL_NONE, 0, STBIR_EDGE_CLAMP, filter, STBIR_COLORSPACE_LINEAR,
            nullptr) != 0;
        if (!ok) throw std::runtime_error("Cannot resize the reference image");
        rgb = resized.data();
    }
    std::string prompt = hex_encode(rgb, count);
    prompt += instruction;
    return prompt;
}

bool records_quick_start(const json& info, const std::string& target) {
    const auto devices = info.is_object() ? info.find("devices") : info.end();
    if (devices == info.end() || !devices->is_object()) return false;
    const auto entry = devices->find(target);
    return entry != devices->end() && entry->is_object() && entry->contains("quick_start") &&
           (*entry)["quick_start"].is_object();
}

QuickStart quick_start(const json& info, const std::string& target) {
    const auto devices = info.is_object() ? info.find("devices") : info.end();
    const json entry = devices != info.end() && devices->is_object()
                           ? devices->value(target, json::object())
                           : json::object();
    const auto recorded = entry.is_object() ? entry.find("quick_start") : entry.end();
    if (!entry.is_object() || recorded == entry.end() || !recorded->is_object()) {
        throw std::runtime_error("Loom bundle records no Quick start for " + target);
    }
    QuickStart qs;
    const json preset = recorded->value("preset", json());
    if (preset.is_string()) qs.preset = preset.get<std::string>();
    if ((!preset.is_null() && !preset.is_string()) ||
        !std::all_of(qs.preset.begin(), qs.preset.end(), is_repo_id_char)) {
        throw std::runtime_error("Loom bundle records a preset Lemonade does not allow for " +
                                 target + ": " + preset.dump());
    }
    std::string device = string_field(*recorded, "device");
    if (device == "amdgpu") device = "amdgpu://";
    const std::size_t query = device.find('?');
    qs.device_query = query == std::string::npos ? "" : device.substr(query + 1);
    if (!starts_with(device, "amdgpu://") ||
        !std::all_of(qs.device_query.begin(), qs.device_query.end(), [](char c) {
            return std::isalnum(static_cast<unsigned char>(c)) || c == '_' || c == '=' || c == '&';
        })) {
        throw std::runtime_error("Loom bundle records a device Lemonade does not allow for " +
                                 target + ": " + device);
    }
    const auto args = recorded->find("args");
    if (args == recorded->end() || !args->is_array()) {
        throw std::runtime_error("Loom bundle records no Quick start flags for " + target);
    }
    for (const auto& arg : *args) {
        const std::string text = arg.is_string() ? arg.get<std::string>() : "";
        if (!is_recordable_serve_arg(text)) {
            throw std::runtime_error("Loom bundle records a serve argument Lemonade does not "
                                     "allow for " + target + ": " + (arg.is_string() ? text : arg.dump()));
        }
        qs.args.push_back(text);
    }
    return qs;
}

std::vector<std::string> serve_args(const QuickStart& quick_start,
                                    bool preload, const std::string& custom_args) {
    std::vector<std::string> args = quick_start.args;
    if (!preload) args.erase(std::remove(args.begin(), args.end(), kPreloadFlag), args.end());
    if (utils::custom_args_has_flag(utils::parse_custom_args(custom_args), "--memory_bytes")) {
        args.erase(std::remove_if(args.begin(), args.end(),
                                  [](const std::string& arg) {
                                      return starts_with(arg, "--pool_backing=") ||
                                             starts_with(arg, "--memory_bytes=") ||
                                             starts_with(arg, "--memory_prewarm_bytes=");
                                  }),
                   args.end());
    }
    return args;
}

std::vector<std::string> build_server_argv(const std::string& model_dir, int port,
                                           const std::string& preset,
                                           const std::vector<std::string>& serve_args,
                                           const std::string& custom_args,
                                           const std::string& device_query) {
    std::vector<std::string> argv = {
        "--model=" + model_dir + "/" + kCardFile,
        "--listen=127.0.0.1:" + std::to_string(port),
        "--device=amdgpu://" + (device_query.empty() ? "" : "?" + device_query),
    };
    if (!preset.empty()) argv.push_back("--preset=" + preset);
    argv.insert(argv.end(), serve_args.begin(), serve_args.end());

    if (!custom_args.empty()) {
        const std::string error =
            utils::validate_custom_args(custom_args, reserved_custom_arg_flags());
        if (!error.empty()) {
            throw std::invalid_argument("Invalid custom loom-serve arguments:\n" + error);
        }
        const auto parsed = utils::parse_custom_args(custom_args);
        argv.insert(argv.end(), parsed.begin(), parsed.end());
    }
    return argv;
}

json prepare_chat_request(json request, const std::string& model_id) {
    request["model"] = model_id;
    const auto kwargs = request.find("chat_template_kwargs");
    const bool thinking_off = kwargs != request.end() && kwargs->is_object() &&
                              kwargs->contains("enable_thinking") &&
                              (*kwargs)["enable_thinking"].is_boolean() &&
                              !(*kwargs)["enable_thinking"].get<bool>();
    if (!thinking_off) return request;

    // Lemonade sends reasoning_effort=none beside the template switch, and no
    // Loom card accepts a reasoning effort.
    if (request.value("reasoning_effort", json()) == "none") request.erase("reasoning_effort");

    static const std::string kPrefix = "/no_think\n";
    if (request.contains("messages") && request["messages"].is_array()) {
        for (auto& message : request["messages"]) {
            if (message.is_object() && message.value("role", "") == "user" &&
                message.contains("content") && message["content"].is_string()) {
                const std::string content = message["content"].get<std::string>();
                if (content.rfind(kPrefix, 0) == 0) message["content"] = content.substr(kPrefix.size());
            }
        }
    }
    return request;
}

json normalize_chat_response(json response, const json& request, const std::string& fallback_model) {
    if (response.is_object() && response.contains("model")) {
        const std::string requested = string_field(request, "model");
        const std::string model = requested.empty() ? fallback_model : requested;
        if (!model.empty()) response["model"] = model;
    }
    return response;
}

ReadinessState parse_readiness(const json& models, const json& status, const std::string& model_id) {
    if (models.is_object() && models.contains("data") && models["data"].is_array()) {
        for (const auto& entry : models["data"]) {
            if (string_field(entry, "id") == model_id) return {Readiness::Ready, ""};
        }
    }
    if (status.is_object() && status.contains("data") && status["data"].is_array()) {
        for (const auto& entry : status["data"]) {
            if (string_field(entry, "id") != model_id) continue;
            const json loom = entry.value("loom", json::object());
            if (string_field(loom, "registration") != "failed") break;
            std::string message = string_field(loom.value("error", json::object()), "message");
            if (message.empty()) message = "loom-serve could not prepare " + model_id;
            return {Readiness::Failed, message};
        }
    }
    return {Readiness::Pending, ""};
}

std::string startup_failure_detail(const std::vector<std::string>& output_lines) {
    constexpr std::size_t kMaxLines = 4;
    constexpr std::size_t kMaxChars = 1000;
    std::vector<std::string> kept;
    for (const auto& raw : output_lines) {
        const auto first = raw.find_first_not_of(" \t\r\n");
        if (first == std::string::npos) continue;
        const auto last = raw.find_last_not_of(" \t\r\n");
        kept.push_back(raw.substr(first, last - first + 1));
        if (kept.size() > kMaxLines) kept.erase(kept.begin());
    }
    std::string detail;
    for (const auto& line : kept) {
        if (!detail.empty()) detail += "; ";
        detail += line;
    }
    if (detail.size() > kMaxChars) detail = "..." + detail.substr(detail.size() - kMaxChars);
    return detail;
}

std::vector<std::string> suggested_labels(const json& info, const std::string& name) {
    const json card = info.is_object() ? info.value("card", json::object()) : json::object();
    const json features = card.is_object() ? card.value("features", json::object()) : json::object();
    const auto on = [&](const char* feature) {
        return features.is_object() && features.contains(feature) &&
               string_field(features[feature], "status") == "yes";
    };
    std::vector<std::string> labels = {"chat"};
    if (on("image_input")) labels.push_back("vision");
    if (on("tool_calling")) labels.push_back("tool-calling");
    if (on("thinking")) labels.push_back("reasoning");
    std::string lower = name;
    std::transform(lower.begin(), lower.end(), lower.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    if (lower.find("coder") != std::string::npos) labels.push_back("coding");
    if (on("speculative_decoding")) {
        const std::string method =
            string_field(features["speculative_decoding"].value("value", json::object()), "method");
        if (method == "mtp" || method == "dflash") labels.push_back(method);
    }
    return labels;
}

std::string suggested_name(const std::string& repo_id, const json& card) {
    std::string name = repo_id.substr(repo_id.find('/') + 1);
    static const std::string kSuffix = "-loom";
    if (name.size() > kSuffix.size() &&
        name.compare(name.size() - kSuffix.size(), kSuffix.size(), kSuffix) == 0) {
        name.resize(name.size() - kSuffix.size());
    }
    const json origins = card.is_object() ? card.value("origins", json::object()) : json::object();
    if (origins.is_object()) {
        for (const auto& [key, origin] : origins.items()) {
            (void)key;
            const std::string repository = string_field(origin, "repository");
            const std::string owner = repository.substr(0, repository.find('/'));
            if (!owner.empty() && name.size() > owner.size() + 1 &&
                name.compare(0, owner.size() + 1, owner + "-") == 0) {
                name = name.substr(owner.size() + 1);
                break;
            }
        }
    }
    return name + "-Loom";
}

std::uint64_t locked_bytes(const json& lock) {
    std::uint64_t total = 0;
    if (!lock.is_object() || !lock.contains("files") || !lock["files"].is_array()) return total;
    for (const auto& entry : lock["files"]) {
        if (entry.is_object() && entry.contains("size") && entry["size"].is_number_unsigned()) {
            total += entry["size"].get<std::uint64_t>();
        }
    }
    return total;
}

BundleMode bundle_mode(const json& card) {
    const auto services = card.is_object() ? card.find("services") : card.end();
    if (!card.is_object() || services == card.end() || !services->is_object() || services->empty()) {
        return BundleMode::Unsupported;
    }
    bool text = false;
    bool image = false;
    for (const auto& [name, service] : services->items()) {
        (void)name;
        const std::string kind = string_field(service, "kind");
        if (kind == "text") {
            text = true;
        } else if (kind == "image") {
            image = true;
        } else {
            return BundleMode::Unsupported;
        }
    }
    if (image) return BundleMode::Image;
    return text ? BundleMode::Chat : BundleMode::Unsupported;
}

BundleMode launch_mode(const json& card, bool image_row) {
    const BundleMode mode = bundle_mode(card);
    if (mode != BundleMode::Image || image_row) return mode;
    for (const auto& [name, service] : card["services"].items()) {
        (void)name;
        if (string_field(service, "kind") == "text") return BundleMode::Chat;
    }
    return mode;
}

bool is_listable_repository(const std::vector<std::string>& tags) {
    const auto has = [&tags](const char* tag) {
        return std::find(tags.begin(), tags.end(), tag) != tags.end();
    };
    return has("loom-serve") && !has("super-resolution");
}

namespace {

bool is_architecture_token(const std::string& token) {
    return token.size() >= 6 && token.size() <= 8 && starts_with(token, "gfx") &&
           std::isdigit(static_cast<unsigned char>(token[3])) &&
           std::all_of(token.begin() + 3, token.end() - 1,
                       [](char c) { return std::isdigit(static_cast<unsigned char>(c)); }) &&
           (std::isdigit(static_cast<unsigned char>(token.back())) ||
            std::islower(static_cast<unsigned char>(token.back())));
}

bool is_memory_token(const std::string& token) {
    return token.size() >= 3 && token.size() <= 5 && token.compare(token.size() - 2, 2, "gb") == 0 &&
           std::all_of(token.begin(), token.end() - 2,
                       [](char c) { return std::isdigit(static_cast<unsigned char>(c)); });
}

std::optional<std::string> target_for_preset_suffix(const std::string& suffix) {
    if (suffix == "r9700") return std::string(kRadeonR9700Target);
    if (suffix == "16gb") return std::string(kGfx120116gbTarget);
    // Preset suffixes may lead with a geometry token ("2mp-gfx1201-32gb"); the
    // device is named by the trailing architecture[-memory] part.
    const std::size_t last_dash = suffix.rfind('-');
    const std::string last = last_dash == std::string::npos ? suffix : suffix.substr(last_dash + 1);
    std::string architecture = last;
    std::string memory;
    if (last_dash != std::string::npos && is_memory_token(last)) {
        const std::size_t previous_dash = last_dash == 0 ? std::string::npos
                                                         : suffix.rfind('-', last_dash - 1);
        const std::size_t start = previous_dash == std::string::npos ? 0 : previous_dash + 1;
        architecture = suffix.substr(start, last_dash - start);
        memory = last;
    }
    if (!is_architecture_token(architecture)) return std::nullopt;
    if (architecture == "gfx1151") return std::string(kStrixHaloTarget);
    if (architecture == "gfx1201") {
        if (memory.empty() || memory == "32gb") return std::string(kRadeonR9700Target);
        return architecture + "-" + memory;
    }
    return memory.empty() ? architecture : architecture + "-" + memory;
}

bool is_preset_name(const std::string& name) {
    return !name.empty() && std::all_of(name.begin(), name.end(), is_repo_id_char);
}

}  // namespace

std::string preset_base(BundleMode mode) {
    switch (mode) {
        case BundleMode::Chat: return "chat";
        case BundleMode::Image: return "image";
        default: return "";
    }
}

std::map<std::string, std::string> preset_targets(const json& card, const std::string& base) {
    std::map<std::string, std::string> targets;
    const auto presets = card.is_object() ? card.find("presets") : card.end();
    if (base.empty() || !card.is_object() || presets == card.end() || !presets->is_object()) {
        return targets;
    }
    for (const auto& [name, preset] : presets->items()) {
        (void)preset;
        if (!is_preset_name(name)) continue;
        std::optional<std::string> target;
        if (name == base) {
            target = std::string(kStrixHaloTarget);
        } else if (starts_with(name, base + "-")) {
            target = target_for_preset_suffix(name.substr(base.size() + 1));
        }
        if (!target) continue;
        const auto [entry, inserted] = targets.emplace(*target, name);
        if (!inserted && name == base) entry->second = name;
    }
    return targets;
}

bool can_launch_on(const json& info, const json& card, BundleMode mode, const std::string& target) {
    if (!bundle_supports_target(info, target)) return false;
    try {
        (void)resolve_quick_start(info, card, mode, target);
        return true;
    } catch (const std::runtime_error&) {
        return false;
    }
}

QuickStart resolve_quick_start(const json& info, const json& card, BundleMode mode,
                               const std::string& target) {
    const auto presets = preset_targets(card, preset_base(mode));
    const auto preset = presets.find(target);
    if (records_quick_start(info, target)) {
        QuickStart recorded = quick_start(info, target);
        // A card that serves both text and image records one Quick start per GPU, and
        // it can be the other service's. This row is typed by `mode`, so it runs the
        // preset that mode serves instead.
        // A preset name is its service's whether or not that service names this GPU: an
        // unsuffixed `chat` belongs to Strix Halo alone, and a card that names no image
        // preset for this GPU must not start one in image mode either.
        const std::string other_base =
            preset_base(mode == BundleMode::Image ? BundleMode::Chat : BundleMode::Image);
        const bool recorded_is_other =
            find_preset(card, recorded.preset) != nullptr &&
            (recorded.preset == other_base ||
             (starts_with(recorded.preset, other_base + "-") &&
              target_for_preset_suffix(recorded.preset.substr(other_base.size() + 1))));
        if (!recorded_is_other) {
            return recorded;
        }
        if (preset == presets.end()) {
            throw std::runtime_error("Loom bundle records no Quick start of its own for " +
                                     target);
        }
    }
    if (preset == presets.end()) {
        throw std::runtime_error("Loom bundle records no Quick start for " + target);
    }
    QuickStart start;
    start.preset = preset->second;
    start.args = {kPreloadFlag};
    return start;
}

std::optional<ListedBundle> listed_bundle(const std::string& repo_id, const json& card,
                                          const json& lock, const json& info) {
    try {
        validate_repo_id(repo_id);
        if (!supports_card(card)) return std::nullopt;
        ListedBundle bundle;
        bundle.mode = bundle_mode(card);
        if (bundle.mode == BundleMode::Unsupported) return std::nullopt;
        (void)plan_bundle(card, lock);

        std::set<std::string> candidates;
        const auto devices = info.is_object() ? info.find("devices") : info.end();
        if (devices != info.end() && devices->is_object()) {
            for (const auto& [target, entry] : devices->items()) {
                (void)entry;
                candidates.insert(target);
            }
        } else {
            for (const auto& [target, preset] : preset_targets(card, preset_base(bundle.mode))) {
                (void)preset;
                candidates.insert(target);
            }
        }
        for (const auto& target : candidates) {
            if (can_launch_on(info, card, bundle.mode, target)) bundle.targets.insert(target);
        }
        if (bundle.targets.empty()) return std::nullopt;

        bundle.repo_id = repo_id;
        bundle.name = suggested_name(repo_id, card);
        bundle.labels = bundle.mode == BundleMode::Chat ? suggested_labels(info, bundle.name)
                                                        : std::vector<std::string>{"image"};
        // Editing needs a preset that resolves for the GPU, so the catalog records
        // which GPUs have one and the row is labelled where it is listed.
        if (bundle.mode == BundleMode::Image) {
            bundle.edit_targets = edit_targets(card, bundle.targets);
        }
        bundle.size_gb = static_cast<double>(locked_bytes(lock)) / 1e9;
        return bundle;
    } catch (const std::exception&) {
        return std::nullopt;
    }
}

bool listed_bundle_runs_on(const ListedBundle& bundle, const std::string& target) {
    return !target.empty() && bundle.targets.count(target) > 0;
}

namespace {

std::int64_t checked_image_integer(const json& value, const char* field) {
    if (value.is_number_float()) {
        const double number = value.get<double>();
        if (std::trunc(number) != number || number < -0x1p63 || number >= 0x1p63) {
            throw InvalidRequestException(
                std::string("'") + field + "' must be an integer in the signed 64-bit range");
        }
        return static_cast<std::int64_t>(number);
    }

    constexpr auto max_integer = std::numeric_limits<std::int64_t>::max();
    if (value.is_number_unsigned() && value.get<std::uint64_t>() > static_cast<std::uint64_t>(max_integer)) {
        throw InvalidRequestException(std::string("'") + field + "' exceeds the signed 64-bit range");
    }
    return value.get<std::int64_t>();
}

std::int64_t checked_image_seed(const json& request, int index) {
    const auto seed = request.find("seed");
    if (seed == request.end() || !seed->is_number()) return -1;

    constexpr auto max_seed = std::numeric_limits<std::int64_t>::max();
    const auto value = checked_image_integer(*seed, "seed");
    if (index > 0 && value > max_seed - index) {
        throw InvalidRequestException("Seed is too large for the requested image batch");
    }
    return value;
}

int checked_image_dimension(const json& value, const char* field) {
    const auto number = checked_image_integer(value, field);
    if (number < std::numeric_limits<int>::min() || number > std::numeric_limits<int>::max()) {
        throw InvalidRequestException(std::string("'") + field +
                                      "' must fit in a 32-bit signed integer");
    }
    return static_cast<int>(number);
}

// The size string is built from width and height, which arrive as 64-bit JSON
// integers: narrowing them would silently render a size nobody asked for. An
// explicit size is used as it is, so the legacy pair is not read for it.
bool legacy_size_selected(const json& request) {
    const auto size = request.find("size");
    if (size != request.end() && size->is_string()) return false;
    const auto width = request.find("width");
    const auto height = request.find("height");
    return width != request.end() && height != request.end() &&
           width->is_number_integer() && height->is_number_integer();
}

void validate_image_dimensions(const json& request) {
    if (!legacy_size_selected(request)) return;
    for (const char* field : {"width", "height"}) {
        (void)checked_image_dimension(request[field], field);
    }
}

}  // namespace

json edit_registration(const std::string& name, const std::string& directory,
                       const std::string& preset) {
    return {{"name", name},
            {"base_directory", directory},
            {"model", {{"path", directory + "/" + kCardFile}, {"preset", preset}}},
            {"definition", {{"kind", "image"}}}};
}

json prepare_image_request(const json& request, const std::string& model_id, int index) {
    json body = {{"model", model_id}, {"response_format", "b64_json"}};
    for (const char* key : {"prompt", "size", "response_format"}) {
        const auto it = request.find(key);
        if (it != request.end() && it->is_string()) body[key] = *it;
    }
    if (legacy_size_selected(request)) {
        body["size"] = std::to_string(checked_image_dimension(request["width"], "width")) + "x" +
                       std::to_string(checked_image_dimension(request["height"], "height"));
    }
    std::int64_t value = checked_image_seed(request, index);
    if (value < 0) {
        static thread_local std::mt19937_64 engine{std::random_device{}()};
        value = static_cast<std::int64_t>(engine() & 0x7fffffff);
    } else {
        value += index;
    }
    body["seed"] = value;
    return body;
}

int image_count(const json& request) {
    const auto n = request.find("n");
    if (n == request.end() || !n->is_number()) return 1;
    const auto count = checked_image_integer(*n, "n");
    if (count > kMaxImageBatchSize) {
        throw InvalidRequestException("'n' must not exceed " + std::to_string(kMaxImageBatchSize));
    }
    return static_cast<int>(std::max<std::int64_t>(1, count));
}

int validate_image_batch(const json& request) {
    const int count = image_count(request);
    (void)checked_image_seed(request, count - 1);
    validate_image_dimensions(request);
    return count;
}

void set_decoder_allocation_limit(std::size_t bytes) { g_decoder_allocation_limit.store(bytes); }

json merge_image_responses(const std::vector<json>& responses) {
    json data = json::array();
    for (const auto& response : responses) {
        if (!response.is_object() || response.contains("error")) return response;
        const auto entries = response.find("data");
        if (entries == response.end() || !entries->is_array() || entries->empty()) {
            return {{"error", {{"message", "loom-serve returned no image data"},
                               {"type", "server_error"}}}};
        }
        for (const auto& entry : *entries) data.push_back(entry);
    }
    return {{"created", static_cast<long long>(std::time(nullptr))}, {"data", data}};
}

}  // namespace loom
}  // namespace backends
}  // namespace lemon
