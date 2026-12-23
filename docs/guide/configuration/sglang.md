# SGLang Backend Options

Lemonade can run [SGLang](https://github.com/sgl-project/sglang) as an experimental, opt-in backend for local Hugging Face text models on an AMD Strix Halo iGPU. Lemonade starts SGLang's own server as a subprocess and proxies the OpenAI-compatible endpoints to it, as it does for vLLM.

> **Status: experimental.** Lemonade pins a published [lemonade-sdk/sglang-build](https://github.com/lemonade-sdk/sglang-build/releases) release for gfx1151, which `lemonade backends install sglang:rocm` installs. Another sglang-build output directory or workflow artifact can be installed as described in [Install from a wheel directory](#install-from-a-wheel-directory). Lemonade has tested this backend on one Strix Halo system only. One suggested built-in model uses it: [Qwen4-35B-A3B-W4A16-SGLang](#built-in-model).

## Available Backend

### ROCm
- **Platform**: Linux x86_64
- **Hardware**: AMD Strix Halo iGPU (gfx1151), one GPU per model
- **Environment**: an isolated Python environment that Lemonade builds with a pinned [uv](https://github.com/astral-sh/uv). The ROCm runtime comes from AMD's ROCm SDK wheels in that environment. No system ROCm, Docker, system Python, pip, local package build or separately started SGLang server is needed. The wheels need glibc 2.39 or newer, for example Ubuntu 24.04 or Fedora 40.

## Prerequisites

`sglang:rocm` needs the same kernel as the other ROCm backends on gfx1151: one that exports the CWSR sysfs properties. Without it, Lemonade refuses to install `sglang:rocm`; see [Kernel Update Required](https://lemonade-server.ai/gfx1151_linux.html).

## Install

```bash
lemonade backends install sglang:rocm
```

Lemonade refuses the install, before downloading anything, on another OS or CPU architecture, on a host without an available gfx1151 GPU or with an older glibc than the profile needs, and while no environment profile is available for the GPU. An install:

1. Downloads uv, checked against the SHA-256 pinned in `uv.json`, unless that uv is already there.
2. Creates a new environment in Lemonade's backend directory with the exact CPython version the profile names, provisioned by uv.
3. Installs every wheel of the profile with `--require-hashes --no-index --no-build --no-deps`: each wheel comes from its pinned URL and must match its SHA-256. Nothing is resolved from PyPI, and nothing is built from source.
4. Checks the result: `uv pip check`, then a probe that the installed SGLang, SGLang kernel, Torch and HIP versions, the C++ ABI and the GPU architecture match the profile, that no CUDA packages are installed, that `sgl_kernel.common_ops` imports, that `aiter` ships its import-time `module_aiter_core` prebuilt and imports, that `sglang.launch_server` imports and builds its argument parser, and that the [ROCm plugin](#rocm-plugin) has the profile's version and is registered with SGLang.
5. Activates the new environment only after these checks pass. A failed or cancelled install removes its own environment and keeps the previous one.

uv, its wheel cache and the CPython builds it provisions live in `bin/uv` in Lemonade's cache directory, made to be shared by Python-based backends; `sglang:rocm` is the only one that uses them so far. An environment hard-links the files of its wheels from that cache, so it takes little space beyond the cache, and a reinstall downloads nothing again. `lemonade backends uninstall sglang:rocm` removes the environments but keeps `bin/uv`, which can hold several GB; delete it to reclaim the space. The uninstall refuses, and removes nothing, while an install runs or a server, also one of another `lemond` sharing the cache directory, runs from one of the environments.

## Use

### In the app

1. Open **Backends**. On a gfx1151 system, **SGLang ROCm** shows **Action required** while no build is published; **Setup guide** opens this page. Once a profile is available, it shows **Install**, which runs the install described above with progress.
2. Open **Models**, select **Open custom models**, choose **Chat** as capability and **SGLang** as recipe, enter a Hugging Face checkpoint such as `Qwen/Qwen3-0.6B`, and save.
3. Load the new model and chat with it.

### Built-in model

`Qwen4-35B-A3B-W4A16-SGLang` is a 43 GB W4A16 checkpoint of Qwen4-35B-A3B with its MTP layer. It serves up to four requests at a time, and its `mtp` label turns on MTP with ReplaySSM as described under [Launch settings](#launch-settings). It chats with the checkpoint's own template from `tokenizer-compat/`, which reasons at high effort unless a request sets `chat_template_kwargs` `{"reasoning_effort": "low"}`; the reasoning arrives as `reasoning_content`. With thinking turned off (`"enable_thinking": false`, or the effort `"off"` or `"none"`), Lemonade sends SGLang `separate_reasoning: false`, because SGLang 1.0.0 would otherwise return the whole answer as `reasoning_content`.

```bash
lemonade pull Qwen4-35B-A3B-W4A16-SGLang
lemonade load Qwen4-35B-A3B-W4A16-SGLang
```

Most of its memory is the same at any context: about 43 GiB of weights, 19 GiB of them the n-gram table, and 4 GiB of linear-attention states. The KV cache takes about 23 GiB for the model's whole window of 1048576 tokens, which an automatic context reaches on a 128 GB system with little else running. A short fixed `ctx_size` saves most of those 23 GiB.

An `sglang_args` saved for the model or passed with the load request replaces its whole flag list, so repeat the flags you want to keep.

### From the command line

Register a local text model with the `sglang` recipe, then load it:

```bash
lemonade pull user.Qwen3-0.6B-SGLang --checkpoint main Qwen/Qwen3-0.6B --recipe sglang
lemonade load user.Qwen3-0.6B-SGLang
```

Lemonade downloads the checkpoint into its own model cache, and SGLang loads that local snapshot with Hugging Face Hub access turned off. Requests use the usual endpoints:

```bash
curl -N http://localhost:13305/api/v1/chat/completions \
  -H 'Content-Type: application/json' \
  -d '{"model": "user.Qwen3-0.6B-SGLang", "stream": true, "messages": [{"role": "user", "content": "Hello"}]}'
lemonade unload user.Qwen3-0.6B-SGLang
```

The first load compiles Triton kernels for the GPU and can take several minutes. Lemonade allows up to 30 minutes; `backend_startup_timeout_seconds` overrides this, as for vLLM.

### Launch settings

Lemonade starts `python -m sglang.launch_server` from the environment's own interpreter, bound to `127.0.0.1` on a port it chooses, with the model's Lemonade name as `--served-model-name`, a fixed `ctx_size` as `--context-length`, `--tp-size 1`, `--attention-backend triton` and `--disable-multimodal`, the last because Lemonade serves SGLang models for chat only. On gfx1151 it adds `--mem-fraction-static 0.70`: SGLang's own default there, 0.86, leaves too little of the shared memory for activations and graph capture, so even a 0.8B model runs out of memory. SGLang would fill that fraction with its caches whatever the context, so Lemonade also sizes them for the context, as described [below](#context-and-memory). A checkpoint with no chat template in the files transformers reads, but with one in `tokenizer-compat/chat_template.jinja` as Qwen4 checkpoints ship it, gets that file as `--chat-template`, with `--reasoning-parser auto` and `--tool-call-parser auto` so that SGLang picks the parsers that template calls for, and Lemonade asks SGLang to keep special tokens in chat answers, as the reasoning parser looks for an end marker the tokenizer declares special. A `--chat-template` in `sglang_args` replaces the template and these parser settings; a parser set in `sglang_args` replaces that parser. For the server process only, it sets `SGLANG_USE_AITER=0` and `GPU_ARCHS=gfx1151`. It also puts the environment's ROCm tools first on `PATH`, points `ROCM_PATH` and `ROCM_HOME` at the environment's ROCm SDK and clears `LD_LIBRARY_PATH`, so a system ROCm is never mixed in.

- `sglang_args` (`--sglang-args`, or `lemonade config set sglang.args="--max-running-requests 4"`) adds SGLang flags. Flags that Lemonade manages, or that would leave a single local GPU, the loopback bind or the local snapshot, are refused: `--model-path`, `--tokenizer-path`, `--host`, `--port`, `--served-model-name`, `--context-length`, `--tp-size`, `--dp-size`, `--pp-size`, `--base-gpu-id`, `--device`, `--nnodes`, `--dist-init-addr`, `--trust-remote-code`, `--api-key`, `--config`, and all `--disaggregation-*` and `--remote-instance-weight-loader-*` flags, also when abbreviated. Setting `--attention-backend`, `--enable-multimodal`, `--disable-multimodal`, `--mem-fraction-static`, `--max-total-tokens` or `--max-mamba-cache-size` there replaces Lemonade's choice.
- For a model with the `mtp` label, Lemonade turns on speculative decoding with the model's own MTP layer, as it does for llama.cpp: `--speculative-algorithm NEXTN --speculative-num-steps 2 --speculative-eagle-topk 1 --speculative-num-draft-tokens 3`. A `--speculative-algorithm` in `sglang_args` replaces all of these, any other of them replaces just its own value, and `merge_args: false` leaves MTP off. Label a model you add with `mtp` only if its checkpoint has an MTP layer, such as the Qwen3.5 and Qwen4 families. MTP needs extra memory for the draft head, the draft KV cache and its CUDA graphs. `--speculative-token-map <file>` (a saved list of token ids) limits the draft head to those tokens, which makes each draft step cheaper; a token outside the map is never drafted, so the map only affects how many drafts are accepted, not the output. For models with Gated DeltaNet layers (`linear_attention` in the checkpoint's `layer_types`), such as Qwen3.5 and Qwen4, Lemonade adds `--enable-linear-replayssm-spec` with MTP unless `--speculative-eagle-topk` asks for a draft tree. It keeps each request's linear-attention state as a checkpoint plus a short ring of recent steps. Verify then no longer replays the accepted steps into the full state after every round. On a Radeon 8060S with Qwen4-35B-A3B-W4A16 this made MTP decode 3–6 % faster.
- Measured through Lemonade on a Radeon 8060S, Qwen4-35B-A3B-W4A16 decodes at about 63 tok/s for one request and 145 tok/s in total for four without speculative decoding. With MTP and ReplaySSM, as the built-in model loads, it reaches about 100 tok/s for one request and 185–190 tok/s for four, and with a token map of the 64k most frequent tokens about 108 and 204 tok/s.
- `sglang_device` (`--sglang-device`) selects the GPU as `ROCm0`, `ROCm1`, ... or by the `uuid` or `pci_bus_id` that `/api/v1/system-info` reports. Empty selects the first gfx1151 GPU. A list of GPUs is refused.
- If `HIP_VISIBLE_DEVICES`, `ROCR_VISIBLE_DEVICES`, `CUDA_VISIBLE_DEVICES` or `GPU_DEVICE_ORDINAL` is set for `lemond`, an empty `sglang_device` keeps it and SGLang uses the first visible GPU. An explicit `sglang_device` overrides it, as for llama.cpp's ROCm backend, and Lemonade logs a warning for any of these variables that could still hide the selected GPU.

### Context and memory

SGLang allocates its caches when it starts. Lemonade sizes them for the context:

- A fixed `ctx_size` becomes `--context-length`, and `--max-total-tokens` gets room for `--max-running-requests` requests (4 unless `sglang_args` set it) of that length, but no more than the model's whole window. Requests that do not fit at the same time wait.
- An automatic `ctx_size` (`-1`, the default) is the window in the checkpoint's `config.json`, which Lemonade also reports as the model's `max_context_window`, or less when the free memory does not hold a KV cache of that length beside the weights. It becomes `--max-total-tokens`. One request may fill that cache, and several share it.
- A model with linear-attention layers, such as Qwen3.5 and Qwen4, gets `--max-mamba-cache-size 64`, or 5 per running request if that is more. SGLang keeps one state per running request and per cached prefix there. `--mamba-full-memory-ratio` in `sglang_args` replaces this limit.

`--mem-fraction-static` still bounds the total: SGLang lowers `--max-total-tokens` to what fits. Once the server runs, Lemonade reports the longest request it accepts as the model's `ctx_size` when that was automatic.

### ROCm plugin

The environment includes `lemonade-sglang-rocm`, an SGLang plugin that sglang-build builds and tests together with SGLang. SGLang loads it through its own plugin entry point; SGLang's files stay unmodified. It lets dense compressed-tensors W4A16 and W8A16 checkpoints load on ROCm and adds gfx1151 decode kernels, and logs the features it applied when the server starts. Set these for `lemond`, which passes them to the server:

- `LEMONADE_SGLANG_ROCM=0` turns the plugin off.
- `LEMONADE_SGLANG_ROCM_DISABLE=<feature>,...` turns off single features by the names in that log line.

## Install from a wheel directory

A [lemonade-sdk/sglang-build](https://github.com/lemonade-sdk/sglang-build) build writes a directory with the SGLang, SGLang kernel, `amd-aiter` and `lemonade-sglang-rocm` wheels plus AMD’s `rocm` meta wheel, `manifest.json`, `requirements.lock`, `lemonade-profile.json` and `SHA256SUMS`. Its **ROCm wheels** workflow uploads the same directory as the `sglang-gfx1151` artifact. `lemonade-profile.json` pins every wheel of the environment by URL or file name, SHA-256 and size. The five bundled wheels are named by file name and installed from the directory. Every other wheel comes from its pinned https URL on AMD's ROCm index or PyPI.

1. Check the directory:

   ```bash
   python3 tools/sglang_rocm_profile.py check /path/to/sglang-gfx1151
   ```

   This verifies `SHA256SUMS`, that the profile pins exactly the wheels in `manifest.json`, each built wheel's metadata and tags, that `sgl_kernel.common_ops` holds gfx1151 code and `amd-aiter` its prebuilt `module_aiter_core`, that every unconditional requirement of the built wheels is in the profile, and that the profile has no CUDA packages and no Torch or Triton from PyPI.

2. Copy the directory to `sglang-local` in Lemonade's cache directory: `~/.cache/lemonade/sglang-local` for a `lemond` run by your user, `/var/cache/lemonade/sglang-local` for the systemd service. To use another location, start `lemond` with `LEMONADE_SGLANG_ROCM_PROFILE` set to the directory or to its `lemonade-profile.json`. The variable takes precedence.

3. Install `sglang:rocm` from **Backends** in the app, or with `lemonade backends install sglang:rocm`.

A local profile goes through the same checks as a built-in one, a missing or truncated wheel is reported before anything is installed, and the installed version is marked `local`. Uninstalling `sglang:rocm` keeps `sglang-local`. No API request can name a profile or a wheel URL.

## Publish a build

Run the **ROCm wheels** workflow on `main` with `target=gfx1151` and `draft=true`. The workflow generates the tag. Validate the local artifact on Strix Halo with the release test, then publish the reviewed draft before using its release URLs. Use the generated tag to fetch the public profile. The pin command verifies every wheel by SHA-256 and size before updating the built-in profile.

```bash
gh release download "$TAG" --repo lemonade-sdk/sglang-build --pattern lemonade-profile-gfx1151.json
python3 tools/sglang_rocm_profile.py pin lemonade-profile-gfx1151.json --write-resource
```

The release test loads [Qwen4-35B-A3B-W4A16-SGLang](#built-in-model) with and without MTP. It checks that the plugin applied, that greedy answers are right, that MTP drafts are accepted and change no result beyond rounding, and that decoding reaches the expected speed for one and for four streams. Pull requests run only the small model's suite. Run the release test from the **Validate SGLang** workflow with **release** checked, or against a local `lemond` started with `LEMONADE_CI_MODE=1` and its output saved as `lemond.stdout.log` and `lemond.stderr.log`:

```bash
LEMONADE_TEST_PORT=13305 python test/validate_sglang_release.py --logs-dir <log directory>
```

## Limitations

- gfx1151 on Linux x86_64 only, one GPU, chat models only.
- No multi-GPU or multi-node serving.
- Models that need `trust_remote_code` cannot be loaded.
- SGLang imports `aiter` on ROCm even with `SGLANG_USE_AITER=0`, so every environment needs an `aiter` package with its import-time core module prebuilt.
- glibc 2.39 or newer.
