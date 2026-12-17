// One binary, the suites below run in order in one process. Each keeps its scratch
// directories and its own failure count; the only shared state is the process-wide
// models directory, which every suite sets on entry.

#include "lemon/backend_manager.h"
#include "lemon/backends/backend_descriptor_registry.h"
#include "lemon/backends/backend_ops.h"
#include "lemon/backends/backend_registry.h"
#include "lemon/backends/backend_utils.h"
#include "lemon/backends/fastflowlm/fastflowlm_server.h"
#include "lemon/backends/hf_cache_util.h"
#include "lemon/model_manager.h"
#include "lemon/models/artifact_ref.h"
#include "lemon/runtime_config.h"
#include "lemon/recipe_options.h"
#include "lemon/utils/custom_args.h"
#include "lemon/utils/path_utils.h"
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <set>
#include <string>
#include "lemon/backends/vllm/vllm_server.h"
#include "lemon/backends/whispercpp/whispercpp_server.h"
#include "lemon/models/registry_id.h"
#include "lemon/backends/fastflowlm/fastflowlm_models.h"
#include <stdexcept>
#include <vector>

// What each backend says its models need fetched. The ingest path asks this
// question instead of naming backends, so the three answers are pinned here.
namespace download_policy {

// What each backend says its models need fetched. The ingest path asks this
// question instead of naming backends, so the three answers are pinned here.


using lemon::ModelInfo;
using lemon::backends::BackendOpsContext;
using lemon::backends::DownloadPolicy;
using lemon::backends::ops_for;

namespace {

int g_failures = 0;

void check(const std::string& what, bool ok) {
    std::printf("[%s] %s\n", ok ? "PASS" : "FAIL", what.c_str());
    if (!ok) ++g_failures;
}

DownloadPolicy policy_for(const std::string& recipe) {
    ModelInfo info;
    info.recipe = recipe;
    return ops_for(recipe)->plan_download(info, BackendOpsContext{});
}

}  // namespace

int run() {
    check("a registry model is fetched into the models directory",
          policy_for("llamacpp") == DownloadPolicy::Repository);
    check("flm pulls its own weights", policy_for("flm") == DownloadPolicy::SelfManaged);
    check("cloud has no bytes to fetch", policy_for("cloud") == DownloadPolicy::None);
    // A recipe the registry does not know falls the same way as an ordinary local
    // model, so an unregistered recipe is never silently skipped.
    check("an unknown recipe asks a repository",
          policy_for("no-such-backend") == DownloadPolicy::Repository);

    if (g_failures == 0) {
        std::printf("All download-policy tests passed.\n");
    } else {
        std::printf("%d download-policy test(s) failed.\n", g_failures);
    }
    return g_failures == 0 ? 0 : 1;
}

}  // namespace download_policy


namespace engine_protocols {

using lemon::backends::BackendOps;
using lemon::models::download_protocols::hf_hub;
using lemon::models::download_protocols::modelscope_api;
using lemon::models::RegistryId;

static int g_failures = 0;

static void check(const std::string& name, bool ok) {
    std::printf("[%s] %s\n", ok ? "PASS" : "FAIL", name.c_str());
    if (!ok) ++g_failures;
}

namespace {

static void test_an_engine_that_cannot_resolve_ids_gets_local_paths() {
    const BackendOps& ops = *lemon::backends::whispercpp::ops();
    check("a backend is handed local paths unless it says otherwise",
          !ops.resolves_download_protocol(hf_hub));
    check("and not even for a protocol it has never heard of",
          !ops.resolves_download_protocol("carrier-pigeon-ftp"));
}

static void test_an_engine_names_the_protocols_it_resolves() {
    const BackendOps& ops = *lemon::backends::vllm::ops();
    check("vLLM resolves ids on a plain hub host", ops.resolves_download_protocol(hf_hub));
    check("vLLM does not resolve ids on a host serving files through its API",
          !ops.resolves_download_protocol(modelscope_api));
    check("vLLM does not resolve ids for a protocol it cannot name",
          !ops.resolves_download_protocol(""));
}

static void test_the_answer_is_a_capability_not_a_host_name() {
    const BackendOps& ops = *lemon::backends::vllm::ops();
    check("naming a host is not a protocol, so it resolves nothing",
          !ops.resolves_download_protocol(RegistryId("modelscope").str()));
    check("neither is a host's short spelling",
          !ops.resolves_download_protocol(RegistryId("ms").str()));
    check("a hub's own name is still not its protocol",
          !ops.resolves_download_protocol(RegistryId("huggingface").str()));
}

}  // namespace

int run() {
    test_an_engine_that_cannot_resolve_ids_gets_local_paths();
    test_an_engine_names_the_protocols_it_resolves();
    test_the_answer_is_a_capability_not_a_host_name();

    if (g_failures != 0) {
        std::printf("FAILED: %d\n", g_failures);
        return 1;
    }
    std::printf("All engine protocol capability checks passed\n");
    return 0;
}

}  // namespace engine_protocols


