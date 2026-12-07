#include <lemon/gpu_memory_selection.h>

#include <cstdio>

using namespace lemon;

static GPUInfo gpu(double vram_gb, double used_gb = 0.0, int index = -1,
                   const std::string& uuid = "") {
    GPUInfo info;
    info.available = true;
    info.vram_gb = vram_gb;
    info.vram_used_gb = used_gb;
    info.index = index;
    info.uuid = uuid;
    return info;
}

int main() {
    int failures = 0;
    auto check = [&](bool condition, const char* name) {
        std::printf("[%s] %s\n", condition ? "PASS" : "FAIL", name);
        if (!condition) ++failures;
    };

    GPUInfo unavailable;
    std::vector<GPUInfo> amd{gpu(4.0, 1.0)};
    std::vector<GPUInfo> nvidia{gpu(11.0, 2.0, 0)};

    auto cuda = select_gpu_memory_pool(
        gpu_memory_vendor_for_target("cuda", ""), unavailable, amd, nvidia, unavailable);
    check(cuda.total_gb == 11.0 && cuda.used_gb == 2.0 && cuda.label == "NVIDIA",
          "CUDA selects NVIDIA total and used memory");

    auto rocm = select_gpu_memory_pool(
        gpu_memory_vendor_for_target("rocm-stable", ""), unavailable, amd, nvidia, unavailable);
    check(rocm.total_gb == 4.0 && rocm.used_gb == 1.0 && rocm.label == "AMD dGPU",
          "ROCm selects AMD total and used memory");

    auto system_cuda = select_gpu_memory_pool(
        gpu_memory_vendor_for_target("system", "CUDA0"), unavailable, amd, nvidia, unavailable,
        "CUDA0");
    check(system_cuda.total_gb == 11.0, "explicit CUDA device selects NVIDIA memory");

    std::vector<GPUInfo> two_nvidia{gpu(8.0, 1.0, 0), gpu(24.0, 4.0, 1)};
    auto cuda1 = select_gpu_memory_pool(
        gpu_memory_vendor_for_target("system", "CUDA1"), unavailable, amd, two_nvidia,
        unavailable, "CUDA1");
    check(cuda1.total_gb == 24.0 && cuda1.used_gb == 4.0 && cuda1.label == "NVIDIA CUDA1",
          "CUDA1 selects NVIDIA device 1");

    std::vector<GPUInfo> filtered_nvidia{
        gpu(8.0, 1.0, 0, "GPU-aaaa"), gpu(12.0, 2.0, 1, "GPU-bbbb"),
        gpu(16.0, 3.0, 2, "GPU-cccc"), gpu(24.0, 4.0, 3, "GPU-dddd")};
    auto filtered_cuda1 = select_gpu_memory_pool(
        gpu_memory_vendor_for_target("system", "CUDA1"), unavailable, amd,
        filtered_nvidia, unavailable, "CUDA1", "2,3");
    check(filtered_cuda1.total_gb == 24.0 && filtered_cuda1.used_gb == 4.0,
          "CUDA1 follows CUDA_VISIBLE_DEVICES ordinal mapping");

    auto uuid_filtered_cuda0 = select_gpu_memory_pool(
        gpu_memory_vendor_for_target("system", "CUDA0"), unavailable, amd,
        filtered_nvidia, unavailable, "CUDA0", "GPU-dddd,GPU-cccc");
    check(uuid_filtered_cuda0.total_gb == 24.0 && uuid_filtered_cuda0.used_gb == 4.0,
          "CUDA0 follows UUID CUDA_VISIBLE_DEVICES ordering");

    // GUI selections store UUIDs rather than llama.cpp's runtime device names.
    const std::string uuid_4090 = "GPU-40900000-1111-2222-3333-444444444444";
    const std::string uuid_5090 = "GPU-a1111111-b222-c333-d444-e55555555555";
    std::vector<GPUInfo> mixed_nvidia{gpu(32.0, 4.0, 1, uuid_5090),
                                     gpu(24.0, 3.0, 0, uuid_4090)};
    auto selected = resolve_cuda_uuid_selection(uuid_4090, mixed_nvidia);
    check(selected.visible_devices == uuid_4090 && selected.llama_devices == "CUDA0" &&
          selected.positions == std::vector<std::size_t>{1},
          "UUID selects physical RTX 4090, then runtime CUDA0 regardless of NVML order");
    auto multi = resolve_cuda_uuid_selection(uuid_4090 + "," + uuid_5090, mixed_nvidia);
    check(multi.visible_devices == uuid_4090 + "," + uuid_5090 &&
          multi.llama_devices == "CUDA0,CUDA1" &&
          multi.positions == std::vector<std::size_t>{1, 0},
          "UUID list preserves requested device order and maps to child ordinals");
    auto reversed = resolve_cuda_uuid_selection(uuid_5090 + "," + uuid_4090, mixed_nvidia);
    check(reversed.visible_devices == uuid_5090 + "," + uuid_4090 &&
          reversed.llama_devices == "CUDA0,CUDA1",
          "reversing UUIDs reverses the visibility mask");
    auto sole = resolve_cuda_uuid_selection(cuda_uuid_ascii_lower(uuid_4090), {mixed_nvidia[1]});
    check(sole.visible_devices == "0" && sole.llama_devices == "CUDA0",
          "single GPU retains the ordinal-zero Blackwell mask workaround");
    check(!has_cuda_uuid_selection("") && !has_cuda_uuid_selection("auto") &&
          !has_cuda_uuid_selection("none") && !has_cuda_uuid_selection("CUDA0,CUDA1") &&
          has_cuda_uuid_selection("CUDA0," + uuid_4090),
          "legacy llama.cpp device names remain untouched; mixed lists are detected");
    auto rejects = [&](const std::string& value, const std::vector<GPUInfo>& gpus) {
        try { (void)resolve_cuda_uuid_selection(value, gpus); }
        catch (const std::invalid_argument&) { return true; }
        return false;
    };
    check(rejects("GPU-unknown", mixed_nvidia), "unknown UUID is rejected");
    check(rejects(uuid_4090 + ",GPU-unknown", mixed_nvidia),
          "partially invalid UUID list is rejected");
    check(rejects(uuid_4090 + "," + uuid_4090, mixed_nvidia), "duplicate UUID is rejected");
    check(rejects("CUDA0," + uuid_4090, mixed_nvidia) &&
          rejects(uuid_4090 + ",CUDA1", mixed_nvidia), "mixed UUID and ordinal list is rejected");
    check(rejects(uuid_4090 + ",", mixed_nvidia), "trailing comma is rejected");
    auto unavailable_gpu = mixed_nvidia;
    unavailable_gpu[1].available = false;
    check(rejects(uuid_4090, unavailable_gpu), "unavailable UUID is rejected");
    unavailable_gpu[1].available = true;
    unavailable_gpu[1].driver_missing = true;
    check(rejects(uuid_4090, unavailable_gpu), "UUID without a loaded driver is rejected");
    auto ambiguous_gpu = mixed_nvidia;
    ambiguous_gpu[0].uuid = uuid_4090;
    check(rejects(uuid_4090, ambiguous_gpu), "ambiguous detected UUID is rejected");

    auto uuid_pool = select_gpu_memory_pool(GpuMemoryVendor::Nvidia, unavailable, amd,
        mixed_nvidia, unavailable, uuid_4090, uuid_5090);
    check(uuid_pool.total_gb == 24.0 && uuid_pool.used_gb == 3.0,
          "UUID context sizing follows explicit physical GPU rather than inherited mask");
    auto uuid_multi_pool = select_gpu_memory_pool(GpuMemoryVendor::Nvidia, unavailable, amd,
        mixed_nvidia, unavailable, uuid_5090 + "," + uuid_4090);
    check(uuid_multi_pool.total_gb == 24.0 && uuid_multi_pool.used_gb == 3.0,
          "UUID multi-GPU sizing retains the most-constrained-pool policy");
    auto uuid_unknown_pool = select_gpu_memory_pool(GpuMemoryVendor::Nvidia, unavailable, amd,
        mixed_nvidia, unavailable, "GPU-unknown");
    check(uuid_unknown_pool.total_gb == 0.0, "unknown UUID does not size against another GPU");
    auto uuid_auto_pool = select_gpu_memory_pool(GpuMemoryVendor::Any, unavailable, amd,
        mixed_nvidia, unavailable, uuid_4090);
    check(uuid_auto_pool.vendor == GpuMemoryVendor::Nvidia && uuid_auto_pool.total_gb == 24.0,
          "known NVIDIA UUID also resolves during auto-backend context sizing");

    GPUInfo amd_igpu = gpu(2.0, 0.5);
    amd_igpu.virtual_gb = 6.0;
    amd_igpu.virtual_used_gb = 1.5;
    std::vector<GPUInfo> two_amd{gpu(16.0, 3.0)};
    auto rocm1 = select_gpu_memory_pool(
        gpu_memory_vendor_for_target("system", "ROCm1"), amd_igpu, two_amd, nvidia,
        unavailable, "ROCm1");
    check(rocm1.total_gb == 16.0 && rocm1.used_gb == 3.0 && rocm1.label == "AMD ROCm1",
          "ROCm1 selects AMD device 1");
    check(!rocm1.unified, "ROCm dGPU pool is discrete");
    auto rocm0 = select_gpu_memory_pool(
        GpuMemoryVendor::Amd, amd_igpu, two_amd, nvidia, unavailable, "ROCm0");
    check(rocm0.unified && rocm0.total_gb == 8.0 &&
          rocm0.physical_total_gb == 0.0,
          "ROCm iGPU pool does not mistake GPU aperture for physical RAM");

    auto cuda_list = select_gpu_memory_pool(
        gpu_memory_vendor_for_target("system", "CUDA0,CUDA1"), unavailable, amd, two_nvidia,
        unavailable, "CUDA0,CUDA1");
    check(cuda_list.label == "NVIDIA CUDA0" && cuda_list.total_gb - cuda_list.used_gb == 7.0,
          "CUDA device list uses the most constrained selected GPU");

    auto missing_cuda = select_gpu_memory_pool(
        gpu_memory_vendor_for_target("system", "CUDA2"), unavailable, amd, two_nvidia,
        unavailable, "CUDA2");
    check(missing_cuda.total_gb == 0.0, "unknown explicit CUDA device does not use another GPU");

    auto malformed_cuda = select_gpu_memory_pool(
        gpu_memory_vendor_for_target("system", "CUDA0+1"), unavailable, amd, two_nvidia,
        unavailable, "CUDA0+1");
    check(malformed_cuda.total_gb == 0.0,
          "malformed CUDA device does not silently select another GPU");

    auto partly_malformed_cuda = select_gpu_memory_pool(
        gpu_memory_vendor_for_target("system", "CUDA0,CUDA1+2"), unavailable, amd,
        two_nvidia, unavailable, "CUDA0,CUDA1+2");
    check(partly_malformed_cuda.total_gb == 0.0,
          "malformed CUDA device list is not partially accepted");

    auto bare_cuda = select_gpu_memory_pool(
        gpu_memory_vendor_for_target("system", "CUDA"), unavailable, amd, two_nvidia,
        unavailable, "CUDA");
    check(bare_cuda.total_gb == 8.0, "bare CUDA selects the first NVIDIA pool");

    auto filtered_bare_cuda = select_gpu_memory_pool(
        gpu_memory_vendor_for_target("system", "CUDA"), unavailable, amd,
        filtered_nvidia, unavailable, "CUDA", "2,3");
    check(filtered_bare_cuda.total_gb == 16.0,
          "bare CUDA selects the first visible NVIDIA pool");

    auto hidden_cuda = select_gpu_memory_pool(
        gpu_memory_vendor_for_target("system", "CUDA0"), unavailable, amd,
        filtered_nvidia, unavailable, "CUDA0", "-1");
    check(hidden_cuda.total_gb == 0.0,
          "CUDA_VISIBLE_DEVICES=-1 leaves no NVIDIA memory pool");

    auto explicitly_empty_cuda = select_gpu_memory_pool(
        gpu_memory_vendor_for_target("cuda", ""), unavailable, amd,
        filtered_nvidia, unavailable, "", std::string{});
    check(explicitly_empty_cuda.total_gb == 0.0,
          "empty CUDA_VISIBLE_DEVICES leaves no NVIDIA memory pool");

    auto generic_ignores_cuda_visibility = select_gpu_memory_pool(
        GpuMemoryVendor::Any, unavailable, {}, filtered_nvidia, unavailable,
        "", std::string{});
    check(generic_ignores_cuda_visibility.total_gb == 8.0,
          "generic GPU selection ignores CUDA visibility filtering");

    auto bare_rocm = select_gpu_memory_pool(
        gpu_memory_vendor_for_target("system", "ROCm"), amd_igpu, two_amd, nvidia,
        unavailable, "ROCm");
    check(bare_rocm.total_gb == 16.0 && !bare_rocm.unified,
          "bare ROCm prefers the AMD dGPU over the iGPU");

    auto hybrid_auto = select_gpu_memory_pool(
        GpuMemoryVendor::Any, amd_igpu, two_amd, {}, unavailable);
    check(hybrid_auto.label == "AMD dGPU" && hybrid_auto.total_gb == 16.0,
          "untargeted AMD iGPU+dGPU host sizes against the dGPU");

    auto igpu_only = select_gpu_memory_pool(
        GpuMemoryVendor::Any, amd_igpu, {}, {}, unavailable);
    check(igpu_only.label == "AMD iGPU" && igpu_only.unified && igpu_only.total_gb == 8.0,
          "untargeted iGPU-only host sizes against the iGPU");

    auto lowercase_cuda = select_gpu_memory_pool(
        gpu_memory_vendor_for_target("SYSTEM", "cuda1"), unavailable, amd, two_nvidia,
        unavailable, "cuda1");
    check(lowercase_cuda.total_gb == 24.0,
          "CUDA vendor and device matching is case-insensitive");

    GPUInfo amd_igpu_unknown_usage = gpu(2.0, 0.5);
    amd_igpu_unknown_usage.virtual_gb = 6.0;
    auto unknown_usage = select_gpu_memory_pool(
        GpuMemoryVendor::Amd, amd_igpu_unknown_usage, {}, nvidia, unavailable);
    check(unknown_usage.used_gb < 0.0,
          "incomplete unified-memory usage remains unknown");

    GPUInfo amd_igpu_no_carveout = gpu(0.0);
    amd_igpu_no_carveout.virtual_gb = 16.0;
    auto no_carveout = select_gpu_memory_pool(
        GpuMemoryVendor::Any, amd_igpu_no_carveout, {}, {}, unavailable);
    check(no_carveout.unified && no_carveout.total_gb == 16.0 &&
          no_carveout.label == "AMD iGPU",
          "iGPU without a carve-out still exposes its shared pool");

    auto no_carveout_rocm0 = select_gpu_memory_pool(
        GpuMemoryVendor::Amd, amd_igpu_no_carveout, two_amd, nvidia, unavailable, "ROCm0");
    check(no_carveout_rocm0.unified && no_carveout_rocm0.total_gb == 16.0,
          "iGPU without a carve-out keeps ROCm0");

    GPUInfo strix_halo = gpu(63.8, 18.4);
    strix_halo.virtual_gb = 47.8;
    strix_halo.virtual_used_gb = 0.2;
    auto split_pool = select_gpu_memory_pool(GpuMemoryVendor::Any, strix_halo, {}, {}, unavailable);
    check(split_pool.unified && split_pool.dedicated_gb == 63.8 &&
          split_pool.dedicated_used_gb == 18.4 && split_pool.shared_used_gb == 0.2,
          "iGPU pool carries its carve-out and shared usage separately");
    check(rocm.dedicated_gb == 0.0 && rocm.dedicated_used_gb < 0.0,
          "dGPU pool has no carve-out split");

    std::vector<GPUInfo> mixed_usage_nvidia{
        gpu(24.0, -1.0, 0), gpu(8.0, 1.0, 1)};
    auto unknown_constrained = select_gpu_memory_pool(
        gpu_memory_vendor_for_target("cuda", "CUDA0,CUDA1"), unavailable, amd,
        mixed_usage_nvidia, unavailable, "CUDA0,CUDA1");
    check(unknown_constrained.label == "NVIDIA CUDA0" && unknown_constrained.used_gb < 0.0,
          "unknown usage is the most constrained selected GPU");

    GPUInfo apple = gpu(16.0, 2.0);
    auto metal = select_gpu_memory_pool(
        GpuMemoryVendor::Metal, unavailable, amd, nvidia, apple);
    check(metal.vendor == GpuMemoryVendor::Metal,
          "Metal pool carries typed vendor identity");

    GPUInfo apple_unified = gpu(24.0, 2.0);
    apple_unified.virtual_gb = 32.0;
    apple_unified.unified_memory = true;
    auto shared_metal = select_gpu_memory_pool(
        GpuMemoryVendor::Metal, unavailable, amd, nvidia, apple_unified);
    check(shared_metal.unified && shared_metal.total_gb == 24.0 &&
          shared_metal.used_gb == 2.0 && shared_metal.physical_total_gb == 32.0,
          "Apple Silicon separates Metal working set from physical RAM");

    apple_unified.unified_memory = false;
    auto discrete_metal = select_gpu_memory_pool(
        GpuMemoryVendor::Metal, unavailable, amd, nvidia, apple_unified);
    check(!discrete_metal.unified && discrete_metal.total_gb == 24.0 &&
          discrete_metal.physical_total_gb == 0.0,
          "Discrete Metal does not claim a shared physical RAM pool");

    GPUInfo unmetered_metal = gpu(24.0, -1.0);
    auto unknown_metal = select_gpu_memory_pool(
        GpuMemoryVendor::Metal, unavailable, amd, nvidia, unmetered_metal);
    check(unknown_metal.used_gb < 0.0 && !unknown_metal.unified,
          "Unknown discrete Metal VRAM usage stays unknown");

    auto automatic = select_gpu_memory_pool(
        GpuMemoryVendor::Any, unavailable, amd, nvidia, unavailable);
    check(automatic.total_gb == 4.0, "ambiguous target preserves fallback order");

    auto spans = [](const std::string& backend, const std::string& device) {
        return gpu_memory_spans_amd_heaps(backend, device, {});
    };
    check(spans("vulkan", "") &&
          spans("Vulkan", "Vulkan0") &&
          spans("nathanw", ""),
          "Vulkan builds use both AMD iGPU heaps");
    check(!spans("rocm", "") &&
          !spans("rocm-stable", "ROCm0") &&
          !spans("halobox", "") &&
          !spans("hrx", ""),
          "ROCm and HRX runtimes do not combine the AMD iGPU heaps");
    check(spans("system", "Vulkan0") &&
          !spans("system", "ROCm0") &&
          !spans("system", ""),
          "system llama-server combines the heaps only for a named Vulkan device");
    check(!spans("", "") &&
          !spans("cuda", "CUDA0") &&
          !spans("metal", ""),
          "unknown and non-AMD targets do not combine the heaps");
    check(!gpu_memory_spans_amd_heaps("vulkan", "", nvidia) &&
          !gpu_memory_spans_amd_heaps("vulkan", "Vulkan0", nvidia) &&
          gpu_memory_spans_amd_heaps("vulkan", "", {unavailable}),
          "an NVIDIA GPU may be the Vulkan device, so the AMD heaps are not combined");

    return failures == 0 ? 0 : 1;
}
