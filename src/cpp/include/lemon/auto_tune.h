#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <iomanip>
#include <optional>
#include <sstream>
#include <system_error>
#include <lemon/auto_context_budget.h>
#include <lemon/backends/backend_descriptor_registry.h>
#include <lemon/backends/backend_ops.h>
#include <lemon/backends/backend_registry.h>
#include <lemon/backends/backend_utils.h>
#include <lemon/backends/llamacpp/llamacpp_rulehead.h>
#include <lemon/backends/vllm/vllm_arg_resolver.h>
#include <lemon/gguf_reader.h>
#include <lemon/gpu_memory_selection.h>
#include <lemon/llamacpp_multi_gpu.h>
#include <lemon/models/model_info.h>
#include <lemon/parallel_requests.h>
#include <lemon/swa_cache_profile.h>
#include <lemon/system_info.h>
#include <lemon/system_metrics_platform.h>
#include <lemon/utils/aixlog.hpp>
#include <lemon/utils/json_utils.h>
#include <lemon/utils/path_utils.h>
#include <lemon/vulkan_devices.h>

namespace lemon {

// Minimum context size for embedding models (applied as a floor after auto-resolution)
constexpr int64_t EMBEDDING_CTX_SIZE = 8192;

// Fallback context size when auto-resolution cannot be computed
constexpr int64_t AUTO_CTX_FALLBACK = 4096;

// Hard cap on context size when the model's max context window is unknown.
// No modern model supports less than this, and it prevents runaway allocation.
constexpr int64_t AUTO_CTX_UNKNOWN_MAX = 32768;

/// Estimate KV cache bytes-per-token from model size when GGUF metadata is unavailable.
/// Assumes F16 KV cache, 16 KV heads, 128 head-dim across all model sizes.
/// 16 KV heads is a conservative upper bound (most models use 2–8 with GQA).
///
/// Formula: layers × 16(kv_heads) × 128(head_dim) × 2[F16] × 2[K+V] = layers × 8192
///   <1B   (12 layers)  → ~128 KB/token
///   ~3B   (28 layers)  → ~224 KB/token
///   ~7B   (32 layers)  → ~256 KB/token
///   ~14B  (40 layers)  → ~320 KB/token
///   ~32B  (64 layers)  → ~512 KB/token
///   ~70B  (80 layers)  → ~640 KB/token
///   ~100B+ (96 layers) → ~768 KB/token
static double estimate_kv_bytes_per_token_from_model_size(double model_size_gb) {
    // Layer count scales with model size; 16 KV heads assumed uniformly.
    if (model_size_gb < 1.0) {
        // Tiny model (< 1B)
        return 128.0 * 1024.0;  // 128 KB/token (12 layers)
    } else if (model_size_gb < 3.0) {
        // ~3B class
        return 224.0 * 1024.0;  // 224 KB/token (28 layers)
    } else if (model_size_gb < 8.0) {
        // ~7B class
        return 256.0 * 1024.0;  // 256 KB/token (32 layers)
    } else if (model_size_gb < 16.0) {
        // ~14B class
        return 320.0 * 1024.0;  // 320 KB/token (40 layers)
    } else if (model_size_gb < 32.0) {
        // ~32B class
        return 512.0 * 1024.0; // 512 KB/token (64 layers)
    } else if (model_size_gb < 64.0) {
        // ~70B class
        return 640.0 * 1024.0; // 640 KB/token (80 layers)
    } else {
        // 100B+
        return 768.0 * 1024.0; // 768 KB/token (96 layers)
    }
}

/// Get the amount of memory currently in use by the platform.
/// For GPU: VRAM in use. For CPU/NPU: system RAM in use.
/// Returns 0.0 if not measurable.
static double get_used_memory_gb(DeviceType device_type) {
    auto metrics = create_metrics_platform();
    if (!metrics) return 0.0;

    if (device_type & DEVICE_GPU) {
        double vram_used = metrics->get_vram_usage_gb();
        if (vram_used > 0) return vram_used;
    }

    // CPU / NPU / fallback: system RAM in use
    double ram_used = metrics->get_memory_usage_gb();
    if (ram_used > 0) return ram_used;

    return 0.0;
}

/// Extract available memory (in GB) for the device targeted by the model.
/// GPU  → VRAM (+ GTT for iGPU) minus currently-used VRAM
/// CPU  → system RAM minus currently-used RAM
/// NPU  → system RAM minus currently-used RAM
inline double get_available_memory_gb(DeviceType device_type,
                                      GpuMemoryVendor gpu_vendor = GpuMemoryVendor::Any,
                                      const std::string& gpu_device = "",
                                      const std::string& gpu_backend = "",
                                      bool* unified_gpu_out = nullptr,
                                      bool* memory_known_out = nullptr,
                                      double* physical_free_gb_out = nullptr,
                                      double* carveout_free_gb_out = nullptr) {
    if (unified_gpu_out) *unified_gpu_out = false;
    if (memory_known_out) *memory_known_out = false;
    if (physical_free_gb_out) *physical_free_gb_out = -1.0;
    if (carveout_free_gb_out) *carveout_free_gb_out = 0.0;
    auto si = create_system_info();

    // GPU recipes: use VRAM
    if (device_type & DEVICE_GPU) {
        auto amd_igpu = si->get_amd_igpu_device();
        auto amd_dgpus = si->get_amd_dgpu_devices();
        auto nvidia_gpus = si->get_nvidia_gpu_devices();
        auto apple_gpu = si->get_apple_silicon_device();
        const char* cuda_visible_devices_env = std::getenv("CUDA_VISIBLE_DEVICES");
        const std::optional<std::string> cuda_visible_devices =
            cuda_visible_devices_env
                ? std::optional<std::string>(cuda_visible_devices_env)
                : std::nullopt;
        std::vector<GPUInfo> intel_dgpus;
        bool other_vulkan_dgpu = true;
        if (gpu_memory_target_is_vulkan(gpu_backend, gpu_device)) {
            const auto vulkan_devices = query_intel_dgpu_host_vulkan_devices();
            const char* visible_env = std::getenv("GGML_VK_VISIBLE_DEVICES");
            intel_dgpus = intel_dgpus_from_vulkan(vulkan_devices, visible_env);
            other_vulkan_dgpu = vulkan_shows_other_dgpu(vulkan_devices, visible_env);
        }
        auto pool = select_gpu_memory_pool(gpu_vendor,
                                           amd_igpu, amd_dgpus, nvidia_gpus, apple_gpu,
                                           gpu_device,
                                           cuda_visible_devices,
                                           intel_dgpus,
                                           other_vulkan_dgpu);
        if (pool.total_gb > 0) {
            if (unified_gpu_out) *unified_gpu_out = pool.unified;
            double gpu_used_gb = pool.used_gb;
            // The metrics only cover AMD and NVIDIA GPUs.
            if (!pool.unified && pool.vendor != GpuMemoryVendor::Intel &&
                (!std::isfinite(gpu_used_gb) || gpu_used_gb < 0.0)) {
                auto metrics = create_metrics_platform();
                if (metrics) gpu_used_gb = metrics->get_vram_usage_gb();
            }
            double physical_total_gb = pool.physical_total_gb;
            const double ram_used_gb = pool.unified
                ? get_used_memory_gb(DEVICE_CPU) : -1.0;
            if (pool.unified &&
                (pool.vendor == GpuMemoryVendor::Amd || physical_total_gb <= 0.0)) {
                // AMD GTT is a mapping limit, not physical RAM. For other
                // unified GPUs, preserve a fallback when the pool lacks a total.
                auto metrics = create_metrics_platform();
                physical_total_gb = metrics ? metrics->get_memory_total_gb() : 0.0;
            }
            std::optional<double> available_gpu_gb;
            if (pool.unified && pool.vendor == GpuMemoryVendor::Amd &&
                gpu_memory_spans_amd_heaps(gpu_backend, gpu_device, nvidia_gpus)) {
                const auto split = auto_context_available_split_gpu_gib(
                    pool.dedicated_gb, pool.dedicated_used_gb,
                    pool.total_gb - pool.dedicated_gb, pool.shared_used_gb,
                    physical_total_gb, ram_used_gb);
                if (split) {
                    available_gpu_gb = split->available_gib;
                    if (carveout_free_gb_out) *carveout_free_gb_out = split->carveout_gib;
                    LOG(DEBUG, "AutoTune") << "get_available_memory_gb: AMD iGPU dedicated="
                                           << std::fixed << std::setprecision(2)
                                           << pool.dedicated_gb << " GB (used="
                                           << pool.dedicated_used_gb << "), shared="
                                           << (pool.total_gb - pool.dedicated_gb)
                                           << " GB (used=" << pool.shared_used_gb
                                           << "), RAM total=" << physical_total_gb
                                           << " GB used=" << ram_used_gb << " GB ";
                }
            }
            if (!available_gpu_gb) {
                available_gpu_gb = auto_context_available_gpu_gib(
                    pool.total_gb, gpu_used_gb, pool.unified,
                    physical_total_gb, ram_used_gb);
            }
            if (!available_gpu_gb) {
                LOG(DEBUG, "AutoTune")
                    << "get_available_memory_gb: no reliable GPU/RAM usage; using context fallback";
                return 0.0;
            }
            if (memory_known_out) *memory_known_out = true;
            if (physical_free_gb_out &&
                (!pool.unified || pool.vendor == GpuMemoryVendor::Amd)) {
                // The CPU can hold non-offloaded layers on either UMA or a dGPU.
                double total_ram_gb = physical_total_gb;
                if (total_ram_gb <= 0.0) {
                    auto metrics = create_metrics_platform();
                    if (metrics) total_ram_gb = metrics->get_memory_total_gb();
                }
                const double used_ram_gb = pool.unified
                    ? ram_used_gb : get_used_memory_gb(DEVICE_CPU);
                // The metrics API also returns 0 when RAM usage is unknown.
                if (std::isfinite(total_ram_gb) && total_ram_gb > 0.0 &&
                    std::isfinite(used_ram_gb) && used_ram_gb > 0.0)
                    *physical_free_gb_out = (std::max)(0.0, total_ram_gb - used_ram_gb);
            }
            const double available = *available_gpu_gb;
            LOG(DEBUG, "AutoTune") << "get_available_memory_gb: GPU (" << pool.label
                                   << ") total=" << std::fixed << std::setprecision(2)
                                   << pool.total_gb << " GB, used=" << gpu_used_gb
                                   << " GB → " << available << " GB available" << " ";
            return available;
        }

        if (gpu_vendor != GpuMemoryVendor::Any) {
            LOG(DEBUG, "AutoTune") << "get_available_memory_gb: selected GPU vendor unavailable";
            return 0.0;
        }

    }

    // CPU / NPU: use system RAM
    const double used_gb = get_used_memory_gb(device_type);
    // Apple Silicon: the full unified-memory pool (total physical RAM) is reported
    // as virtual_gb on the Apple Silicon device.
    auto apple = si->get_apple_silicon_device();
    if (apple.available && apple.virtual_gb > 0) {
        if (memory_known_out) *memory_known_out = true;
        double available = (std::max)(0.0, apple.virtual_gb - used_gb);
        LOG(DEBUG, "AutoTune") << "get_available_memory_gb: CPU/NPU (Apple Silicon unified) total="
                               << std::fixed << std::setprecision(2) << apple.virtual_gb
                               << " GB, used=" << used_gb
                               << " GB → " << available << " GB available"  << " ";
        return available;
    }

    if (auto metrics = create_metrics_platform()) {
        const double physical_total_gb = metrics->get_memory_total_gb();
        const double ram_used_gb = metrics->get_memory_usage_gb();
        if (physical_total_gb > 0 && ram_used_gb > 0) {
            if (memory_known_out) *memory_known_out = true;
            double available = (std::max)(0.0, physical_total_gb - ram_used_gb);
#ifdef __linux__
            if (const auto cgroup_free_gb = auto_context_cgroup_free_gib()) {
                LOG(DEBUG, "AutoTune") << "get_available_memory_gb: cgroup free="
                                       << std::fixed << std::setprecision(2)
                                       << *cgroup_free_gb << " GB ";
                available = (std::min)(available, *cgroup_free_gb);
            }
#endif
            LOG(DEBUG, "AutoTune") << "get_available_memory_gb: CPU/NPU (physical RAM) total="
                                   << std::fixed << std::setprecision(2) << physical_total_gb
                                   << " GB, used=" << ram_used_gb
                                   << " GB → " << available << " GB available"  << " ";
            return available;
        }
    }

    // On unified-memory systems (APU), the iGPU vram_gb + virtual_gb approximates system RAM
    auto amd_igpu = si->get_amd_igpu_device();
    if (amd_igpu.available && amd_igpu.vram_gb + amd_igpu.virtual_gb > 0) {
        if (memory_known_out) *memory_known_out = true;
        double total_gb = amd_igpu.vram_gb + amd_igpu.virtual_gb;
        double available = (std::max)(0.0, total_gb - used_gb);
        LOG(DEBUG, "AutoTune") << "get_available_memory_gb: CPU/NPU (AMD iGPU proxy) total="
                               << std::fixed << std::setprecision(2) << total_gb
                               << " GB, used=" << used_gb
                               << " GB → " << available << " GB available"  << " ";
        return available;
    }

    // Try to get system RAM from dGPU virtual memory (GTT) as a proxy
    auto amd_dgpus = si->get_amd_dgpu_devices();
    for (const auto& gpu : amd_dgpus) {
        if (gpu.available && gpu.virtual_gb > 0) {
            if (memory_known_out) *memory_known_out = true;
            double available = (std::max)(0.0, gpu.virtual_gb - used_gb);
            LOG(DEBUG, "AutoTune") << "get_available_memory_gb: CPU/NPU (AMD dGPU GTT proxy) total="
                                   << std::fixed << std::setprecision(2) << gpu.virtual_gb
                                   << " GB, used=" << used_gb
                                   << " GB → " << available << " GB available"  << " ";
            return available;
        }
    }

    LOG(DEBUG, "AutoTune") << "get_available_memory_gb: could not determine memory, returning 0.0";
    return 0.0;  // Could not determine
}
inline int64_t compute_auto_context_size(const ModelInfo& model_info,
                                          double available_memory_gb,
                                          bool is_embedding,
                                          bool unified_gpu,
                                          double physical_free_gb,
                                          bool bounded_swa,
                                          double kv_bytes_ratio,
                                          const AutoContextGpuSplit* gpu_split = nullptr) {
    // A split must earn its context from the budget. Only the single pool may fall back.
    const int64_t fallback = gpu_split ? 0 : is_embedding ? EMBEDDING_CTX_SIZE :
        (model_info.max_context_window > 0
             ? (std::min)(model_info.max_context_window, AUTO_CTX_FALLBACK)
             : AUTO_CTX_FALLBACK);
    if (available_memory_gb <= 0 && physical_free_gb < 0.0) {
        LOG(DEBUG, "AutoTune") << "compute_auto_context_size: " << model_info.model_name
                               << " — not enough memory, returning " << fallback << " ";
        return fallback;
    }

    // KV cache bytes per token
    double kv_bytes_per_token = 0;
    double kv_cache_scale = 1.0;
    bool estimated = false;

    // Try exact GGUF metadata first
    int64_t block_count = model_info.gguf.block_count;
    int64_t head_count_kv = model_info.gguf.head_count_kv;
    int64_t key_length = model_info.gguf.key_length;

    if (block_count > 0 && head_count_kv > 0 && key_length > 0) {
        kv_bytes_per_token = compute_weighted_kv_cache_bytes_per_token(
            model_info.gguf, &kv_cache_scale);
        if (kv_cache_scale < 1.0) {
            estimated = true;  // mark as architecture-adjusted
        }
        // Log precise SWA head breakdown when raw arrays are available
        // (and both arrays have matching lengths so per-layer indexing is safe)
        if (model_info.gguf.key_length_swa > 0 &&
            model_info.gguf.key_length_swa < model_info.gguf.key_length &&
            !model_info.gguf.head_count_kv_per_layer.empty() &&
            !model_info.gguf.sliding_window_pattern.empty() &&
            model_info.gguf.head_count_kv_per_layer.size() == model_info.gguf.sliding_window_pattern.size()) {
            int64_t swa_heads = 0, full_heads = 0;
            for (size_t i = 0; i < model_info.gguf.head_count_kv_per_layer.size(); ++i) {
                if (model_info.gguf.sliding_window_pattern[i])
                    swa_heads += model_info.gguf.head_count_kv_per_layer[i];
                else
                    full_heads += model_info.gguf.head_count_kv_per_layer[i];
            }
            if (swa_heads > 0 || full_heads > 0) {
                LOG(DEBUG, "AutoTune") << "  SWA head breakdown: swa_heads="
                                       << swa_heads << ", full_heads="
                                       << full_heads << " ";
            }
        }
    } else {
        // GGUF metadata missing — estimate from model size
        const bool encoder_model = model_info.type == ModelType::EMBEDDING ||
                                   model_info.type == ModelType::RERANKING;
        kv_bytes_per_token = estimate_bert_encoder_kv_bytes_per_token(
            model_info.gguf, encoder_model);
        if (kv_bytes_per_token <= 0.0) {
            kv_bytes_per_token = estimate_kv_bytes_per_token_from_model_size(model_info.size);
        }
        estimated = true;
    }

    // The only optimized layouts are architectures for which the selected
    // backend really constructs a bounded llama_kv_cache_iswa.
    std::optional<BoundedSwaProfile> swa_profile;
    if (bounded_swa) {
        swa_profile = compute_bounded_swa_profile(model_info.gguf, model_info.recipe);
        if (swa_profile) {
            kv_bytes_per_token = (std::max)(kv_bytes_per_token,
                                            swa_profile->unbounded_bytes_per_token());
        }
    }
    if (kv_bytes_per_token <= 0) {
        return fallback;
    }

    // The GGUF slope and bounded SWA profile above assume F16 K and V.
    // Scale only trustworthy block-aligned symmetric GGUF layouts, never a
    // model-size heuristic or a backend-owned working-set estimate. Capture
    // the original F16 slope for MTP's potentially separate draft cache.
    const double f16_kv_bytes_per_token = kv_bytes_per_token;
    double main_kv_ratio = 1.0;
    if (model_info.recipe == "llamacpp" && block_count > 0 &&
        head_count_kv > 0 && key_length > 0 && key_length % 32 == 0 &&
        (model_info.gguf.value_length <= 0 ||
         model_info.gguf.value_length == key_length) &&
        (model_info.gguf.key_length_swa <= 0 ||
         model_info.gguf.key_length_swa % 32 == 0) &&
        (model_info.gguf.value_length_swa <= 0 ||
         model_info.gguf.value_length_swa == model_info.gguf.key_length_swa)) {
        main_kv_ratio = kv_bytes_ratio;
        kv_bytes_per_token *= main_kv_ratio;
    }

    // Include all known model artifacts, not just the registry-reported size.
    // The mmproj and speculative draft files are separately loaded and can be
    // large. Local file_size also covers stale/rounded registry model sizes.
    auto file_gib = [](const std::string& path) -> double {
        if (path.empty()) return 0.0;
        std::error_code ec;
        auto bytes = std::filesystem::file_size(utils::path_from_utf8(path), ec);
        return ec ? 0.0 : static_cast<double>(bytes) / BYTES_PER_GIB;
    };
    const std::string mmproj_path = model_info.resolved_path("mmproj");
    const std::string draft_path = model_info.resolved_path("draft");
    // refresh_on_disk_size() includes every resolved artifact in info.size.
    // The separately resolved files must NOT be charged a second time.
    const double model_weight_gb = auto_context_total_weights_gib(
        model_info.size, file_gib(model_info.resolved_path()),
        file_gib(mmproj_path), file_gib(draft_path));
    if (model_weight_gb <= 0.0)
        return fallback;

    const bool uses_mtp = std::find(model_info.labels.begin(), model_info.labels.end(),
                                    "mtp") != model_info.labels.end();
    const bool speculative = uses_mtp || !model_info.checkpoint("draft").empty();
    if (uses_mtp) {
        // Draft MTP cache can remain F16 even when main K/V use q8_0.
        kv_bytes_per_token += f16_kv_bytes_per_token *
            (AUTO_CTX_MTP_KV_MULTIPLIER - 1.0);
    }
    if (!draft_path.empty()) {
        GgufMetadata draft_metadata;
        if (read_gguf_metadata(draft_metadata, draft_path)) {
            const double draft_kv = compute_weighted_kv_cache_bytes_per_token(draft_metadata);
            if (draft_kv > 0.0) kv_bytes_per_token += draft_kv;
        } else {
            kv_bytes_per_token *= AUTO_CTX_UNKNOWN_DRAFT_KV_MULTIPLIER;
        }
    }

    // Preserve all existing runtime and memory reserves. Only the KV fitting
    // curve changes: full-attention and draft KV grow with context, while the
    // SWA cache is capped at its actual (conservatively padded) cell count.
    // The fixed SWA storage and the unbounded KV slope use the same dtype.
    // In particular, never subtract F16 SWA bytes from Q8_0 total KV bytes.
    const double swa_bytes_per_cell = swa_profile
        ? swa_profile->swa_bytes_per_cell * main_kv_ratio *
              (uses_mtp ? AUTO_CTX_MTP_KV_MULTIPLIER : 1.0) : 0.0;
    const int64_t model_limit = (std::max)(
        model_info.max_context_window > 0 ? model_info.max_context_window : AUTO_CTX_UNKNOWN_MAX,
        is_embedding ? int64_t(EMBEDDING_CTX_SIZE) : int64_t(0));
    const auto budget = estimate_auto_context_budget(
        available_memory_gb, model_weight_gb,
        kv_bytes_per_token, (model_info.device & DEVICE_GPU) != 0,
        speculative, unified_gpu, physical_free_gb, gpu_split);
    const double full_slope = swa_profile
        ? (std::max)(0.0, kv_bytes_per_token - swa_bytes_per_cell) : kv_bytes_per_token;
    double extra_workspace_gib = 0.0;
    if (swa_profile) {
        const double max_swa_gib = swa_bytes_per_cell *
            static_cast<double>(swa_profile->swa_cells(model_limit)) / BYTES_PER_GIB;
        const auto& policy = !(model_info.device & DEVICE_GPU) ? AUTO_CTX_HOST_RESERVE
            : unified_gpu ? AUTO_CTX_UNIFIED_GPU_RESERVE : AUTO_CTX_DISCRETE_GPU_RESERVE;
        extra_workspace_gib = (std::max)(0.0,
            policy.compute_workspace.estimate(model_weight_gb + max_swa_gib) -
            policy.compute_workspace.estimate(model_weight_gb));
        // Every device of a split holds compute buffers for its share of SWA cells.
        if ((model_info.device & DEVICE_GPU) && !unified_gpu && gpu_split &&
            gpu_split->device_free_gib.size() > 1)
            extra_workspace_gib *= static_cast<double>(gpu_split->device_free_gib.size());
    }
    // Backends such as DS4 may stream weights: their ops owns the resident
    // working-set estimate. Do not charge the full checkpoint twice.
    const std::optional<double> backend_kv_gib =
        backends::ops_for(model_info.recipe)->auto_context_kv_budget_gib(
            model_info, available_memory_gb);
    const int64_t max_ctx_from_memory = backend_kv_gib.has_value()
        ? auto_context_tokens_from_kv_gib(*backend_kv_gib, kv_bytes_per_token)
        : swa_profile
        ? bounded_swa_context_limit(*swa_profile,
                                    (std::max)(0.0, budget.kv_gib - extra_workspace_gib),
                                    full_slope, swa_bytes_per_cell, model_limit)
        : budget.max_tokens;
    const double fixed_swa_gib = swa_profile && max_ctx_from_memory > 0
        ? static_cast<double>(swa_profile->swa_cells(max_ctx_from_memory)) *
          swa_bytes_per_cell / BYTES_PER_GIB : 0.0;
    // Only unknown/zero capacity uses the legacy fallback here. Positive
    // estimates remain exact; the minimum-load policy belongs to admission.
    if (max_ctx_from_memory <= 0) {
        LOG(DEBUG, "AutoTune") << "compute_auto_context_size: "
                               << model_info.model_name
                               << " — no estimated KV capacity, returning "
                               << fallback;
        return fallback;
    }

    const int64_t runtime_minimum = is_embedding ? EMBEDDING_CTX_SIZE : 0;
    const int64_t ctx_size = auto_context_clamp_tokens(
        max_ctx_from_memory, model_info.max_context_window,
        AUTO_CTX_UNKNOWN_MAX, runtime_minimum);
    if (ctx_size <= 0) {
        LOG(DEBUG, "AutoTune") << "compute_auto_context_size: " << model_info.model_name
                               << " — budget fits " << max_ctx_from_memory
                               << " tokens, runtime requires " << runtime_minimum;
        return fallback;
    }

    LOG(DEBUG, "AutoTune") << "compute_auto_context_size: " << model_info.model_name
                           << " — GGUF: " << model_info.gguf.architecture
                           << ", blocks=" << block_count << ", kv_heads=" << head_count_kv
                           << ", key_len=" << key_length
                           << ", swa_layers=" << model_info.gguf.swa_layer_count
                           << ", scale=" << std::fixed << std::setprecision(2) << kv_cache_scale
                           << " | kv_cache=" << std::fixed << std::setprecision(2)
                           << (kv_bytes_per_token / (1024.0 * 1024.0)) << " MB/token"
                           << (estimated ? " (est)" : "")
                           << " | memory: " << available_memory_gb << " GiB free, "
                           << model_weight_gb << " GiB model, "
                           << fixed_swa_gib << " GiB fixed SWA KV, "
                           << budget.reserve_gib << " GiB runtime reserve, "
                           << budget.kv_gib << " GiB for KV"
                           << " | ctx=" << max_ctx_from_memory << " → " << ctx_size << " ";
    return ctx_size;
}

/// An encoder SystemOne decision model has no KV cache to grow, so its context
/// is its trained window. Causal decision models (openjev, lev, kev) keep a KV
/// cache and declare windows up to 262144 tokens, so they size their context
/// like any LLM.
inline bool is_encoder_decision_model(const ModelInfo& model_info) {
    return has_label(model_info.labels, "systemone") && !model_info.gguf.causal_attention &&
           model_info.max_context_window > 0;
}

/// See llamacpp_rulehead.h. Its GGUF declares the base model's 128000-token
/// window, not what the router trained on.
inline bool is_rule_head_router_model(const ModelInfo& model_info) {
    return !model_info.checkpoint("rulehead").empty();
}

/// llama-server reads LLAMA_ARG_DEVICE when it is started without --device.
inline std::string auto_context_llamacpp_device(
    const std::string& recipe, const std::string& device,
    const char* device_env = std::getenv("LLAMA_ARG_DEVICE")) {
    const bool unset = device.empty() || device == "auto";
    return recipe == "llamacpp" && unset && device_env ? device_env : device;
}

/// The registry device is per recipe, so it stays GPU when llama.cpp runs on
/// the CPU. Context must then be sized from system RAM.
inline DeviceType auto_context_device(const ModelInfo& model_info,
                                      const std::string& recipe,
                                      const std::string& backend,
                                      const std::string& device) {
    if (recipe == "llamacpp" && (gpu_memory_ascii_lower(backend) == "cpu" ||
                                 gpu_memory_ascii_lower(device) == "none")) {
        return DEVICE_CPU;
    }
    return model_info.device;
}

namespace auto_tune_detail {

inline int64_t resolve_auto_ctx_size_for(const RecipeOptions& effective_options,
                                         const ModelInfo& model_info,
                                         const AutoContextGpuSplit* gpu_split) {
    const std::string recipe = effective_options.get_recipe().empty()
        ? model_info.recipe
        : effective_options.get_recipe();
    if (const auto* desc = backends::descriptor_for(recipe);
        desc != nullptr && !desc->uses_ctx_size) {
        return -2;
    }

    json ctx_json = effective_options.get_option("ctx_size");
    int64_t ctx_size = ctx_json.is_number() ? ctx_json.get<int64_t>() : -1;

    if (ctx_size != -1) {
        return -2;  // Explicit value, no auto-resolution needed
    }

    if (is_encoder_decision_model(model_info)) {
        return model_info.max_context_window;
    }

    if (is_rule_head_router_model(model_info)) {
        return backends::llamacpp::RULE_HEAD_ROUTER_CTX_SIZE;
    }

    bool is_embedding = (model_info.type == ModelType::EMBEDDING);
    std::string backend;
    std::string device;
    const json backend_json = effective_options.get_option(recipe + "_backend");
    const json device_json = effective_options.get_option(recipe + "_device");
    if (backend_json.is_string()) backend = backend_json.get<std::string>();
    if (device_json.is_string()) device = device_json.get<std::string>();
    device = auto_context_llamacpp_device(recipe, device);
    const json llama_args = effective_options.get_option("llamacpp_args");
    const std::string llama_args_str = llama_args.is_string()
        ? llama_args.get<std::string>() : "";
    bool ctx_unified_gpu = false;
    bool memory_known = false;
    double physical_free_gb = -1.0;
    double carveout_free_gb = 0.0;
    ModelInfo sized_info = model_info;
    sized_info.device = auto_context_device(model_info, recipe, backend, device);
    double available_gb = 0.0;
    if (gpu_split) {
        for (double free_gib : gpu_split->device_free_gib) available_gb += free_gib;
    } else {
        available_gb = get_available_memory_gb(
            sized_info.device, gpu_memory_vendor_for_target(backend, device), device,
            backend, &ctx_unified_gpu, &memory_known, &physical_free_gb, &carveout_free_gb);
    }
    // The OS-visible RAM excludes the carve-out, but a full offload can use it.
    if (physical_free_gb >= 0.0 &&
        auto_context_llamacpp_full_offload(recipe, llama_args_str,
                                           model_info.gguf.block_count)) {
        physical_free_gb += carveout_free_gb;
    }

    if (const auto tokens = backends::ops_for(recipe)->auto_context_tokens(
            model_info, effective_options, available_gb, physical_free_gb)) {
        return *tokens;
    }

    if (available_gb <= 0) {
        if (gpu_split) return 0;
        const int64_t fallback = is_embedding ? EMBEDDING_CTX_SIZE :
            (model_info.max_context_window > 0
                ? (std::min)(model_info.max_context_window, AUTO_CTX_FALLBACK)
                : AUTO_CTX_FALLBACK);
        LOG(DEBUG, "AutoTune") << "resolve_auto_ctx_size: "
                               << model_info.model_name
                               << " — no available memory budget, returning "
                               << fallback;
        return fallback;
    }

    const json hrx_args = effective_options.get_option("hrx_args");
    const bool bounded_swa = bounded_swa_runtime_compatible_for_recipe(
        recipe, llama_args_str,
        hrx_args.is_string() ? hrx_args.get<std::string>() : "", backend);
    const double kv_bytes_ratio = auto_context_llamacpp_kv_bytes_ratio(
        recipe, llama_args_str);
    int64_t result = compute_auto_context_size(sized_info, available_gb,
                                               is_embedding, ctx_unified_gpu,
                                               physical_free_gb, bounded_swa, kv_bytes_ratio,
                                               gpu_split);
    LOG(DEBUG, "AutoTune") << "resolve_auto_ctx_size: " << model_info.model_name
                           << (gpu_split ? " (layer split)" : "")
                           << " → ctx_size=" << result;
    return result;
}

} // namespace auto_tune_detail

/// The devices a managed llama.cpp GPU build will split this model over, with
/// their free memory, or nullopt when the split cannot be known exactly (then
/// the single-pool estimate stays authoritative). Reads the installed CUDA
/// archive; never installs or probes a backend, so option previews may call it.
inline std::optional<LlamacppSplitMemory> auto_context_llamacpp_split(
        const RecipeOptions& options, const ModelInfo& model_info,
        bool* pending_cuda_install = nullptr) {
    const std::string recipe = options.get_recipe().empty()
        ? model_info.recipe : options.get_recipe();
    if (recipe != "llamacpp" || model_info.type != ModelType::LLM ||
        !(model_info.device & DEVICE_GPU) || model_info.gguf.block_count < 2 ||
        is_encoder_decision_model(model_info) || is_rule_head_router_model(model_info))
        return std::nullopt;
    const json ctx = options.get_option("ctx_size");
    if (ctx.is_number() && ctx.get<int64_t>() != -1) return std::nullopt;
    const json backend_json = options.get_option("llamacpp_backend");
    const LlamacppGpuApi api = llamacpp_gpu_api(
        backend_json.is_string() ? backend_json.get<std::string>() : "");
    if (api == LlamacppGpuApi::None || api == LlamacppGpuApi::Metal) return std::nullopt;

    const json args = options.get_option("llamacpp_args");
    const std::string custom_args = args.is_string() ? args.get<std::string>() : "";
    const auto fit = llamacpp_layer_split_fit_mode(custom_args);
    if (!fit || !auto_context_llamacpp_full_offload(recipe, custom_args,
                                                    model_info.gguf.block_count))
        return std::nullopt;

    const json device_json = options.get_option("llamacpp_device");
    std::string device = device_json.is_string() ? device_json.get<std::string>() : "";
    if (device == "auto") device.clear();
    bool inherited_device = false;
    if (device.empty()) {
        if (const char* inherited = std::getenv("LLAMA_ARG_DEVICE"); inherited && *inherited) {
            device = inherited;
            inherited_device = true;
        }
    }
    // The launcher translates only an explicit Lemonade CUDA UUID selection.
    if (inherited_device && has_cuda_uuid_selection(device)) return std::nullopt;

    try {
        // CUDA checks for external binaries when reading its managed asset marker.
        if ((api == LlamacppGpuApi::Rocm || api == LlamacppGpuApi::Vulkan) &&
            !backends::BackendUtils::find_external_backend_binary(
                recipe, llamacpp_multi_gpu_lower(backend_json.get<std::string>())).empty())
            return std::nullopt;
        auto si = create_system_info();
        LlamacppGpuInventory inventory;
        inventory.nvidia = si->get_nvidia_gpu_devices();
        inventory.amd_igpu = si->get_amd_igpu_device();
        inventory.amd_dgpus = si->get_amd_dgpu_devices();
#ifdef _WIN32
        inventory.hip_ordinals_are_visible = true;
#endif
        if (api == LlamacppGpuApi::Vulkan) {
#ifdef __linux__
            std::vector<std::string> dirs = {"/etc/vulkan/icd.d"};
            const char* home = std::getenv("HOME");
            const auto add_home = [&](const char* name, const char* suffix) {
                if (const char* root = std::getenv(name); root && *root)
                    dirs.push_back(std::string(root) + "/vulkan/icd.d");
                else if (home && *home)
                    dirs.push_back(std::string(home) + suffix + "/vulkan/icd.d");
            };
            const auto add_dirs = [&](const char* name, const char* defaults) {
                const char* paths = std::getenv(name);
                std::istringstream roots(paths && *paths ? paths : defaults);
                for (std::string root; std::getline(roots, root, ':'); )
                    if (!root.empty()) dirs.push_back(root + "/vulkan/icd.d");
            };
            add_home("XDG_CONFIG_HOME", "/.config");
            add_dirs("XDG_CONFIG_DIRS", "/etc/xdg");
            add_home("XDG_DATA_HOME", "/.local/share");
            add_dirs("XDG_DATA_DIRS", "/usr/local/share:/usr/share");
            const auto env_value = [](const char* name) -> std::optional<std::string> {
                const char* value = std::getenv(name);
                return value ? std::optional<std::string>(value) : std::nullopt;
            };
            auto override_files = env_value("VK_DRIVER_FILES");
            if (!override_files) override_files = env_value("VK_ICD_FILENAMES");
            const auto drivers = llamacpp_vulkan_drivers(
                dirs, override_files, env_value("VK_ADD_DRIVER_FILES"),
                std::getenv("VK_LOADER_DRIVERS_SELECT"), std::getenv("VK_LOADER_DRIVERS_DISABLE"));
            inventory.vulkan_nvidia = drivers.nvidia;
            inventory.vulkan_amd = drivers.amd;
#endif
            const json info = SystemInfoCache::get_system_info_with_cache();
            if (info.contains("devices") && info["devices"].contains("intel_gpu") &&
                info["devices"]["intel_gpu"].is_array())
                inventory.other_discrete = info["devices"]["intel_gpu"].size();
#ifndef __linux__
            // Windows lists an Intel iGPU as a Vulkan device too, and it is not detected.
            inventory.other_discrete = (std::max)(inventory.other_discrete, std::size_t{1});
#endif
        }
        LlamacppGpuEnv env = LlamacppGpuEnv::from_process();
        LlamacppGpuFilter compatible;
        if (api == LlamacppGpuApi::Cuda) {
            const auto arch = backends::BackendUtils::get_installed_llamacpp_cuda_asset_arch();
            if (arch.empty()) {
                // A first install can reveal the SM set. Never size from unverified devices.
                if (pending_cuda_install && inventory.nvidia.size() >= 2 &&
                    backends::BackendUtils::find_external_backend_binary(recipe, "cuda").empty()) {
                    const auto candidate = select_llamacpp_split_memory(api, inventory, device, env);
                    *pending_cuda_install = candidate &&
                        candidate->device_count() <= static_cast<std::size_t>(model_info.gguf.block_count);
                }
                return std::nullopt;
            }
            const auto indices = SystemInfo::get_cuda_device_indices_for_arch(arch);
            if (indices.size() < 2) return std::nullopt;
            // Same rule as BackendUtils::apply_cuda_env_vars at native launch.
            if (!env.cuda_visible_devices && device.empty()) {
                const auto mask = SystemInfo::get_cuda_visible_devices_for_arch(arch, true);
                if (!mask.empty()) env.cuda_visible_devices = mask;
            }
            compatible = [indices](const GPUInfo& gpu) {
                return std::find(indices.begin(), indices.end(), gpu.index) != indices.end();
            };
        } else if (api == LlamacppGpuApi::Rocm) {
            // The ROCm archive / TheRock runtime is built for one gfx family.
            const std::string family = SystemInfo::rocm_asset_family(SystemInfo::get_rocm_arch());
            if (family.empty()) return std::nullopt;
            compatible = [family](const GPUInfo& gpu) {
                const std::string arch = identify_rocm_arch_from_name(gpu.name);
                return !arch.empty() && SystemInfo::rocm_asset_family(arch) == family;
            };
        }
        auto split = select_llamacpp_split_memory(api, inventory, device, env, compatible);
        if (!split || split->device_count() > static_cast<std::size_t>(model_info.gguf.block_count))
            return std::nullopt;
        split->fit = *fit;
        split->layer_count = model_info.gguf.block_count;
        return split;
    } catch (const std::exception&) {
        // A missing asset or device inventory must not change loading.
        return std::nullopt;
    }
}

/// vLLM with tensor parallelism shards one model over several GPUs.
inline std::optional<LlamacppSplitMemory> auto_context_vllm_split(
        const RecipeOptions& options, const ModelInfo& model_info) {
    const std::string recipe = options.get_recipe().empty()
        ? model_info.recipe : options.get_recipe();
    if (recipe != "vllm" || model_info.type != ModelType::LLM ||
        !(model_info.device & DEVICE_GPU))
        return std::nullopt;
    const json ctx = options.get_option("ctx_size");
    if (ctx.is_number() && ctx.get<int64_t>() != -1) return std::nullopt;
    const json backend_json = options.get_option("vllm_backend");
    if (!backend_json.is_string() || backend_json.get<std::string>() != "rocm")
        return std::nullopt;
    const json args = options.get_option("vllm_args");
    try {
        // Match the launcher's family/model/user argument precedence without modifying
        // the config file during auto-context preview.
        const auto config_path = utils::get_resource_path("resources/vllm_model_config.json");
        json config = json::object();
        try {
            if (std::filesystem::exists(utils::path_from_utf8(config_path))) {
                config = utils::JsonUtils::load_from_file(config_path);
                // The launcher validates the file independently of user arguments.
                (void)backends::resolve_vllm_args(model_info.model_name, model_info.checkpoint(),
                                                  config, "");
            }
        } catch (const std::exception&) {
            config = json::object();
        }
        const auto resolved = backends::resolve_vllm_args(
            model_info.model_name, model_info.checkpoint(), config,
            args.is_string() ? args.get<std::string>() : "");
        if (resolved.has_memory_budget_arg) return std::nullopt;
        const auto world = vllm_parallel_world_size_from_args(resolved.args);
        if (!world || *world < 2) return std::nullopt;

        // Only native vLLM budgeting uses the default utilization limit.
        if (backends::device_class_launch_policy(SystemInfo::get_rocm_arch(), false).cap_kv_cache)
            return std::nullopt;
        auto si = create_system_info();
        LlamacppGpuInventory inventory;
        inventory.amd_igpu = si->get_amd_igpu_device();
        inventory.amd_dgpus = si->get_amd_dgpu_devices();
#ifdef _WIN32
        inventory.hip_ordinals_are_visible = true;
#endif
        const LlamacppGpuFilter compatible = [](const GPUInfo& gpu) {
            const std::string arch = identify_rocm_arch_from_name(gpu.name);
            return !arch.empty() && SystemInfo::backend_supports_arch("vllm", "rocm", arch);
        };
        return select_vllm_split_memory(inventory, *world, LlamacppGpuEnv::from_process(),
                                        compatible);
    } catch (const std::exception&) {
        return std::nullopt;
    }
}

inline std::optional<LlamacppSplitMemory> auto_context_multi_gpu_split(
        const RecipeOptions& options, const ModelInfo& model_info) {
    if (auto split = auto_context_llamacpp_split(options, model_info)) return split;
    return auto_context_vllm_split(options, model_info);
}

/// Context estimate for a multi-GPU split, or nullopt when no split is known.
inline std::optional<int64_t> auto_context_multi_gpu_estimate(
        const RecipeOptions& options, const ModelInfo& model_info) {
    const auto split = auto_context_multi_gpu_split(options, model_info);
    if (!split) return std::nullopt;
    const AutoContextGpuSplit budget = split->budget_split();
    const int64_t ctx = auto_tune_detail::resolve_auto_ctx_size_for(options, model_info, &budget);
    if (ctx <= 0) return std::nullopt;
    LOG(DEBUG, "AutoTune") << llamacpp_gpu_api_name(split->api) << " split over "
                           << split->device_count() << " GPUs (" << std::fixed
                           << std::setprecision(2) << split->total_free_gib()
                           << " GiB free, fit " << (split->fit ? "on" : "off")
                           << "): ctx " << ctx;
    return ctx;
}

struct AutoCtxResolution {
    int64_t single = -2;           // single GPU/host pool; -2: ctx_size is explicit
    std::optional<int64_t> split;  // multi-GPU estimate, when the split is known

