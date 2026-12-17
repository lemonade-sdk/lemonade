#pragma once

void write_gufo_gguf(const fs::path& path, const std::string& architecture, bool mtp_head = false) {
    std::string bytes("GGUF", 4);
    const auto put = [&bytes](auto value) { bytes.append(reinterpret_cast<const char*>(&value), sizeof(value)); };
    const auto put_string = [&](const std::string& value) {
        put(static_cast<uint64_t>(value.size()));
        bytes.append(value);
    };
    put(uint32_t{3});
    put(uint64_t{0});
    put(uint64_t{mtp_head ? 2u : 1u});
    put_string("general.architecture");
    put(uint32_t{8});
    put_string(architecture);
    if (mtp_head) {
        put_string(architecture + ".nextn_predict_layers");
        put(uint32_t{4});
        put(uint32_t{1});
    }
    fs::create_directories(path.parent_path());
    std::ofstream(path, std::ios::binary | std::ios::trunc) << bytes;
}

bool has_sequence(const std::vector<std::string>& args, const std::vector<std::string>& sequence) {
    return std::search(args.begin(), args.end(), sequence.begin(), sequence.end()) != args.end();
}

Json production_gufo_document() {
    const auto candidate = std::getenv("LEMON_GUFO_PARITY_CANDIDATE");
    const auto file = candidate ? fs::path(candidate) : fs::path(LEMON_TEST_FIXTURES).parent_path().parent_path() / "src/cpp/resources/backends/gufo.json";
    std::ifstream input(file);
    return Json::parse(input);
}

Fixture production_gufo_fixture(const Json& doc) {
    const auto& owner = reviewed_gufo_execution_owner();
    const auto result = admit({}, builtins(false, &doc, false, &owner));
    if (!result.catalog) {
        diagnostics(result.diagnostics);
        check(false, "ProductionGufoFixedExecutionOwner");
        throw std::logic_error("Production Gufo admission failed");
    }
    const auto token = result.catalog->builtin_v2_definition({DefinitionNamespace::Builtin, "gufo", 1});
    const auto compiled = compile_execution_definition(token);
    if (!compiled.definition) { diagnostics(compiled.diagnostics); throw std::logic_error("Production Gufo compilation failed"); }
    return {result.catalog, token, compiled.definition};
}

