// The Halogen backend reading a model from an `hf download --local-dir` copy under
// extra_models_dir: which folder a pull reads, what it verifies, what it records,
// and what a delete leaves.

#include "lemon/backends/backend_ops.h"
#include "lemon/backends/backend_registry.h"
#include "lemon/backends/halogen/halogen_server.h"
#include "lemon/backends/hf_cache_util.h"
#include "lemon/model_manager.h"
#include "lemon/models/artifact_fetch.h"
#include "lemon/models/artifact_ref.h"
#include "lemon/models/artifact_transfer.h"
#include "lemon/models/fetchable_repository.h"
#include "lemon/runtime_config.h"
#include "lemon/utils/http_client.h"
#include "lemon/utils/json_utils.h"
#include "lemon/utils/path_utils.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <map>
#include <set>
#include <stdexcept>
#include <string>
#include <vector>

#ifndef _WIN32
#include <unistd.h>
#endif

namespace halogen_local_dir {

namespace fs = std::filesystem;
using lemon::ModelInfo;
using lemon::utils::path_to_utf8;

constexpr const char* kSha256OfX =
    "2d711642b726b04401627ca9fbac32f5c8530fb1903cc4db02258717921a4881";

long long mtime(const fs::path& path) {
    return static_cast<long long>(fs::last_write_time(path).time_since_epoch().count());
}

void write_file(const fs::path& path, const std::string& content) {
    fs::create_directories(path.parent_path());
    std::ofstream(path, std::ios::binary | std::ios::trunc) << content;
}

void write_copy(const fs::path& dir, const std::vector<std::string>& files,
                const std::string& content = "x") {
    for (const auto& file : files) write_file(dir / file, content);
}

void write_hf_metadata(const fs::path& dir, const std::string& file, const std::string& etag,
                       const std::string& timestamp) {
    write_file(dir / ".cache" / "huggingface" / "download" / (file + ".metadata"),
               "0123456789abcdef\n" + etag + "\n" + timestamp + "\n");
}

bool has(const std::vector<std::string>& types, const std::string& type) {
    return std::find(types.begin(), types.end(), type) != types.end();
}

const std::vector<std::string> kTokenizer = {"tokenizer/tokenizer.json", "tokenizer/vocab.json",
                                             "tokenizer/merges.txt"};

int run() {
    int failures = 0;
    auto check = [&](const std::string& name, bool ok) {
        std::printf("[%s] %s\n", ok ? "PASS" : "FAIL", name.c_str());
        if (!ok) ++failures;
    };
    const fs::path root = fs::temp_directory_path() /
        ("lemonade_halogen_local_dir_" + std::to_string(
            std::chrono::steady_clock::now().time_since_epoch().count()));
    const fs::path extra = root / "extra";
    const fs::path copy = extra / "halogen-model";
    const fs::path hf = root / "hf";
    const fs::path cache = root / "cache";
    const fs::path repo_cache = hf / "models--org--m";
    const fs::path record_file = cache / "halogen_local_dirs.json";
    fs::create_directories(copy);
    fs::create_directories(repo_cache);
    write_copy(copy, {"model.hgn"});
    write_copy(copy, kTokenizer);

    lemon::RuntimeConfig* previous = lemon::RuntimeConfig::global();
    lemon::RuntimeConfig config(lemon::json{{"extra_models_dir", path_to_utf8(extra)}});
    lemon::RuntimeConfig::set_global(&config);
    const std::string previous_cache = lemon::utils::get_cache_dir();
    lemon::utils::set_cache_dir(path_to_utf8(cache));

    ModelInfo info;
    info.recipe = "halogen";
    info.model_name = "user.halogen";
    info.checkpoints = {{"main", "org/m:model.hgn"},
                        {"draft", "org/m:draft.hgn"},
                        {"tokenizer", "org/m:tokenizer/tokenizer.json"},
                        {"vocab", "org/m:tokenizer/vocab.json"},
                        {"merges", "org/m:tokenizer/merges.txt"},
                        {"lookup_table", "org/m:../outside.hgn"},
                        {"vision_tower", "org/other:model.hgn"}};
    const auto* ops = lemon::backends::ops_for("halogen");
    auto resolve = [&](const ModelInfo& model, const std::string& type) {
        lemon::backends::CheckpointResolveContext ctx;
        ctx.hf_cache = path_to_utf8(hf);
        ctx.checkpoint = model.checkpoint(type);
        ctx.repo_id = lemon::models::repo_id_from_checkpoint(ctx.checkpoint);
        ctx.main_repo_id = "org/m";
        ctx.variant = lemon::models::variant_from_checkpoint(ctx.checkpoint);
        ctx.model_cache_path = ctx.hf_cache + "/" +
            lemon::backends::hf_cache::repo_id_to_cache_dir_name(ctx.repo_id, "huggingface");
        ctx.type = type;
        return ops->resolve_checkpoint_path(model, ctx);
    };
    auto write_record = [&](const std::string& model, const std::vector<std::string>& files,
                            const fs::path& dir, const std::string& repo = "org/m") {
        lemon::json entry{{"dir", path_to_utf8(dir)},
                          {"repo", repo},
                          {"source", "huggingface"},
                          {"files", lemon::json::object()}};
        for (const auto& file : files) {
            entry["files"][file] = {{"size", fs::file_size(dir / file)},
                                    {"mtime", mtime(dir / file)}};
        }
        write_file(record_file, lemon::json{{"models", {{model, entry}}}}.dump());
    };
    const std::vector<std::string> all = {"model.hgn", "tokenizer/tokenizer.json",
                                          "tokenizer/vocab.json", "tokenizer/merges.txt"};

    std::printf("-- resolving a verified copy --\n");
    check("a copy no pull verified is not read",
          resolve(info, "main").empty() && resolve(info, "tokenizer").empty());

    write_record("user.halogen", {"model.hgn", "tokenizer/tokenizer.json", "tokenizer/vocab.json"},
                 copy);
    check("a verified file resolves from the copy",
          resolve(info, "main") == path_to_utf8(copy / "model.hgn"));
    check("a file the copy lacks stays unresolved", resolve(info, "draft").empty());
    check("tokenizer files wait for the whole verified set", resolve(info, "tokenizer").empty());
    write_record("user.halogen", all, copy);
    check("a verified tokenizer set resolves from the copy",
          resolve(info, "tokenizer") == path_to_utf8(copy / "tokenizer" / "tokenizer.json"));
    check("a path out of the copy is refused", resolve(info, "lookup_table").empty());
    check("a file of another repository is not read from the copy",
          resolve(info, "vision_tower").empty());

    ModelInfo other = info;
    other.model_name = "user.other";
    check("another model with the same file names is not read from the copy",
          resolve(other, "main").empty());
    write_record("user.halogen", all, copy, "org/old");
    check("a record verified against another repository is not read",
          resolve(info, "main").empty());
    {
        lemon::json bare{{"dir", path_to_utf8(copy)}, {"files", lemon::json::object()}};
        for (const auto& file : all) {
            bare["files"][file] = {{"size", fs::file_size(copy / file)}, {"mtime", mtime(copy / file)}};
        }
        write_file(record_file, lemon::json{{"models", {{"user.halogen", bare}}}}.dump());
        check("a record that names no repository needs a new pull", resolve(info, "main").empty());
    }
    write_record("user.halogen", all, copy);

    const fs::path snapshot = repo_cache / "snapshots" / "abc";
    write_file(repo_cache / "refs" / "main", "abc");
    write_copy(snapshot, {"tokenizer/vocab.json"});
    check("one tokenizer file in models_dir does not split the set from the copy",
          resolve(info, "vocab") == path_to_utf8(copy / "tokenizer" / "vocab.json") &&
              resolve(info, "tokenizer") ==
                  path_to_utf8(copy / "tokenizer" / "tokenizer.json"));
    write_copy(repo_cache / "snapshots" / "abc", {"tokenizer/tokenizer.json", "tokenizer/merges.txt"});
    write_copy(repo_cache / "snapshots" / "old", {"tokenizer/vocab.json"});
    fs::remove(snapshot / "tokenizer" / "vocab.json");
    check("a tokenizer set in models_dir split across snapshots is read from the copy",
          resolve(info, "vocab") == path_to_utf8(copy / "tokenizer" / "vocab.json") &&
              resolve(info, "merges") == path_to_utf8(copy / "tokenizer" / "merges.txt"));
    fs::remove_all(repo_cache / "snapshots" / "old");
    write_copy(snapshot, kTokenizer);
    check("a whole tokenizer set in models_dir is read from there",
          resolve(info, "vocab") == path_to_utf8(snapshot / "tokenizer" / "vocab.json") &&
              resolve(info, "merges") == path_to_utf8(snapshot / "tokenizer" / "merges.txt"));
    fs::remove_all(repo_cache);
    fs::create_directories(repo_cache);

    const fs::path elsewhere = root / "elsewhere" / "halogen-model";
    write_copy(elsewhere, all);
    write_record("user.halogen", all, elsewhere);
    check("a recorded folder outside extra_models_dir is not read",
          resolve(info, "main").empty());
    {
        const fs::path inside = repo_cache / "halogen-b";
        write_copy(inside, all);
        write_record("user.halogen", all, inside);
        lemon::RuntimeConfig in_cache(lemon::json{{"extra_models_dir", path_to_utf8(repo_cache)}});
        lemon::RuntimeConfig::set_global(&in_cache);
        check("a recorded folder inside a repository cache of models_dir is not an external copy",
              ops->external_copies(info, path_to_utf8(hf)).empty());
        lemon::RuntimeConfig::set_global(&config);
        fs::remove_all(repo_cache);
        fs::create_directories(repo_cache);
        const fs::path named = extra / "models--org--m";
        write_copy(named, all);
        write_record("user.halogen", all, named);
        check("a recorded folder named like a repository cache outside models_dir is read",
              resolve(info, "main") == path_to_utf8(named / "model.hgn"));
        fs::remove_all(named);
    }
    {
        const fs::path link = root / "extra-link";
        std::error_code link_ec;
        fs::create_directory_symlink(extra, link, link_ec);
        if (link_ec) {
            std::printf("[SKIP] symlinks are not available here: %s\n",
                        link_ec.message().c_str());
        } else {
            write_record("user.halogen", all, copy);
            lemon::RuntimeConfig linked(lemon::json{{"extra_models_dir", path_to_utf8(link)}});
            lemon::RuntimeConfig::set_global(&linked);
            check("a folder is matched to extra_models_dir as the same folder, not by spelling",
                  resolve(info, "main") == path_to_utf8(copy / "model.hgn"));
            lemon::RuntimeConfig::set_global(&config);
            fs::remove(link);
        }
    }
    write_record("user.halogen", all, copy);
    {
        lemon::RuntimeConfig cleared(lemon::json{{"extra_models_dir", ""}});
        lemon::RuntimeConfig::set_global(&cleared);
        check("clearing extra_models_dir stops reading the recorded folder",
              resolve(info, "main").empty());
        lemon::RuntimeConfig::set_global(&config);
    }

    std::ofstream(copy / "model.hgn", std::ios::app).put('y');
    check("a file changed since the pull verified it is not read",
          resolve(info, "main").empty());
    write_copy(copy, {"model.hgn"});

    write_record("user.halogen", {"model.hgn"}, copy);
    const auto external = ops->external_copies(info, path_to_utf8(hf));
    check("the verified copy is reported as external",
          external == std::vector<std::string>{path_to_utf8(copy / "model.hgn")});
    ops->forget_external_copies(info, path_to_utf8(hf));
    check("a forgotten copy is no longer read and its record is gone",
          resolve(info, "main").empty() && !fs::exists(record_file) && !fs::exists(repo_cache));
    check("forgetting leaves the copy in place", fs::exists(copy / "model.hgn"));
    write_record("user.halogen", {"model.hgn"}, copy);
    fs::create_directories(repo_cache);
    write_file(repo_cache / ".lemonade_registry.json", "{}");
    write_file(repo_cache / "user-file.bin", "x");
    ops->forget_external_copies(info, path_to_utf8(hf));
    check("forgetting keeps a repository directory that holds anything else",
          fs::exists(repo_cache / "user-file.bin"));
    fs::remove_all(repo_cache);
    fs::create_directories(repo_cache);
#ifndef _WIN32
    if (geteuid() != 0) {
        write_record("user.halogen", {"model.hgn"}, copy);
        fs::permissions(cache, fs::perms::owner_read | fs::perms::owner_exec);
        bool threw = false;
        try {
            ops->forget_external_copies(info, path_to_utf8(hf));
        } catch (const std::exception&) {
            threw = true;
        }
        fs::permissions(cache, fs::perms::owner_all);
        check("a record that cannot be removed is reported, not ignored", threw);
        fs::remove(record_file);
    }
#endif

    ModelInfo local = info;
    local.source = "local_path";
    write_record("user.halogen", {"model.hgn"}, copy);
    check("a model with a local origin is not looked up", resolve(local, "main").empty());
    fs::remove(record_file);

    std::printf("-- planning a pull --\n");
    lemon::models::RepoListing listing;
    listing.repo_id = "org/m";
    for (const std::string file : {"model.hgn", "draft.hgn", "tokenizer/tokenizer.json",
                                   "tokenizer/vocab.json", "tokenizer/merges.txt"}) {
        listing.files.push_back({file, 1, "sha256", kSha256OfX, false});
    }
    namespace halogen = lemon::backends::halogen;
    const fs::path plan_root = root / "plan";
    auto plan = [&](const fs::path& recorded, const std::set<std::string>& managed) {
        return halogen::plan_local_copy(info, listing, plan_root, hf, recorded, managed);
    };

    const fs::path weights = plan_root / "halogen-models";
    const fs::path tokenizer_only = plan_root / "tok";
    write_copy(weights, {"model.hgn", "draft.hgn"});
    write_copy(weights, kTokenizer, "y");
    write_copy(tokenizer_only, {"draft.hgn"});
    write_copy(tokenizer_only, kTokenizer);
    auto result = plan({}, {});
    check("the folder with the main file wins over one with more matching files",
          result.dir == weights && has(result.reused, "main") && has(result.reused, "draft") &&
              has(result.download, "tokenizer") && has(result.download, "vocab"));
    check("files of another repository or out of the folder are downloaded",
          has(result.download, "vision_tower") && has(result.download, "lookup_table") &&
              result.reused.size() == 2);
    fs::remove_all(plan_root);

    const fs::path full = plan_root / "full";
    write_copy(full, {"model.hgn", "draft.hgn"});
    write_copy(full, kTokenizer);
    result = plan({}, {"vocab"});
    check("one tokenizer file in models_dir does not split the set: all of it comes from the folder",
          has(result.reused, "vocab") && has(result.reused, "tokenizer") &&
              has(result.reused, "merges"));
    result = plan({}, {"vocab", "tokenizer", "merges"});
    check("a whole tokenizer set in models_dir stays there",
          has(result.download, "vocab") && has(result.download, "tokenizer") &&
              has(result.download, "merges") && has(result.reused, "main"));

    write_copy(full, {"model.hgn"}, "y");
    result = plan({}, {});
    check("without a recorded folder a stale main file finds no folder",
          result.dir.empty() && result.reused.empty());
    result = plan(full, {});
    check("after a release replaced the main file the recorded folder still gives the rest",
          result.dir == full && has(result.download, "main") && has(result.reused, "draft") &&
              has(result.reused, "vocab"));
    result = plan(root / "elsewhere" / "halogen-model", {});
    check("a recorded folder outside extra_models_dir is not planned from",
          result.dir.empty() && result.reused.empty());
    write_copy(full, {"model.hgn"});

    write_copy(plan_root / "models--org--m", {"model.hgn", "draft.hgn"});
    write_copy(plan_root / "models--org--m", kTokenizer);
    write_copy(plan_root / "modelscope--models--org--m", {"model.hgn"});
    write_copy(full, {"model.hgn"}, "y");
    result = halogen::plan_local_copy(info, listing, plan_root, plan_root, {}, {});
    check("with extra_models_dir as models_dir, no repository cache there is read as a copy",
          result.dir.empty() && result.reused.empty());
    result = plan({}, {});
    check("a folder named like a repository cache outside models_dir is read",
          result.dir == plan_root / "models--org--m" && has(result.reused, "main"));
    fs::remove_all(plan_root / "models--org--m");
    fs::remove_all(plan_root / "modelscope--models--org--m");
    write_copy(repo_cache, {"model.hgn"});
    write_copy(repo_cache / "halogen-b", {"model.hgn"});
    result = halogen::plan_local_copy(info, listing, repo_cache, hf, {}, {});
    check("with extra_models_dir inside a repository cache, nothing in it is read",
          result.dir.empty() && result.reused.empty());
    fs::remove_all(repo_cache);
    fs::create_directories(repo_cache);
    write_copy(full, {"model.hgn"});

    write_copy(plan_root, {"model.hgn"});
    result = plan({}, {});
    check("extra_models_dir itself is a candidate folder, before the folders under it",
          result.dir == plan_root && has(result.reused, "main"));
    result = plan(full, {});
    check("the recorded folder is preferred when it also has the main file",
          result.dir == full && result.reused.size() == 5);
    fs::remove(plan_root / "model.hgn");

    std::printf("-- verifying a folder's file --\n");
    write_hf_metadata(full, "model.hgn", std::string(64, '0'), "9999999999");
    result = plan({}, {});
    check("a current hf record with another hash rejects the file",
          !has(result.reused, "main") && result.dir.empty());
    write_hf_metadata(full, "model.hgn", kSha256OfX, "9999999999");
    write_copy(full, {"model.hgn"}, "y");
    result = plan({}, {});
    check("a current hf record with the listed hash is trusted without hashing",
          has(result.reused, "main"));
    write_hf_metadata(full, "model.hgn", kSha256OfX, "1000");
    result = plan({}, {});
    check("a file edited after hf recorded it is hashed and rejected",
          !has(result.reused, "main") && result.dir.empty());
    write_copy(full, {"model.hgn"});
    result = plan({}, {});
    check("a file newer than its hf record that still hashes right is reused",
          has(result.reused, "main"));
    check("the plan keeps the size and time of the file it verified",
          result.observed.at("main").size == fs::file_size(full / "model.hgn") &&
              result.observed.at("main").mtime == mtime(full / "model.hgn"));
    write_copy(full, {"model.hgn"}, "y");
    write_hf_metadata(full, "model.hgn", kSha256OfX, "nan");
    result = plan({}, {});
    check("an hf record with a nan timestamp is not trusted", !has(result.reused, "main"));
    write_copy(full, {"model.hgn"});
    fs::remove_all(full / ".cache");
    write_copy(full, {"draft.hgn"}, "y");
    result = plan({}, {});
    check("without an hf record a file of the listed size but other bytes is rejected",
          has(result.reused, "main") && has(result.download, "draft"));
    write_copy(full, {"draft.hgn"});
    {
        lemon::models::RepoListing bare = listing;
        for (auto& file : bare.files) {
            if (file.path == "draft.hgn") {
                file.hash.clear();
                file.size = 0;
            }
        }
        result = halogen::plan_local_copy(info, bare, plan_root, hf, {}, {});
        check("a file listed with neither a hash nor a size is downloaded",
              has(result.reused, "main") && has(result.download, "draft"));
    }

    {
        // No hf record, so without the pull's own record the file would be hashed.
        write_copy(full, {"draft.hgn"}, "y");
        std::map<std::string, halogen::FileObservation> last;
        last["draft.hgn"] = {fs::file_size(full / "draft.hgn"), mtime(full / "draft.hgn"),
                             kSha256OfX};
        result = halogen::plan_local_copy(info, listing, plan_root, hf, full, {}, last);
        check("a file as the last pull verified it is not hashed again",
              has(result.reused, "draft") && result.observed.at("draft").hash == kSha256OfX);
        last["draft.hgn"].hash = std::string(64, '0');
        result = halogen::plan_local_copy(info, listing, plan_root, hf, full, {}, last);
        check("a file verified against another hash is hashed again",
              has(result.download, "draft"));
        last["draft.hgn"].hash = kSha256OfX;
        result = halogen::plan_local_copy(info, listing, plan_root, hf, {}, {}, last);
        check("the record of one folder vouches for no other", has(result.download, "draft"));
        write_copy(full, {"draft.hgn"});
    }

    std::atomic<bool> cancelled{true};
    lemon::utils::CancelToken cancel;
    cancel.flag = &cancelled;
    bool threw = false;
    try {
        halogen::plan_local_copy(info, listing, plan_root, hf, {}, {}, {}, cancel);
    } catch (const lemon::models::TransferError& e) {
        threw = e.cancelled;
    }
    check("a cancelled pull stops while it checks the folder", threw);
    {
        // Fires once the planner's own check has passed, so the cancel lands
        // inside the hash.
        int asked = 0;
        lemon::utils::CancelToken mid_hash;
        mid_hash.should_cancel = [&asked] { return ++asked > 1; };
        fs::remove_all(full / ".cache");
        bool stopped = false;
        try {
            halogen::plan_local_copy(info, listing, full, hf, {}, {}, {}, mid_hash);
        } catch (const lemon::models::TransferError& e) {
            stopped = e.cancelled;
        }
        check("a cancel during a hash stops the pull as a cancel", stopped && asked == 2);
    }
#ifdef __linux__
    bool write_failed = false;
    try {
        lemon::utils::JsonUtils::save_to_file(lemon::json{{"a", 1}}, "/dev/full");
    } catch (const std::exception&) {
        write_failed = true;
    }
    check("a provenance write that does not reach the disk is reported", write_failed);
#endif

    std::printf("-- fetching the rest --\n");
    ModelInfo subset = info;
    subset.extras[lemon::models::kFetchRevision] = {
        {"repo", "org/m"}, {"revision", "abc123"}, {"pinned", true}};
    check("the rest is fetched at the revision the copy was verified against",
          ops->checkpoint_revision(subset, "draft") == "abc123" &&
              ops->checkpoint_revision(subset, "vocab") == "abc123");
    subset.extras[lemon::models::kFetchRevision]["pinned"] = false;
    check("a revision a host cannot pin is checked, not fetched at",
          ops->checkpoint_revision(subset, "draft").empty());
    check("a file of another repository is fetched as it is now",
          ops->checkpoint_revision(subset, "vision_tower").empty());
    check("a model pinned to nothing fetches as it is now",
          ops->checkpoint_revision(info, "draft").empty());

    lemon::utils::set_cache_dir(previous_cache);
    lemon::RuntimeConfig::set_global(previous);
    std::error_code ec;
    fs::remove_all(root, ec);
    return failures;
}

}  // namespace halogen_local_dir

int main() {
    std::printf("\n=== halogen local-dir copy ===\n");
    return halogen_local_dir::run();
}
