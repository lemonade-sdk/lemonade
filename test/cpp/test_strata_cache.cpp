#include "lemon/backends/strata/strata_cache.h"

#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>

namespace fs = std::filesystem;
namespace cache = lemon::backends::strata::cache;

int main() {
    int failures = 0;
    const auto check = [&](const char* description, bool passed) {
        std::printf("%s %s\n", passed ? "PASS" : "FAIL", description);
        if (!passed) ++failures;
    };
    const fs::path test_dir = fs::temp_directory_path() /
        ("lemonade-strata-cache-" +
         std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    fs::create_directories(test_dir);
    const fs::path root = test_dir / "strata";
    const fs::path model_path = test_dir / "model.gguf";
    std::ofstream(model_path) << "model";
    lemon::ModelInfo model;
    model.model_name = "user.model";
    model.downloaded = true;
    model.checkpoints["main"] = "repo/model:one.gguf";
    model.resolved_paths["main"] = lemon::utils::path_to_utf8(model_path);
    cache::remove(test_dir / "missing-cache", model, {});

    const fs::path packs = root / "rocm" / "v1" / "packs";
    const fs::path pack = packs / cache::key(model.resolved_path());
    cache::record(pack, model);
    std::ofstream(pack / "prepared") << "data";
    const fs::path draft = root / "rocm" / "v1" / "dflash2";
    const fs::path mtp = root / "mtp" / "v1";
    fs::create_directories(draft);
    fs::create_directories(mtp);
    std::ofstream(draft / "draft") << "data";
    std::ofstream(mtp / "draft") << "data";
    cache::record_new_shared(draft, false);
    cache::record_new_shared(mtp, false);

    lemon::ModelInfo alias = model;
    alias.model_name = "user.alias";
    cache::record(pack, alias);
    cache::remove(root, model, {alias});
    check("shared model pack and draft assets survive", fs::exists(pack / "prepared") &&
          fs::exists(draft / "draft") && fs::exists(mtp / "draft"));
    cache::remove(root, alias, {});
    check("last user removes its pack, marker and drafts", !fs::exists(pack) &&
          !fs::exists(cache::marker_for(pack)) && !fs::exists(draft) && !fs::exists(mtp));
    check("source remains untouched", fs::exists(model_path));

    cache::record(pack, model);
    alias.downloaded = false;
    cache::remove(root, model, {alias});
    check("undownloaded catalog entry does not retain a pack", !fs::exists(pack));

    const fs::path shared_old = root / "rocm" / "v1" / "packs" / cache::key(model.resolved_path());
    cache::record(shared_old, model);
    std::ofstream(model_path, std::ios::app) << "updated";
    alias.downloaded = true;
    cache::remove(root, model, {alias});
    check("updated shared pack stays for its remaining owner", fs::exists(shared_old));
    cache::remove(root, alias, {});
    check("last owner can remove an updated shared pack", !fs::exists(shared_old));

    const fs::path legacy_shared = root / "rocm" / "v9" / "packs" / cache::key(model.resolved_path());
    fs::create_directories(legacy_shared);
    cache::remove(root, model, {alias});
    std::ofstream(model_path, std::ios::app) << "updated again";
    cache::remove(root, alias, {});
    check("shared legacy pack remains identifiable after its source changes",
          !fs::exists(legacy_shared));

    const fs::path old_pack = root / "cuda" / "v2" / "packs" / cache::key(model.resolved_path());
    cache::record(old_pack, model);
    std::ofstream(model_path, std::ios::app) << "changed";
    cache::remove(root, model, {});
    check("recorded pack is removed after source changes", !fs::exists(old_pack));

    const fs::path legacy = root / "rocm" / "v3" / "packs" / cache::key(model.resolved_path());
    const fs::path unknown = legacy.parent_path() / "unknown";
    fs::create_directories(legacy);
    fs::create_directories(unknown);
    fs::create_directories(root / "mtp" / "v3");
    cache::remove(root, model, {});
    check("identifiable legacy pack is removed", !fs::exists(legacy));
    check("unidentified legacy pack and shared MTP are preserved",
          fs::exists(unknown) && fs::exists(root / "mtp" / "v3"));

    const fs::path direct_legacy = root / "rocm" / "v11" / cache::key(model.resolved_path());
    fs::create_directories(direct_legacy);
    cache::remove(root, model, {});
    check("legacy backend/version/hash cache is removed", !fs::exists(direct_legacy));

    const fs::path legacy_selected = root / "rocm" / "v14" / cache::key(model.resolved_path());
    const fs::path legacy_other = root / "rocm" / "v14" / "123456789";
    const fs::path legacy_mtp = root / "mtp" / "v14";
    fs::create_directories(legacy_selected);
    fs::create_directories(legacy_other);
    fs::create_directories(legacy_mtp);
    cache::record_new_shared(legacy_mtp, false);
    cache::remove(root, model, {});
    check("remaining direct legacy pack preserves shared MTP",
          !fs::exists(legacy_selected) && fs::exists(legacy_other) && fs::exists(legacy_mtp));

    const fs::path mismatched_packs_legacy =
        root / "rocm" / "v12" / "packs" / cache::key(model.resolved_path());
    fs::create_directories(mismatched_packs_legacy);
    std::ofstream(cache::marker_for(mismatched_packs_legacy))
        << lemon::json{{"source", "different-source"},
                       {"owners", {{model.model_name, model.checkpoint()}}}}.dump();
    const fs::path mismatched_direct_legacy =
        root / "rocm" / "v13" / cache::key(model.resolved_path());
    fs::create_directories(mismatched_direct_legacy);
    std::ofstream(cache::marker_for(mismatched_direct_legacy))
        << lemon::json{{"source", "different-source"},
                       {"owners", {{model.model_name, model.checkpoint()}}}}.dump();
    cache::remove(root, model, {});
    check("source-mismatched packs cache is preserved", fs::exists(mismatched_packs_legacy));
    check("source-mismatched direct legacy cache is preserved", fs::exists(mismatched_direct_legacy));

    const fs::path missing_pack = root / "rocm" / "v4" / "packs" / cache::key(model.resolved_path());
    cache::record(missing_pack, model);
    fs::remove(model_path);
    model.resolved_paths.clear();
    cache::remove(root, model, {});
    check("recorded pack is removed when source is missing", !fs::exists(missing_pack));

    model.resolved_paths["main"] = lemon::utils::path_to_utf8(model_path);
    std::ofstream(model_path) << "model";
    const fs::path first = root / "cuda" / "v5" / "packs" / cache::key(model.resolved_path());
    const fs::path second = root / "rocm" / "v5" / "packs" / "other";
    cache::record(first, model);
    fs::create_directories(second);
    fs::create_directories(root / "cuda" / "v5" / "dflash2");
    fs::create_directories(root / "rocm" / "v5" / "dflash2");
    fs::create_directories(root / "mtp" / "v5");
    cache::record_new_shared(root / "cuda" / "v5" / "dflash2", false);
    cache::record_new_shared(root / "rocm" / "v5" / "dflash2", false);
    cache::record_new_shared(root / "mtp" / "v5", false);
    cache::remove(root, model, {});
    check("other backend retains shared MTP", fs::exists(root / "mtp" / "v5") &&
          fs::exists(root / "rocm" / "v5" / "dflash2"));
    check("unused backend draft is removed", !fs::exists(root / "cuda" / "v5" / "dflash2"));

    const fs::path corrupt = root / "rocm" / "v6" / "packs" / "old";
    fs::create_directories(corrupt);
    std::ofstream(cache::marker_for(corrupt)) << "not json";
    cache::remove(root, model, {});
    check("invalid ownership marker preserves cache", fs::exists(corrupt));

    const fs::path interrupted = root / "rocm" / "v7" / "packs" / cache::key(model.resolved_path());
    cache::record(interrupted, model);
    fs::create_directories(root / "rocm" / "v7" / "dflash2");
    cache::record_new_shared(root / "rocm" / "v7" / "dflash2", false);
    fs::remove_all(interrupted);
    cache::remove(root, model, {});
    check("retry removes an orphaned ownership marker and draft",
          !fs::exists(cache::marker_for(interrupted)) &&
          !fs::exists(root / "rocm" / "v7" / "dflash2"));

    const fs::path direct_interrupted = root / "rocm" / "v15" / cache::key(model.resolved_path());
    cache::record(direct_interrupted, model, root);
    fs::create_directories(root / "rocm" / "v15" / "dflash2");
    cache::record_new_shared(root / "rocm" / "v15" / "dflash2", false);
    fs::remove_all(direct_interrupted);
    cache::remove(root, model, {});
    check("direct orphan marker triggers draft cleanup",
          !fs::exists(cache::marker_for(direct_interrupted)) &&
          !fs::exists(root / "rocm" / "v15" / "dflash2"));

    const fs::path unowned_pack = root / "rocm" / "v10" / "packs" / cache::key(model.resolved_path());
    cache::record(unowned_pack, model);
    fs::create_directories(root / "rocm" / "v10" / "dflash2");
    fs::create_directories(root / "mtp" / "v10");
    cache::record_new_shared(root / "rocm" / "v10" / "dflash2", true);
    cache::record_new_shared(root / "mtp" / "v10", true);
    cache::remove(root, model, {});
    check("unidentified shared draft caches are preserved",
          fs::exists(root / "rocm" / "v10" / "dflash2") && fs::exists(root / "mtp" / "v10"));

    const fs::path external = test_dir / "external";
    const fs::path external_pack = external / "v8" / "packs" / cache::key(model.resolved_path());
    fs::create_directories(external_pack);
    std::error_code symlink_error;
    fs::create_directory_symlink(external, root / "metal", symlink_error);
    if (!symlink_error) {
        cache::remove(root, model, {});
        check("cleanup does not follow backend symlinks", fs::exists(external_pack));
        bool rejected = false;
        try {
            cache::record(root / "metal" / "v8" / "packs" / "new", model);
        } catch (const std::runtime_error&) {
            rejected = true;
        }
        check("preparation rejects a symlinked cache backend", rejected);
    } else {
        std::printf("SKIP symlink checks: %s\n", symlink_error.message().c_str());
    }

    fs::create_directories(test_dir / "real-cache" / "strata");
    symlink_error.clear();
    fs::create_directory_symlink(test_dir / "real-cache", test_dir / "linked-cache", symlink_error);
    if (!symlink_error) {
        const fs::path linked_root = test_dir / "linked-cache" / "strata";
        for (const auto& layout : {fs::path("v16"), fs::path("v17") / "packs"}) {
            const fs::path linked_pack = linked_root / "cuda" / layout / cache::key(model.resolved_path());
            fs::create_directories(linked_pack);
            cache::remove(linked_root, model, {alias});
            check("legacy owner is recorded beneath a symlinked cache directory",
                  fs::exists(cache::marker_for(linked_pack)));
        }
    } else {
        std::printf("SKIP cache-directory symlink checks: %s\n", symlink_error.message().c_str());
    }

    fs::remove_all(test_dir);
    return failures == 0 ? 0 : 1;
}
