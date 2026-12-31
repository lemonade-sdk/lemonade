#include "lemon/system_info.h"
#include <MacTypes.h>

#ifdef __APPLE__

#include <sys/sysctl.h>
#include <mach/mach.h>
#include <IOKit/IOKitLib.h>
#include <Metal/Metal.h>
#include <sstream>
#include <iomanip>

namespace lemon {

std::vector<GPUInfo> MacOSSystemInfo::detect_metal_gpus() {
    std::vector<GPUInfo> gpus;
    //Check to make sure we are on at least version 10.11 to support Metal API
    if (@available(macOS 10.11, *)) {
        // Use Metal to enumerate available GPUs
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        if (device) {
            GPUInfo gpu;
            NSString* deviceName = device.name;
            std::string device_name_str = deviceName ? [deviceName UTF8String] : "Unknown Metal Device";
            NSLog(@"[Metal] Detected device: %s", device_name_str.c_str());
            gpu.name = device_name_str;
            gpu.available = true;
            if (@available(macOS 10.15, *)) {
                gpu.unified_memory = [device hasUnifiedMemory];
            }

            // Get VRAM size
            uint64_t vram_bytes = [device recommendedMaxWorkingSetSize];
            gpu.vram_gb = vram_bytes / (1024.0 * 1024.0 * 1024.0);

            gpu.driver_version = "Metal";
            gpus.push_back(gpu);

            // Metal can have multiple devices - enumerate all
            @autoreleasepool {
                NSArray<id<MTLDevice>> *devices = MTLCopyAllDevices();
                for (id<MTLDevice> dev in devices) {
                    if (dev != device) {  // Skip the default device we already added
                        GPUInfo additional_gpu;
                        additional_gpu.name = [dev.name UTF8String];
                        additional_gpu.available = true;
                        if (@available(macOS 10.15, *)) {
                            additional_gpu.unified_memory = [dev hasUnifiedMemory];
                        }

                        uint64_t additional_vram = [dev recommendedMaxWorkingSetSize];
                        additional_gpu.vram_gb = additional_vram / (1024.0 * 1024.0 * 1024.0);
                        additional_gpu.driver_version = [dev.architecture.name UTF8String];
                        gpus.push_back(additional_gpu);
                    }
                }
                devices = nil;
            }
        }
        if (gpus.empty()) {
            GPUInfo gpu;
            gpu.available = false;
            gpu.error = "No Metal-compatible GPU found";
            gpus.push_back(gpu);
        }

        return gpus;
    }
    else {
        return {}; // or return empty vector
    }
}

// Apple Silicon presents a single unified-memory pool shared by CPU and GPU.
// Report it as a GPUInfo so auto-tune can treat it like any other GPU device:
//   vram_gb     = Metal's recommended GPU working-set budget (recommendedMaxWorkingSetSize)
//   virtual_gb  = total physical RAM (hw.memsize), the rest of the unified pool
GPUInfo MacOSSystemInfo::get_apple_silicon_device() {
    GPUInfo gpu;

    // Total unified memory (physical RAM).
    uint64_t mem_bytes = 0;
    size_t size = sizeof(mem_bytes);
    double total_ram_gb = 0.0;
    if (sysctlbyname("hw.memsize", &mem_bytes, &size, nullptr, 0) == 0 && mem_bytes > 0) {
        total_ram_gb = mem_bytes / (1024.0 * 1024.0 * 1024.0);
    }

    // Metal's advertised GPU working-set budget (a conservative slice of unified memory).
    std::vector<GPUInfo> metal_gpus = detect_metal_gpus();
    if (!metal_gpus.empty() && metal_gpus[0].available) {
        gpu = metal_gpus[0];
        gpu.virtual_gb = total_ram_gb;
        return gpu;
    }

    // No Metal device (e.g. very old macOS): fall back to reporting RAM only.
    if (total_ram_gb > 0.0) {
        gpu.available = true;
        gpu.name = "Apple Silicon (unified memory)";
        gpu.vram_gb = total_ram_gb;
        gpu.virtual_gb = total_ram_gb;
        gpu.unified_memory = true;
        return gpu;
    }

    gpu.available = false;
    gpu.error = "Could not determine Apple Silicon unified memory";
    return gpu;
}

// Detect Thunderbolt-attached AMD discrete GPUs driven by amdgpu_mac via the
// read-only MacLinuxGPUDevice dictionary published on its IOUserService in
// IORegistry (requires no DriverKit UserClient entitlement on lemond).
std::vector<GPUInfo> MacOSSystemInfo::get_amd_dgpu_devices() {
    std::vector<GPUInfo> gpus;

    @autoreleasepool {
        CFMutableDictionaryRef matching = IOServiceMatching("IOUserService");
        if (matching) {
            io_iterator_t iter = IO_OBJECT_NULL;
            if (IOServiceGetMatchingServices(MACH_PORT_NULL, matching, &iter) == KERN_SUCCESS) {
                io_service_t service = IO_OBJECT_NULL;
                while ((service = IOIteratorNext(iter)) != IO_OBJECT_NULL) {
                    CFTypeRef prop = IORegistryEntryCreateCFProperty(
                        service, CFSTR("MacLinuxGPUDevice"), kCFAllocatorDefault, 0);
                    if (prop) {
                        if (CFGetTypeID(prop) == CFDictionaryGetTypeID()) {
                            NSDictionary* dev = (__bridge NSDictionary*)prop;
                            NSNumber* vendorId = [dev objectForKey:@"VendorID"];
                            NSString* productName = [dev objectForKey:@"Name"];
                            NSString* gfxTarget = [dev objectForKey:@"GFXTarget"];
                            NSNumber* vramBytes = [dev objectForKey:@"VRAMBytes"];

                            // MacLinuxGPUDevice is published at dext Start() from PCI config
                            // registers before any client calls InitDevice (when DriverProbed is
                            // still false). Report cold GPUs too so loom-serve can open the
                            // device and trigger lazy initialization via libmlg_drm.
                            bool isAmd = (!vendorId || [vendorId unsignedIntValue] == 0x1002u);
                            if (isAmd && (vendorId || productName.length > 0 || gfxTarget.length > 0)) {
                                GPUInfo gpu;
                                gpu.available = true;
                                gpu.unified_memory = false;
                                gpu.driver_version = "amdgpu_mac";

                                std::string display = productName.length > 0
                                    ? std::string([productName UTF8String])
                                    : "AMD Radeon GPU";
                                std::string gfx = gfxTarget.length > 0
                                    ? std::string([gfxTarget UTF8String])
                                    : "";

                                gpu.display_name = display;
                                if (!gfx.empty() && display.find(gfx) == std::string::npos) {
                                    gpu.name = display + " (" + gfx + ")";
                                } else {
                                    gpu.name = display;
                                }

                                if (vramBytes && [vramBytes unsignedLongLongValue] > 0) {
                                    gpu.vram_gb = static_cast<double>([vramBytes unsignedLongLongValue]) /
                                                  (1024.0 * 1024.0 * 1024.0);
                                }
                                gpus.push_back(std::move(gpu));
                            }
                        }
                        CFRelease(prop);
                    }
                    IOObjectRelease(service);
                }
                IOObjectRelease(iter);
            }
        }
    }

    if (gpus.empty()) {
        GPUInfo gpu;
        gpu.available = false;
        gpu.error = "No AMD discrete GPU detected on macOS";
        gpus.push_back(gpu);
    }

    return gpus;
}
} // namespace lemon

#endif // __APPLE__
