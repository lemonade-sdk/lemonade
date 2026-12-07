#include "lemon/model_manager.h"
#include "lemon/models/artifact_store.h"
#include "lemon/utils/path_utils.h"
#include "show_all_models.h"
#include "support/server_wired_manager.h"

#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

namespace fs = std::filesystem;
using lemon::ModelFileInfo;
using lemon::ModelInfo;
using lemon::ModelManager;
using lemon::json;
using lemon::utils::get_resource_path;
using lemon::utils::path_from_utf8;
using lemon::utils::path_to_utf8;

static int g_failures = 0;

static void check(const char* name, bool ok) {
    std::printf("[%s] %s\n", ok ? "PASS" : "FAIL", name);
    if (!ok) ++g_failures;
}

static fs::path make_temp_dir() {
    fs::path dir = fs::temp_directory_path();
    dir /= "store_snapshot_" +
           std::to_string(std::chrono::steady_clock::now().time_since_epoch().count());
    fs::create_directories(dir);
    return dir;
}

static void write_file(const fs::path& path, const std::string& contents = "data") {
    fs::create_directories(path.parent_path());
    std::ofstream out(path, std::ios::binary);
    out << contents;
}

// llamacpp validates the GGUF magic on a resolved file, so a fixture that must read
// as downloaded needs the header; a non-GGUF body reads as present but incomplete.
static const char kGguf[] = "GGUF0123456789";
static constexpr std::uint64_t kGgufSize = 14;
static const char kNotGguf[] = "<html>404</html>";

static std::string hf_slug(const std::string& repo) {
    std::string slug = "models--";
    for (char c : repo) {
        if (c == '/') slug += "--";
        else slug += c;
    }
    return slug;
}

static fs::path make_hf_repo(const fs::path& models_dir,
                             const std::string& repo,
                             const std::string& snapshot,
                             const std::vector<std::string>& files) {
    fs::path repo_dir = models_dir / hf_slug(repo);
    write_file(repo_dir / "refs" / "main", snapshot);
    for (const auto& file : files) {
        write_file(repo_dir / "snapshots" / snapshot / file, kGguf);
    }
    return repo_dir;
}

// A built-in name to shadow, read from the shipped registry so the precedence case
// does not depend on any particular model staying in server_models.json.
static std::string first_builtin_name() {
    std::ifstream in(path_from_utf8(get_resource_path("resources/server_models.json")));
    std::stringstream buffer;
    buffer << in.rdbuf();
    json parsed = json::parse(buffer.str(), nullptr, false);
    if (parsed.is_discarded() || !parsed.is_object() || parsed.empty()) return {};
    return parsed.begin().key();
}

struct Fixture {
    fs::path root;
    fs::path models_dir;
    std::string shadowed_builtin;

    fs::path variant_repo;
    fs::path plain_repo;
    fs::path main_repo;
    fs::path aux_repo;
    fs::path local_file;
    fs::path corrupt_file;
    fs::path stray_aux_copy;
};

