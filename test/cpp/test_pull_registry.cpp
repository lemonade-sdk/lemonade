// The pull as a whole, against scripted sources: which files a plan selects, where
// its bytes land, what a second pull re-fetches, and which words a rejected pull
// says. Every repository read goes through the config seam, so nothing here reaches
// a real host.

#include <lemon/backends/hf_cache_util.h>
#include <lemon/model_manager.h>
#include <lemon/models/store_snapshot.h>
#include <lemon/models/artifact_layout.h>
#include <lemon/models/fetchable_repository.h>
#include <lemon/models/model_errors.h>
#include <lemon/models/registry_types.h>
#include <lemon/registry_files.h>
#include <lemon/runtime_config.h>
#include <lemon/utils/path_utils.h>

#include "show_all_models.h"
#include "support/test_state_isolation.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

namespace fs = std::filesystem;
using lemon::MissingCheckpointError;
using lemon::ModelInfo;
using lemon::ModelManager;
using lemon::ModelManagerConfig;
using lemon::models::Acquisition;
using lemon::models::ArtifactKind;
using lemon::models::ArtifactRef;
using lemon::models::Deletion;
using lemon::models::DownloadFile;
using lemon::models::FetchableRepository;
using lemon::models::Presence;
using lemon::models::RegistryFile;
using lemon::models::RegistryId;
using lemon::models::RepoListing;
using lemon::models::RepoRef;
using lemon::models::Revision;
using lemon::models::SourcePlacement;
using lemon::models::Staleness;

namespace {

std::vector<std::string> g_failures;

void check(bool condition, const std::string& what) {
    if (!condition) {
        std::cerr << "FAIL: " << what << std::endl;
        g_failures.push_back(what);
    }
}

const char* kSideBytes = "auxiliary side cache bytes";
// sha256 of kSideBytes, pinned so the manifest's hash wiring is exercised.
const char* kSideSha256 = "5c8908c5c116301545b04bbde043016339197aed38083a40c764f15cc7e74b74";

std::string staged_gguf(const std::string& marker) {
    // A .gguf name is only accepted by the transfer when the bytes say GGUF.
    return "GGUF" + marker + std::string(2048, 'x');
}

void stage(const fs::path& path, const std::string& bytes) {
    fs::create_directories(path.parent_path());
    std::ofstream out(path, std::ios::binary);
    out << bytes;
}

struct ScriptedRepo {
    std::string snapshot;
    std::vector<RegistryFile> files;
    // A release lands between any two listings.
    bool moves = false;
};

struct Trace {
    std::vector<std::string> listings;
    std::vector<std::string> urls;
};

// Answers for one repository from a script, hands out file:// URLs into a staged
// tree, and records every read the pull performs.
class ScriptedRepository : public FetchableRepository {
  public:
    ScriptedRepository(const ArtifactRef& ref, std::map<std::string, ScriptedRepo> script,
                       std::string stage_root, Trace* trace)
        : FetchableRepository(ref, SourcePlacement{}),
          script_(std::move(script)),
          stage_root_(std::move(stage_root)),
          trace_(trace) {}

    ArtifactKind kind() const override { return ArtifactKind::Registry; }
    std::string resolve() const override { return present().path; }
    Presence present() const override {
        const auto it = script_.find(ref_.repo_id);
        if (it == script_.end()) return Presence{};
        const fs::path snapshot = lemon::backends::hf_cache::active_snapshot_path(
            fs::path(lemon::utils::get_hf_cache_dir()) / cache_dir_name(ref_.repo_id));
        if (snapshot.empty()) return Presence{};
        std::vector<std::string> selected{ref_.variant};
        if (ref_.checkpoint_type.empty() || ref_.checkpoint_type == "main") {
            std::vector<std::string> available;
            for (const auto& file : it->second.files) available.push_back(file.path);
            selected = lemon::registry_files::select_main_repo_files(
                ref_.repo_id, ref_.variant, available);
        }
        if (selected.empty()) return Presence{};
        for (const auto& name : selected) {
            if (!fs::exists(snapshot / name)) return Presence{};
        }
        return Presence{true, (snapshot / selected.front()).string(), ""};
    }
    Acquisition acquisition() const override { return Acquisition{}; }
    Deletion deletion() const override { return Deletion{Deletion::Kind::CacheDir, ""}; }

    RegistryId id() const override { return ref_.registry.value_or(RegistryId("huggingface")); }
    Revision default_revision() const override { return Revision{"main", false}; }

    RepoListing list(const std::string& repo_id, const std::string& revision) const override {
        trace_->listings.push_back(repo_id + "@" + revision);
        // An older revision is listed under "<repo>@<revision>" when a test scripts one.
        auto it = script_.find(repo_id + "@" + revision);
        if (it == script_.end()) it = script_.find(repo_id);
        if (it == script_.end()) throw std::runtime_error("unknown repository " + repo_id);
        RepoListing listing;
        listing.repo_id = repo_id;
        listing.revision = Revision{it->second.moves ? it->second.snapshot + "-" +
                                        std::to_string(trace_->listings.size())
                                                     : it->second.snapshot,
                                    false};
        listing.download_revision = "main";
        listing.files = it->second.files;
        return listing;
    }

    std::string file_url(const RepoRef& ref) const override {
        trace_->urls.push_back(ref.repo_id + ":" + ref.revision.id + ":" + ref.path);
        std::string flat = ref.repo_id;
        for (auto& c : flat) {
            if (c == '/') c = '-';
        }
        return "file://" + stage_root_ + "/" + flat + "/" + ref.path;
    }

    bool can_go_stale() const override { return true; }
    Revision active_revision(const lemon::models::LocalRef&) const override { return {}; }
    void set_active_revision(const lemon::models::LocalRef&, const Revision&) override {}
    Staleness compare(const lemon::models::LocalRef&, const RepoListing&) const override {
        return Staleness{};
    }
    void commit(const lemon::models::LocalRef&, const Revision&) override {}

    std::string cache_dir_name(const std::string& repo_id) const override {
        return lemon::registry_repo_cache_dir_name(repo_id, id());
    }

  private:
    std::map<std::string, ScriptedRepo> script_;
    std::string stage_root_;
    Trace* trace_;
};

RegistryFile file(const std::string& path, const std::string& sha = "") {
    RegistryFile f;
    f.path = path;
    f.size = 128;
    f.hash_algorithm = sha.empty() ? "" : "sha256";
    f.hash = sha;
    return f;
}

struct Fixture {
    fs::path stage;
    Trace trace;
    std::map<std::string, ScriptedRepo> script;

