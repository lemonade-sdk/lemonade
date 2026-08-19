#pragma once

#include <lemon/models/download_progress.h>
#include <lemon/models/registry_id.h>
#include <lemon/utils/cancel_token.h>

#include <filesystem>
#include <functional>
#include <stdexcept>
#include <string>

namespace lemon {

struct ModelInfo;

namespace models {

struct DownloadPlan;
class FetchableRepository;
struct RepoListing;

// Whether `path` holds the expected digest. The engine remembers what it verified, so a file
// that has not changed since is not read again. `mismatch` tells wrong content from a failed read.
using DigestCheck = std::function<bool(const std::string& name, const std::filesystem::path& path,
                                       const std::string& algorithm, const std::string& hash,
                                       std::string& error, bool* mismatch)>;

struct RegistryPlanContext {
    const FetchableRepository& repository;
    const RepoListing& listing;
    std::string snapshot;
    std::string previous;
    bool managed;
    const utils::CancelToken& cancel;
    const DigestCheck& verify_digest;
};

class ArtifactIntegrityError : public std::runtime_error {
  public:
    using std::runtime_error::runtime_error;
};

// Some repositories describe additional files in a manifest that must be fetched first.
// A provider belongs to one pull. The engine executes both plans in the same snapshot.
class RegistryPlanProvider {
  public:
    virtual ~RegistryPlanProvider() = default;
    virtual bool managed_only() const = 0;
    virtual DownloadPlan metadata(const RegistryPlanContext&) const = 0;
    virtual DownloadPlan payload(const RegistryPlanContext&) = 0;
    virtual void verify(const std::string& snapshot, const DigestCheck& verify_digest) const = 0;
};

class ArtifactFetchService {
  public:
    virtual ~ArtifactFetchService() = default;

    // The registry a pull of this model reads: an explicit request wins over the
    // registry the model was registered with.
    virtual RegistryId download_source_for(const ModelInfo& info) const = 0;

    // The shared registry download: space check, transfer, verify, progress.
    virtual void fetch_registry_artifacts(const ModelInfo& info,
                                          DownloadProgressCallback progress,
                                          const utils::CancelToken& cancel,
                                          RegistryPlanProvider* provider = nullptr) = 0;
};

}  // namespace models
}  // namespace lemon
