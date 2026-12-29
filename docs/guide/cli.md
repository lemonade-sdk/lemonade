# `lemonade` CLI

The `lemonade` CLI is the primary tool for interacting with Lemonade Server from the terminal. It allows you to manage models, recipes, and backends through a simple command-line interface.

**Contents:**

- [Commands](#commands)
- [Global Options](#global-options)
- [Options for list](#options-for-list)
- [Options for pull](#options-for-pull)
- [Options for alias](#options-for-alias)
- [Options for import](#options-for-import)
- [Options for load](#options-for-load)
- [Options for run](#options-for-run)
- [Options for export](#options-for-export)
- [Options for backends](#options-for-backends)
- [Options for launch](#options-for-launch)
- [Options for bench](#options-for-bench)
- [Options for scan](#options-for-scan)
- [Options for telemetry](#options-for-telemetry)

## Commands

`lemonade` provides these utilities:

### Quick Start

| Command             | Description                         |
|---------------------|-------------------------------------|
| `run MODEL_NAME`    | Load a model for inference and open the web app in the browser. See command options [below](#options-for-run). |
| `chat [MODEL_NAME]` | Open an interactive chat REPL in the terminal. See the [chat guide](./cli-chat.md). |
| `launch AGENT`      | Launch an agent with a model. See command options [below](#options-for-launch). |

### Server

| Command             | Description                         |
|---------------------|-------------------------------------|
| `status`            | Check if server can be reached. If it is, prints server information. Use `--json` for machine-readable output. |
| `logs`              | Open server logs in the web UI. |
| `backends`          | List supported recipes and backends or list all available recipes and backends with `--all`. Use `install` or `uninstall` to manage backends. |
| `cloud`             | Manage cloud OpenAI-compatible providers. See command options [below](#options-for-cloud). |
| `scan`              | Scan for network beacons on the local network. See command options [below](#options-for-scan). |
| `telemetry`         | Dynamically enable or disable telemetry tracing. See command options [below](#options-for-telemetry). |

### Model Management

| Command             | Description                         |
|---------------------|-------------------------------------|
| `list`              | List all available models. |
| `pull MODEL_OR_CHECKPOINT` | Download a registered model, pull a Hugging Face or ModelScope checkpoint, or manually register a `user.*` model with `--checkpoint`/`--recipe`. See command options [below](#options-for-pull). |
| `alias add ALIAS TARGET_MODEL` | Bind an alias to a target model. See command options [below](#options-for-alias). |
| `alias remove ALIAS` | Remove an existing model alias binding. |
| `alias list` | List all active model alias bindings. |
| `import JSON_FILE`  | Import a model from a JSON configuration file. See command options [below](#options-for-import). |
| `delete MODEL_NAME` | Delete a model and its files from local storage. |
| `load MODEL_NAME`   | Load a model for inference. See command options [below](#options-for-load). |
| `unload [MODEL_NAME]` | Unload a model. If no model name is provided, unload all loaded models. |
| `pin MODEL_NAME`    | Pin a loaded model to prevent auto-eviction. See options [below](#options-for-pin-and-unpin). |
| `unpin MODEL_NAME`  | Unpin a loaded model to allow auto-eviction. See options [below](#options-for-pin-and-unpin). |
| `update-models [MODEL_NAME ...]` | Sync/update downloaded models to the latest version. Use `--check` to preview updates without downloading. |
| `export MODEL_NAME` | Export model information to JSON format. See command options [below](#options-for-export). |

### Benchmarking

| Command             | Description                         |
|---------------------|-------------------------------------|
| `bench MODEL_NAME [MODEL_NAME ...]`  | Benchmark one or more models' chat completion performance across backends and context sizes. See command options [below](#options-for-bench). |

### Global Flags

| Flag                | Description                         |
|---------------------|-------------------------------------|
| `--help`            | Display help information. |
| `--help-all`        | Display help information for all subcommands. |
| `--version`         | Print the `lemonade` CLI version. |

## Global Options

The following options are available for all commands:

| Option | Description | Default |
|--------|-------------|---------|
| `--host HOST` | Server host address, or the name or node id of a device in your Lemonade Nexus mesh (see [Target a mesh device](#target-a-mesh-device)) | `127.0.0.1` |
| `--port PORT` | Server port number | `13305` |
| `--api-key KEY` | API key for authentication | None |
| `--discovery` / `--no-discovery` | Enable or disable auto-discovery of local server via UDP beacon | Enabled |

These options can also be set via environment variables:
- `LEMONADE_HOST` for `--host`
- `LEMONADE_PORT` for `--port`
- `LEMONADE_API_KEY` or `LEMONADE_ADMIN_API_KEY` for `--api-key`

### Target a mesh device

When this computer is on a [Lemonade Nexus mesh](mesh.md), `--host` also takes the name or node id of another Lemonade server in your group. Every command then runs against that device: `lemonade --host gaming-pc list` lists its models, and `lemonade --host gaming-pc launch pi` runs Pi on them. `lemonade scan` lists the names under **Nexus hosts**.

The CLI reads the value in this order:

1. An IP address, a value with a dot or a colon (a domain name, a URL or `host:port`), or `localhost` is a plain server address. It is never looked up as a device.
2. Any other value is first looked up as a device. The CLI asks the Lemonade server on this computer (`127.0.0.1`, the `--port` or the discovered port) for its mesh status. A unique device name or node id becomes that device's mesh port URL, `https://<device>.<group>.lo.<base>:13306`, on this computer; the mesh port forwards every request over the mesh to that device's server. This computer's own device name selects the local server.
3. A name that several devices share is refused; the message lists their node ids. A device that is in your group but offline, not a Lemonade server, or not one this device may connect to is refused too, with the devices that are available.
4. Otherwise the value is a plain hostname, as before: the local server is not running, its mesh is off, its mesh port is not running, or no device has that name.

The mesh port does not forward `--api-key` to the device, so the device's server must accept requests from this device without one, or carry the key in the mesh port selection.

**Examples:**

On Linux/macOS:
```bash
export LEMONADE_HOST=192.168.1.100
export LEMONADE_PORT=13305
export LEMONADE_API_KEY=your-api-key-here
lemonade list
```

On Windows (Command Prompt):
```cmd
set LEMONADE_HOST=192.168.1.100
set LEMONADE_PORT=13305
set LEMONADE_API_KEY=your-api-key-here
lemonade list
```

On Windows (PowerShell):
```powershell
$env:LEMONADE_HOST="192.168.1.100"
$env:LEMONADE_PORT="13305"
$env:LEMONADE_API_KEY="your-api-key-here"
lemonade list
```

**Admin API Key Example:**

To use the admin API key (which provides full access including internal endpoints):

On Linux/macOS:
```bash
export LEMONADE_ADMIN_API_KEY=admin-secret-key
lemonade list
```

On Windows (Command Prompt):
```cmd
set LEMONADE_ADMIN_API_KEY=admin-secret-key
lemonade list
```

On Windows (PowerShell):
```powershell
$env:LEMONADE_ADMIN_API_KEY="admin-secret-key"
lemonade list
```

```bash
# List all available models
lemonade list

# Pull a custom model with specific checkpoint
lemonade pull user.MyModel --checkpoint main org/model:Q4_K_M --recipe llamacpp

# Load a model with custom recipe options
lemonade load Qwen3-0.6B-GGUF --ctx-size 8192

# Install a backend for a recipe
lemonade backends install llamacpp:vulkan

# Register a cloud OpenAI-compatible provider (see `lemonade cloud --help`)
lemonade cloud install fireworks --base-url https://api.fireworks.ai/inference/v1

# Export model info to JSON file
lemonade export Qwen3-0.6B-GGUF --output model-info.json
```

## Options for list

The `list` command displays all models. By default, the output is partitioned into **Local** (downloaded) and **Available for Download** sections. You can restrict the output to only local models by passing the `--downloaded` flag:

```bash
lemonade list [options]
```

| Option                         | Description                         | Default |
|--------------------------------|-------------------------------------|---------|
| `--downloaded`                 | Show only downloaded models | False |

## Options for pull

The `pull` command downloads and installs models. It can also register a custom `user.*` model when paired with manual configuration flags. For the full end-to-end custom model workflow, including checkpoint formats, omni collections, and `user_models.json`, see [Custom Model Configuration](./configuration/custom-models.md).

Common forms:

```bash
lemonade pull MODEL_OR_CHECKPOINT [--alias ALIAS] [--checkpoint TYPE CHECKPOINT] [--recipe RECIPE] [--label LABEL] [--components MODEL ...]
```

```bash
# Pull a registered model
lemonade pull Qwen3-0.6B-GGUF

# Pull a Hugging Face repo and choose a variant interactively
lemonade pull unsloth/Qwen3-8B-GGUF

# Pull a specific Hugging Face variant
lemonade pull unsloth/Qwen3-8B-GGUF:Q4_K_M

# Register and pull a custom model with an alias
lemonade pull user.MyModel --checkpoint main org/model:Q4_0 --recipe llamacpp --alias my-alias
```

| Option | Description | Required |
|--------|-------------|----------|
| `MODEL_OR_CHECKPOINT` | Registered model name, or `owner/repo[:variant]` Hugging Face/ModelScope checkpoint | Yes |
| `--source` | Remote registry for checkpoint pulls: <!-- BEGIN GENERATED: cli-pull-source-values -->`huggingface` or `modelscope`<!-- END GENERATED: cli-pull-source-values -->; when omitted, the server's configured `default_model_source` applies. Direct hub URLs are auto-detected | No |
| `--alias ALIAS` | Add an alias for the model being registered or pulled. | No |
| `--checkpoint TYPE CHECKPOINT` | Manual registration: add a checkpoint entry. Repeat for multi-component models such as `main` + `mmproj` or `main` + `vae`. | No |
| `--recipe RECIPE` | Manual registration: recipe to associate with the new `user.*` model (`llamacpp`, `flm`, `ryzenai-llm`, `vllm`, `whispercpp`, `sd-cpp`, `kokoro`, `collection.omni`) | No |
| `--label LABEL` | Manual registration: add a label to the new model. Repeatable. Valid: `coding`, `embeddings`, `hot`, `mtp`, `reasoning`, `reranking`, `tool-calling`, `vision` | No |
| `--components MODEL [MODEL ...]` | Omni-model registration: component names to bundle. Use with `--recipe collection.omni`. Components must already be registered (built-in or previously pulled `user.*`); any not-yet-downloaded components are pulled by the same call. | No |

## Options for alias

The `alias` command family allows you to view, add, and remove model aliases. Aliases provide a Symbolic Routing Layer, letting application code write against a stable identifier while the underlying target model can be updated dynamically.

```bash
lemonade alias list
lemonade alias add ALIAS TARGET_MODEL
lemonade alias remove ALIAS
```

### Subcommands

| Command | Description |
|---------|-------------|
| `alias list` | List all registered model aliases with their target models and recipes. |
| `alias add ALIAS TARGET_MODEL` | Bind `ALIAS` to `TARGET_MODEL`. Requests for `ALIAS` will resolve to `TARGET_MODEL`. |
| `alias remove ALIAS` | Remove the alias binding for `ALIAS`. |

**Examples:**

```bash
# Bind an alias to a model
lemonade alias add llama Qwen3-0.6B-GGUF

# Environment-independent naming: map a generic application identifier to a specific model
lemonade alias add production-llm Qwen2.5-Coder-1.5B-Instruct

# Active-standby failover: instantly swap the alias target to a fallback model without restarting clients
lemonade alias add production-llm Tiny-Test-Model-GGUF

# List all active aliases
lemonade alias list

# Remove an alias binding
lemonade alias remove llama
```

## Options for import

The `import` command supports two flows:
- Import from a local JSON file.
- Browse remote recipes from `lemonade-sdk/recipes` and import one interactively.

This is useful for importing models with complex configurations that would be cumbersome to specify via command-line options:

```bash
lemonade import [JSON_FILE] [options]
```

| Option | Description | Required |
|--------|-------------|----------|
| `JSON_FILE` | Path to a JSON configuration file | No |
| `--directory DIR` | Remote recipes directory to query (e.g., `coding-agents`) | No |
| `--recipe-file FILE` | Specific recipe JSON filename from the selected directory | No |
| `--skip-prompt` | Run non-interactively (requires `--directory` and `--recipe-file` for remote import) | No |
| `--yes` | Alias for `--skip-prompt` | No |

**Remote import notes:**
- Running `lemonade import` without `JSON_FILE` starts interactive recipe browsing from GitHub.
- You can skip recipe import during prompts and continue.
- In non-interactive mode, you must provide both `--directory` and `--recipe-file`.
- `--recipe-file` is only used for remote recipe import (with `--directory`).

**JSON File Format:**

The JSON file must contain the following fields:

| Field | Type | Description |
|-------|------|-------------|
| `model_name` | string | The model name (will be prepended with `user.` if not already present) |
| `recipe` | string | Inference recipe to use (e.g., `llamacpp`, `flm`, `sd-cpp`, `whispercpp`) |
| `checkpoint` | string | Single checkpoint in the format `org/model:variant` | **OR** |
| `checkpoints` | object | Multiple checkpoints as key-value pairs (e.g., `{"main": "org/model:Q4_0", "mmproj": "mmproj.gguf"}`) |

**Optional fields:**

| Field | Type | Description |
|-------|------|-------------|
| `labels` | array | Array of label strings (e.g., `["reasoning", "coding"]`) |
| `recipe_options` | object | Recipe-specific options (e.g., `{"ctx-size": 8192, "llamacpp": "vulkan"}`) |
| `size` | string | Model size description |

**Notes:**
- The `model_name` field is required and must be a string
- The `recipe` field is required and must be a string
- Either `checkpoint` (string) or `checkpoints` (object) is required
- If both `checkpoint` and `checkpoints` are present, only `checkpoints` will be used
- The `id` field can be used as an alias for `model_name`
- Unrecognized fields are removed during validation

**Examples:**

`model.json`:
```json
{
  "model_name": "MyModel",
  "checkpoint": "unsloth/Qwen3-8B-GGUF:Q4_K_M",
  "recipe": "llamacpp",
  "labels": ["reasoning"]
}
```

```bash
# Import a model from a JSON file
lemonade import model.json

# Interactively browse and import a remote recipe
lemonade import

# Non-interactive remote import
lemonade import --directory coding-agents --recipe-file GLM-4.7-Flash-GGUF-NoThinking.json --yes
```

`model-with-multiple-checkpoints.json`:
```json
{
  "model_name": "MyMultimodalModel",
  "checkpoints": {
    "main": "ggml-org/gemma-3-4b-it-GGUF:Q4_K_M",
    "mmproj": "ggml-org/gemma-3-4b-it-GGUF:mmproj-model-f16.gguf"
  },
  "recipe": "llamacpp",
  "labels": ["vision", "reasoning"]
}
```

```bash
# Import a model with multiple checkpoints
lemonade import model-with-multiple-checkpoints.json
```

`model-with-id-alias.json`:
```json
{
  "id": "MyModel",
  "checkpoint": "unsloth/Qwen3-8B-GGUF:Q4_K_M",
  "recipe": "llamacpp"
}
```

```bash
# Import using 'id' as alias for model_name
lemonade import model-with-id-alias.json
```

## Options for load

The `load` command loads a model into memory for inference. It supports both general options and recipe-specific options that are passed to the backend server:

```bash
lemonade load MODEL_NAME [options]
```

### General Options

The following options apply to all model loads:

| Option | Description | Default |
|--------|-------------|---------|
| `--pinned` | Pin the model in memory to prevent auto-eviction under capacity limits. | `false` |
| `--save-options` | Persist the supplied recipe options in `recipe_options.json` for future loads. | `false` |
| `--merge-args` / `--no-merge-args` | Merge global and model arguments when loading the model (if `false`, per-model replaces global entirely). | `true` |
| `--backend-source SOURCE` | If this load installs a backend, download it from `github` or `modelscope`. Not saved. | the server's `backend_source` |

### Recipe-Specific Options

The following options are available depending on the recipe being used:

<!-- BEGIN GENERATED: cli-recipe-options -->
#### Llama.cpp GPU (`llamacpp` recipe)

| Option | Description | Default |
|--------|-------------|---------|
| `--ctx-size SIZE` | Context size for the model | auto |
| `--llamacpp BACKEND` | LlamaCpp backend to use | Auto-detected |
| `--llamacpp-device DEVICES` | Comma-separated list of accelerator devices to use (e.g. Vulkan0) | `""` |
| `--llamacpp-args ARGS` | Custom arguments to pass to llama-server | `""` |
| `--parallel-requests SIZE` | Chat requests that run at the same time in total, each with the full context size (1-8; 0 = backend default, usually one); reload required | `0` |

#### HRX GPU (`llamacpp-hrx` recipe)

| Option | Description | Default |
|--------|-------------|---------|
| `--ctx-size SIZE` | Context size for the model | auto |
| `--hrx-args ARGS` | Custom arguments to pass to the HRX llama-server | `""` |

#### Loom (`loom` recipe)

| Option | Description | Default |
|--------|-------------|---------|
| `--loom BACKEND` | Loom backend to use | Auto-detected |
| `--loom-args ARGS` | Custom arguments to pass to loom-serve | `""` |
| `--parallel-requests SIZE` | Chat requests that run at the same time in total, on an elastic KV pool (1-8; 0 = the card's setting); reload required | `0` |

#### Strata (`strata` recipe)

| Option | Description | Default |
|--------|-------------|---------|
| `--ctx-size SIZE` | Context size for the model | auto |
| `--strata BACKEND` | Strata backend to use | Auto-detected |
| `--strata-parallel SIZE` | Concurrent Strata slots (1-8); each slot allocates its own context | `1` |
| `--strata-args ARGS` | Additional Strata engine arguments; model, context and serving mode are managed by Lemonade | `""` |

#### Whisper.cpp (`whispercpp` recipe)

| Option | Description | Default |
|--------|-------------|---------|
| `--whispercpp BACKEND` | WhisperCpp backend to use | Auto-detected |
| `--whispercpp-args ARGS` | Custom arguments to pass to whisper-server | `""` |

#### Moonshine (`moonshine` recipe)

| Option | Description | Default |
|--------|-------------|---------|
| `--moonshine-args ARGS` | Custom arguments to pass to moonshine-server | `""` |

#### StableDiffusion.cpp (`sd-cpp` recipe)

| Option | Description | Default |
|--------|-------------|---------|
| `--sdcpp BACKEND` | SD.cpp backend to use | Auto-detected |
| `--sdcpp-device DEVICES` | GPU to use: ROCm0, CUDA1, Vulkan0, ... or a GPU's uuid or pci_bus_id from system-info; empty selects automatically | `""` |
| `--sdcpp-args ARGS` | Custom arguments to pass to sd-server (must not conflict with managed args) | `""` |

#### FastFlowLM NPU (`flm` recipe)

| Option | Description | Default |
|--------|-------------|---------|
| `--ctx-size SIZE` | Context size for the model | auto |
| `--flm-args ARGS` | Safe flm serve tuning args: --pmode, --prefill-chunk-len, --img-pre-resize, --socket, --q-len, --preemption | `""` |

#### Ryzen AI LLM (`ryzenai-llm` recipe)

| Option | Description | Default |
|--------|-------------|---------|
| `--ctx-size SIZE` | Context size for the model | auto |

#### vLLM ROCm (`vllm` recipe)

| Option | Description | Default |
|--------|-------------|---------|
| `--ctx-size SIZE` | Context size for the model | auto |
| `--vllm BACKEND` | vLLM backend to use | Auto-detected |
| `--vllm-args ARGS` | Custom arguments to pass to vllm-server | `""` |

#### TheNoise (`thenoise` recipe)

| Option | Description | Default |
|--------|-------------|---------|
| `--thenoise BACKEND` | TheNoise backend to use | Auto-detected |
| `--thenoise-device DEVICES` | GPU to use: ROCm0, CUDA1, ... or a GPU's uuid or pci_bus_id from system-info; empty selects automatically | `""` |
| `--thenoise-args ARGS` | Custom arguments to pass to thenoise serve (must not conflict with managed args) | `""` |

#### DwarfStar4 (`ds4` recipe)

| Option | Description | Default |
|--------|-------------|---------|
| `--ctx-size SIZE` | Context size for the model | auto |
| `--ds4-args ARGS` | Custom arguments to pass to ds4-server | `""` |

#### ROCm FPX (`rocmfpx` recipe)

| Option | Description | Default |
|--------|-------------|---------|
| `--ctx-size SIZE` | Context size for the model | auto |
| `--rocmfpx-args ARGS` | Custom arguments to pass to the ROCm FPX llama-server | `""` |

#### Halogen (`halogen` recipe)

| Option | Description | Default |
|--------|-------------|---------|
| `--ctx-size SIZE` | Context size for the model | auto |

#### Gufo (`gufo` recipe)

| Option | Description | Default |
|--------|-------------|---------|
| `--ctx-size SIZE` | Context size for the model | auto |
| `--gufo-args ARGS` | Custom arguments to pass to gufo serve | `""` |
| `--parallel-requests SIZE` | Chat requests that run at the same time in total, each with the full context size (1-8; 0 = backend default, usually one); reload required | `0` |

#### ThinkSound (`thinksound` recipe)

| Option | Description | Default |
|--------|-------------|---------|
| `--thinksound-device DEVICES` | GPU to use: ROCm0, CUDA1, ... or a GPU's uuid or pci_bus_id from system-info; auto selects automatically | `""` |
| `--thinksound BACKEND` | ThinkSound backend to use | Auto-detected |

#### ACE-Step (`acestep` recipe)

| Option | Description | Default |
|--------|-------------|---------|
| `--acestep-device DEVICES` | GPU to use: ROCm0, CUDA1, ... or a GPU's uuid or pci_bus_id from system-info; auto selects automatically | `""` |
| `--acestep BACKEND` | ACE-Step backend to use | Auto-detected |

#### ONNX Runtime (`onnxruntime` recipe)

| Option | Description | Default |
|--------|-------------|---------|
| `--onnxruntime-args ARGS` | Custom arguments to pass to ort-server | `""` |

#### TRELLIS.2 (`trellis` recipe)

| Option | Description | Default |
|--------|-------------|---------|
| `--trellis-device DEVICES` | GPU to use: ROCm0, CUDA1, ... or a GPU's uuid or pci_bus_id from system-info; auto selects automatically | `""` |
| `--trellis BACKEND` | Trellis backend to use | Auto-detected |
| `--trellis-args ARGS` | Custom arguments to pass to trellis-server | `""` |

#### OpenMOSS TTS (`openmoss` recipe)

| Option | Description | Default |
|--------|-------------|---------|
| `--openmoss-device DEVICES` | GPU to use: CUDA0, CUDA1, ... or a GPU's uuid from system-info; auto selects automatically | `""` |
| `--openmoss BACKEND` | OpenMOSS TTS backend to use | Auto-detected |

#### SGLang ROCm (`sglang` recipe)

| Option | Description | Default |
|--------|-------------|---------|
| `--ctx-size SIZE` | Context size for the model | auto |
| `--sglang BACKEND` | SGLang backend to use | Auto-detected |
| `--sglang-args ARGS` | Custom arguments to pass to sglang.launch_server | `""` |
| `--sglang-device DEVICES` | GPU to use: ROCm0, ... or a GPU's uuid or pci_bus_id from system-info; empty selects automatically | `""` |
<!-- END GENERATED: cli-recipe-options -->
**Notes:**
- Unspecified options will use the backend's default values
- Backend options (`--llamacpp`, `--sdcpp`, `--whispercpp`) are auto-detected based on system capabilities

**Examples:**

```bash
# Load a model with default options
lemonade load Qwen3-0.6B-GGUF

# Load a model with custom context size
lemonade load Qwen3-0.6B-GGUF --ctx-size 8192

# Load a model and save options for future use
lemonade load Qwen3-0.6B-GGUF --ctx-size 4096 --save-options

# Load a llama.cpp model with custom backend
lemonade load Qwen3-0.6B-GGUF --llamacpp vulkan

# Load a llama.cpp model with custom arguments
lemonade load Qwen3-0.6B-GGUF --llamacpp-args "--flash-attn on --load-mode none"

# Load a model without merging global args (per-model args replace global entirely)
lemonade load Qwen3-0.6B-GGUF --no-merge-args --llamacpp-args "--flash-attn on"

# Load an image generation model with custom settings
lemonade load Z-Image-Turbo --sdcpp rocm --steps 8 --cfg-scale 1 --width 1024 --height 1024
```

## Options for pin and unpin

The `pin` and `unpin` commands dynamically modify the pinned status of a currently loaded model. Pinned models are excluded from Least Recently Used (LRU) eviction.

```bash
lemonade pin MODEL_NAME
lemonade unpin MODEL_NAME
```

**Examples:**

```bash
# Pin a loaded model to prevent it from being auto-evicted
lemonade pin Qwen3-0.6B-GGUF

# Unpin a model to allow it to be evicted when slots are full
lemonade unpin Qwen3-0.6B-GGUF
```

## Options for run

The `run` command is similar to [`load`](#options-for-load) but additionally opens the web app in the browser after loading the model. It takes the same arguments as `load` and opens the URL of the Lemonade Web App in the default browser.

**Examples:**

```bash
# Load a model and open the web app in the browser
lemonade run Qwen3-0.6B-GGUF

# Load a model with custom context size and open the web app
lemonade run Qwen3-0.6B-GGUF --ctx-size 8192

# Load a model on a different host and open the web app
lemonade run Qwen3-0.6B-GGUF --host 192.168.1.100 --port 13305
```

## Options for export

The `export` command exports model information to JSON format. This is useful for backing up model configurations or sharing model metadata:

```bash
lemonade export MODEL_NAME [options]
```

| Option | Description | Required |
|--------|-------------|----------|
| `--output FILE` | Output file path. If not specified, prints to stdout | No |

**Notes:**
- The exported JSON includes model metadata such as `model_name`, `recipe`, `checkpoint`, and `labels`
- The CLI automatically prepends `user.` to model names if not already present
- Unrecognized fields in the model data are removed during export

**Examples:**

```bash
# Export model info to stdout
lemonade export Qwen3-0.6B-GGUF

# Export model info to a file
lemonade export Qwen3-0.6B-GGUF --output my-model.json

# Export and view the JSON output
lemonade export Qwen3-0.6B-GGUF --output model.json && cat model.json
```

## Options for update-models


The `update-models` command checks and updates downloaded models against upstream repositories. By default, model synchronization runs in the background.

> [!NOTE]
> **Loom models:** each Loom model runs on the Loom SDK release its card names. If an update moves a card to another SDK release, Lemonade downloads that release the next time it loads the model. If a card moves to a card format newer than your Lemonade reads, Lemonade keeps the newest revision it can read (from the card's SDK tags) until you update Lemonade.

> [!NOTE]
> Because model synchronization operates as an administrative control routing, executing `lemonade update-models` requires appropriate credentials when server-side API authentication is enabled. The client will automatically propagate the `LEMONADE_ADMIN_API_KEY` (or the standard `LEMONADE_API_KEY` if no distinct administrative key is configured) as a bearer token.

```bash
lemonade update-models [MODEL_NAME ...] [-w|--wait] [--check] [--json]
```

| Option | Description | Default |
|--------|-------------|---------|
| `MODEL_NAME ...` | Optional model name(s), recipe names (`user.*`), or HF checkpoints to update | Update all downloaded models |
| `-w, --wait` | Wait for server model synchronization task to complete | `false` |
| `--check` | Dry-run mode: check for available updates without downloading | `false` |
| `--json` | Output update results in JSON format | `false` |

**Examples:**

```bash
# Dispatch model update in the background (default)
lemonade update-models

# Check for available model updates without downloading (dry run)
lemonade update-models --check

# Update models and wait for completion
lemonade update-models --wait

# Wait for a specific model update to complete
lemonade update-models Gemma-4-E4B-it -w
```


## Options for backends

The `backends` command lists supported recipes and their backends. Use `--all` to list all available backends, `info` to learn what one is and who made it, or the `install` and `uninstall` subcommands to manage them:

```bash
lemonade backends
lemonade backends --all
lemonade backends info SPEC
lemonade backends install SPEC [--force] [--source SOURCE]
lemonade backends uninstall SPEC
```

| Command | Description |
|--------|-------------|
| `lemonade backends` | List supported recipes and backends |
| `lemonade backends --all` | List all available recipes and backends |
| `lemonade backends info SPEC` | Show a backend's description, author, publisher, license, project page and status. Format: `recipe:backend` (e.g., `llamacpp:nathanw`) |
| `lemonade backends install SPEC` | Install a backend. Format: `recipe:backend` (e.g., `llamacpp:vulkan`) |
| `lemonade backends uninstall SPEC` | Uninstall a backend. Format: `recipe:backend` (e.g., `llamacpp:cpu`) |
| `lemonade backends install SPEC --force` | Bypass hardware filtering and attempt the install anyway |
| `lemonade backends install SPEC --source SOURCE` | Download this install from `github` or `modelscope`, overriding the server's `backend_source` for this install only |

**Notes:**
- Supported backends depend on your system and the recipe
- Use `lemonade backends --all` to list all available recipes and backends
- Each backend lists its tier and format. See [Backend Tiers and Formats](../api/lemonade.md#backend-tiers-and-formats) for what each value means.
- A backend's author wrote the engine; its publisher builds what Lemonade installs. They differ when, for example, `lemonade-sdk` builds ggml-org's llama.cpp for ROCm, or Donato Capitella (kyuz0) packages NathanW's llama.cpp fork as a container image.

**Examples:**

```bash
# List supported recipes and backends
lemonade backends

# List all available recipes and backends
lemonade backends --all

# See what the nathanw llamacpp backend is and who made it
lemonade backends info llamacpp:nathanw

# Install Vulkan backend for llamacpp
lemonade backends install llamacpp:vulkan

# Uninstall CPU backend for llamacpp
lemonade backends uninstall llamacpp:cpu

# Install FLM backend
lemonade backends install flm:npu

# Install an otherwise filtered backend
lemonade backends install llamacpp:rocm --force

# Install a backend from the ModelScope mirror without changing the config
lemonade backends install llamacpp:vulkan --source modelscope
```

## Options for launch

The `launch` command launches an agent and triggers model loading asynchronously. If no model is provided, launch prompts for recipe/model selection before starting the agent:

```bash
lemonade launch [AGENT] [--model MODEL_NAME] [options]
```

| Option/Argument | Description | Required |
|-----------------|-------------|----------|
| `AGENT` | Agent name to launch. Supported agents: `claude`, `codex`, `opencode`, `pi`, `junie`. If omitted, you will be prompted to select one. | No |
| `--model MODEL_NAME` | Model name to launch with. If omitted, you will be prompted to select one. | No |
| `--directory DIR` | Remote recipes directory used only if you choose recipe import at prompt | No |
| `--recipe-file FILE` | Remote recipe JSON filename used only if you choose recipe import at prompt | No |
| `--agent-args ARGS` | Custom arguments to pass directly to the launched agent process | `""` |

Codex-only option:

| Option/Argument | Description | Required |
|-----------------|-------------|----------|
| `--provider,-p [PROVIDER]` | Select provider name for Codex config; Lemonade does not read or modify `config.toml` (defaults to `lemonade`) | No |

Pi-only options:

| Option/Argument | Description | Required |
|-----------------|-------------|----------|
| `--mcp`, `--no-mcp` | Add or remove the `lemonade` server in pi's `mcp.json`, giving pi Lemonade's MCP tools. The choice is kept for later launches. Needs pi 1.0 or newer. | No |
| `--codemode` | Enable pi's `codemode` tool for this launch. Combine with `--mcp` so its scripts can call Lemonade's tools. Needs pi 1.1 or newer. | No |

**Notes:**
- The model load request is asynchronous: launch starts the agent immediately while loading continues in the background. The exception is `pi` with an automatic context size: launch waits for the load so it can give pi the size Lemonade picked.
- If a model is already provided, launch skips recipe import prompts.
- `--directory` and `--recipe-file` are only used for remote recipe import at prompt time.
- For local recipe files, run `lemonade import <LOCAL_RECIPE_JSON>` first, then launch with the imported model id.
- `--api-key` is propagated to the launched agent process.
- To run the agent on another device of your Lemonade Nexus mesh, pass the device's name or node id as the global `--host`, for example `lemonade --host "Gaming PC" launch pi`. The model list, the model load and the agent's requests then go through this computer's mesh port to that device's server, so the model loads and runs there. See [Target a mesh device](#target-a-mesh-device).
- Every agent receives the server URL with the scheme the CLI resolved: `https://` for an `https://` host or a mesh device, `http://` otherwise.
- For `codex`, launch now injects a Lemonade model provider by default so host/port settings are honored.
- `--provider` is accepted only by `lemonade launch codex` and is passed directly to Codex as `model_provider`; provider resolution/errors are handled by Codex.
- To customize recipe options (e.g. context size) for the launched model, configure them ahead of time with `lemonade load <model> ... --save-options`, or with `lemonade config set`.
- `--agent-args` is parsed and appended to the launched agent command.
- Supported agents: `claude`, `codex`, `opencode`, `pi`, `junie`
- `opencode` uses an auto-managed config file at `~/.config/opencode/opencode.json`.
- `pi` uses auto-managed config files at `~/.pi/agent/models.json` and `~/.pi/agent/settings.json` (honors `PI_CODING_AGENT_DIR`), plus `mcp.json` with `--mcp`. See [Pi](../integrations/pi.md).
- `junie` uses an auto-managed custom model profile at `~/.junie/models/lemonade.json` (honors `JUNIE_HOME`) and is launched with `--model custom:lemonade`.
- When no `--api-key` is provided, the generated `opencode`, `pi`, and `junie` providers use a default `apiKey` value of `lemonade`. With an API key, `pi`'s config references `${LEMONADE_API_KEY}`, which launch exports to pi, instead of storing the key.

**Examples:**

```bash
# Launch an agent with default model settings
lemonade launch claude --model Qwen3.5-0.8B-GGUF

# Launch codex using provider from your Codex config.toml (default provider: lemonade)
lemonade launch codex --model Qwen3.5-0.8B-GGUF -p

# Launch codex using a custom provider name from your Codex config.toml
lemonade launch codex --model Qwen3.5-0.8B-GGUF --provider my-provider

# Launch pi with Lemonade's MCP tools and codemode
lemonade launch pi --model Qwen3.5-35B-A3B-GGUF --mcp --codemode

# Launch junie against a local model (writes the custom:lemonade profile)
lemonade launch junie --model Qwen3.5-0.8B-GGUF

# Pass additional arguments directly to the agent
lemonade launch claude --model Qwen3.5-0.8B-GGUF --agent-args "--approval-mode never"

# Resume from previous session
lemonade launch codex --model Qwen3.5-0.8B-GGUF --agent-args "resume SESSION_ID"

lemonade launch claude --model Qwen3.5-0.8B-GGUF --agent-args "--resume SESSION_ID"

# Launch and allow optional prompt-driven recipe import using prefilled remote recipe flags
lemonade launch claude --directory coding-agents --recipe-file Qwen3.5-35B-A3B-NoThinking.json
```

## Options for status

The `status` command reports whether the server can be reached and, if it can, what it currently has loaded:

```bash
lemonade status [options]
```

| Option | Description | Default |
|--------|-------------|---------|
| `--json` | Emit machine-readable JSON instead of a table | off |

With `--json`, a single JSON object is written to stdout and nothing else. It carries `port`, `version`, `websocket_port`, and a `models` array that is present even when no model is loaded. Each entry reports `model_name`, `checkpoint`, `type`, `device`, `recipe`, `status`, `pinned`, `pid`, `backend_url`, and a `recipe_options` object holding the values the model was actually loaded with, so a `ctx_size` of `auto` appears here as a number. These field names do not change, but the keys inside `recipe_options` differ from one recipe to the next, so check that a key is present before reading it. If the server cannot be reached, stdout stays empty, the error goes to stderr, and the command exits with `1`.

```json
{
  "port": 13306,
  "version": "11.7.0",
  "websocket_port": 9000,
  "models": [
    {
      "model_name": "Qwen3.5-0.8B-GGUF",
      "checkpoint": "unsloth/Qwen3.5-0.8B-GGUF:Q4_K_M.gguf",
      "type": "llm", "device": "gpu", "recipe": "llamacpp",
      "recipe_options": { "ctx_size": 4096, "llamacpp_backend": "vulkan" },
      "status": "ready", "pinned": false, "pid": 30932,
      "backend_url": "http://127.0.0.1:8001/v1"
    }
  ]
}
```

## Options for cloud

The `cloud` command manages OpenAI-compatible cloud providers (Fireworks, OpenAI, OpenRouter, Together, etc.). Provider URLs persist in `lemond`'s `config.json`; API keys live in env vars (preferred) or `lemond`'s process memory and are never written to disk. See the [Cloud Offload guide](./configuration/cloud.md) for the full workflow.

```bash
lemonade cloud [install|uninstall|auth|clear|list]
```

### `cloud install`

Register a new cloud provider. Optional `--api-key` stores the key in process memory for the lifetime of the running `lemond`; for persistence across restarts, set `LEMONADE_<PROVIDER>_API_KEY` in `lemond`'s environment instead.

```bash
lemonade cloud install PROVIDER --base-url URL [--api-key KEY]
```

| Argument | Required | Description |
|----------|----------|-------------|
| `PROVIDER` | Yes | Short identifier (e.g. `fireworks`). Used as the model-name prefix. |
| `--base-url URL` | Yes | OpenAI-compatible base URL ending in `/v1` (or equivalent). |
| `--api-key KEY` | No | Optional. Stored in `lemond` process memory only. |
| `--allow-insecure-http` | No | Explicitly permit sending this provider's API key over `http://`. |
| `--auth-header-name HEADER` | No | Header carrying the API key. Default `Authorization`. |
| `--auth-header-prefix PREFIX` | No | Value prefix before the key. Default `Bearer `; pass `""` for none. |
| `--wire-format FORMAT` | No | `openai` (default) or `anthropic`. `anthropic` providers are reachable via `POST /v1/messages` only. |

Omitted options keep the provider's current setting, so re-running `cloud install` to change only the base URL won't reset a custom auth header.

Example:

```bash
lemonade cloud install fireworks --base-url https://api.fireworks.ai/inference/v1
```

Some gateways front an OpenAI-shaped API but expect the key in a differently-named header with no prefix:

```bash
lemonade cloud install acme --base-url https://gateway.example.com/v1 \
  --auth-header-name X-Api-Key --auth-header-prefix ""
```

### `cloud uninstall`

Remove a provider record and drop its discovered models from the catalog. The provider's env-var-based key (if any) is unaffected — only the persisted URL and any in-memory runtime key are cleared.

```bash
lemonade cloud uninstall PROVIDER
```

### `cloud auth`

Supply an API key for an installed provider at runtime. The key lives in `lemond`'s process memory only and is cleared on restart. If `LEMONADE_<PROVIDER>_API_KEY` is already set in `lemond`'s environment, this command refuses with a conflict error (env vars take precedence).

```bash
lemonade cloud auth PROVIDER [--api-key KEY]
```

With no `--api-key`, the command prompts for the key interactively (TTY only).

| Argument | Required | Description |
|----------|----------|-------------|
| `PROVIDER` | Yes | Installed provider name. |
| `--api-key KEY` | No | API key. If omitted, prompted on TTY. |

### `cloud clear`

Clear the in-memory runtime key for a provider. Any env-var key remains in effect.

```bash
lemonade cloud clear PROVIDER
```

### `cloud list`

Print every installed cloud provider with its base URL, the canonical env-var name, current auth status (`env_var_set`, `runtime_key_set`), and the number of models discovered. A non-default auth header or wire format is printed on its own line.

```bash
lemonade cloud list [--json]
```

| Option | Description | Default |
|--------|-------------|---------|
| `--json` | Emit the provider list as a JSON array instead of human-readable text | Human-readable text |

With `--json`, stdout is a JSON array of provider objects (the same `cloud.providers` payload from `/v1/system-info`). An empty installation emits `[]`. Fields include `name`, `base_url`, `allow_insecure_http`, `env_var`, `env_var_set`, `runtime_key_set`, and `models_discovered`. API keys are never included.

## Options for scan

The `scan` command scans for network beacons on the local network. Beacons are UDP broadcasts sent by Lemonade Server instances to announce their presence. This command listens for these beacons and displays any discovered servers. It then lists the Lemonade servers of your Lemonade Nexus mesh under **Nexus hosts**:

```bash
lemonade scan [options]
```

| Option | Description | Default |
|--------|-------------|---------|
| `--duration SECONDS` | Scan duration in seconds | `30` |

**Notes:**
- The scan listens on UDP port 13305 for beacon broadcasts
- Each beacon must contain `service`, `hostname`, and `url` fields in JSON format
- Duplicate beacons (same URL) are automatically filtered out
- The scan runs for the specified duration, collecting all beacons during that time
- **Nexus hosts** comes from the mesh status of the Lemonade server on this computer. Each line gives a device's name, node id, whether it is this device, online or offline, and its mesh port URL when this device can reach it. Use the name or node id as `--host` with any command (see [Target a mesh device](#target-a-mesh-device)). When the mesh is off, the mesh port is not running, or the local server cannot be read, the section says so instead.

```
Nexus hosts:
  - Laptop (self0001): this device, online, https://laptop.g1.lo.example.io:13306
  - Gaming PC (gpu00001): online, https://gaming-pc.g1.lo.example.io:13306
  - Mac mini (mini0001): offline
Target one with: lemonade --host "Gaming PC" <command>
```

**Examples:**

```bash
# Scan for beacons for the default duration (30 seconds)
lemonade scan

# Scan for beacons for a custom duration
lemonade scan --duration 5
```

## Options for telemetry

Dynamically toggle telemetry tracing on the server. This setting is applied immediately in-memory without requiring a server restart, but is not persisted to the server's `config.json` (meaning it will revert when the server restarts).

```bash
lemonade telemetry <on|off>
```

| Argument | Description |
|----------|-------------|
| `on`     | Enable telemetry tracing. |
| `off`    | Disable telemetry tracing. |

**Examples:**

```bash
# Enable telemetry tracing dynamically
lemonade telemetry on

# Disable telemetry tracing dynamically
lemonade telemetry off
```

## Options for bench

The `bench` command measures chat completion performance (TTFT, prefill throughput, and decode tokens-per-second) for one or more models across one or more installed backends, context sizes, and scenario workloads. It sends `POST /api/v1/chat/completions` requests and extracts timing data from the server response.

```
lemonade bench [options] MODEL_NAME [MODEL_NAME ...]
```

### Required Arguments

| Argument | Description |
|----------|-------------|
| `MODEL_NAME [MODEL_NAME ...]` | One or more registered model names to benchmark. The list of models will be deduplicated before starting the benchmark. |

### Options

| Option | Description | Default |
|--------|-------------|---------|
| `--backend BACKEND` | Backend to test (e.g., `vulkan`, `metal`, `cpu`). Repeat for multiple backends. | All installed backends |
| `--ctx-size SIZE` | Context size to test. Repeat for multiple sizes. | Model default, raised per scenario when a context target requires more |
| `--runs N` | Number of measurement runs per scenario | `3` |
| `--warmup N` | Number of warmup runs per scenario (not included in stats) | `0` |
| `--scenarios NAME\|CATEGORY` | Scenario name(s) or category (e.g. `chat`, `coding`, `long-context`). Use `all` to include every scenario. Repeat for multiple. | All scenarios except `long-context` |
| `--scenario-file FILE` | Load scenarios from a single JSON file | Default bundled scenarios |
| `--scenario-dir DIR` | Load all `.json` scenario files from a directory | — |
| `--json` | Output results as JSON instead of a table | Table output |
| `--output FILE` | Write results to file (in addition to stdout) | — |
| `--submit` | Submit results to the Lemonade benchmark service (implies `--json`). Cannot be combined with `--compare` | False |
| `--submit-file FILE` | Submit an already-saved benchmark JSON file. Cannot be combined with `--compare` | — |
| `--compare FILE` | Compare results against a previously saved JSON file | — |
| `--auto-pull` | Automatically pull the model if not downloaded | False |
| `--no-memory` | Disable VRAM/RAM tracking | Tracking enabled |
| `--no-reload` | Skip model reload between scenarios (faster, but prompt cache may skew results) | Model reloaded |
| `--response-log FILE` | Write response produced by the benchmark to a JSONL logfile, for later quality evaluation. | - |
| `--llamacpp-args ARGS` | Custom args for llama-server (e.g. `"-b 2048 -ub 1024"`). Repeat for multiple arg sets. | — |
| `--vllm-args ARGS` | Custom args for vllm-server. Repeat for multiple. | — |

**Preflight behavior:**
- Before benchmarking starts, `bench` validates that every requested model is available.
- If any model is missing or not downloaded and `--auto-pull` is not set, the command exits before running any scenario.
- With `--auto-pull`, `bench` pulls any missing/not-downloaded models first, then starts benchmarking.

**Timestamp behavior:**
- Top-level `timestamp` is the command invocation time.
- Each per-model result includes its own `timestamp` for when that model run started.

**Submitting results:**

`--submit` uploads the run to the Lemonade benchmark service and `--submit-file` uploads a benchmark JSON saved earlier with `--output`. The service answers with an id; `bench` prints a link to it so you can claim the results to your [bench.lemonade-server.ai](https://bench.lemonade-server.ai) account. Submission progress goes to stderr, so `--submit --json > results.json` still captures clean JSON.

### Scenario Files

Scenarios are defined in JSON files. Each file contains a `scenarios` array where each entry specifies a workload:

| Field | Type | Description |
|-------|------|-------------|
| `name` | string | Unique scenario name (required) |
| `category` | string | Category label for grouping (default: `"general"`) |
| `messages` | array | Chat messages in OpenAI format (required for text generation) |
| `input` | array | Chat messages in OpenAI format (required for embedding test) |
| `max_tokens` | int | Maximum output tokens (default: `128`) |
| `warmup_runs` | int | Override warmup runs for this scenario (default: `0`) |
| `measurement_runs` | int | Override measurement runs for this scenario (default: `3`) |
| `context` | object | Optional context expansion block (see below) |

#### Context Expansion

The optional `context` block generates large input contexts by repeating a filler string to a target token count. This is useful for benchmarking long-context performance (e.g., needle-in-a-haystack tests):

| Field | Type | Description |
|-------|------|-------------|
| `filler` | string | Text to repeat to build context |
| `target_tokens` | int | Target token count (~4 chars per token for English) |
| `position` | string | Where to place the question relative to filler: `"end"` (default), `"start"`, or `"middle"` |

When `context` is present, the user message content is replaced with the expanded text. The question (extracted from the user message) is positioned relative to the filler according to `position`. Without an explicit `--ctx-size`, bench rounds the target up to a suitable context size for that scenario. With an explicit `--ctx-size` sweep, scenarios needing more context are skipped at smaller sizes. Token counts are approximate and depend on the model tokenizer. If server-managed context selection is explicitly requested, the effective size may be unknown until the model is loaded.

#### Default Scenarios

Lemonade ships with a bundled set of scenarios (`bench_scenarios.json`) covering:
- **Chat** — Short and long conversational turns
- **Coding** — Code generation, explanation, and debugging
- **Long-context** — 32K, 64K, 128K context windows and multi-turn conversation memory
- **Embed** - Embeddings, converting text input into a vector

You can override these with `--scenario-file` or `--scenario-dir`.

**Note:** Long-context scenarios (`context-32k`, `context-64k`, `context-128k`, `context-multi-turn`) are excluded by default because they run very long. Use `--scenarios long-context` to include them. Embedding tests are also excluded by default but can be enabled with `--scenarios embed`. To enable all scenarios, regardless of type, runtime, or resource requirement use `--scenarios all`.

#### Vision Scenarios

Vision scenarios benchmark a multimodal model on image understanding tasks (e.g., transcription, captioning, visual Q&A). They are **not** part of the default scenario set, so you must opt in explicitly with `--scenarios vision` (or filter by a specific scenario name).

A vision scenario differs from a textgen scenario in a few ways:

| Field | Type | Description |
|-------|------|-------------|
| `category` | string | Must be `"vision"` (required, case-sensitive) |
| `image_path` | string | Path to the image file, relative to the scenario file (required, non-empty) |
| `messages` | array | Chat messages in OpenAI format (required) |
| `max_tokens` | int | Maximum output tokens (default: `1024`) |

Notes on behavior:

- `image_path` is **required** for vision scenarios. A missing or empty value is rejected at parse time.
- The image path is resolved **relative to the scenario file's directory** and must reside in that same directory. Absolute paths, `../` traversal, and paths into subdirectories beneath the scenario file are rejected.
- The image is base64-encoded and embedded into the **first `user` message** as an `image_url` data URI. Only a single image is supported; multiple user messages do not receive additional copies.
- Supported formats are `jpeg`/`jpg`, `png`, `webp`, and `gif`.
- The model must support vision (i.e., carry the `vision` label).
- Some models perform better with more tokens. Gemma4, for example, may perform better on text transcription tasks when run with `--image-max-tokens 1120 --image-min-tokens 1120 --ubatch-size 2048`. Consult the model card for additional parameter suggestions.

Here is an example scenario file that mirrors the bundled `bench_scenarios_vision.json`:

```json
{
  "scenarios": [
    {
      "name": "hello-world",
      "category": "vision",
      "image_path": "hello_world.jpg",
      "messages": [ {"role": "user", "content": "transcribe this image"} ],
      "max_tokens": 4096
    },
    {
      "name": "declaration-of-independence",
      "category": "vision",
      "image_path": "declaration.jpg",
      "messages": [ {"role": "user", "content": "transcribe this image"} ],
      "max_tokens": 4096
    }
  ]
}
```

Each entry pairs a descriptive scenario `name` with an `image_path` that points to an image file stored alongside the scenario file. To build your own data set, drop the image files next to the scenario JSON (so `image_path` is a bare filename) and reference them from `image_path`.

Run a vision benchmark against a vision-capable model with:

```
lemonade bench --scenario-file bench_scenarios_vision.json --scenarios vision Qwen2.5-VL-7B-GGUF
```

Vision scenarios are excluded by default both because they require a vision-capable model and because embedding and transferring image payloads adds overhead; opt in deliberately when benchmarking a multimodal model.


### Output

#### Table Output (default)

Results are printed as a table grouped by backend. Columns show TTFT (Time To First Token) and TPS (decode Tokens Per Second) with mean, min/max (or p50/p95 when `--runs >= 10`), PP t/s, and peak VRAM usage:

```
Benchmark: Qwen3-0.6B-GGUF
====================================================================================================

Backend: llamacpp/vulkan (ctx=4096)
----------------------------------------------------------------------------------------------------
Scenario            TTFT     min      max      PP t/s  TPS      min      max      VRAM (GB)
----------------------------------------------------------------------------------------------------
chat-short          45.2     42.1     48.3     1327.4  185.3    178.2    192.1    1.2
chat-long-output    48.7     46.5     51.2     1330.5  142.6    138.4    147.8    1.2
code-short          46.1     44.3     47.8     1296.8  168.9    162.3    175.4    1.2
```

For text generation, bench requests a stream with token usage and prefers the backend's phase rates. Without a backend prefill rate, `PP t/s` uses the number of uncached prompt tokens when known and the available prefill time or time to first output. Wall-clock time includes routing and network time. Without a backend decode rate or duration, bench estimates how many reported completion tokens arrived after the first read from the share of output bytes in later reads. It divides that estimate by the time from first to last output, excluding trailing metadata. Bench marks estimated rates with `~` and unavailable rates with `-`.

Embedding TPS divides the reported total token count by the end-to-end request time (`request_duration`). Neither embedding nor image generation reports prefill or decode rates.

For text streams, `--timeout` caps the request even if heartbeat messages keep arriving.

#### JSON Output

With `--json`, results are emitted as structured JSON. Use `--output FILE` to save them for later comparison with `--compare`.
The top-level JSON always includes a `models` array, even for single-model runs, so downstream tooling can handle a single schema for all benchmark results.
Each model result includes a `metrics_version`. Rate summaries omit unavailable samples and record the `method` and number of `samples` used. `--compare` reports a timing or throughput change only when both results use the same metric version and the same method for that metric.
Each scenario includes `duration_ms` stats (`mean`, `min`, `max`, `p50`, `p95`) representing end-to-end request time per run, and `pp_tps` stats with the same keys when the workload reported a prefill timing.

With `--response-log FILE`, the actual model output will be saved to the named destination as JSONL (one JSON object per line),
along with test parameters such as backend, model, scenario, and context size.

### Comparison Mode

Pass `--compare PREVIOUS.json` to compare current results against a saved JSON file. This shows percentage change in TTFT, prefill throughput, and TPS, plus VRAM delta.

Model matching behavior:
- Models are matched by model name.
- If a model exists in the current run but not in the previous run, it is reported as **new** and scenario deltas are left blank.
- If a model exists in the previous run but not in the current run, it is reported as **removed** in the model-set summary.
- Matched models get full per-scenario delta analysis.

```bash
# Save a baseline
lemonade bench --output baseline.json Qwen3-0.6B-GGUF

# Later, compare after a change
lemonade bench --compare baseline.json Qwen3-0.6B-GGUF

# Compare multiple models against a previous multi-model run
lemonade bench --compare baseline-multi.json Bonsai-1.7B Gemma-4-E4B Gemma3-4B
```

The comparison table marks each scenario as:
- **matched** — compared against previous data
- **new** — no previous data available
- **removed** — was in previous run but not in current
- **failed** — all measurement runs errored
- **prev_failed** — previous run errored, no baseline

**Note:** TTFT change > 0 means slower (worse). TPS and PP (prefill throughput) change > 0 means faster (better). PP is reported as `-` when either run lacks prefill data, for example when comparing against a file written by an older `lemonade`.

### Examples

```bash
# Benchmark with default scenarios and all installed backends
lemonade bench Qwen3-0.6B-GGUF

# Benchmark multiple models in one run. Note that Bonsai-4B is listed twice; it will only be tested once.
lemonade bench Bonsai-4B-gguf Gemma-4-E4B-it-GGUF Phi-4-mini-instruct-GGUF Qwen3-4B-GGUF Bonsai-4B-gguf Qwen3.5-4B-GGUF

# Benchmark specific backends and context sizes
lemonade bench --backend vulkan --backend cpu --ctx-size 4096 8192 Qwen3-0.6B-GGUF

# Run with custom scenarios
lemonade bench --scenario-file my-scenarios.json Qwen3-0.6B-GGUF

# Run only specific scenarios by name
lemonade bench --scenarios chat-short --scenarios code-debug Qwen3-0.6B-GGUF

# Run all scenarios in a category
lemonade bench --scenarios coding Qwen3-0.6B-GGUF

# Include long-context scenarios (excluded by default)
lemonade bench --scenarios all Qwen3-0.6B-GGUF

# Benchmark with custom backend arguments (e.g., different batch sizes)
lemonade bench --llamacpp-args "-b 1024" "-b 2048" Qwen3-0.6B-GGUF

# Save results as JSON
lemonade bench --json --output results.json Qwen3-0.6B-GGUF

# Compare against a previous run
lemonade bench --compare results.json Qwen3-0.6B-GGUF

# Run more measurement iterations for statistical significance
lemonade bench --runs 20 Qwen3-0.6B-GGUF
```

### Example Custom Scenario File

This is an example of a scenario which can be passed `--scenario-file`:

```json
{
  "scenarios": [
    {
      "name": "hello-world",
      "category": "chat",
      "messages": [
        { "role": "system", "content": "You are a helpful assistant." },
        { "role": "user", "content": "What is 2 + 2?" }
      ],
      "max_tokens": 10
    },
    {
      "name": "write-function",
      "category": "coding",
      "messages": [
        { "role": "system", "content": "You are a coding assistant." },
        { "role": "user", "content": "Write a Python function to reverse a string." }
      ],
      "max_tokens": 50
    },
    {
      "name": "needle-16k",
      "category": "long-context",
      "context": {
        "filler": "The project codename for the secret mission is Bluefin. This is a long filler text that will be repeated to build up a large context window for benchmarking. ",
        "target_tokens": 16000,
        "position": "middle"
      },
      "messages": [
        { "role": "user", "content": "What is the project codename mentioned in this text?" }
      ],
      "max_tokens": 20
    }
  ]
}
```

## Next Steps

The [Lemonade Server API documentation](../api/README.md) provides more information about the endpoints that the CLI interacts with. For details on model formats and recipes, see the [custom model guide](./configuration/custom-models.md).
