#pragma once

#include "lemon/backends/backend_ops.h"
#include "lemon/utils/cancel_token.h"

#include <cstdint>
#include <filesystem>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <vector>

namespace lemon {
namespace models {
struct RepoListing;
}

namespace backends::halogen {

std::optional<utils::SetupFailure> check_kfd_node(const std::string& properties);

struct FileObservation {
    std::uint64_t size = 0;
    long long mtime = 0;
    std::string hash;
};

struct LocalCopyPlan {
    std::filesystem::path dir;
    std::vector<std::string> reused;
    std::vector<std::string> download;
    std::map<std::string, FileObservation> observed;
};

LocalCopyPlan plan_local_copy(const ModelInfo& info, const models::RepoListing& listing,
                              const std::filesystem::path& extra_root,
                              const std::filesystem::path& models_root,
                              const std::filesystem::path& recorded_dir,
                              const std::set<std::string>& managed_complete,
                              const std::map<std::string, FileObservation>& recorded_files = {},
                              const utils::CancelToken& cancel = {});

const BackendOps& local_dir_ops();

}
}
