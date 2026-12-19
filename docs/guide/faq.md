# Lemonade Frequently Asked Questions

## Overview

### 1. **What is Lemonade and what does it include?**

   Lemonade is an open-source local LLM solution that:

   - Gets you started in minutes with one-click installers.
   - Auto-configures optimized inference engines for your PC.
   - Provides a convenient app to get set up and test out LLMs.
   - Provides LLMs through the OpenAI API standard, enabling apps on your PC to access them.

### 2. **What are the use cases for different audiences?**

   - **LLM Enthusiasts**: LLMs on your GPU or NPU with minimal setup, and connect to great apps listed [here](../integrations/README.md).
   - **Developers**: Integrate LLMs into apps using standard APIs with no device-specific code. See the [Server Integration Guide](../api/README.md).
   - **Agent Developers**: Use [GAIA](https://github.com/amd/gaia) to quickly develop local-first agents.

## Installation & Compatibility

### 1. **How do I install Lemonade SDK or Server?**

   Visit the [installation guide](./install/README.md) and click the options that apply to you.

### 2. **Which devices are supported?**

   👉 [Supported Configurations](https://github.com/lemonade-sdk/lemonade?tab=readme-ov-file#supported-configurations)

   For more information on AMD Ryzen AI NPU Support, see the section [Hybrid/NPU](#hybrid-and-npu-questions).

### 3. **Is Linux supported? What about macOS?**

   Yes, both Linux and macOS are supported!

   - **Linux**: Visit the [installation guide](./install/README.md) for installation instructions.
   - **macOS**: A macOS installer (.pkg) is available for Apple Silicon Macs. Visit the [installation guide](./install/README.md) to download. macOS support uses the llama.cpp backend with Metal acceleration.

   Visit the [Supported Configurations](https://github.com/lemonade-sdk/lemonade?tab=readme-ov-file#supported-configurations) section to see the support matrix for CPU, GPU, and NPU.

### 4. **How do I uninstall Lemonade Server? (Windows)**

   To uninstall Lemonade Server, use the Windows Add/Remove Programs menu.

   **Optional: Remove cached files**
   - Open File Explorer and navigate to `%USERPROFILE%\.cache`
   - Delete the `lemonade` folder if it exists
   - To remove downloaded models, delete the `huggingface` folder

## Models

### 1. **Where are models stored and how do I change that?**

   Lemonade uses three model locations:

   **Primary: Hugging Face Cache**

   Models downloaded through Lemonade are stored using the Hugging Face Hub specification. With `models_dir` left at `"auto"` and neither `HF_HUB_CACHE` nor `HF_HOME` set for the server (the macOS service sets `HF_HOME` itself), where that cache is depends on how Lemonade was installed:

   | Install | Default model location |
   |---|---|
   | macOS system install (`.pkg` or Homebrew cask, server run by launchd) | `/Library/Application Support/lemonade/hub` |
   | Linux `.deb`/`.rpm` (systemd service as the `lemonade` user) | `<home>/.cache/huggingface/hub`, where `<home>` is the `lemonade` user's home: `/var/lib/lemonade` for `.deb`, `/opt/var/lib/lemonade` when the `.rpm` creates the user. `getent passwd lemonade` shows it. |
   | Windows, macOS user install, standalone `lemond` | `~/.cache/huggingface/hub`, where `~` is your home directory |

   The macOS service sets `HF_HOME` to `/Library/Application Support/lemonade` in its launchd property list, so models land in `$HF_HOME/hub` there. This doesn't depend on `sudo` or on your user's home directory.

   For example, on a Windows or macOS user install, `Qwen/Qwen2.5-0.5B` is stored at `~/.cache/huggingface/hub/models--Qwen--Qwen2.5-0.5B`.

   To change it, set `models_dir` (see [Server Configuration](./configuration/README.md)), e.g. `lemonade config set models_dir="/path/to/models"`. This is the way to change it for a service install, and it persists. With `models_dir` left at `"auto"`, you can instead set the `HF_HOME` env var, which will store your models in `$HF_HOME/hub` (e.g., `$HF_HOME/hub/models--Qwen--Qwen2.5-0.5B`). Alternatively, you can set `HF_HUB_CACHE`, which takes precedence over `HF_HOME`, and your models will be in `$HF_HUB_CACHE` (e.g., `$HF_HUB_CACHE/models--Qwen--Qwen2.5-0.5B`). These variables must be set in the server's own environment: with a service install (launchd on macOS, systemd on Linux), setting them in your shell doesn't reach the server, and the macOS service sets `HF_HOME` itself in its launchd property list.

   With the Linux `.deb`/`.rpm` packages, the service runs with `ProtectHome=yes`, so a `models_dir` under `/home` is hidden from it and downloads there fail. Use a folder outside `/home` that the `lemonade` user can write, for example `/srv/lemonade/models`. The drop-in shown under [Imported models](./configuration/custom-models.md#imported-models-extra_models_dir) is read-only (`BindReadOnlyPaths`), so it isn't enough for `models_dir`.

   You can use the official Hugging Face Hub utility (`pip install huggingface-hub`) to manage models outside of Lemonade, e.g., `hf cache ls` will print all models and their sizes.

   **Secondary: Extra Models Directory (GGUF)**

   Lemonade Server can discover GGUF models from a secondary directory using the `extra_models_dir` option, so a library you already have works without downloading anything again. Suggested paths:

   - **LM Studio:** `~/.lmstudio/models`, or `C:\Users\You\.lmstudio\models` on Windows
   - **A Hugging Face cache:** `~/.cache/huggingface/hub`

   Set `extra_models_dir` (see [Server Configuration](./configuration/README.md)):

   ```bash
   lemonade config set extra_models_dir="/home/you/.lmstudio/models"
   ```

   With the Linux `.deb`/`.rpm` packages, a folder under `/home` is hidden from the server by default; see [the note under Imported models](./configuration/custom-models.md#imported-models-extra_models_dir) for the drop-in that exposes it.

   Any `.gguf` files in this directory, including its subdirectories, appear in Lemonade's model list in the `custom` category. For how they are named and how the folder layout selects the way they run, see [Imported models](./configuration/custom-models.md#imported-models-extra_models_dir).

   **FastFlowLM**

   FastFlowLM (FLM) has its own model management system. When you first install FLM the install wizard asks for a model directory, which is then saved to the `FLM_MODEL_PATH` environment variable on your system PATH. Models are stored in that directory. If you change the variable's value, newly downloaded models will be stored on the new path, but your prior models will still be at the prior path.

### 2. **What models are supported?**

   Lemonade supports a wide range of LLMs including LLaMA, DeepSeek, Qwen, Gemma, Phi, gpt-oss, LFM, and many more. Most GGUF models can also be added to Lemonade Server by users using the Model Manager interface in the app or the `pull` command on the CLI.

   👉 [Supported Models List](https://lemonade-server.ai/models.html)
   👉 [pull command](./cli.md#options-for-pull)

### 3. **How do I know what size model will work with my setup?**

   Model compatibility depends on your system's RAM, VRAM, and NPU availability. **The actual file size varies significantly between models** due to different quantization techniques and architectures.

   **To check if a model will work:**
   1. Visit the model's Hugging Face page (e.g., [`amd/Qwen2.5-7B-Chat-awq-g128-int4-asym-fp16-onnx-hybrid`](https://huggingface.co/amd/Qwen2.5-7B-Chat-awq-g128-int4-asym-fp16-onnx-hybrid)).
   2. Check the "Files and versions" tab to see the actual download size.
   3. Add ~2-4 GB overhead for KV cache, activations, and runtime memory.
   4. Ensure your system has sufficient RAM/VRAM.

### 4. **I'm looking for a model, but it's not listed in the Model Manager.**

   If a model isn't listed, it may not be compatible with your PC due to device or RAM limitations, or we just haven't added it to the `server_models.json` file yet.

   You can:

   - Add a custom model manually via the app's "Add a Model" interface or the [CLI pull command](./cli.md#options-for-pull). For advanced manual configuration, see the [Custom Model Configuration Guide](./configuration/custom-models.md).
   - Use a pull request to add the model to the built-in `server_models.json` file.
   - Request support by opening a [GitHub issue](https://github.com/lemonade-sdk/lemonade/issues).

   If you are sure that a model should be listed, but you aren't seeing it, you can `lemonade config set disable_model_filtering=true` in to show all models supported by Lemonade on any PC configuration. But please note, this can show models that definitely won't work on your system.

   Alternatively if you are attempting to use GTT on your dGPU then you can `lemonade config set enable_dgpu_gtt=true` to filter using the combined memory pool. Please note ROCM does not support splitting memory across multiple pools, vulkan is likely required for this usecase.

### 5. **Is there a script or tool to convert models to Ryzen AI NPU format?**

   Yes, there's a guide on preparing your models for Ryzen AI NPU:

   👉 [Model Preparation Guide](https://ryzenai.docs.amd.com/en/latest/oga_model_prepare.html)

### 6. **What's the difference between GGUF and ONNX models?**

   - **GGUF**: Used with llama.cpp backend, supports CPU, and GPU via Vulkan or ROCm.
   - **ONNX**: Used with OnnxRuntime GenAI, supports NPU and NPU+iGPU Hybrid execution.

## Inference Behavior & Performance

### 1. **Can Lemonade print out stats like tokens per second?**

   Yes! Lemonade Server exposes a `/stats` endpoint that returns performance metrics from the most recent completion request:

   ```bash
   curl http://localhost:13305/api/v1/stats
   ```

   Or, use `lemonade config set log_level=debug` to enable debug logging, or `lemonade logs` to view logs.

### 2. **How does Lemonade's performance compare to llama.cpp?**

   Lemonade supports llama.cpp as a backend, so performance is similar when using the same model and quantization.

### 3. **How can ROCm performance be improved for my use case?**

   File a detailed issue on TheRock repo for support: https://github.com/ROCm/TheRock

### 4. **How should dedicated GPU RAM be allocated on Strix Halo**

   **Linux**

   Please see the official AMD guidance [here](https://rocm.docs.amd.com/en/latest/how-to/system-optimization/strixhalo.html).

   **Windows**

   Strix Halo PCs can have up to 128 GB of unified RAM and Windows allows the user to allocate a portion of this to dedicated GPU RAM.

   We suggest setting dedicated GPU RAM to `64/64 (auto)`.

   > Note: On Windows, the GPU can access both unified RAM and dedicated GPU RAM, but the CPU is blocked from accessing dedicated GPU RAM. For this reason, allocating too much dedicated GPU RAM can interfere with model loading, which requires the CPU to access a substantial amount unified RAM.


## Hybrid and NPU Questions

### 1. **Does LLM inference with the NPU only work on Windows?**

   Today, NPU-only inference on Linux is available via FastFlowLM, see the guide [here](https://lemonade-server.ai/flm_npu_linux.html).

   At the moment, Ryzen AI SW's implementation of NPU and hybrid inference is currently supported only on Windows.

### 2. **I loaded a hybrid model, but the NPU is barely active. Is that expected?**

   Yes. In hybrid mode:

   - The NPU handles prompt processing.
   - The GPU handles token generation.
   - If your prompt is short, the NPU finishes quickly. Try a longer prompt to see more NPU activity.

### 3. **Does Lemonade work on older AMD processors or non-Ryzen AI systems?**

   Yes! Lemonade supports multiple execution modes:

   - **AMD Ryzen 7000/8000/200 series**: GPU acceleration via llama.cpp + Vulkan backend
   - **AMD Ryzen AI MAX+ (Strix Halo) on Linux**: in addition to the above, the experimental `vllm:rocm` backend is supported on gfx1151; the same bundle also installs on AMD Instinct MI300X (gfx942) and MI350 (gfx950) (see [vLLM configuration](configuration/vllm.md))
   - **Systems with Radeon GPUs**: Yes
   - **Any x86 CPU**: Yes
   - **Intel/NVIDIA systems**: CPU inference, with GPU support via the llama.cpp + Vulkan backend

   While you won't get NPU acceleration on non-Ryzen AI 300 systems, you can still benefit from GPU acceleration and the OpenAI-compatible API.

### 4. **Is the NPU on the AMD Ryzen AI 7000/8000/200 series going to be supported for LLM inference?**

   No inference engine providers have plans to support NPUs prior to Ryzen AI 300-series, but you can still request this by filing an issue on their respective GitHubs:
      - Ryzen AI SW: https://github.com/amd/ryzenai-sw
      - FastFlowLM: https://github.com/ROCm/FastFlowLM

### 5. **How do I know what model architectures are supported by the NPU?**

   AMD publishes pre-quantized and optimized models in their Hugging Face collections:

   - [Ryzen AI NPU Models](https://huggingface.co/collections/amd/ryzenai-15-llm-npu-models-6859846d7c13f81298990db0)
   - [Ryzen AI Hybrid Models](https://huggingface.co/collections/amd/ryzenai-15-llm-hybrid-models-6859a64b421b5c27e1e53899)

   To find the architecture of a specific model, click on any model in these collections and look for the "Base model" field, which will show you the underlying architecture (e.g., Llama, Qwen, Phi).

### 6. **How can I get better performance from the NPU?**

   Make sure that you've put the NPU in "Turbo" mode to get the best results. This is done by opening a terminal window and running the following commands:

   ```cmd
   cd C:\Windows\System32\AMD
   .\xrt-smi configure --pmode turbo
   ```

## Remote Access

### 1. **How do I run Lemonade Server on one PC and access it from another?**

   Lemonade supports running the server on one machine while using the app from another machine on the same network.

   For detailed instructions and security considerations, see [Remote Server Connection](./configuration/README.md#remote-server-connection).

## Customization

### 1. **How do I use my own llama.cpp or whisper.cpp binaries?**

   Lemonade Server allows you to use custom `llama-server` or `whisper-server` binaries instead of the bundled ones by setting environment variables to the full path of your binary.

   👉 [Custom Backend Binaries](./configuration/README.md)

## TTS

### 1. **What voices are supported?**

Lemonade supports most of the voices listed in [Kokoro-82M VOICES](https://huggingface.co/hexgrad/Kokoro-82M/blob/main/VOICES.md). OpenAI voices can be selected from a default list, while other voices must be entered manually via text.

### 2. **Can voices be mixed?**

Yes, two voices can be mixed using the following format: `af_jessica.5+af_kore.4`

### 3. **I entered a voice, but no audio is playing?**

Some voices are not supported yet. If you manually enter a voice name instead of selecting one from the default list, and that voice is not supported, a muted audio will be generated.

## Support & Roadmap

### 1. **What if I encounter installation or runtime errors?**

   Check the Lemonade Server logs via the App or tray icon. Common issues include model compatibility or outdated versions.

   👉 [Open an Issue on GitHub](https://github.com/lemonade-sdk/lemonade/issues)

### 2. **Lemonade is missing a feature I really want. What should I do?**

   Open a feature request on GitHub. We're actively shaping the roadmap based on user feedback.

### 3. **Do you plan to share a roadmap?**

   Yes! Check out the project README:

   👉 [Lemonade Roadmap](https://github.com/lemonade-sdk/lemonade#project-roadmap)
