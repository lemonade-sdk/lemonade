# Adding a backend

## Introduction

Lemonade provides a marketplace of backends for users and developers to experiment with, engine authors to gather community feedback, and software vendors to integrate into their own applications. This guide explains the development process of adding a backend, including both the policy and mechanical aspects.

## Policy

This policy extends the [spec-driven development policy](./spec-driven-dev.md) with specifics for backends. Each backend submitted must include a user story, a hardware-specific test plan, and maintenance plan that maps into one of our support tiers.

### User Story

What should the release notes say about the new backend?

### Test Plan

All backends must run an integration smoketest in CI that exercises all features of that backend (e.g., endpoints, system compatibility detection, etc.). Most backends require access to specific GPU or NPU hardware, which must be provided by self-hosted runners.

As of October 1, 2026, most existing backends run their tests on a custom self-hosted lab provided by AMD, which has reached capacity. After October 1, 2026 all new self-hosted CI jobs that have hardware supported by AMD DevLab Dispatch must run their Lemonade CI checks in AMD DevLab Dispatch. The existing backend tests hosted in the lab should also migrate in due time. CI requirements that cannot be serviced by DevLab Dispatch should be discussed on an per-backend basis in an RFC.

### Support Tier

All backends must be categorized into one of the following support tiers. These tiers are assigned in the code and propagate throughout the documentation, server endpoints, CLI, and GUI to set expectations for downstream usage.

#### Definitions

| Item | Description | Cadence |
|------|-------------|---------|
| Updates | New releases of the upstream engine, which many engines ship quarterly, monthly, weekly, or more often. | How often these updates are pushed into Lemonade. |
| Feedback | Discord messages and GitHub Pull Requests (e.g., contributing fixes, features), Issues (e.g., bug reports, feature requests), and Discussions (e.g., RFCs, Q&A) from the ecosystem. | How often this feedback is triaged and acted upon, as well as the extent to which feedback is acted upon. |

#### Support Tiers

| Tier | Recommended for Production? | Maintained By | Update Cadence | Feedback Cadence | Sandbox Required? |
|------|-----------------------------|---------------|----------------|------------------|-------------------|
| Core | Yes | A specific Lemonade maintainer | Same week as the upstream release | Triaged daily; high-severity feedback acted upon the same week | No |
| Experimental | No | A specific Lemonade maintainer | Maintainer's discretion | Triaged weekly; acted upon at the maintainer's discretion | No |
| Guest | No; use at your own risk | A contributor, without any support guarantee | No guarantee | No guarantee | Industry standard backends may run un-sandboxed; all others must be sandboxed |

## Mechanics

Every built-in backend runs from a declarative definition, `src/cpp/resources/backends/<stem>.json`, executed by one shared server class, `ConfiguredServer` (`src/cpp/server/backends/configured/configured_server.cpp`). The definition declares what the backend is (`metadata`), how Lemonade installs it (`install`), which files a model needs (`artifacts`), how the server process starts (`launch`) and which requests it serves (`operations`). The build generates the backend's `BackendDescriptor` from the definition. A registry collects every descriptor, and the router, the CLI, `/system-info`, `GET backends/schema` and the generated docs all read it, so there are no scattered `if (recipe == "...")` sites to update. Behavior that JSON cannot express goes into a compiled [installed hook](#installed-hooks) that the definition selects by ID.

