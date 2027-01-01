#pragma once

#include <string>
#include <vector>

#include "lemon/model_types.h"

namespace lemon {
namespace backends {

struct FLMArgResolution {
    std::vector<std::string> args;
};

// Where flm finds the weights: under a tag of its own catalog, or in a model folder
// the user supplied, which flm cannot run without being told the model family.
enum class FlmModelSource { Catalog, Folder };

FLMArgResolution resolve_flm_args(const std::string& flm_args, int ctx_size,
                                  FlmModelSource source = FlmModelSource::Catalog);

// Build the managed server command, including validated user arguments.
std::vector<std::string> build_flm_serve_args(ModelType model_type,
                                              const std::string& checkpoint,
                                              int ctx_size, int port,
                                              const FLMArgResolution& resolution,
                                              FlmModelSource source = FlmModelSource::Catalog);

} // namespace backends
} // namespace lemon