static Fixture create_fixture() {
    Fixture fx;
    fx.root = make_temp_dir();
    fx.models_dir = fx.root / "hf";
    fs::create_directories(fx.models_dir);

    fx.variant_repo = make_hf_repo(fx.models_dir, "zzorg/zzvariant", "snap-v", {"zz-q4.gguf"});
    fx.plain_repo = make_hf_repo(fx.models_dir, "zzorg/zzplain", "snap-p", {"config.json"});
    fx.main_repo = make_hf_repo(fx.models_dir, "zzorg/zzmain", "snap-m", {"main.gguf"});
    fx.aux_repo = make_hf_repo(fx.models_dir, "zzorg/zzaux", "snap-a", {"proj.gguf"});

    fx.local_file = fx.root / "imported" / "zz-local.gguf";
    write_file(fx.local_file, kGguf);
    fx.corrupt_file = fx.root / "imported" / "zz-corrupt.gguf";
    write_file(fx.corrupt_file, kNotGguf);

    // Legacy layout: an auxiliary checkpoint's file left inside the main repo cache.
    fx.stray_aux_copy = fx.main_repo / "snapshots" / "snap-m" / "proj.gguf";
    write_file(fx.stray_aux_copy, "abcdefghij");

    fx.shadowed_builtin = first_builtin_name();

    json user_models = {
        {"zz-variant",
         json{{"checkpoint", "zzorg/zzvariant:zz-q4.gguf"}, {"recipe", "llamacpp"}}},
        {"zz-plain", json{{"checkpoint", "zzorg/zzplain"}, {"recipe", "sd-cpp"}}},
        {"zz-multi",
         json{{"checkpoints",
               json{{"main", "zzorg/zzmain:main.gguf"},
                    {"mmproj", "zzorg/zzaux:proj.gguf"}}},
              {"recipe", "llamacpp"}}},
        {"zz-same-repo",
         json{{"checkpoints",
               json{{"main", "zzorg/zzplain"}, {"vae", "zzorg/zzplain"}}},
              {"recipe", "sd-cpp"}}},
        {"zz-local",
         json{{"checkpoints", json{{"main", path_to_utf8(fx.local_file)}}},
              {"recipe", "llamacpp"},
              {"source", "local_path"}}},
        {"zz-corrupt",
         json{{"checkpoints", json{{"main", path_to_utf8(fx.corrupt_file)}}},
              {"recipe", "llamacpp"},
              {"source", "local_path"}}},
        {"zz-undownloaded",
         json{{"checkpoint", "zzorg/zzghost:main.gguf"}, {"recipe", "llamacpp"}}},
    };
    if (!fx.shadowed_builtin.empty()) {
        user_models[fx.shadowed_builtin] =
            json{{"checkpoint", "zzorg/zzshadow:main.gguf"}, {"recipe", "llamacpp"}};
    }
    write_file(fx.root / "user_models.json", user_models.dump(2));
    return fx;
}

// Resolved paths embed a fresh temp directory on every run, so the golden records a
// registry path relative to the models dir and a signature for an imported one.
static std::string rel(const fs::path& models_dir, const std::string& path) {
    if (path.empty()) return "<empty>";
    if (path.find("imported") != std::string::npos) return "<import>";
    fs::path as_path = path_from_utf8(path);
    if (!as_path.is_absolute()) return path;
    std::string relative = path_to_utf8(as_path.lexically_relative(models_dir));
    for (char& character : relative) {
        if (character == '\\') character = '/';
    }
    return relative;
}

static std::string snapshot_signature(const std::map<std::string, ModelInfo>& models,
                                      const Fixture& fx) {
    std::ostringstream out;
    for (const auto& [id, info] : models) {
        if (id.compare(0, 3, "zz-") != 0) continue;
        out << id << " recipe=" << info.recipe << " source=" << info.source
            << " downloaded=" << (info.downloaded ? "yes" : "no") << " ckpt={";
        for (const auto& [type, checkpoint] : info.checkpoints) {
            out << type << ":" << rel(fx.models_dir, checkpoint) << ",";
        }
        out << "} paths={";
        for (const auto& [type, resolved] : info.resolved_paths) {
            out << type << ":" << rel(fx.models_dir, resolved) << ",";
        }
        out << "}\n";
    }
    return out.str();
}

static const char* kExpectedSnapshot =
    R"GOLDEN(zz-corrupt recipe=llamacpp source=local_path downloaded=no ckpt={main:<import>,} paths={main:<import>,}
zz-local recipe=llamacpp source=local_path downloaded=yes ckpt={main:<import>,} paths={main:<import>,}
zz-multi recipe=llamacpp source= downloaded=yes ckpt={main:zzorg/zzmain:main.gguf,mmproj:zzorg/zzaux:proj.gguf,} paths={main:models--zzorg--zzmain/snapshots/snap-m/main.gguf,mmproj:models--zzorg--zzaux/snapshots/snap-a/proj.gguf,}
zz-plain recipe=sd-cpp source= downloaded=yes ckpt={main:zzorg/zzplain,} paths={main:models--zzorg--zzplain/snapshots/snap-p,}
zz-same-repo recipe=sd-cpp source= downloaded=yes ckpt={main:zzorg/zzplain,vae:zzorg/zzplain,} paths={main:models--zzorg--zzplain/snapshots/snap-p,vae:models--zzorg--zzplain/snapshots/snap-p,}
zz-undownloaded recipe=llamacpp source= downloaded=no ckpt={main:zzorg/zzghost:main.gguf,} paths={main:models--zzorg--zzghost,}
zz-variant recipe=llamacpp source= downloaded=yes ckpt={main:zzorg/zzvariant:zz-q4.gguf,} paths={main:models--zzorg--zzvariant/snapshots/snap-v/zz-q4.gguf,}
)GOLDEN";

