#include <windows.h>

extern HMODULE g_hProxyModule;

// Loader-lock-safe minimal DllMain:
// NEVER call LoadLibrary, registry APIs, or IPC inside DllMain.
BOOL APIENTRY DllMain(HMODULE hModule, DWORD reason, LPVOID /*lpReserved*/) {
    if (reason == DLL_PROCESS_ATTACH) {
        g_hProxyModule = hModule;
        DisableThreadLibraryCalls(hModule);
    }
    return TRUE;
}
