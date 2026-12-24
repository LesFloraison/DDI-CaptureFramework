#pragma once

#include "common/ipc_protocol.h"

#include <windows.h>
#include <cstdint>
#include <string>

namespace dcf {

// Target-side streaming client for Local\DcfDataRing_v2 (zero CreateFileW / zero LZ4).
class RingStreamClient {
public:
    static RingStreamClient& Get();

    bool EnsureConnected();
    void Shutdown();

    bool BeginSession(uint32_t frameNumber,
                      uint64_t timeBase,
                      double timeFreq,
                      const wchar_t* exeName, uint32_t api = 11);
    bool WriteBytes(const uint8_t* data, size_t size);
    bool EndSession(std::wstring& outSavedPath);
    void AbortSession();

private:
    RingStreamClient() = default;
    ~RingStreamClient();

    RingStreamClient(const RingStreamClient&) = delete;
    RingStreamClient& operator=(const RingStreamClient&) = delete;

    void DisconnectLocked();
    bool IsDaemonAliveLocked() const;

    SRWLOCK                       lock_          = SRWLOCK_INIT;
    HANDLE                        hMap_          = nullptr;
    HANDLE                        hDataEvent_    = nullptr;
    HANDLE                        hSpaceEvent_   = nullptr;
    uint8_t*                      base_          = nullptr;
    dcf_drv::DcfDataRingHeader*  hdr_           = nullptr;
    uint8_t*                      dataBase_      = nullptr;
    bool                          sessionActive_ = false;
    DWORD                         pid_           = 0;
};

} // namespace dcf