namespace flm_pull_args {

using lemon::models::detail::add_descriptor;
using lemon::models::RegistryDescriptor;
using lemon::models::RegistryId;

static int g_failures = 0;

static void check(const std::string& name, bool ok) {
    std::printf("[%s] %s\n", ok ? "PASS" : "FAIL", name.c_str());
    if (!ok) ++g_failures;
}

namespace {

bool has(const std::vector<std::string>& args, const std::string& value) {
    for (const auto& arg : args) {
        if (arg == value) {
            return true;
        }
    }
    return false;
}

std::vector<std::string> pull(const std::string& source, bool do_not_upgrade = true) {
    return lemon::backends::fastflowlm::flm_pull_arguments("org/repo", do_not_upgrade,
                                                           RegistryId(source));
}

bool throws(const std::string& source) {
    try {
        pull(source);
    } catch (const std::exception&) {
        return true;
    }
    return false;
}

static void test_the_flag_follows_the_protocol() {
    const std::vector<std::string> api_host = pull("modelscope");
    check("a host served through its own API gets flm's flag for that",
          has(api_host, "--modelscope") && has(api_host, "1"));

    const std::vector<std::string> hub = pull("huggingface");
    check("a plain hub host gets no flag", !has(hub, "--modelscope"));
    check("the pull still names the checkpoint",
          hub.size() == 2 && hub[0] == "pull" && hub[1] == "org/repo");
    check("a refresh still forces", has(pull("huggingface", false), "--force"));
}

static void test_an_unnamed_host_is_the_default_host() {
    check("an entry naming no host pulls from the default, with no flag",
          !has(pull(""), "--modelscope"));
}

static void test_an_unrecognized_host_stops_the_pull() {
    check("an unrecognized host is refused instead of pulling from the default",
          throws("modelplace"));
}

static void test_a_protocol_flm_cannot_express_stops_the_pull() {
    RegistryDescriptor pigeon;
    pigeon.id = RegistryId("carrier-pigeon");
    pigeon.aliases = {"carrier-pigeon"};
    pigeon.display_name = "Carrier Pigeon";
    pigeon.download_protocol = "carrier-pigeon-ftp";
    add_descriptor(pigeon);

    check("a protocol with no flag mapping stops the pull rather than guessing a host",
          throws("carrier-pigeon"));
}

}  // namespace

int run() {
    test_the_flag_follows_the_protocol();
    test_an_unnamed_host_is_the_default_host();
    test_an_unrecognized_host_stops_the_pull();
    test_a_protocol_flm_cannot_express_stops_the_pull();

    if (g_failures != 0) {
        std::printf("FAILED: %d\n", g_failures);
        return 1;
    }
    std::printf("All flm pull-argument checks passed\n");
    return 0;
}

}  // namespace flm_pull_args


