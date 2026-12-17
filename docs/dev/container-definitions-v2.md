# Container declarations and execution in v2

V2 resolves, authorizes, compiles and executes built-in container leaves. The
built-in container leaves are `gufo`, `rocmfpx`, `halogen`, `ds4_rocm` (recipe
`ds4`), and `halobox` and `nathanw`, which are container selectors for the
`llamacpp` recipe. Execution requires a loader-owned sealed execution owner,
independently of all hook grants; each leaf's owner is compiled into `lemond`.
External definitions cannot declare or inherit container records: authorization
rejects them with `container_execution_unavailable`, including descendants that
remove every hook. V1 has no container fields. Container cases run only on
Linux.

[`rocmfpx.json`](../../src/cpp/resources/backends/rocmfpx.json) is a complete
container definition. It runs the image command `llama-server` with a required
GGUF artifact and optional projector and draft artifacts. The declaration uses
this shape inside the v2 envelope's `merge`:

```json
{
  "kind": "container",
  "containers": {
    "rocm": {
      "repository": "docker.io/kyuz0/amd-strix-halo-toolboxes",
      "pin": {"source": "backend_versions", "recipe": "rocmfpx", "backend": "rocm"},
      "devices": ["/dev/dri", "/dev/kfd"],
      "cap_add": [],
      "policy": "lemonade-isolated-v1",
      "network": "private_internal",
      "teardown": "stop_remove_reap",
      "stop_grace_seconds": 10
    }
  },
  "install": {"strategy": "oci"},
  "launch": {
    "execution": {"cases": [
      {"id": "rocm-container", "backends": ["rocm"], "kind": "container",
       "container": "rocm", "program": {"source": "image_command", "name": "llama-server"}}
    ]},
    "mounts": [
      {"id": "main", "artifact": "main", "expand": "gguf_shards",
       "destination": "/mnt/models", "layout": "basename_numbered"}
    ],
    "address": {"source": "process_start"}
  }
}
```

This excerpt omits the ordinary metadata, artifacts, arguments, environment,
readiness, watchdog and operation records, and the optional mounts.
[`gufo.json`](../../src/cpp/resources/backends/gufo.json) is a `local` declaration
that pairs a Linux container case with a Windows native case under `by_execution`.

## Closed records

| Record | Domain and constraints |
|---|---|
| `kind` | Exactly `local` or `container`; v2 only |
| `containers` | At most 32 policies, keyed by backend identifier; every policy must be used |
| `ContainerPolicy.repository` | At most 256 characters; lowercase repository components beneath exactly `docker.io/kyuz0/`, `ghcr.io/peonist-ai/` or `ghcr.io/gufo-org/`; no `:tag`, digest, transport, port, credentials, whitespace or substitution |
| `ContainerPin` | Exactly `source: backend_versions`, identifier `recipe`, identifier `backend`; no tag, digest, fallback or inline default |
| `devices` | Unique subset of `/dev/dri`, `/dev/kfd`; at most two |
| `cap_add` | Unique subset of `SYS_PTRACE`; at most one |
| `user` | Optional `uid` and `gid`, each 1–4294967294; rootless Podman maps them with `--userns=keep-id` |
| `former_images` | Optional, at most 16 unique repositories under the same prefixes; an installed pin's digest is also looked up under each |
| `policy` | Exactly `lemonade-isolated-v1` |
| `network` | Exactly `private_internal` |
| `teardown` | Exactly `stop_remove_reap` |
| `stop_grace_seconds` | Integer constant `10` |
| `launch.execution.cases` | 1–32 records with stable `id`; 1–32 unique backend identifiers per case; optional `os` subset; backend sets cannot overlap |
| Native execution case | `kind: native`, existing managed or external-or-managed program record; no container reference |
| Container execution case | `kind: container`, container policy key, `ImageProgram`; every backend in the case equals its policy key |
| `ImageProgram` | Exactly `source: image_entrypoint` with no name, or `source: image_command` and a 1–128-character command basename containing ASCII letters, digits, `.`, `_`, `-`, starting with a letter or digit; no host lookup or path |
| `launch.mounts` | At most 64 records with stable `id`, an existing artifact identifier, `expand`, `destination`, optional `layout`, and optional existing boolean expression `when` |
| Mount expansion | Exactly `file`, `gguf_shards` or `directory_files` |
| Mount destination | Constant root `/mnt/models`; the runner derives final paths from authorized artifact handles and rejects collisions |
| `launch.address` | Exactly `source: process_start`; no host override |
| OCI install | Exactly `strategy: oci`; no native release cases, default versions or external binary fallback |
| Mixed install | Exactly `strategy: by_execution` and a `native` record using the native install vocabulary except `hook` |
| Readiness | Existing named port/path; container timeout is `global`, integer seconds 1–86400, or `{source: global, floor_seconds: 1..86400}`; path starts with `/`; watchdog uses the same port/path |

