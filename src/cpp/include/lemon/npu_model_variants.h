#pragma once

#include <string>
#include <utility>

#include <nlohmann/json.hpp>

namespace lemon {

// Resolve once before any path, download or metadata lookup. Compiled NPU
// packages cannot fall back across families, even with model filtering off.
inline void select_npu_variants(nlohmann::json& models, const std::string& family) {
    for (auto it = models.begin(); it != models.end();) {
        auto variants = it->find("npu_variants");
        if (variants != it->end()) {
            auto selected = variants->find(family);
            if (selected == variants->end() || !selected->is_object()) {
                it = models.erase(it);
                continue;
            }
            auto overrides = std::move(*selected);
            it->erase(variants);
            it->merge_patch(overrides);
        }
        ++it;
    }
}

}  // namespace lemon