namespace backend_about {

static int g_failures = 0;

static void check(const std::string& name, bool ok) {
    std::printf("[%s] %s\n", ok ? "PASS" : "FAIL", name.c_str());
    if (!ok) ++g_failures;
}

int run() {
    for (const auto* desc : lemon::backends::all_descriptors()) {
        std::set<std::string> backends;
        for (const auto& row : desc->support) {
            backends.insert(row.backend);
        }
        for (const auto& backend : backends) {
            const std::string spec = desc->recipe + ":" + backend;
            auto it = desc->about.find(backend);
            check(spec + " says what it is and who made it", it != desc->about.end());
            if (it == desc->about.end()) continue;
            check(spec + " has a description", !it->second.description.empty());
            check(spec + " names its author", !it->second.author.empty());
            check(spec + " names its publisher", !it->second.publisher.empty());
            check(spec + " links its project", it->second.project_url.rfind("https://", 0) == 0);
        }
        for (const auto& [backend, about] : desc->about) {
            check(desc->recipe + ":" + backend + " describes a backend the recipe has",
                  backends.count(backend) == 1);
        }
    }

    if (g_failures != 0) {
        std::printf("FAILED: %d\n", g_failures);
        return 1;
    }
    std::printf("All backend about checks passed\n");
    return 0;
}

}  // namespace backend_about

namespace flm_installation {

namespace fs = std::filesystem;
using lemon::backends::BackendUtils;
using nlohmann::json;

int failures = 0;

void check(const std::string& name, bool ok) {
    std::printf("[%s] %s\n", ok ? "PASS" : "FAIL", name.c_str());
    if (!ok) ++failures;
}

class Fixture {
public:
    Fixture()
        : previous_cache_(lemon::utils::get_cache_dir()),
          previous_config_(lemon::RuntimeConfig::global()),
          config_({{"flm", json::object()}, {"offline", true}, {"no_fetch_executables", false}}) {
        root_ = fs::temp_directory_path() /
            ("lemonade_flm_install_" + std::to_string(
                std::chrono::steady_clock::now().time_since_epoch().count()));
        fs::create_directories(root_);
        if (const char* value = std::getenv("LEMONADE_FLM_NPU_BIN")) {
            previous_flm_npu_bin_ = value;
            had_flm_npu_bin_ = true;
        }
#ifdef _WIN32
        _putenv_s("LEMONADE_FLM_NPU_BIN", "");
#else
        unsetenv("LEMONADE_FLM_NPU_BIN");
#endif
        lemon::utils::set_cache_dir(root_.string());
        lemon::RuntimeConfig::set_global(&config_);
    }