All records are closed. Existing source, depth, work, retained storage and
capped-diagnostic limits apply. Native install-case, execution-case and mount IDs participate in duplicate-ID
checking, provenance, ordered edits and immutable-identity rules. Policies use
their existing object keys as identities. Expressions retain the existing bounded
compiler and phase checks.

Built-in leaves also use records outside this table: `launch.diagnostics`,
`launch.pre_install_refusal`, the container case's `device_validation`
(`rocm` or `vulkan`, the backend whose device validation applies) and
`memory_plan`, and the top-level `model_contract`. The v2 schema lists their
domains. `pre_install_refusal: "container_hf_load_v1"` refuses, before
installation, a model whose `hf_load` extra asks llama-server to download its own
weights, because the container's private network cannot reach them.

A `container` declaration requires OCI installation, explicit container-only
cases, mounts and a process address. It cannot contain a top-level managed program
or a native execution case. A `local` declaration may describe mixed native and
container cases with `by_execution`. A top-level program and execution cases are
mutually exclusive. Container support rows require matching explicit cases. No
implicit native fallback is introduced. Container launch environment and working
directory use `inherit`, avoiding native loader-path and staging behavior.

A recipe declared by an embedded v2 definition without a registration fails at
the router with `Builtin backend recipe has no registration: <recipe>`; unknown recipes
instead fall back to llama.cpp.

## Pin and mount ownership

A definition names a version-file key, not an image version. The runner reads the
effective configured `backend_versions.json` value and validates its
`<tag>@sha256:<64 lowercase hex>` syntax, including administrative overrides.
`container_image` produces `repository@sha256:...` for installation and launch;
the tag remains update-channel metadata. There is no digest resolver or mutable
tag default. Missing version-file keys, path overrides, bare tags and malformed
digests reject before installation. The OCI installation path inspects or pulls
only the effective digest identity and honors offline and executable-fetch
restrictions. It never selects a managed binary or substitutes a host executable.

Mounts name the existing artifact inventory. No host path, volume syntax,
writable mode, arbitrary destination or recursive host traversal is accepted.
The artifact inventory resolves symlinks, preserves approved HF
snapshot/blob relationships and opens regular file handles. Container mounts use
that inventory to expand complete numbered shard sets or sorted directory files,
reject escaped sources and collisions, and rewrite artifact values to final
container paths before evaluating argument expressions. No arbitrary host-string
substring replacement occurs.
The confinement policy fixes read-only `:ro,z` access, capability drop,
no-new-privileges, default seccomp and labelled internal networking in trusted code.

A mount may specify `layout: "artifact_id"` or `layout: "basename_numbered"`.
Omitting the field selects `artifact_id`: `/mnt/models/<id>/<basename>`. The
numbered layout starts at `/mnt/models/<basename>` and assigns colliding names in
mount-record order to `/mnt/models/2/<basename>`, then `3`, and so on. Repeated
named source paths share the first destination. Both layouts retain the closed
`/mnt/models` root, authorized artifact inventory, expansion checks and read-only
mounts. The materialiser owns path construction, updates artifact references, and
records whole-value substitutions applied to final argv and environment values.
It does not replace substrings inside larger values.

## Authority and execution

