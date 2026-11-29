#include <windows.h>
#include <cstdio>
#include <cstdint>

int wmain(int argc, wchar_t** argv) {
    const wchar_t* dllPath = (argc >= 2) ? argv[1] : L"nvldumdx_proxy.dll";
    printf("Loading proxy DLL: %ls\n", dllPath);

    HMODULE hProxy = LoadLibraryW(dllPath);
    if (!hProxy) {
        fprintf(stderr, "FAIL: LoadLibraryW failed (err=%lu)\n", GetLastError());
        return 1;
    }

    const char* exports[] = {
        "OpenAdapter",
        "OpenAdapter10",
        "OpenAdapter10_2",
        "OpenAdapter12",
        "QueryOglResource",
        "NVAPI_Thunk",
        "NVDEV_Thunk",
        "NVENCODEAPI_Thunk",
        "useCFGModules",
    };

    for (const char* name : exports) {
        FARPROC fn = GetProcAddress(hProxy, name);
        if (!fn) {
            fprintf(stderr, "FAIL: Missing export '%s'\n", name);
            FreeLibrary(hProxy);
            return 2;
        }
        printf("  OK export %-20s -> %p\n", name, reinterpret_cast<void*>(fn));
    }

    using PFN_useCFGModules = bool (__cdecl*)();
    auto pfnCfg = reinterpret_cast<PFN_useCFGModules>(GetProcAddress(hProxy, "useCFGModules"));
    bool cfg = pfnCfg();
    printf("  OK forwarded useCFGModules() -> %s\n", cfg ? "true" : "false");

    // Verify NVDEV_Thunk forwards through original DriverStore nvldumdx.dll -> nvwgf2umx.dll
    // ID 0 is invalid/context probe; simply verify call completes cleanly without crashing.
    using PFN_NVDEV_Thunk = void* (__cdecl*)(uint32_t);
    auto pfnDev = reinterpret_cast<PFN_NVDEV_Thunk>(GetProcAddress(hProxy, "NVDEV_Thunk"));
    void* etbl = pfnDev(0);
    printf("  OK forwarded NVDEV_Thunk(0)  -> %p\n", etbl);

    if (!FreeLibrary(hProxy)) {
        fprintf(stderr, "FAIL: FreeLibrary failed (err=%lu)\n", GetLastError());
        return 3;
    }

    printf("PASS: Offline proxy load & forwarding smoke test succeeded.\n");
    return 0;
}