    ~Fixture() {
#ifdef _WIN32
        _putenv_s("LEMONADE_FLM_NPU_BIN",
                  had_flm_npu_bin_ ? previous_flm_npu_bin_.c_str() : "");
#else
        if (had_flm_npu_bin_) {
            setenv("LEMONADE_FLM_NPU_BIN", previous_flm_npu_bin_.c_str(), 1);
        } else {
            unsetenv("LEMONADE_FLM_NPU_BIN");
        }
#endif
        lemon::RuntimeConfig::set_global(previous_config_);
        lemon::utils::set_cache_dir(previous_cache_);
        std::error_code ec;
        fs::remove_all(root_, ec);
    }

private:
    fs::path root_;
    std::string previous_cache_;
    std::string previous_flm_npu_bin_;
    bool had_flm_npu_bin_ = false;
    lemon::RuntimeConfig* previous_config_;
    lemon::RuntimeConfig config_;
};

int run() {
    Fixture fixture;
    auto* config = lemon::RuntimeConfig::global();
    const auto xrt = lemon::backends::FastFlowLMServer::get_install_params("npu", "v1.0.11");
    config->set({{"flm", {{"runtime", "xrt"}}}});
    check("XRT is used when no runtime is configured",
          lemon::backends::FastFlowLMServer::get_install_params("npu", "v1.0.11").filename == xrt.filename);
    config->set({{"flm", {{"runtime", "hrx"}}}});
    const auto hrx = lemon::backends::FastFlowLMServer::get_install_params("npu", "v1.0.11");
    check("HRX uses the matching prefixed release asset",
          hrx.repo == xrt.repo && hrx.filename == "HRX_" + xrt.filename);

    for (const json invalid : {json(true), json(""), json("XRT"), json("other")}) {
        const std::string previous = config->backend_string("flm", "runtime");
        bool rejected = false;
        try {
            config->set({{"flm", {{"runtime", invalid}}}});
        } catch (const std::invalid_argument&) {
            rejected = true;
        }
        check("the runtime setting rejects invalid values without changing selection",
              rejected && config->backend_string("flm", "runtime") == previous);
    }

    lemon::BackendManager manager;
    const auto* ops = lemon::backends::fastflowlm::ops();
    for (const std::string runtime : {"xrt", "hrx"}) {
        const std::string alternate = runtime == "hrx" ? "xrt" : "hrx";
        config->set({{"flm", {{"runtime", runtime}}}});
        const fs::path install_dir = BackendUtils::get_install_directory("flm", "npu");
        fs::create_directories(install_dir / "lib");
        const auto* spec = lemon::backends::fastflowlm::spec();
        std::ofstream(install_dir / spec->binary) << "binary";
        std::ofstream(install_dir / "version.txt") << "v1.0.11";
        if (runtime == "hrx") {
#ifdef _WIN32
            std::ofstream(install_dir / "hrx.dll") << "runtime";
#else
            std::ofstream(install_dir / "lib" / "libhrx.so.1") << "runtime";
#endif
        }
        config->set({{"flm", {{"runtime", alternate}}}});
        const auto status = ops->check_install("npu", true);
        const std::string update_command = "lemonade backends install flm:npu";
        const auto unavailable = ops->classify_unavailable("npu", status.error, update_command);
        check("a different selected build requires updating even at the same version",
              !status.installed && unavailable && unavailable->state == "update_required" &&
              unavailable->action == update_command);
        const auto selected = lemon::backends::FastFlowLMServer::get_install_params("npu", "v1.0.11");
        check("the installed build does not match the same-version replacement asset",
              !spec->build_matches(install_dir, selected.filename));

        bool rejected = false;
        try {
            manager.install_backend("flm", "npu");
        } catch (const std::runtime_error& error) {
            rejected = std::string(error.what()).find("offline mode") != std::string::npos;
        }
        const auto& original = runtime == "hrx" ? hrx : xrt;
        check("offline update fails and leaves the original install intact",
              rejected && fs::exists(install_dir / spec->binary) &&
              fs::exists(install_dir / "version.txt") && spec->build_matches(install_dir, original.filename));
        config->set({{"flm", {{"runtime", runtime}}}});
        manager.install_backend("flm", "npu");
        check("switching back restores installed status without a download",
              ops->check_install("npu", true).installed);
        fs::remove_all(install_dir);
    }
    return failures == 0 ? 0 : 1;
}

}  // namespace flm_installation

