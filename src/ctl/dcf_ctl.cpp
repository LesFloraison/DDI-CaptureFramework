#include <windows.h>
#include <sddl.h>
#include <cstdio>
#include <cwchar>
#include <cwctype>
#include <string>
#include <vector>
#include "common/ipc_protocol.h"
#include "common/paths.h"
#include "common/process_filter.h"
#include "ctl/ring_sink.h"

namespace {

volatile bool g_running = true;

BOOL WINAPI ConsoleCtrlHandler(DWORD ctrlType) {
    if (ctrlType == CTRL_C_EVENT || ctrlType == CTRL_BREAK_EVENT || ctrlType == CTRL_CLOSE_EVENT) {
        g_running = false;
        return TRUE;
    }
    return FALSE;
}

const char* ModeToString(LONG mode) {
    switch (mode) {
        case dcf_drv::MODE_DISABLED:  return "disabled";
        case dcf_drv::MODE_WHITELIST: return "whitelist";
        case dcf_drv::MODE_WILDCARD:  return "wildcard (*)";
        default: return "unknown";
    }
}

const char* StateToString(LONG st) {
    switch (st) {
        case dcf_drv::CAP_IDLE:      return "Idle";
        case dcf_drv::CAP_ARMED:     return "Armed";
        case dcf_drv::CAP_RECORDING: return "Recording";
        case dcf_drv::CAP_FLUSHING:  return "Flushing";
        case dcf_drv::CAP_ERROR:     return "Error";
        default: return "Unknown";
    }
}

struct SharedHandle {
    HANDLE hMap = nullptr;
    dcf_drv::DcfSharedControl* ctl = nullptr;

    ~SharedHandle() {
        if (ctl) UnmapViewOfFile(ctl);
        if (hMap) CloseHandle(hMap);
    }

    bool OpenExisting() {
        hMap = OpenFileMappingW(FILE_MAP_READ | FILE_MAP_WRITE, FALSE, dcf_drv::kSharedMemName);
        if (!hMap) return false;
        ctl = static_cast<dcf_drv::DcfSharedControl*>(
            MapViewOfFile(hMap, FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, sizeof(dcf_drv::DcfSharedControl)));
        if (!ctl || !dcf_drv::IsSharedControlValid(ctl)) return false;
        return true;
    }

