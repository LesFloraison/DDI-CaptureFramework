#pragma once

#include "common/ipc_protocol.h"

#include <windows.h>
#include <cstdint>
#include <string>

namespace dcf {

// Manages this process's registration and trigger polling against Local\DcfSharedCtl_v2.
class CaptureIpcClient {
public:
    static CaptureIpcClient& Get();

    // Connects (or reconnects lazily) to shared control memory and claims a slot in procs[].
    bool EnsureConnected();
    void Shutdown();

    // Called once per Present/frame boundary. Updates heartbeat + frameCount,
    // and returns true if a new capture trigger (per-process or global) arrived.
    bool PollTriggerOnPresent(uint64_t frameCount, LONG api = 11);

    void SetCaptureState(dcf_drv::CaptureState st);
    void RecordCaptureSaved(const std::wstring& fullPath);

    std::wstring GetCaptureDir();
    std::wstring GetExeName();
    LONG GetLogLevel();

private:
    CaptureIpcClient() = default;
    ~CaptureIpcClient();

    CaptureIpcClient(const CaptureIpcClient&) = delete;
    CaptureIpcClient& operator=(const CaptureIpcClient&) = delete;

    bool TryClaimSlotLocked();

    SRWLOCK                     lock_                    = SRWLOCK_INIT;
    HANDLE                      hMap_                    = nullptr;
    dcf_drv::DcfSharedControl* ctl_                     = nullptr;
    int                         slotIdx_                 = -1;
    LONG                        lastSeenTriggerSeq_      = 0;
    LONG                        lastSeenGlobalTrigger_   = 0;
    DWORD                       pid_                     = 0;
    wchar_t                     exeName_[dcf_drv::kMaxExeNameLen] = {};
};

} // namespace dcf