namespace companion_checkpoints {

namespace fs = std::filesystem;
using lemon::ModelInfo;
using lemon::backends::ops_for;
using lemon::utils::path_to_utf8;

int run() {
    int failures = 0;
    auto check = [&](const std::string& name, bool ok) {
        std::printf("[%s] %s\n", ok ? "PASS" : "FAIL", name.c_str());
        if (!ok) ++failures;
    };
    const fs::path root = fs::temp_directory_path() /
        ("lemonade_companions_" + std::to_string(
            std::chrono::steady_clock::now().time_since_epoch().count()));
    const auto main_dir = root / "main" / "snapshots" / "a";
    const auto other_dir = root / "other" / "snapshots" / "b";
    fs::create_directories(main_dir);
    fs::create_directories(other_dir);

    // Both directory-scanning audio engines accept same-snapshot companions,
    // but must reject every explicitly declared role outside that directory.
    for (const std::string recipe : {"acestep", "thinksound"}) {
        ModelInfo info;
        info.recipe = recipe;
        info.model_name = "user.audio";
        info.checkpoints["main"] = "org/main:main.gguf";
        info.resolved_paths["main"] = path_to_utf8(main_dir);
        const auto* desc = lemon::backends::descriptor_for(recipe);
        const auto* ops = ops_for(recipe);
        check(recipe + ": main-only directory stays valid", ops->validate_load(info).empty());
        for (const auto& role : desc->optional_checkpoints) {
            const std::string file = role + ".gguf";
            info.checkpoints[role] = "org/main:" + file;
            std::ofstream(main_dir / file).put('x');
            std::ofstream(other_dir / file).put('x');
            info.resolved_paths[role] = path_to_utf8(main_dir / file);
            check(recipe + ": accepts colocated " + role, ops->validate_load(info).empty());
            info.resolved_paths[role] = path_to_utf8(other_dir / file);
            check(recipe + ": rejects external " + role,
                  ops->validate_load(info).find("'" + role + "'") != std::string::npos);
            info.resolved_paths.erase(role);
            check(recipe + ": defers unresolved " + role, ops->validate_load(info).empty());
            info.resolved_paths[role] = path_to_utf8(other_dir / ("missing-" + file));
            check(recipe + ": defers missing " + role, ops->validate_load(info).empty());
            info.resolved_paths.erase(role);
            info.checkpoints.erase(role);
        }
    }

    // Halogen receives one tokenizer directory, but passes its main, lookup
    // table and vision files individually. Only the tokenizer companions must
    // share a directory.
    ModelInfo halogen;
    halogen.recipe = "halogen";
    halogen.model_name = "user.halogen";
    halogen.checkpoints = {{"main", "org/main:model.hgn"},
                          {"tokenizer", "org/tokenizer:tokenizer.json"},
                          {"lookup_table", "org/lookup:table.hgn"},
                          {"vision_tower", "org/vision:vision.hgn"}};
    halogen.resolved_paths = {{"main", path_to_utf8(other_dir / "model.hgn")},
                              {"tokenizer", path_to_utf8(main_dir / "tokenizer.json")},
                              {"lookup_table", path_to_utf8(other_dir / "table.hgn")},
                              {"vision_tower", path_to_utf8(other_dir / "vision.hgn")}};
    std::ofstream(main_dir / "tokenizer.json").put('x');
    const auto* halogen_ops = ops_for("halogen");
    check("Halogen allows separately located non-tokenizer files",
          halogen_ops->validate_load(halogen).empty());
    for (const std::string role : {"chat_template", "generation_config", "merges",
                                   "tokenizer_config", "vocab"}) {
        const auto file = role + ".json";
        std::ofstream(main_dir / file).put('x');
        std::ofstream(other_dir / file).put('x');
        halogen.checkpoints[role] = "org/tokenizer:" + file;
        halogen.resolved_paths[role] = path_to_utf8(main_dir / file);
        check("Halogen accepts colocated " + role, halogen_ops->validate_load(halogen).empty());
        halogen.resolved_paths[role] = path_to_utf8(other_dir / file);
        check("Halogen rejects external " + role,
              halogen_ops->validate_load(halogen).find("'" + role + "'") != std::string::npos);
        halogen.resolved_paths.erase(role);
        check("Halogen defers unresolved " + role, halogen_ops->validate_load(halogen).empty());
        halogen.resolved_paths[role] = path_to_utf8(other_dir / ("missing-" + file));
        check("Halogen defers missing " + role, halogen_ops->validate_load(halogen).empty());
        halogen.resolved_paths[role] = path_to_utf8(other_dir / file);
        halogen.resolved_paths.erase("tokenizer");
        check("Halogen defers placement without resolved tokenizer directory",
              halogen_ops->validate_load(halogen).empty());
        halogen.resolved_paths["tokenizer"] = path_to_utf8(root / "missing" / "tokenizer.json");
        check("Halogen defers placement without existing tokenizer directory",
              halogen_ops->validate_load(halogen).empty());
        halogen.resolved_paths["tokenizer"] = path_to_utf8(main_dir / "tokenizer.json");
        check("Halogen rejects external " + role + " after resolving tokenizer",
              halogen_ops->validate_load(halogen).find("'" + role + "'") != std::string::npos);
        halogen.checkpoints.erase(role);
        halogen.resolved_paths.erase(role);
    }

#ifndef _WIN32
    // Hub snapshots often contain symlinks to a separate blobs directory.
    // Validate the snapshot directory, not the canonical leaf target.
    const auto blobs = root / "blobs";
    fs::create_directories(blobs);
    std::ofstream(blobs / "hash").put('x');
    fs::create_symlink(blobs / "hash", main_dir / "linked.gguf");
    ModelInfo linked;
    linked.recipe = "acestep";
    linked.model_name = "user.linked";
    linked.checkpoints = {{"main", "org/main:main.gguf"}, {"lm", "org/main:linked.gguf"}};
    linked.resolved_paths = {{"main", path_to_utf8(main_dir)},
                             {"lm", path_to_utf8(main_dir / "linked.gguf")}};
    check("HF snapshot symlink remains colocated", ops_for("acestep")->validate_load(linked).empty());
#endif

    ModelInfo llama;
    llama.recipe = "llamacpp";
    llama.model_name = "user.llama";
    llama.labels = {"chat"};
    llama.checkpoints["main"] = "org/main:main.gguf";
    const auto* llama_ops = ops_for("llamacpp");
    for (const std::string draft : {"org/main:dflash-kquant.gguf", "org/main:DFlash.GGUF"}) {
        llama.checkpoints["draft"] = draft;
        check("DFlash without label is refused",
              llama_ops->validate_load(llama).find("'dflash' label") != std::string::npos);
    }
    llama.labels.push_back("dflash");
    check("DFlash with label is accepted", llama_ops->validate_load(llama).empty());
    llama.labels = {"chat"};
    llama.checkpoints["draft"] = "org/main:mtp-model.gguf";
    check("ordinary drafts are unchanged", llama_ops->validate_load(llama).empty());
    llama.checkpoints.erase("draft");
    check("models without a draft are unchanged", llama_ops->validate_load(llama).empty());

    fs::remove_all(root);
    return failures == 0 ? 0 : 1;
}

}  // namespace companion_checkpoints

