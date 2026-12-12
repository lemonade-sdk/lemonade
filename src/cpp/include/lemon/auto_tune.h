#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <iomanip>
#include <optional>
#include <system_error>
#include <lemon/auto_context_budget.h>
#include <lemon/backends/backend_descriptor_registry.h>
#include <lemon/runtime_config.h>
#include <lemon/backends/backend_ops.h>
#include <lemon/backends/backend_registry.h>
#include <lemon/backends/llamacpp/llamacpp_rulehead.h>
#include <lemon/gguf_reader.h>
#include <lemon/gpu_memory_selection.h>
#include <lemon/models/model_info.h>
#include <lemon/parallel_requests.h>
#include <lemon/swa_cache_profile.h>
#include <lemon/system_info.h>
#include <lemon/system_metrics_platform.h>
#include <lemon/utils/aixlog.hpp>
#include <lemon/utils/path_utils.h>

namespace lemon {

// Minimum context size for embedding models (applied as a floor after auto-resolution)
constexpr int64_t EMBEDDING_CTX_SIZE = 8192;

// Fallback context size when auto-resolution cannot be computed
constexpr int64_t AUTO_CTX_FALLBACK = 4096;
// Auto-sizing failed after checking all supported memory placements.
constexpr int64_t AUTO_CTX_NO_CAPACITY = 0;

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
        auto pool = select_gpu_memory_pool(gpu_vendor,
                                           amd_igpu, amd_dgpus, nvidia_gpus, apple_gpu,
                                           gpu_device,
                                           cuda_visible_devices);
        if (pool.total_gb > 0) {
            if (unified_gpu_out) *unified_gpu_out = pool.unified;
            double gpu_used_gb = pool.used_gb;
            if (!pool.unified &&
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
                // Do not change main's Metal/unified-NVIDIA context budget:
                // the physical-RAM output also selects a different KV reserve.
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
                                          bool safer,
                                          bool cpu_offload_runtime_compatible,
                                          double kv_bytes_ratio) {
    const int64_t fallback = is_embedding ? EMBEDDING_CTX_SIZE :
        (model_info.max_context_window > 0
             ? (std::min)(model_info.max_context_window, AUTO_CTX_FALLBACK)
             : AUTO_CTX_FALLBACK);
    if (available_memory_gb <= 0 && physical_free_gb < 0.0) {
        if (safer) return AUTO_CTX_NO_CAPACITY;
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
        return safer ? AUTO_CTX_NO_CAPACITY : fallback;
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
        return safer ? AUTO_CTX_NO_CAPACITY : fallback;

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
        speculative, unified_gpu, physical_free_gb);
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
    // A model with a smaller trained window does not need 4096 KV cells;
    // embedding backends require the full 8192-token fallback.
    // Treat the bounded SWA minimum as fixed memory, charging only the
    // remaining full-attention (plus draft) slope in the offload check.
    const double effective_weights_gib = model_weight_gb +
        (swa_profile ? static_cast<double>(swa_profile->swa_cells(fallback)) *
            swa_bytes_per_cell / BYTES_PER_GIB : 0.0);
    const bool gpu = (model_info.device & DEVICE_GPU) != 0;
    const bool cpu_offload = gpu && model_info.recipe == "llamacpp" &&
        cpu_offload_runtime_compatible;
    const double workspace_gib = (gpu ? (unified_gpu ? AUTO_CTX_UNIFIED_GPU_RESERVE
        : AUTO_CTX_DISCRETE_GPU_RESERVE) : AUTO_CTX_HOST_RESERVE)
        .compute_workspace.estimate(model_weight_gb);
    const double speculative_gib = speculative ? AUTO_CTX_SPECULATIVE_WORKSPACE_GIB : 0.0;
    // On UMA the physical RAM reserve and GTT allocation cap are different pools.
    const bool direct_weights_fit = available_memory_gb > 0.0 && (
        (gpu && unified_gpu && physical_free_gb >= 0.0)
        ? (available_memory_gb >= model_weight_gb + workspace_gib + speculative_gib &&
           physical_free_gb >= model_weight_gb + budget.reserve_gib)
        : available_memory_gb >= model_weight_gb + budget.reserve_gib);
    const bool offloaded_weights_fit = auto_context_cpu_offload_weights_fit(
        available_memory_gb, physical_free_gb, effective_weights_gib,
        speculative, unified_gpu, cpu_offload);
    const bool weights_fit = backend_kv_gib.has_value()
        ? (std::isfinite(*backend_kv_gib) && *backend_kv_gib >= 0.0)
        : (direct_weights_fit || offloaded_weights_fit);
    if (max_ctx_from_memory < fallback) {
        if (!auto_context_strict_admission_for_recipe(model_info.recipe, gpu, safer)) {
            // Preserve main's positive estimate for non-strict backends. A
            // fallback must not turn 1200 measured tokens into a 4096-token
            // allocation. Embeddings retain their required 8192-token floor.
            if (max_ctx_from_memory > 0 && !is_embedding)
                return auto_context_clamp_tokens(max_ctx_from_memory,
                                                 model_info.max_context_window,
                                                 AUTO_CTX_UNKNOWN_MAX);
            LOG(DEBUG, "AutoTune") << "Best-effort auto context for " << model_info.model_name
                                   << " (" << model_info.recipe << "): estimated="
                                   << max_ctx_from_memory << ", fallback=" << fallback;
            return fallback;
        }
        // CPU placement can salvage a minimum context, unless the user pinned
        // device placement. A backend-owned KV estimate cannot be overridden.
        const int64_t offload_ctx = backend_kv_gib.has_value() ? 0 :
            auto_context_cpu_offload_fallback(
                max_ctx_from_memory, available_memory_gb, physical_free_gb,
                effective_weights_gib, full_slope,
                speculative, unified_gpu, cpu_offload, fallback);
        const bool offload_measured = unified_gpu || physical_free_gb >= 0.0;
        const bool unmeasured_host_offload = cpu_offload && !unified_gpu &&
            physical_free_gb < 0.0;
        const bool require_measured = safer;
        const int64_t admitted = auto_context_minimum_admission(
            max_ctx_from_memory, fallback, weights_fit,
            offload_ctx > 0 && offload_measured, unmeasured_host_offload,
            require_measured, backend_kv_gib.has_value());
        if (admitted <= 0) {
            LOG(WARNING, "AutoTune") << "Auto context cannot admit "
                                      << model_info.model_name << " (" << model_info.recipe
                                      << "): available=" << available_memory_gb
                                      << " GiB, physical_free=" << physical_free_gb
                                      << " GiB, weights=" << effective_weights_gib
                                      << " GiB, estimated_ctx=" << max_ctx_from_memory
                                      << ", minimum_ctx=" << fallback
                                      << ", backend_kv_known=" << backend_kv_gib.has_value();
            return AUTO_CTX_NO_CAPACITY;
        }
        return auto_context_clamp_tokens(admitted, model_info.max_context_window,
                                         AUTO_CTX_UNKNOWN_MAX,
                                         is_embedding ? EMBEDDING_CTX_SIZE : 0);
    }

    const int64_t runtime_minimum = is_embedding ? EMBEDDING_CTX_SIZE : 0;
    const int64_t ctx_size = auto_context_clamp_tokens(
        max_ctx_from_memory, model_info.max_context_window,
        AUTO_CTX_UNKNOWN_MAX, runtime_minimum);
    if (ctx_size <= 0) {
        LOG(DEBUG, "AutoTune") << "compute_auto_context_size: " << model_info.model_name
                               << " — budget fits " << max_ctx_from_memory
                               << " tokens, runtime requires " << runtime_minimum;
        return auto_context_strict_admission_for_recipe(model_info.recipe, gpu, safer)
            ? AUTO_CTX_NO_CAPACITY : fallback;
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
                                      const std::string& device,
                                      bool host_only_placement = false) {
    if (recipe == "llamacpp" && (gpu_memory_ascii_lower(backend) == "cpu" ||
                                 gpu_memory_ascii_lower(device) == "none" ||
                                 host_only_placement)) {
        return DEVICE_CPU;
    }
    return model_info.device;
}

/// Auto-resolve ctx_size if it is -1 in the effective options.
/// Returns the resolved context size, or -2 if no auto-resolution is needed
/// (i.e. ctx_size was already set to an explicit non-negative value).
/// The caller should check the return value and update RecipeOptions accordingly.
inline int64_t resolve_auto_ctx_size(const RecipeOptions& effective_options,
                                      const ModelInfo& model_info) {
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

    const RuntimeConfig* runtime = RuntimeConfig::global();
    const bool safer = runtime && runtime->auto_context_safer();
    const bool fixed_encoder = is_encoder_decision_model(model_info);
    const bool fixed_rule_head = !fixed_encoder && is_rule_head_router_model(model_info);
    const int64_t fixed_window = fixed_encoder ? model_info.max_context_window
        : fixed_rule_head ? backends::llamacpp::RULE_HEAD_ROUTER_CTX_SIZE : 0;
    if (fixed_window > 0 && !safer) return fixed_window;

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
    const auto placement = auto_context_llamacpp_placement(llama_args_str);
    const bool cpu_offload_runtime_compatible = placement.adaptive_cpu_offload;
    bool ctx_unified_gpu = false;
    bool memory_known = false;
    double physical_free_gb = -1.0;
    double carveout_free_gb = 0.0;
    ModelInfo admission_info = model_info;
    // Do not assume auxiliary GPU placement from the main model layer flags.
    const bool host_only = placement.host_only && model_info.checkpoint("mmproj").empty() &&
                           model_info.checkpoint("draft").empty();
    admission_info.device = auto_context_device(model_info, recipe, backend, device, host_only);
    double available_gb = get_available_memory_gb(
        admission_info.device, gpu_memory_vendor_for_target(backend, device), device,
        backend, &ctx_unified_gpu, &memory_known, &physical_free_gb, &carveout_free_gb);
    // The OS-visible RAM excludes the carve-out, but a full offload can use it.
    if (physical_free_gb >= 0.0 &&
        auto_context_llamacpp_full_offload(recipe, llama_args_str,
                                           model_info.gguf.block_count)) {
        physical_free_gb += carveout_free_gb;
    }

    if (available_gb <= 0) {
        const int64_t fallback = fixed_window > 0 ? fixed_window :
            is_embedding ? EMBEDDING_CTX_SIZE :
            (model_info.max_context_window > 0
                 ? (std::min)(model_info.max_context_window, AUTO_CTX_FALLBACK)
                 : AUTO_CTX_FALLBACK);
        if (!memory_known) {
            // Unknown telemetry is not evidence of zero capacity. Even safer
            // mode must not disable auto-sized loads on unmeasurable devices.
            LOG(WARNING, "AutoTune") << "No reliable memory telemetry for "
                                     << model_info.model_name
                                     << "; using best-effort context " << fallback;
            return fallback;
        }
        if (!auto_context_strict_admission_for_recipe(
                recipe, (admission_info.device & DEVICE_GPU) != 0, safer))
            return fallback;
        // A measured zero GPU budget cannot safely start a GPU backend,
        // even if the CPU could hold the weights in theory.
        return AUTO_CTX_NO_CAPACITY;
    }

    if (fixed_encoder) {
        // Encoder SystemOne has a fixed window but no growing KV cache.
        // Only in safer mode, require measured space for its complete weights.
        auto file_gib = [](const std::string& path) -> double {
            if (path.empty()) return 0.0;
            std::error_code ec;
            const auto bytes = std::filesystem::file_size(utils::path_from_utf8(path), ec);
            return ec ? 0.0 : static_cast<double>(bytes) / BYTES_PER_GIB;
        };
        const double weights_gib = auto_context_total_weights_gib(
            model_info.size, file_gib(model_info.resolved_path()),
            file_gib(model_info.resolved_path("mmproj")),
            file_gib(model_info.resolved_path("draft")));
        const bool gpu = (admission_info.device & DEVICE_GPU) != 0;
        return auto_context_fixed_weights_fit(
            available_gb, physical_free_gb, weights_gib, gpu, ctx_unified_gpu,
            gpu && recipe == "llamacpp" && cpu_offload_runtime_compatible)
            ? fixed_window : AUTO_CTX_NO_CAPACITY;
    }

    if (fixed_rule_head) {
        // The GGUF reports the *base* model's 128k window. Admit only the
        // router's actual 2048 tokens, then preserve that exact fixed window.
        admission_info.max_context_window = fixed_window;
    }
    const json hrx_args = effective_options.get_option("hrx_args");
    const bool bounded_swa = bounded_swa_runtime_compatible_for_recipe(
        recipe, llama_args_str,
        hrx_args.is_string() ? hrx_args.get<std::string>() : "", backend);
    const double kv_bytes_ratio = auto_context_llamacpp_kv_bytes_ratio(
        recipe, llama_args_str);
    int64_t result = compute_auto_context_size(admission_info, available_gb,
                                               is_embedding, ctx_unified_gpu,
                                               physical_free_gb, bounded_swa, safer,
                                               cpu_offload_runtime_compatible, kv_bytes_ratio);
    if (fixed_rule_head)
        result = result >= fixed_window ? fixed_window : AUTO_CTX_NO_CAPACITY;
    LOG(DEBUG, "AutoTune") << "resolve_auto_ctx_size: " << model_info.model_name
                           << " → ctx_size=" << result;
    return result;
}

/// resolve_auto_ctx_size for one request: with parallel_requests on llama.cpp or
/// gufo, every request reserves its own context, so each gets an equal share of
/// the budget. Throws std::invalid_argument when a share would be too small.
inline int64_t per_request_auto_ctx_size(const RecipeOptions& effective_options,
                                         const ModelInfo& model_info) {
    const int64_t total = resolve_auto_ctx_size(effective_options, model_info);
    const std::string recipe = effective_options.get_recipe().empty()
        ? model_info.recipe
        : effective_options.get_recipe();
    if (recipe != "llamacpp" && recipe != "gufo") return total;
    return parallel::per_request_auto_context(
        total, parallel::requested(effective_options.get_option(parallel::kOption)));
}

} // namespace lemon