static void test_published_snapshot(ModelManager& manager, const Fixture& fx) {
    const std::string actual = snapshot_signature(manager.get_supported_models(), fx);
    const bool matches = actual == kExpectedSnapshot;
    check("published snapshot matches golden", matches);
    if (!matches) {
        std::printf("--- actual ---\n%s--- golden ---\n%s----------------\n",
                    actual.c_str(), kExpectedSnapshot);
    }
}

// get_supported_models() is keyed by the bare listing name and carries that name in
// ModelInfo::model_name, while a lookup by canonical id reports the canonical name back.
// Identity across the two views is therefore content, not the name string.
static void test_canonical_identity(ModelManager& manager, const Fixture& fx) {
    auto models = manager.get_supported_models();
    bool identity_ok = true;
    int checked = 0;
    for (const auto& [id, info] : models) {
        if (id.compare(0, 3, "zz-") != 0) continue;
        ++checked;
        const std::string canonical = manager.resolve_model_name(id);
        const ModelInfo by_canonical = manager.get_model_info(canonical);
        if (canonical != "user." + id || by_canonical.checkpoints != info.checkpoints ||
            by_canonical.recipe != info.recipe) {
            identity_ok = false;
        }
    }
    check("each listed fixture name resolves to its user. canonical id",
          checked == 7 && identity_ok);
}

static void test_precedence_and_public_naming(ModelManager& manager, const Fixture& fx) {
    if (fx.shadowed_builtin.empty()) {
        check("shadowed built-in name discovered", false);
        return;
    }
    const std::string user_id = "user." + fx.shadowed_builtin;
    check("user entry shadows the built-in of the same bare name",
          manager.resolve_model_name(fx.shadowed_builtin) == user_id);
    check("shadowing model is listed under the bare name",
          manager.get_public_model_name(user_id) == fx.shadowed_builtin);
    check("shadowed built-in keeps a qualified listing name",
          manager.get_public_model_name(fx.shadowed_builtin) != fx.shadowed_builtin);
    check("shadowing model wins the info lookup",
          manager.get_model_info(fx.shadowed_builtin).checkpoint() ==
              "zzorg/zzshadow:main.gguf");
}

static void test_public_names_resolve(ModelManager& manager) {
    auto models = manager.get_supported_models();
    bool every_entry_has_a_recipe = true;
    for (const auto& [id, info] : models) {
        (void)id;
        if (info.recipe.empty()) every_entry_has_a_recipe = false;
    }
    check("no published entry has an empty recipe", every_entry_has_a_recipe);

    size_t rows_from_shipped_registry = 0;
    for (const auto& [id, info] : models) {
        (void)info;
        if (id.compare(0, 3, "zz-") != 0) ++rows_from_shipped_registry;
    }
    check("the shipped registry is published alongside the fixtures",
          rows_from_shipped_registry > 0);
}

static void test_list_model_files(ModelManager& manager, const Fixture& fx) {
    std::vector<ModelFileInfo> files = manager.list_model_files("user.zz-multi");
    check("one row per resolved checkpoint", files.size() == 2);

    bool main_ok = false;
    bool mmproj_ok = false;
    for (const auto& file : files) {
        if (file.role == "main") {
            main_ok = file.exists && file.name == "main.gguf" &&
                      file.size_bytes == kGgufSize &&
                      path_from_utf8(file.path) ==
                          fx.main_repo / "snapshots" / "snap-m" / "main.gguf";
        } else if (file.role == "mmproj") {
            mmproj_ok = file.exists && file.name == "proj.gguf" &&
                        path_from_utf8(file.path) ==
                            fx.aux_repo / "snapshots" / "snap-a" / "proj.gguf";
        }
    }
    check("main row describes the resolved main file", main_ok);
    check("mmproj row describes the resolved auxiliary file", mmproj_ok);

    std::vector<ModelFileInfo> local_files = manager.list_model_files("user.zz-local");
    check("local import reports one row", local_files.size() == 1);
    check("local import reports its real byte size",
          !local_files.empty() && local_files[0].size_bytes == kGgufSize &&
              local_files[0].exists);

    fs::remove(fx.local_file);
    manager.invalidate_models_cache();
    std::vector<ModelFileInfo> missing = manager.list_model_files("user.zz-local");
    check("a vanished file is reported as absent with no size",
          missing.size() == 1 && !missing[0].exists && missing[0].size_bytes == 0);
    write_file(fx.local_file, kGguf);

    // Presence and completeness are different questions: the file is on disk and is
    // inventoried, yet the model is not downloaded because it is not a GGUF file.
    std::vector<ModelFileInfo> corrupt = manager.list_model_files("user.zz-corrupt");
    check("a file without GGUF magic is still inventoried as present",
          corrupt.size() == 1 && corrupt[0].exists && corrupt[0].size_bytes > 0);
    check("a file without GGUF magic keeps the model not downloaded",
          !manager.get_model_info("user.zz-corrupt").downloaded);
}

