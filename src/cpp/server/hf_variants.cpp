#include <lemon/models/artifact_resolver.h>
#include "lemon/hf_variants.h"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <map>
#include <optional>
#include <regex>
#include <stdexcept>
#include <unordered_map>

#include "lemon/backends/backend_descriptor_registry.h"
#include "lemon/backends/loom/loom.h"
#include "lemon/backends/loom/loom_bundle.h"
#include "lemon/llamacpp_architectures_generated.h"
#include "lemon/model_types.h"
#include <lemon/models/fetchable_repository.h>
#include <lemon/models/registry_types.h>
#include "lemon/utils/http_client.h"
#include "lemon/utils/json_utils.h"

namespace lemon {

namespace {

using lemon::utils::HttpClient;
using lemon::utils::JsonUtils;

std::string to_lower(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return s;
}

bool ends_with(const std::string& s, const std::string& suffix) {
    return s.size() >= suffix.size() &&
           s.compare(s.size() - suffix.size(), suffix.size(), suffix) == 0;
}

bool contains_ci(const std::string& s, const std::string& needle) {
    return to_lower(s).find(to_lower(needle)) != std::string::npos;
}

std::string filename_only(const std::string& path) {
    size_t slash = path.find_last_of('/');
    return slash == std::string::npos ? path : path.substr(slash + 1);
}

bool is_root_file(const std::string& path) { return path.find('/') == std::string::npos; }

std::string file_stem(const std::string& file) {
    const size_t dot = file.find_last_of('.');
    return dot == std::string::npos ? file : file.substr(0, dot);
}

// A diffusion repository often ships its VAE, text encoders or adapters beside
// the checkpoint; none of them is something to load as the model itself.
bool looks_like_image_companion(const std::string& file) {
    const std::string name = to_lower(filename_only(file));
    if (name == "ae.safetensors") return true;
    for (const char* marker :
         {"vae", "text_encoder", "clip", "t5", "lora", "controlnet", "mmproj", "encoder"}) {
        if (name.find(marker) != std::string::npos) return true;
    }
    return false;
}

nlohmann::json variant_json(const std::string& name, const std::string& primary_file,
                            const std::vector<std::string>& files, uint64_t size_bytes) {
    nlohmann::json variant;
    variant["name"] = name;
    variant["primary_file"] = primary_file;
    variant["files"] = files;
    variant["sharded"] = false;
    variant["size_bytes"] = size_bytes;
    return variant;
}

nlohmann::json native_answer(const std::string& checkpoint, const std::string& registry_source,
                             const std::string& recipe, const std::string& repo_kind,
                             const std::string& suggested_name, std::vector<std::string> labels,
                             nlohmann::json variants) {
    backends::ensure_deployment_label(labels, recipe);
    nlohmann::json out;
    out["checkpoint"] = checkpoint;
    out["source"] = registry_source;
    out["recipe"] = recipe;
    out["repo_kind"] = repo_kind;
    out["suggested_name"] = suggested_name;
    out["suggested_labels"] = labels;
    out["mmproj_files"] = nlohmann::json::array();
    out["draft_files"] = nlohmann::json::array();
    out["variants"] = std::move(variants);
    return out;
}

enum class DraftKind { None, Mtp, Dflash };

DraftKind draft_kind(const std::string& path) {
    const std::string filename = to_lower(filename_only(path));
    if (filename.rfind("mtp-", 0) == 0 ||
        filename.find("-mtp-ud-") != std::string::npos) return DraftKind::Mtp;
    if (filename.rfind("dflash-", 0) == 0 || filename == "dflash.gguf") {
        return DraftKind::Dflash;
    }
    return DraftKind::None;
}

bool is_draft_companion(const std::string& path) {
    return draft_kind(path) != DraftKind::None;
}

// Quant token extractor. Recognizes the variants we actually see in
// production GGUF repos (see src/cpp/resources/server_models.json), including
// the `UD-` Unsloth Dynamic prefix and the `_XL` "extra-large" suffix that
// the previous regex stripped off and silently lumped together with `Q*_K_M`.
//
// The token is anchored on a separator (`-._/` or start of string) and must
// be followed by another separator, a slash, the file extension, or end of
// string, so it doesn't match parts of arbitrary identifiers.
const std::regex& quant_regex() {
    static const std::regex re(
        R"((?:^|[-._/])((?:UD[-_])?(?:Q\d+(?:_\d)?(?:_K)?(?:_(?:M|S|L|XL|XXL))?|IQ\d+(?:_(?:M|S|L|XS|XXS|NL))?|F(?:16|32)|BF16|MXFP\d+(?:_MOE)?))(?=[-._/]|\.gguf$|$))",
        std::regex::icase);
    return re;
}

std::string normalize_quant(std::string q) {
    std::transform(q.begin(), q.end(), q.begin(),
                   [](unsigned char c) { return static_cast<char>(std::toupper(c)); });
    return q;
}

// Try to extract a quant token from `s`. Returns true on success.
bool extract_quant(const std::string& s, std::string& out) {
    std::smatch m;
    if (!std::regex_search(s, m, quant_regex())) return false;
    out = normalize_quant(m[1].str());
    return true;
}

// Priority of a quant for sorting. Lower is better. The list is the quants
// that appear three or more times in src/cpp/resources/server_models.json,
// in frequency order. Anything else falls into a single "everything else"
// bucket sorted lexicographically.
int quant_priority(const std::string& q) {
    static const std::map<std::string, int> priority = {
        {"Q4_K_M",      1},  // 23 occurrences
        {"UD-Q4_K_XL",  2},  // 14
        {"Q8_0",        3},  //  7
        {"Q4_0",        4},  //  6
    };
    auto it = priority.find(q);
    return it == priority.end() ? 100 : it->second;
}

int quant_bits(const std::string& value) {
    std::string quant;
    if (!extract_quant(filename_only(value), quant)) return 0;
    size_t pos = quant.find_first_of("0123456789");
    return pos == std::string::npos ? 0 : std::stoi(quant.substr(pos));
}

std::vector<std::string> directory_parts(const std::string& path) {
    size_t slash = path.find_last_of('/');
    if (slash == std::string::npos) return {};

    std::vector<std::string> parts;
    size_t start = 0;
    while (start < slash) {
        size_t next = path.find('/', start);
        if (next == std::string::npos || next > slash) next = slash;
        parts.push_back(path.substr(start, next - start));
        start = next + 1;
    }
    return parts;
}

size_t shared_directory_depth(const std::string& model, const std::string& companion) {
    const auto model_parts = directory_parts(model);
    const auto companion_parts = directory_parts(companion);
    const size_t count = std::min(model_parts.size(), companion_parts.size());
    size_t depth = 0;
    while (depth < count && model_parts[depth] == companion_parts[depth]) ++depth;
    return depth;
}

// Mirrors llama.cpp's generic HF sidecar ranking rather than tuning individual
// models: prefer a deeper shared directory, then an exact quant tag, then the
// closest quant bit width. A repo exposing both MTP and DFlash remains
// intentionally ambiguous because choosing a speculative mechanism is policy.
std::string preferred_draft_companion(
    const GgufVariant& variant,
    const std::vector<std::string>& draft_paths) {
    DraftKind kind = DraftKind::None;
    for (const auto& path : draft_paths) {
        const DraftKind current = draft_kind(path);
        if (current == DraftKind::None) continue;
        if (kind == DraftKind::None) {
            kind = current;
        } else if (kind != current) {
            return {};
        }
    }
    if (kind == DraftKind::None) return {};

    std::string target_quant = variant.quant;
    if (target_quant.empty()) {
        extract_quant(filename_only(variant.primary_file), target_quant);
    }
    const int target_bits = quant_bits(target_quant);

    std::string best;
    size_t best_depth = 0;
    bool best_exact = false;
    int best_diff = 0;
    for (const auto& path : draft_paths) {
        if (draft_kind(path) != kind) continue;

        const std::string draft_filename = filename_only(path);
        std::string draft_quant;
        const bool has_quant = extract_quant(draft_filename, draft_quant);
        const bool exact = !target_quant.empty() && has_quant && draft_quant == target_quant;
        const int draft_bits = has_quant ? quant_bits(draft_filename) : 0;
        // With an unquantized main there is no meaningful bit-distance target.
        // Keep selection deterministic through the existing depth/path ordering
        const int diff = target_bits > 0 ? std::abs(draft_bits - target_bits) : 0;
        const size_t depth = shared_directory_depth(variant.primary_file, path);

        if (best.empty() || depth > best_depth ||
            (depth == best_depth && exact && !best_exact) ||
            (depth == best_depth && exact == best_exact && diff < best_diff) ||
            (depth == best_depth && exact == best_exact && diff == best_diff && path < best)) {
            best = path;
            best_depth = depth;
            best_exact = exact;
            best_diff = diff;
        }
    }
    return best;
}

}  // namespace

std::string gguf_quant_token(const std::string& name) {
    std::string quant;
    return extract_quant(name, quant) ? quant : std::string();
}

GgufVariantSet enumerate_gguf_variants(
    const std::vector<std::string>& repo_files,
    const std::vector<std::pair<std::string, uint64_t>>& file_sizes) {
    GgufVariantSet result;

    std::unordered_map<std::string, uint64_t> size_by_file;
    for (const auto& kv : file_sizes) {
        size_by_file[kv.first] = kv.second;
    }
    auto size_of = [&](const std::string& f) -> uint64_t {
        auto it = size_by_file.find(f);
        return it == size_by_file.end() ? 0 : it->second;
    };

    // Companion GGUFs must not become selectable main-model variants.
    // Keep repository-relative draft paths internally for variant association;
    // draft_files remains the legacy bare-filename list for API compatibility.
    std::vector<std::string> gguf_files;
    std::vector<std::string> draft_paths;
    for (const auto& f : repo_files) {
        std::string f_lower = to_lower(f);
        if (!ends_with(f_lower, ".gguf")) continue;
        size_t slash = f.find_last_of('/');
        std::string bare = slash == std::string::npos ? f : f.substr(slash + 1);
        if (f_lower.find("mmproj") != std::string::npos) {
            result.mmproj_files.push_back(bare);
        } else if (is_draft_companion(f)) {
            result.draft_files.push_back(bare);
            draft_paths.push_back(f);
        } else {
            gguf_files.push_back(f);
        }
    }
    std::sort(result.mmproj_files.begin(), result.mmproj_files.end());
    std::sort(result.draft_files.begin(), result.draft_files.end());
    std::sort(draft_paths.begin(), draft_paths.end());

    // Group by top-level folder vs root files.
    std::map<std::string, std::vector<std::string>> folder_groups;
    std::vector<std::string> root_files;
    for (const auto& f : gguf_files) {
        size_t slash = f.find('/');
        if (slash != std::string::npos && slash > 0) {
            folder_groups[f.substr(0, slash)].push_back(f);
        } else {
            root_files.push_back(f);
        }
    }

    // Folder-based (sharded) variants. The folder name itself is the
    // quant container; we try to extract a recognizable token, otherwise
    // we keep the folder name verbatim as the variant name.
    for (auto& kv : folder_groups) {
        const std::string& folder = kv.first;
        auto& files = kv.second;
        std::sort(files.begin(), files.end());

        GgufVariant v;
        std::string q;
        bool has_quant = extract_quant(folder, q);
        v.name = has_quant ? q : folder;
        v.quant = has_quant ? q : "";
        v.files = files;
        v.primary_file = files.front();
        v.sharded = true;
        for (const auto& f : files) v.size_bytes += size_of(f);
        result.variants.push_back(std::move(v));
    }

    // Root-file variants. Files are merged into one sharded variant only when
    // their names declare the same shard series, like
    // `model-Q4_K_M-00001-of-00003.gguf`. Sharing a quant token is not enough:
    // `Model-Q4_K_M.gguf` and `Model-Q4_K_M-imatrix.gguf` are separate models.
    static const std::regex shard_re(R"(^(.+)[-._]\d{5}-of-\d{5}\.gguf$)", std::regex::icase);
    std::sort(root_files.begin(), root_files.end());
    std::map<std::string, std::vector<std::string>> root_by_series;
    std::map<std::string, std::string> quant_of_series;
    std::map<std::string, int> series_per_quant;
    std::vector<std::string> root_unmatched;
    for (const auto& f : root_files) {
        std::string q;
        if (!extract_quant(f, q)) {
            root_unmatched.push_back(f);
            continue;
        }
        std::smatch m;
        std::string key = std::regex_match(f, m, shard_re) ? m[1].str() : f;
        if (root_by_series.find(key) == root_by_series.end()) {
            quant_of_series[key] = q;
            series_per_quant[q]++;
        }
        root_by_series[key].push_back(f);
    }
    for (auto& kv : root_by_series) {
        const std::string& quant = quant_of_series[kv.first];
        GgufVariant v;
        // Two variants can now share a quant token, so fall back to the primary
        // file's stem to keep every name in the list distinct. The quant is kept
        // separately: widening the name must not change where this variant sorts.
        v.name = series_per_quant[quant] == 1
                     ? quant
                     : kv.second.front().substr(0, kv.second.front().find_last_of('.'));
        v.quant = quant;
        v.files = kv.second;
        v.primary_file = kv.second.front();
        v.sharded = kv.second.size() > 1;
        for (const auto& f : kv.second) v.size_bytes += size_of(f);
        result.variants.push_back(std::move(v));
    }

    // Fall back to filename-named variants if nothing matched the regex (e.g.
    // a repo with a single `model.gguf` and no quant suffix at all).
    bool nothing_matched = result.variants.empty();
    if (nothing_matched) {
        for (const auto& f : root_unmatched) {
            GgufVariant v;
            v.name = f;
            v.primary_file = f;
            v.files = {f};
            v.size_bytes = size_of(f);
            result.variants.push_back(std::move(v));
        }
    }

    // Sort by quant priority then name. Ordering reads `quant`, never `name`:
    // `name` widens to a file stem when two variants share a quant, and a stem
    // is not a key in the priority table, so sorting on it silently demoted
    // every disambiguated variant into the "everything else" bucket — putting
    // Q8_0 ahead of Q4_K_M and making `pull --yes` take the wrong default.
    std::sort(result.variants.begin(), result.variants.end(),
              [](const GgufVariant& a, const GgufVariant& b) {
                  int pa = a.quant.empty() ? 100 : quant_priority(a.quant);
                  int pb = b.quant.empty() ? 100 : quant_priority(b.quant);
                  if (pa != pb) return pa < pb;
                  return a.name < b.name;
              });

    for (auto& variant : result.variants) {
        variant.draft_file = preferred_draft_companion(variant, draft_paths);
    }

    return result;
}

bool is_omni_collection_manifest(const nlohmann::json& manifest) {
    // value() throws on a non-string recipe, so check the type first
    return manifest.is_object() &&
        manifest.contains("recipe") && manifest["recipe"].is_string() &&
        is_omni_collection_recipe(manifest["recipe"].get<std::string>()) &&
        manifest.contains("components") && manifest["components"].is_array() &&
        !manifest["components"].empty() &&
        manifest.contains("models") && manifest["models"].is_array();
}

std::optional<nlohmann::json> classify_native_repository(
    const std::string& checkpoint,
    const std::string& registry_source,
    const std::string& task,
    const std::vector<std::string>& repo_files,
    const std::vector<std::pair<std::string, uint64_t>>& file_sizes) {
    const std::map<std::string, uint64_t> sizes(file_sizes.begin(), file_sizes.end());
    const auto size_of = [&sizes](const std::string& file) -> uint64_t {
        const auto it = sizes.find(file);
        return it == sizes.end() ? 0 : it->second;
    };
    const auto has_file = [&repo_files](const char* name) {
        return std::find(repo_files.begin(), repo_files.end(), name) != repo_files.end();
    };
    const bool has_gguf = std::any_of(repo_files.begin(), repo_files.end(), [](const std::string& f) {
        return ends_with(to_lower(f), ".gguf");
    });
    const std::string repo_name = filename_only(checkpoint);
    const std::string normalized_task = to_lower(task);

    std::vector<std::string> whisper_files;
    for (const auto& file : repo_files) {
        const std::string lower = to_lower(file);
        if (is_root_file(file) && lower.rfind("ggml-", 0) == 0 && ends_with(lower, ".bin")) {
            whisper_files.push_back(file);
        }
    }
    if (!has_gguf && !whisper_files.empty()) {
        std::sort(whisper_files.begin(), whisper_files.end(),
                  [&size_of](const std::string& a, const std::string& b) {
                      return size_of(a) != size_of(b) ? size_of(a) < size_of(b) : a < b;
                  });
        nlohmann::json variants = nlohmann::json::array();
        for (const auto& file : whisper_files) {
            variants.push_back(variant_json(file_stem(file).substr(5), file, {file}, size_of(file)));
        }
        return native_answer(checkpoint, registry_source, "whispercpp", "ggml", repo_name, {},
                             std::move(variants));
    }

    if (!normalized_task.empty() &&
        !registry_task_is_excluded(normalized_task, RegistrySearchKind::Image)) {
        nlohmann::json variants = nlohmann::json::array();
        if (has_gguf) {
            std::vector<std::string> checkpoints;
            for (const auto& file : repo_files) {
                if (ends_with(to_lower(file), ".gguf") && !looks_like_image_companion(file)) {
                    checkpoints.push_back(file);
                }
            }
            // sd.cpp loads one file, so a checkpoint split into shards is not offered.
            for (const auto& v : enumerate_gguf_variants(checkpoints, file_sizes).variants) {
                if (!v.sharded) variants.push_back(variant_json(v.name, v.primary_file, v.files, v.size_bytes));
            }
        } else {
            for (const auto& file : repo_files) {
                const std::string lower = to_lower(file);
                if (is_root_file(file) && !looks_like_image_companion(file) &&
                    (ends_with(lower, ".safetensors") || ends_with(lower, ".ckpt"))) {
                    variants.push_back(variant_json(file_stem(file), file, {file}, size_of(file)));
                }
            }
        }
        if (variants.empty()) return std::nullopt;
        return native_answer(checkpoint, registry_source, "sd-cpp", "diffusion", repo_name, {},
                             std::move(variants));
    }

    // vLLM serves chat models and resolves Hugging Face downloads only. A
    // diffusers pipeline also has config.json and safetensors, but declares
    // itself with model_index.json.
    const bool chat_task = normalized_task.empty() || normalized_task == "text-generation" ||
                           normalized_task == "image-text-to-text" ||
                           normalized_task == "conversational";
    const bool has_weights = std::any_of(repo_files.begin(), repo_files.end(), [](const std::string& f) {
        return is_root_file(f) && ends_with(to_lower(f), ".safetensors");
    });
    if (registry_source == "huggingface" && !has_gguf && chat_task && has_weights &&
        has_file("config.json") && !has_file("model_index.json")) {
        uint64_t total = 0;
        for (const auto& file : repo_files) total += size_of(file);
        std::vector<std::string> labels;
        if (normalized_task == "image-text-to-text") labels.push_back("vision");
        nlohmann::json out = native_answer(
            checkpoint, registry_source, "vllm", "safetensors", repo_name + "-vLLM", labels,
            nlohmann::json::array({variant_json("default", "config.json", repo_files, total)}));
        out["size"] = static_cast<double>(total) / 1e9;
        return out;
    }
    return std::nullopt;
}

nlohmann::json fetch_pull_variants(const models::ArtifactSourceResolver& resolver,
                                   const std::string& checkpoint,
                                   const std::string& registry_source,
                                   bool& not_found) {
    not_found = false;

    if (checkpoint.empty() || checkpoint.find('/') == std::string::npos) {
        throw std::runtime_error("checkpoint must be a repository id of the form 'owner/name'");
    }

    const auto source = parse_remote_registry_source(registry_source);
    models::ArtifactRef probe;
    probe.registry = source;
    probe.repo_id = checkpoint;
    const auto source_repository = resolver.repository_for(probe, models::SourcePlacement{});
    models::RepoListing repository;
    try {
        repository = source_repository->list(checkpoint);
    } catch (const RegistryNotFoundError&) {
        not_found = true;
        return {};
    }

    const auto headers = source_repository->auth_headers();
    std::vector<std::string> repo_files;
    std::vector<std::pair<std::string, uint64_t>> file_sizes;
    for (const auto& file : repository.files) {
        if (file.directory) continue;
        repo_files.push_back(file.path);
        if (file.size > 0) file_sizes.emplace_back(file.path, file.size);
    }

    // Detect repo kind: GGUF (existing path) vs ONNX RyzenAI vs unknown.
    // ONNX RyzenAI repos contain `.onnx` files plus a `genai_config.json`
    // (the OGA runtime config). They are pulled as a single unit — no
    // sub-variant selection — and use the `ryzenai-llm` recipe.
    bool has_gguf = false;
    bool has_onnx = false;
    bool has_genai_config = false;
    uint64_t total_repo_size = 0;
    for (const auto& f : repo_files) {
        std::string lf = to_lower(f);
        if (ends_with(lf, ".gguf")) has_gguf = true;
        if (ends_with(lf, ".onnx")) has_onnx = true;
        if (lf == "genai_config.json" ||
            (lf.size() > 18 && ends_with(lf, "/genai_config.json"))) {
            has_genai_config = true;
        }
    }
    for (const auto& kv : file_sizes) total_repo_size += kv.second;

    // Suggested name = component after the last '/'.
    std::string suggested_name = checkpoint;
    {
        size_t slash = checkpoint.find_last_of('/');
        if (slash != std::string::npos) suggested_name = checkpoint.substr(slash + 1);
    }

    // Loom bundle branch: the card and its lock name GGUFs in other repositories,
    // which the loom recipe pulls itself, so the bundle is one unit.
    const auto has_file = [&](const char* name) {
        return std::find(repo_files.begin(), repo_files.end(), name) != repo_files.end();
    };
    if (has_file(backends::loom::kCardFile) && has_file(backends::loom::kLockFile)) {
        if (source != models::huggingface_descriptor().id) {
            throw std::runtime_error("Loom bundles download from Hugging Face only");
        }
        const auto read_bundle_json = [&](const char* name) {
            for (const auto& kv : file_sizes) {
                if (kv.first == name && kv.second > backends::loom::kMaxMetadataBytes) {
                    throw std::runtime_error(std::string("'") + name + "' in repository " +
                                             checkpoint + " is too large to be a Loom bundle file");
                }
            }
            const std::string url = source_repository->file_url(
                models::RepoRef{checkpoint, models::Revision{repository.download_revision, false}, name});
            const auto response =
                HttpClient::get(url, headers, 0, utils::HttpSecurityPolicy::ExternalHttpsOnly,
                                static_cast<size_t>(backends::loom::kMaxMetadataBytes));
            if (response.status_code != 200) {
                throw std::runtime_error(std::string("Failed to read '") + name + "' from repository " +
                                         checkpoint + " (HTTP " +
                                         std::to_string(response.status_code) + ")");
            }
            return JsonUtils::parse(response.body);
        };
        const nlohmann::json card = read_bundle_json(backends::loom::kCardFile);
        const nlohmann::json lock = read_bundle_json(backends::loom::kLockFile);
        (void)backends::loom::plan_bundle(card, lock);
        const nlohmann::json info = has_file(backends::loom::kInfoFile)
                                        ? read_bundle_json(backends::loom::kInfoFile)
                                        : nlohmann::json::object();
        const std::string name = backends::loom::suggested_name(checkpoint, card);
        const uint64_t size_bytes = total_repo_size + backends::loom::locked_bytes(lock);

        nlohmann::json vj;
        vj["name"] = "default";
        vj["primary_file"] = backends::loom::kCardFile;
        vj["files"] = repo_files;
        vj["sharded"] = false;
        vj["size_bytes"] = size_bytes;

        nlohmann::json out;
        out["checkpoint"] = checkpoint;
        out["source"] = remote_registry_source_name(source);
        out["recipe"] = backends::loom::descriptor.recipe;
        out["repo_kind"] = "loom";
        out["suggested_name"] = name;
        out["suggested_labels"] = backends::loom::suggested_labels(info, name);
        out["mmproj_files"] = nlohmann::json::array();
        out["draft_files"] = nlohmann::json::array();
        out["variants"] = nlohmann::json::array({vj});
        out["size"] = static_cast<double>(size_bytes) / 1e9;
        return out;
    }

    // ONNX RyzenAI branch: synthesize a 1-element variant set.
    if (!has_gguf && has_onnx && has_genai_config) {
        nlohmann::json vj;
        vj["name"] = "default";
        vj["primary_file"] = "genai_config.json";
        vj["files"] = repo_files;
        vj["sharded"] = repo_files.size() > 1;
        vj["size_bytes"] = total_repo_size;

        std::vector<std::string> labels;
        backends::ensure_deployment_label(labels, "ryzenai-llm");

        nlohmann::json out;
        out["checkpoint"] = checkpoint;
        out["source"] = remote_registry_source_name(source);
        out["recipe"] = "ryzenai-llm";
        out["repo_kind"] = "onnx-ryzenai";
        out["suggested_name"] = suggested_name;
        out["suggested_labels"] = labels;
        out["mmproj_files"] = nlohmann::json::array();
        out["draft_files"] = nlohmann::json::array();
        out["variants"] = nlohmann::json::array({vj});
        return out;
    }

    // Omni collection branch. This function only INSPECTS the repo and reports
    // what it is — it never downloads anything to disk. A repo published from
    // `lemonade export` carries its collection manifest as <RepoName>.json (see
    // "Share a collection" in the custom models guide). The filename is the
    // discovery key; the content is read here only to confirm it really is a
    // collection manifest (a same-named file that is not a manifest is an error,
    // not a fall-through). The manifest itself is NOT returned — /pull downloads
    // it to disk as the actual pull step, exactly as the .gguf is pulled for a
    // regular model.
    const std::string manifest_filename = suggested_name + ".json";
    if (!has_gguf &&
        std::find(repo_files.begin(), repo_files.end(), manifest_filename) != repo_files.end()) {
        // Manifests are small (KBs); refuse to inspect absurdly large files.
        static constexpr uint64_t kMaxManifestBytes = 5ull * 1024 * 1024;
        for (const auto& kv : file_sizes) {
            if (kv.first == manifest_filename && kv.second > kMaxManifestBytes) {
                throw std::invalid_argument(
                    "Repository " + checkpoint + " contains '" + manifest_filename +
                    "' but it is too large to be a Lemonade Omni collection manifest");
            }
        }

        std::string manifest_url = source_repository->file_url(
            models::RepoRef{checkpoint, models::Revision{repository.download_revision, false},
                            manifest_filename});
        auto manifest_response = HttpClient::get(manifest_url, headers);
        if (manifest_response.status_code != 200) {
            throw std::runtime_error(
                "Failed to read '" + manifest_filename + "' from repository " + checkpoint +
                " (HTTP " + std::to_string(manifest_response.status_code) + ")");
        }

        nlohmann::json manifest;
        try {
            manifest = JsonUtils::parse(manifest_response.body);
        } catch (const std::exception&) {
            manifest = nlohmann::json();
        }
        if (!is_omni_collection_manifest(manifest)) {
            throw std::invalid_argument(
                "Repository " + checkpoint + " contains '" + manifest_filename +
                "' but it is not a Lemonade Omni collection manifest (expected an exported "
                "collection JSON with recipe \"collection.omni\", a non-empty 'components' "
                "array, and a 'models' array)");
        }

        std::vector<std::string> labels;
        backends::ensure_deployment_label(labels, "collection.omni");

        // Inspection result only: what it is, its name, and (for the CLI's
        // display line) its size and component count. The manifest content is
        // deliberately omitted — /pull re-downloads it to disk.
        nlohmann::json out;
        out["checkpoint"] = checkpoint;
        out["source"] = remote_registry_source_name(source);
        out["recipe"] = "collection.omni";
        out["repo_kind"] = "collection";
        out["suggested_name"] = suggested_name;
        out["suggested_labels"] = labels;
        out["mmproj_files"] = nlohmann::json::array();
        out["draft_files"] = nlohmann::json::array();
        out["variants"] = nlohmann::json::array();
        if (manifest.contains("size") && manifest["size"].is_number()) {
            out["size"] = manifest["size"];
        }
        out["component_count"] = manifest["components"].size();
        return out;
    }

    if (auto native = classify_native_repository(
            checkpoint, remote_registry_source_name(source),
            normalize_registry_search_result(source, repository.raw_metadata).task,
            repo_files, file_sizes)) {
        return *native;
    }

    auto vset = enumerate_gguf_variants(repo_files, file_sizes);
    if (vset.variants.empty()) {
        throw std::invalid_argument(
            "No supported model files found in repository " + checkpoint +
            ". Supported repository types: GGUF models (*.gguf), ONNX RyzenAI models, "
            "Lemonade Omni collections (a '" + manifest_filename +
            "' manifest exported by 'lemonade export'), whisper.cpp models (ggml-*.bin), "
            "single-file image checkpoints, and Hugging Face safetensors chat models for vLLM");
    }

    nlohmann::json compatibility_metadata = repository.raw_metadata;
    std::optional<nlohmann::json> expanded_metadata;
    if (source == models::huggingface_descriptor().id) {
        expanded_metadata = fetch_huggingface_compatibility_metadata(
            checkpoint, repository.revision.id);
    }
    if (expanded_metadata) {
        for (const char* field : {"gguf", "pipeline_tag"}) {
            auto value = expanded_metadata->find(field);
            if (value != expanded_metadata->end()) {
                compatibility_metadata[field] = *value;
            }
        }
    }
    const std::string incompatibility = llamacpp_gguf_incompatibility(
        compatibility_metadata, remote_registry_source_name(source));
    if (!incompatibility.empty()) {
        throw std::invalid_argument(
            "Repository " + checkpoint + " is not compatible with llama.cpp: " +
            incompatibility);
    }

    // Suggested labels. These are what the client previews before confirming
    // the pull, so they run through the same stamper that /pull applies at
    // registration; otherwise the preview and the registered model disagree.
    std::vector<std::string> labels;
    if (!vset.mmproj_files.empty()) add_label_once(labels, "vision");
    const auto draft_variant = std::find_if(
        vset.variants.begin(), vset.variants.end(),
        [](const GgufVariant& variant) { return !variant.draft_file.empty(); });
    if (draft_variant != vset.variants.end()) {
        switch (draft_kind(draft_variant->draft_file)) {
            case DraftKind::Mtp: add_label_once(labels, "mtp"); break;
            case DraftKind::Dflash: add_label_once(labels, "dflash"); break;
            case DraftKind::None: break;
        }
    }
    {
        std::string id_lower = to_lower(checkpoint);
        if (id_lower.find("embed") != std::string::npos) add_label_once(labels, "embeddings");
        if (id_lower.find("rerank") != std::string::npos) add_label_once(labels, "reranking");
    }
    backends::ensure_deployment_label(labels, "llamacpp");

    nlohmann::json out;
    out["checkpoint"] = checkpoint;
    out["source"] = remote_registry_source_name(source);
    out["recipe"] = "llamacpp";
    out["repo_kind"] = "gguf";
    out["suggested_name"] = suggested_name;
    out["suggested_labels"] = labels;
    out["mmproj_files"] = vset.mmproj_files;
    out["draft_files"] = vset.draft_files;

    nlohmann::json variants_json = nlohmann::json::array();
    for (const auto& v : vset.variants) {
        nlohmann::json vj;
        vj["name"] = v.name;
        vj["primary_file"] = v.primary_file;
        if (!v.draft_file.empty()) vj["draft_file"] = v.draft_file;
        vj["files"] = v.files;
        vj["sharded"] = v.sharded;
        vj["size_bytes"] = v.size_bytes;
        variants_json.push_back(std::move(vj));
    }
    out["variants"] = std::move(variants_json);
    return out;
}

std::string llamacpp_gguf_incompatibility(
    const nlohmann::json& repository_metadata,
    const std::string& registry_source) {
    const std::string normalized_source = to_lower(registry_source);
    if (!normalized_source.empty() &&
        normalized_source != "huggingface" && normalized_source != "hf") {
        return {};
    }

    auto task_it = repository_metadata.find("pipeline_tag");
    if (task_it != repository_metadata.end() && task_it->is_string()) {
        const std::string task = task_it->get<std::string>();
        if (registry_task_is_excluded(task)) {
            return "repository task '" + task + "' requires a different backend";
        }
    }

    auto gguf_it = repository_metadata.find("gguf");
    if (gguf_it == repository_metadata.end() || !gguf_it->is_object()) {
        return {};
    }

    auto architecture_it = gguf_it->find("architecture");
    if (architecture_it == gguf_it->end() || !architecture_it->is_string() ||
        architecture_it->get_ref<const std::string&>().empty() ||
        std::all_of(architecture_it->get_ref<const std::string&>().begin(),
                    architecture_it->get_ref<const std::string&>().end(),
                    [](unsigned char c) { return std::isspace(c); })) {
        return "GGUF metadata does not declare a model architecture";
    }

    const std::string architecture = architecture_it->get<std::string>();
    if (!llamacpp_architecture_is_supported_by_all_backends(architecture)) {
        return "GGUF architecture '" + architecture +
               "' is not supported by Lemonade's shipped llama.cpp backends";
    }

    return {};
}

}  // namespace lemon
