#include <lemon/gpu_memory_selection.h>
#include <lemon/llamacpp_multi_gpu.h>
#include <lemon/vulkan_devices.h>

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <random>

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

    // ---- llama.cpp multi-GPU layer split (llamacpp_multi_gpu.h) ----
    // Separate from the single-pool policy above. Different GPU sizes and
    // occupancy must both be accounted for, per API.
    const auto total = [](const std::optional<LlamacppSplitMemory>& split) {
        return split ? split->total_free_gib() : -1.0;
    };
    const auto count = [](const std::optional<LlamacppSplitMemory>& split) {
        return split ? split->device_count() : std::size_t{0};
    };

    // CUDA: a 5090 at NVML index 1 and a 4090 at index 0, 4 + 3 GiB in use.
    LlamacppGpuInventory cuda_inv;
    cuda_inv.nvidia = {gpu(32.0, 4.0, 1, "GPU-5090"), gpu(24.0, 3.0, 0, "GPU-4090")};
    const LlamacppGpuFilter all_sm = [](const GPUInfo&) { return true; };
    const auto cuda_split = [&](const std::string& device = "",
                                const std::optional<std::string>& mask = std::nullopt,
                                const std::optional<std::string>& order = std::nullopt,
                                const LlamacppGpuFilter& filter = {}) {
        LlamacppGpuEnv env;
        env.cuda_visible_devices = mask;
        env.cuda_device_order = order;
        return select_llamacpp_split_memory(LlamacppGpuApi::Cuda, cuda_inv, device, env, filter);
    };
    const auto cuda_auto = cuda_split();
    check(total(cuda_auto) == 49.0 && count(cuda_auto) == 2 &&
          cuda_auto->api == LlamacppGpuApi::Cuda,
          "CUDA split: every visible GPU with its own free memory");
    check(cuda_split("auto").has_value(), "CUDA split: auto means llama.cpp's default devices");
    check(cuda_split("CUDA0,CUDA1").has_value() && cuda_split("cuda1,cuda0").has_value(),
          "CUDA split: a list naming every runtime ordinal needs no order");
    check(cuda_split("GPU-4090,GPU-5090", "-1").has_value(),
          "CUDA split: explicit UUIDs override an inherited mask");
    check(cuda_split("", "GPU-4090,GPU-5090").has_value(), "CUDA split: UUID mask");
    check(cuda_split("", "0,1").has_value(), "CUDA split: a complete numeric mask");
    check(!cuda_split("CUDA0") && !cuda_split("GPU-4090") && !cuda_split("", "0") &&
          !cuda_split("", "") && !cuda_split("", "-1") && !cuda_split("none"),
          "CUDA split: single, hidden or CPU devices keep the single-pool policy");
    check(!cuda_split("", std::nullopt, std::nullopt,
                      [](const GPUInfo& g) { return g.index == 1; }),
          "CUDA split: a GPU the installed SM set lacks cannot be counted");
    check(cuda_split("", std::nullopt, std::nullopt, all_sm).has_value(),
          "CUDA split: compatible filter accepts supported GPUs");
    check(!cuda_split("CUDA0,CUDA0") && !cuda_split("CUDA0,CUDA2") &&
          !cuda_split("CUDA0,CUDA1,") && !cuda_split("GPU-4090,GPU-4090") &&
          !cuda_split("ROCm0,ROCm1"),
          "CUDA split: invalid, duplicate or foreign device names never aggregate");

    auto cuda_three = cuda_inv;
    cuda_three.nvidia.push_back(gpu(16.0, 1.0, 2, "GPU-third"));
    // Deliberately different PCI and NVML orders, including both domain widths.
    cuda_three.nvidia[0].pci_bus_id = "00000000:03:00.0"; // index 1
    cuda_three.nvidia[1].pci_bus_id = "0000:01:00.0";     // index 0
    cuda_three.nvidia[2].pci_bus_id = "00000000:02:00.0"; // index 2
    const auto cuda3 = [&](const std::string& device,
                           const std::optional<std::string>& mask,
                           const std::optional<std::string>& order = std::nullopt) {
        LlamacppGpuEnv env;
        env.cuda_visible_devices = mask;
        env.cuda_device_order = order;
        return select_llamacpp_split_memory(LlamacppGpuApi::Cuda, cuda_three, device, env);
    };
    check(total(cuda3("CUDA0,CUDA2", "GPU-4090,GPU-third,GPU-5090")) == 49.0,
          "CUDA split: a UUID mask fixes runtime ordinals");
    check(!cuda3("CUDA0,CUDA1", std::nullopt) && !cuda3("", "0,1"),
          "CUDA split: FASTEST_FIRST ordinal subsets are not guessed");
    check(total(cuda3("CUDA0,CUDA1", std::nullopt, "PCI_BUS_ID")) == 36.0 &&
          total(cuda3("", "1,2", "PCI_BUS_ID")) == 43.0 &&
          total(cuda3("", "0,1", "PCI_BUS_ID")) == 36.0,
          "CUDA split: PCI order uses bus IDs rather than NVML indices");
    check(total(cuda3("", "GPU-4090,-1,GPU-5090")) < 0.0,
          "CUDA split: CUDA stops at the first invalid mask entry");

    auto missing_pci = cuda_three;
    missing_pci.nvidia[0].pci_bus_id.clear();
    LlamacppGpuEnv pci_env;
    pci_env.cuda_device_order = "PCI_BUS_ID";
    pci_env.cuda_visible_devices = "0,1";
    check(!select_llamacpp_split_memory(LlamacppGpuApi::Cuda, missing_pci, "", pci_env),
          "CUDA split: missing PCI IDs cannot resolve a numeric subset");
    missing_pci.nvidia[0].pci_bus_id = missing_pci.nvidia[1].pci_bus_id;
    check(!select_llamacpp_split_memory(LlamacppGpuApi::Cuda, missing_pci, "", pci_env),
          "CUDA split: duplicate PCI IDs cannot establish ordinal order");

    auto cuda_unknown = cuda_inv;
    cuda_unknown.nvidia[0].vram_used_gb = -1.0;
    check(!select_llamacpp_split_memory(LlamacppGpuApi::Cuda, cuda_unknown, "", {}),
          "split: unknown per-device usage cannot be aggregated");
    auto cuda_zero = cuda_three;
    cuda_zero.nvidia[2].vram_gb = 0.0;
    {
        LlamacppGpuEnv env;
        env.cuda_visible_devices = "0,1";
        check(!select_llamacpp_split_memory(LlamacppGpuApi::Cuda, cuda_zero, "", env) &&
              !select_llamacpp_split_memory(LlamacppGpuApi::Cuda, cuda_zero, "", {}),
              "CUDA split: a GPU without a VRAM reading still counts for visibility");
    }
    auto cuda_full = cuda_inv;
    cuda_full.nvidia[0].vram_used_gb = 31.5;
    const auto nearly_full = select_llamacpp_split_memory(LlamacppGpuApi::Cuda, cuda_full, "", {});
    check(nearly_full && nearly_full->device_free_gib[0] == 0.5 && total(nearly_full) == 21.5,
          "split: a nearly full GPU still counts with what it has (the budget clamps it)");

    // ROCm: Strix-class iGPU (HIP 0) + two RDNA4 dGPUs (HIP 2 and 1).
    auto amd_gpu = [&](double vram, double used, int hip, const std::string& uuid,
                       const std::string& name = "gfx1201") {
        GPUInfo info = gpu(vram, used, -1, uuid);
        info.hip_index = hip;
        info.name = name;
        return info;
    };
    LlamacppGpuInventory rocm_inv;
    rocm_inv.amd_igpu = amd_gpu(0.5, 0.1, 0, "GPU-igpu", "gfx1150");
    rocm_inv.amd_igpu.unified_memory = true;
    rocm_inv.amd_dgpus = {amd_gpu(32.0, 2.0, 2, "GPU-r9700"), amd_gpu(16.0, 1.0, 1, "GPU-9070")};
    const auto rocm_split = [&](const std::string& device = "", LlamacppGpuEnv env = {},
                                const LlamacppGpuFilter& filter = {}) {
        return select_llamacpp_split_memory(LlamacppGpuApi::Rocm, rocm_inv, device, env, filter);
    };
    check(total(rocm_split()) == 45.0 && count(rocm_split()) == 2,
          "ROCm split: default uses the dGPUs only, like llama.cpp");
    check(total(rocm_split("ROCm1,ROCm2")) == 45.0 && total(rocm_split("rocm2,rocm1")) == 45.0,
          "ROCm split: HIP ordinals map through hip_index");
    check(!rocm_split("ROCm0,ROCm1") && !rocm_split("ROCm1") && !rocm_split("ROCm1,ROCm3"),
          "ROCm split: iGPU, single or missing devices keep the single-pool policy");
    check(!rocm_split("", {}, [](const GPUInfo& g) { return g.uuid != "GPU-9070"; }),
          "ROCm split: a dGPU of another gfx family cannot be counted");
    {
        LlamacppGpuEnv env;
        env.hip_visible_devices = "1,2";
        check(total(rocm_split("", env)) == 45.0, "ROCm split: HIP_VISIBLE_DEVICES set");
        check(rocm_split("ROCm0,ROCm1", env).has_value() && !rocm_split("ROCm1", env),
              "ROCm split: under a mask only a complete list is unambiguous");
        env.hip_visible_devices = "2";
        check(!rocm_split("", env), "ROCm split: a one-GPU mask is no split");
        env = {};
        env.rocr_visible_devices = "GPU-9070,GPU-r9700";
        check(total(rocm_split("", env)) == 45.0, "ROCm split: ROCR_VISIBLE_DEVICES UUIDs");
        env.hip_visible_devices = "0";
        check(!rocm_split("", env), "ROCm split: stacked masks are not modeled");
        env = {};
        env.gpu_device_ordinal = "0,1";
        check(!rocm_split("", env), "ROCm split: GPU_DEVICE_ORDINAL is not modeled");
        env = {};
        env.cuda_visible_devices = "1,2";
        check(total(rocm_split("", env)) == 45.0, "ROCm split: HIP honors CUDA_VISIBLE_DEVICES");
    }
    auto windows_rocm = rocm_inv;
    windows_rocm.hip_ordinals_are_visible = true;
    windows_rocm.amd_igpu.hip_index = -1; // hidden by the inherited mask
    windows_rocm.amd_dgpus[0].hip_index = 1;
    windows_rocm.amd_dgpus[1].hip_index = 0;
    LlamacppGpuEnv windows_env;
    windows_env.hip_visible_devices = "1,2";
    check(total(select_llamacpp_split_memory(LlamacppGpuApi::Rocm, windows_rocm, "", windows_env)) == 45.0 &&
          total(select_llamacpp_split_memory(LlamacppGpuApi::Rocm, windows_rocm, "ROCm0,ROCm1", windows_env)) == 45.0,
          "ROCm split: already-filtered HIP probe ordinals are not masked twice");
    windows_rocm.amd_dgpus[0].hip_index = -1;
    windows_rocm.amd_dgpus[1].hip_index = -1;
    check(!select_llamacpp_split_memory(LlamacppGpuApi::Rocm, windows_rocm, "", windows_env),
          "ROCm split: masked Windows inventory without probe results is ambiguous");
    auto rocm_unprobed = rocm_inv;
    rocm_unprobed.amd_igpu.available = false;
    for (auto& g : rocm_unprobed.amd_dgpus) g.hip_index = -1;
    check(total(select_llamacpp_split_memory(LlamacppGpuApi::Rocm, rocm_unprobed, "", {})) == 45.0 &&
          select_llamacpp_split_memory(LlamacppGpuApi::Rocm, rocm_unprobed, "ROCm0,ROCm1", {}) &&
          !select_llamacpp_split_memory(LlamacppGpuApi::Rocm, rocm_unprobed, "ROCm0", {}),
          "ROCm split: without HSA ordinals only complete selections aggregate");

    // Vulkan: every discrete GPU of every vendor; iGPU excluded by default.
    LlamacppGpuInventory vk_inv;
    vk_inv.nvidia = {gpu(24.0, 3.0, 0, "GPU-4090")};
    vk_inv.amd_dgpus = {amd_gpu(16.0, 1.0, 1, "GPU-9070")};
    vk_inv.amd_igpu = rocm_inv.amd_igpu;
    const auto vk = [&](const LlamacppGpuInventory& inv, const std::string& device = "",
                        LlamacppGpuEnv env = {}) {
        return select_llamacpp_split_memory(LlamacppGpuApi::Vulkan, inv, device, env);
    };
    check(total(vk(vk_inv)) == 36.0 && count(vk(vk_inv)) == 2,
          "Vulkan split: NVIDIA + AMD discrete GPUs together");
    {
        LlamacppGpuEnv env;
        env.ggml_vk_visible_devices = "0,1";
        check(!vk(vk_inv, "", env), "Vulkan split: raw GGML_VK_VISIBLE_DEVICES indices are unknown");
    }
    check(!vk(vk_inv, "Vulkan0,Vulkan1"),
          "Vulkan split: explicit ordinals are ambiguous next to an iGPU");
    auto vk_dgpu_only = vk_inv;
    vk_dgpu_only.amd_igpu = GPUInfo{};
    check(total(vk(vk_dgpu_only, "Vulkan1,Vulkan0")) == 36.0 && !vk(vk_dgpu_only, "Vulkan0"),
          "Vulkan split: a complete list of the only discrete GPUs");
    auto vk_intel = vk_dgpu_only;
    vk_intel.other_discrete = 1;
    check(total(vk(vk_intel)) == 36.0 && !vk(vk_intel, "Vulkan0,Vulkan1"),
          "Vulkan split: an unmeasured Intel GPU only blocks explicit lists");
    auto vk_no_nvidia_icd = vk_dgpu_only;
    vk_no_nvidia_icd.vulkan_nvidia = false;
    check(!vk(vk_no_nvidia_icd), "Vulkan split: a GPU without a Vulkan driver is not used");
    vk_no_nvidia_icd.amd_dgpus.push_back(amd_gpu(16.0, 2.0, 2, "GPU-9070b"));
    check(total(vk(vk_no_nvidia_icd)) == 29.0,
          "Vulkan split: only GPUs of vendors with a Vulkan driver are counted");
    {
        // A fixed path would let parallel test runs delete each other's manifests.
        const auto dir = std::filesystem::temp_directory_path() /
            ("lemon_vk_icd_test_" + std::to_string(std::random_device{}()));
        std::filesystem::create_directories(dir);
        std::ofstream(dir / "radeon_icd.x86_64.json") << "{}";
        std::ofstream(dir / "nvidia_icd.json.disabled") << "{}";
        std::filesystem::create_directory(dir / "nvidia_backup.json");
        const auto amd_only = llamacpp_vulkan_drivers({dir.string()}, std::nullopt, std::nullopt);
        std::ofstream(dir / "nvidia_icd.json") << "{}";
        const auto both = llamacpp_vulkan_drivers({dir.string(), "/nonexistent"},
                                                  std::nullopt, std::nullopt);
        const auto overridden = llamacpp_vulkan_drivers(
            {dir.string()}, std::string("/opt/x/nvidia_icd.json"), std::nullopt);
        const auto added = llamacpp_vulkan_drivers(
            {}, std::nullopt, std::string("/a/amd_icd64.json:/b/nvidia_icd.json"));
        check(amd_only.amd && !amd_only.nvidia && both.amd && both.nvidia &&
              overridden.nvidia && !overridden.amd && added.amd && added.nvidia,
              "Vulkan ICD manifests decide which vendors ggml-vulkan sees");
        const auto override_with_add = llamacpp_vulkan_drivers(
            {dir.string()}, std::string("/a/radeon_icd.json"), std::string("/b/nvidia_icd.json"));
        check(override_with_add.amd && !override_with_add.nvidia,
              "Vulkan ICD override suppresses additional driver files");
        const auto empty_override = llamacpp_vulkan_drivers(
            {dir.string()}, std::string(""), std::string("/b/nvidia_icd.json"));
        check(!empty_override.amd && !empty_override.nvidia,
              "Vulkan ICD empty override must not infer additional drivers");
        const auto select_filtered = llamacpp_vulkan_drivers(
            {dir.string()}, std::nullopt, std::nullopt, "radeon*");
        const auto disable_filtered = llamacpp_vulkan_drivers(
            {dir.string()}, std::nullopt, std::nullopt, nullptr, "nvidia*");
        check(!select_filtered.amd && !select_filtered.nvidia &&
              !disable_filtered.amd && !disable_filtered.nvidia,
              "Vulkan loader filters prevent inferring a multi-GPU split");
        std::filesystem::remove_all(dir);
    }
    check(!select_llamacpp_split_memory(LlamacppGpuApi::Metal, cuda_inv, "", {}) &&
          !select_llamacpp_split_memory(LlamacppGpuApi::None, cuda_inv, "", {}),
          "Metal and non-GPU builds never split");

    check(llamacpp_gpu_api("cuda") == LlamacppGpuApi::Cuda &&
          llamacpp_gpu_api("rocm") == LlamacppGpuApi::Rocm &&
          llamacpp_gpu_api("rocm-nightly") == LlamacppGpuApi::Rocm &&
          llamacpp_gpu_api("vulkan") == LlamacppGpuApi::Vulkan &&
          llamacpp_gpu_api("metal") == LlamacppGpuApi::Metal &&
          llamacpp_gpu_api("nathanw") == LlamacppGpuApi::None &&
          llamacpp_gpu_api("halobox") == LlamacppGpuApi::None &&
          llamacpp_gpu_api("system") == LlamacppGpuApi::None &&
          llamacpp_gpu_api("cpu") == LlamacppGpuApi::None,
          "backend to GPU API mapping (containers and system binaries excluded)");

    const auto fit_mode = [](const std::string& args, const char* mode = nullptr,
                             const char* tensor = nullptr, const char* fit = nullptr,
                             const char* main_gpu = nullptr, const char* gpu_layers = nullptr) {
        return llamacpp_layer_split_fit_mode(args, mode, tensor, nullptr, nullptr, fit, main_gpu,
                                             gpu_layers);
    };
    check(fit_mode("") == std::optional<bool>(true) &&
          fit_mode("--split-mode layer") == std::optional<bool>(true) &&
          fit_mode("-sm layer", "none") == std::optional<bool>(true),
          "layer split by default, CLI over env");
    check(fit_mode("--fit on", nullptr, nullptr, "off") == std::optional<bool>(true) &&
          fit_mode("--fit=on", nullptr, nullptr, "off") == std::optional<bool>(true),
          "explicit --fit on overrides inherited fit off");
    check(fit_mode("--fit enabled") == std::optional<bool>(true) &&
          fit_mode("", nullptr, nullptr, "enabled") == std::optional<bool>(true),
          "--fit enabled is truthy like llama.cpp's is_truthy");
    check(fit_mode("--fit off") == std::optional<bool>(false) &&
          fit_mode("-fit=off") == std::optional<bool>(false) &&
          fit_mode("", nullptr, nullptr, "off") == std::optional<bool>(false) &&
          fit_mode("", nullptr, nullptr, "invalid") == std::optional<bool>(false),
          "fit off (or unknown) selects the proportional split model");
    check(!fit_mode("--main-gpu 1") && !fit_mode("", nullptr, nullptr, nullptr, "1") &&
          !fit_mode("--split-mode none") && !fit_mode("-sm row") &&
          !fit_mode("--split-mode=tensor") && !fit_mode("", "none") &&
          !fit_mode("--tensor-split 1,0") && !fit_mode("", nullptr, "1,0") &&
          !fit_mode("--fit-target 4096") && !fit_mode("--device-draft CUDA0"),
          "row/tensor split or user-controlled placement never aggregates");
    check(fit_mode("-ngl 99") == std::optional<bool>(false) &&
          fit_mode("--fit on -ngl all") == std::optional<bool>(false) &&
          fit_mode("--n-gpu-layers=all") == std::optional<bool>(false) &&
          fit_mode("", nullptr, nullptr, nullptr, nullptr, "99") == std::optional<bool>(false) &&
          fit_mode("-ngl auto", nullptr, nullptr, nullptr, nullptr, "99") ==
              std::optional<bool>(true),
          "an explicit GPU layer count keeps fit from redistributing: proportional model");

    check(fit_mode("--fit on -ngl -1") == std::optional<bool>(true) &&
          fit_mode("", nullptr, nullptr, nullptr, nullptr, "-1") == std::optional<bool>(true) &&
          fit_mode("--fit off -ngl -1") == std::optional<bool>(false),
          "negative-one GPU layers select auto fitting from CLI and environment");

    // vLLM: tensor-parallel workers on the first HIP devices, even shards.
    check(vllm_parallel_world_size("") == std::optional<int>(1) &&
          vllm_parallel_world_size("-tp 2") == std::optional<int>(2) &&
          vllm_parallel_world_size("--tensor-parallel-size=2 -pp 1") == std::optional<int>(2) &&
          !vllm_parallel_world_size("--max-num-seqs 8 --pipeline-parallel-size 2") &&
          !vllm_parallel_world_size("-tp 2 -pp 2"),
          "vLLM world size from tensor and pipeline parallelism");
    check(!vllm_parallel_world_size("-tp x") && !vllm_parallel_world_size("-tp 0") &&
          !vllm_parallel_world_size("-tp 2 -dp 2") &&
          !vllm_parallel_world_size("-tp 65536 -pp 65536"),
          "vLLM: unreadable, overflowing or data-parallel layouts keep the single pool");
    check(!vllm_parallel_world_size("-tp 2 --device-ids 2,3 --distributed-executor-backend mp") &&
          !vllm_parallel_world_size("--device-ids=2,3 -tp 2"),
          "vLLM: explicit worker device IDs keep the single pool");
    check(!vllm_parallel_world_size("-tp 2 --config worker.yaml") &&
          !vllm_parallel_world_size("-tp 2 --num-gpu-blocks-override=64") &&
          vllm_parallel_world_size("-tp 2 --block-size 16") == std::optional<int>(2),
          "vLLM split: config and block count can override capacity, block size alone cannot");
    check(!vllm_parallel_world_size("-tp 2 --gpu-memory-utilization=0.5") &&
          !vllm_parallel_world_size("-tp 2 --device-memory-utilization 0.5") &&
          !vllm_parallel_world_size("-tp 2 --kv-cache-memory-bytes 2147483648"),
          "explicit vLLM memory limits bypass the default split budget");
    check(!vllm_parallel_world_size("-tp 2 --kv_cache_memory_bytes 2147483648") &&
          !vllm_parallel_world_size("-tp 2 --gpu_memory_utilization=0.5") &&
          !vllm_parallel_world_size("-tp 2 --device_ids=2,3") &&
          !vllm_parallel_world_size("-tp 2 --pipeline_parallel_size 2") &&
          vllm_parallel_world_size("--tensor_parallel_size 2") == std::optional<int>(2),
          "vLLM: underscore long options use the same split eligibility rules");
    check(!select_vllm_split_memory(rocm_inv, 2, {}),
          "vLLM split: HIP device 0 is the iGPU, so TP=2 would not use two dGPUs");
    auto vllm_inv = rocm_inv;
    vllm_inv.amd_igpu = GPUInfo{};
    const auto vllm_tp2 = select_vllm_split_memory(vllm_inv, 2, {});
    check(vllm_tp2 && vllm_tp2->device_free_gib == std::vector<double>({14.72, 14.72}) &&
          !vllm_tp2->fit && vllm_tp2->layer_count == 0,
          "vLLM split: every shard is bounded by the smallest GPU");
    auto busy = vllm_inv;
    busy.amd_dgpus[0].vram_used_gb = 24.0;
    const auto busy_split = select_vllm_split_memory(busy, 2, {});
    check(busy_split && busy_split->device_free_gib == std::vector<double>({8.0, 8.0}),
          "less free memory on a larger worker bounds every tensor shard");
    check(!select_vllm_split_memory(vllm_inv, 3, {}) && !select_vllm_split_memory(vllm_inv, 1, {}),
          "vLLM split: more workers than GPUs, or one worker, keep the single pool");
    check(!select_vllm_split_memory(vllm_inv, 2, {},
                                    [](const GPUInfo& g) { return g.uuid != "GPU-9070"; }),
          "vLLM split: a GPU the vLLM build does not support cannot be counted");
    {
        LlamacppGpuEnv env;
        env.hip_visible_devices = "2,1";
        check(select_vllm_split_memory(vllm_inv, 2, env).has_value(),
              "vLLM split: a mask naming exactly the workers' GPUs");
    }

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

    GPUInfo uma_igpu = gpu(96.0, 0.0);
    uma_igpu.virtual_gb = 16.0;
    uma_igpu.virtual_used_gb = 0.0;
    uma_igpu.hip_index = 1;
    std::vector<GPUInfo> dgpu_first{gpu(16.0, 0.0)};
    dgpu_first[0].hip_index = 0;
