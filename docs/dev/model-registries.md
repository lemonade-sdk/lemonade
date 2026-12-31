# Remote Model Registries

Lemonade supports Hugging Face and ModelScope as remote model registries. This document records the implementation contract so later providers can be added without reintroducing provider-specific assumptions.

## Source identity

Remote provenance is stored separately from local origin:

- `ModelInfo::source` describes a local origin such as <!-- BEGIN GENERATED: local-origin-tokens -->`local_upload`, `local_path` or `extra_models_dir`<!-- END GENERATED: local-origin-tokens -->.
- `ModelInfo::registry_source` identifies the remote registry: <!-- BEGIN GENERATED: remote-registry-tokens -->`huggingface` or `modelscope`<!-- END GENERATED: remote-registry-tokens -->.
- The public registration field is `source`. For a remote model it is canonicalized and persisted as the registry name. `registry_source` is also accepted in exported/internal records.

- `POST /pull` accepts <!-- BEGIN GENERATED: pull-source-values -->`huggingface`, `modelscope`, `local_upload`, `local_path` or `extra_models_dir`<!-- END GENERATED: pull-source-values --> for its `source` field.

Hugging Face is the shipped default for backward compatibility, but the effective default for source-less pulls is the `default_model_source` config key (see [Default source policy](#default-source-policy) below). A model and all of its checkpoints have one registry source. Collection components inherit the collection source unless an inline component definition explicitly declares another source.

## Registry descriptors

Every row below is a descriptor field; `GET /internal/model-sources` serves them and
`docs/tools/gen_model_source_boilerplate.py` writes these regions.

<!-- BEGIN GENERATED: model-registries -->
| Registry | Endpoint | Schemes | Environment | Cache prefix | Revision semantics | Staleness basis | Search |
| --- | --- | --- | --- | --- | --- | --- | --- |
| `huggingface` | `https://huggingface.co` | `hf://` | `HF_TOKEN` and `HF_ENDPOINT` | `models--` | branch, tag or commit SHA | the commit SHA the API reports for the revision | yes |
| `modelscope` | its own API | `ms://` | `MODELSCOPE_API_TOKEN`, `MODELSCOPE_ACCESS_TOKEN` and `MODELSCOPE_ENDPOINT` | `modelscope--models--` | branch, tag or commit SHA | a content hash over the resolved file tree | yes |
<!-- END GENERATED: model-registries -->

<!-- BEGIN GENERATED: model-registries-notes -->
**Hugging Face**

The default remote registry: GGUF repositories over HTTPS.

- A token-gated repository needs `HF_TOKEN`.
- `HF_ENDPOINT` moves the API to a mirror or gateway; the cache layout does not change.
- URL form: `https://huggingface.co/{repo}`
- Default revision: `main`.

**ModelScope**

A second remote registry, reached through the provider's own file API.

- A token needs `MODELSCOPE_API_TOKEN`, or `MODELSCOPE_ACCESS_TOKEN`.
- `MODELSCOPE_ENDPOINT` moves the API to a mirror; the default is `https://modelscope.cn`.
- The download endpoint is the provider API, so no separate file host is configured.
- URL form: `https://modelscope.cn/models/{repo}`
- Default revision: `master`.
<!-- END GENERATED: model-registries-notes -->

## Default source policy

The server's `default_model_source` setting accepts `huggingface` (the shipped default), `modelscope`, or `auto`. While online, lemond probes both configured registry APIs in parallel at startup with `auto` and when switching the policy to `auto`. Returning from offline mode also runs a check if `auto` is active. Lemonade prefers Hugging Face and selects ModelScope when only its probe succeeds. When both probes fail, the source remains unknown. Requests waiting on that check return an error, and the next source-less pull starts a fresh check. Concurrent source-less requests share the check in progress. Normal pull validation still checks for the requested files at the selected registry.

The default applies when a pull leaves the registry unspecified. Explicit `--source`, `source`/`registry_source` fields, provider URLs, and model definitions that name a registry retain their precedence. New custom models record the concrete registry for downloads, cache layout, and later refreshes. `GET /pull/variants` echoes the resolved `source` so the CLI can use it for the download.

FLM is self-managed and does not persist per-model registry provenance. Each FLM pull or upgrade therefore resolves against the current `default_model_source`, unless that request supplies an explicit source. FLM discovery remains source-independent: Lemonade trusts the installed backend's `flm list --json` output without passing a registry selector.

Provider URL detection is shared code (`detect_registry_url`) applied server-side in `apply_default_pull_source`, not only in the CLI. A provider URL is authoritative for its registry: every registry-backed checkpoint in the body (primary and secondary entries such as `mmproj`, `vae`, or `text_encoder`) is normalized to `owner/repo`, and the whole model must resolve to a single registry. The primary checkpoint follows the same precedence as model registration — `checkpoints.main` when a `checkpoints` object is present, otherwise `checkpoint`. A `source`/`registry_source` that conflicts with a checkpoint's provider URL, or checkpoints that disagree on the registry, are rejected with `400`, matching the CLI.

## Registry interface

`ModelRegistry` normalizes provider behavior into:

- repository file-tree discovery;
- a stable local snapshot identifier;
- provider-specific file download URLs;
- provider-specific authentication headers.

Variant discovery and the main download engine consume this normalized representation. `download_from_manifest()` remains provider-independent.

## Cache contract

Both providers use the configured `models_dir` and the same runtime structure:

```text
<repo-cache>/
  refs/main
  snapshots/<snapshot-id>/...
  .lemonade_registry.json
```

`.lemonade_registry.json` also remembers which files passed their digest check, under `verified_files`. A later pull skips the check while a file's path, size, timestamp and expected digest are unchanged, and reads the file again otherwise. A Loom bundle has no registry provenance, so its entries are in `.lemonade_verified.json` beside `refs/`. Deleting either file only costs one full check.

`<snapshot-id>` is one path component and nothing more: no separator, no drive specifier, not `.` or `..`, no control character, at most 255 bytes. `utils::is_safe_path_component()` is the single gate, applied where a snapshot id arrives from a registry document, where `refs/main` is read back, before either is written, and again when a pull plans its download — a refused id throws there, so nothing is created and nothing is fetched into nowhere. `HF_ENDPOINT` points the client at a mirror or gateway and that is a supported configuration, so the identifier comes from a host the operator chose and the local code does not control.

A name inside a snapshot is held to the same rule component by component (`utils::is_safe_relative_path()`). The staged `<name>.partial` is opened for writing, so a plan whose staged file is already a symlink is refused before a byte moves: writing through the link would put the download wherever the link points. A final name that is a symlink is refused only when it resolves outside its own repository directory. `snapshots/<snapshot-id>/<name> -> ../../blobs/<oid>` is how `hf download` fills the shared Hugging Face cache, and a plan that finds the bytes already there writes nothing; the rename that ends a real download replaces the link and leaves the blob where the shared cache keeps it.

Repository directory names are provider-qualified:

- Hugging Face: `models--org--repo`
- ModelScope: `modelscope--models--org--repo`

This prevents collisions while allowing existing snapshot resolution, deletion, and cache cleanup code to stay shared.

Hugging Face uses the immutable commit SHA returned by the Hub. ModelScope normally downloads a mutable branch/tag such as `master`; Lemonade therefore derives `snapshot-id` from the normalized file tree. The fingerprint changes when paths, sizes, or available hashes change, allowing update checks to work without pretending that the branch name is immutable. A branch can still move while a download is in progress because ModelScope does not provide the same commit-pinned download contract as Hugging Face.

## Authentication and endpoints

- Hugging Face: `HF_TOKEN`, optional `HF_ENDPOINT`
- ModelScope: `MODELSCOPE_API_TOKEN` (or compatibility alias `MODELSCOPE_ACCESS_TOKEN`), optional `MODELSCOPE_ENDPOINT`

ModelScope requests send both Bearer authorization and the `m_session_id` cookie used by its legacy model endpoints.

## v1 product scope

The CLI and API support repository IDs, variants, and ModelScope model URLs. The desktop manual-registration form exposes a source selector and source-aware model links. The desktop marketplace search remains Hugging Face-only in v1; server-side multi-registry search can be introduced later without changing persisted model records or cache semantics.