`schemas/backend-definition-v1.schema.json` and `schemas/backend-definition-v2.schema.json` are the structural contracts. [Runtime local backends](runtime-backends.md#built-in-configured-backends) describes built-in registration, launch primitives and hooks in detail, and [Backend definition v2](backend-definition-v2.md) describes v2 composition. This section covers what you edit and which checks must pass.

Most built-ins use schema v1. Schema v2 adds inheritance from a built-in parent (HRX extends `llamacpp`) and container execution, and each built-in v2 leaf needs an execution policy compiled into `lemond` ([Schema-v2 leaves](#schema-v2-leaves)). [Builtin v2 inheritance](runtime-backends.md#builtin-v2-inheritance) lists the v2 built-ins.

A definition without hooks can run without a rebuild: put it in `<config_dir>/backends.d/` and restart `lemond`. Such an external definition cannot select hooks, declare named CLI flags, receive compatibility attachments or replace a built-in recipe; see [Runtime local backends](runtime-backends.md).

### Files you touch

| You edit | What goes there |
|----------|-----------------|
| `src/cpp/resources/backends/<stem>.json` | The definition. |
| `CMakeLists.txt` → `LEMON_BACKENDS` | One line: `"<recipe>\|<stem>"`. |
| `src/cpp/include/lemon/backends/<stem>/<stem>_server.h` and `src/cpp/server/backends/<stem>/<stem>_server.cpp` | Schema v1 only: the [registration bridge](#the-registration-bridge-schema-v1). |
| `backend_llamacpp_policy.cpp` or `backend_active_container_policies.cpp` in `src/cpp/server/backends/configured/` | Schema v2 only: the leaf's fixed execution policy, plus `reviewed_container_owners/<id>.json` for a container leaf ([Schema-v2 leaves](#schema-v2-leaves)). |
| `src/cpp/server/backends/backend_about.json` | One `about` row per backend named in the definition's support rows ([The descriptor](#the-descriptor-metadata)). |
| `src/cpp/resources/backend_versions.json` | Version pins under the definition's `install.pin_recipe`. Skip it if nothing is downloaded (cloud). |
| `src/cpp/resources/server_models.json` | The models. |
| `src/cpp/server/backends/<stem>/<stem>_hooks.cpp` | Only if the definition selects an [installed hook](#installed-hooks). |

No router, CLI or support-matrix edits. The backend docs and `src/cpp/resources/defaults.json` are generated from the descriptors ([What you get for free](#what-you-get-for-free)).

That covers the backend's wiring. You still write tests ([Testing](#testing)). If the backend introduces a new endpoint or capability instead of serving one that already exists, you also write that endpoint, its router plumbing, and its API docs ([Adding a new endpoint or capability](#adding-a-new-endpoint-or-capability)).

The stem must match `[a-z][a-z0-9_]*`. It names the definition file, the `k_<stem>_definition` constant that CMake embeds from it, the `lemon::backends::<stem>` namespace and the backend's folders. `ds4` is the one stem whose definition has another file name, `ds4_rocm.json`. The definition's `recipe` must equal the recipe in the `LEMON_BACKENDS` entry. CMake compiles every `.cpp` file in `src/cpp/server/backends/<stem>/` into `lemond` with no further edit. A definition file with no `LEMON_BACKENDS` entry is embedded but not registered.

For a v1 definition, the configure step reads `metadata` and fails, naming the file and JSON pointer, on an unknown key, a wrong type, a missing required field or an unknown enum value. At startup `lemond` validates every registered definition, and one that fails stops registration.

### The descriptor: `metadata`

The definition's `metadata` block is the descriptor: the plain data that the registry, the CLI, `/system-info` and the docs read. For a v1 definition, `cmake/BackendDescriptorFromDefinition.cmake` writes `lemon::backends::<stem>::descriptor` from `metadata` at configure time. For a v2 definition, the generated `backend_descriptors_generated.h` builds it from the resolved declaration with `descriptor_from_declaration()`. The descriptor is an `inline const` object that links into both the `lemonade` CLI and `lemond`; there is no hand-written `<stem>.h`. `server_name`, `log_category` and `log_level_policy` configure the server process and never reach the descriptor.

`display_name`, `server_name` and `binary` are required, and a v1 definition must also list `options`, even if empty. `binary` is a file name or an object with `windows`, `linux` and `macos` keys, and an empty string means no subprocess (cloud). The schema lists the remaining fields. One of ThinkSound's support rows:

```json
{
  "backend": "vulkan",
  "tier": "experimental",
  "format": "native",
  "supported_os": ["linux", "windows"],
  "devices": {
    "cpu": ["x86_64"],
    "amd_gpu": [],
    "nvidia_gpu": []
  },
  "device_summary": "Vulkan-capable GPUs",
  "arch_gates": {}
}
```

`slot_policy` controls accelerator sharing: `standard` (the default; counts toward LRU slots), `exclusive_npu` (evicts all NPU servers first), `coexist_by_type` (one per model type), `exclusive_host` (shares the machine with no other local model: loading it evicts every other local model, and loading another local model evicts it; schema v2 only), `unmetered` (never counted, never auto-evicted; cloud).

Each `support` row names its backend, its tier (`core`, `experimental` or `guest`) and its format (`native`, `python` or `container`); the schema and the descriptor generator both reject a row without them. `devices` maps device families to the architectures or GPU families the row covers, and `device_summary` is the text the support matrix shows. Rows for the same backend on different OSes can carry different labels; `/system-info` reports the labels of the row for the current OS. Tiers are defined in [Support Tier](#support-tier) and formats in [Backend Tiers and Formats](../api/lemonade.md#backend-tiers-and-formats). An empty `support` list means no local gating (cloud).

`about` text is not part of the definition. Add one row per backend named in `support` to `src/cpp/server/backends/backend_about.json`, under the recipe, with `description`, `author`, `publisher`, `license` and `project_url`. CMake attaches it to the descriptor, so rewording it changes no definition digest. `lemonade backends info` and the app's backend cards show it. The `author` wrote the engine or fork, and the `publisher` builds the artifact Lemonade installs. They differ when, for example, lemonade-sdk builds ggml-org's llama.cpp for ROCm, or Donato Capitella (kyuz0) packages a community fork as a container image. Leave `license` empty only when the upstream project declares none. For a backend that runs a binary Lemonade did not install, such as `llamacpp:system`, describe the upstream project and set `publisher` to who supplies the binary (for example, "Your system"). `BackendContractsTest` fails when a backend in `support` has no `about` row, a row is missing its description, author, publisher or an `https://` project URL, or a row names a backend the recipe does not have.

`required_checkpoints` lists the checkpoint roles every model of the recipe must provide (`["main"]` by default). `optional_checkpoints` lists the other roles a model may declare, including files only some models or backend variants need, such as llama.cpp's `mmproj` and `draft`. Both lists reach `/system-info`, where clients read them to author custom models and engine variants. Listing a role does not make every file compatible; the load still validates the files. Do not list a role only because another engine accepts it. A role cannot appear in both lists, and `BackendModeContractTest` fails when a `server_models.json` entry names a role in neither.

`supported_modes` is the backend's contract with the model registry. List every mode you serve, most-default first; the default is `["chat"]`. A model whose labels name no mode is stamped with the first entry; a model whose labels name a mode absent from the list is refused by `POST /pull` with a 400 rather than failing later at inference time. `BackendModeContractTest` fails if this list disagrees with the backend's capability mask ([the registration bridge](#the-registration-bridge-schema-v1)). `default_capabilities` lists labels that are not modes; they are added to every model of the recipe.

Each `options` entry needs `name`, `value_type` and `default_value`, and in schema v2 a stable `id`; `cli_flag`, `type_name`, `help`, `group`, `enum`, `minimum`, `maximum`, `unset_values` and `ui` are optional. An option is a user knob unless it sets `user_configurable: false`, marking a value that is not supposed to be changed by the user. The option still resolves at load time and stays settable through the API and `config.json`. A recipe with backend variants sets `selectable_backend: true`, declares a `<recipe>_backend` option (ThinkSound's is `thinksound_backend`, with CLI flag `--thinksound`) and names it in `launch.backend.option`.

### The registration bridge (schema v1)

A v1 engine registers through two small files that hold no engine behavior. The header declares the registration functions; from `src/cpp/include/lemon/backends/thinksound/thinksound_server.h`:

```cpp
namespace lemon::backends::thinksound {

std::shared_ptr<const ConfiguredBackendEntry> configured_entry();
std::unique_ptr<WrappedServer> create(const BackendContext& ctx);
const BackendSpec* spec();
const BackendOps* ops();
constexpr uint32_t capabilities() { return CAP_AUDIO_GENERATION; }

}
```

The source validates the embedded definition once, as a built-in, and exposes the resulting `ConfiguredBackendEntry`; from `src/cpp/server/backends/thinksound/thinksound_server.cpp`:

```cpp
std::shared_ptr<const ConfiguredBackendEntry> configured_entry() {
    static const auto entry = [] {
        auto result = BackendDefinitionStore().validate({"embedded:thinksound.json", k_thinksound_definition, DefinitionOrigin::Builtin});
        if (!result.definition) throw DefinitionValidationError(std::move(result.diagnostics));
        return ConfiguredBackendEntry::make(result.definition, TrustedCompatibility::LegacyNonChatSse);
    }();
    return entry;
}

std::unique_ptr<WrappedServer> create(const BackendContext& ctx) { return configured_entry()->factory(ctx); }
const BackendSpec* spec() { return &configured_entry()->spec; }
const BackendOps* ops() { return configured_entry()->ops.get(); }
```

The second and third arguments of `ConfiguredBackendEntry::make()` are compiled compatibility attachments that external definitions can never request: legacy streaming bindings (`TrustedCompatibility`) and `BuiltinLaunchCompatibility` (a device set when the backend is selected, a loader-path setting and engine-specific load log lines). [Runtime local backends](runtime-backends.md#built-in-configured-backends) lists which engines use them. They keep behavior those engines had before they ran from definitions; a new engine normally passes neither and calls `ConfiguredBackendEntry::make(result.definition)`.

`capabilities()` is a literal (`CAP_AUDIO_GENERATION` for ThinkSound, `CAP_TRANSCRIPTION | CAP_STREAMING_TRANSCRIPTION` for Moonshine, `0` for a chat-only engine). `BackendModeContractTest` reads the masks from a generated header without linking the backend layer, so it cannot read a definition, and `ConfiguredServer` inherits every capability interface a definition can bind, so a mask derived from the type would claim all of them for every engine. Dispatch reads only the operation bindings. `ConfiguredRegistrationTest` fails if the literal disagrees with the definition's implemented operations within its declared `supported_modes`.

### Schema-v2 leaves

A v2 definition has no bridge. It registers from its resolved built-in source and a fixed execution policy compiled into `lemond` (`fixed_builtin_v2_policies()`): `backend_llamacpp_policy.cpp` holds `llamacpp` and `hrx`, and `backend_active_container_policies.cpp` holds `gufo` and the container leaves. Each policy pins the source, resolved-definition and dependency digests. An embedded v2 source without a policy fails authorization with `unregistered_builtin`. A container leaf also needs its sealed execution owner in `src/cpp/server/backends/configured/reviewed_container_owners/<id>.json`. Build the `backend-definition-pins` target to print the digests, run it with `--container-owners` for the owner digests, and review the output before updating the pins. See [Builtin leaf authorization](backend-definition-v2.md#builtin-leaf-authorization), [Container declarations](container-definitions-v2.md) and [Backend conformance](backend-conformance.md#maintaining-the-built-in-catalog).

A v2 registration has no `capabilities()` literal. `lemon_backend_registration_seed` in `cmake/BackendDescriptorFromDefinition.cmake` gives it the mask `0`, except `llamacpp`, which gets embeddings and reranking (plus classification when its modes list it). A new v2 leaf that declares a mode other than `chat` therefore fails `BackendModeContractTest` until that function gives it a mask.

### Launching the server

`ConfiguredServer::load()` runs the definition's `launch` record. `prepare_order` lists the preparation phases in the order they run, chosen from `backend`, `install`, `artifacts`, `hook`, `custom_args`, `program` and `ports`. The server then builds the command, starts the process, polls the readiness endpoint until it answers, and starts the backend watchdog on the same endpoint. The load fails, with the process stopped, when the process exits, the load is cancelled, or the readiness timeout passes first. Unloading stops the process; a definition declares no other cleanup.

| Need | Definition field |
|------|------------------|
| Command-line arguments | `launch.argv`: groups of expressions (`ref`, `concat`, `string`, `path_join` and others). A group with `when` is added only when its condition holds. |
| User arguments | `launch.custom_args`: the `*_args` option, the flags it must not set (`reserved`) and the error prefix. |
| Ports | `launch.ports`: `standard` (the server's port chooser), `probe` or `offset`. |
| Readiness probe and watchdog | `launch.readiness`: port, path and timeout in seconds, or `"global"` for Lemonade's startup default (600 seconds, or `backend_startup_timeout_seconds`). `launch.watchdog` must name the same port and path; `"policy": "none"` turns it off. |
| Context size, reasoning effort levels and concurrent-request report of the loaded model | `launch.loaded_metadata` ([Loaded model metadata](runtime-backends.md#loaded-model-metadata)). |
| Environment | `launch.environment`: a `preset` (`inherit`, one of the loader-path presets, or `bundled_accelerator_runtime`) and literal `set` entries. |
| Server output in the Lemonade log | `launch.output`: `inherit_levels` copies the output when Lemonade runs at one of those log levels, and `filter` drops the server's health-check request lines. |
| Working directory | `launch.working_directory`: `inherit` or `executable_directory`. |
| OS or architecture requirement | `launch.requires`. |

[Installed hooks](runtime-backends.md#installed-hooks) lists the other launch primitives the built-ins use. Six engines (`vllm`, `sd-cpp`, `thenoise`, `flm`, `loom`, `strata`) also select compiled launch code with `launch.profile`; the schema accepts only those six values. The `strata` profile also supplies the engine's model checks, backend choice per model, memory pool, release assets and slot telemetry.

### Installed hooks

A hook is compiled behavior that a built-in definition selects by ID: `hooks.launch`, `hooks.start_failure`, an artifact with `"strategy": "hook"`, an operation `handler`, or a `request.hooks` or `response.hooks` entry. Use one for engine behavior the definition's fields cannot express, such as reading an index file, choosing a model architecture from a registry field, or posting audio to the engine as multipart. External definitions cannot select hooks: the validator rejects every selection in them with `reserved_hook`. [Installed hooks](runtime-backends.md#installed-hooks) lists the installed hooks and their stages.

To add a hook:

1. Write the function in `src/cpp/server/backends/<stem>/<stem>_hooks.cpp` and declare it in `src/cpp/include/lemon/backends/<stem>/<stem>_hooks.h` (see `moonshine_hooks.cpp`).
2. Add its ID, stage and, for an operation hook, its operation to `installed_hook_manifest()` in `src/cpp/server/backends/configured/backend_definition_store.cpp`. The validator, which the CLI also links, accepts only the IDs listed there.
3. Bind the ID to the function in `installed_backend_hooks()` in `backend_hook_registry.cpp`, and add its row to `installed_legacy_hook_abis()` in `backend_hook_abi.cpp`. `BackendDefinitionTest` fails if the manifest and the registry differ, and `installed_backend_hooks()` throws if a row is missing or names another stage.
4. Select it in the definition with empty `params`: `{"id": "<stem>.<name>", "params": {}}`.

A new hook changes the installed feature manifest, so recapture the v1 compatibility fixture ([Testing](#testing)).

### Special cases

| Need | Mechanism |
|------|-----------|
| Device depends on the chosen backend variant (whisper.cpp `npu` vs `cpu`) | v1: `launch.device_by_backend` maps each backend to `cpu`, `gpu`, `npu` or `none`; `launch.no_gpu_args` lists custom arguments (whisper.cpp `-ng`, `--no-gpu`) that move a `gpu` backend to the CPU. v2: the launch record's `device_assignment: "select_backend"` sets GPU or CPU from the selected backend. |
| Optional or variant-specific checkpoints (whisper.cpp `npu_cache`) | An artifact with `"required": false` resolves to an empty path when absent. `acquires_lazily` with `acquire_on_backends` fetches it during load, only for the listed backends. An `argv` group with `when` adds its arguments only when the condition holds. `metadata.required_checkpoints` lists only the roles every model must provide; list the role in `metadata.optional_checkpoints`. When the engine finds its companions by scanning the main checkpoint directory (ACE-Step, ThinkSound), set `"companion_placement": "same_directory"` on the main artifact so a model whose optional checkpoint resolves elsewhere is refused. |
| Per-model fields without editing `ModelInfo` (Moonshine's `moonshine_arch`) | Unknown `server_models.json` keys still populate the model's extras, but definition expressions see only a fixed set of model values (`/model/name`, `/model/checkpoint` and a few others), not arbitrary extras. Read the field in a launch hook with `context.model.extra<T>("my_field", fallback)`, as `moonshine.model_arch` does. |
| Models supplied at runtime, not from `server_models.json` | Set `metadata.dynamic_models: true`. Discovery itself is compiled code: FLM's comes from `model_management.kind: "flm_cli"`, and cloud's from the cloud provider registry in `ModelManager`. A new discovery source needs a code change. |
| A request or response the generic transports cannot express | An operation hook in `operations[].handler`, or `request.hooks` and `response.hooks` for JSON rewrites. |
| Extra detail when the process fails to start | `hooks.start_failure` (`onnxruntime.startup_error`). |

### What you get for free

- **Standard options:** `merge_args`, `auto_evict`, `evict_idle_timeout`, `downsize_idle_timeout`, `evict_weight_factor`, `pinned`, `auto_update`. `ctx_size` is opt-in via `metadata.uses_ctx_size`.
- **Generated CLI flags** for every option with a `cli_flag`.
- **Install and download** from the definition's `install` record, with versions from `backend_versions.json`.
- **`/system-info`** `recipes` entry (display name, options schema, support matrix), and the recipe's row in `GET backends/schema`, which supplies labels, help, enums and ranges to the app's Configuration tab.
- **Generated docs and defaults:** your backend appears in [`backends-reference.md`](backends-reference.md), the README "Supported Configurations" matrix, the CLI options reference, the multi-model NPU-exclusivity list and `src/cpp/resources/defaults.json`. After a build, run `python3 docs/tools/gen_backend_boilerplate.py` (add `--lemond PATH` if it cannot find the binary) and commit the result. A CI job (`backend-docs-drift`) runs it with `--check` and fails if the committed files are stale. The matrix takes the modality from the first `supported_modes` entry, the tier marks from each support row's `tier`, and the names from `web_display_name` (falling back to `display_name`) and each row's `device_summary`.

### Testing

The definition wires your backend in, but nothing exercises it against the real engine. Write an integration test in `test/`; these run against a live server. `test/server_sd.py` is the model to follow: it pulls the model, calls the endpoint on each backend variant, and asserts the response is real output (a valid `RIFF` or `PNG` header and a substantial byte count) rather than an empty body or a backend error served with a success status. Test the failure paths too: a missing required field, and an error raised by the backend.

- Existing modality: the endpoint already has a test (another image, transcription, or LLM backend). Add your recipe as a `--wrapped-server` case to that script instead of writing a new one.
- New modality: add `test/server_<modality>.py` modeled on `server_sd.py`, and a `test_models` entry under the modality in `test/utils/capabilities.py`.

Add the test to CI in both matrices of `.github/workflows/cpp_server_build_test_release.yml`, the Windows block and the Linux block, with one row per backend variant. These matrices run in the merge queue, not on PR pushes — label your PR `ci:backends` so the new rows execute before merge instead of failing for the first time in the queue (see [the testing guide](./testing.md#what-defers-to-the-merge-queue)):

```yaml
- name: <modality>-<recipe>
  script: server_<modality>.py
  extra_args: "--wrapped-server <recipe>"
  backends: "vulkan rocm"
  runner: [Linux, X64, vulkan, rocm, lemon-prod]
```

If your backend uses ROCm via TheRock, add its recipe to `_THEROCK_RECIPES` in `test/utils/server_base.py`. Otherwise a cold runner folds the one-time TheRock download into the first request's timeout instead of `TIMEOUT_ROCM_INSTALL`, and the ROCm job flakes.

The C++ tests need no hardware and run in CI through the `cpp-ci-tests` target (`add_cpp_ci_test(... CI ON ...)` adds a test to it). A new definition needs:

- **An oracle test,** `test/cpp/test_<engine>_oracle.cpp`, registered in `CMakeLists.txt` the way `test_thinksound_oracle` is. It drives the registered entry through fake effects, fake processes and a loopback HTTP fixture (`test/cpp/configured_fixture.h`, `test/cpp/llm_configured_fixture.h`), against hand-written expectations for argv, environment, readiness, error envelopes, operation bindings and install assets. It also compares the generated descriptor with the one `ConfiguredBackendEntry` builds from the same JSON at runtime, through the fixture's `descriptor()` helper. Name it in the `tests` of the definition's `rationale` records.
- **`ConfiguredRegistrationTest`** (`test/cpp/test_configured_registration.cpp`): add the recipe to its list. It checks that the factory builds a `ConfiguredServer` carrying the registry's descriptor, that the spec and ops are the entry's, and that `capabilities()` matches the definition's implemented operations within its declared modes.
- **`BackendDefinitionDescriptorTest`** compares the descriptor of every definition in `src/cpp/resources/backends/` with the generated one and counts the definitions; raise the count.
- **`BackendModeContractTest`** and **`BackendContractsTest`** run over every registered descriptor without edits. They check the mode contract, the labels in `server_models.json`, and the `about` rows.
- **`BackendDefinitionV1CompatTest`** compares seven built-in v1 definitions and the installed feature manifest with `test/fixtures/backend-v1-compat/compiled.json`. A new definition is not in its list, but a new hook, transport or operation changes the feature manifest. Recapture the file as the [fixture README](../../test/fixtures/backend-v1-compat/README.md) describes and review the diff.

A v2 leaf is also covered by the v2 resolver, authorization and container tests; see [Container declarations](container-definitions-v2.md#tests).

### Adding a new endpoint or capability

Serving an operation that already exists (`transcription`, `image_generation`, `text_to_speech` and the others in `BackendOperation`) needs nothing beyond the definition. The endpoint, router plumbing, and API docs already exist, and the endpoint's test already covers any backend that serves it.

The router does not cast servers to capability interfaces. Each server carries `OperationBindings` (`src/cpp/include/lemon/operation_adapters.h`), built from its definition's `operations`. A router method asks for the interface with `operation_adapter<I<Thing>Server>(*server, BackendOperation::<Thing>, delivery, server->get_model_type())`, which returns null unless the server binds that operation and delivery for the model's type. Video generation and SystemOne decisions are not operations and still use `dynamic_cast`.

A new capability, a request type with no existing operation or endpoint, is a larger change:

| You add | Where |
|---------|-------|
| Capability interface `I<Thing>Server` and its `CAP_*` bit | `src/cpp/include/lemon/server_capabilities.h`, including `capability_mask_of()`. Classify the bit as a mode or non-mode in `test/cpp/test_backend_mode_contract.cpp`. |
| A `BackendOperation` value, its name and its allowed deliveries | `src/cpp/include/lemon/backend_operation.h`; `k_operation_names` and `valid_operation_delivery()` in `src/cpp/server/backend_operation_data.cpp`. |
| Handler registration and adapter | The handler table and adapter switches in `src/cpp/server/backend_operation.cpp`; an `OperationAdapters` field and `get<>()` branch in `src/cpp/include/lemon/operation_adapters.h`. |
| The `ConfiguredServer` implementation | Inherit the interface in `configured_server.h`, set its adapter in the constructor, and implement it in `configured_server.cpp` by sending the bound operation to its transport or operation hook. |
| Definition support | The operation name in `installed_definition_features()` and its accepted transport and codec in the v1 validator, both in `src/cpp/server/backends/configured/backend_definition_store.cpp`. A wire format the existing transports cannot carry needs a request mapper (`request_mapper.cpp`) or transport (`backend_transport.cpp`) change, or an operation hook. The feature manifest changes, so recapture the v1 compatibility fixture. |
| A `ModelType` value and its label mapping | `src/cpp/include/lemon/model_types.h`, and `k_operation_model_types` in `backend_operation.h` so bindings can name it. Add it to `Router::get_pinned_model_counts` so loaded models of the new type are counted. |
| Router method that gets the interface through `operation_adapter<>()` and dispatches | `src/cpp/include/lemon/router.h`, `src/cpp/server/router.cpp` |
| A route class, usually a `ModelRoute` | One file under `src/cpp/server/routes/<page>/<section>/`, plus one line in that folder's `routes.cpp`. `Prefixes::Quad` registers it under `/v1/`, which the docs and examples use (see [Compatibility with v2026.42 and Prior](specs/http-server.md#compatibility-with-v202642-and-prior)). |
| API documentation | The route's `RouteSpec`. Run `docs/tools/gen_api_boilerplate.py` and commit `docs/api/` and `docs/tools/api_examples_cache.json`. |

The route's folder picks its docs page: `routes/openai/` for an OpenAI-compatible endpoint, a new top-level folder when you mirror another server's standard, or `routes/lemonade/` for a Lemonade-specific endpoint. See the [HTTP Server spec](specs/http-server.md) for the route classes and the generated docs.

### A hand-written server class

CMake still builds a `LEMON_BACKENDS` stem that has no definition file the old way: it includes a hand-written descriptor, `src/cpp/include/lemon/backends/<stem>/<stem>.h`, and registers `create()`, `spec()`, `ops()` and `capabilities()` from `<stem>_server.h` (see `lemon_backend_registration_seed` in `cmake/BackendDescriptorFromDefinition.cmake`). The server class derives from `WrappedServer` and must install its own operation bindings (`bind_operations()` in `wrapped_server.h`), or the router sends it nothing. No built-in uses this path. `WrappedServer`'s virtual hooks `effective_device()`, `effective_slot_policy()` and `availability()` exist for such a class; `ConfiguredServer` overrides none of them.

### The simplest end-to-end example

**ThinkSound** is the simplest complete case: no hooks, one HTTP port, one operation, three backend variants (CUDA, Vulkan and ROCm) chosen by `thinksound_backend`, and a bridge that only registers the definition. Its `LegacyNonChatSse` attachment is legacy behavior a new bridge leaves out. See `src/cpp/resources/backends/thinksound.json`, `src/cpp/server/backends/thinksound/thinksound_server.cpp`, `src/cpp/include/lemon/backends/thinksound/thinksound_server.h` and `test/cpp/test_thinksound_oracle.cpp`. Its one operation maps a Lemonade audio request onto the engine's `/generate` endpoint with the generic `http_bytes` transport:

```json
{
  "operation": "audio_generation",
  "delivery": "buffered",
  "model_modes": ["audio-generation"],
  "transport": {
    "kind": "http_bytes",
    "method": "POST",
    "path": "/generate",
    "port": "http",
    "timeout": 600,
    "stream_codec": "raw_bytes.v1"
  },
  "formats": ["wav"],
  "format_metadata": {},
  "request": {
    "base": "empty",
    "remove": [],
    "omit_missing": true,
    "set": {
      "/caption": {
        "ref": "/request/prompt",
        "type": "string",
        "default": ""
      },
      "/description": {
        "coalesce": [
          {"ref": "/request/description"},
          {"ref": "/request/cot"},
          {
            "ref": "/request/prompt",
            "type": "string",
            "default": ""
          }
        ]
      },
      "/duration": {"ref": "/request/duration"},
      "/steps": {"ref": "/request/steps"},
      "/cfg": {"ref": "/request/cfg"},
      "/seed": {"ref": "/request/seed"}
    }
  }
}
```

For a definition that selects hooks, see Moonshine (`moonshine.json` and `src/cpp/server/backends/moonshine/moonshine_hooks.cpp`): a launch hook picks the model architecture, and an operation hook posts the audio to the engine as multipart.

> Note: collections (`collection.omni`) have no definition and no server process of their own; an orchestrator runs their component models. They are the one explicit exception to this model.
