# Multi-Model Specification

Lemonade Server supports loading multiple models simultaneously. Each model runs in its own WrappedServer instance, and a set of rules governs when WrappedServers are evicted or kept in memory.

## Eviction Logic

### Max Loaded Models

The `--max-loaded-models N` argument controls how many WrappedServers can be in memory per type slot. The same limit applies to every model type. Use `-1` for unlimited (no LRU eviction).

Models are categorized into five types:
- `llm`: Chat and completion models (default type)
- `embedding`: Models with the `embedding` label
- `reranking`: Models with the `reranking` label
- `transcription`: Models with the `transcription` label (e.g., Whisper)
- `image`: Models with the `image` label (e.g., Stable Diffusion)

The default value is `1`, meaning one model of each type can be loaded simultaneously.

Examples:
- `--max-loaded-models 3` → up to 3 LLMs, 3 embedding, 3 reranking, 3 transcription, 3 image
- `--max-loaded-models 5` → up to 5 of each type
- `--max-loaded-models -1` → unlimited (no eviction based on slot count)

ModelInfo and WrappedServer include an explicit enum field for tracking the model type. This field is used throughout the codebase (e.g., in `llamacpp_server.cpp`) to adjust settings based on model type.

### Least Recently Used Cache

When loading a new WrappedServer of a given TYPE:
1. If a slot is available for that TYPE, the new WrappedServer loads without evicting existing ones.
2. If no slot is available, the least-recently-used WrappedServer of that TYPE is evicted first.

Each WrappedServer maintains a timestamp of its most recent access. The following operations update this timestamp:
- WrappedServer load start and completion
- Inference request start and completion (chat/completions, completions, responses, embedding, reranking)

### Error Handling

If a WrappedServer load fails (with exceptions noted below), the WrappedServers of every type that are neither pinned nor answering a request are evicted, and the load is re-attempted once.

**Exceptions:** Nothing more is evicted and the load is not re-attempted when:
- a file was not found on disk;
- the configuration is wrong for what was asked;
- the backend can never run on this machine: it exited with 126, 127 or 132 (cannot be executed, program or shared library not found, illegal instruction), or the Windows equivalents.

When no WrappedServer could be evicted, the load is not re-attempted, because it would have no more memory than before.

These rules start when the load fails. A full slot (see above) or an exclusive device is cleared before the backend starts, so that eviction has already happened and is not undone.

### NPU Exclusivity

Only one model can occupy the NPU at a time. The following recipes use the NPU:
- `ryzenai-llm`
- `flm`

When loading a WrappedServer with an NPU recipe, any existing NPU-using WrappedServer is evicted regardless of type or `--max-loaded-models` settings.

> Note: CPU and GPU have no inherent model limit beyond available RAM. Since RAM usage is not tracked, the error handling policy (evict idle, unpinned models and retry) serves as the fallback mechanism.

**Recipe to Device Mapping:**
| Recipe | Device(s) |
|--------|-----------|
| `llamacpp` | gpu |
| `ryzenai-llm` | npu |
| `flm` | npu |

ModelInfo and WrappedServer include a bitmask enum field for tracking target devices, enabling checks like `if (model.device & Device::NPU)`.

## Concurrency

1. **Busy WrappedServers are protected:** A WrappedServer actively fulfilling an inference request cannot be evicted until it finishes. Pending loads queue indefinitely.

2. **Serialized loading:** Only one WrappedServer loads at a time. Eviction decisions are made when a queued load begins (not when it enters the queue).

3. **Auto-load protection:** When a WrappedServer is auto-loaded for an inference request, the request executes before that WrappedServer becomes eligible for eviction.
   - Auto-load: If an inference request arrives for an unloaded model, Lemonade loads a WrappedServer for that model, then forwards the request.
