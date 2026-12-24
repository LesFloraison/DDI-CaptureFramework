#include "ctl/ring_sink.h"

#include "common/paths.h"
#include "rdc/rdc_writer.h"

#include <sddl.h>
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <string>

namespace dcf_ctl {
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

bool CreatePermissiveSecAttrs(PSECURITY_DESCRIPTOR& outSD, SECURITY_ATTRIBUTES& outSA) {
    outSD = nullptr;
    outSA = {};
    outSA.nLength = sizeof(outSA);
    outSA.bInheritHandle = FALSE;
    // Permissive DACL + Low Integrity SACL so Low/Medium/High integrity processes can access
    if (ConvertStringSecurityDescriptorToSecurityDescriptorW(
            L"D:(A;;GA;;;AU)(A;;GA;;;WD)S:(ML;;NW;;;LW)", SDDL_REVISION_1, &outSD, nullptr)) {
        outSA.lpSecurityDescriptor = outSD;
        return true;
    }
    return false;
}

} // namespace

CaptureRingSink::~CaptureRingSink() {
    Stop();
}

void CaptureRingSink::SetEventCallback(CaptureEventCallback cb) {
    AcquireSRWLockExclusive(&cbLock_);
    eventCallback_ = std::move(cb);
    ReleaseSRWLockExclusive(&cbLock_);
}

void CaptureRingSink::NotifyEvent(const CaptureCompletedEvent& ev) {
    CaptureEventCallback cbCopy;
    AcquireSRWLockShared(&cbLock_);
    cbCopy = eventCallback_;
    ReleaseSRWLockShared(&cbLock_);
    if (cbCopy) {
        cbCopy(ev);
    }
}

bool CaptureRingSink::Start(const dcf_drv::DcfSharedControl* ctl) {
    if (!ctl) return false;
    Stop();

    ctl_ = ctl;
    InterlockedExchange(&stopRequested_, 0);

    PSECURITY_DESCRIPTOR pSD = nullptr;
    SECURITY_ATTRIBUTES sa = {};
    const bool hasSa = CreatePermissiveSecAttrs(pSD, sa);
    LPSECURITY_ATTRIBUTES pSa = hasSa ? &sa : nullptr;

    const DWORD sizeHi = static_cast<DWORD>(dcf_drv::kDataRingTotalBytes >> 32);
    const DWORD sizeLo = static_cast<DWORD>(dcf_drv::kDataRingTotalBytes & 0xFFFFFFFFULL);
    hMap_ = CreateFileMappingW(INVALID_HANDLE_VALUE, pSa, PAGE_READWRITE,
                               sizeHi, sizeLo, dcf_drv::kDataRingMemName);
    if (hMap_) {
        hDataEvent_  = CreateEventW(pSa, FALSE, FALSE, dcf_drv::kDataRingDataEventName);
        hSpaceEvent_ = CreateEventW(pSa, FALSE, FALSE, dcf_drv::kDataRingSpaceEventName);
    }

    if (pSD) LocalFree(pSD);

    if (!hMap_ || !hDataEvent_ || !hSpaceEvent_) {
        Stop();
        return false;
    }

    base_ = static_cast<uint8_t*>(
        MapViewOfFile(hMap_, FILE_MAP_READ | FILE_MAP_WRITE, 0, 0,
                      static_cast<SIZE_T>(dcf_drv::kDataRingTotalBytes)));
    if (!base_) {
        Stop();
        return false;
    }

    hdr_ = reinterpret_cast<dcf_drv::DcfDataRingHeader*>(base_);
    dataBase_ = base_ + dcf_drv::kDataRingHeaderSize;

    ZeroMemory(hdr_, sizeof(*hdr_));
    hdr_->magic      = dcf_drv::kDataRingMagic;
    hdr_->version    = dcf_drv::kDataRingVersion;
    hdr_->headerSize = dcf_drv::kDataRingHeaderSize;
    hdr_->capacity   = dcf_drv::kDataRingCapacity;
    hdr_->sessionState = dcf_drv::RING_IDLE;
    InterlockedExchange64(&hdr_->daemonAliveTickMs, static_cast<LONG64>(GetTickCount64()));

    hThread_ = CreateThread(nullptr, 0, WorkerThreadProc, this, 0, nullptr);
    if (!hThread_) {
        Stop();
        return false;
    }

    InterlockedExchange(&running_, 1);
    return true;
}

