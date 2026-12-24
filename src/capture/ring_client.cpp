#include "capture/ring_client.h"

#include "common/logging.h"

#include <algorithm>
#include <cstring>

namespace dcf {
namespace {

bool IsPidAlive(DWORD pid) {
    if (pid == 0) return false;
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!h) {
        return GetLastError() == ERROR_ACCESS_DENIED;
    }
    DWORD exitCode = 0;
    bool alive = (GetExitCodeProcess(h, &exitCode) && exitCode == STILL_ACTIVE);
    CloseHandle(h);
    return alive;
}

} // namespace

RingStreamClient& RingStreamClient::Get() {
    static RingStreamClient inst;
    return inst;
}

RingStreamClient::~RingStreamClient() {
    Shutdown();
}

void RingStreamClient::DisconnectLocked() {
    sessionActive_ = false;
    if (base_) {
        UnmapViewOfFile(base_);
        base_ = nullptr;
    }
    hdr_ = nullptr;
    dataBase_ = nullptr;
    if (hSpaceEvent_) {
        CloseHandle(hSpaceEvent_);
        hSpaceEvent_ = nullptr;
    }
    if (hDataEvent_) {
        CloseHandle(hDataEvent_);
        hDataEvent_ = nullptr;
    }
    if (hMap_) {
        CloseHandle(hMap_);
        hMap_ = nullptr;
    }
}

bool RingStreamClient::EnsureConnected() {
    AcquireSRWLockExclusive(&lock_);

    if (hdr_ && dcf_drv::IsDataRingValid(hdr_) && hDataEvent_ && hSpaceEvent_) {
        ReleaseSRWLockExclusive(&lock_);
        return true;
    }

    DisconnectLocked();

    if (pid_ == 0) {
        pid_ = GetCurrentProcessId();
    }

    hMap_ = OpenFileMappingW(FILE_MAP_READ | FILE_MAP_WRITE, FALSE, dcf_drv::kDataRingMemName);
    if (!hMap_) {
        ReleaseSRWLockExclusive(&lock_);
        return false;
    }

    base_ = static_cast<uint8_t*>(
        MapViewOfFile(hMap_, FILE_MAP_READ | FILE_MAP_WRITE, 0, 0,
                      static_cast<SIZE_T>(dcf_drv::kDataRingTotalBytes)));
    if (!base_) {
        DisconnectLocked();
        ReleaseSRWLockExclusive(&lock_);
        return false;
    }

    hdr_ = reinterpret_cast<dcf_drv::DcfDataRingHeader*>(base_);
    if (!dcf_drv::IsDataRingValid(hdr_)) {
        DisconnectLocked();
        ReleaseSRWLockExclusive(&lock_);
        return false;
    }
    dataBase_ = base_ + dcf_drv::kDataRingHeaderSize;

    hDataEvent_  = OpenEventW(EVENT_MODIFY_STATE | SYNCHRONIZE, FALSE, dcf_drv::kDataRingDataEventName);
    hSpaceEvent_ = OpenEventW(EVENT_MODIFY_STATE | SYNCHRONIZE, FALSE, dcf_drv::kDataRingSpaceEventName);
    if (!hDataEvent_ || !hSpaceEvent_) {
        DisconnectLocked();
        ReleaseSRWLockExclusive(&lock_);
        return false;
    }

    ReleaseSRWLockExclusive(&lock_);
    return true;
}

void RingStreamClient::Shutdown() {
    AcquireSRWLockExclusive(&lock_);
    if (sessionActive_ && hdr_) {
        InterlockedExchange(&hdr_->sessionState, dcf_drv::RING_ABORT);
        if (hDataEvent_) SetEvent(hDataEvent_);
    }
    DisconnectLocked();
    ReleaseSRWLockExclusive(&lock_);
}

bool RingStreamClient::IsDaemonAliveLocked() const {
    if (!hdr_) return false;
    const LONG64 tick = InterlockedCompareExchange64(&hdr_->daemonAliveTickMs, 0, 0);
    if (tick == 0) return false;
    const ULONGLONG now = GetTickCount64();
    const ULONGLONG diff = (now >= static_cast<ULONGLONG>(tick)) ? (now - static_cast<ULONGLONG>(tick)) : 0;
    return diff <= 5000ULL;
}