    // The split never lowers a context: an unknown layout keeps today's behavior.
    int64_t value() const { return split && *split > single ? *split : single; }
};

inline AutoCtxResolution resolve_auto_ctx_size_detailed(const RecipeOptions& effective_options,
                                                        const ModelInfo& model_info) {
    AutoCtxResolution result;
    result.single = auto_tune_detail::resolve_auto_ctx_size_for(
        effective_options, model_info, nullptr);
    if (result.single != -2)
        result.split = auto_context_multi_gpu_estimate(effective_options, model_info);
    return result;
}

/// Auto-resolve ctx_size if it is -1 in the effective options.
/// Returns the resolved context size, or -2 if no auto-resolution is needed
/// (i.e. ctx_size was already set to an explicit non-negative value).
/// The caller should check the return value and update RecipeOptions accordingly.
/// A llama.cpp layer split (CUDA, ROCm, Vulkan) or a vLLM tensor-parallel group is sized
/// from all of its GPUs.
inline int64_t resolve_auto_ctx_size(const RecipeOptions& effective_options,
                                      const ModelInfo& model_info) {
    return resolve_auto_ctx_size_detailed(effective_options, model_info).value();
}

/// resolve_auto_ctx_size for one request: with parallel_requests on llama.cpp or
/// gufo, every request reserves its own context, so each gets an equal share of
/// the budget. Throws std::invalid_argument when a share would be too small.
inline int64_t per_request_auto_ctx_size(const RecipeOptions& effective_options,
                                         const ModelInfo& model_info,
                                         bool allow_cuda_install = false) {
    const int64_t total = resolve_auto_ctx_size(effective_options, model_info);
    const std::string recipe = effective_options.get_recipe().empty()
        ? model_info.recipe
        : effective_options.get_recipe();
    if (recipe != "llamacpp" && recipe != "gufo") return total;
    const int requests = parallel::requested(effective_options.get_option(parallel::kOption));
    try {
        return parallel::per_request_auto_context(total, requests);
    } catch (const std::invalid_argument&) {
        if (allow_cuda_install && recipe == "llamacpp") {
            bool pending = false;
            auto_context_llamacpp_split(effective_options, model_info, &pending);
            if (pending) return -1;  // Keep auto sizing until install_backend completes.
        }
        throw;
    }
}

} // namespace lemon