namespace llamacpp_parallel_pin {

int run() {
    int failures = 0;
    auto check = [&](const std::string& name, bool ok) {
        std::printf("[%s] %s\n", ok ? "PASS" : "FAIL", name.c_str());
        if (!ok) ++failures;
    };
    lemon::ModelInfo info;
    info.recipe = "llamacpp";
    info.labels = {"chat"};
    const auto* ops = lemon::backends::ops_for("llamacpp");
    auto effective = [&](const lemon::json& saved) {
        lemon::RecipeOptions options("llamacpp", saved);
        ops->resolve_runtime_options(info, options);
        return lemon::utils::parse_custom_args(options.get_option("llamacpp_args").get<std::string>());
    };
    auto has = [](const std::vector<std::string>& args, const std::string& flag) {
        return lemon::utils::custom_args_has_flag(args, flag);
    };

    auto args = effective({{"parallel_requests", 4}, {"llamacpp_args", "--parallel 1 --temp 0.7"}});
    check("an explicit count drops the saved --parallel 1",
          !has(args, "--parallel") && has(args, "--temp"));
    args = effective({{"parallel_requests", 1}, {"llamacpp_args", "-np 1"}});
    check("an explicit count of one drops the saved -np 1", !has(args, "-np"));
    args = effective({{"parallel_requests", 4}, {"merge_args", false},
                      {"llamacpp_args", "--parallel 1 --temp 0.7"}});
    check("merge_args=false drops the saved pin too",
          args == std::vector<std::string>({"--temp", "0.7"}));
    args = effective({{"parallel_requests", 4}, {"llamacpp_args", "--parallel 2"}});
    check("another saved count stays for the conflict check", has(args, "--parallel"));
    args = effective({{"llamacpp_args", "--parallel 1 --temp 0.7"}});
    check("without parallel_requests the saved pin is kept", has(args, "--parallel"));
    args = effective({{"parallel_requests", 0}, {"llamacpp_args", "--parallel 1"}});
    check("parallel_requests 0 keeps the saved pin", has(args, "--parallel"));
    return failures == 0 ? 0 : 1;
}

}  // namespace llamacpp_parallel_pin

