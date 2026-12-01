#pragma once

#include "common/ipc_protocol.h"

#include <windows.h>
#include <string>

namespace rd_ctl {

// Out-of-process capture sink running inside rd_ctl.exe daemon.
// Receives raw aligned D3D11 RDC chunks over Local\RdDrvDataRing_v1, performs
// 1 MiB streaming LZ4 compression, and writes the .rdc file to disk.
class CaptureRingSink {
public:
    CaptureRingSink() = default;
    ~CaptureRingSink();

    CaptureRingSink(const CaptureRingSink&) = delete;
    CaptureRingSink& operator=(const CaptureRingSink&) = delete;

    bool Start(const rd_drv::RdDrvSharedControl* ctl);
    void Stop();

private:
    static DWORD WINAPI WorkerThreadProc(LPVOID param);
    void RunLoop();
    void ProcessOneSession();
    std::wstring BuildOutputFilePath(DWORD pid, uint32_t frameNumber, const wchar_t* exeName) const;

    const rd_drv::RdDrvSharedControl* ctl_          = nullptr;
    HANDLE                            hMap_         = nullptr;
    HANDLE                            hDataEvent_   = nullptr;
    HANDLE                            hSpaceEvent_  = nullptr;
    HANDLE                            hThread_      = nullptr;
    uint8_t*                          base_         = nullptr;
    rd_drv::RdDrvDataRingHeader*      hdr_          = nullptr;
    uint8_t*                          dataBase_     = nullptr;
    volatile LONG                     stopRequested_= 0;
};

} // namespace rd_ctl