static void test_list_sharded_model_files(ModelManager& manager, const Fixture& fx) {
    const fs::path dir = fx.root / "imported" / path_from_utf8(u8"sharded-\u017c\u00f3\u0142w");
    const fs::path first = dir / "model-00001-of-00003.gguf";
    const fs::path second = dir / "model-00002-of-00003.gguf";
    const fs::path third = dir / "model-00003-of-00003.gguf";
    write_file(third, std::string(kGguf) + "ab");
    write_file(first, kGguf);
    write_file(second, std::string(kGguf) + "a");
    write_file(dir / "model-00001-of-00002.gguf", kGguf);
    write_file(dir / "other-00001-of-00003.gguf", kGguf);
    write_file(dir / "model-00002-of-00003.gguf.partial", kGguf);

    manager.register_user_model(
        "zz-sharded",
        json{{"checkpoints", json{{"main", path_to_utf8(first)},
                                  {"mmproj", path_to_utf8(fx.local_file)}}},
             {"recipe", "llamacpp"}},
        "local_path", /*allow_backend_args=*/true);

    const auto files = manager.list_model_files("user.zz-sharded");
    check("local split GGUF lists every shard and the auxiliary checkpoint", files.size() == 4);
    const std::vector<fs::path> expected = {first, second, third, fx.local_file};
    bool metadata_ok = files.size() == expected.size();
    for (size_t i = 0; i < files.size() && i < expected.size(); ++i) {
        const auto& file = files[i];
        metadata_ok = metadata_ok && file.name == path_to_utf8(expected[i].filename()) &&
                      path_from_utf8(file.path) == expected[i] && file.exists &&
                      file.role == (i < 3 ? "main" : "mmproj") &&
                      file.size_bytes == (i < 3 ? kGgufSize + i : kGgufSize);
    }
    check("shards are ordered with individual paths, sizes and checkpoint roles", metadata_ok);

    fs::remove(first);
    const auto missing = manager.list_model_files("user.zz-sharded");
    check("a missing first shard stays absent alongside the remaining shards",
          missing.size() == 4 && missing[0].name == first.filename().string() &&
              !missing[0].exists && missing[0].size_bytes == 0 &&
              missing[1].exists && missing[2].exists);
}

static void test_shared_checkpoint_inventory(const Fixture& fx) {
    const fs::path dir = fx.root / "shared-checkpoints";
    const fs::path first = dir / "model-00001-of-00003.gguf";
    const fs::path second = dir / "model-00002-of-00003.gguf";
    const fs::path third = dir / "model-00003-of-00003.gguf";
    const fs::path auxiliary = dir / "aux" / first.filename();
    const std::vector<fs::path> paths = {first, second, third, auxiliary};
    for (size_t i = 0; i < paths.size(); ++i) {
        write_file(paths[i], kGguf);
        fs::resize_file(paths[i], (i + 1) * (1u << 20));
    }

    ModelInfo info;
    info.resolved_paths = {
        {"main", path_to_utf8(first)},
        {"main_alias", path_to_utf8(dir / "." / first.filename())},
        {"mmproj", path_to_utf8(auxiliary)},
        {"shard_2", path_to_utf8(second)},
    };
    auto store = lemon::models::ModelArtifactStore({{}, {}, {}});
    const auto files = store.list_files(info);
    check("overlapping shard checkpoints list each path once", files.size() == 4);
    const std::vector<std::string> roles = {"main", "shard_2", "main", "mmproj"};
    bool metadata_ok = files.size() == paths.size();
    for (size_t i = 0; i < files.size() && i < paths.size(); ++i) {
        metadata_ok = metadata_ok && path_from_utf8(files[i].path) == paths[i] &&
                      files[i].role == roles[i] && files[i].exists &&
                      files[i].size_bytes == (i + 1) * (1u << 20);
    }
    check("explicit shard roles and distinct same-named files are preserved", metadata_ok);
    lemon::models::ModelArtifactStore::refresh_on_disk_size(info);
    check("model size counts overlapping shard checkpoints once", info.size == 0.010);

    info.resolved_paths = {{"main", path_to_utf8(dir)}, {"vae", path_to_utf8(dir / ".")}};
    check("shared directory checkpoints have one inventory row", store.list_files(info).size() == 1);
    lemon::models::ModelArtifactStore::refresh_on_disk_size(info);
    check("model size counts a shared directory once", info.size == 0.010);
}