namespace halogen_local_dir {

namespace fs = std::filesystem;
using lemon::ModelInfo;
using lemon::utils::path_to_utf8;

long long mtime(const fs::path& path) {
    return static_cast<long long>(fs::last_write_time(path).time_since_epoch().count());
}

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
    const fs::path repo_cache = hf / "models--org--m";
    fs::create_directories(copy / "tokenizer");
    fs::create_directories(repo_cache);
    for (const char* file : {"model.hgn", "tokenizer/tokenizer.json", "tokenizer/vocab.json",
                             "tokenizer/merges.txt"}) {
        std::ofstream(copy / file).put('x');
    }

    lemon::RuntimeConfig* previous = lemon::RuntimeConfig::global();
    lemon::RuntimeConfig config(lemon::json{{"extra_models_dir", path_to_utf8(extra)}});
    lemon::RuntimeConfig::set_global(&config);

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
    auto write_record = [&](const std::string& model, const std::vector<std::string>& files) {
        lemon::json entry{{"dir", path_to_utf8(copy)}, {"files", lemon::json::object()}};
        for (const auto& file : files) {
            entry["files"][file] = {{"size", fs::file_size(copy / file)},
                                    {"mtime", mtime(copy / file)}};
        }
        std::ofstream(repo_cache / ".lemonade_local_dir.json")
            << lemon::json{{"models", {{model, entry}}}}.dump();
    };

    check("a copy no pull verified is not read",
          resolve(info, "main").empty() && resolve(info, "tokenizer").empty());

    write_record("user.halogen", {"model.hgn", "tokenizer/tokenizer.json", "tokenizer/vocab.json"});
    check("a verified file resolves from the copy",
          resolve(info, "main") == path_to_utf8(copy / "model.hgn"));
    check("a file the copy lacks stays unresolved", resolve(info, "draft").empty());
    check("tokenizer files wait for the whole verified set", resolve(info, "tokenizer").empty());
    write_record("user.halogen", {"model.hgn", "tokenizer/tokenizer.json", "tokenizer/vocab.json",
                                  "tokenizer/merges.txt"});
    check("a verified tokenizer set resolves from the copy",
          resolve(info, "tokenizer") == path_to_utf8(copy / "tokenizer" / "tokenizer.json"));
    check("a path out of the copy is refused", resolve(info, "lookup_table").empty());
    check("a file of another repository is not read from the copy",
          resolve(info, "vision_tower").empty());

    ModelInfo other = info;
    other.model_name = "user.other";
    check("another model with the same file names is not read from the copy",
          resolve(other, "main").empty());

    std::ofstream(copy / "model.hgn", std::ios::app).put('y');
    check("a file changed since the pull verified it is not read",
          resolve(info, "main").empty());

    write_record("user.halogen", {"model.hgn"});
    const auto external = ops->external_copies(info, path_to_utf8(hf));
    check("the verified copy is reported as external",
          external == std::vector<std::string>{path_to_utf8(copy / "model.hgn")});
    ops->forget_external_copies(info, path_to_utf8(hf));
    check("a forgotten copy is no longer read and its record is gone",
          resolve(info, "main").empty() && !fs::exists(repo_cache));
    check("forgetting leaves the copy in place", fs::exists(copy / "model.hgn"));

    info.source = "local_path";
    write_record("user.halogen", {"model.hgn"});
    check("a model with a local origin is not looked up", resolve(info, "main").empty());

    lemon::RuntimeConfig::set_global(previous);
    std::error_code ec;
    fs::remove_all(root, ec);
    return failures;
}

}  // namespace halogen_local_dir

int main() {
    int failures = 0;
    std::printf("\n=== companion checkpoints ===\n");
    failures |= companion_checkpoints::run();
    std::printf("\n=== download policy ===\n");
    failures |= download_policy::run();
    std::printf("\n=== engine protocols ===\n");
    failures |= engine_protocols::run();
    std::printf("\n=== flm pull args ===\n");
    failures |= flm_pull_args::run();
    std::printf("\n=== backend about ===\n");
    failures |= backend_about::run();
    std::printf("\n=== flm installation ===\n");
    failures |= flm_installation::run();
    std::printf("\n=== llama.cpp saved --parallel pin ===\n");
    failures |= llamacpp_parallel_pin::run();
    std::printf("\n=== halogen local-dir copy ===\n");
    failures |= halogen_local_dir::run();
    return failures;
}
