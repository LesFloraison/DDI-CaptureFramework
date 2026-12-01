#pragma once

#include "common/ipc_protocol.h"

#include <windows.h>
#include <cstdint>
#include <functional>
#include <string>

namespace rd_ctl {

struct CaptureCompletedEvent {
    bool         success     = false;
    DWORD        pid         = 0;
    uint32_t     frameNumber = 0;
    uint64_t     rawBytes    = 0;
    uint64_t     lz4Bytes    = 0;
    uint64_t     elapsedMs   = 0;
    std::wstring exeName;
    std::wstring filePath;
    std::wstring message;
};

using CaptureEventCallback = std::function<void(const CaptureCompletedEvent&)>;

// Out-of-process capture sink running inside rd_ctl.exe or rd_launcher.exe.
// Receives raw aligned D3D11 RDC chunks over Local\RdDrvDataRing_v1, performs
// 1 MiB streaming LZ4 compression, and writes the .rdc file to disk.
class CaptureRingSink {
public:
    CaptureRingSink() = default;
    ~CaptureRingSink();

    CaptureRingSink(const CaptureRingSink&) = delete;
    CaptureRingSink& operator=(const CaptureRingSink&) = delete;

    void SetEventCallback(CaptureEventCallback cb);
    bool Start(const rd_drv::RdDrvSharedControl* ctl);
    void Stop();
    bool IsRunning() const { return InterlockedCompareExchange(&running_, 0, 0) != 0; }

private:
    static DWORD WINAPI WorkerThreadProc(LPVOID param);
    void RunLoop();
    void ProcessOneSession();
    void NotifyEvent(const CaptureCompletedEvent& ev);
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
    mutable volatile LONG             running_      = 0;
    SRWLOCK                           cbLock_       = SRWLOCK_INIT;
    CaptureEventCallback              eventCallback_;
};

} // namespace rd_ctl
