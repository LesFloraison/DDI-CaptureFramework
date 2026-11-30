#include "capture/ddi11_adapter.h"
#include "capture/ipc_client.h"

#include <windows.h>

BOOL APIENTRY DllMain(HMODULE hModule, DWORD ulReasonForCall, LPVOID lpvReserved) {
    if (ulReasonForCall == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(hModule);
    } else if (ulReasonForCall == DLL_PROCESS_DETACH) {
        if (lpvReserved == nullptr) {
            rd::CaptureIpcClient::Get().Shutdown();
        }
    }
    return TRUE;
}

extern "C" HRESULT __cdecl Capture_OnOpenAdapter10_2(void* pOpenAdapterArgs, HMODULE hOrigNvldumd) {
    auto* pArgs = static_cast<D3D10DDIARG_OPENADAPTER*>(pOpenAdapterArgs);
    return rd::AttachAdapter10_2(pArgs, hOrigNvldumd);
}