`BackendDescriptor::containers` carries every policy field, including the pin
source, devices, capabilities, user, former images, network and teardown. The
compiled program keeps explicit execution cases and mount records alongside its
immutable normalized declaration. Compilation grants no execution authority.
External authorization rejects container records independently of hook selection
and checks each inherited layer. For built-in leaves, authorization retains the
execution owner separately from hook grants and commits its digest into the
authority identity; a declaration that does not match its owner fails with
`sealed_execution_owner_mismatch`. Binding and runner construction recheck its
sealed semantics. The owner covers process kind, backend selectors, repositories
and pin sources, entrypoint mode, devices, capabilities, artifact sources and
mount destinations, environment, address/network, confinement and teardown. Hook
removal never erases this owner.

The runner selects exactly one case for the chosen backend and host OS before
installation or program lookup. Missing or ambiguous cases and container cases
without their matching policies reject. Container plans hold `ContainerRunSpec`;
native plans use the native process path. `ConfiguredServer` always constructs
`ContainerProcess` for a container plan. Its optional fake-client seam supplies
only the attached engine client, never a substitute process kind. The v1 launch
planner rejects all container records because it carries no sealed execution
owner.

## GPU selection

Granting `/dev/kfd` also requires the platform's GPU-selection capability. The
runner obtains at most 256 typed KFD GPU nodes from `LaunchServices`, sorts their
numeric node identifiers, and chooses the HIP ordinal of the first architecture
accepted by `SystemInfo::backend_supports_arch(recipe, backend, arch)`. CPU nodes
are excluded before ordinal assignment. Production reads only the fixed Linux KFD
topology location; each properties file is bounded to 64 KiB and 1,024 records.
Missing, malformed, duplicate or oversized topology, unavailable support facts,
and no supported GPU reject before OCI installation. Without `/dev/kfd`, no
selection capability is queried. Hooks receive neither the topology nor the
support service.

Authored and hook environments cannot write `HIP_VISIBLE_DEVICES` (or any
other protected variable). The runner checks their combined assignments before
inserting the selected ordinal. There is no JSON selector, ordinal, environment
exception or hook grant for this capability. The selected recipe/backend and KFD
grant are covered by the loader-owned execution authority.

## Launch checks and model facts

`/model/speculative_mode` is a string fact. For `gufo`, `ConfiguredServer` derives
it before the load from the draft's GGUF architecture: `dflash` drafts run as
`dflash2`, `deepseek4-dspark` drafts as `dspark`, and a draft with the target's own
architecture as `mtp`; any other draft architecture fails the load. Without a draft,
a model labelled `mtp` in the registry runs `mtp` on the target's own MTP head, and
any other model runs without speculative decoding. Gufo models take the `mtp` label
only from the registry, never from GGUF metadata. Other callers of the runner may
supply the fact through the model's `gufo_speculative` extra; an absent, null or
non-string value becomes the empty string.
Typed prepare inputs/results also carry `speculative_mode`; the prepare hook
passes it through, exposed as `/launch/hook/speculative_mode`. These fields grant
no arbitrary model-extra access or process effects.

`launch.checks` contains at most 32 keyed records with `id`, `require` and `error`.
The runner evaluates these bounded expressions after preparation and before
container mount materialisation or OCI installation; a false `require` throws the
string-valued `error`. `gufo.json` uses one check to allow any mode when there is
no draft and to require `dflash2`, `mtp` or `dspark` when there is one, and selects
the corresponding `--dflash-model`, `--mtp-model` or `--dspark-model` flag with
ordinary conditional argv records. Its chat, completion and responses requests set
`model` to the loaded model name, because gufo answers 404 to any other name.
`parallel_requests` appends `--sessions` after `gufo_args`, and a `gufo_args` that
also sets `--sessions` is refused.

## Tests

`ContainerDefinitionV2Test` validates, admits and compiles
`test/fixtures/backend-v2/gufo.container.json` and rejects variants that break the
closed records. `ContainerExecutionTest` supplies
a test-only execution owner for that fixture and for
`gufo-format.container.json`, the fixture's version-file pin and a fake
`ContainerHost`. It covers catalog admission, compilation, binding, OCI
installation, inventory mounts, loopback readiness, request forwarding and
stop/remove/reap through `ConfiguredServer` and `ContainerProcess`, without
executing Podman or Docker. `ContainerProductionParity_<id>` binds each built-in
container definition with its production execution owner and compares it with
`test/fixtures/backend-v2/<id>.production-parity.json`. These CPU checks
establish no real container, model or GPU behavior.
