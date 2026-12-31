#pragma once

#include "lemon/backends/backend_registry.h"
#include "lemon/server_capabilities.h"

#include <cstdint>
#include <memory>
#include <set>
#include <string>

namespace lemon::backends {

struct ConfiguredBackendEntry;

}

namespace lemon::backends::thenoise {

inline const std::set<std::string>& reserved_custom_arg_flags() {
    static const std::set<std::string> flags = {
        "--dit", "--dit-low", "--text-encoder", "--vae", "--audio-vae", "--spatial-upscaler",
        "--text-projection", "--host", "--port", "--cache-dir", "--lora-dir", "--upscaler-dir",
    };
    return flags;
}

std::shared_ptr<const ConfiguredBackendEntry> configured_entry();
std::unique_ptr<WrappedServer> create(const BackendContext& ctx);
const BackendSpec* spec();
const BackendOps* ops();
constexpr uint32_t capabilities() { return CAP_IMAGE | CAP_UPSCALE | CAP_MODEL_3D; }

}