static void test_symlink_parent_reference_inventory(const Fixture& fx) {
    const fs::path root = fx.root / "symlink-parent-reference";
    const fs::path cache = root / "cache";
    const fs::path target = root / "other";
    const fs::path target_file = target / "model.gguf";
    const fs::path link = cache / "link";
    const fs::path unrelated_file = cache / "model.gguf";
    fs::create_directories(cache);
    fs::create_directories(target / "models");
    write_file(target_file, kGguf);
    fs::resize_file(target_file, 128);
    write_file(unrelated_file, kGguf);
    fs::resize_file(unrelated_file, 256);

    std::error_code ec;
    fs::create_directory_symlink(target / "models", link, ec);
    if (ec) {
        std::printf("[SKIP] symlink traversal unavailable (%s)\n", ec.message().c_str());
        return;
    }

    const fs::path traversing_path = link / ".." / target_file.filename();
#ifdef _WIN32
    const fs::path& traversed_file = unrelated_file;
    const std::uintmax_t traversed_size = 256;
#else
    const fs::path& traversed_file = target_file;
    const std::uintmax_t traversed_size = 128;
#endif
    ModelInfo info;
    info.resolved_paths = {
        {"main", path_to_utf8(traversing_path)},
        {"main_alias", path_to_utf8(traversed_file)},
    };
    auto store = lemon::models::ModelArtifactStore({{}, {}, {}});
    const auto files = store.list_files(info);
    check("symlink followed by .. deduplicates filesystem-equivalent paths", files.size() == 1);
    check("symlink traversal preserves the original target for file metadata",
          files.size() == 1 && path_from_utf8(files[0].path) == traversing_path &&
              files[0].exists && files[0].size_bytes == traversed_size);

    fs::create_directories(target / "models" / "sub");
    write_file(target / "models" / "model.gguf", kGguf);
    fs::resize_file(target / "models" / "model.gguf", 1u << 20);
    info.resolved_paths = {
        {"main", path_to_utf8(link / "sub" / ".." / "model.gguf")},
        {"main_alias", path_to_utf8(link / "model.gguf")},
    };
    const auto alias_files = store.list_files(info);
    check("symlink aliases with and without parent traversal share an identity",
          alias_files.size() == 1 && alias_files[0].exists &&
              alias_files[0].size_bytes == (1u << 20));
    lemon::models::ModelArtifactStore::refresh_on_disk_size(info);
    check("symlink aliases count the existing file size once", info.size == 0.001);
}

