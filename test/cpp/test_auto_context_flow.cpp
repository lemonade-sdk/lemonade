#include <lemon/auto_tune.h>

#include <cmath>
#include <cstdio>
#include <cstdint>
#include <chrono>
#include <filesystem>
#include <fstream>

using namespace lemon;

static int failures = 0;
static void check(bool passed, const char* expression, int line) {
    if (!passed) {
        std::fprintf(stderr, "%d: %s failed\n", line, expression);
        ++failures;
    }
}
#define CHECK(expr) check((expr), #expr, __LINE__)

static ModelInfo fixture(const char* recipe, double size_gib, DeviceType device) {
    ModelInfo info;
    info.model_name = "auto-context-test";
    info.recipe = recipe;
    info.size = size_gib;
    info.device = device;
    info.max_context_window = 32768;
    info.gguf.architecture = "llama";
    info.gguf.block_count = 32;
    info.gguf.key_length = 128;
    info.gguf.value_length = 128;
    info.gguf.head_count_kv = 256;
    return info;
}

static int64_t resolve(const ModelInfo& info, double free_gib,
                       bool bounded_swa = false,
                       double kv_bytes_ratio = 1.0) {
    return compute_auto_context_size(info, free_gib, false, false, -1.0,
                                     bounded_swa, kv_bytes_ratio);
}