bool RingStreamClient::BeginSession(uint32_t frameNumber,
                                    uint64_t timeBase,
                                    double timeFreq,
                                    const wchar_t* exeName, uint32_t api) {
    if (api != 11 && api != 12) return false;
    if (!EnsureConnected()) {
        return false;
    }

    AcquireSRWLockExclusive(&lock_);
    if (!hdr_ || !IsDaemonAliveLocked()) {
        ReleaseSRWLockExclusive(&lock_);
        return false;
    }

    // Acquire exclusive producer ownership of the ring (up to 5 s if another process is finishing)
    bool claimed = false;
    const ULONGLONG startMs = GetTickCount64();
    while (GetTickCount64() - startMs < 5000ULL) {
        if (!IsDaemonAliveLocked()) {
            break;
        }
        const LONG curState = InterlockedCompareExchange(&hdr_->sessionState, 0, 0);
        const LONG curPid   = InterlockedCompareExchange(&hdr_->activePid, 0, 0);
        if (curPid == 0 && curState == dcf_drv::RING_IDLE) {
            if (InterlockedCompareExchange(&hdr_->activePid, static_cast<LONG>(pid_), 0) == 0) {
                if (InterlockedCompareExchange(&hdr_->sessionState, 0, 0) == dcf_drv::RING_IDLE) {
                    claimed = true;
                    break;
                }
                InterlockedExchange(&hdr_->activePid, 0);
            }
        } else if (curPid > 0 && !IsPidAlive(static_cast<DWORD>(curPid))) {
            // Stale crashed producer: wait briefly for consumer to reclaim, or reclaim if idle
            Sleep(25);
        } else {
            Sleep(10);
        }
    }

    if (!claimed) {
        ReleaseSRWLockExclusive(&lock_);
        return false;
    }

    InterlockedExchange64(&hdr_->writePos, 0);
    InterlockedExchange64(&hdr_->readPos, 0);
    hdr_->frameNumber = frameNumber;
    hdr_->api = api;
    hdr_->timeBase    = timeBase;
    hdr_->timeFreq    = (timeFreq > 0.0) ? timeFreq : 1.0;
    if (exeName && exeName[0] != L'\0') {
        wcsncpy_s(hdr_->exeName, dcf_drv::kMaxExeNameLen, exeName, _TRUNCATE);
    } else {
        wcsncpy_s(hdr_->exeName, dcf_drv::kMaxExeNameLen, api == 12 ? L"d3d12_app" : L"d3d11_app", _TRUNCATE);
    }
    hdr_->outFilePath[0] = L'\0';

    InterlockedIncrement(&hdr_->sessionSeq);
    MemoryBarrier();
    InterlockedExchange(&hdr_->sessionState, dcf_drv::RING_ACTIVE);
    SetEvent(hDataEvent_);

    sessionActive_ = true;
    ReleaseSRWLockExclusive(&lock_);
    return true;
}

