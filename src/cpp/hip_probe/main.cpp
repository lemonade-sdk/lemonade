// Prints HIP's device order on Windows, one "index<TAB>pci_bus_id<TAB>name" line
// per device. lemond runs this as a short-lived child: HIP numbers GPUs in a
// driver order that WMI does not expose, and initializing HIP inside the server
// would keep a HIP context (and a dGPU awake) for the server's lifetime and let a
// driver fault take the server down.

#include "runtime_dll.h"
#include <windows.h>

#include <string>
#include <string_view>

int wmain(int argc, wchar_t** argv) {
    HMODULE hip = nullptr;
    if (argc == 3 && std::wstring_view(argv[1]) == L"--backend-dir") {
        wchar_t system_dir[MAX_PATH] = {};
        const UINT system_length = GetSystemDirectoryW(system_dir, MAX_PATH);
        if (system_length == 0 || system_length >= MAX_PATH) return 2;

        // The probe inherits llama-server's effective PATH (including TheRock).
        // Resolve an absolute filename so we don't accidentally probe the app's
        // own directory or fall back after a higher-priority DLL fails to load.
        const DWORD path_capacity = GetEnvironmentVariableW(L"PATH", nullptr, 0);
        std::wstring path_env(path_capacity, L'\0');
        if (path_capacity != 0) {
            const DWORD length = GetEnvironmentVariableW(L"PATH", path_env.data(), path_capacity);
            if (length >= path_capacity) return 2;
            path_env.resize(length);
        }
        // Probe the exact runtime the backend imports; if that cannot be
        // determined, fail instead of guessing a version.
        const auto runtime_name =
            lemon::hip_probe_detail::hip_runtime_name_for_backend(argv[2]);
        if (!runtime_name) return 2;
        const auto dll = lemon::hip_probe_detail::find_runtime_dll(argv[2], system_dir, path_env,
                                                                   *runtime_name);
        if (!dll.empty()) {
            hip = LoadLibraryExW(dll.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
        }
    } else if (argc == 1) {
        // For system-info, use only the display driver's System32 runtime.
        for (const wchar_t* dll : {L"amdhip64_7.dll", L"amdhip64_6.dll"}) {
            hip = LoadLibraryExW(dll, nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
            if (hip) break;
        }
    } else {
        return 1;
    }
    if (!hip) return 2;

    using GetDeviceCount = int (*)(int*);
    using GetDeviceString = int (*)(char*, int, int);
    auto get_count = reinterpret_cast<GetDeviceCount>(GetProcAddress(hip, "hipGetDeviceCount"));
    auto get_name = reinterpret_cast<GetDeviceString>(GetProcAddress(hip, "hipDeviceGetName"));
    auto get_bus = reinterpret_cast<GetDeviceString>(GetProcAddress(hip, "hipDeviceGetPCIBusId"));
    int count = 0;
    if (!get_count || !get_name || !get_bus || get_count(&count) != 0) return 3;

    HANDLE out = GetStdHandle(STD_OUTPUT_HANDLE);
    for (int i = 0; i < count; ++i) {
        char name[256] = {0};
        char bus[64] = {0};
        get_name(name, sizeof(name), i);
        get_bus(bus, sizeof(bus), i);
        const std::string line = std::to_string(i) + "\t" + bus + "\t" + name + "\n";
        DWORD written = 0;
        WriteFile(out, line.data(), static_cast<DWORD>(line.size()), &written, nullptr);
    }
    return 0;
}
