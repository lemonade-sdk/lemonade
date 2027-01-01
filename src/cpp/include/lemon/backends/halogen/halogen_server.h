#pragma once

#include "lemon/backends/backend_registry.h"
#include "lemon/utils/cancel_token.h"
#include "lemon/wrapped_server.h"

#include <cstdint>
#include <filesystem>
#include <map>
#include <set>
#include <string>
#include <vector>

namespace lemon {
namespace models {
struct RepoListing;
}

namespace backends {

class HalogenServer : public WrappedServer {
public:
    HalogenServer(const std::string& log_level, ModelManager* model_manager,
                  BackendManager* backend_manager);
    ~HalogenServer() override;

    // #4505: the descriptor pins the recipe to ExclusiveHost because halogen
    // owns the machine by default; a per-model "slot_policy" option relaxes it
    // for checkpoints that fit alongside other local servers. Guard on
    // has_option(): descriptor defaults ladder into one global defaults table,
    // so an unset knob must not resolve via string_option().
    SlotPolicy effective_slot_policy(const RecipeOptions& options) const override {
        if (options.has_option("slot_policy")) {
            if (const auto value = options.string_option("slot_policy")) {
                if (const auto policy = slot_policy_option_value(*value)) {
                    return *policy;
                }
            }
        }
        return descriptor_ ? descriptor_->slot_policy : SlotPolicy::Standard;
    }

    void load(const std::string& model_name, const ModelInfo& model_info,
              const RecipeOptions& options, bool do_not_upgrade = false) override;
    void unload() override;

    json chat_completion(const json& request) override;
    json completion(const json& request) override;
    json responses(const json& request) override;
};

namespace halogen {
// The first kernel check that fails for the gfx1151 KFD node whose
// `properties` file reads as given, or nullopt when both pass.
std::optional<utils::SetupFailure> check_kfd_node(const std::string& properties);

// A folder file as it was while it was verified, and the listed hash it
// matched (empty when the listing gave only a size).
struct FileObservation {
    std::uint64_t size = 0;
    long long mtime = 0;
    std::string hash;
};

struct LocalCopyPlan {
    std::filesystem::path dir;          // empty when no folder is read
    std::vector<std::string> reused;    // checkpoint types read from dir
    std::vector<std::string> download;  // checkpoint types fetched into models_dir
    std::map<std::string, FileObservation> observed;  // per reused type
};

// Where a pull takes each checkpoint from. The folder is the one under
// extra_root (or extra_root itself), outside the repository caches of
// models_root, whose main file matches the listing or, when none does,
// recorded_dir, the folder the last pull read. A tokenizer/ set moves as one:
// from models_dir when all of it is in managed_complete, else from the folder
// when all of it matches there, else from a download. A file the listing gives
// neither a hash nor a size for is downloaded. recorded_files, keyed by path in
// the repository, is what the last pull verified in recorded_dir: a file still
// as it was then, checked against the same hash, is not hashed again. Throws
// TransferError when cancel fires.
LocalCopyPlan plan_local_copy(const ModelInfo& info, const models::RepoListing& listing,
                              const std::filesystem::path& extra_root,
                              const std::filesystem::path& models_root,
                              const std::filesystem::path& recorded_dir,
                              const std::set<std::string>& managed_complete,
                              const std::map<std::string, FileObservation>& recorded_files = {},
                              const utils::CancelToken& cancel = {});

std::unique_ptr<WrappedServer> create(const BackendContext& ctx);
const BackendSpec* spec();
const BackendOps* ops();
constexpr uint32_t capabilities() { return capability_mask_of<HalogenServer>(); }
}  // namespace halogen

}  // namespace backends
}  // namespace lemon
