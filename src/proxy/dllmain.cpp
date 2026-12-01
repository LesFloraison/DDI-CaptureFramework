#include <windows.h>

#include "capture/ipc_client.h"
#include "capture/ring_client.h"

extern HMODULE g_hProxyModule;

// Loader-lock-safe minimal DllMain:
// NEVER call LoadLibrary, registry APIs, or IPC connect inside DllMain.
BOOL APIENTRY DllMain(HMODULE hModule, DWORD reason, LPVOID lpReserved) {
    if (reason == DLL_PROCESS_ATTACH) {
        g_hProxyModule = hModule;
        DisableThreadLibraryCalls(hModule);
    } else if (reason == DLL_PROCESS_DETACH) {
        if (lpReserved == nullptr) {
            rd::RingStreamClient::Get().Shutdown();
            rd::CaptureIpcClient::Get().Shutdown();
        }
    }
    return TRUE;
}
