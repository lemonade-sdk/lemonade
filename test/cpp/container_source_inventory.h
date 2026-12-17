#pragma once

#include "backend_definition_exports_internal.h"

#include <set>
#include <string>

namespace lemon::backends {

inline std::set<std::string> expected_container_source_ids() {
    return {"ds4_rocm", "gufo", "halobox", "halogen", "hrx", "llamacpp", "nathanw", "rocmfpx"};
}

inline std::set<std::string> current_container_source_ids() {
    std::set<std::string> ids;
    for (const auto& source : embedded_v2_sources()) ids.insert(source.key.id);
    return ids;
}

}
