#include "llamacpp_v2_oracle.h"

#include <algorithm>

using namespace runtime_fixture;

namespace {

std::shared_ptr<const ExecutableDefinition> production() {
    static const auto executable = runtime_fixture::executable(Json::parse(read_bytes("llamacpp.candidate.json")));
    return executable;
}
const ConfiguredBackendEntry& entry() {
    static const auto value = ConfiguredBackendEntry::make(production());
    return *value;
}
Json launch(const Json& input) {
    const DefinitionRunner runner(production());
    return llama_corpus::load_case(input, "linux_x64", runner, entry().spec);
}
std::vector<std::string> argv(const Json& result) {
    if (result.at("command").is_null()) return {};
    return result.at("command").at("argv").get<std::vector<std::string>>();
}
bool sequence(const std::vector<std::string>& args, const std::vector<std::string>& wanted) {
    return std::search(args.begin(), args.end(), wanted.begin(), wanted.end()) != args.end();
}
bool contains(const std::vector<std::string>& args, const std::string& value) {
    return std::find(args.begin(), args.end(), value) != args.end();
}
bool ends_with(const std::vector<std::string>& args, const std::vector<std::string>& tail) {
    return args.size() >= tail.size() && std::equal(tail.begin(), tail.end(), args.end() - static_cast<std::ptrdiff_t>(tail.size()));
}
bool refused(const Json& result, const std::string& text) {
    return result.at("error").get<std::string>().find(text) != std::string::npos;
}

void parallel_requests() {
    auto result = launch({{"options", {{"parallel_requests", 3}}}});
    check(sequence(argv(result), {"--ctx-size", "12288", "--parallel", "3", "--no-kv-unified", "--port"}) &&
        !contains(argv(result), "--slots"), "ParallelRequestsSizeEverySlotAndSplitTheKvCache");
    result = launch({{"options", {{"parallel_requests", 1}}}});
    check(sequence(argv(result), {"--ctx-size", "4096", "--parallel", "1", "--port"}) &&
        !contains(argv(result), "--no-kv-unified"), "OneParallelRequestIsExplicit");
    result = launch(Json::object());
    check(sequence(argv(result), {"--ctx-size", "4096", "--parallel", "1", "--port"}) &&
        result.at("options_after_load").at("llamacpp_args") == "", "DefaultSingleSlotStaysOutOfLlamacppArgs");
    result = launch({{"options", {{"parallel_requests", 3}, {"llamacpp_args", "-np 2"}}}});
    check(refused(result, "Argument '-np' is managed by Lemonade"), "ExplicitCountReservesCustomSlotCount");
    result = launch({{"options", {{"parallel_requests", 2}, {"llamacpp_args", "--no-slots"}}}});
    check(refused(result, "Argument '--no-slots' is managed by Lemonade"), "SeveralRequestsKeepTheSlotsEndpoint");
    result = launch({{"options", {{"llamacpp_args", "--no-slots"}}}});
    check(result.at("error") == "" && ends_with(argv(result), {"--no-slots"}) && !contains(argv(result), "--slots"),
        "OneRequestLeavesTheSlotsEndpointToTheUser");
    result = launch({{"options", {{"llamacpp_args", "-np 4"}}}});
    check(!contains(argv(result), "--parallel") && ends_with(argv(result), {"-np", "4"}), "CustomSlotCountReplacesTheDefault");
    result = launch({{"options", {{"merge_args", false}}}});
    check(result.at("error") == "" && !contains(argv(result), "--parallel"), "MergeArgsOffSkipsTheDefaultSlotCount");
    for (const auto& model : std::vector<Json>{{{"type", "embedding"}}, {{"type", "reranking"}}, {{"type", "classification"}},
            {{"labels", {"systemone"}}}}) {
        result = launch({{"options", {{"parallel_requests", 2}}}, {"model", model}});
        check(result.at("error") == "parallel_requests is only available for chat models" && result.at("exception") == "invalid_argument",
            "ParallelRequestsOnlyForChatModels:" + model.dump());
    }
    result = launch({{"options", {{"parallel_requests", 1}}}, {"model", {{"type", "embedding"}}}});
    check(sequence(argv(result), {"--ctx-size", "8192", "--parallel", "1"}), "OneRequestStaysValidForEmbeddings");

    const DefinitionRunner runner(production());
    const auto resolved = [&](const Json& saved) {
        RecipeOptions options("llamacpp", saved);
        runner.resolve_runtime_options(ModelInfo{}, options);
        return options.get_option("llamacpp_args");
    };
    check(resolved({{"parallel_requests", 4}, {"llamacpp_args", "--parallel 1 --temp 0.7"}}) == "--temp 0.7" &&
        resolved({{"parallel_requests", 4}, {"merge_args", false}, {"llamacpp_args", "-np 1"}}) == "" &&
        resolved({{"parallel_requests", 4}, {"llamacpp_args", "--parallel 2"}}) == "--parallel 2" &&
        resolved({{"parallel_requests", 0}, {"llamacpp_args", "--parallel 1"}}) == "--parallel 1" &&
        resolved({{"llamacpp_args", "--temp 0.7"}}) == "--temp 0.7", "RuntimeOptionsDropOnlyTheLegacyPin");
}

void fork_batches() {
    const DefinitionRunner runner(production());
    const auto resolved = [&](const Json& saved, const ModelInfo& model = ModelInfo{}) {
        RecipeOptions options("llamacpp", saved);
        runner.resolve_runtime_options(model, options);
        return options.get_option("llamacpp_args");
    };
    for (const std::string fork : {"halobox", "nathanw"}) {
        check(resolved({{"llamacpp_backend", fork}, {"llamacpp_args", ""}}) == "-b 2048 -ub 2048" &&
            resolved({{"llamacpp_backend", fork}, {"llamacpp_args", "--temp 0.7"}}) == "--temp 0.7 -b 2048 -ub 2048",
            "ContainerForksBatch2048:" + fork);
        check(resolved({{"llamacpp_backend", fork}, {"llamacpp_args", "-b 512"}}) == "-b 512 -ub 2048" &&
            resolved({{"llamacpp_backend", fork}, {"llamacpp_args", "--ubatch-size 256"}}) == "--ubatch-size 256 -b 2048" &&
            resolved({{"llamacpp_backend", fork}, {"llamacpp_args", "--batch-size=1024 -ub 128"}}) == "--batch-size=1024 -ub 128",
            "ContainerForksKeepCustomBatchSizes:" + fork);
        check(resolved({{"llamacpp_backend", fork}, {"merge_args", false}, {"llamacpp_args", "--temp 0.7"}}) == "--temp 0.7",
            "ContainerForksBatchRespectsMergeArgs:" + fork);
        ModelInfo mtp;
        mtp.labels = {"mtp"};
        check(resolved({{"llamacpp_backend", fork}, {"llamacpp_args", ""}}, mtp) == "--spec-type draft-mtp -b 2048 -ub 2048",
            "ContainerForksBatchFollowsSpeculativeDefault:" + fork);
    }
    check(resolved({{"llamacpp_backend", "vulkan"}, {"llamacpp_args", ""}}) == "" &&
        resolved({{"llamacpp_backend", "rocm"}, {"llamacpp_args", "--temp 0.7"}}) == "--temp 0.7", "HostBackendsKeepDefaultBatchSizes");
}

void projector() {
    const Json vision{{"mmproj", "/oracle/models/mmproj.gguf"}};
    auto result = launch({{"model", vision}});
    check(sequence(argv(result), {"--mmproj", "<ROOT>/models/mmproj.gguf", "--no-mmproj-offload"}), "ProjectorLoadsByDefault");
    result = launch({{"model", vision}, {"options", {{"llamacpp_args", "--no-mmproj"}}}});
    check(result.at("error") == "" && !contains(argv(result), "--mmproj") && !contains(argv(result), "--no-mmproj-offload") &&
        ends_with(argv(result), {"--no-mmproj"}), "NoMmprojLoadsTheModelTextOnly");
    result = launch({{"model", vision}, {"options", {{"llamacpp_args", "--mmproj-auto"}}}});
    check(refused(result, "Argument '--mmproj-auto' is managed by Lemonade"), "OtherProjectorFlagsStayReserved");
}

void cuda_selection() {
    const Json selection{{"visible", "GPU-aaaa,GPU-bbbb"}, {"llama", "CUDA0,CUDA1"}};
    auto result = launch({{"options", {{"llamacpp_backend", "cuda"}, {"llamacpp_device", "GPU-aaaa,GPU-bbbb"}}},
        {"facts", {{"cuda_selection", selection}}}});
    const auto& env = result.at("command").at("env");
    const auto visible = std::count_if(env.begin(), env.end(), [](const auto& item) { return item.at(0) == "CUDA_VISIBLE_DEVICES"; });
    check(sequence(argv(result), {"--device", "CUDA0,CUDA1"}) && env.at(0) == Json::array({"CUDA_VISIBLE_DEVICES", "GPU-aaaa,GPU-bbbb"}) &&
        visible == 1 && contains(result.at("events").get<std::vector<std::string>>(), "cuda-selection:GPU-aaaa,GPU-bbbb"),
        "CudaUuidSelectionMasksDevicesAndRenumbersThem");
    result = launch({{"options", {{"llamacpp_backend", "cuda"}, {"llamacpp_device", "GPU-aaaa"}}},
        {"facts", {{"cuda_selection", {{"error", "Selected GPU GPU-aaaa is incompatible with the installed llama.cpp CUDA asset sm_86"}}}}}});
    check(result.at("error") == "Selected GPU GPU-aaaa is incompatible with the installed llama.cpp CUDA asset sm_86" &&
        result.at("command").is_null(), "IncompatibleInstalledCudaAssetRefusesTheSelection");
    result = launch({{"options", {{"llamacpp_backend", "cuda"}, {"llamacpp_device", "CUDA1"}}}});
    check(sequence(argv(result), {"--device", "CUDA1"}) && result.at("error") == "", "CudaOrdinalsPassThrough");
    result = launch({{"options", {{"llamacpp_backend", "vulkan"}, {"llamacpp_device", "GPU-aaaa"}}}});
    check(sequence(argv(result), {"--device", "GPU-aaaa"}), "UuidSelectionIsCudaOnly");
}

void installed_context() {
    const DefinitionRunner runner(production());
    for (const auto& [requests, expected] : std::vector<std::pair<int, std::string>>{{0, "16384"}, {2, "32768"}}) {
        llama_corpus::Sources sources(Json::object(), "linux_x64");
        RecipeOptions options("llamacpp", {{"ctx_size", 4096}, {"llamacpp_backend", "cpu"}, {"parallel_requests", requests}});
        options.set_option("llamacpp_device", ""); options.set_option("llamacpp_args", "");
        std::vector<std::string> backends;
        const auto info = llama_corpus::model(Json::object());
        LoadContext context{"fixture", info, options, "error"};
        context.installed_context = [&](const std::string& backend) -> std::optional<int> { backends.push_back(backend); return 16384; };
        const auto prepared = runner.prepare_load(context, entry().spec, sources, {}, sources.environment_sources());
        check(backends == std::vector<std::string>{"cpu"} && sequence(prepared.plan.command.args, {"--ctx-size", expected}) &&
            prepared.session->frame.values.at("launch").at("hook").at("context_size") == 16384,
            "ContextResolvedAfterInstallSizesEveryRequest:" + std::to_string(requests));
    }
}

void cuda_install_version() {
    const auto& spec = entry().spec;
    const DefinitionRunner runner(production());
    for (const auto phase : {InstallPhase::Repository, InstallPhase::Asset}) {
        std::vector<std::string> versions;
        rt::InstallFactSources sources{[] { return std::string("7.12.0"); }, [] { return std::string("gfx1151"); },
            [&](const std::string& version) { versions.push_back(version); return std::string("sm_all"); }};
        const InstallContext context{spec, {}, "llamacpp", "llamacpp", "cuda", "", "b12973", "b12973", {"linux", "x86_64", ""}, phase, production()};
        const auto params = runner.install_params(context, sources);
        check(!versions.empty() && versions.front() == "b12973" &&
            (phase == InstallPhase::Repository || params.filename == "llama-b12973-ubuntu-cuda-sm_all-x64.tar.xz"),
            std::string("CudaAssetFollowsTheVersionBeingInstalled:") + (phase == InstallPhase::Asset ? "asset" : "repository"));
    }
}

void vulkan_support() {
    const auto& support = entry().descriptor.support;
    const auto vulkan = std::find_if(support.begin(), support.end(), [](const auto& row) { return row.backend == "vulkan"; });
    const auto rocm = std::find_if(support.begin(), support.end(), [](const auto& row) { return row.backend == "rocm"; });
    check(vulkan != support.end() && vulkan->excluded_families == DeviceConstraints{{"amd_gpu", {"gfx950"}}} &&
        rocm != support.end() && rocm->excluded_families.empty(), "VulkanExcludesGfx950");
}

}

int main() {
    try {
        parallel_requests();
        fork_batches();
        projector();
        cuda_selection();
        installed_context();
        cuda_install_version();
        vulkan_support();
    } catch (const std::exception& error) {
        std::cout << "FAIL " << error.what() << '\n';
        check(false, "UpstreamLaunchGate");
    }
    return finish();
}