static void test_unresolved_parent_reference_inventory(const Fixture& fx) {
    const fs::path dir = fx.root / "unresolved-parent-reference";
    const fs::path existing_file = dir / "model.gguf";
    const fs::path unresolved_path = dir / "missing" / ".." / existing_file.filename();
    write_file(existing_file, kGguf);
    fs::resize_file(existing_file, 1u << 20);

    ModelInfo info;
    info.size = 0.123;
    info.resolved_paths = {
        {"a_unresolved", path_to_utf8(unresolved_path)},
        {"z_existing", path_to_utf8(existing_file)},
    };
    auto store = lemon::models::ModelArtifactStore({{}, {}, {}});
    const auto files = store.list_files(info);
#ifdef _WIN32
    check("Win32 parent traversal resolves and deduplicates the existing file",
          files.size() == 1 && files[0].exists && files[0].size_bytes == (1u << 20) &&
              path_from_utf8(files[0].path) == unresolved_path);
#else
    check("unresolved parent traversal remains distinct from an existing file",
          files.size() == 2 && !files[0].exists && files[0].size_bytes == 0 &&
              files[1].exists && files[1].size_bytes == (1u << 20));
#endif
    lemon::models::ModelArtifactStore::refresh_on_disk_size(info);
    check("unresolved parent traversal does not suppress existing file size",
          info.size == 0.001);

#ifdef _WIN32
    const fs::path extended_path = fs::path(L"\\\\?\\" + dir.native()) /
                                   "missing" / ".." / existing_file.filename();
    info.resolved_paths = {
        {"a_unresolved", path_to_utf8(extended_path)},
        {"z_existing", path_to_utf8(existing_file)},
    };
    const auto extended_files = store.list_files(info);
    check("extended-length parent traversal retains native missing-path semantics",
          extended_files.size() == 2 && !extended_files[0].exists &&
              extended_files[0].size_bytes == 0 && extended_files[1].exists &&
              extended_files[1].size_bytes == (1u << 20));
#endif

    const fs::path first = dir / "shard-00001-of-00002.gguf";
    const fs::path second = dir / "shard-00002-of-00002.gguf";
    write_file(first, kGguf);
    write_file(second, kGguf);
    info.resolved_paths = {
        {"a_unresolved", path_to_utf8(dir / "missing" / ".." / first.filename())},
        {"z_existing", path_to_utf8(first)},
    };
    const auto shards = store.list_files(info);
#ifdef _WIN32
    check("Win32 parent traversal discovers and deduplicates the shard family",
          shards.size() == 2 && shards[0].exists && shards[1].exists);
    fs::remove(first);
    info.resolved_paths = {
        {"main", path_to_utf8(dir / "missing" / ".." / first.filename())},
    };
    const auto missing_shard = store.list_files(info);
    check("Win32 parent traversal discovers shards when the checkpoint is missing",
          missing_shard.size() == 2 && !missing_shard[0].exists && missing_shard[1].exists);
#else
    check("unresolved parent traversal does not discover unrelated shards",
          shards.size() == 3 && !shards[0].exists && shards[1].exists && shards[2].exists);
#endif
}

static void test_cleanup_orphaned_cache(ModelManager& manager, const Fixture& fx) {
    json dry = manager.cleanup_orphaned_cache(true);
    const auto& found = dry["orphaned_files"];
    check("dry run reports the stray auxiliary file", found.size() == 1);
    if (found.size() == 1) {
        const json& entry = found[0];
        check("orphan is attributed to the checkpoint that owns it",
              entry["model"] == "user.zz-multi" && entry["type"] == "mmproj" &&
                  entry["belongs_to"] == "zzorg/zzaux");
        check("orphan size is reported", entry["size"] == 10);
        check("total_bytes aggregates orphans", dry["total_bytes"] == 10);
        check("dry run is marked as such", dry["dry_run"] == true);
    }
    check("dry run deletes nothing", fs::exists(fx.stray_aux_copy));
    check("dry run leaves the real checkpoint file alone",
          fs::exists(fx.main_repo / "snapshots" / "snap-m" / "main.gguf"));

    json run = manager.cleanup_orphaned_cache(false);
    check("cleanup reports the same orphan it deletes",
          run["orphaned_files"].size() == 1 && run["dry_run"] == false);
    check("cleanup removes the stray file", !fs::exists(fx.stray_aux_copy));
    check("cleanup keeps the checkpoint's own file in the main repo",
          fs::exists(fx.main_repo / "snapshots" / "snap-m" / "main.gguf"));
    check("cleanup keeps the auxiliary repository untouched", fs::exists(fx.aux_repo));

    check("second cleanup pass finds nothing",
          manager.cleanup_orphaned_cache(true)["orphaned_files"].empty());
}

int main() {
    ShowAllModels show_all_models;
    Fixture fx = create_fixture();

    lemon::utils::set_cache_dir(path_to_utf8(fx.root));
    lemon::utils::set_config_dir(path_to_utf8(fx.root));
    lemon::utils::set_models_dir(path_to_utf8(fx.models_dir));

    {
        ModelManager manager(lemon::test::server_wired_config());
        test_published_snapshot(manager, fx);
        test_canonical_identity(manager, fx);
        test_precedence_and_public_naming(manager, fx);
        test_public_names_resolve(manager);
        test_list_model_files(manager, fx);
        test_list_sharded_model_files(manager, fx);
        test_shared_checkpoint_inventory(fx);
        test_symlink_parent_reference_inventory(fx);
        test_unresolved_parent_reference_inventory(fx);
        test_cleanup_orphaned_cache(manager, fx);
    }

    fs::remove_all(fx.root);

    if (g_failures == 0) {
        std::printf("All store-snapshot tests passed.\n");
    } else {
        std::printf("%d store-snapshot test(s) failed.\n", g_failures);
    }
    return g_failures == 0 ? 0 : 1;
}
