#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

namespace lemon {

namespace models {
class ArtifactSourceResolver;
}  // namespace models


// Single GGUF variant detected in a remote model registry repository.
struct GgufVariant {
    // Display label and selector. Callers pull `checkpoint:name`, so this must
    // stay unique within a repository — when two variants share a quant it
    // widens to the file stem. Do NOT sort on it; use `quant` for that.
    std::string name;
    // Quant token this variant was grouped under (e.g. "Q4_K_M"), independent of
    // how `name` was disambiguated. Empty when no quant could be recognized.
    std::string quant;
    std::string primary_file;  // First file (lexicographic) representing this variant.
    // Repository-relative speculative draft companion selected for this main variant.
    // Empty when no single draft mechanism can be selected safely.
    std::string draft_file;
    std::vector<std::string> files;  // All files belonging to this variant.
    bool sharded = false;
    uint64_t size_bytes = 0;   // Sum of file sizes (0 if unknown).
};

// Result of enumerating GGUF variants in a registry file listing.
struct GgufVariantSet {
    std::vector<GgufVariant> variants;
    std::vector<std::string> mmproj_files;  // Bare filenames of mmproj-*.gguf files.
    std::vector<std::string> draft_files;   // Bare filenames of recognized draft GGUF companions.
};

std::string gguf_quant_token(const std::string& name);

// Enumerate GGUF variants from a normalized repository file list.
//
// `repo_files` is the normalized path list returned by the selected registry. `file_sizes` is an optional map (rfilename -> size in bytes) used to
// populate per-variant size totals; missing entries are treated as 0.
//
// Mirrors the JS logic in src/app/src/renderer/ModelManager.tsx detectBackend()
// for the GGUF branch.
GgufVariantSet enumerate_gguf_variants(
    const std::vector<std::string>& repo_files,
    const std::vector<std::pair<std::string, uint64_t>>& file_sizes = {});

std::string llamacpp_gguf_incompatibility(
    const nlohmann::json& repository_metadata,
    const std::string& registry_source);

// True when `manifest` has the shape of an exported Lemonade Omni collection:
// recipe "collection.omni", a non-empty `components` array and a `models` array.
bool is_omni_collection_manifest(const nlohmann::json& manifest);

// The /pull/variants answer for a repository whose backend is not llama.cpp,
// judged from its files and provider task: whisper.cpp `ggml-*.bin` weights, a
// single-file sd.cpp checkpoint in an image repository, or a transformers
// safetensors model that vLLM serves (Hugging Face only, the one registry vLLM
// downloads from). nullopt when the repository is none of these.
std::optional<nlohmann::json> classify_native_repository(
    const std::string& checkpoint,
    const std::string& registry_source,
    const std::string& task,
    const std::vector<std::string>& repo_files,
    const std::vector<std::pair<std::string, uint64_t>>& file_sizes);

// Build the JSON response body for GET /api/v{0,1}/pull/variants.
//
// Queries the selected registry, runs `enumerate_gguf_variants`,
// derives suggested labels from the repo id, and returns the response JSON.
// Throws std::runtime_error on transport failure; sets `not_found` true if
// the registry reports a missing/inaccessible repo so the caller can return HTTP 404.
nlohmann::json fetch_pull_variants(const models::ArtifactSourceResolver& resolver,
                                   const std::string& checkpoint,
                                   const std::string& registry_source,
                                   bool& not_found);

inline nlohmann::json fetch_pull_variants(const models::ArtifactSourceResolver& resolver,
                                          const std::string& checkpoint, bool& not_found) {
    return fetch_pull_variants(resolver, checkpoint, "huggingface", not_found);
}

}  // namespace lemon
