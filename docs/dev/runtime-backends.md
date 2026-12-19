# Runtime local backends

`lemond` reads external local backend definitions from immediate, regular
`<config_dir>/backends.d/*.json` files during startup. Filenames use case-sensitive
`.json` selection and UTF-8 lexicographic ordering. Other files and subdirectories
are ignored. Selected symlinks, nonregular files, unreadable files, invalid
objects, and definitions larger than 1 MiB fail startup. Each file holds one
schema-v1 object or a schema-v2 definition. V2 can be hook-free or inherit the
compiled `llamacpp@1` external contract described below. A missing directory is allowed.

The catalog freezes immediately before configuration loading in both standalone
and embedded Windows startup. Editing definitions or sending SIGHUP has no effect
until restart. An invalid catalog never publishes a subset or starts serving.
Compiled backends retain their order; external entries append in filename order.
External definitions cannot replace a compiled recipe, including a built-in
that runs from an embedded definition. Definition IDs, external recipes, configuration sections,
and external option ownership must be unique. Built-in/common options, request
control fields, and global configuration keys are reserved. External definitions
receive no compiled compatibility attachment or named CLI flag. They cannot author
hook selections; inherited hook authority requires an installed export contract.

Use `schemas/backend-definition-v1.schema.json` and
`schemas/backend-definition-v2.schema.json` as the structural contracts;
[Backend definition v2](backend-definition-v2.md) describes v2 composition. Only
installed primitives are accepted; definitions do not install hooks or code. Only
built-in definitions can author a compiled hook selection (see
[Installed hooks](#installed-hooks)). External v2 children can retain only the
original grants inherited through the reviewed export contract.
External scalar options retain their JSON types, enum/range constraints and
`unset_values` (default `[null]`). Values such as `false`, `0`, `""`, and `-1` are
preserved unless declared unset. Existing REST null clearing semantics apply.
Ordinary options use their exact names in the backend's config section; backend,
args and device roles retain the existing nested naming rules. Existing per-model
options endpoints expose and save these options without loading a model.

Managed definitions can supply `install.default_versions` when shipped pins do
not cover their pin identity. Shipped pins and existing user version/path choices
retain precedence. `external_only` requires a configured executable and never
falls through to downloading one. Definitions and model registrations are local
administrator inputs; schema discovery does not install or replace them.

## Builtin v2 inheritance

The built-in schema-v2 definitions are `llamacpp`, `hrx` (recipe `llamacpp-hrx`),
`gufo`, `rocmfpx`, `halogen` and `ds4_rocm` (recipe `ds4`), plus `halobox` and
`nathanw`, which are container selectors for the `llamacpp` recipe. All other
definitions in `src/cpp/resources/backends/` use schema v1.

Only HRX uses inheritance. It extends `{"builtin":"llamacpp","contract":1}` and
inherits the operation records, ten protocol hook occurrences, main GGUF artifact
hook and common launch records. Its source uses merge records for HRX metadata and
launch policy, and keyed edits to remove vanilla options, root hooks, optional
artifacts, the classification operation and argv records. Its capability mask is
zero, although its eleven operation bindings, including embeddings, reranking,
slots and tokenize, remain callable.

Inheritance supplies data; it does not authorize execution. Each built-in v2 leaf
needs a fixed execution policy compiled into `lemond` (`fixed_builtin_v2_policies()`),
with source, resolved and dependency pins; for HRX these include the exact llama
parent. An embedded v2 source without a policy fails authorization with
`unregistered_builtin`. HRX's selected slots retain the parent ABI, parameters,
order, effects and mutation restrictions. The main artifact's `required_when:true`
changes owner semantics, so its owner and mutation policy digests are pinned
separately. The policy set has its own pinned digest. Container leaves also carry a
sealed execution owner; see [Container declarations](container-definitions-v2.md).
Authority is never derived from the candidate being admitted. The
`backend-definition-pins` target prints the resolved digests; see
[Backend conformance](backend-conformance.md#maintaining-the-built-in-catalog).

V2 launch records have three closed controls:

- `device_assignment`: `select_backend` (default) sets the server's device to GPU
  or CPU from the selected backend; `preserve` keeps the device the router assigned.
- `load_log_policy`: `none` (default) or `loading_and_options`, which logs
  `Loading model:` at INFO and the per-model settings at DEBUG before installation.
- `direct_stream_policy`: `strict` (default) maps the bound streaming operations
  and rejects any other endpoint with `Streaming operation adapter is not bound`.
  `bound_passthrough` also forwards a malformed body unchanged and keeps the
  caller's SSE setting. `llamacpp_legacy` and `builtin_container_legacy` also
  forward other valid endpoints unchanged.

HRX uses `preserve`, `loading_and_options` and `bound_passthrough`: it keeps the
router device, emits both load diagnostics before installation, and binds direct
streaming only for `/v1/chat/completions`, `/v1/completions` and `/v1/responses`.

## llama.cpp external contract

`lemond` installs one export contract, `llamacpp@1`, separately from the fixed
builtin execution policies. The reviewed contract lives in
`backend_llamacpp_export.cpp`; it is compiled data, with no registry setter,
environment/CLI switch or serialized authority. Source, resolved-definition,
dependency, ABI, parameter, owner, slot-policy and aggregate pins are checked
before the installed registry can be used. The registry digest is audited when
`lemond` starts, and representation 2 of `GET backends/schema` reports it as
`export_registry_id`.

| Inherited occurrences | Removal policy |
|---|---|
| Root backend and launch/prepare; main artifact | Mandatory, forbidden to remove; main requires prepare |
| Root install-context, runtime-options, environment and system | Independently removable when remaining dependencies compile |
| Ten protocol hook occurrences | Retain the ordered chain with its operation owner |
| Twelve sealed operation owners | Whole-owner removal allowed; no recreation or laundering |

The bounded mutable surface covers identity/presentation strings, exact option
presentation scalars, finite support rows, typed custom defaults and the finite
child environment domain. Stable option IDs/types/defaults/unset sentinels,
protocol mappings, model/port/device bindings and owner semantics remain sealed.
Permissions intersect across retained slots and the contract envelope. External
children cannot author, replace, relocate or re-author hooks, even with the same
ID or an overwritten edit. Origin promotion, compatibility attachment, builtin
shadowing and grant growth through descendants are rejected.

`LocalExecutableV1` requires the complete coordinated local profile:
`external_only`, leaf-owned install and pin identities, empty install cases,
`external_or_managed` program selection, no install phase, exact
backend/prepare/artifact/port/program ordering, executable basenames, absent
named CLI flags and bound-passthrough streaming. A configured executable path
comes from the leaf's normal config section. Missing paths fail without managed
fallback or download.

A valid inherited fork in `backends.d` starts. An otherwise identical declaration
that authors a protected backend hook fails authorization, and startup stops before
the catalog is published. Materialized JSON never carries authority to another
binary.

The `research-llama` and `fork-b` examples in `test/fixtures/backend-v2/external/`
retain 13 and 10 of the base's 17 grants. They are examples of compatible local
builds, not tested upstream forks, and their Linux x86-64 CPU support row is
metadata only. `LlamaCppExternalForkTest` and `LlamaCppProductionForkTest` run
them against a CPU fake engine; see the
[fixture README](../../test/fixtures/backend-v2/external/README.md).

## Built-in configured backends

Every recipe in `LEMON_BACKENDS` in `CMakeLists.txt` runs through
`ConfiguredServer`, from a definition embedded at build time from
`src/cpp/resources/backends/<stem>.json`. There is no engine-specific server class
and no fallback implementation. Each definition is the single source of truth for
its launch, install, artifact and operation behavior, and its `rationale` records
explain the non-obvious choices (for example the ThinkSound
companion files, RyzenAI sentinel order, the HRX host requirement and
`--parallel 1` default, the Kokoro index file and streaming formats, the Moonshine
port triple and architecture fallback, the ONNX Runtime servable-directory rules
and startup diagnostics, the TRELLIS custom-argument order and mesh upload).
An embedded definition that fails validation stops registration at startup.

A schema-v1 definition registers through its bridge (below). A schema-v2
definition registers from its resolved builtin source and fixed execution policy,
with no bridge. The `ds4` entry registers `ds4_rocm.json`. `halobox.json` and `nathanw.json` register as selectors of the
`llamacpp` recipe: a load whose `llamacpp_backend` is `halobox` or `nathanw` uses
that definition, and the catalog lists their support rows under `llamacpp`.
Runtime options for every `llamacpp` load go through `llamacpp.json`, so its
`fork-batch` and `fork-ubatch` defaults add `-b 2048 -ub 2048` when
`llamacpp_backend` is `halobox` or `nathanw`, unless the custom arguments set them
or `merge_args` is off.

CMake embeds every `src/cpp/resources/backends/<stem>.json` its
`file(GLOB CONFIGURE_DEPENDS)` finds as `lemon::backends::k_<stem>_definition` in
the generated `backend_definition_resources.h`, after `k_backend_definition_schema`
from `schemas/backend-definition-v1.schema.json`;
`cmake/BackendDefinitionResources.cmake` writes the constants in lexicographic file
order. The v2 schema is embedded separately as `k_backend_definition_v2_schema`,
and the v2 definitions are listed in `backend_builtin_source_resources.h`. Adding
or removing a definition re-runs the configure step on the next build,
and so does editing a definition or the schema. Each constant is a raw string
literal delimited by `R"definition(` and `)definition"`, so the configure step
fails, naming the file and byte offset, when a definition or the schema contains
`)definition"` (any JSON string ending in `)definition`), instead of emitting a
literal that ends early. It also fails when `<stem>` does not match
`[a-z][a-z0-9_]*`, because the stem names the constant. A file whose stem has no
`LEMON_BACKENDS` entry is still embedded, but nothing registers it.

MSVC rejects a string literal longer than 16,380 bytes before adjacent literals
are concatenated (error C2026; MSVC 14.51 lifts the limit), and the schema alone
is over 33,000 bytes. `cmake/CxxStringLiterals.cmake` therefore writes each
constant as adjacent raw string literals of at most 8,000 bytes, half the limit,
which the compiler concatenates back into the file's bytes. It splits after the
last line break that fits in the budget. A line longer than the budget is split
inside the line, never inside a UTF-8 sequence, because the generated header must
stay valid UTF-8 for MSVC, and never between a carriage return and its line feed,
because compilers fold CRLF inside a raw string to LF but treat a lone CR
differently. The configure step fails, naming the file, the constant and the byte
offset, when such a line is not valid UTF-8, and, naming the length, when any
emitted literal would exceed the budget. `BackendDefinitionResourcesTest` compares
every embedded constant with its source file byte for byte and checks that every
generated header is valid UTF-8 with no string literal over the budget.

A new built-in configured engine needs:

- its definition, `src/cpp/resources/backends/<stem>.json`;
- its `"<recipe>|<stem>"` entry in `LEMON_BACKENDS` in `CMakeLists.txt`, the
  explicit registration that compiles its bridge, generates its descriptor and
  adds it to the registries;
- for a schema-v1 definition, its registration bridge,
  `src/cpp/server/backends/<stem>/<stem>_server.cpp`, which validates
  `k_<stem>_definition`, and
  `src/cpp/include/lemon/backends/<stem>/<stem>_server.h`, which declares
  `configured_entry()`, `create()`, `spec()`, `ops()` and the `capabilities()`
  literal;
- for a schema-v2 definition, its fixed builtin execution policy and, for a
  container leaf, its sealed execution owner;
- its version pins in `src/cpp/resources/backend_versions.json` when it downloads
  a binary or image, and its models in `src/cpp/resources/server_models.json`.

A schema-v1 engine needs no other CMake or template edit: its embedded definition
and its descriptor follow from the file and the `LEMON_BACKENDS` entry. An external
definition in `backends.d` needs no rebuild at all.

`src/cpp/server/backends/<stem>/<stem>_server.cpp` is only the registration
bridge. It validates the embedded definition once, builds the
`ConfiguredBackendEntry` and exposes it through `configured_entry()`, `create()`,
`spec()` and `ops()`. The bridge also attaches the compiled compatibility that
external definitions can never request:

| Recipe | Attachment | Effect |
| --- | --- | --- |
| `acestep`, `openmoss`, `sd-cpp`, `thenoise`, `thinksound`, `whispercpp` | `TrustedCompatibility::LegacyNonChatSse` | Keeps the legacy-forwarding streaming bindings for chat completion, completion and responses next to the definition's operations, and forwards other streaming endpoints unchanged. |
| `cloud` | `TrustedCompatibility::LegacyResponsesSse` | Adds a legacy-forwarding streaming binding for responses. |
| `flm` | `TrustedCompatibility::LegacyFlmResponsesSse` | Adds a legacy-forwarding streaming binding for responses for every model mode except transcription and embedding. Rejects embeddings for transcription models, transcription for other models, and streaming chat completion, completion and responses for transcription and embedding models. |
| `loom` | `TrustedCompatibility::LegacyCompletionAndResponsesSse` | Adds legacy-forwarding streaming bindings for completion and responses. |
| `ryzenai-llm` | `BuiltinLaunchCompatibility{{}, false, load_log}` | Its load log keeps the loading line, the resolved executable, the model path and the quoted command at DEBUG, with no INFO lines. |
| `kokoro` | `TrustedCompatibility::LegacyNonChatSse` and `BuiltinLaunchCompatibility{{}, false, load_log}` | Keeps the legacy-forwarding chat streams next to speech. Its load log keeps the loading line and logs the port once it is allocated and the POSIX loader path once the environment is resolved, at INFO. |
| `moonshine` | `TrustedCompatibility::LegacyNonChatSse` and `BuiltinLaunchCompatibility{DEVICE_CPU, false, load_log}` | Keeps the legacy-forwarding chat streams, sets the CPU device before installation, and logs the per-model settings, model, executable and both ports at INFO and the custom arguments at DEBUG. |
| `onnxruntime` | `TrustedCompatibility::LegacyNonChatSse` and `BuiltinLaunchCompatibility{DEVICE_CPU, false, load_log}` | Keeps the legacy-forwarding chat streams, sets the CPU device before installation, and logs the per-model settings, the servable directory and the executable at INFO. |
| `trellis` | `TrustedCompatibility::LegacyNonChatSse` and `BuiltinLaunchCompatibility{{}, false, load_log}` | Keeps the legacy-forwarding chat streams; its load log adds the DEBUG custom-argument line before the INFO startup line. |

`vllm` and `strata` attach nothing.

A `BuiltinLoadLog` replaces `ConfiguredServer`'s generic INFO `Loading model:` and
`Starting <program> on port <port>` lines with the engine's own messages; its
`prepared` hook runs after each `prepare_order` phase, so diagnostics emitted
before a failing phase still appear. The subprocess log level itself comes from
the definition's `log_level_policy` (`debug_flag` for RyzenAI, `passthrough`
otherwise), not from the attachment.

Each definition is also the single source of the engine's `BackendDescriptor`:
the recipe, option, CLI flag and support data linked into both `lemonade` and
`lemond`. For a schema-v2 definition, the generated
`backend_descriptors_generated.h` builds the descriptor from the resolved builtin
source with `descriptor_from_declaration()`. For a schema-v1 definition,
`cmake/BackendDescriptorFromDefinition.cmake` writes
`lemon::backends::<stem>::descriptor` from the `metadata` block at configure time
with CMake's own `string(JSON)`, so these engines have no `<stem>.h`. A
`LEMON_BACKENDS` stem without a definition file would instead include a
hand-written `include/lemon/backends/<stem>/<stem>.h`. Rows for the recipe in
`src/cpp/server/backends/backend_about.json` attach each backend's description,
author, publisher, license and project URL. The v1 generator emits every descriptor
field, including each support row's OS set, devices, summary and architecture
gates and each option's JSON default; `metadata.config_extra` and option defaults
keep their JSON values, emitted as `nlohmann::json::parse()` of raw string
literals split the same way as the embedded definitions. Any other string literal
it would emit over the 8,000-byte budget, such as an option's help text, fails
the configure step. It maps `default_device`, `slot_policy`, `version_policy`,
`tier` and `format` by explicit tables and fails the configure step, naming the
file and JSON pointer, on an unknown value, an unknown key, a wrong type or a
missing required field, instead of defaulting it. `server_name`, `log_category`
and `log_level_policy` are server-only and never reach the descriptor. A per-OS
`binary` object becomes `#ifdef _WIN32` / `__APPLE__` / Linux branches, matching
`native_platform()`. The objects are `inline const`, so the descriptor registry,
the factory registry and the capability registry share one object per engine and
the pointers callers cache stay valid for the process. Each engine's oracle test
compares every field of the descriptor `ConfiguredBackendEntry` builds from the
same JSON at runtime with the generated one, `descriptor_for("<recipe>")`, through
the shared `descriptor()` helper in `test/cpp/configured_fixture.h`, so the two
mappings cannot drift.

`capabilities()` in `<stem>_server.h` is a literal (for example `CAP_TTS` for
Kokoro, `CAP_TRANSCRIPTION | CAP_STREAMING_TRANSCRIPTION` for Moonshine, `0` for
RyzenAI) because the header-only mode contract test cannot read a definition, and
every engine shares the single `ConfiguredServer` type, which inherits every
capability interface a definition can bind (embeddings, reranking, classification,
transcription, streaming transcription, speech, audio generation, 3D generation,
slots and tokenize) whether or not its definition binds it, so a mask derived
from the type would claim all of them for every engine. Dispatch reads only the
operation bindings. `ConfiguredRegistrationTest`
fails if a literal disagrees with the definition's implemented operation bindings
inside the recipe's declared deployment modes. A schema-v2 registration has no
literal: its mask is `0`, except `llamacpp`, whose mask is
`CAP_EMBEDDINGS | CAP_RERANKING`, plus `CAP_CLASSIFICATION` when its
`supported_modes` list `classification`; the `halobox` and `nathanw` selectors use
`CAP_EMBEDDINGS | CAP_RERANKING`. HRX binds llama-server's embeddings, reranking,
slots and tokenize endpoints for every model mode but declares only `chat`, so its
mask stays `0`.

The CPU oracle tests (`test_thinksound_oracle`,
`test_ryzenai_oracle`, `test_hrx_oracle`, `test_kokoro_oracle`, `test_moonshine_oracle`,
`test_onnxruntime_oracle`, `test_trellis_oracle`,
`test_configured_execution`,
`test_configured_llm_execution`) drive the registered entries through fake
effects, fake processes and loopback HTTP fixtures, against hand-authored
expectations for argv, environment order, readiness, error envelopes,
operation bindings and install assets.

## Installed hooks

A hook is compiled behavior that a built-in definition selects by ID. The
validator, which the CLI also links, accepts only the IDs and stages listed in
`installed_hook_manifest()`; `installed_backend_hooks()` binds the same IDs to
typed functions in `lemond`, and `BackendDefinitionTest` fails if the two lists
differ. Every installed hook takes empty `params`. The feature manifest lists
them, so installing a hook changes the catalog's feature-manifest ID.

Hooks reach engine-specific compiled behavior (file reads, directory scans,
multipart and TCP clients, a rerun of the backend executable), so only a
definition embedded at build time can select one. `BackendDefinitionStore::validate`
rejects every hook selection in an external definition before it looks up the
ID: `hooks.launch`, `hooks.start_failure`, an artifact `hook`, an operation
`handler`, and each `request.hooks` and `response.hooks` entry. The diagnostic
has code `reserved_hook`, message `Compiled hooks are reserved for built-in
definitions`, and the selection's `/id` pointer, whether or not the ID is
installed. An install hook and the other `hooks` stages have no implementation
and fail with `unknown_hook` for every origin. Startup discovery in `backends.d`,
`POST backends/validate` and `lemonade backends validate --offline` share this
validator. The feature manifest records the rule as `"hook_origins":
["builtin"]`.

| ID | Stage | Selected by | Effect |
| --- | --- | --- | --- |
| `llamacpp.gguf` | `artifacts` | an artifact with `"strategy": "hook"` (role `main` only) | Delegates metadata probing, checkpoint resolution, import lookup and checkpoint validation to llama.cpp's GGUF rules. |
| `llamacpp.max_tokens_alias` | `request` | `operations[].request.hooks` | Copies `max_completion_tokens` to an absent `max_tokens`. |
| `llamacpp.tool_schema_limits` | `request` | `operations[].request.hooks` | Removes tool-schema string and array bounds that llama.cpp's grammar cannot repeat. |
| `llamacpp.client_model` | `response` | `operations[].response.hooks` (JSON transports only) | Replaces an echoed `model` with the request's model, or the loaded model name, so responses do not leak the local GGUF path (and user name) llama-server was launched with. |
| `kokoro.voice_index` | `launch` | `hooks.launch` with a `hook` phase in `prepare_order` | Logs and reads the resolved `index.json` and exposes it as `/launch/hook`; argv joins its `model` and `voices` entries with `path_join`. |
| `moonshine.model_arch` | `launch` | `hooks.launch` | Returns the registry's `moonshine_arch` extra, else 2, 4 or 5 from the checkpoint name (`tiny`, `small`, otherwise). |
| `moonshine.transcription` | `operation` (`transcription`) | `operations[].handler` | Posts the audio as multipart to `/inference` on the backend port, with no total time limit and cancelled with the client request, and maps its errors to the transcription error envelope. |
| `onnxruntime.model_directory` | `artifacts` | an artifact with `"strategy": "hook"` | Resolves the single complete model directory (`model.onnx`, `tokenizer.json`, `config.json`) inside the active snapshot, or inside a whole import; an ambiguous import logs a warning and resolves to nothing. |
| `onnxruntime.servable_directory` | `launch` | `hooks.launch` | Rejects a missing or ambiguous layout under the resolved path at load and returns the servable directory. |
| `onnxruntime.classify` | `operation` (`classification`) | `operations[].handler` | Sends `text` (or `input`) and an optional `top_k` to `/classify` with a 120-second timeout; a request without either string gets a 400 envelope. |
| `onnxruntime.startup_error` | `start_failure` | `hooks.start_failure` | Reruns the refused executable for at most 20 seconds and appends up to 400 bytes of its output, or its exit code and installed files, to the start error. |
| `trellis.mesh` | `sink_operation` (`model_3d_generation`) | `operations[].handler` | Decodes a base64 or data-URL image, rejects formats other than PNG, JPEG, BMP and GIF, posts it as multipart to `/generate` with the optional fields, and writes the mesh bytes or a JSON error to the sink. The upload has no total time limit and stops when the client request is cancelled or the sink stops accepting writes. A lost connection (or a dead backend) requests a watchdog reset and throws `BackendStreamRetryableReset`, so the router reloads the model and retries once. |

An operation hook replaces the transport for one buffered operation; the
manifest names the operation it serves. Hooks for media operations
(`model_3d_generation`, `text_to_speech`, `audio_generation`) use the
`sink_operation` stage and write to the response sink. Engine-specific hooks live
next to their bridge as `<stem>_hooks.cpp`.

Request hooks run in order after `remove` and `set`. A streaming operation with
request hooks forwards a body that is not JSON unchanged; otherwise it forwards
the re-serialized result.

Other launch primitives used by built-ins:

- A `custom_args` phase in `prepare_order` validates the custom arguments at that
  point instead of after the last phase.
- A `hook` phase in `prepare_order` runs the definition's `hooks.launch` hook and
  stores its result under `/launch/hook`. A launch hook may log and may fail the
  load.
- `prepare_order` may contain a separate `install` phase for a managed program.
  It must follow `backend` and precede both `program` and `ports`; the `program`
  phase then only looks up the installed executable. Without it, `program` must
  precede `ports`.
- `launch.requires` rejects other operating systems or machine architectures
  with its literal `error` before any logging or installation.
- `custom_args.defaults` appends arguments, as llama.cpp's runtime defaults do,
  unless the user's arguments already name the flag or one of its aliases.
- A flag argv record's `emit` places it before (default) or after the custom
  arguments, only reserves its spellings (`never`), or drops it when the custom
  arguments name the flag or an alias (`unless_custom_args`).
- On the `cuda` backend, a device option naming NVIDIA GPU UUIDs (`GPU-...`) is
  resolved against the detected GPUs and the installed CUDA asset: the child gets
  `CUDA_VISIBLE_DEVICES` with those UUIDs and `/launch/device` holds the renumbered
  `CUDA0,CUDA1,...` list that llama.cpp's `--device` expects.
- After a llama.cpp backend installation, an automatic `ctx_size` is resolved again
  from the installed build and current free memory, split per request when
  `parallel_requests` is set.
- An artifact with `"check": "nonempty"` accepts any nonempty resolved path
  without an existence probe.
- Install cases may select on `machine_arch`; a miss reports
  `install.errors.machine_arch`.
- Install expressions read the recipe's configuration section as
  `/install/config`, an empty object when `lemond` has no configuration.
  FastFlowLM prefixes its asset with `HRX_` when `flm.runtime` is `hrx`.
- JSON transports also serve `embeddings`, `reranking`, `tokenize`, `slots`
  (`GET`) and `slot_action`, whose path substitutes `{slot_id}` and `{action}`.
- `text_to_speech` uses the byte transport for buffered and streaming delivery.
  Both records must share one transport and request; each declares the formats
  of its delivery. A definition serves either speech or audio generation.
- `unsupported_messages` replaces the generic rejection text for buffered chat
  completion, completion and responses with a literal message; the envelope
  keeps `unsupported_operation` and `model_not_applicable`.
- `launch.backend.fixed` may name a backend per operating system.
- `launch.no_gpu_args` lists custom arguments that move a backend which
  `device_by_backend` maps to `gpu` onto the CPU device; it requires
  `device_by_backend` and `custom_args`.
- `"companion_placement": "same_directory"` on the main artifact makes
  `validate_load` refuse a model whose `metadata.optional_checkpoints` role
  resolves to an existing file outside the main checkpoint directory. Unresolved
  or missing companions are left to the download and load path.
- Ports use `standard` allocation (the server's port chooser), `probe` (the first
  free port from 8001 whose `span - 1` successors are also free, retried
  `attempts` times from the next candidate) or `offset` (an earlier probed port
  plus an offset inside its span).
- `streaming_transcription` binds a `realtime` transport with method `TCP` on any
  declared port; its address is `tcp://127.0.0.1:<port>` from the last load whose
  preparation succeeded, and empty before one has.
- `files_from: "variant_directory"` downloads every file under the variant's
  directory (case-insensitive); an empty selection raises `files_error`.
- Install cases may list `""` under `machine_arch` for an unrecognized host.
- `cache_resolution: "sentinel_file"` resolves to the first sentinel file itself,
  not its directory.
- Expressions `when` (a value only when its condition holds), `parent_path` and
  `path_join` (`std::filesystem` semantics; a non-string component raises the
  same JSON type error as converting it to a path).
- The `posix_executable_loader_path` environment preset prepends the executable
  directory to a nonempty inherited `LD_LIBRARY_PATH` on non-Windows hosts.
  `environment.order: "set_first"` places literal `set` entries before preset
  entries.
- `hooks.start_failure` runs when the process fails to become ready and the
  load was not cancelled; its text is appended to the start error after `: `.
- A built-in load log's `prepared` hook also runs once the environment is
  resolved, with the phase name `environment` and the entries in
  `/launch/environment`.
- A transport `timeout` of `"global"` selects Lemonade's default for the
  operation: no total limit for inference (the inference idle guard and client
  cancellation still apply), and the automatic control-plane deadline for
  `slots`, `slot_action` and `tokenize`. Integer seconds stay a fixed limit.

## Loaded model metadata

`launch.loaded_metadata` reads optional facts from the server once it is ready,
in a fixed order: context, then parallel, then reasoning. Each record names a
closed `source`, and may limit itself with `model_types` (the canonical model
types `context_floor` uses) and `exclude_labels`. Every load first resets the
three values, so a skipped record reports nothing.

| Record | Source | Reads | Result |
| --- | --- | --- | --- |
| `context` | `llamacpp_props` | `GET /props` | `default_generation_settings.n_ctx` |
| `context` | `models_context_length`, `models_max_model_len` | `GET /v1/models` | `context_length` or `max_model_len` of the entry whose `id` is the model name |
| `parallel` | `llamacpp_slots` | `GET /slots` | slots and their smallest context; the KV layout comes from the launch arguments |
| `parallel` | `gufo_props` | `GET /props` | `total_slots`, else `--sessions` from the launch arguments |
| `parallel` | `vllm` | nothing | `--max-num-seqs` from the launch arguments; a paged pool that queues |
| `reasoning` | `llamacpp_props` | `GET /props` | `chat_template_caps.reasoning_effort_levels`, with `none` added |
| `reasoning` | `models` | `GET /v1/models` | `supported_reasoning_levels` of the model's entry |

The context and parallel reads use a 5-second timeout and the reasoning read a
2-second timeout with a 2 MiB body limit. A missing, failed or malformed answer
leaves the value unknown and never fails the load. The context capacity feeds the
chat context telemetry, the parallel record feeds `parallel` in `/health`, and the
reasoning levels feed the thinking-effort control.

A `parallel` record with source `llamacpp_slots` or `gufo_props` may set
`"verify": true`. When the `parallel_requests` option asks for one or more
requests, the load then stops the server and fails if the backend did not start
them. llama.cpp fails with `ConfigurationException` when the slot count differs
and with a runtime error when a slot holds fewer tokens than the per-request
context (`/launch/hook/context_size`, else `ctx_size`); gufo fails with
`ConfigurationException` when `total_slots` differs.

A `reasoning` record with source `models` may name `"fallback": "gufo_formatters"`,
which, when `/v1/models` has no level list for the model, derives the levels from
the GGUF architecture and chat template the way Gufo's compiled formatters do.
Only built-in definitions can select it; an external v2 definition fails
compilation with `unsupported_execution_feature`. The other sources are open to
external definitions: they only read the started server over loopback.

| Definition | Records |
| --- | --- |
| `llamacpp`, `halobox`, `nathanw` | context and verified parallel (`llamacpp_props`, `llamacpp_slots`) for `llm` and `classification` models without the `systemone` label; reasoning (`llamacpp_props`) for `llm` models |
| `hrx` | context (`llamacpp_props`) only, replacing the inherited record |
| `gufo` | context (`models_context_length`), verified parallel (`gufo_props`), reasoning (`models` with `gufo_formatters`) |
| `vllm` | context (`models_max_model_len`), parallel (`vllm`) for `llm` models |

The record is execution data, not presentation: it is part of the source and
policy digests, so adding or changing one re-pins the built-in v2 leaves. It is
not part of a container leaf's sealed execution owner.

Loom declares no record. Its `loom` launch profile reads the same facts once the
bundle is ready: the context is the selected preset's `context_capacity`,
replaced by the served model's `context_length` from `/v1/models` when that is
known; the reasoning levels are the served model's `supported_reasoning_levels`;
and the parallel report describes the elastic pool `parallel_requests` deployed.

## Metadata and validation API

All endpoints below exist under `/api/v0/`, `/api/v1/`, `/v0/` and `/v1/` and use
normal API-key authentication.

`GET backends/schema` returns schema/control/definition versions, SHA-256 catalog
and feature-manifest IDs, and ordered public recipe metadata. `?recipe=ID` returns
one exact recipe in the same envelope. Empty/repeated filters return 400; unknown
recipes return 404 with code `unknown_recipe`. Responses use a private, no-cache
ETag, checked after authentication.

The export includes option contracts, static support metadata, and known
operation descriptions. `operations_complete:false` means `operations` may be
missing entries. It does not mean unsupported.
Executable paths, argv, environment, install configuration, expressions, raw
definitions, current settings and credentials are excluded.

`POST backends/validate` accepts original definition bytes. It checks the server's
installed feature set, binding preparation and catalog collisions without writing,
installing, launching or publishing anything. A matching external ID **and**
recipe can be substituted in a private candidate; built-ins cannot. Success is
200 with `valid:true`; invalid input is 400 with ordered diagnostics; input over
1 MiB is 413. Validation does not promise executable/model availability.

Definition hashes cover canonical source JSON before validator defaults. Object
key order and whitespace do not affect them; array order and source values do.
Catalog hashes also cover ordered identities, origins, how each built-in is
registered, and the installed feature manifest, and exclude ports, paths and
credentials.

The docs generator uses separate temporary cache/config directories and
`--builtin-backends-only`, which skips external directory discovery entirely.
Generated committed artifacts remain built-in-only.

## CLI

`lemonade backends schema [RECIPE]` prints the connected server's complete JSON
metadata response. `lemonade backends validate FILE` submits the original bounded
file bytes to that server. It does not first reject definitions using the client's
older embedded schema. Add `--offline` for provisional embedded-schema validation
without discovery or network access; the warning explains that connected-server
catalog collisions and executable bindings have not been validated.

Existing named flags remain supported. `load`, `run`, and `launch` also accept
repeatable `--option KEY=JSON_VALUE`, for example:

```sh
lemonade load MyModel --option 'example_batch=4' --option 'example_label="a=b"'
lemonade run MyModel --option 'example_enabled=false' --chat-cli
lemonade launch claude --model MyModel --option 'example_batch=4'
```

Each assignment splits at its first `=` and parses the entire remainder as one
finite, non-overflowing JSON value. Keys are exact, with no trimming. Duplicate
generic keys or collisions with explicitly supplied named flags (including
negated aliases and `--pinned`) are errors; unprovided defaults do not collide.
Generic values merge into raw outgoing JSON after named processing, without a
client-local recipe allowlist.

Generic options resolve the model's recipe and its option contract from the
selected server before any pull, load, browser opening, background load or agent
launch. Generic launch selection without an explicit model lists registered
models, avoiding a recipe-import side effect before preflight. Named-only flows
keep their existing selection and requests, with no mandatory schema request.
There is no persistent schema cache or dependency on client-local definitions.

New local option/definition validation errors exit 2. Successful schema/validation
commands exit 0; transport, authentication, missing schema support, unknown recipe
and incompatible protocol responses exit 1. Existing CLI11 and named-command
error behavior is retained. An old or unreachable server never becomes an offline
success; offline validation must be requested explicitly.

## Shared renderer configuration

The desktop and web app share one renderer under `src/app/src`. Its backend
catalog client (`features/backends/backendCatalog.ts`) reads the selected
server's `backends/schema` response, revalidates it with `If-None-Match`, and
publishes the result through `features/backends/catalogState.ts`. Schema, control
and definition versions must all be 1; any other version, a malformed contract,
an unknown control, an incompatible control/type pair or an unsafe numeric value
disables external submission with an explanation. Authentication failure, an
unreachable server and a missing schema endpoint are distinct states. On a server
without the schema endpoint the Configuration tab keeps the options it derives
from `/system-info` and shows a legacy-options notice.

External recipe rows also export `backend_option`: the exact option-driven launch
selector name, or null for a fixed backend. This additive v1 field exposes no
executable, arguments, environment or installation records. Older compatible
responses may identify a selector with one unambiguous `supported_backends` UI
hint. The renderer resolves a recipe's backend option in this order: the schema
selector, the `BACKEND`-typed option in `/system-info`, and only then the
`<recipe>_backend` convention, which it accepts for a built-in schema row only
when that row lists the option and unconditionally only when the server has no
schema at all. For an external row without a selector the backend is left to the
server. Runtime choices and setup messages come from that server's
`/system-info`, including when the client is another OS.

Built-in recipes keep the Configuration tab's own widgets (context size, backend
and device selectors, backend arguments), and the schema row drives them: it
supplies label and help, an enum renders as a select, a declared range bounds a
numeric input, and an option the row describes with UI metadata takes its type
from the row. The draft is validated against the row (`builtinOptions.ts`) with
the rules `/models/{id}/options` applies, so an option of the wrong kind or a
fractional value for a whole-number option is listed under the form and **Save**
stays disabled. An option whose schema default is null is left to the server,
because the row cannot state its type.

Recipe display names, full and compact, come from the schema and `/system-info`
in every view (Models, Chat, Backends, Monitor) and follow catalog updates. The
renderer's own name tables only label a recipe the connected server does not
name, which is the case on a server without the schema endpoint before
`/system-info` has answered. Recipe and option names are open strings read with
own-property-safe lookups.

External recipes replace those fields with the schema form
(`components/SchemaModelOptions.tsx`, `components/SchemaRecipeOptions.tsx`). It
supports text, textarea, number, checkbox and typed select controls; a missing UI
hint derives the control from the declared type or enum. The form shows the
schema default, server default excluding saved overrides, effective value and
saved override separately. Numeric draft text is validated as a whole; partial
parses, nonfinite values, unsafe integers, fractional integers and range
violations cannot submit. Enum indices preserve JSON types. False, zero, empty
strings and minus one remain values unless that exact scalar is an unset
sentinel. Sentinels resolve before ordinary type/range/enum validation. A
compatible recipe with zero execution options has an explicit empty-options
message.

**Save** posts only edited API option keys to `/models/{id}/options`. Untouched
fields are omitted. **Use inherited value** previews the server default and sends
null when explicitly submitted, clearing a saved override on Save. **Validate**
posts the same keys with `dry_run`, which persists nothing. Loading a model whose
recipe is external (`features/backends/catalogLoad.ts`) checks the edited keys
against the schema, dry-runs them, resolves the backend from the fresh effective
values, installs it when `/system-info` reports it installable, pulls the model
when it is not downloaded, and then posts `/load` with `save_options:false`. Load
does not persist edits.

A built-in recipe takes the same steps before `/load` (`prepareBuiltinLoad`):
the options being loaded are dry-run, the backend is resolved from the effective
values and installed when installable, and a model that is not downloaded is
pulled. The dry run is advisory there, because `/load` and `/models/{id}/options`
do not validate alike: `/load` ignores keys it does not know, accepts `pinned`
and `save_options`, and does not refuse a fractional value for a whole-number
option, all of which the options route rejects. The preflight therefore sends
only the keys the schema row lists, and when the dry run is refused or
unavailable the load goes ahead and the server validates it. The only cases that
stop a built-in load in the client are a backend that `/system-info` reports as
unsupported, a failed install or pull, and a connection change.

The add-model panel offers every external recipe of the catalog under the
capabilities its `supported_modes` declare, next to the recipes `/system-info`
reports. For an external recipe the panel asks for the main checkpoint plus one
field per role in the row's `required_checkpoints`, and refuses to save while a
declared role is empty; the built-in projector and image-encoder fields are not
shown. The server registers a definition that omits a declared role and refuses
it at load with that artifact's `missing_error`, so the panel's check is the only
one made before saving.

Catalog state stays in memory and is keyed by effective API URL, opaque
authentication generation and catalog ID. Raw API keys are absent from those
identities and error messages. Every JSON request of the API client (health,
model list, options, load, unload, statistics) captures a connection snapshot and
its answer is discarded when the URL or key changed while it was in flight; the
catalog, option and load flows additionally refuse to send a later step to
another server. A streaming chat completion stops at the first chunk read after
the change and reports the change as its error. A refresh interrupted this way
asks the new server instead of reporting a disconnect. A connection change clears
the cached schema, ETag, server recipe names and `/system-info` snapshot. The
model list and health snapshot of the previous server stay on screen until the
refresh that follows the change replaces them. Backend install and model pull
streams stop at the first chunk read after the change, report the change as
their error, and neither report completion nor poll the new server's download
list for the old job. The log and realtime transcription WebSockets are closed
when the connection changes, drop messages that arrive afterwards, and do not
fall back to a legacy port of another server. Generated audio, speech and 3D
files that arrive after the change are discarded before an object URL is made.
The Inspect span socket keeps its own socket identity check, the MCP panel's
probe requests and the body-less job and cloud-key mutations are not bound to a
snapshot.

The catalog is revalidated when the app connects, when the connection changes,
whenever `/system-info` is refreshed (which includes window focus and backend
installs) and on each Save or Validate. A changed catalog refreshes untouched
values and revalidates retained dirty edits by exact key. Removed edits stay
visible until discarded. The submission discovering a changed catalog stops for
review before mutation. Invalid retained edits must be corrected before another
submission.

Frontend checks use Node/CJS with the existing TypeScript transpiler and
`react-dom/server`; no browser testing package or runtime dependency is required.
`test/app/backendCatalog.test.cjs`, `recipeForm.test.cjs` and
`schemaRecipeOptions.test.cjs` cover the client, the form model and the form
markup, and `npm run test:runtime` in `src/app` runs them through
`tests/backend-catalog.runtime.cjs`. Run `npm run typecheck` separately from the
web bundle: its loader uses `transpileOnly`.