void CaptureRingSink::Stop() {
    InterlockedExchange(&running_, 0);
    InterlockedExchange(&stopRequested_, 1);
    if (hDataEvent_) {
        SetEvent(hDataEvent_);
    }
    if (hThread_) {
        WaitForSingleObject(hThread_, 5000);
        CloseHandle(hThread_);
        hThread_ = nullptr;
    }
    if (hdr_) {
        InterlockedExchange64(&hdr_->daemonAliveTickMs, 0);
    }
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

DWORD WINAPI CaptureRingSink::WorkerThreadProc(LPVOID param) {
    auto* self = static_cast<CaptureRingSink*>(param);
    if (self) {
        self->RunLoop();
    }
    return 0;
}

std::wstring CaptureRingSink::BuildOutputFilePath(DWORD pid,
                                                  uint32_t frameNumber,
                                                  const wchar_t* exeName) const {
    wchar_t defaultDir[MAX_PATH] = {};
    dcf_drv::GetDefaultCaptureDir(nullptr, defaultDir, MAX_PATH);
    std::wstring dir = defaultDir;
    if (ctl_ && ctl_->captureDir[0] != L'\0') {
        dir = ctl_->captureDir;
    }
    EnsureDirectoryTree(dir);

    std::wstring exe = (exeName && exeName[0] != L'\0') ? exeName : L"d3d11_app";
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
                 L"%s_pid%lu_f%u_%04u%02u%02u_%02u%02u%02u.rdc",
                 exe.c_str(),
                 pid,
                 frameNumber,
                 st.wYear, st.wMonth, st.wDay,
                 st.wHour, st.wMinute, st.wSecond);

    if (!dir.empty() && dir.back() != L'\\' && dir.back() != L'/') {
        dir.push_back(L'\\');
    }
    return dir + fileName;
}