void production_gufo_protocols(const fs::path& scratch, const Fixture& fixture, const Json& doc) {
    const auto bound = bind(fixture);
    const auto entry = ConfiguredBackendEntry::make(bound.definition);
    const auto& owner = reviewed_gufo_execution_owner();
    const std::vector<BuiltinRegistrationSeed> seeds{{&entry->descriptor, "gufo", {}}};
    const auto parents = CatalogAdmissionBuilder::test_with_seeds(builtins(false, &doc, false, &owner), seeds);
    const auto catalog = build_backend_catalog(parents, {});
    check(catalog.catalog && catalog.catalog->registrations().size() == 1, "ProductionGufoIsolatedCatalogFactory");
    if (!catalog.catalog) { diagnostics(catalog.diagnostics); return; }
    FakeHost host;
    auto containers = std::make_shared<utils::ContainerManager>(host.host());
    BackendManager manager(containers);
    BackendManagerTestAccess::pins(manager, Json{{"gufo", {{"rocm", "0.37.0@sha256:9548e9946c18cab9d135dd5dc2fad47e7bae0285d6240c100bb36a855bb1d4dc"}}}});
    auto services = std::make_shared<Services>(manager);
    httplib::Server http;
    Json observed = Json::array();
    http.Get("/ready", [](const auto&, auto& response) { response.set_content("{}", "application/json"); });
    http.Get("/props", [](const auto&, auto& response) { response.set_content(R"({"total_slots":3})", "application/json"); });
    http.Post(R"(/v1/(chat/completions|completions|responses))", [&](const auto& request, auto& response) {
        const auto body = Json::parse(request.body);
        observed.push_back({{"path", request.path}, {"body", body}});
        if (body.value("stream", false)) response.set_content("data: {\"id\":\"production-gufo\"}\n\ndata: [DONE]\n\n", "text/event-stream");
        else response.set_content(Json{{"id", "production-gufo"}, {"model", "backend-name"}}.dump(), "application/json");
    });
    services->port = http.bind_to_any_port("127.0.0.1");
    if (services->port <= 0) throw std::runtime_error("Cannot bind production loopback");
    std::thread listener([&] { http.listen_after_bind(); });
    struct Cleanup { httplib::Server& server; std::thread& thread; ~Cleanup() { server.stop(); if (thread.joinable()) thread.join(); } } cleanup{http, listener};
    http.wait_until_ready();
    ClientState client;
    unsigned native = 0;
    ConfiguredServerServices effects;
    effects.launch = services; effects.containers = containers;
    effects.make_process = [&](auto, const auto&) -> std::unique_ptr<ServerProcess> { ++native; throw std::logic_error("Native fallback forbidden"); };
    effects.make_container_client = [&](auto) { return std::make_unique<FakeClient>(client); };
    auto instance = catalog.catalog->registrations()[0].create({"error", nullptr, &manager});
    auto* server = dynamic_cast<ConfiguredServer*>(instance.get());
    check(server != nullptr, "ProductionGufoFactoryCreatesConfiguredServer");
    if (!server) return;
    check(!server->supports_operation(BackendOperation::Embeddings, OperationDelivery::Buffered, ModelType::LLM) &&
        !server->supports_operation(BackendOperation::Reranking, OperationDelivery::Buffered, ModelType::LLM), "ProductionGufoNoOptionalCapabilityAdapters");
    ConfiguredServerTestAccess::effects(*server, std::move(effects));
    ModelInfo model; model.recipe = "gufo"; model.model_name = "production-http";
    model.resolved_paths["main"] = (scratch / "production-inventory/main/checkpoint.bin").string();
    RecipeOptions options;
    server->load(model.model_name, model, options);
    for (const auto& path : {"/v1/chat/completions", "/v1/completions", "/v1/responses"}) {
        Json request{{"model", "caller"}, {"max_tokens", 2}, {"extra", "unchanged"}};
        auto served = request;
        served["model"] = model.model_name;
        Json response;
        if (std::string(path) == "/v1/chat/completions") response = server->chat_completion(request);
        else if (std::string(path) == "/v1/completions") response = server->completion(request);
        else response = server->responses(request);
        check(observed.back() == Json{{"path", path}, {"body", served}} && response == Json{{"id", "production-gufo"}, {"model", "backend-name"}}, "ProductionGufoBufferedServedName:" + std::string(path));
        request["stream"] = true;
        served["stream"] = true;
        std::string bytes;
        httplib::DataSink sink;
        sink.write = [&](const char* data, std::size_t size) { bytes.append(data, size); return true; };
        sink.is_writable = [] { return true; };
        sink.done = [] {};
        server->forward_streaming_request(path, request.dump(), sink, true, 2);
        check(observed.back() == Json{{"path", path}, {"body", served}} && bytes == "data: {\"id\":\"production-gufo\"}\n\ndata: [DONE]\n\n", "ProductionGufoStreamingServedName:" + std::string(path));
        const auto count = observed.size();
        bytes.clear();
        server->forward_streaming_request(path, "{not json", sink, true, 2);
        check(observed.size() == count, "ProductionGufoMalformedStreamForwardedUnchanged:" + std::string(path));
    }
    server->unload();
    check(native == 0 && client.starts == 1 && client.stops == 1 && !client.alive, "ProductionGufoProtocolContainerTeardown");

    const auto drafts = scratch / "production-speculative";
    write_gufo_gguf(drafts / "target.gguf", "qwen35");
    write_gufo_gguf(drafts / "dflash.gguf", "dflash");
    write_gufo_gguf(drafts / "dspark.gguf", "deepseek4-dspark");
    write_gufo_gguf(drafts / "mtp.gguf", "qwen35");
    write_gufo_gguf(drafts / "other.gguf", "llama");
    write_gufo_gguf(drafts / "own-head.gguf", "qwen4exp", true);
    ModelInfo speculative; speculative.recipe = "gufo"; speculative.model_name = "production-speculative";
    speculative.resolved_paths["main"] = (drafts / "target.gguf").string();
    for (const auto& [file, mode, flag] : std::vector<std::tuple<std::string, std::string, std::string>>{
            {"dflash.gguf", "dflash2", "--dflash-model"}, {"dspark.gguf", "dspark", "--dspark-model"}, {"mtp.gguf", "mtp", "--mtp-model"}}) {
        speculative.resolved_paths["draft"] = (drafts / file).string();
        server->load(speculative.model_name, speculative, options);
        check(has_sequence(client.invocation.args, {"--speculative", mode, flag}), "ProductionGufoDraftModeFromGgufArchitecture:" + mode);
        server->unload();
    }
    speculative.resolved_paths["draft"] = (drafts / "other.gguf").string();
    bool refused = false;
    try { server->load(speculative.model_name, speculative, options); }
    catch (const std::invalid_argument& error) {
        refused = std::string(error.what()) == "gufo runs DFlash2, MTP and DSpark drafts, not a draft with GGUF architecture 'llama'";
    }
    check(refused, "ProductionGufoRefusesUnknownDraftArchitecture");
    speculative.resolved_paths.erase("draft");
    speculative.labels = {"mtp"};
    server->load(speculative.model_name, speculative, options);
    check(has_sequence(client.invocation.args, {"--speculative", "mtp"}) &&
        std::find(client.invocation.args.begin(), client.invocation.args.end(), "--mtp-model") == client.invocation.args.end(),
        "ProductionGufoOwnMtpHeadWithoutDraft");
    server->unload();
    speculative.labels.clear();
    server->load(speculative.model_name, speculative, options);
    check(std::find(client.invocation.args.begin(), client.invocation.args.end(), "--speculative") == client.invocation.args.end(),
        "ProductionGufoNoSpeculativeModeWithoutDraftOrLabel");
    server->unload();
    RecipeOptions sessions; sessions.set_option("parallel_requests", 3);
    sessions.set_option("gufo_args", "--batch-size 7");
    server->load(speculative.model_name, speculative, sessions);
    check(has_sequence(client.invocation.args, {"--batch-size", "7", "--sessions", "3"}) && client.invocation.args.back() == "3",
        "ProductionGufoSessionsFollowCustomArgs");
    check(server->parallel_report() == Json{{"requests", 3}, {"kv", "per_request"}, {"verified", true}},
        "ProductionGufoVerifiedSessionReport");
    server->unload();
    sessions.set_option("parallel_requests", 2);
    sessions.set_option("gufo_args", "");
    bool mismatch = false;
    try { server->load(speculative.model_name, speculative, sessions); }
    catch (const ConfigurationException& error) {
        mismatch = std::string(error.what()) == "gufo did not start 2 parallel requests: gufo started 3 sessions, not 2";
    }
    check(mismatch, "ProductionGufoSessionCountMismatchIsConfigurationError");
    sessions.set_option("parallel_requests", 3);
    for (const auto* conflict : {"--sessions 2", "-j=2"}) {
        sessions.set_option("gufo_args", conflict);
        bool conflicting = false;
        try { server->load(speculative.model_name, speculative, sessions); }
        catch (const std::invalid_argument& error) {
            conflicting = std::string(error.what()) == "parallel_requests sets gufo's sessions; remove --sessions from gufo_args";
        }
        check(conflicting, std::string("ProductionGufoSessionsConflictRefused:") + conflict);
    }
    ModelInfo found; found.recipe = "gufo";
    found.resolved_paths["main"] = (drafts / "own-head.gguf").string();
    ModelInfo declared = found;
    declared.labels = {"mtp"};
    binding_fixture::allow_entries = true;
    catalog.catalog->registrations()[0].ops->populate_metadata(found, {});
    catalog.catalog->registrations()[0].ops->populate_metadata(declared, {});
    binding_fixture::allow_entries = false;
    binding_fixture::calls.clear();
    check(found.gguf.caps.mtp && std::find(found.labels.begin(), found.labels.end(), "mtp") == found.labels.end() &&
        declared.labels == std::vector<std::string>{"mtp"}, "ProductionGufoMtpLabelOnlyFromRegistry");
    std::ofstream(scratch / "production-protocols.json") << observed.dump(2) << '\n';
}

