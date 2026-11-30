#include "capture/ipc_client.h"

#include "common/logging.h"
#include "common/process_filter.h"

#include <cstdio>
#include <cwchar>

namespace rd {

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

void EnsureDirectoryTree(const std::wstring& dir) {
    if (dir.empty()) return;
    std::wstring cur;
    cur.reserve(dir.size());
    for (size_t i = 0; i < dir.size(); ++i) {
        wchar_t c = dir[i];
        cur.push_back(c);
        if ((c == L'\\' || c == L'/') && cur.size() > 3) {
            CreateDirectoryW(cur.c_str(), nullptr);
        }
    }
    CreateDirectoryW(cur.c_str(), nullptr);
}

} // namespace

CaptureIpcClient& CaptureIpcClient::Get() {
    static CaptureIpcClient inst;
    return inst;
}

CaptureIpcClient::~CaptureIpcClient() {
    Shutdown();
}

bool CaptureIpcClient::TryClaimSlotLocked() {
    if (!ctl_ || !rd_drv::IsSharedControlValid(ctl_)) {
        return false;
    }

    if (pid_ == 0) {
        pid_ = GetCurrentProcessId();
        rd_drv::GetCurrentExeBasenameLower(exeName_, rd_drv::kMaxExeNameLen);
    }

    // Check if our PID already owns a slot
    for (uint32_t i = 0; i < rd_drv::kMaxProcs; ++i) {
        auto& e = ctl_->procs[i];
        if (InterlockedCompareExchange(&e.inUse, 1, 1) == 1 &&
            static_cast<DWORD>(InterlockedCompareExchange(&e.pid, 0, 0)) == pid_) {
            slotIdx_ = static_cast<int>(i);
            lastSeenTriggerSeq_    = InterlockedCompareExchange(&e.triggerSeq, 0, 0);
            lastSeenGlobalTrigger_ = InterlockedCompareExchange(&ctl_->globalTriggerSeq, 0, 0);
            return true;
        }
    }

    // Try to claim an empty slot
    for (uint32_t i = 0; i < rd_drv::kMaxProcs; ++i) {
        auto& e = ctl_->procs[i];
        if (InterlockedCompareExchange(&e.inUse, 1, 0) == 0) {
            InterlockedExchange(&e.pid, static_cast<LONG>(pid_));
            InterlockedExchange(&e.captureState, rd_drv::CAP_IDLE);
            InterlockedExchange(&e.triggerSeq, 0);
            InterlockedExchange64(&e.frameCount, 0);
            InterlockedExchange64(&e.lastHeartbeatMs, static_cast<LONG64>(GetTickCount64()));
            InterlockedExchange(&e.captureCount, 0);
            wcsncpy_s(e.exeName, rd_drv::kMaxExeNameLen, exeName_, _TRUNCATE);
            e.lastCapturePath[0] = L'\0';

            slotIdx_ = static_cast<int>(i);
            lastSeenTriggerSeq_    = 0;
            lastSeenGlobalTrigger_ = InterlockedCompareExchange(&ctl_->globalTriggerSeq, 0, 0);
            return true;
        }
    }

    // All slots full — reclaim a stale slot belonging to a dead PID
    for (uint32_t i = 0; i < rd_drv::kMaxProcs; ++i) {
        auto& e = ctl_->procs[i];
        LONG existingPid = InterlockedCompareExchange(&e.pid, 0, 0);
        if (existingPid <= 0 || !IsPidAlive(static_cast<DWORD>(existingPid))) {
            if (InterlockedCompareExchange(&e.pid, static_cast<LONG>(pid_), existingPid) == existingPid) {
                InterlockedExchange(&e.inUse, 1);
                InterlockedExchange(&e.captureState, rd_drv::CAP_IDLE);
                InterlockedExchange(&e.triggerSeq, 0);
                InterlockedExchange64(&e.frameCount, 0);
                InterlockedExchange64(&e.lastHeartbeatMs, static_cast<LONG64>(GetTickCount64()));
                InterlockedExchange(&e.captureCount, 0);
                wcsncpy_s(e.exeName, rd_drv::kMaxExeNameLen, exeName_, _TRUNCATE);
                e.lastCapturePath[0] = L'\0';

                slotIdx_ = static_cast<int>(i);
                lastSeenTriggerSeq_    = 0;
                lastSeenGlobalTrigger_ = InterlockedCompareExchange(&ctl_->globalTriggerSeq, 0, 0);
                return true;
            }
        }
    }

    return false;
}

bool CaptureIpcClient::EnsureConnected() {
    AcquireSRWLockExclusive(&lock_);

    if (ctl_ && slotIdx_ >= 0) {
        ReleaseSRWLockExclusive(&lock_);
        return true;
    }

    if (!hMap_) {
        hMap_ = OpenFileMappingW(FILE_MAP_READ | FILE_MAP_WRITE, FALSE, rd_drv::kSharedMemName);
        if (!hMap_) {
            ReleaseSRWLockExclusive(&lock_);
            return false;
        }
    }

    if (!ctl_) {
        ctl_ = static_cast<rd_drv::RdDrvSharedControl*>(
            MapViewOfFile(hMap_, FILE_MAP_READ | FILE_MAP_WRITE, 0, 0,
                          sizeof(rd_drv::RdDrvSharedControl)));
        if (!ctl_ || !rd_drv::IsSharedControlValid(ctl_)) {
            if (ctl_) {
                UnmapViewOfFile(ctl_);
                ctl_ = nullptr;
            }
            CloseHandle(hMap_);
            hMap_ = nullptr;
            ReleaseSRWLockExclusive(&lock_);
            return false;
        }
    }

    bool ok = TryClaimSlotLocked();
    ReleaseSRWLockExclusive(&lock_);
    return ok;
}