bool RingStreamClient::WriteBytes(const uint8_t* data, size_t size) {
    if (size == 0) return true;
    if (!data) return false;

    AcquireSRWLockExclusive(&lock_);
    if (!sessionActive_ || !hdr_ || !dataBase_) {
        ReleaseSRWLockExclusive(&lock_);
        return false;
    }

    size_t offset = 0;
    while (offset < size) {
        const LONG state = InterlockedCompareExchange(&hdr_->sessionState, 0, 0);
        if (state != dcf_drv::RING_ACTIVE) {
            ReleaseSRWLockExclusive(&lock_);
            return false;
        }

        const LONG64 wPos = InterlockedCompareExchange64(&hdr_->writePos, 0, 0);
        const LONG64 rPos = InterlockedCompareExchange64(&hdr_->readPos, 0, 0);
        const uint64_t used = (wPos >= rPos) ? static_cast<uint64_t>(wPos - rPos)
                                             : dcf_drv::kDataRingCapacity;

        if (used >= dcf_drv::kDataRingCapacity) {
            SetEvent(hDataEvent_);
            bool spaceReady = false;
            for (int waitIter = 0; waitIter < 75; ++waitIter) { // 75 * 200 ms = 15 s
                WaitForSingleObject(hSpaceEvent_, 200);
                if (!IsDaemonAliveLocked()) break;
                if (InterlockedCompareExchange(&hdr_->sessionState, 0, 0) != dcf_drv::RING_ACTIVE) break;
                const LONG64 newR = InterlockedCompareExchange64(&hdr_->readPos, 0, 0);
                if (static_cast<uint64_t>(wPos - newR) < dcf_drv::kDataRingCapacity) {
                    spaceReady = true;
                    break;
                }
            }
            if (!spaceReady) {
                InterlockedExchange(&hdr_->sessionState, dcf_drv::RING_ABORT);
                SetEvent(hDataEvent_);
                sessionActive_ = false;
                ReleaseSRWLockExclusive(&lock_);
                return false;
            }
            continue;
        }

        const size_t freeBytes = static_cast<size_t>(dcf_drv::kDataRingCapacity - used);
        const size_t take = std::min(size - offset, freeBytes);
        const size_t ringOff = static_cast<size_t>(static_cast<uint64_t>(wPos) & dcf_drv::kDataRingMask);
        const size_t firstPart = std::min(take, static_cast<size_t>(dcf_drv::kDataRingCapacity) - ringOff);
        const size_t secondPart = take - firstPart;

        std::memcpy(dataBase_ + ringOff, data + offset, firstPart);
        if (secondPart > 0) {
            std::memcpy(dataBase_, data + offset + firstPart, secondPart);
        }

        MemoryBarrier();
        InterlockedExchange64(&hdr_->writePos, wPos + static_cast<LONG64>(take));
        SetEvent(hDataEvent_);
        offset += take;
    }

    ReleaseSRWLockExclusive(&lock_);
    return true;
}

bool RingStreamClient::EndSession(std::wstring& outSavedPath) {
    outSavedPath.clear();

    AcquireSRWLockExclusive(&lock_);
    if (!sessionActive_ || !hdr_) {
        ReleaseSRWLockExclusive(&lock_);
        return false;
    }

    InterlockedExchange(&hdr_->sessionState, dcf_drv::RING_EOF);
    SetEvent(hDataEvent_);

    bool ok = false;
    for (int waitIter = 0; waitIter < 300; ++waitIter) { // up to 60 s for large LZ4 flush
        const LONG state = InterlockedCompareExchange(&hdr_->sessionState, 0, 0);
        if (state == dcf_drv::RING_DONE_OK) {
            MemoryBarrier();
            outSavedPath = hdr_->outFilePath;
            ok = !outSavedPath.empty();
            break;
        }
        if (state == dcf_drv::RING_DONE_ERR || state == dcf_drv::RING_ABORT) {
            ok = false;
            break;
        }
        if (!IsDaemonAliveLocked()) {
            ok = false;
            break;
        }
        WaitForSingleObject(hSpaceEvent_, 200);
    }

    // Release ring ownership back to IDLE cleanly
    InterlockedExchange(&hdr_->sessionState, dcf_drv::RING_IDLE);
    InterlockedExchange(&hdr_->activePid, 0);
    SetEvent(hDataEvent_);
    sessionActive_ = false;

    ReleaseSRWLockExclusive(&lock_);
    return ok;
}

void RingStreamClient::AbortSession() {
    AcquireSRWLockExclusive(&lock_);
    if (!sessionActive_ || !hdr_) {
        sessionActive_ = false;
        ReleaseSRWLockExclusive(&lock_);
        return;
    }

    InterlockedExchange(&hdr_->sessionState, dcf_drv::RING_ABORT);
    if (hDataEvent_) SetEvent(hDataEvent_);

    for (int waitIter = 0; waitIter < 10; ++waitIter) {
        const LONG state = InterlockedCompareExchange(&hdr_->sessionState, 0, 0);
        if (state == dcf_drv::RING_DONE_ERR || state == dcf_drv::RING_DONE_OK || state == dcf_drv::RING_IDLE) {
            break;
        }
        if (!IsDaemonAliveLocked()) break;
        WaitForSingleObject(hSpaceEvent_, 200);
    }

    InterlockedExchange(&hdr_->sessionState, dcf_drv::RING_IDLE);
    InterlockedExchange(&hdr_->activePid, 0);
    if (hDataEvent_) SetEvent(hDataEvent_);
    sessionActive_ = false;
    ReleaseSRWLockExclusive(&lock_);
}

} // namespace dcf
