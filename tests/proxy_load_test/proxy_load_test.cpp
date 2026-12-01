#include <windows.h>
#include <psapi.h>
#include <cstdio>
#include <cstdint>
#include <cwchar>
#include <vector>

namespace {

bool EndsWithIgnoreCase(const wchar_t* str, const wchar_t* suffix) {
    size_t lenS = wcslen(str);
    size_t lenX = wcslen(suffix);
    if (lenS < lenX) return false;
    return _wcsicmp(str + lenS - lenX, suffix) == 0;
}

bool ContainsIgnoreCase(const wchar_t* str, const wchar_t* needle) {
    if (!str || !needle || !needle[0]) return false;
    const size_t nLen = wcslen(needle);
    for (const wchar_t* p = str; *p; ++p) {
        if (_wcsnicmp(p, needle, nLen) == 0) return true;
    }
    return false;
}

} // namespace

int wmain(int argc, wchar_t** argv) {
    const wchar_t* dllPath = (argc >= 2) ? argv[1] : L"nvldumdx.dll";
    printf("Loading single fused UMD DLL: %ls\n", dllPath);

    HMODULE hUmd = LoadLibraryW(dllPath);
    if (!hUmd) {
        fprintf(stderr, "FAIL: LoadLibraryW failed (err=%lu)\n", GetLastError());
        return 1;
    }

    const char* exports[] = {
        "GetNvCameraUsageMode",
        "OpenAdapter",
        "OpenAdapter10",
        "OpenAdapter10_2",
        "OpenAdapter12",
        "QueryOglResource",
        "NVAPI_Thunk",
        "NVDEV_Thunk",
        "NVENCODEAPI_Thunk",
        "getNvldumdHeapFunctionTable",
        "useCFGModules",
    };

    for (const char* name : exports) {
        FARPROC fn = GetProcAddress(hUmd, name);
        if (!fn) {
            fprintf(stderr, "FAIL: Missing export '%s'\n", name);
            FreeLibrary(hUmd);
            return 2;
        }
        printf("  OK export %-28s -> %p\n", name, reinterpret_cast<void*>(fn));
    }

    using PFN_useCFGModules = bool (__cdecl*)();
    auto pfnCfg = reinterpret_cast<PFN_useCFGModules>(GetProcAddress(hUmd, "useCFGModules"));
    bool cfg = pfnCfg();
    printf("  OK local useCFGModules()             -> %s\n", cfg ? "true" : "false");

    using PFN_GetNvCameraUsageMode = uint32_t (__cdecl*)();
    auto pfnCam = reinterpret_cast<PFN_GetNvCameraUsageMode>(GetProcAddress(hUmd, "GetNvCameraUsageMode"));
    uint32_t cam = pfnCam();
    printf("  OK local GetNvCameraUsageMode()      -> %u\n", cam);

    using PFN_GetHeapTable = void* (__cdecl*)();
    auto pfnHeap = reinterpret_cast<PFN_GetHeapTable>(GetProcAddress(hUmd, "getNvldumdHeapFunctionTable"));
    void** heapTbl = static_cast<void**>(pfnHeap());
    if (!heapTbl || !heapTbl[0] || !heapTbl[1] || !heapTbl[2] || !heapTbl[3] || !heapTbl[4]) {
        fprintf(stderr, "FAIL: getNvldumdHeapFunctionTable returned invalid table (%p)\n", static_cast<void*>(heapTbl));
        FreeLibrary(hUmd);
        return 3;
    }
    using PFN_Heap0 = void* (__cdecl*)();
    using PFN_HeapN = void  (__cdecl*)();
    void* h0 = reinterpret_cast<PFN_Heap0>(heapTbl[0])();
    reinterpret_cast<PFN_HeapN>(heapTbl[1])();
    reinterpret_cast<PFN_HeapN>(heapTbl[2])();
    reinterpret_cast<PFN_HeapN>(heapTbl[3])();
    reinterpret_cast<PFN_HeapN>(heapTbl[4])();
    printf("  OK local getNvldumdHeapFunctionTable -> %p (slot0=%p)\n", static_cast<void*>(heapTbl), h0);

    // Verify NVDEV_Thunk forwards directly to DriverStore nvwgf2umx.dll (bypassing DriverStore nvldumdx.dll)
    using PFN_NVDEV_Thunk = void* (__cdecl*)(uint32_t);
    auto pfnDev = reinterpret_cast<PFN_NVDEV_Thunk>(GetProcAddress(hUmd, "NVDEV_Thunk"));
    void* etbl = pfnDev(0);
    printf("  OK direct NVDEV_Thunk(0)             -> %p\n", etbl);

    // Enumerate loaded modules and assert zero extra DLLs
    DWORD needed = 0;
    EnumProcessModules(GetCurrentProcess(), nullptr, 0, &needed);
    std::vector<HMODULE> mods(needed / sizeof(HMODULE) + 16);
    if (!EnumProcessModules(GetCurrentProcess(), mods.data(),
                            static_cast<DWORD>(mods.size() * sizeof(HMODULE)), &needed)) {
        fprintf(stderr, "FAIL: EnumProcessModules failed (err=%lu)\n", GetLastError());
        FreeLibrary(hUmd);
        return 4;
    }

    const size_t modCount = needed / sizeof(HMODULE);
    int nvldumdxCount = 0;
    int nvwgf2umxCount = 0;
    bool hasBadExtra = false;

    for (size_t i = 0; i < modCount; ++i) {
        wchar_t modPath[MAX_PATH] = {};
        if (GetModuleFileNameExW(GetCurrentProcess(), mods[i], modPath, MAX_PATH) == 0) {
            continue;
        }
        if (EndsWithIgnoreCase(modPath, L"\\nvldumdx.dll")) {
            ++nvldumdxCount;
            printf("  [MOD] nvldumdx.dll : %ls\n", modPath);
            if (ContainsIgnoreCase(modPath, L"DriverStore")) {
                fprintf(stderr, "FAIL: DriverStore nvldumdx.dll was unexpectedly loaded!\n");
                hasBadExtra = true;
            }
        } else if (EndsWithIgnoreCase(modPath, L"\\nvwgf2umx.dll")) {
            ++nvwgf2umxCount;
            printf("  [MOD] nvwgf2umx.dll: %ls\n", modPath);
            if (!ContainsIgnoreCase(modPath, L"DriverStore")) {
                fprintf(stderr, "FAIL: nvwgf2umx.dll was NOT loaded from DriverStore!\n");
                hasBadExtra = true;
            }
        } else if (EndsWithIgnoreCase(modPath, L"\\nvldumdx_proxy.dll") ||
                   EndsWithIgnoreCase(modPath, L"\\ddi11_capture.dll")) {
            fprintf(stderr, "FAIL: Obsolete extra DLL loaded: %ls\n", modPath);
            hasBadExtra = true;
        }
    }

    if (nvldumdxCount != 1 || nvwgf2umxCount != 1 || hasBadExtra) {
        fprintf(stderr, "FAIL: Module invariant violated (nvldumdx=%d, nvwgf2umx=%d, badExtra=%d)\n",
                nvldumdxCount, nvwgf2umxCount, hasBadExtra ? 1 : 0);
        FreeLibrary(hUmd);
        return 5;
    }

    if (!FreeLibrary(hUmd)) {
        fprintf(stderr, "FAIL: FreeLibrary failed (err=%lu)\n", GetLastError());
        return 6;
    }

    printf("PASS: Single-UMD direct forwarding & zero-extra-DLL module check succeeded.\n");
    return 0;
}