    bool CreateOrOpen() {
        SECURITY_ATTRIBUTES sa = {};
        sa.nLength = sizeof(sa);
        sa.bInheritHandle = FALSE;
        PSECURITY_DESCRIPTOR pSD = nullptr;
        // Permissive DACL + Low Integrity SACL so Low/Medium/High processes can all read & write
        if (ConvertStringSecurityDescriptorToSecurityDescriptorW(
                L"D:(A;;GA;;;AU)(A;;GA;;;WD)S:(ML;;NW;;;LW)", SDDL_REVISION_1, &pSD, nullptr)) {
            sa.lpSecurityDescriptor = pSD;
        }

        hMap = CreateFileMappingW(INVALID_HANDLE_VALUE, pSD ? &sa : nullptr,
                                  PAGE_READWRITE, 0, sizeof(dcf_drv::DcfSharedControl),
                                  dcf_drv::kSharedMemName);
        DWORD createErr = GetLastError();
        if (pSD) LocalFree(pSD);
        if (!hMap) return false;

        ctl = static_cast<dcf_drv::DcfSharedControl*>(
            MapViewOfFile(hMap, FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, sizeof(dcf_drv::DcfSharedControl)));
        if (!ctl) return false;

        if (createErr != ERROR_ALREADY_EXISTS || !dcf_drv::IsSharedControlValid(ctl)) {
            ZeroMemory(ctl, sizeof(*ctl));
            ctl->magic      = dcf_drv::kSharedMagic;
            ctl->version    = dcf_drv::kSharedVersion;
            ctl->structSize = sizeof(dcf_drv::DcfSharedControl);
            ctl->mode       = dcf_drv::MODE_WHITELIST;
            ctl->hotkeyVk   = VK_F12;
            ctl->logLevel   = 2;
            dcf_drv::GetDefaultCaptureDir(nullptr, ctl->captureDir, dcf_drv::kMaxPathLen);
        }
        return true;
    }
};

void AddToWhitelist(dcf_drv::DcfSharedControl* ctl, const wchar_t* exeName) {
    wchar_t lower[dcf_drv::kMaxExeNameLen] = {};
    size_t i = 0;
    for (; exeName[i] && i + 1 < dcf_drv::kMaxExeNameLen; ++i) {
        lower[i] = static_cast<wchar_t>(towlower(exeName[i]));
    }
    lower[i] = L'\0';
    if (lower[0] == L'\0') return;

    LONG count = ctl->whitelistCount;
    for (LONG k = 0; k < count && k < static_cast<LONG>(dcf_drv::kMaxWhitelist); ++k) {
        if (dcf_drv::EqualsIgnoreCase(ctl->whitelist[k], lower)) {
            return; // already present
        }
    }
    if (count < static_cast<LONG>(dcf_drv::kMaxWhitelist)) {
        wcsncpy_s(ctl->whitelist[count], lower, _TRUNCATE);
        InterlockedExchange(&ctl->whitelistCount, count + 1);
    }
}

void PrintStatus(const dcf_drv::DcfSharedControl* ctl) {
    printf("Control plane active (%ls)\n", dcf_drv::kSharedMemName);
    printf("  Mode       : %s\n", ModeToString(ctl->mode));
    printf("  CaptureDir : %ls\n", ctl->captureDir);
    printf("  Hotkey VK  : 0x%02lX\n", ctl->hotkeyVk);
    printf("  LogLevel   : %ld\n", ctl->logLevel);
    printf("  GlobalSeq  : %ld\n", ctl->globalTriggerSeq);
    printf("  Whitelist (%ld):\n", ctl->whitelistCount);
    for (LONG i = 0; i < ctl->whitelistCount && i < static_cast<LONG>(dcf_drv::kMaxWhitelist); ++i) {
        printf("    - %ls\n", ctl->whitelist[i]);
    }
}

void PrintProcesses(dcf_drv::DcfSharedControl* ctl) {
    printf("%-8s %-28s %-10s %-10s %-8s %s\n",
           "PID", "EXE", "STATE", "FRAMES", "CAPS", "LAST_CAPTURE");
    int live = 0;
    for (uint32_t i = 0; i < dcf_drv::kMaxProcs; ++i) {
        auto& p = ctl->procs[i];
        if (!p.inUse) continue;
        // Clean up stale entries whose process already exited
        HANDLE hProc = OpenProcess(SYNCHRONIZE, FALSE, static_cast<DWORD>(p.pid));
        if (hProc) {
            bool alive = (WaitForSingleObject(hProc, 0) == WAIT_TIMEOUT);
            CloseHandle(hProc);
            if (!alive) {
                InterlockedExchange(&p.inUse, 0);
                continue;
            }
        }
        printf("%-8ld %-28ls %-10s %-10lld %-8ld %ls\n",
               p.pid, p.exeName, StateToString(p.captureState),
               static_cast<long long>(p.frameCount), p.captureCount, p.lastCapturePath);
        ++live;
    }
    if (live == 0) {
        printf("(no attached DX11 processes)\n");
    }
}

void PrintUsage() {
    printf(
        "dcf_ctl - DDI-CaptureFramework D3D11 Driver Proxy Control Plane\n"
        "Usage:\n"
        "  dcf_ctl daemon [--mode disabled|whitelist|wildcard] [--allow a.exe,b.exe] [--out <dir>] [--log 0..3]\n"
        "  dcf_ctl status\n"
        "  dcf_ctl mode <disabled|whitelist|wildcard>\n"
        "  dcf_ctl allow <exe1> [exe2 ...]\n"
        "  dcf_ctl clear\n"
        "  dcf_ctl out <dir>\n"
        "  dcf_ctl list\n"
        "  dcf_ctl capture [--pid <pid> | --exe <name> | --all]\n");
}

} // namespace