void CaptureIpcClient::Shutdown() {
    AcquireSRWLockExclusive(&lock_);
    if (ctl_ && slotIdx_ >= 0 && slotIdx_ < static_cast<int>(rd_drv::kMaxProcs)) {
        auto& e = ctl_->procs[slotIdx_];
        if (static_cast<DWORD>(InterlockedCompareExchange(&e.pid, 0, 0)) == pid_) {
            InterlockedExchange(&e.captureState, rd_drv::CAP_IDLE);
            InterlockedExchange(&e.pid, 0);
            InterlockedExchange(&e.inUse, 0);
        }
    }
    slotIdx_ = -1;
    if (ctl_) {
        UnmapViewOfFile(ctl_);
        ctl_ = nullptr;
    }
    if (hMap_) {
        CloseHandle(hMap_);
        hMap_ = nullptr;
    }
    ReleaseSRWLockExclusive(&lock_);
}

bool CaptureIpcClient::PollTriggerOnPresent(uint64_t frameCount) {
    if (!EnsureConnected()) {
        return false;
    }

    AcquireSRWLockExclusive(&lock_);
    bool triggered = false;
    if (ctl_ && slotIdx_ >= 0) {
        auto& e = ctl_->procs[slotIdx_];
        InterlockedExchange64(&e.frameCount, static_cast<LONG64>(frameCount));
        InterlockedExchange64(&e.lastHeartbeatMs, static_cast<LONG64>(GetTickCount64()));

        LONG curTrig = InterlockedCompareExchange(&e.triggerSeq, 0, 0);
        LONG curGlob = InterlockedCompareExchange(&ctl_->globalTriggerSeq, 0, 0);
        if (curTrig != lastSeenTriggerSeq_) {
            lastSeenTriggerSeq_ = curTrig;
            triggered = true;
        }
        if (curGlob != lastSeenGlobalTrigger_) {
            lastSeenGlobalTrigger_ = curGlob;
            triggered = true;
        }
    }
    ReleaseSRWLockExclusive(&lock_);
    return triggered;
}

void CaptureIpcClient::SetCaptureState(rd_drv::CaptureState st) {
    AcquireSRWLockShared(&lock_);
    if (ctl_ && slotIdx_ >= 0) {
        InterlockedExchange(&ctl_->procs[slotIdx_].captureState, static_cast<LONG>(st));
    }
    ReleaseSRWLockShared(&lock_);
}

void CaptureIpcClient::RecordCaptureSaved(const std::wstring& fullPath) {
    AcquireSRWLockExclusive(&lock_);
    if (ctl_ && slotIdx_ >= 0) {
        auto& e = ctl_->procs[slotIdx_];
        wcsncpy_s(e.lastCapturePath, rd_drv::kMaxPathLen, fullPath.c_str(), _TRUNCATE);
        InterlockedIncrement(&e.captureCount);
        InterlockedExchange(&e.captureState, rd_drv::CAP_IDLE);
    }
    ReleaseSRWLockExclusive(&lock_);
}

std::wstring CaptureIpcClient::GetCaptureDir() {
    std::wstring dir = L"D:\\AGYrepo\\renderduck_drv\\captures";
    AcquireSRWLockShared(&lock_);
    if (ctl_ && ctl_->captureDir[0] != L'\0') {
        dir = ctl_->captureDir;
    }
    ReleaseSRWLockShared(&lock_);
    return dir;
}

std::wstring CaptureIpcClient::GetExeName() {
    AcquireSRWLockExclusive(&lock_);
    if (exeName_[0] == L'\0') {
        pid_ = GetCurrentProcessId();
        rd_drv::GetCurrentExeBasenameLower(exeName_, rd_drv::kMaxExeNameLen);
    }
    std::wstring res = exeName_;
    ReleaseSRWLockExclusive(&lock_);
    return res;
}

LONG CaptureIpcClient::GetLogLevel() {
    LONG lvl = 1;
    AcquireSRWLockShared(&lock_);
    if (ctl_) {
        lvl = InterlockedCompareExchange(&ctl_->logLevel, 0, 0);
    }
    ReleaseSRWLockShared(&lock_);
    return lvl;
}

std::wstring CaptureIpcClient::BuildCaptureFilePath(uint64_t frameNumber) {
    std::wstring dir = GetCaptureDir();
    EnsureDirectoryTree(dir);

    std::wstring exe = GetExeName();
    // Strip .exe suffix if present for cleaner filename
    if (exe.size() > 4 && _wcsicmp(exe.c_str() + exe.size() - 4, L".exe") == 0) {
        exe.resize(exe.size() - 4);
    }
    if (exe.empty()) {
        exe = L"d3d11_app";
    }

    SYSTEMTIME st = {};
    GetLocalTime(&st);

    wchar_t fileName[256] = {};
    _snwprintf_s(fileName, _countof(fileName), _TRUNCATE,
                 L"%s_pid%lu_f%llu_%04u%02u%02u_%02u%02u%02u.rdc",
                 exe.c_str(),
                 GetCurrentProcessId(),
                 static_cast<unsigned long long>(frameNumber),
                 st.wYear, st.wMonth, st.wDay,
                 st.wHour, st.wMinute, st.wSecond);

    if (!dir.empty() && dir.back() != L'\\' && dir.back() != L'/') {
        dir.push_back(L'\\');
    }
    return dir + fileName;
}

} // namespace rd
