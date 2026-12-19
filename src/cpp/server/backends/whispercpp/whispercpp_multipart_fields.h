#pragma once

#include "lemon/backends/configured/multipart_audio_fields.h"

namespace lemon {
namespace backends {
namespace whispercpp {
namespace detail {

inline std::vector<utils::MultipartField> build_multipart_fields(
    utils::MultipartField audio_file,
    const nlohmann::json& params,
    bool translate) {
    return configured::build_transcription_multipart_fields(std::move(audio_file), params, translate);
}

}  // namespace detail
}  // namespace whispercpp
}  // namespace backends
}  // namespace lemon