void CaptureRingSink::ProcessOneSession() {
    const DWORD pid         = static_cast<DWORD>(InterlockedCompareExchange(&hdr_->activePid, 0, 0));
    const uint32_t frameNum = hdr_->frameNumber;
    const uint64_t timeBase = hdr_->timeBase;
    const double   timeFreq = hdr_->timeFreq;
    wchar_t exeCopy[dcf_drv::kMaxExeNameLen] = {};
    wcsncpy_s(exeCopy, dcf_drv::kMaxExeNameLen, hdr_->exeName, _TRUNCATE);

    const std::wstring outPath = BuildOutputFilePath(pid, frameNum, exeCopy);
    const ULONGLONG tStartMs = GetTickCount64();

    dcf::RdcStreamingWriter writer;
    const uint32_t api = hdr_->api;
    const auto driver = api == 12 ? dcf::kRdcDriver_D3D12 : dcf::kRdcDriver_D3D11;
    if ((api != 11 && api != 12) || !writer.Begin(outPath, timeBase, timeFreq, nullptr, true, driver)) {
        const DWORD err = GetLastError();
        fprintf(stderr, "[sink] Failed to open output RDC '%ls' (err=%lu)\n",
                outPath.c_str(), err);
        fflush(stderr);
        InterlockedExchange(&hdr_->sessionState, dcf_drv::RING_DONE_ERR);
        SetEvent(hSpaceEvent_);

        CaptureCompletedEvent ev = {};
        ev.success     = false;
        ev.pid         = pid;
        ev.frameNumber = frameNum;
        ev.api         = api;
        ev.exeName     = exeCopy;
        ev.filePath    = outPath;
        ev.message     = L"Failed to create output .rdc file";
        NotifyEvent(ev);
        return;
    }

    bool writeOk = true;
    bool aborted = false;
    bool producerDead = false;

    while (InterlockedCompareExchange(&stopRequested_, 0, 0) == 0) {
        InterlockedExchange64(&hdr_->daemonAliveTickMs, static_cast<LONG64>(GetTickCount64()));

        const LONG state  = InterlockedCompareExchange(&hdr_->sessionState, 0, 0);
        const LONG64 wPos = InterlockedCompareExchange64(&hdr_->writePos, 0, 0);
        const LONG64 rPos = InterlockedCompareExchange64(&hdr_->readPos, 0, 0);

        if (state == dcf_drv::RING_ABORT) {
            aborted = true;
            break;
        }

        if (wPos > rPos) {
            // Drain up to 4 MiB per step so SpaceAvail signals frequently
            const uint64_t pending = static_cast<uint64_t>(wPos - rPos);
            const size_t step = static_cast<size_t>(std::min<uint64_t>(pending, 4u * 1024u * 1024u));
            const size_t ringOff = static_cast<size_t>(static_cast<uint64_t>(rPos) & dcf_drv::kDataRingMask);
            const size_t firstPart = std::min(step, static_cast<size_t>(dcf_drv::kDataRingCapacity) - ringOff);
            const size_t secondPart = step - firstPart;

            MemoryBarrier();
            if (!writer.Write(dataBase_ + ringOff, firstPart) ||
                (secondPart > 0 && !writer.Write(dataBase_, secondPart))) {
                writeOk = false;
                break;
            }

            InterlockedExchange64(&hdr_->readPos, rPos + static_cast<LONG64>(step));
            SetEvent(hSpaceEvent_);
            continue;
        }

        if (state == dcf_drv::RING_EOF) {
            break;
        }

        if (pid != 0 && !IsPidAlive(pid)) {
            producerDead = true;
            break;
        }

        WaitForSingleObject(hDataEvent_, 50);
    }

    if (InterlockedCompareExchange(&stopRequested_, 0, 0) != 0) {
        aborted = true;
    }

    if (writeOk && !aborted && !producerDead && writer.Finish()) {
        wcsncpy_s(hdr_->outFilePath, dcf_drv::kMaxPathLen, outPath.c_str(), _TRUNCATE);
        MemoryBarrier();
        InterlockedExchange(&hdr_->sessionState, dcf_drv::RING_DONE_OK);
        SetEvent(hSpaceEvent_);

        const ULONGLONG elapsedMs = GetTickCount64() - tStartMs;
        printf("[sink] Saved '%ls' (raw=%llu bytes, lz4=%llu bytes, %llu ms)\n",
               outPath.c_str(),
               static_cast<unsigned long long>(writer.UncompressedBytes()),
               static_cast<unsigned long long>(writer.CompressedBytes()),
               static_cast<unsigned long long>(elapsedMs));
        fflush(stdout);

        CaptureCompletedEvent ev = {};
        ev.success     = true;
        ev.pid         = pid;
        ev.frameNumber = frameNum;
        ev.api         = api;
        ev.rawBytes    = writer.UncompressedBytes();
        ev.lz4Bytes    = writer.CompressedBytes();
        ev.elapsedMs   = elapsedMs;
        ev.exeName     = exeCopy;
        ev.filePath    = outPath;
        ev.message     = L"Saved capture";
        NotifyEvent(ev);
    } else {
        writer.Abort();
        if (producerDead) {
            InterlockedExchange(&hdr_->sessionState, dcf_drv::RING_IDLE);
            InterlockedExchange(&hdr_->activePid, 0);
        } else {
            InterlockedExchange(&hdr_->sessionState, dcf_drv::RING_DONE_ERR);
        }
        SetEvent(hSpaceEvent_);
        const char* reason = producerDead ? "producer exited" : (aborted ? "aborted" : "write error");
        fprintf(stderr, "[sink] Aborted capture for pid=%lu (%s)\n", pid, reason);
        fflush(stderr);

        CaptureCompletedEvent ev = {};
        ev.success     = false;
        ev.pid         = pid;
        ev.frameNumber = frameNum;
        ev.api         = api;
        ev.elapsedMs   = GetTickCount64() - tStartMs;
        ev.exeName     = exeCopy;
        ev.filePath    = outPath;
        ev.message     = producerDead ? L"Producer exited mid-stream"
                                      : (aborted ? L"Capture aborted" : L"Disk/LZ4 write error");
        NotifyEvent(ev);
    }
}

void CaptureRingSink::RunLoop() {
    while (InterlockedCompareExchange(&stopRequested_, 0, 0) == 0) {
        InterlockedExchange64(&hdr_->daemonAliveTickMs, static_cast<LONG64>(GetTickCount64()));

        const LONG state = InterlockedCompareExchange(&hdr_->sessionState, 0, 0);
        if (state == dcf_drv::RING_ACTIVE || state == dcf_drv::RING_EOF) {
            ProcessOneSession();
            continue;
        }

        if (state == dcf_drv::RING_DONE_OK || state == dcf_drv::RING_DONE_ERR || state == dcf_drv::RING_ABORT) {
            const LONG pid = InterlockedCompareExchange(&hdr_->activePid, 0, 0);
            if (pid == 0 || !IsPidAlive(static_cast<DWORD>(pid))) {
                InterlockedExchange(&hdr_->sessionState, dcf_drv::RING_IDLE);
                InterlockedExchange(&hdr_->activePid, 0);
            } else {
                WaitForSingleObject(hDataEvent_, 20);
            }
            continue;
        }

        // RING_IDLE: check for stale owner PID
        const LONG pid = InterlockedCompareExchange(&hdr_->activePid, 0, 0);
        if (pid != 0 && !IsPidAlive(static_cast<DWORD>(pid))) {
            InterlockedExchange(&hdr_->activePid, 0);
        }

        WaitForSingleObject(hDataEvent_, 50);
    }
}

} // namespace dcf_ctl