void production_gufo_parity(const fs::path& scratch) {
    const auto expected = Json::parse(read_bytes("gufo.production-parity.json"));
    const auto doc = production_gufo_document();
    const auto fixture = production_gufo_fixture(doc);
    const auto bound = bind(fixture);
    check(bound.definition != nullptr, "ProductionGufoBindsWithReviewedGrant");
    if (!bound.definition) { diagnostics(bound.diagnostics); return; }
    const auto entry = ConfiguredBackendEntry::make(bound.definition);
    const auto& descriptor = entry->descriptor;
    check(descriptor.default_device == DEVICE_GPU && !descriptor.selectable_backend && descriptor.uses_ctx_size &&
        !descriptor.dynamic_models && descriptor.exposes_prometheus_metrics && descriptor.rocm_requires_cwsr_fix &&
        descriptor.version_policy == VersionPolicy::Exact && descriptor.support.size() == 2 &&
        descriptor.support[0].tier == BackendTier::Guest && descriptor.support[0].format == BackendFormat::Container &&
        descriptor.support[0].supported_os == std::set<std::string>{"linux"} &&
        descriptor.support[0].devices == DeviceConstraints{{"amd_gpu", {"gfx1151"}}} &&
        descriptor.support[1].tier == BackendTier::Guest && descriptor.support[1].format == BackendFormat::Native &&
        descriptor.support[1].supported_os == std::set<std::string>{"windows"} &&
        descriptor.support[1].devices == DeviceConstraints{{"amd_gpu", {"gfx1151"}}} &&
        descriptor.containers.count("rocm") == 1 &&
        descriptor.containers.at("rocm").former_images == std::vector<std::string>{"docker.io/kyuz0/amd-strix-halo-toolboxes"},
        "ProductionGufoExactSupportAndMetadata");
    check(descriptor.default_capabilities.empty() && descriptor.supported_modes == std::vector<std::string>{"chat", "reranking"} &&
        k_gufo_parity_capabilities[0].mask == expected.at("capability_mask").get<uint32_t>() &&
        k_gufo_parity_capabilities[0].mask == CAP_RERANKING &&
        entry->bindings.size() == 7, "ProductionGufoCapabilityMaskDoesNotOverclaim");
    Json protocols = Json::array();
    for (const auto& op : fixture.compiled->normalized_declaration().at("operations"))
        protocols.push_back({{"operation", op.at("operation")}, {"delivery", op.at("delivery")},
            {"path", op.at("transport").at("path")}, {"request", op.at("request").at("base")}});
    check(protocols == expected.at("protocols"), "ProductionGufoFrozenProtocolSurface");
    const auto stripped = AuthorityInspection::test_without_grants(*fixture.token);
    check(AuthorityInspection::grant_count(*fixture.token) == 3 && AuthorityInspection::grant_count(*stripped) == 0 &&
        AuthorityInspection::permits_execution(*stripped, fixture.compiled->normalized_declaration()), "ProductionGufoOwnerSurvivesHookRemoval");
    const auto& owner = reviewed_gufo_execution_owner();
    check(owner.digest == expected.at("owner_digest") &&
        owner.digest == v2::identity("lemonade.backend-container-owner.v1\n", owner.semantics), "ProductionGufoFixedOwnerDigest");
    auto foreign = fixture.compiled->normalized_declaration();
    foreign["containers"]["rocm"]["repository"] = "docker.io/kyuz0/different";
    check(!AuthorityInspection::permits_execution(*stripped, foreign), "ProductionGufoGrantCannotAdmitForeignRepository");
    const auto production = freeze_builtin_catalog();
    const auto active = admit({}, production);
    check(active.catalog && active.catalog->builtin_v2_definition({DefinitionNamespace::Builtin, "gufo", 1}) &&
        container_activation::exact_policies(), "ProductionGufoLeafHasFixedActivePolicy");
    const auto root = fs::path(LEMON_TEST_FIXTURES).parent_path().parent_path();
    std::ifstream pin_input(root / "src/cpp/resources/backend_versions.json");
    const auto pins = Json::parse(pin_input);
    check(pins.at("gufo").at("rocm") == expected.at("pin"), "ProductionGufoStackPinCopiedExactly");
    std::ifstream model_input(root / "src/cpp/resources/server_models.json");
    const auto registry = Json::parse(model_input);
    for (const auto& [name, model] : expected.at("models").items()) check(registry.at(name) == model, "ProductionGufoExactRegistry:" + name);
    FakeHost host;
    auto manager = std::make_shared<utils::ContainerManager>(host.host());
    BackendManager backend_manager(manager);
    BackendManagerTestAccess::pins(backend_manager, pins);
    const auto policy = descriptor.containers.at("rocm");
    rejects([&] { effective_container_pin(policy, Json{{"gufo", {{"rocm", "latest"}}}}, ""); }, "ProductionGufoMutableTagRejected");
    Services services(backend_manager);
    services.install = false;
    ModelInfo model; model.recipe = "gufo"; model.model_name = "production-fixture";
    for (const auto& role : {"main", "mmproj", "draft"}) {
        const auto file = scratch / "production-inventory" / role / "checkpoint.bin";
        fs::create_directories(file.parent_path()); std::ofstream(file) << "CPU fixture only";
        model.resolved_paths[role] = file.string();
    }
    RecipeOptions options; options.set_option("ctx_size", 8192);
    Json transcripts = Json::array();
    DefinitionRunner runner(bound.definition);
    for (const auto& [mode, flag] : expected.at("speculative").items()) {
        model.extras["gufo_speculative"] = mode;
        const auto prepared = runner.prepare_load({"production-fixture", model, options, "error"}, entry->spec, services);
        const auto& plan = prepared.plan;
        auto argv = expected.at("argv").get<std::vector<std::string>>();
        for (auto& value : argv) { if (value == "$mode") value = mode; if (value == "$draft_flag") value = flag; }
        check(plan.command.args == argv, "ProductionGufoFrozenArgv:" + mode);
        Json destinations = Json::array();
        for (const auto& mount : plan.container->mounts) destinations.push_back(mount.destination);
        check(destinations == expected.at("mounts"), "ProductionGufoFrozenMountDestinations");
        check(plan.container->devices == expected.at("devices").get<std::vector<std::string>>() && plan.container->cap_add.empty(), "ProductionGufoFrozenDevices");
        check(plan.container->image == expected.at("repository").get<std::string>() + "@sha256:" +
            expected.at("pin").get<std::string>().substr(expected.at("pin").get<std::string>().find("@sha256:") + 8), "ProductionGufoFrozenImageIdentity");
        check(plan.command.ready_endpoint == expected.at("readiness").at("path") && plan.readiness_timeout_seconds == 2 &&
            plan.output.filter_health_logs, "ProductionGufoFrozenReadiness");
        check(plan.command.env == std::vector<std::pair<std::string, std::string>>{{"HIP_VISIBLE_DEVICES", "1"}}, "ProductionGufoTrustedGpuEnvironment");
        ClientState client;
        ContainerProcess process({}, *plan.container, manager, std::make_unique<FakeClient>(client));
        process.start(plan.command); process.stop();
        check(std::find(client.invocation.args.begin(), client.invocation.args.end(), "HOME=/var/tmp") != client.invocation.args.end() &&
            std::find(client.invocation.args.begin(), client.invocation.args.end(),
                      "--userns=keep-id:uid=1000,gid=1000") != client.invocation.args.end() &&
            client.starts == 1 && client.stops == 1, "ProductionGufoFakeContainerLifecycle");
        transcripts.push_back({{"mode", mode}, {"argv", plan.command.args}, {"runtime_argv", client.invocation.args}, {"mounts", destinations}});
    }
    model.extras["gufo_speculative"] = "invalid";
    bool invalid = false;
    try { runner.prepare_load({"production-fixture", model, options, "error"}, entry->spec, services); }
    catch (const std::invalid_argument& error) { invalid = std::string(error.what()) == "gufo: a draft model needs gufo_speculative set to dflash2, mtp or dspark, not 'invalid'"; }
    check(invalid, "ProductionGufoExactInvalidModeError");
    model.resolved_paths["mmproj"] = ""; model.resolved_paths["draft"] = "";
    const auto minimal = runner.prepare_load({"production-fixture", model, options, "error"}, entry->spec, services);
    check(minimal.plan.command.args.size() == 12 && minimal.plan.container->mounts.size() == 1, "ProductionGufoOptionalArtifactsAndUnusedMode");
    for (const auto& flag : doc.at("merge").at("launch").at("custom_args").at("reserved")) {
        RecipeOptions bad = options; bad.set_option("gufo_args", flag.get<std::string>() + "=forbidden");
        rejects([&] { runner.prepare_load({"production-fixture", model, bad, "error"}, entry->spec, services); }, "ProductionGufoReservedCustomFlag:" + flag.get<std::string>());
    }
    RecipeOptions custom = options; custom.set_option("gufo_args", "--batch-size 7");
    const auto custom_plan = runner.prepare_load({"production-fixture", model, custom, "error"}, entry->spec, services);
    check(custom_plan.plan.command.args.back() == "7", "ProductionGufoCustomArgsAppended");

    const auto win_descriptor = descriptor_from_declaration(
        fixture.compiled->normalized_declaration(), DefinitionNamespace::Builtin, DescriptorPlatform{"windows"});
    check(win_descriptor.binary == "gufo.exe" && descriptor.binary == "gufo" &&
        win_descriptor.containers.empty() && descriptor.containers.size() == 1,
        "ProductionGufoHybridWindowsDescriptor");
    const std::string gufo_pin = expected.at("pin").get<std::string>();
    const std::string gufo_tag = "v" + gufo_pin.substr(0, gufo_pin.find('@'));
    const auto win_ctx = [&](const std::string& resolved_ver, InstallPhase phase = InstallPhase::Asset) {
        return InstallContext{entry->spec, {}, "gufo", "gufo", "rocm", "builtin", gufo_pin, resolved_ver,
            {"windows", "x86_64", "gfx1151"}, phase, bound.definition};
    };
    const auto win_repo = runner.install_params(win_ctx("", InstallPhase::Repository));
    const auto win_asset = runner.install_params(win_ctx(gufo_pin, InstallPhase::Asset));
    const auto win_explicit = runner.install_params(win_ctx("v0.35.0", InstallPhase::Asset));
    check(win_repo.repo == "gufo-org/gufo" &&
        win_asset.repo == "gufo-org/gufo" &&
        win_asset.filename == "gufo-" + gufo_tag + "-windows-x86_64.zip" &&
        win_asset.version_override == gufo_tag &&
        win_explicit.filename == "gufo-v0.35.0-windows-x86_64.zip" &&
        win_explicit.version_override == "v0.35.0",
        "ProductionGufoWindowsReleaseInstallParams");
    rejects([&] {
        runner.install_params(InstallContext{entry->spec, {}, "gufo", "gufo", "rocm", "builtin", gufo_pin, gufo_pin,
            {"linux", "x86_64", "gfx1151"}, InstallPhase::Asset, bound.definition});
    }, "ProductionGufoLinuxRejectsNativeInstall");
    runtime::ProbeSources win_probes;
    win_probes.backend_pin = [&](const std::string&, const std::string&) { return gufo_pin; };
    win_probes.user_pin = [](const std::string&, const std::string&) { return std::string("builtin"); };
    check(runner.resolve_version("rocm", gufo_tag, win_probes, {"windows", "x86_64", ""}) == gufo_pin &&
        runner.resolve_version("rocm", "v0.34.0", win_probes, {"windows", "x86_64", ""}) == "v0.34.0" &&
        runner.resolve_version("rocm", gufo_tag, win_probes, {"linux", "x86_64", ""}) == gufo_tag,
        "ProductionGufoWindowsResolveVersionFollowsPin");
    win_probes.user_pin = [&](const std::string&, const std::string&) { return gufo_tag; };
    check(runner.resolve_version("rocm", gufo_tag, win_probes, {"windows", "x86_64", ""}) == gufo_tag,
        "ProductionGufoWindowsResolveVersionPreservesExplicitPin");

    Services win_services(backend_manager);
    win_services.system_os = "windows";
    const auto fake_exe = scratch / "gufo.exe";
    std::ofstream(fake_exe) << "fake-windows-gufo";
    win_services.native_binary = fake_exe.string();
    const auto win_prepared = runner.prepare_load({"production-fixture", model, options, "error"}, entry->spec, win_services);
    const auto& win_plan = win_prepared.plan;
    const auto host_flag = std::find(win_plan.command.args.begin(), win_plan.command.args.end(), "--host");
    check(!win_plan.container.has_value() &&
        win_plan.command.program == fake_exe.string() &&
        win_services.native_installs == 1 &&
        host_flag != win_plan.command.args.end() && std::next(host_flag) != win_plan.command.args.end() &&
        *std::next(host_flag) == "127.0.0.1" &&
        std::find(win_plan.command.args.begin(), win_plan.command.args.end(), model.resolved_paths["main"]) != win_plan.command.args.end(),
        "ProductionGufoWindowsNativeLaunchPlan");

    auto overlapping_doc = doc;
    overlapping_doc["merge"]["launch"]["execution"]["cases"][1]["os"] = Json::array({"linux", "windows"});
    const auto overlap_bytes = overlapping_doc.dump();
    const auto overlap_snap = make_v2_source_snapshot({{{DefinitionNamespace::Builtin, "gufo", 1}, overlap_bytes, ""}});
    const auto overlap_res = DefinitionResolver(overlap_snap.snapshot).resolve({DefinitionNamespace::Builtin, "gufo", 1});
    check(!overlap_res.definition && std::any_of(overlap_res.diagnostics.entries.begin(), overlap_res.diagnostics.entries.end(),
        [](const auto& d) { return d.code == "execution_selector_overlap"; }),
        "HybridExecutionRejectsOverlappingOsSelector");

    allow_entries = true;
    check(entry->backend_ops()->validate_registration_checkpoint("org/repo:model.gguf") == "" &&
        !entry->backend_ops()->validate_registration_checkpoint("org/Model-GGUF").empty(), "ProductionGufoInheritsLlamaGgufValidation");
    allow_entries = false; calls.clear();
    std::ofstream(scratch / "production-transcript.json") << transcripts.dump(2) << '\n';
    if (protocols == expected.at("protocols")) production_gufo_protocols(scratch, fixture, doc);
}