int wmain(int argc, wchar_t** argv) {
    if (argc < 2) {
        PrintUsage();
        return 1;
    }

    const wchar_t* cmd = argv[1];

    if (wcscmp(cmd, L"daemon") == 0) {
        SharedHandle sh;
        if (!sh.CreateOrOpen()) {
            fprintf(stderr, "Failed to create shared memory control block (err=%lu)\n", GetLastError());
            return 1;
        }

        for (int i = 2; i < argc; ++i) {
            if (wcscmp(argv[i], L"--mode") == 0 && i + 1 < argc) {
                const wchar_t* m = argv[++i];
                if (wcscmp(m, L"disabled") == 0)       InterlockedExchange(&sh.ctl->mode, dcf_drv::MODE_DISABLED);
                else if (wcscmp(m, L"whitelist") == 0) InterlockedExchange(&sh.ctl->mode, dcf_drv::MODE_WHITELIST);
                else if (wcscmp(m, L"wildcard") == 0)  InterlockedExchange(&sh.ctl->mode, dcf_drv::MODE_WILDCARD);
            } else if (wcscmp(argv[i], L"--allow") == 0 && i + 1 < argc) {
                std::wstring list = argv[++i];
                size_t start = 0;
                while (start < list.size()) {
                    size_t comma = list.find(L',', start);
                    std::wstring item = (comma == std::wstring::npos)
                                            ? list.substr(start)
                                            : list.substr(start, comma - start);
                    AddToWhitelist(sh.ctl, item.c_str());
                    if (comma == std::wstring::npos) break;
                    start = comma + 1;
                }
            } else if (wcscmp(argv[i], L"--out") == 0 && i + 1 < argc) {
                wcsncpy_s(sh.ctl->captureDir, argv[++i], _TRUNCATE);
            } else if (wcscmp(argv[i], L"--log") == 0 && i + 1 < argc) {
                InterlockedExchange(&sh.ctl->logLevel, _wtoi(argv[++i]));
            }
        }

        CreateDirectoryW(sh.ctl->captureDir, nullptr);

        dcf_ctl::CaptureRingSink ringSink;
        if (!ringSink.Start(sh.ctl)) {
            fprintf(stderr, "Failed to start shared-memory capture ring sink (err=%lu)\n", GetLastError());
            return 1;
        }

        SetConsoleCtrlHandler(ConsoleCtrlHandler, TRUE);

        PrintStatus(sh.ctl);
        printf("Daemon running (ring offload active: %ls, 32 MiB).\n", dcf_drv::kDataRingMemName);
        printf("Press F12 in any attached DX11 window to trigger capture, or Ctrl+C to exit.\n");
        fflush(stdout);

        bool wasDown = false;
        while (g_running) {
            LONG vk = sh.ctl->hotkeyVk;
            if (vk > 0) {
                bool isDown = (GetAsyncKeyState(static_cast<int>(vk)) & 0x8000) != 0;
                if (isDown && !wasDown) {
                    LONG seq = InterlockedIncrement(&sh.ctl->globalTriggerSeq);
                    printf("[hotkey] Triggered global capture seq=%ld\n", seq);
                    fflush(stdout);
                }
                wasDown = isDown;
            }
            Sleep(25);
        }

        ringSink.Stop();
        printf("Daemon stopped.\n");
        return 0;
    }

    SharedHandle sh;
    if (!sh.OpenExisting()) {
        fprintf(stderr, "Shared memory control plane is not running. Start 'dcf_ctl daemon' first.\n");
        return 1;
    }

    if (wcscmp(cmd, L"status") == 0) {
        PrintStatus(sh.ctl);
        return 0;
    }
    if (wcscmp(cmd, L"list") == 0) {
        PrintProcesses(sh.ctl);
        return 0;
    }
    if (wcscmp(cmd, L"mode") == 0 && argc >= 3) {
        const wchar_t* m = argv[2];
        if (wcscmp(m, L"disabled") == 0)       InterlockedExchange(&sh.ctl->mode, dcf_drv::MODE_DISABLED);
        else if (wcscmp(m, L"whitelist") == 0) InterlockedExchange(&sh.ctl->mode, dcf_drv::MODE_WHITELIST);
        else if (wcscmp(m, L"wildcard") == 0)  InterlockedExchange(&sh.ctl->mode, dcf_drv::MODE_WILDCARD);
        else { fprintf(stderr, "Invalid mode: %ls\n", m); return 1; }
        printf("Mode set to %s\n", ModeToString(sh.ctl->mode));
        return 0;
    }
    if (wcscmp(cmd, L"allow") == 0 && argc >= 3) {
        for (int i = 2; i < argc; ++i) {
            AddToWhitelist(sh.ctl, argv[i]);
        }
        PrintStatus(sh.ctl);
        return 0;
    }
    if (wcscmp(cmd, L"clear") == 0) {
        InterlockedExchange(&sh.ctl->whitelistCount, 0);
        ZeroMemory(sh.ctl->whitelist, sizeof(sh.ctl->whitelist));
        printf("Whitelist cleared.\n");
        return 0;
    }
    if (wcscmp(cmd, L"out") == 0 && argc >= 3) {
        wcsncpy_s(sh.ctl->captureDir, argv[2], _TRUNCATE);
        CreateDirectoryW(sh.ctl->captureDir, nullptr);
        printf("CaptureDir set to %ls\n", sh.ctl->captureDir);
        return 0;
    }
    if (wcscmp(cmd, L"capture") == 0) {
        if (argc == 2 || wcscmp(argv[2], L"--all") == 0) {
            LONG seq = InterlockedIncrement(&sh.ctl->globalTriggerSeq);
            printf("Triggered global capture seq=%ld\n", seq);
            return 0;
        }
        if (wcscmp(argv[2], L"--pid") == 0 && argc >= 4) {
            LONG targetPid = _wtol(argv[3]);
            for (uint32_t i = 0; i < dcf_drv::kMaxProcs; ++i) {
                if (sh.ctl->procs[i].inUse && sh.ctl->procs[i].pid == targetPid) {
                    LONG seq = InterlockedIncrement(&sh.ctl->procs[i].triggerSeq);
                    printf("Triggered capture for PID %ld (%ls), seq=%ld\n",
                           targetPid, sh.ctl->procs[i].exeName, seq);
                    return 0;
                }
            }
            fprintf(stderr, "PID %ld not found in attached processes.\n", targetPid);
            return 1;
        }
        if (wcscmp(argv[2], L"--exe") == 0 && argc >= 4) {
            int matched = 0;
            for (uint32_t i = 0; i < dcf_drv::kMaxProcs; ++i) {
                if (sh.ctl->procs[i].inUse && dcf_drv::EqualsIgnoreCase(sh.ctl->procs[i].exeName, argv[3])) {
                    LONG seq = InterlockedIncrement(&sh.ctl->procs[i].triggerSeq);
                    printf("Triggered capture for %ls (PID %ld), seq=%ld\n",
                           sh.ctl->procs[i].exeName, sh.ctl->procs[i].pid, seq);
                    ++matched;
                }
            }
            if (matched == 0) {
                fprintf(stderr, "No attached process matched exe '%ls'.\n", argv[3]);
                return 1;
            }
            return 0;
        }
    }

    PrintUsage();
    return 1;
}
