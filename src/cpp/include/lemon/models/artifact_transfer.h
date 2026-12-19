#pragma once

#include <lemon/models/download_progress.h>
#include <lemon/utils/cancel_token.h>
#include <lemon/utils/http_security_policy.h>

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <nlohmann/json.hpp>
#include <stdexcept>
#include <string>
#include <vector>

namespace lemon {
namespace models {

std::string path_from_file_url(const std::string& url);

struct DownloadFile {
    std::string name;
    std::string url;
    std::uint64_t size = 0;
    std::string expected_hash_algorithm;
    std::string expected_hash;
    std::string download_path;  // Empty uses the plan's target directory.
    bool private_partial = false;
};

struct DownloadPlan {
    std::string download_path;
    std::vector<DownloadFile> files;
};

// Reads the manifest written by the registry download path.
DownloadPlan download_plan_from_manifest(const nlohmann::json& manifest);

// `cancelled` distinguishes a client cancel from a transfer failure. A token
// answered before or during a file throws this; the token is the only thing
// that can stop a plan.
class TransferError : public std::runtime_error {
public:
    explicit TransferError(const std::string& message, bool cancelled = false,
                           bool filesystem_error = false)
        : std::runtime_error(message), cancelled(cancelled),
          filesystem_error(filesystem_error) {}

    bool cancelled;
    bool filesystem_error;
};

// Reports bytes. Returning false — the listener's client is gone — aborts the
// transfer, as the token does.
using ByteProgress = std::function<bool(std::size_t downloaded, std::size_t total)>;

// One scheme per implementation; space, progress and cancel live in ArtifactTransfer.
class FileTransfer {
public:
    virtual ~FileTransfer() = default;

    virtual bool handles(const std::string& url) const = 0;

    // Returns the bytes moved, zero when the target was already complete.
    // A cancellation throws TransferError with cancelled set.
    virtual std::uint64_t transfer(const DownloadFile& file,
                                   const std::string& target_dir,
                                   const std::map<std::string, std::string>& headers,
                                   const ByteProgress& progress,
                                   const utils::CancelToken& cancel) const = 0;
};

class HttpFileTransfer : public FileTransfer {
public:
    // The trust boundary for every URL this transfer reads. Tests stand a
    // loopback server in for a registry; production stays HTTPS-only.
    explicit HttpFileTransfer(
        utils::HttpSecurityPolicy policy = utils::HttpSecurityPolicy::ExternalHttpsOnly)
        : policy_(policy) {}

    bool handles(const std::string& url) const override;
    std::uint64_t transfer(const DownloadFile& file,
                           const std::string& target_dir,
                           const std::map<std::string, std::string>& headers,
                           const ByteProgress& progress,
                           const utils::CancelToken& cancel) const override;

  private:
    utils::HttpSecurityPolicy policy_;
};

// No retries: a short read is a disk error. The source is never modified.
class LocalCopyFileTransfer : public FileTransfer {
public:
    static std::uint64_t copy_from(const std::filesystem::path& source, const DownloadFile& file,
                                   const std::string& target_dir, const ByteProgress& progress,
                                   const utils::CancelToken& cancel);

    bool handles(const std::string& url) const override;
    std::uint64_t transfer(const DownloadFile& file,
                           const std::string& target_dir,
                           const std::map<std::string, std::string>& headers,
                           const ByteProgress& progress,
                           const utils::CancelToken& cancel) const override;
};

// One filesystem that a plan writes to, and what it still needs.
struct FilesystemRequirement {
    std::string target_path;
    std::uint64_t bytes_needed = 0;
    std::uint64_t bytes_available = 0;
};

// Still to write, crediting bytes on disk; same-filesystem targets fold.
std::vector<FilesystemRequirement> plan_filesystem_requirements(const DownloadPlan& plan);

// The one place a plan is executed: space, dispatch, progress, cancel, verify.
class ArtifactTransfer {
public:
    explicit ArtifactTransfer(std::vector<std::unique_ptr<FileTransfer>> transfers);

    static ArtifactTransfer with_default_transfers(
        utils::HttpSecurityPolicy policy = utils::HttpSecurityPolicy::ExternalHttpsOnly);
    static bool is_resumable_partial(const std::filesystem::directory_entry& entry);
    static std::filesystem::path partial_path(std::filesystem::path path);

    // Per call, never on the plan, so credentials cannot be logged with it.
    // The token and a progress callback returning false both cancel, before each
    // file and inside every transfer.
    void execute(const DownloadPlan& plan,
                 const std::map<std::string, std::string>& headers,
                 DownloadProgressCallback progress,
                 const utils::CancelToken& cancel) const;

private:
    std::vector<std::unique_ptr<FileTransfer>> transfers_;
};

}  // namespace models
}  // namespace lemon