#ifdef _WIN32
    auto reversed_rocm0 = select_gpu_memory_pool(
        GpuMemoryVendor::Amd, uma_igpu, dgpu_first, {}, unavailable, "ROCm0");
    check(!reversed_rocm0.unified && reversed_rocm0.total_gb == 16.0 &&
          reversed_rocm0.label == "AMD ROCm0",
          "ROCm0 follows hip_index to a dGPU that HIP lists before the iGPU");
    auto reversed_rocm1 = select_gpu_memory_pool(
        GpuMemoryVendor::Amd, uma_igpu, dgpu_first, {}, unavailable, "ROCm1");
    check(reversed_rocm1.unified && reversed_rocm1.total_gb == 112.0,
          "ROCm1 follows hip_index to the iGPU");
    auto reversed_both = select_gpu_memory_pool(
        GpuMemoryVendor::Amd, uma_igpu, dgpu_first, {}, unavailable, "ROCm0,ROCm1");
    check(!reversed_both.unified && reversed_both.total_gb == 16.0,
          "a reversed ROCm list still uses the most constrained GPU");
    check(select_gpu_memory_pool(GpuMemoryVendor::Amd, uma_igpu, dgpu_first, {},
                                 unavailable, "ROCm2").total_gb == 0.0,
          "a ROCm ordinal that no GPU reports selects no pool");
    std::vector<GPUInfo> duplicate_ordinal{gpu(16.0, 0.0)};
    duplicate_ordinal[0].hip_index = 1;
    check(select_gpu_memory_pool(GpuMemoryVendor::Amd, uma_igpu, duplicate_ordinal, {},
                                 unavailable, "ROCm1").total_gb == 0.0,
          "two GPUs with the same hip_index select no pool");
