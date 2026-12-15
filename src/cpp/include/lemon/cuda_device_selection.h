#pragma once

#include <lemon/system_info.h>

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <stdexcept>
#include <string>
#include <vector>

namespace lemon {

inline std::string cuda_uuid_ascii_lower(std::string value) {
    std::transform(value.begin(), value.end(), value.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    return value;
}

// llama.cpp's --device accepts runtime names, not stable NVIDIA UUIDs. Detect
// UUIDs in any list position so a mixed ordinal/UUID list is never half-resolved.
inline bool has_cuda_uuid_selection(const std::string& selection) {
    const auto lower = cuda_uuid_ascii_lower(selection);
    for (std::size_t begin = 0; ; ) {
        if (lower.compare(begin, 4, "gpu-") == 0) return true;
        const auto comma = lower.find(',', begin);
        if (comma == std::string::npos) return false;
        begin = comma + 1;
    }
}

struct CudaUuidSelection {
    std::string visible_devices;
    std::string llama_devices;
    std::vector<std::size_t> positions;  // Indices into the supplied GPUInfo list.
};

// Resolve the full stable IDs reported by system-info. Restrict the child CUDA
// runtime to those physical devices in request order; its ordinals then start at
// zero, regardless of NVML indices or the driver's default enumeration order.
// As with other explicit CUDA selectors, this takes precedence over an inherited
// CUDA_VISIBLE_DEVICES. The caller must not modify the parent environment.
inline CudaUuidSelection resolve_cuda_uuid_selection(
        const std::string& selection, const std::vector<GPUInfo>& gpus) {
    CudaUuidSelection result;
    for (std::size_t begin = 0; ; ) {
        const auto comma = selection.find(',', begin);
        const auto token = selection.substr(begin, comma == std::string::npos
                                                   ? comma : comma - begin);
        const auto wanted = cuda_uuid_ascii_lower(token);
        if (wanted.rfind("gpu-", 0) != 0 || wanted.size() == 4) {
            throw std::invalid_argument("Invalid CUDA UUID selection '" + selection +
                                        "': use GPU UUIDs or CUDA ordinals, not a mixture");
        }
        std::size_t match = gpus.size();
        for (std::size_t i = 0; i < gpus.size(); ++i) {
            const auto& gpu = gpus[i];
            if (!gpu.available || gpu.driver_missing ||
                cuda_uuid_ascii_lower(gpu.uuid) != wanted) continue;
            if (match != gpus.size()) {
                throw std::invalid_argument("Ambiguous CUDA GPU UUID: " + token);
            }
            match = i;
        }
        if (match == gpus.size()) {
            throw std::invalid_argument("Selected GPU " + token + " is not available on this server");
        }
        if (std::find(result.positions.begin(), result.positions.end(), match) !=
            result.positions.end()) {
            throw std::invalid_argument("Duplicate CUDA GPU selection: " + token);
        }
        if (!result.positions.empty()) {
            result.visible_devices += ',';
            result.llama_devices += ',';
        }
        result.visible_devices += gpus[match].uuid;
        result.llama_devices += "CUDA" + std::to_string(result.positions.size());
        result.positions.push_back(match);
        if (comma == std::string::npos) break;
        begin = comma + 1;
    }

    // Match the existing single-GPU CUDA selection workaround: some Blackwell
    // driver versions reject a UUID mask even though ordinal 0 works.
    if (result.positions.size() == 1 && gpus[result.positions.front()].index == 0 &&
        std::count_if(gpus.begin(), gpus.end(), [](const GPUInfo& gpu) {
            return gpu.available && !gpu.driver_missing;
        }) == 1) {
        result.visible_devices = "0";
    }
    return result;
}

} // namespace lemon
