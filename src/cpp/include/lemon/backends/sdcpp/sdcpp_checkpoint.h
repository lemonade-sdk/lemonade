#pragma once

#include <string>
#include <vector>

namespace lemon {
namespace backends {
namespace sdcpp {

// Clients find the missing roles after this text in a failed load's message.
inline constexpr char kMissingCompanionsMarker[] = "missing companion checkpoints: ";

// The companion checkpoints, `text_encoder` and `vae`, that sd.cpp needs beside
// a single image checkpoint, judged from the tensor names in the file. An
// all-in-one Stable Diffusion checkpoint carries its VAE and text encoder; a
// diffusion-only file such as FLUX, Qwen-Image or Wan carries neither. Empty
// when the file has both, or is not safetensors or GGUF and so cannot be read.
std::vector<std::string> missing_companions(const std::string& checkpoint_path);

}  // namespace sdcpp
}  // namespace backends
}  // namespace lemon