#else
    auto linux_rocm0 = select_gpu_memory_pool(
        GpuMemoryVendor::Amd, uma_igpu, dgpu_first, {}, unavailable, "ROCm0");
    check(linux_rocm0.unified && linux_rocm0.total_gb == 112.0,
          "Linux ROCm0 keeps iGPU-then-dGPU order, since a visibility mask renumbers hip_index");
#endif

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
#ifdef _WIN32
    check(spans("rocm", "") &&
          spans("rocm-stable", "ROCm0") &&
          spans("system", "ROCm0"),
          "Windows ROCm uses both AMD iGPU heaps");
#else
    check(!spans("rocm", "") &&
          !spans("rocm-stable", "ROCm0"),
          "Linux ROCm does not combine the AMD iGPU heaps");
#endif
    check(!spans("halobox", "") &&
          !spans("hrx", ""),
          "HRX runtimes do not combine the AMD iGPU heaps");
#ifndef _WIN32
    check(!spans("system", "ROCm0"), "Linux system llama-server on ROCm keeps one heap");
#endif
    check(spans("system", "Vulkan0") &&
          !spans("system", ""),
          "system llama-server combines the heaps only for a named GPU device");
    check(!spans("", "") &&
          !spans("cuda", "CUDA0") &&
          !spans("metal", ""),
          "unknown and non-AMD targets do not combine the heaps");
    check(!gpu_memory_spans_amd_heaps("vulkan", "", nvidia) &&
          !gpu_memory_spans_amd_heaps("vulkan", "Vulkan0", nvidia) &&
          gpu_memory_spans_amd_heaps("vulkan", "", {unavailable}),
          "an NVIDIA GPU may be the Vulkan device, so the AMD heaps are not combined");