int main() {
    // A positive estimate must not be increased to the 4k load-policy floor.
    // 3 GiB weights + 1.5 GiB reserves + 1200 * 128 KiB KV = 4.646484375 GiB.
    const auto short_ctx = fixture("llamacpp", 3.0, DEVICE_GPU);
    CHECK(resolve(short_ctx, 4.646484375) == 1200);

    // Multi-GPU layer split: a 4090 + 5090 with 3 + 4 GiB occupied (21 + 28 GiB
    // free). Each device keeps 1 GiB headroom + 1 GiB workspace; weights and KV
    // are placed once, in whole layers (one may be stranded per boundary).
    const auto near = [](double a, double b) { return std::abs(a - b) < 1e-6; };
    // 32k would cap both estimates; give the model room to show the split.
    auto split_model = fixture("llamacpp", 20.0, DEVICE_GPU);
    split_model.max_context_window = 262144;
    const AutoContextGpuSplit fit_split{{28.0, 21.0}, 32, true};
    const auto single_budget = estimate_auto_context_budget(
        28.0, 20.0, 128.0 * 1024.0, true, false);
    const auto split_budget = estimate_auto_context_budget(
        49.0, 20.0, 128.0 * 1024.0, true, false, false, -1.0, &fit_split);
    CHECK(single_budget.reserve_gib == 2.0);
    CHECK(near(split_budget.kv_gib, 45.0 / (1.0 + 1.0 / 32.0) - 20.0));
    CHECK(near(split_budget.model_gib + split_budget.kv_gib + split_budget.reserve_gib, 49.0));
    CHECK(split_budget.kv_gib > single_budget.kv_gib);
    CHECK(compute_auto_context_size(split_model, 49.0, false, false, -1.0,
                                    false, 1.0, &fit_split) > resolve(split_model, 28.0));

    // With --fit off the 21 GiB device can receive ceil(33 * 21 / 49) = 15 blocks.
    const AutoContextGpuSplit proportional{{28.0, 21.0}, 32, false};
    const auto proportional_budget = estimate_auto_context_budget(
        49.0, 20.0, 128.0 * 1024.0, true, false, false, -1.0, &proportional);
    CHECK(near(proportional_budget.kv_gib, 19.0 * 32.0 / 15.0 - 20.0));
    CHECK(proportional_budget.kv_gib < split_budget.kv_gib);
    const AutoContextGpuSplit lopsided_fit{{28.0, 2.5}, 32, true};
    const AutoContextGpuSplit lopsided_proportional{{28.0, 2.5}, 32, false};
    CHECK(estimate_auto_context_budget(30.5, 20.0, 128.0 * 1024.0, true, false, false, -1.0,
                                       &lopsided_fit).kv_gib > 5.0);
    CHECK(estimate_auto_context_budget(30.5, 20.0, 128.0 * 1024.0, true, false, false, -1.0,
                                       &lopsided_proportional).kv_gib == 0.0);

    // Only 1 GiB remains for the first block after reserves on a 3 GiB GPU.
    const AutoContextGpuSplit tiny_first{{3.0, 192.0}, 32, false};
    CHECK(near(estimate_split_auto_context_budget(tiny_first, 20.0, 128.0 * 1024.0, false).kv_gib,
               32.0 - 20.0));

    // 6/196 exceeds 1/33: two blocks must fit in the remaining 4 GiB.
    for (const auto& split : {AutoContextGpuSplit{{6.0, 190.0}, 32, false},
                              AutoContextGpuSplit{{190.0, 6.0}, 32, false}}) {
        const auto budget = estimate_split_auto_context_budget(split, 20.0, 1024.0 * 1024.0, false);
        CHECK(budget.max_tokens == (4 * 32 / 2 - 20) * 1024);
        const auto draft = estimate_split_auto_context_budget(split, 20.0, 1024.0 * 1024.0, true);
        CHECK(near(draft.kv_gib, (4.0 - AUTO_CTX_SPECULATIVE_WORKSPACE_GIB) * 32 / 2 - 20));
    }

    const AutoContextGpuSplit busy{{24.0, 0.0}, 32, true};
    CHECK(compute_auto_context_size(split_model, 24.0, false, false, -1.0,
                                    false, 1.0, &busy) == 0);
    CHECK(resolve(split_model, 0.0) == AUTO_CTX_FALLBACK);

    // A draft model is not split: its workspace is charged once, not per GPU.
    const auto speculative_split = estimate_auto_context_budget(
        49.0, 20.0, 128.0 * 1024.0, true, true, false, -1.0, &fit_split);
    CHECK(near(speculative_split.kv_gib, 44.75 / (1.0 + 1.0 / 32.0) - 20.0));

    // A unified GPU or a single device ignores the split description.
    const AutoContextGpuSplit one_device{{28.0}, 32, true};
    CHECK(estimate_auto_context_budget(28.0, 20.0, 128.0 * 1024.0, true, false, false, -1.0,
                                       &one_device).kv_gib == single_budget.kv_gib);
    CHECK(estimate_auto_context_budget(49.0, 20.0, 128.0 * 1024.0, true, false, true, -1.0,
                                       &fit_split).kv_gib ==
          estimate_auto_context_budget(49.0, 20.0, 128.0 * 1024.0, true, false, true).kv_gib);

    // vLLM tensor parallel: even shards bounded by the smallest GPU, no layer
    // granularity. One 15 GiB GPU cannot hold 20 GiB of weights; two can.
    const AutoContextGpuSplit tensor_parallel{{15.0, 15.0}, 0, false};
    CHECK(near(estimate_auto_context_budget(30.0, 20.0, 128.0 * 1024.0, true, false, false,
                                            -1.0, &tensor_parallel).kv_gib, 26.0 - 20.0));
    CHECK(estimate_auto_context_budget(15.0, 20.0, 128.0 * 1024.0, true, false).kv_gib == 0.0);
    auto vllm_model = fixture("vllm", 20.0, DEVICE_GPU);
    vllm_model.max_context_window = 262144;
    CHECK(compute_auto_context_size(vllm_model, 30.0, false, false, -1.0, false, 1.0,
                                    &tensor_parallel) > resolve(vllm_model, 15.0));

    // A second GPU must not change auto context when one GPU already
    // accommodates the complete advertised window.
    auto small_window = split_model;
    small_window.max_context_window = 4096;
    CHECK(compute_auto_context_size(small_window, 49.0, false, false, -1.0,
                                    false, 1.0, &fit_split) == resolve(small_window, 28.0));

    // The actual production estimator must still exploit Gemma4's bounded
    // KV cache rather than charge all sliding layers for every token.
    auto gemma = fixture("llamacpp", 7.75, DEVICE_GPU);
    gemma.model_name = "Gemma4-test-GGUF";
    gemma.max_context_window = 262144;
    gemma.labels = {"mtp"};
    gemma.gguf.architecture = "gemma4";
    gemma.gguf.block_count = 48;
    gemma.gguf.key_length = 512;
    gemma.gguf.value_length = 512;
    gemma.gguf.key_length_swa = 256;
    gemma.gguf.value_length_swa = 256;
    gemma.gguf.sliding_window = 1024;
    gemma.gguf.sliding_window_pattern.clear();
    gemma.gguf.head_count_kv_per_layer.clear();
    gemma.gguf.head_count_kv = 0;
    for (int i = 0; i < 48; ++i) {
        const bool sliding = i % 6 != 5;
        const int heads = sliding ? 8 : 1;
        gemma.gguf.sliding_window_pattern.push_back(sliding);
        gemma.gguf.head_count_kv_per_layer.push_back(heads);
        gemma.gguf.head_count_kv += heads;
    }
    const auto full_kv = resolve(gemma, 31.8, false);
    const auto bounded_kv = resolve(gemma, 31.8, true);
    CHECK(full_kv > 0 && full_kv < 100000);
    CHECK(bounded_kv == 262144);

    // Flint: 35 SWA / 14 dense layers, explicit GGUF pattern, 513-cell window.
    // The old unbounded curve artificially limits context on a 32 GiB card.
    auto flint = fixture("llamacpp", 20.0, DEVICE_GPU);
    flint.gguf.architecture = "flint";
    flint.max_context_window = 262144;
    flint.gguf.block_count = 49;
    flint.gguf.key_length = 128;
    flint.gguf.value_length = 128;
    flint.gguf.sliding_window = 513;
    flint.gguf.head_count_kv = 196;
    flint.gguf.head_count_kv_per_layer.assign(49, 4);
    flint.gguf.sliding_window_pattern.assign(49, true);
    for (int i = 0; i < 14; ++i)
        flint.gguf.sliding_window_pattern[static_cast<size_t>(i * 3)] = false;
    CHECK(resolve(flint, 31.8, false) < 131072);
    CHECK(resolve(flint, 31.8, true) == 262144);

    // Qwen3.8 27B: 16 full-attention groups, MTP, Q8 K/V. The format flags
    // must affect the runtime estimator, not just the llama-server invocation.
    auto qwen = fixture("llamacpp", 17.0, DEVICE_GPU);
    qwen.max_context_window = 262144;
    qwen.gguf.block_count = 65;
    qwen.gguf.head_count_kv = 260;
    qwen.gguf.key_length = 256;
    qwen.gguf.value_length = 256;
    qwen.gguf.full_attention_interval = 4;
    qwen.labels = {"mtp"};
    const double q8 = auto_context_llamacpp_kv_bytes_ratio(
        "llamacpp", "--chat-template-kwargs '{\"preserve_thinking\":true}' "
        "--parallel 1 --spec-type draft-mtp -ctk q8_0 -ctv q8_0 -fa on",
        nullptr, nullptr);
    CHECK(q8 == 17.0 / 32.0);
    CHECK(resolve(qwen, 31.8, false) < 262144);
    CHECK(resolve(qwen, 31.8, false, q8) == 262144);

    // The registry device is GPU for every llama.cpp model, including CPU runs.
    const auto gpu_model = fixture("llamacpp", 3.0, DEVICE_GPU);
    CHECK(auto_context_device(gpu_model, "llamacpp", "cpu", "") == DEVICE_CPU);
    CHECK(auto_context_device(gpu_model, "llamacpp", "vulkan", "none") == DEVICE_CPU);
    CHECK(auto_context_device(gpu_model, "llamacpp", "vulkan", "") == DEVICE_GPU);
    CHECK(auto_context_device(gpu_model, "llamacpp", "rocm", "ROCm0") == DEVICE_GPU);
    CHECK(auto_context_llamacpp_device("llamacpp", "", "none") == "none");
    CHECK(auto_context_llamacpp_device("llamacpp", "auto", "none") == "none");
    CHECK(auto_context_llamacpp_device("llamacpp", "Vulkan0", "none") == "Vulkan0");
    CHECK(auto_context_llamacpp_device("llamacpp", "", nullptr).empty());
    CHECK(auto_context_llamacpp_device("vllm", "", "none").empty());
    const auto npu_model = fixture("flm", 3.0, DEVICE_NPU);
    CHECK(auto_context_device(npu_model, "flm", "", "") == DEVICE_NPU);

    // Recipes with uses_ctx_size=false (such as loom and cloud) manage their
    // own context window; auto-tune must not run or inject a synthetic ctx_size.
    for (const char* recipe : {"loom", "cloud"}) {
        ModelInfo fixed_ctx;
        fixed_ctx.model_name = std::string("fixed-ctx-") + recipe;
        fixed_ctx.recipe = recipe;
        fixed_ctx.size = 19.3;
        fixed_ctx.device = DEVICE_GPU;
        fixed_ctx.max_context_window = 262144;
        RecipeOptions opts(recipe, nlohmann::json::object());
        CHECK(resolve_auto_ctx_size(opts, fixed_ctx) == -2);
    }

    return failures ? 1 : 0;
}