    ModelManager make_manager() const {
        ModelManagerConfig config;
        config.default_model_source = [] { return std::string("huggingface"); };
        config.repository_for = [this](const ArtifactRef& ref) {
            return std::make_unique<ScriptedRepository>(ref, script, stage.string(),
                                                        &const_cast<Trace&>(trace));
        };
        return ModelManager(config);
    }
};

Fixture make_fixture() {
    Fixture fx;
    fx.stage = lemon::test::make_scratch_dir("pull_stage");

    stage(fx.stage / "vendor-repo" / "model.gguf", staged_gguf("main"));
    stage(fx.stage / "vendor-repo" / "config.json", "{\"arch\":\"tiny\"}");
    stage(fx.stage / "vendor-repo" / "tokenizer.model", "tok");
    stage(fx.stage / "vendor-repo" / "README.md", "read me");
    stage(fx.stage / "vendor-repo" / "other.gguf", staged_gguf("other"));
    stage(fx.stage / "vendor-aux" / "side.bin", kSideBytes);
    stage(fx.stage / "vendor-aux" / "notes.txt", "notes");

    fx.script["vendor/repo"] = ScriptedRepo{
        "snap-main-1",
        {file("model.gguf"), file("config.json"), file("tokenizer.model"), file("README.md"),
         file("other.gguf")}};
    fx.script["vendor/aux"] = ScriptedRepo{"snap-aux-1",
                                           {file("side.bin", kSideSha256), file("notes.txt")}};
    return fx;
}

nlohmann::json definition() {
    return {{"type", "llm"},
            {"recipe", "llamacpp"},
            {"checkpoints", {{"main", "vendor/repo:model.gguf"},
                             {"side", "vendor/aux:side.bin"}}}};
}

std::string read_file(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

fs::path repo_cache(const ModelManager& mm, const std::string& repo_id) {
    return fs::path(mm.get_hf_cache_dir()) /
        lemon::registry_repo_cache_dir_name(repo_id, RegistryId("huggingface"));
}

void reset_trace(Fixture& fx) { fx.trace = Trace{}; }

// What the selector has always taken for this listing: the named variant plus the
// four well-known config files that exist in the repository.
const std::vector<std::string> kMainSelected{"model.gguf", "config.json", "tokenizer.model"};

void test_a_pull_lands_exactly_the_selected_files() {
    Fixture fx = make_fixture();
    ModelManager mm = fx.make_manager();

    mm.download_model("user.Pull-Char", definition(), false, nullptr, lemon::utils::CancelToken(), /*allow_backend_args=*/true);

    const fs::path main_snapshot = repo_cache(mm, "vendor/repo") / "snapshots" / "snap-main-1";
    for (const auto& name : kMainSelected) {
        check(fs::exists(main_snapshot / name), "selected file lands: " + name);
    }
    check(!fs::exists(main_snapshot / "README.md"), "unselected README does not land");
    check(!fs::exists(main_snapshot / "other.gguf"), "other variant does not land");
    check(read_file(main_snapshot / "model.gguf") == staged_gguf("main"),
          "main bytes are the staged bytes");

    const fs::path aux_snapshot = repo_cache(mm, "vendor/aux") / "snapshots" / "snap-aux-1";
    check(fs::exists(aux_snapshot / "side.bin"), "aux checkpoint lands beside main");
    check(read_file(aux_snapshot / "side.bin") == kSideBytes, "aux bytes match their hash");
    check(!fs::exists(aux_snapshot / "notes.txt"), "aux listing keeps only the named variant");

    check(read_file(repo_cache(mm, "vendor/repo") / "refs" / "main") == "snap-main-1",
          "refs/main pins the fetched snapshot");
    check(read_file(repo_cache(mm, "vendor/aux") / "refs" / "main") == "snap-aux-1",
          "the aux repository pins its own snapshot");

    // The manifest served the resume and then left; provenance stayed.
    check(!fs::exists(main_snapshot / ".download_manifest.json"), "manifest is removed after");
    // Provenance v2: the main file tells the whole v1 sentence, and the
    // auxiliary file tells only its own checkpoint.
    const auto read_provenance = [](const fs::path& dir) {
        std::ifstream in(dir / ".lemonade_registry.json", std::ios::binary);
        return nlohmann::json::parse(in);
    };
    const nlohmann::json main_prov = read_provenance(repo_cache(mm, "vendor/repo"));
    const auto& main_rec = main_prov["processed_models"]["user.Pull-Char"];
    check(main_rec.contains("selection") && main_rec.contains("snapshot_id"),
          "the main provenance still answers a v1 reader");
    check(main_rec["checkpoints"]["main"]["snapshot_id"] == "snap-main-1",
          "the main checkpoint slot names the fetched snapshot");
    const nlohmann::json aux_prov = read_provenance(repo_cache(mm, "vendor/aux"));
    check(aux_prov.value("version", 0) == 2, "the auxiliary file is a v2 file");
    const auto& aux_rec = aux_prov["processed_models"]["user.Pull-Char"];
    check(!aux_rec.contains("selection") && aux_rec["checkpoints"].contains("side"),
          "the auxiliary file records only the checkpoint it holds");

    // What the wire answers as checkpoint_status[] comes from the same sources
    // the pull just used.
    const auto statuses = mm.checkpoint_status(mm.get_model_info("user.Pull-Char"));
    check(statuses.size() == 2, "checkpoint_status lists every checkpoint");
    const lemon::models::CheckpointStatus* main_status = nullptr;
    const lemon::models::CheckpointStatus* side_status = nullptr;
    for (const auto& status : statuses) {
        if (status.type == "main") main_status = &status;
        if (status.type == "side") side_status = &status;
    }
    check(main_status != nullptr && main_status->present && main_status->required &&
              main_status->registry.str() == "huggingface",
          "main is present, required, on the registry it came from");
    check(main_status != nullptr && fs::path(main_status->path).filename() == "model.gguf" &&
              fs::equivalent(main_status->path, main_snapshot / "model.gguf"),
          "main's path is where its source says the bytes are");
    check(side_status != nullptr && side_status->present &&
              fs::path(side_status->path).filename() == "side.bin",
          "the auxiliary checkpoint reports itself present too");

    // The whole wire plan: three main files and one aux, at the listing's snapshot.
    // URLs carry the download ref the listing names, while the snapshot directory
    // carries the revision id: the same split the hand-built manifest had.
    std::vector<std::string> want = {"vendor/repo:main:model.gguf",
                                     "vendor/repo:main:config.json",
                                     "vendor/repo:main:tokenizer.model",
                                     "vendor/aux:main:side.bin"};
    std::sort(want.begin(), want.end());
    std::vector<std::string> got = fx.trace.urls;
    std::sort(got.begin(), got.end());
    check(want == got, "the pull resolves exactly the selected URLs");
}

void test_a_suggested_pull_uses_the_default_source() {
    Fixture fx = make_fixture();
    const auto builtin = nlohmann::json::parse(read_file(lemon::utils::path_from_utf8(
        lemon::utils::get_resource_path("resources/server_models.json"))));
    std::string model_name;
    std::string checkpoint;
    for (const auto& [name, row] : builtin.items()) {
        if (row.value("suggested", false) && row.value("recipe", "") == "llamacpp" &&
            !row.contains("source") && !row.contains("registry_source") &&
            row.contains("checkpoint") && !row.contains("checkpoints") &&
            !row.contains("mmproj")) {
            model_name = name;
            checkpoint = row.at("checkpoint").get<std::string>();
            break;
        }
    }
    if (model_name.empty()) {
        throw std::runtime_error("No unpinned Suggested single-checkpoint llamacpp model");
    }
    const std::string repo = lemon::models::repo_id_from_checkpoint(checkpoint);
    const std::string variant = lemon::models::variant_from_checkpoint(checkpoint);
    const std::string filename = variant.find(".gguf") != std::string::npos
        ? variant : "model-" + variant + ".gguf";
    std::string flat = repo;
    std::replace(flat.begin(), flat.end(), '/', '-');
    stage(fx.stage / flat / filename, staged_gguf("suggested"));
    fx.script[repo] = ScriptedRepo{"snap-suggested-1", {file(filename)}};

    std::string preferred_source = "huggingface";
    ModelManagerConfig config;
    config.default_model_source = [&] { return preferred_source; };
    config.automatic_model_source = [] { return true; };
    config.repository_for = [&](const ArtifactRef& ref) {
        return std::make_unique<ScriptedRepository>(ref, fx.script, fx.stage.string(),
                                                    &fx.trace);
    };
    ModelManager mm(config);

    const auto initial = mm.get_model_info(model_name);
    preferred_source = "modelscope";
    mm.download_registered_model(initial, true);

    check(!fx.trace.urls.empty(),
          "a download triggered by loading a model uses the effective source");
    const fs::path cache = fs::path(mm.get_hf_cache_dir()) /
        lemon::registry_repo_cache_dir_name(repo, RegistryId("modelscope"));
    const fs::path acquired = cache / "snapshots" / "snap-suggested-1" / filename;
    const auto provenance = nlohmann::json::parse(read_file(cache / ".lemonade_registry.json"), nullptr, false);
    check(fs::is_regular_file(acquired) && read_file(acquired) == staged_gguf("suggested") &&
          provenance.is_object() && provenance.value("source", "") == "modelscope" &&
          mm.is_model_downloaded(model_name) &&
          mm.get_downloaded_models().count(model_name) == 1 &&
          fs::equivalent(mm.get_model_info(model_name).resolved_path(), acquired),
          "the default-source pull is visible at its acquired cache path");
    preferred_source = "huggingface";
    mm.invalidate_models_cache();
    check(fs::is_regular_file(acquired) && mm.is_model_downloaded(model_name) &&
          mm.get_downloaded_models().count(model_name) == 1 &&
          fs::equivalent(mm.get_model_info(model_name).resolved_path(), acquired),
          "the acquired ModelScope model remains visible after Hugging Face recovers");
    ModelManager restarted(config);
    check(restarted.is_model_downloaded(model_name) &&
          fs::equivalent(restarted.get_model_info(model_name).resolved_path(), acquired),
          "a restart discovers the cached ModelScope copy when Hugging Face is preferred");
    const auto acquired_at = fs::last_write_time(acquired);
    restarted.download_model(model_name, nlohmann::json::object(), false, nullptr,
                             lemon::utils::CancelToken(), /*allow_backend_args=*/true);
    check(restarted.get_model_info(model_name).registry_source == "modelscope" &&
          restarted.is_model_downloaded(model_name) &&
          fs::last_write_time(acquired) == acquired_at &&
          !fs::exists(fs::path(restarted.get_hf_cache_dir()) /
                      lemon::registry_repo_cache_dir_name(repo, RegistryId("huggingface"))),
          "a later name-only pull keeps the complete ModelScope copy instead of re-fetching it");
}

ModelManagerConfig fixed_source_config(Fixture& fx, const std::string& source) {
    ModelManagerConfig config;
    config.default_model_source = [&] { return source; };
    config.repository_for = [&](const ArtifactRef& ref) {
        return std::make_unique<ScriptedRepository>(ref, fx.script, fx.stage.string(), &fx.trace);
    };
    return config;
}

void test_fixed_source_switch_keeps_the_installed_gemma_variant() {
    ShowAllModels show_all;
    Fixture fx = make_fixture();
    const std::string name = "Gemma-4-E4B-it-GGUF";
    const std::string repo = "unsloth/gemma-4-E4B-it-GGUF";
    const std::string main = "gemma-4-E4B-it-Q4_K_M.gguf", projector = "mmproj-F16.gguf";
    stage(fx.stage / "unsloth-gemma-4-E4B-it-GGUF" / main, staged_gguf("main"));
    stage(fx.stage / "unsloth-gemma-4-E4B-it-GGUF" / projector, staged_gguf("vision"));
    fx.script[repo] = ScriptedRepo{"gemma-rev", {file(main), file(projector)}};

    std::string source = "huggingface";
    const auto config = fixed_source_config(fx, source);
    lemon::utils::set_models_dir(lemon::utils::path_to_utf8(lemon::test::make_scratch_dir("gemma-switch")));
    ModelManager mm(config);
    ModelInfo hf;
    for (const std::string installed : {"huggingface", "modelscope"}) {
        reset_trace(fx);
        mm.download_registered_model(mm.get_model_info(name), true);
        const auto copy = mm.get_model_info(name);
        check(copy.downloaded && copy.registry_source == installed && !fx.trace.urls.empty(),
              "a missing Gemma variant downloads from the fixed default");
        if (installed == "huggingface") {
            hf = copy;
            source = "modelscope";
            check(ModelManager(config).get_model_info(name).resolved_paths == hf.resolved_paths,
                  "a fresh catalog with MS selected finds the installed HF variant");
        } else {
            stage(fs::u8path(hf.resolved_path("mmproj")), staged_gguf("vision"));
            source = "huggingface";
        }
        mm.invalidate_models_cache(true);
        reset_trace(fx);
        const auto local = mm.get_model_info(name);
        check(mm.get_downloaded_models().count(name) && mm.is_model_downloaded(name) &&
              local.registry_source == installed && local.resolved_paths == copy.resolved_paths &&
              fs::is_regular_file(fs::u8path(local.resolved_path("mmproj"))),
              "the list and load use the same installed weights and projector after a source switch");
        check(fx.trace.listings.empty() && fx.trace.urls.empty(), "local lookup does not contact a registry");
        fs::remove(fs::u8path(copy.resolved_path("mmproj")));
    }
    const auto ms = mm.get_model_info(name);
    mm.download_registered_model(ms);
    auto recovered = mm.get_model_info(name);
    check(recovered.downloaded && recovered.registry_source == "huggingface" &&
          recovered.resolved_paths == hf.resolved_paths && fx.trace.listings.empty() && fx.trace.urls.empty(),
          "a missing MS projector restores the complete HF variant without contacting a registry");
    stage(fs::u8path(ms.resolved_path("mmproj")), staged_gguf("vision"));
    fs::remove(fs::u8path(hf.resolved_path("mmproj")));
    mm.ensure_downloaded_for_load(name, recovered);
    check(recovered.downloaded && recovered.registry_source == "modelscope" && recovered.resolved_paths == ms.resolved_paths &&
          fx.trace.listings.empty() && fx.trace.urls.empty(),
          "a missing default HF projector loads the complete MS variant without contacting a registry");
    lemon::utils::set_models_dir("auto");
}

void test_fixed_source_switch_keeps_repository_backed_upscaler() {
    ShowAllModels show_all;
    Fixture fx = make_fixture();
    const std::string name = "RealESRGAN-x4plus-anime", weights = "RealESRGAN_x4plus_anime_6B.pth";
    stage(fx.stage / "amd-realesrgan-x4plus-anime-6b" / weights, std::string(128, 'x'));
    fx.script["amd/realesrgan-x4plus-anime-6b"] = ScriptedRepo{"upscaler-rev", {file(weights)}};
    std::string source = "huggingface";
    ModelManager mm(fixed_source_config(fx, source));
    mm.download_registered_model(mm.get_model_info(name), true);
    const auto path = mm.get_model_info(name).resolved_path();
    source = "modelscope";
    mm.invalidate_models_cache(true);
    const auto installed_at = fs::last_write_time(fs::u8path(path));
    mm.download_model(name, nlohmann::json::object(), false, nullptr, {}, true);
    check(mm.get_model_info(name).registry_source == "huggingface" && fs::last_write_time(fs::u8path(path)) == installed_at,
          "a name-only pull reuses the installed upscaler");

    const auto selected = mm.get_model_info(name);
    const auto ms = fs::path(mm.get_hf_cache_dir()) /
        lemon::registry_repo_cache_dir_name("amd/realesrgan-x4plus-anime-6b", RegistryId(source));
    stage(ms / "refs" / "main", "upscaler-rev");
    const auto replacement = ms / "snapshots" / "upscaler-rev" / weights;
    stage(replacement, read_file(fs::u8path(path)));
    fs::remove(fs::u8path(path));
    reset_trace(fx);
    mm.download_registered_model(selected, true);
    const auto recovered = mm.get_model_info(name);
    check(recovered.downloaded && recovered.registry_source == source &&
          fs::equivalent(fs::u8path(recovered.resolved_path()), replacement) &&
          fx.trace.listings.empty() && fx.trace.urls.empty(),
          "a missing HF upscaler recovers its complete MS copy without contacting a registry");
    mm.download_model(name, {{"source", "huggingface"}}, false, nullptr, {}, true);
    check(!fx.trace.urls.empty() && fs::is_regular_file(fs::u8path(path)) &&
          mm.get_model_info(name).registry_source == "huggingface",
          "an explicit HF pull downloads from HF despite the complete MS copy");
    auto explicit_hf = mm.get_model_info(name);
    fs::remove(fs::u8path(path));
    reset_trace(fx);
    mm.ensure_downloaded_for_load(name, explicit_hf);
    check(explicit_hf.registry_source == "huggingface" && fs::is_regular_file(fs::u8path(path)) && !fx.trace.urls.empty(),
          "a load after an explicit HF pull refetches HF despite the complete MS copy");
    mm.download_model(name, {{"source", "modelscope"}}, false, nullptr, {}, true);
    fs::remove(replacement);
    mm.invalidate_models_cache();
    auto explicit_ms = mm.get_model_info(name);
    reset_trace(fx);
    mm.ensure_downloaded_for_load(name, explicit_ms);
    check(explicit_ms.registry_source == "modelscope" && fs::is_regular_file(replacement) && !fx.trace.urls.empty(),
          "an explicit pull of the default MS source survives a rebuild while HF is complete");
}

void test_a_second_pull_reselects_but_refetches_nothing() {
    Fixture fx = make_fixture();
    ModelManager mm = fx.make_manager();
    mm.download_model("user.Pull-Char", definition(), false, nullptr, lemon::utils::CancelToken(), /*allow_backend_args=*/true);
    mm.download_model("user.Pull-Char", nlohmann::json::object(), false, nullptr, lemon::utils::CancelToken(), /*allow_backend_args=*/true);
    reset_trace(fx);

    const fs::path main_snapshot = repo_cache(mm, "vendor/repo") / "snapshots" / "snap-main-1";
    const auto installed_at = fs::last_write_time(main_snapshot / "model.gguf");

    mm.download_model("user.Pull-Char", nlohmann::json::object(), false, nullptr, lemon::utils::CancelToken(), /*allow_backend_args=*/true);

    check(!fx.trace.listings.empty(), "a re-pull still asks each source for its listing");
    check(fs::exists(main_snapshot / "model.gguf"), "an installed file stays installed");
    check(fs::last_write_time(main_snapshot / "model.gguf") == installed_at,
          "a re-pull writes no bytes for an installed file");
    check(read_file(repo_cache(mm, "vendor/repo") / "refs" / "main") == "snap-main-1",
          "the pin stays where it was");
}

RegistryFile sized_file(const std::string& path, const std::string& bytes,
                        const std::string& sha256) {
    RegistryFile f = file(path, sha256);
    f.size = bytes.size();
    return f;
}

// #4478: a release that changes one file moves only that file's bytes.
void test_an_update_with_one_changed_file_downloads_only_that_file() {
    Fixture fx = make_fixture();
    const std::string weights = staged_gguf("w1");
    const std::string config_v1 = "{\"v\":1}";
    const std::string config_v2 = "{\"v\":2}";
    const char* kWeights = "093ea1d18b1786c0a27dd8e93e9135c6b00e823d3446a838ba1f5e2f3903e7d3";
    const char* kConfigV1 = "afbf9d0f3560b0fd7795e81c42a0a79ee6b6fc67e064f77826aee642cad28d91";
    const char* kConfigV2 = "2b5442799fccc3af2e7e790017697373913b7afcac933d72fb5876de994f659a";
    const char* kTokenizer = "1a7674eb4ee78df7e1ac439a93c3fa8e3c945784d4dec9fd8e3011738b2f1d62";
    stage(fx.stage / "vendor-upd" / "model.gguf", weights);
    stage(fx.stage / "vendor-upd" / "config.json", config_v1);
    stage(fx.stage / "vendor-upd" / "tokenizer.model", "tok");
    fx.script["vendor/upd"] = ScriptedRepo{
        "upd-1", {sized_file("model.gguf", weights, kWeights),
                  sized_file("config.json", config_v1, kConfigV1),
                  sized_file("tokenizer.model", "tok", kTokenizer)}};
    ModelManager mm = fx.make_manager();
    const nlohmann::json def = {{"type", "llm"},
                                {"recipe", "llamacpp"},
                                {"checkpoints", {{"main", "vendor/upd:model.gguf"}}}};
    mm.download_model("user.Upd", def, false, nullptr, lemon::utils::CancelToken(),
                      /*allow_backend_args=*/true);

    const fs::path cache = repo_cache(mm, "vendor/upd");
    const fs::path old_snapshot = cache / "snapshots" / "upd-1";
    // Extra names for the installed files, so their inodes outlive the old snapshot.
    const fs::path keep = lemon::test::make_scratch_dir("update_keep");
    for (const std::string name : {"model.gguf", "tokenizer.model", "config.json"}) {
        fs::create_hard_link(old_snapshot / name, keep / name);
    }

    fx.script["vendor/upd@upd-1"] = fx.script["vendor/upd"];
    stage(fx.stage / "vendor-upd" / "config.json", config_v2);
    fx.script["vendor/upd"] = ScriptedRepo{
        "upd-2", {sized_file("model.gguf", weights, kWeights),
                  sized_file("config.json", config_v2, kConfigV2),
                  sized_file("tokenizer.model", "tok", kTokenizer)}};
    mm.download_model("user.Upd", nlohmann::json::object(), false, nullptr,
                      lemon::utils::CancelToken(), /*allow_backend_args=*/true);

    const fs::path new_snapshot = cache / "snapshots" / "upd-2";
    check(read_file(cache / "refs" / "main") == "upd-2", "the update moves the model to upd-2");
    check(fs::equivalent(keep / "model.gguf", new_snapshot / "model.gguf") &&
              fs::equivalent(keep / "tokenizer.model", new_snapshot / "tokenizer.model"),
          "the unchanged files are the installed bytes, not a new download");
    check(read_file(new_snapshot / "config.json") == config_v2 &&
              !fs::equivalent(keep / "config.json", new_snapshot / "config.json"),
          "only the changed file is downloaded");
}

// A Halogen model read in part from an `hf download --local-dir` copy.
struct HalogenFixture {
    Fixture fx = make_fixture();
    fs::path extra = lemon::test::make_scratch_dir("halogen_extra");
    lemon::RuntimeConfig config{nlohmann::json{{"extra_models_dir", extra.string()},
                                               {"disable_model_filtering", true},
                                               {"offline", false},
                                               {"no_fetch_executables", true}}};
    lemon::RuntimeConfig* previous = lemon::RuntimeConfig::global();
    const std::string main_bytes = "halogen main weights";
    const std::string draft_bytes = "halogen drafter weights";

    HalogenFixture() {
        lemon::RuntimeConfig::set_global(&config);
        lemon::utils::set_models_dir(
            lemon::utils::path_to_utf8(lemon::test::make_scratch_dir("halogen_models")));
        stage(fx.stage / "vendor-hgn" / "model.hgn", main_bytes);
        stage(fx.stage / "vendor-hgn" / "draft.hgn", draft_bytes);
        fx.script["vendor/hgn"] = ScriptedRepo{
            "hgn-1",
            {sized_file("model.hgn", main_bytes,
                        "16541181ab1cc4f8ec4eb8c0860f6c61b66a76ff81e62db991466cdb675bef60"),
             sized_file("draft.hgn", draft_bytes,
                        "a5265abc2b93bcd2b46aed300bb58fcceb1a00d03a887ed1144d0669dfe2af0a")}};
    }
    ~HalogenFixture() {
        lemon::utils::set_models_dir("auto");
        lemon::RuntimeConfig::set_global(previous);
    }

    static nlohmann::json definition() {
        return {{"type", "llm"},
                {"recipe", "halogen"},
                {"checkpoints",
                 {{"main", "vendor/hgn:model.hgn"}, {"draft", "vendor/hgn:draft.hgn"}}}};
    }
    std::size_t listings() const {
        return std::count_if(fx.trace.listings.begin(), fx.trace.listings.end(),
                             [](const std::string& l) { return l.rfind("vendor/hgn@", 0) == 0; });
    }
    bool fetched(const std::string& name) const {
        return std::any_of(fx.trace.urls.begin(), fx.trace.urls.end(), [&](const std::string& u) {
            return u.size() >= name.size() && u.compare(u.size() - name.size(), name.size(), name) == 0;
        });
    }
};

void test_a_halogen_pull_without_a_copy_lists_once() {
    HalogenFixture h;
    ModelManager mm = h.fx.make_manager();
    mm.download_model("user.HgnPlain", HalogenFixture::definition(), false, nullptr,
                      lemon::utils::CancelToken(), /*allow_backend_args=*/true);
    check(h.listings() == 1, "a Halogen pull with no copy lists the repository once");
    check(h.fetched("model.hgn") && h.fetched("draft.hgn"),
          "a Halogen pull with no copy downloads every file");
}

void test_a_halogen_pull_fetches_only_what_the_copy_lacks() {
    HalogenFixture h;
    stage(h.extra / "hgn-copy" / "model.hgn", h.main_bytes);
    ModelManager mm = h.fx.make_manager();
    mm.download_model("user.Hgn", HalogenFixture::definition(), false, nullptr,
                      lemon::utils::CancelToken(), /*allow_backend_args=*/true);
    const fs::path snapshot = repo_cache(mm, "vendor/hgn") / "snapshots" / "hgn-1";
    check(!h.fetched("model.hgn") && !fs::exists(snapshot / "model.hgn"),
          "the file the copy has is not downloaded");
    check(h.fetched("draft.hgn") && read_file(snapshot / "draft.hgn") == h.draft_bytes,
          "the file the copy lacks is downloaded");
    const ModelInfo info = mm.get_model_info("user.Hgn");
    check(info.checkpoint("main") == "vendor/hgn:model.hgn",
          "the model keeps its own main checkpoint");
    check(fs::equivalent(info.resolved_path("main"), h.extra / "hgn-copy" / "model.hgn"),
          "the main file is read from the copy");
}

void test_a_second_halogen_pull_rereads_a_copy_inside_models_dir() {
    HalogenFixture h;
    lemon::utils::set_models_dir(lemon::utils::path_to_utf8(h.extra));
    const fs::path copy = h.extra / "hgn-copy" / "model.hgn";
    stage(copy, h.main_bytes);
    ModelManager mm = h.fx.make_manager();
    mm.download_model("user.HgnOverlap", HalogenFixture::definition(), false, nullptr,
                      lemon::utils::CancelToken(), /*allow_backend_args=*/true);
    check(!h.fetched("model.hgn") &&
              fs::equivalent(mm.get_model_info("user.HgnOverlap").resolved_path("main"), copy),
          "with extra_models_dir as models_dir, the first pull reads the copy");
    reset_trace(h.fx);
    mm.download_model("user.HgnOverlap", HalogenFixture::definition(), false, nullptr,
                      lemon::utils::CancelToken(), /*allow_backend_args=*/true);
    check(!h.fetched("model.hgn"),
          "with extra_models_dir as models_dir, a second pull does not download the copy again");
    check(!fs::exists(repo_cache(mm, "vendor/hgn") / "snapshots" / "hgn-1" / "model.hgn") &&
              fs::equivalent(mm.get_model_info("user.HgnOverlap").resolved_path("main"), copy),
          "with extra_models_dir as models_dir, the second pull still reads the copy");
}

void test_a_release_during_a_halogen_pull_moves_no_bytes() {
    HalogenFixture h;
    stage(h.extra / "hgn-copy" / "model.hgn", h.main_bytes);
    h.fx.script["vendor/hgn"].moves = true;
    ModelManager mm = h.fx.make_manager();
    std::string error;
    try {
        mm.download_model("user.HgnMoving", HalogenFixture::definition(), false, nullptr,
                          lemon::utils::CancelToken(), /*allow_backend_args=*/true);
    } catch (const std::exception& e) {
        error = e.what();
    }
    check(error.find("changed while") != std::string::npos,
          "a release between the copy check and the fetch fails the pull: " + error);
    check(!h.fetched("draft.hgn"), "the failed pull downloads nothing");
}

void test_a_local_gguf_router_registers_with_its_sibling_head() {
    Fixture fx = make_fixture();
    const fs::path dir = fx.stage / "local-router";
    fs::create_directories(dir);
    stage(dir / "router-f16.gguf", "GGUF");
    // Without a Windows drive, so the path has no colon on any OS, as on Linux.
    const std::string base = (dir.root_directory() / dir.relative_path()).generic_u8string();
    const std::string gguf = base + "/router-f16.gguf";
    ModelManager mm = fx.make_manager();

    bool registered = true;
    try {
        mm.register_model("user.Local-Router",
                          {{"recipe", "llamacpp"},
                           {"source", "local_path"},
                           {"checkpoint", gguf},
                           {"labels", {"classification", "zero-shot"}}}, false, false, /*allow_backend_args=*/true);
        mm.register_model("user.Untagged-Router",
                          {{"recipe", "llamacpp"},
                           {"checkpoint", gguf},
                           {"labels", {"classification", "zero-shot"}}}, false, false, /*allow_backend_args=*/true);
    } catch (const std::exception& e) {
        registered = false;
        std::cerr << "  registration refused: " << e.what() << std::endl;
    }
    check(registered, "a GGUF path on disk needs no :variant to register");
    if (!registered) return;
    check(mm.get_model_info("user.Local-Router").checkpoint("rulehead") ==
              base + "/rulehead.bin",
          "a local router's head is the file beside its GGUF");
}

void test_a_pull_of_local_files_never_asks_a_registry() {
    Fixture fx = make_fixture();
    const fs::path dir = fx.stage / "local-pulled-router";
    fs::create_directories(dir);
    stage(dir / "router-f16.gguf", staged_gguf("router"));
    stage(dir / "rulehead.bin", "head");
    const std::string base = (dir.root_directory() / dir.relative_path()).generic_u8string();
    ModelManager mm = fx.make_manager();

    std::string pulled_error;
    try {
        // As POST /v1/pull does before it registers.
        nlohmann::json body = {{"recipe", "llamacpp"},
                               {"checkpoint", base + "/router-f16.gguf"},
                               {"labels", {"classification", "zero-shot"}}};
        lemon::apply_default_pull_source(body, "huggingface");
        mm.download_model("user.Pulled-Router", body, false, nullptr, lemon::utils::CancelToken(), /*allow_backend_args=*/true);
    } catch (const std::exception& e) {
        pulled_error = e.what();
    }
    check(pulled_error.empty(), "an untagged path on disk pulls: " + pulled_error);
    check(fx.trace.listings.empty() && fx.trace.urls.empty(),
          "a pull of files on this machine asks no registry for anything");
    if (pulled_error.empty()) {
        const auto info = mm.get_model_info("user.Pulled-Router");
        check(info.source == "local_path", "an untagged path on disk is recorded as local_path");
        check(mm.is_model_downloaded("user.Pulled-Router"), "its files count as downloaded");
    }

    fs::remove(dir / "rulehead.bin");
    std::string missing_error;
    try {
        mm.download_model("user.Pulled-Router", nlohmann::json::object(), false, nullptr, lemon::utils::CancelToken(), /*allow_backend_args=*/true);
    } catch (const std::exception& e) {
        missing_error = e.what();
    }
    check(missing_error.find("'rulehead'") != std::string::npos &&
              missing_error.find("rulehead.bin") != std::string::npos,
          "a missing local head is named, not fetched: " + missing_error);
    check(fx.trace.listings.empty(), "nor does a pull whose local head is missing");
}

void test_a_scheme_prefixed_router_downloads_from_its_repository() {
    Fixture fx = make_fixture();
    stage(fx.stage / "vendor-router" / "router-f16.gguf", staged_gguf("router"));
    stage(fx.stage / "vendor-router" / "rulehead.bin", "head");
    fx.script["vendor/router"] =
        ScriptedRepo{"snap-router-1", {file("router-f16.gguf"), file("rulehead.bin")}};
    ModelManager mm = fx.make_manager();

    std::string error;
    try {
        // As POST /v1/pull does before it registers.
        nlohmann::json body = {{"recipe", "llamacpp"},
                               {"checkpoint", "hf://vendor/router:router-f16.gguf"},
                               {"labels", {"classification", "zero-shot"}}};
        lemon::apply_default_pull_source(body, "modelscope");
        mm.download_model("user.Scheme-Router", body, false, nullptr, lemon::utils::CancelToken(), /*allow_backend_args=*/true);
    } catch (const std::exception& e) {
        error = e.what();
    }
    check(error.empty(), "an hf:// router pulls: " + error);
    check(std::none_of(fx.trace.listings.begin(), fx.trace.listings.end(),
                       [](const std::string& s) { return s.rfind("hf", 0) == 0; }),
          "no repository is named after the scheme");
    std::vector<std::string> got = fx.trace.urls;
    std::sort(got.begin(), got.end());
    check(got == std::vector<std::string>{"vendor/router:main:router-f16.gguf",
                                          "vendor/router:main:rulehead.bin"},
          "the GGUF and its implied head come from the same repository");
    if (error.empty()) {
        const auto info = mm.get_model_info("user.Scheme-Router");
        check(info.checkpoint() == "vendor/router:router-f16.gguf" &&
                  info.checkpoint("rulehead") == "vendor/router:rulehead.bin" &&
                  info.registry_source == "huggingface",
              "the stored row keeps no scheme and names the scheme's registry");
    }

    reset_trace(fx);
    nlohmann::json unnormalized = definition();
    unnormalized["checkpoints"]["main"] = "hf://vendor/repo:model.gguf";
    std::string refused;
    try {
        mm.download_model("user.Scheme-Raw", unnormalized, false, nullptr, lemon::utils::CancelToken(), /*allow_backend_args=*/true);
        mm.download_model("user.Scheme-Raw", nlohmann::json::object(), false, nullptr, lemon::utils::CancelToken(), /*allow_backend_args=*/true);
    } catch (const std::exception& e) {
        refused = e.what();
    }
    check(refused.find("registry scheme") != std::string::npos,
          "a row that kept its scheme is refused in words: " + refused);
    check(std::none_of(fx.trace.listings.begin(), fx.trace.listings.end(),
                       [](const std::string& s) { return s.rfind("hf@", 0) == 0; }),
          "and never lists a repository named 'hf'");
}

void test_a_relative_gguf_path_is_refused_in_words() {
    Fixture fx = make_fixture();
    ModelManager mm = fx.make_manager();
    for (const std::string relative : {"./models/router-f16.gguf", R"(..\models\router-f16.gguf)"}) {
        std::string error;
        try {
            nlohmann::json body = {{"recipe", "llamacpp"},
                                   {"checkpoint", relative},
                                   {"labels", {"classification", "zero-shot"}}};
            lemon::apply_default_pull_source(body, "huggingface");
            mm.download_model("user.Relative-Router", body, false, nullptr, lemon::utils::CancelToken(), /*allow_backend_args=*/true);
        } catch (const std::exception& e) {
            error = e.what();
        }
        check(error.find("absolute path") != std::string::npos,
              "a relative GGUF path asks for an absolute one: " + error);
    }
    check(fx.trace.listings.empty(), "a relative path asks no registry");
}

void test_a_missing_aux_checkpoint_is_refused_in_words() {
    Fixture fx = make_fixture();
    nlohmann::json def = definition();
    def["checkpoints"]["side"] = "vendor/aux:ghost.bin";
    ModelManager mm = fx.make_manager();

    bool threw = false;
    try {
        mm.download_model("user.Pull-Refuse", def, false, nullptr, lemon::utils::CancelToken(), /*allow_backend_args=*/true);
        mm.download_model("user.Pull-Refuse", nlohmann::json::object(), false, nullptr, lemon::utils::CancelToken(), /*allow_backend_args=*/true);
    } catch (const MissingCheckpointError& e) {
        threw = true;
        check(std::string(e.what()).find("Additional checkpoint file not found") !=
                  std::string::npos,
              "the refusal names the missing aux checkpoint");
        check(e.checkpoint_type == "side", "the refusal carries the missing checkpoint's role");
    }
    check(threw, "a missing aux variant fails the pull");
    check(std::none_of(fx.trace.urls.begin(), fx.trace.urls.end(),
                       [](const std::string& s) { return s.rfind("vendor/repo:", 0) == 0; }),
          "nothing downloads once the aux checkpoint is refused");
}

void test_a_malformed_aux_checkpoint_never_reaches_the_wire() {
    Fixture fx = make_fixture();
    nlohmann::json def = definition();
    def["checkpoints"]["side"] = "just-a-file.gguf";
    ModelManager mm = fx.make_manager();

    bool threw = false;
    try {
        mm.download_model("user.Pull-Malformed", def, false, nullptr, lemon::utils::CancelToken(), /*allow_backend_args=*/true);
        mm.download_model("user.Pull-Malformed", nlohmann::json::object(), false, nullptr, lemon::utils::CancelToken(), /*allow_backend_args=*/true);
    } catch (const std::exception& e) {
        threw = true;
        check(std::string(e.what()).find("exact repository variant") != std::string::npos,
              "the refusal explains the grammar");
    }
    check(threw, "a malformed aux checkpoint fails the pull");
    check(fx.trace.urls.empty(), "a malformed definition opens no connections");
}

void test_a_cancelled_pull_stops_before_the_first_byte() {
    Fixture fx = make_fixture();
    ModelManager mm = fx.make_manager();
    mm.download_model("user.Pull-Cancel", definition(), false, nullptr, lemon::utils::CancelToken(), /*allow_backend_args=*/true);
    // The registration call already fetched; clear the bytes so the cancelled
    // pull below has real work it must not do.
    for (const auto* repo : {"vendor/repo", "vendor/aux"}) {
        fs::remove_all(repo_cache(mm, repo));
    }

    std::atomic<bool> flag{true};
    lemon::utils::CancelToken token;
    token.flag = &flag;
    bool threw = false;
    try {
        mm.download_model("user.Pull-Cancel", nlohmann::json::object(), false, nullptr, token, /*allow_backend_args=*/true);
    } catch (const std::exception& e) {
        threw = true;
        check(std::string(e.what()).find("cancelled") != std::string::npos,
              "the refusal says cancelled");
    }
    check(threw, "a cancelled token stops the pull");
    check(!fs::exists(repo_cache(mm, "vendor/repo") / "snapshots" / "snap-main-1" / "model.gguf"),
          "a cancelled pull leaves no artifact");
}

void test_queued_inline_pull_uses_the_current_registered_components() {
    Fixture fx = make_fixture();
    for (const std::string name : {"original", "current"}) {
        stage(fx.stage / ("vendor-inline-" + name) / "model.gguf", staged_gguf(name));
        fx.script["vendor/inline-" + name] = ScriptedRepo{"snap-inline-1", {file("model.gguf")}};
    }
    ModelManager mm = fx.make_manager();
    const nlohmann::json original_child = {{"model_name", "user.InlineOriginal"},
        {"recipe", "llamacpp"}, {"checkpoint", "vendor/inline-original:model.gguf"}};
    mm.register_model("user.QueuedInline", {{"recipe", "collection.omni"},
        {"components", {"user.InlineOriginal"}}, {"models", {original_child}}}, true, true, true);
    const nlohmann::json current_child = {{"model_name", "user.InlineCurrent"},
        {"recipe", "llamacpp"}, {"checkpoint", "vendor/inline-current:model.gguf"},
        {"recipe_options", {{"llamacpp_args", "--threads 3"}}}};
    mm.register_model("user.QueuedInline", {{"recipe", "collection.omni"},
        {"components", {"user.InlineCurrent"}}, {"models", {current_child}},
        {"recipe_options", {{"llamacpp_args", "--threads 2"}}}}, true, true, true);
    const fs::path registry_file = lemon::utils::path_from_utf8(
        lemon::utils::get_config_dir()) / "user_models.json";
    auto before = nlohmann::json::parse(read_file(registry_file));
    const auto options_before = mm.options("user.InlineCurrent").at("saved");
    int completed = 0;
    mm.download_model("user.QueuedInline", {{"components", {"user.InlineOriginal"}}}, true,
        [&](const lemon::DownloadProgress& progress) {
            if (progress.complete) ++completed;
            return true;
        }, {}, false);
    check(completed == 1, "queued inline pull completes once");
    check(fs::is_regular_file(repo_cache(mm, "vendor/inline-current") /
              "snapshots" / "snap-inline-1" / "model.gguf") &&
          !fs::exists(repo_cache(mm, "vendor/inline-original") /
              "snapshots" / "snap-inline-1" / "model.gguf"),
          "queued inline pull downloads current components instead of the stale payload");
    auto after = nlohmann::json::parse(read_file(registry_file));
    before.at("InlineCurrent").erase("size");
    after.at("InlineCurrent").erase("size");
    check(after == before && mm.options("user.InlineCurrent").at("saved") == options_before,
          "queued inline pull preserves admin definitions and backend arguments");
    mm.invalidate_models_cache();
    const auto info = mm.get_model_info("user.QueuedInline");
    check(info.downloaded && info.components == std::vector<std::string>{"user.InlineCurrent"},
          "queued inline parent is available using its current registered components");
}

void test_pointer_collection_pull_requires_its_manifest(bool cached) {
    Fixture fx = make_fixture();
    const std::string suffix = cached ? "Cached" : "Fresh";
    const std::string parent = "user.Queued" + suffix;
    const std::string child = "user.Queued" + suffix + "Child";
    const std::string second_child = "user.Queued" + suffix + "SecondChild";
    const std::string second_repo = "vendor/queued-second-" + suffix;
    stage(fx.stage / ("vendor-queued-second-" + suffix) / "model.gguf", staged_gguf("second"));
    fx.script[second_repo] = ScriptedRepo{"snap-second-1", {file("model.gguf")}};
    const std::string repo = "vendor/queued-" + suffix;
    const std::string filename = "queued-" + suffix + ".json";
    nlohmann::json original_child = {{"model_name", child}, {"recipe", "llamacpp"},
        {"checkpoint", "vendor/repo:model.gguf"}};
    const nlohmann::json second_definition = {{"model_name", second_child}, {"recipe", "llamacpp"},
        {"checkpoint", second_repo + ":model.gguf"}};
    const nlohmann::json manifest = {{"recipe", "collection.omni"},
        {"components", {child, second_child}}, {"models", {original_child, second_definition}}};
    stage(fx.stage / ("vendor-queued-" + suffix) / filename, manifest.dump());
    fx.script[repo] = ScriptedRepo{"snap-collection-1", {file(filename)}};
    ModelManager mm = fx.make_manager();
    nlohmann::json imported = manifest;
    imported["checkpoint"] = "vendor/stale-" + suffix;
    mm.register_model(parent, imported, true, true, true);

    const nlohmann::json admin_parent = {{"recipe", "collection.omni"},
        {"checkpoint", repo}, {"recipe_options", {{"llamacpp_args", "--threads 2"}}}};
    mm.register_model(parent, admin_parent, true, true, true);
    nlohmann::json admin_child = original_child;
    admin_child["checkpoint"] = "vendor/repo:other.gguf";
    admin_child["recipe_options"] = {{"llamacpp_args", "--threads 3"}};
    mm.register_model(child, admin_child, false, true, true);
    check(!mm.is_model_downloaded(parent), "fresh pointer starts unavailable: " + suffix);
    if (cached) {
        mm.download_model(parent, nlohmann::json::object(), true, nullptr, {}, true);
    }
    const fs::path registry_file = lemon::utils::path_from_utf8(
        lemon::utils::get_config_dir()) / "user_models.json";
    auto before = nlohmann::json::parse(read_file(registry_file));
    const auto options_before = mm.options(child).at("saved");
    reset_trace(fx);
    int completed = 0;
    std::string error;
    try {
        mm.download_model(parent, nlohmann::json::object(), true,
            [&](const lemon::DownloadProgress& progress) {
                if (progress.complete) ++completed;
                return true;
            }, {}, false);
    } catch (const std::exception& e) {
        error = e.what();
    }
    check(error.empty() && completed == 1,
          "pointer pull completes once after manifest resolution: " + suffix + ": " + error);
    const fs::path cached_manifest = repo_cache(mm, repo) / "snapshots" /
        "snap-collection-1" / filename;
    check(fs::is_regular_file(cached_manifest), "pointer pull caches its manifest: " + suffix);
    if (cached) {
        check(fx.trace.listings.empty() && fx.trace.urls.empty(),
              "cached pointer pull reuses acquired manifest and components");
    }
    auto after = nlohmann::json::parse(read_file(registry_file));
    before.at(child.substr(5)).erase("size");
    after.at(child.substr(5)).erase("size");
    before.at(second_child.substr(5)).erase("size");
    after.at(second_child.substr(5)).erase("size");
    check(after == before && mm.options(child).at("saved") == options_before,
          "pointer pull preserves admin definitions and backend arguments: " + suffix);
    mm.invalidate_models_cache();
    const auto info = mm.get_model_info(parent);
    check(info.checkpoint() == repo && info.components == std::vector<std::string>{child, second_child} &&
          info.downloaded && mm.get_downloaded_models().count(parent) == 1,
          "pointer parent is available after rebuilding from its current manifest: " + suffix);
    const auto current_child = mm.get_model_info(child);
    check(current_child.checkpoint() == "vendor/repo:other.gguf" && current_child.downloaded,
          "manifest keeps the current local component definition: " + suffix);
    check(mm.is_model_downloaded(second_child) &&
          fs::is_regular_file(repo_cache(mm, second_repo) / "snapshots" /
              "snap-second-1" / "model.gguf"),
          "pointer pull acquires the entire current manifest: " + suffix);
}

void test_pointer_collection_pull_rejects_an_unavailable_manifest() {
    Fixture fx = make_fixture();
    ModelManager mm = fx.make_manager();
    const std::string child = "user.QueuedUnavailableChild";
    const nlohmann::json child_definition = {{"model_name", child}, {"recipe", "llamacpp"},
        {"checkpoint", "vendor/repo:model.gguf"}};
    mm.register_model("user.QueuedUnavailable", {{"recipe", "collection.omni"},
        {"checkpoint", "vendor/unavailable-collection"}, {"components", {child}},
        {"models", {child_definition}}}, true, true, true);
    mm.download_model(child, nlohmann::json::object(), true, nullptr, {}, true);
    reset_trace(fx);
    int completed = 0;
    bool rejected = false;
    try {
        mm.download_model("user.QueuedUnavailable", nlohmann::json::object(), true,
            [&](const lemon::DownloadProgress& progress) {
                if (progress.complete) ++completed;
                return true;
            }, {}, false);
    } catch (const std::exception&) {
        rejected = true;
    }
    check(rejected && completed == 0,
          "an unavailable pointer manifest rejects the pull without a success event");
    mm.invalidate_models_cache();
    check(!mm.is_model_downloaded("user.QueuedUnavailable"),
          "a downloaded child cannot make a pointer without its manifest available");
}

void test_search_is_a_source_answer() {
    // The real adapters, offline: every built-in host answers the search question.
    for (const auto& host : {lemon::models::huggingface_descriptor().id,
                             lemon::models::modelscope_descriptor().id}) {
        ArtifactRef ref;
        ref.registry = host;
        const auto repository =
            lemon::models::create_repository(host, ref, SourcePlacement{});
        check(repository->supports_search(), "a built-in source offers search");
    }

    // A source that cannot search says so, and its search throws rather than lie.
    Fixture fx;
    ArtifactRef ref;
    ref.registry = lemon::models::RegistryId("quiet");
    ScriptedRepository quiet(ref, fx.script, fx.stage.string(), &fx.trace);
    check(!quiet.supports_search(), "a plain source declines search");
    bool threw = false;
    try {
        quiet.search("anything", 5, lemon::RegistrySearchFormat::Any);
    } catch (const std::logic_error&) {
        threw = true;
    }
    check(threw, "search on a silent source throws instead of pretending");
}


const char* kInterruptedSha256 =
    "ad7acc2eff398fb50bad67b56211a40a93616aa22c5e44367fed4158a23f8465";
const char* kRepullSha256 =
    "bf4c8915013561a662658cc7f8a91aba4cb37750acf690e8529ceda5f69cf5d9";

nlohmann::json single_repo_definition(const std::string& repo_id) {
    return {{"type", "llm"},
            {"recipe", "llamacpp"},
            {"checkpoints", {{"main", repo_id + ":model.gguf"}}}};
}

void add_repo_fixture(Fixture& fx, const std::string& repo_id, const std::string& snapshot,
                      const std::map<std::string, std::string>& staged_files,
                      const std::map<std::string, std::string>& digests) {
    std::string flat = repo_id;
    for (auto& c : flat) {
        if (c == '/') c = '-';
    }
    std::vector<RegistryFile> files;
    for (const auto& [name, bytes] : staged_files) {
        stage(fx.stage / flat / name, bytes);
        const auto digest = digests.find(name);
        files.push_back(file(name, digest == digests.end() ? "" : digest->second));
    }
    fx.script[repo_id] = ScriptedRepo{snapshot, files};
}

void test_failed_first_pull_stays_uncommitted_until_retry() {
    Fixture fx;
    fx.stage = lemon::test::make_scratch_dir("pull_interrupted_stage");
    const std::map<std::string, std::string> files = {
        {"model.gguf", staged_gguf("interrupted")},
        {"config.json", "{\"arch\":\"tiny\"}"},
        {"tokenizer.model", "tok"},
    };
    add_repo_fixture(fx, "vendor/interrupted", "snap-int-1", files,
                     {{"model.gguf", kInterruptedSha256}});
    const fs::path staged_tokenizer = fx.stage / "vendor-interrupted" / "tokenizer.model";
    const fs::path saved_tokenizer =
        lemon::test::make_scratch_dir("pull_interrupted_saved") / "tokenizer.model";
    fs::copy_file(staged_tokenizer, saved_tokenizer);
    fs::remove(staged_tokenizer);

    ModelManager mm = fx.make_manager();
    const auto definition = single_repo_definition("vendor/interrupted");
    bool threw = false;
    try {
        mm.download_model("user.Pull-Interrupted", definition, false, nullptr,
                          lemon::utils::CancelToken(), /*allow_backend_args=*/true);
    } catch (const std::exception&) {
        threw = true;
    }
    check(threw, "a pull failing before activation throws");

    const fs::path repo = repo_cache(mm, "vendor/interrupted");
    const fs::path snapshot = repo / "snapshots" / "snap-int-1";
    check(fs::exists(snapshot / "model.gguf"), "files fetched before the failure stay");
    check(fs::exists(snapshot / ".download_manifest.json"),
          "an interrupted first pull leaves its manifest");
    check(!fs::exists(repo / "refs" / "main"), "an interrupted first pull writes no active ref");

    mm.invalidate_models_cache();
    ModelInfo interrupted = mm.get_model_info("user.Pull-Interrupted");
    check(!interrupted.downloaded, "an uncommitted snapshot is not reported downloaded");
    check(interrupted.resolved_path("main").empty(),
          "an uncommitted snapshot resolves no GGUF");

    // Corrupt the complete copy on disk: the retry must verify it against the manifest
    // hash rather than trust the name, and reuse the untouched sibling.
    const fs::path downloaded_model = snapshot / "model.gguf";
    stage(downloaded_model, "GGUF" + std::string(2059, 'z'));
    const fs::path untouched_config = snapshot / "config.json";
    const auto config_mtime = fs::last_write_time(untouched_config);

    fs::copy_file(saved_tokenizer, staged_tokenizer);
    mm.download_model("user.Pull-Interrupted", nlohmann::json::object(), false, nullptr,
                      lemon::utils::CancelToken(), /*allow_backend_args=*/true);

    check(read_file(downloaded_model) == staged_gguf("interrupted"),
          "retry re-downloads a file that fails hash verification");
    check(fs::last_write_time(untouched_config) == config_mtime,
          "retry reuses a file whose hash already verifies");
    check(!fs::exists(snapshot / ".download_manifest.json"),
          "a successful retry removes the manifest");
    check(read_file(repo / "refs" / "main") == "snap-int-1",
          "a successful retry activates the snapshot");

    mm.invalidate_models_cache();
    ModelInfo done = mm.get_model_info("user.Pull-Interrupted");
    check(done.downloaded, "a successful retry updates the downloaded status");
    check(fs::path(done.resolved_path("main")).filename() == "model.gguf",
          "a successful retry resolves the GGUF");
}

void test_failed_repull_keeps_active_snapshot_downloaded() {
    Fixture fx;
    fx.stage = lemon::test::make_scratch_dir("pull_repull_stage");
    const std::map<std::string, std::string> files = {
        {"model.gguf", staged_gguf("repull")},
        {"config.json", "{\"arch\":\"tiny\"}"},
        {"tokenizer.model", "tok"},
    };
    add_repo_fixture(fx, "vendor/repull", "snap-repull-1", files,
                     {{"model.gguf", kRepullSha256}});

    ModelManager mm = fx.make_manager();
    mm.download_model("user.Repull-Active", single_repo_definition("vendor/repull"), false,
                      nullptr, lemon::utils::CancelToken(), /*allow_backend_args=*/true);
    mm.invalidate_models_cache();
    check(mm.get_model_info("user.Repull-Active").downloaded, "the first pull activates the model");

    const fs::path repo = repo_cache(mm, "vendor/repull");
    const fs::path snapshot = repo / "snapshots" / "snap-repull-1";
    const fs::path active_model = snapshot / "model.gguf";
    const auto model_mtime = fs::last_write_time(active_model);
    const fs::path staged_tokenizer = fx.stage / "vendor-repull" / "tokenizer.model";
    const fs::path saved_tokenizer =
        lemon::test::make_scratch_dir("pull_repull_saved") / "tokenizer.model";
    fs::copy_file(staged_tokenizer, saved_tokenizer);
    fs::remove(staged_tokenizer);

    bool queried_during_repull = false;
    bool downloaded_during_repull = true;
    auto during_repull = [&](const auto&) -> bool {
        if (!queried_during_repull) {
            queried_during_repull = true;
            downloaded_during_repull = mm.is_model_downloaded("user.Repull-Active");
        }
        return true;
    };

    bool threw = false;
    try {
        mm.download_model("user.Repull-Active", nlohmann::json::object(), false, during_repull,
                          lemon::utils::CancelToken(), /*allow_backend_args=*/true);
    } catch (const std::exception&) {
        threw = true;
    }
    check(threw, "a failing re-pull of the active snapshot throws");
    check(queried_during_repull && !downloaded_during_repull,
          "another client sees the manifest and caches the model as not downloaded");
    check(!fs::exists(snapshot / ".download_manifest.json"),
          "the failed re-pull clears its manifest from the active snapshot");

    ModelInfo active = mm.get_model_info("user.Repull-Active");
    check(active.downloaded,
          "a failed re-pull does not hide the already active model from the catalog");
    check(fs::path(active.resolved_path("main")).filename() == "model.gguf",
          "the active snapshot still resolves its GGUF while the retry manifest sits there");
    check(read_file(repo / "refs" / "main") == "snap-repull-1",
          "the active ref stays on the committed snapshot");

    fs::copy_file(saved_tokenizer, staged_tokenizer);
    mm.download_model("user.Repull-Active", nlohmann::json::object(), false, nullptr,
                      lemon::utils::CancelToken(), /*allow_backend_args=*/true);
    check(fs::last_write_time(active_model) == model_mtime,
          "the successful re-pull writes no bytes for the active model");
    check(!fs::exists(snapshot / ".download_manifest.json"),
          "the successful re-pull cleans up its manifest");
    mm.invalidate_models_cache();
    check(mm.get_model_info("user.Repull-Active").downloaded,
          "the active model stays downloaded after the retry completes");
}

void test_failed_repull_keeps_manifest_when_shard_missing() {
    Fixture fx;
    fx.stage = lemon::test::make_scratch_dir("pull_shards_stage");
    const std::string first_shard = "Q4_K_M/model-00001-of-00002.gguf";
    const std::string second_shard = "Q4_K_M/model-00002-of-00002.gguf";
    const std::map<std::string, std::string> files = {
        {first_shard, staged_gguf("shard1")},
        {second_shard, staged_gguf("shard2")},
    };
    add_repo_fixture(fx, "vendor/shards", "snap-shards-1", files,
                     {{first_shard, "0c2cc15e39a6401f79cc491581af5e3c2efb8c39c5c7ae6c6a67f8e86b8269c6"},
                      {second_shard, "169d897fe99d30e045d1f0c43c54c317721a9bb42ae940a459ae3a3b387f0e9e"}});
    const auto definition = nlohmann::json{{"type", "llm"},
                                           {"recipe", "llamacpp"},
                                           {"checkpoints", {{"main", "vendor/shards:Q4_K_M"}}}};

    ModelManager mm = fx.make_manager();
    mm.download_model("user.Sharded-Active", definition, false, nullptr,
                      lemon::utils::CancelToken(), /*allow_backend_args=*/true);
    mm.invalidate_models_cache();
    check(mm.get_model_info("user.Sharded-Active").downloaded,
          "the sharded variant pull activates the model");

    const fs::path repo = repo_cache(mm, "vendor/shards");
    const fs::path snapshot = repo / "snapshots" / "snap-shards-1";
    const fs::path second = snapshot / second_shard;
    stage(second, staged_gguf("corrupt"));
    stage(fx.stage / "vendor-shards" / second_shard, staged_gguf("corrupt-upstream"));

    bool threw = false;
    try {
        mm.download_model("user.Sharded-Active", nlohmann::json::object(), false, nullptr,
                          lemon::utils::CancelToken(), /*allow_backend_args=*/true);
    } catch (const std::exception&) {
        threw = true;
    }
    check(threw, "a re-pull failing to replace a shard throws");
    check(!fs::exists(second), "the mismatched shard is removed before the failure");
    check(fs::exists(snapshot / ".download_manifest.json"),
          "the manifest stays while a planned shard is missing");
    check(!mm.is_model_downloaded("user.Sharded-Active"),
          "a variant missing a later shard is not reported downloaded");
}

void test_failed_repull_keeps_manifest_when_support_file_missing() {
    Fixture fx;
    fx.stage = lemon::test::make_scratch_dir("pull_support_stage");
    const std::map<std::string, std::string> files = {
        {"model.gguf", staged_gguf("repull")},
        {"tokenizer.json", "tok"},
    };
    add_repo_fixture(fx, "vendor/support", "snap-support-1", files,
                     {{"model.gguf", kRepullSha256},
                      {"tokenizer.json",
                       "1a7674eb4ee78df7e1ac439a93c3fa8e3c945784d4dec9fd8e3011738b2f1d62"}});

    ModelManager mm = fx.make_manager();
    mm.download_model("user.Support-Active", single_repo_definition("vendor/support"), false,
                      nullptr, lemon::utils::CancelToken(), /*allow_backend_args=*/true);
    mm.invalidate_models_cache();
    check(mm.get_model_info("user.Support-Active").downloaded,
          "the first pull activates the model with its support file");

    const fs::path repo = repo_cache(mm, "vendor/support");
    const fs::path snapshot = repo / "snapshots" / "snap-support-1";
    stage(snapshot / "tokenizer.json", "corrupt");
    stage(fx.stage / "vendor-support" / "tokenizer.json", "tampered");

    bool threw = false;
    try {
        mm.download_model("user.Support-Active", nlohmann::json::object(), false, nullptr,
                          lemon::utils::CancelToken(), /*allow_backend_args=*/true);
    } catch (const std::exception&) {
        threw = true;
    }
    check(threw, "a re-pull failing to replace a support file throws");
    check(!fs::exists(snapshot / "tokenizer.json"),
          "the mismatched support file is removed before the failure");
    check(fs::exists(snapshot / ".download_manifest.json"),
          "the manifest stays while a planned support file is missing");
    check(!mm.is_model_downloaded("user.Support-Active"),
          "a variant missing its support file is not reported downloaded");
}

void test_failed_repull_keeps_manifest_when_checkpoint_links_outside() {
    Fixture fx;
    fx.stage = lemon::test::make_scratch_dir("pull_link_stage");
    add_repo_fixture(fx, "vendor/linked", "snap-linked-1",
                     {{"model.gguf", staged_gguf("repull")}},
                     {{"model.gguf", kRepullSha256}});

    ModelManager mm = fx.make_manager();
    mm.download_model("user.Linked-Active", single_repo_definition("vendor/linked"), false,
                      nullptr, lemon::utils::CancelToken(), /*allow_backend_args=*/true);
    mm.invalidate_models_cache();
    check(mm.get_model_info("user.Linked-Active").downloaded,
          "the first pull activates the model before its checkpoint is relinked");

    const fs::path snapshot = repo_cache(mm, "vendor/linked") / "snapshots" / "snap-linked-1";
    const fs::path outside = fx.stage / "outside.gguf";
    stage(outside, staged_gguf("repull"));
    fs::remove(snapshot / "model.gguf");
    std::error_code link_ec;
    fs::create_symlink(outside, snapshot / "model.gguf", link_ec);
    if (link_ec) {
        std::cout << "[SKIP] symlink unavailable (" << link_ec.message() << ")" << std::endl;
        return;
    }

    bool threw = false;
    try {
        mm.download_model("user.Linked-Active", nlohmann::json::object(), false, nullptr,
                          lemon::utils::CancelToken(), /*allow_backend_args=*/true);
    } catch (const std::exception&) {
        threw = true;
    }
    check(threw, "a re-pull through a link outside the cache throws");
    check(fs::exists(snapshot / ".download_manifest.json"),
          "the manifest stays when a planned file links outside the cache");
    check(!mm.is_model_downloaded("user.Linked-Active"),
          "a checkpoint linked outside the cache is not reported downloaded");
}

enum class Interruption { ForeignWriter, ClientGone, TokenCancelled, InvalidGguf };

void test_failed_repull_keeps_manifest_it_should_not_clear(Interruption kind) {
    Fixture fx;
    fx.stage = lemon::test::make_scratch_dir("pull_marker_stage");
    add_repo_fixture(fx, "vendor/marker", "snap-marker-1",
                     {{"model.gguf", staged_gguf("repull")}, {"tokenizer.model", "tok"}}, {});

    ModelManager mm = fx.make_manager();
    mm.download_model("user.Marker-Active", single_repo_definition("vendor/marker"), false,
                      nullptr, lemon::utils::CancelToken(), /*allow_backend_args=*/true);

    const fs::path snapshot = repo_cache(mm, "vendor/marker") / "snapshots" / "snap-marker-1";
    const fs::path manifest = snapshot / ".download_manifest.json";
    const std::string foreign = "{\"model_name\":\"another-writer\"}";
    if (kind == Interruption::ForeignWriter || kind == Interruption::InvalidGguf) {
        fs::remove(fx.stage / "vendor-marker" / "tokenizer.model");
    }
    bool reported = false;
    bool token_cancelled = false;
    lemon::utils::CancelToken token;
    token.should_cancel = [&] { return token_cancelled; };
    auto during_repull = [&](const auto& progress) -> bool {
        // Past model.gguf's own check, so nothing re-downloads it.
        if (kind == Interruption::InvalidGguf && progress.file == "tokenizer.model") {
            stage(snapshot / "model.gguf", "<html>");
        }
        if (!reported) {
            if (kind == Interruption::ForeignWriter) stage(manifest, foreign);
            token_cancelled = kind == Interruption::TokenCancelled;
        }
        reported = true;
        return kind != Interruption::ClientGone;
    };

    bool threw = false;
    try {
        mm.download_model("user.Marker-Active", nlohmann::json::object(), false, during_repull,
                          token, /*allow_backend_args=*/true);
    } catch (const std::exception&) {
        threw = true;
    }
    check(threw && reported, "the interrupted re-pull throws after reporting progress");
    switch (kind) {
        case Interruption::ForeignWriter:
            check(fs::exists(manifest) && read_file(manifest) == foreign,
                  "a failed re-pull leaves another writer's manifest alone");
            break;
        case Interruption::ClientGone:
            check(fs::exists(manifest), "a client cancel leaves the manifest without verifying");
            break;
        case Interruption::TokenCancelled:
            check(fs::exists(manifest), "a token cancel leaves the manifest of a hashless plan");
            break;
        case Interruption::InvalidGguf:
            check(fs::exists(manifest), "an invalid hashless GGUF keeps the manifest");
            check(read_file(snapshot / "model.gguf") == "<html>",
                  "the invalid GGUF is still in place");
            break;
    }
}

}  // namespace

int main() {
    lemon::test::state_dir();
    test_a_pull_lands_exactly_the_selected_files();
    test_a_suggested_pull_uses_the_default_source();
    test_fixed_source_switch_keeps_the_installed_gemma_variant();
    test_fixed_source_switch_keeps_repository_backed_upscaler();
    test_a_second_pull_reselects_but_refetches_nothing();
    test_an_update_with_one_changed_file_downloads_only_that_file();
    test_a_halogen_pull_without_a_copy_lists_once();
    test_a_halogen_pull_fetches_only_what_the_copy_lacks();
    test_a_second_halogen_pull_rereads_a_copy_inside_models_dir();
    test_a_release_during_a_halogen_pull_moves_no_bytes();
    test_a_missing_aux_checkpoint_is_refused_in_words();
    test_a_scheme_prefixed_router_downloads_from_its_repository();
    test_a_relative_gguf_path_is_refused_in_words();
    test_a_local_gguf_router_registers_with_its_sibling_head();
    test_a_pull_of_local_files_never_asks_a_registry();
    test_a_malformed_aux_checkpoint_never_reaches_the_wire();
    test_a_cancelled_pull_stops_before_the_first_byte();
    test_queued_inline_pull_uses_the_current_registered_components();
    test_pointer_collection_pull_requires_its_manifest(false);
    test_pointer_collection_pull_requires_its_manifest(true);
    test_pointer_collection_pull_rejects_an_unavailable_manifest();
    test_search_is_a_source_answer();
    test_failed_first_pull_stays_uncommitted_until_retry();
    test_failed_repull_keeps_active_snapshot_downloaded();
    test_failed_repull_keeps_manifest_when_shard_missing();
    test_failed_repull_keeps_manifest_when_support_file_missing();
    test_failed_repull_keeps_manifest_when_checkpoint_links_outside();
    for (const auto kind : {Interruption::ForeignWriter, Interruption::ClientGone,
                            Interruption::TokenCancelled, Interruption::InvalidGguf}) {
        test_failed_repull_keeps_manifest_it_should_not_clear(kind);
    }

    if (!g_failures.empty()) {
        std::cerr << g_failures.size() << " failure(s)" << std::endl;
        return 1;
    }
    std::cout << "all pull registry checks passed" << std::endl;
    return 0;
}