#ifdef _WIN32
    check(gpu_memory_spans_amd_heaps("rocm", "", nvidia) &&
          gpu_memory_spans_amd_heaps("rocm-stable", "ROCm0", nvidia) &&
          gpu_memory_spans_amd_heaps("system", "ROCm0", nvidia),
          "an NVIDIA GPU cannot take a Windows ROCm load, so the AMD heaps stay combined");
#else
    check(!gpu_memory_spans_amd_heaps("rocm", "", nvidia),
          "Linux ROCm keeps one heap when an NVIDIA GPU is present");
#endif
    check(!gpu_memory_spans_amd_heaps("system", "Vulkan0", nvidia),
          "system llama-server on Vulkan keeps one heap when an NVIDIA GPU is present");

    // ---- Intel dGPU on Vulkan (vulkan_devices.h) ----
    const auto vk_device = [](uint32_t vendor, bool discrete, const std::string& name,
                              double vram_gb, double free_gb) {
        VulkanDevice device;
        device.vendor_id = vendor;
        device.discrete = discrete;
        device.integrated = !discrete;
        device.name = name;
        device.vram_gb = vram_gb;
        device.vram_free_gb = free_gb;
        return device;
    };
    const auto intel_igpu = vk_device(0x8086, false, "Intel(R) UHD Graphics 770", 31.0, 28.0);
    const auto arc = vk_device(0x8086, true, "Intel(R) Arc(TM) B580 Graphics", 12.0, 11.0);
    const auto arc_d3d12 = vk_device(
        0x8086, true, "Microsoft Direct3D12 (Intel(R) Arc(TM) B580 Graphics)", 12.0, 11.0);
    const auto geforce = vk_device(0x10de, true, "NVIDIA GeForce RTX 4090", 24.0, 22.0);
    auto cpu_device = vk_device(0x10005, false, "llvmpipe", 60.0, 50.0);
    cpu_device.integrated = false;

    check(vulkan_mask_without_igpus({intel_igpu, arc}) == "1" &&
          vulkan_mask_without_igpus({arc, intel_igpu, cpu_device}) == "0",
          "Vulkan mask leaves only the Intel dGPU next to an iGPU");
    check(vulkan_mask_without_igpus({intel_igpu, geforce, arc}) == "1,2",
          "Vulkan mask keeps the other dGPUs");
    check(vulkan_mask_without_igpus({arc_d3d12, intel_igpu, arc}) == "2",
          "Vulkan mask drops the Direct3D 12 view of the same GPU");
    check(vulkan_mask_without_igpus({arc, cpu_device}).empty() &&
          vulkan_mask_without_igpus({intel_igpu}).empty() &&
          vulkan_mask_without_igpus({intel_igpu, geforce}).empty() &&
          vulkan_mask_without_igpus({}).empty(),
          "Vulkan mask is only set for an iGPU next to an Intel dGPU");

    const auto arcs = intel_dgpus_from_vulkan({cpu_device, intel_igpu, arc});
    check(arcs.size() == 1 && arcs[0].index == 1 && arcs[0].vram_gb == 12.0 &&
          arcs[0].vram_used_gb == 1.0,
          "Intel dGPU carries its ggml ordinal and memory");
    const auto pinned = intel_dgpus_from_vulkan({cpu_device, intel_igpu, arc}, "2");
    check(pinned.size() == 1 && pinned[0].index == 0 &&
          intel_dgpus_from_vulkan({cpu_device, intel_igpu, arc}, "1").empty() &&
          intel_dgpus_from_vulkan({cpu_device, intel_igpu, arc}, "7").empty(),
          "inherited GGML_VK_VISIBLE_DEVICES renumbers or hides the Intel dGPU");
    check(intel_dgpus_from_vulkan({vk_device(0x8086, true, "Arc", 8.0, -1.0)})[0].vram_used_gb < 0.0,
          "a driver without a memory budget leaves the usage unknown");

    check(vulkan_shows_other_dgpu({geforce, intel_igpu, arc}) &&
          vulkan_shows_other_dgpu({geforce, intel_igpu, arc}, "0,2") &&
          !vulkan_shows_other_dgpu({geforce, intel_igpu, arc}, "1,2") &&
          !vulkan_shows_other_dgpu({arc_d3d12, intel_igpu, arc}),
          "inherited GGML_VK_VISIBLE_DEVICES decides whether another dGPU is in use");

    const auto intel_pool = [&](const GPUInfo& igpu, const std::vector<GPUInfo>& amd_gpus,
                                const std::vector<GPUInfo>& nvidia_gpus,
                                const std::vector<GPUInfo>& intel, const std::string& device = "",
                                bool other_dgpu = true) {
        return select_gpu_memory_pool(GpuMemoryVendor::Any, igpu, amd_gpus, nvidia_gpus,
                                      unavailable, device, std::nullopt, intel, other_dgpu);
    };
    const auto arc_pool = intel_pool(amd_igpu, {}, {}, arcs);
    check(arc_pool.vendor == GpuMemoryVendor::Intel && arc_pool.total_gb == 12.0 &&
          arc_pool.used_gb == 1.0 && !arc_pool.unified,
          "an Intel dGPU is sized before the AMD iGPU");
    check(intel_pool(unavailable, {}, {}, arcs).total_gb == 12.0,
          "an Intel dGPU is sized before system RAM");
    check(intel_pool(unavailable, two_amd, {}, arcs).vendor == GpuMemoryVendor::Amd &&
          intel_pool(unavailable, {}, nvidia, arcs).vendor == GpuMemoryVendor::Nvidia,
          "an Intel dGPU does not replace another dGPU");
    check(intel_pool(unavailable, two_amd, {}, arcs, "", false).vendor == GpuMemoryVendor::Intel &&
          intel_pool(unavailable, {}, nvidia, arcs, "", false).vendor == GpuMemoryVendor::Intel,
          "an Intel dGPU is sized when Vulkan does not show the other dGPU");
    check(intel_pool(unavailable, {}, nvidia, arcs, "Vulkan1").vendor == GpuMemoryVendor::Intel &&
          intel_pool(unavailable, {}, nvidia, arcs, "Vulkan0,Vulkan1").vendor ==
              GpuMemoryVendor::Nvidia,
          "an explicit Intel dGPU is sized next to another dGPU");
    check(intel_pool(amd_igpu, {}, {}, arcs, "Vulkan1").vendor == GpuMemoryVendor::Intel &&
          intel_pool(amd_igpu, {}, {}, arcs, "Vulkan0").vendor == GpuMemoryVendor::Amd,
          "an explicit Vulkan ordinal is sized from the Intel dGPU only when it names it");
    check(intel_pool(unavailable, {}, {},
                     intel_dgpus_from_vulkan({vk_device(0x8086, true, "Arc A310", 4.0, 4.0), arc}))
                  .total_gb == 12.0,
          "two Intel dGPUs are sized from the roomier one");
    check(gpu_memory_target_is_vulkan("vulkan", "") &&
          gpu_memory_target_is_vulkan("system", "Vulkan0") &&
          !gpu_memory_target_is_vulkan("system", "") &&
          !gpu_memory_target_is_vulkan("nathanw", "") &&
          !gpu_memory_target_is_vulkan("cpu", ""),
          "only host Vulkan builds are sized from an Intel dGPU");

    return failures == 0 ? 0 : 1;
}
