#include <windows.h>
#include <cstdint>
#include <cstdlib>
#include <cwchar>

#include "capture/ddi11_adapter.h"
#ifdef DCF_DDI12
#include "capture/ddi12_adapter.h"
#endif
#include "common/ipc_protocol.h"
#include "common/logging.h"
#include "common/process_filter.h"

HMODULE g_hProxyModule = nullptr;

namespace {

using PFN_OpenAdapter       = HRESULT (WINAPI*)(void*);
using PFN_OpenAdapter10     = HRESULT (WINAPI*)(void*);
using PFN_OpenAdapter10_2   = HRESULT (WINAPI*)(void*);
using PFN_OpenAdapter12     = HRESULT (WINAPI*)(void*);
using PFN_QueryOglResource  = BOOL    (WINAPI*)(void*);
using PFN_NVAPI_Thunk       = HRESULT (WINAPI*)(uint64_t, uint32_t, void*, size_t);
using PFN_NVDEV_Thunk       = void*   (__cdecl*)(uint32_t);
using PFN_NVENCODEAPI_Thunk = HRESULT (WINAPI*)(uint64_t, uint32_t, void*, size_t);

struct Dx1xDriverProcs {
    HMODULE               hMod              = nullptr;
    PFN_OpenAdapter10     OpenAdapter10     = nullptr;
    PFN_OpenAdapter10_2   OpenAdapter10_2   = nullptr;
    PFN_OpenAdapter12     OpenAdapter12     = nullptr;
    PFN_NVAPI_Thunk       NVAPI_Thunk       = nullptr;
    PFN_NVDEV_Thunk       NVDEV_Thunk       = nullptr;
    PFN_NVENCODEAPI_Thunk NVENCODEAPI_Thunk = nullptr;
};

struct Dx9DriverProcs {
    HMODULE              hMod             = nullptr;
    PFN_OpenAdapter      OpenAdapter      = nullptr;
    PFN_QueryOglResource QueryOglResource = nullptr;
};

struct NvDependencyInfo {
    uint32_t version;          // 0x00010000u
    uint32_t structSize;       // 0x40u (64)
    HMODULE  hNvldumd;         // our nvldumdx.dll module
    HMODULE  hNvGpuComp64;     // <DriverStoreDir>\nvgpucomp64.dll
    HMODULE  hNvMessageBus;    // optional
    HMODULE  hNvCamera;        // optional
    HMODULE  hNvPresent;       // optional
    HMODULE  hNvMemMapStorage; // <DriverStoreDir>\NvMemMapStoragex.dll
    uint64_t reserved;         // 0
};
static_assert(sizeof(NvDependencyInfo) == 64, "NvDependencyInfo must be 64 bytes");
using PFN_SetDependencyInfo = void (__cdecl*)(const NvDependencyInfo*);

INIT_ONCE        g_dirInitOnce  = INIT_ONCE_STATIC_INIT;
wchar_t          g_driverDir[MAX_PATH] = {};
bool             g_driverDirReady = false;

INIT_ONCE        g_depsInitOnce = INIT_ONCE_STATIC_INIT;
NvDependencyInfo g_depInfo = {};

INIT_ONCE        g_dx1xInitOnce = INIT_ONCE_STATIC_INIT;
Dx1xDriverProcs  g_dx1x = {};

INIT_ONCE        g_dx9InitOnce  = INIT_ONCE_STATIC_INIT;
Dx9DriverProcs   g_dx9 = {};

// Thread-local recursion guard so capture engine internal calls never re-enter attach
thread_local bool tls_inOpenAdapter10_2 = false;

// Static 5-slot stub heap function table matching R617 Release nvldumdx.dll layout
struct NvldumdHeapFunctionTable {
    void* (*fn0)();
    void  (*fn1)();
    void  (*fn2)();
    void  (*fn3)();
    void  (*fn4)();
};

void* __cdecl HeapStubRetZero() { return nullptr; }
void  __cdecl HeapStubNoop() {}

const NvldumdHeapFunctionTable g_heapStubTable = {
    &HeapStubRetZero,
    &HeapStubNoop,
    &HeapStubNoop,
    &HeapStubNoop,
    &HeapStubNoop,
};

bool GetProxyDirectory(wchar_t* outDir, size_t outCap) {
    if (!g_hProxyModule || !outDir || outCap == 0) return false;
    DWORD len = GetModuleFileNameW(g_hProxyModule, outDir, static_cast<DWORD>(outCap));
    if (len == 0 || len >= outCap) return false;

    wchar_t* lastSlash = wcsrchr(outDir, L'\\');
    if (!lastSlash) lastSlash = wcsrchr(outDir, L'/');
    if (!lastSlash) return false;
    *lastSlash = L'\0';
    return true;
}

bool StripFileNameInPlace(wchar_t* path) {
    if (!path) return false;
    wchar_t* lastSlash = wcsrchr(path, L'\\');
    if (!lastSlash) lastSlash = wcsrchr(path, L'/');
    if (!lastSlash) return false;
    *lastSlash = L'\0';
    return path[0] != L'\0';
}

bool ValidateDriverStoreDir(const wchar_t* dir) {
    if (!dir || dir[0] == L'\0') return false;
    wchar_t probe[MAX_PATH] = {};
    if (_snwprintf_s(probe, MAX_PATH, _TRUNCATE, L"%s\\nvwgf2umx.dll", dir) < 0) {
        return false;
    }
    return GetFileAttributesW(probe) != INVALID_FILE_ATTRIBUTES;
}

bool ReadDriverDirFromCompanionFile(wchar_t* outDir, size_t outCap) {
    wchar_t dir[MAX_PATH] = {};
    if (!GetProxyDirectory(dir, MAX_PATH)) return false;

    wchar_t txtPath[MAX_PATH] = {};
    if (_snwprintf_s(txtPath, MAX_PATH, _TRUNCATE, L"%s\\nvldumdx_orig_path.txt", dir) < 0) {
        return false;
    }

    HANDLE hFile = CreateFileW(txtPath, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                               nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hFile == INVALID_HANDLE_VALUE) return false;

    char raw[1024] = {};
    DWORD bytesRead = 0;
    BOOL ok = ReadFile(hFile, raw, sizeof(raw) - 1, &bytesRead, nullptr);
    CloseHandle(hFile);
    if (!ok || bytesRead == 0) return false;

    // Strip optional UTF-8 BOM and trailing whitespace/newlines
    const char* start = raw;
    if (bytesRead >= 3 &&
        static_cast<unsigned char>(raw[0]) == 0xEF &&
        static_cast<unsigned char>(raw[1]) == 0xBB &&
        static_cast<unsigned char>(raw[2]) == 0xBF) {
        start += 3;
        bytesRead -= 3;
    }

    while (bytesRead > 0 && (start[bytesRead - 1] == '\r' || start[bytesRead - 1] == '\n' ||
                             start[bytesRead - 1] == ' '  || start[bytesRead - 1] == '\t')) {
        --bytesRead;
    }
    if (bytesRead == 0) return false;

    wchar_t buf[MAX_PATH] = {};
    int wlen = MultiByteToWideChar(CP_UTF8, 0, start, static_cast<int>(bytesRead),
                                   buf, MAX_PATH - 1);
    if (wlen <= 0) return false;
    buf[wlen] = L'\0';

    if (!ValidateDriverStoreDir(buf)) {
        if (!StripFileNameInPlace(buf) || !ValidateDriverStoreDir(buf)) {
            return false;
        }
    }

    wcsncpy_s(outDir, outCap, buf, _TRUNCATE);
    return true;
}

// Self-healing fallback: read untouched Slot[0] (DX9) of the NVIDIA adapter's UserModeDriverName
bool ReadDriverDirFromRegistrySlot0(wchar_t* outDir, size_t outCap) {
    static constexpr const wchar_t* kClassKey =
        L"SYSTEM\\CurrentControlSet\\Control\\Class\\{4d36e968-e325-11ce-bfc1-08002be10318}";

    wchar_t selfDir[MAX_PATH] = {};
    GetProxyDirectory(selfDir, MAX_PATH);

    HKEY hClass = nullptr;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, kClassKey, 0, KEY_READ, &hClass) != ERROR_SUCCESS) {
        return false;
    }

    bool found = false;
    for (DWORD idx = 0; !found; ++idx) {
        wchar_t subName[32] = {};
        DWORD subLen = _countof(subName);
        if (RegEnumKeyExW(hClass, idx, subName, &subLen, nullptr, nullptr, nullptr, nullptr) != ERROR_SUCCESS) {
            break;
        }
        if (subLen != 4) continue;

        HKEY hSub = nullptr;
        if (RegOpenKeyExW(hClass, subName, 0, KEY_READ, &hSub) != ERROR_SUCCESS) continue;

        wchar_t desc[256] = {};
        DWORD descBytes = sizeof(desc);
        DWORD type = 0;
        if (RegQueryValueExW(hSub, L"DriverDesc", nullptr, &type, reinterpret_cast<LPBYTE>(desc), &descBytes) == ERROR_SUCCESS &&
            type == REG_SZ && wcsstr(desc, L"NVIDIA") != nullptr) {

            wchar_t multi[2048] = {};
            DWORD multiBytes = sizeof(multi);
            if (RegQueryValueExW(hSub, L"UserModeDriverName", nullptr, &type,
                                 reinterpret_cast<LPBYTE>(multi), &multiBytes) == ERROR_SUCCESS &&
                type == REG_MULTI_SZ && multi[0] != L'\0') {
                if (StripFileNameInPlace(multi) &&
                    (selfDir[0] == L'\0' || _wcsicmp(multi, selfDir) != 0) &&
                    ValidateDriverStoreDir(multi)) {
                    wcsncpy_s(outDir, outCap, multi, _TRUNCATE);
                    found = true;
                }
            }
        }
        RegCloseKey(hSub);
    }

    RegCloseKey(hClass);
    return found;
}

BOOL CALLBACK InitDriverDirCallback(PINIT_ONCE, PVOID, PVOID*) {
    if (ReadDriverDirFromCompanionFile(g_driverDir, MAX_PATH) ||
        ReadDriverDirFromRegistrySlot0(g_driverDir, MAX_PATH)) {
        g_driverDirReady = true;
        return TRUE;
    }
    dcf_drv::DebugLog(1, 1, "nvldumd", "Failed to locate DriverStore directory for nvwgf2umx.dll");
    return FALSE;
}

bool EnsureDriverDir() {
    InitOnceExecuteOnce(&g_dirInitOnce, InitDriverDirCallback, nullptr, nullptr);
    return g_driverDirReady;
}

HMODULE LoadDriverStoreDependency(const wchar_t* dllName) {
    wchar_t depPath[MAX_PATH] = {};
    if (_snwprintf_s(depPath, MAX_PATH, _TRUNCATE, L"%s\\%s", g_driverDir, dllName) < 0) {
        return nullptr;
    }
    return LoadLibraryExW(depPath, nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
}

BOOL CALLBACK InitDriverDepsCallback(PINIT_ONCE, PVOID, PVOID*) {
    if (!EnsureDriverDir()) return FALSE;

    g_depInfo.version          = 0x00010000u;
    g_depInfo.structSize       = sizeof(NvDependencyInfo);
    g_depInfo.hNvldumd         = g_hProxyModule;
    g_depInfo.hNvGpuComp64     = LoadDriverStoreDependency(L"nvgpucomp64.dll");
    g_depInfo.hNvPresent       = GetModuleHandleW(L"NvPresent64.dll");
    g_depInfo.hNvMemMapStorage = LoadDriverStoreDependency(L"NvMemMapStoragex.dll");
    if (!g_depInfo.hNvGpuComp64) {
        dcf_drv::DebugLog(1, 1, "nvldumd", "LoadLibraryExW failed for nvgpucomp64.dll (err=%lu)", GetLastError());
        return FALSE;
    }
    return TRUE;
}

bool EnsureDriverDepsLoaded() {
    InitOnceExecuteOnce(&g_depsInitOnce, InitDriverDepsCallback, nullptr, nullptr);
    return g_depInfo.hNvGpuComp64 != nullptr;
}

void ApplyDependencyInfo(HMODULE hMod) {
    if (!hMod) return;
    auto pfnSetDep = reinterpret_cast<PFN_SetDependencyInfo>(GetProcAddress(hMod, "SetDependencyInfo"));
    if (pfnSetDep) {
        pfnSetDep(&g_depInfo);
    }
}

BOOL CALLBACK InitDx1xCallback(PINIT_ONCE, PVOID, PVOID*) {
    if (!EnsureDriverDir() || !EnsureDriverDepsLoaded()) return FALSE;

    wchar_t dllPath[MAX_PATH] = {};
    if (_snwprintf_s(dllPath, MAX_PATH, _TRUNCATE, L"%s\\nvwgf2umx.dll", g_driverDir) < 0) {
        return FALSE;
    }

    HMODULE hMod = LoadLibraryExW(dllPath, nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    if (!hMod) {
        dcf_drv::DebugLog(1, 1, "nvldumd", "LoadLibraryExW failed for nvwgf2umx.dll (err=%lu)", GetLastError());
        return FALSE;
    }

    ApplyDependencyInfo(hMod);

    g_dx1x.hMod              = hMod;
    g_dx1x.OpenAdapter10     = reinterpret_cast<PFN_OpenAdapter10>(GetProcAddress(hMod, "OpenAdapter10"));
    g_dx1x.OpenAdapter10_2   = reinterpret_cast<PFN_OpenAdapter10_2>(GetProcAddress(hMod, "OpenAdapter10_2"));
    g_dx1x.OpenAdapter12     = reinterpret_cast<PFN_OpenAdapter12>(GetProcAddress(hMod, "OpenAdapter12"));
    g_dx1x.NVAPI_Thunk       = reinterpret_cast<PFN_NVAPI_Thunk>(GetProcAddress(hMod, "NVAPI_Thunk"));
    g_dx1x.NVDEV_Thunk       = reinterpret_cast<PFN_NVDEV_Thunk>(GetProcAddress(hMod, "NVDEV_Thunk"));
    g_dx1x.NVENCODEAPI_Thunk = reinterpret_cast<PFN_NVENCODEAPI_Thunk>(GetProcAddress(hMod, "NVENCODEAPI_Thunk"));
    return TRUE;
}

bool EnsureDx1xLoaded() {
    InitOnceExecuteOnce(&g_dx1xInitOnce, InitDx1xCallback, nullptr, nullptr);
    return g_dx1x.hMod != nullptr;
}

BOOL CALLBACK InitDx9Callback(PINIT_ONCE, PVOID, PVOID*) {
    if (!EnsureDriverDir() || !EnsureDriverDepsLoaded()) return FALSE;

    wchar_t dllPath[MAX_PATH] = {};
    if (_snwprintf_s(dllPath, MAX_PATH, _TRUNCATE, L"%s\\nvd3dumx.dll", g_driverDir) < 0) {
        return FALSE;
    }

    HMODULE hMod = LoadLibraryExW(dllPath, nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    if (!hMod) {
        dcf_drv::DebugLog(1, 1, "nvldumd", "LoadLibraryExW failed for nvd3dumx.dll (err=%lu)", GetLastError());
        return FALSE;
    }

    ApplyDependencyInfo(hMod);

    g_dx9.hMod             = hMod;
    g_dx9.OpenAdapter      = reinterpret_cast<PFN_OpenAdapter>(GetProcAddress(hMod, "OpenAdapter"));
    g_dx9.QueryOglResource = reinterpret_cast<PFN_QueryOglResource>(GetProcAddress(hMod, "QueryOglResource"));
    return TRUE;
}

bool EnsureDx9Loaded() {
    InitOnceExecuteOnce(&g_dx9InitOnce, InitDx9Callback, nullptr, nullptr);
    return g_dx9.hMod != nullptr;
}

void QuerySharedControlState(bool& outShouldAttach, LONG& outLogLevel,
                             wchar_t* outExeLower, size_t outExeCap) {
    outShouldAttach = false;
    outLogLevel     = 0;

    wchar_t localExe[dcf_drv::kMaxExeNameLen] = {};
    wchar_t* exeBuf = (outExeLower && outExeCap > 0) ? outExeLower : localExe;
    size_t   exeCap = (outExeLower && outExeCap > 0) ? outExeCap : dcf_drv::kMaxExeNameLen;
    dcf_drv::GetCurrentExeBasenameLower(exeBuf, exeCap);

    HANDLE hMap = OpenFileMappingW(FILE_MAP_READ, FALSE, dcf_drv::kSharedMemName);
    if (!hMap) {
        return;
    }

    const auto* ctl = static_cast<const dcf_drv::DcfSharedControl*>(
        MapViewOfFile(hMap, FILE_MAP_READ, 0, 0, sizeof(dcf_drv::DcfSharedControl)));

    if (ctl) {
        if (dcf_drv::IsSharedControlValid(ctl)) {
            outLogLevel = ctl->logLevel; // Pure volatile load (safe on FILE_MAP_READ page)
            if (!dcf_drv::IsHardOsBlacklisted(exeBuf)) {
                outShouldAttach = dcf_drv::ShouldAttachCapture(ctl, exeBuf);
            }
        }
        UnmapViewOfFile(ctl);
    }
    CloseHandle(hMap);
}

LONG QueryControlLogLevel() {
    bool dummyAttach = false;
    LONG logLevel = 0;
    QuerySharedControlState(dummyAttach, logLevel, nullptr, 0);
    return logLevel;
}

} // namespace

extern "C" {

HRESULT WINAPI OpenAdapter(void* pOpen) {
    if (!EnsureDx9Loaded() || !g_dx9.OpenAdapter) return E_FAIL;
    return g_dx9.OpenAdapter(pOpen);
}

HRESULT WINAPI OpenAdapter10(void* pArgs) {
    const LONG logLevel = QueryControlLogLevel();
    if (!EnsureDx1xLoaded() || !g_dx1x.OpenAdapter10) {
        dcf_drv::DebugLog(logLevel > 1 ? logLevel : 1, 1, "nvldumd",
                         "OpenAdapter10 init failed (dir=%d comp=%p mod=%p err=%lu)",
                         g_driverDirReady ? 1 : 0, static_cast<void*>(g_depInfo.hNvGpuComp64),
                         static_cast<void*>(g_dx1x.hMod), GetLastError());
        return E_FAIL;
    }
    HRESULT hr = g_dx1x.OpenAdapter10(pArgs);
    if (logLevel >= 3 || FAILED(hr)) {
        dcf_drv::DebugLog(logLevel > 1 ? logLevel : 1, 3, "nvldumd",
                         "OpenAdapter10 -> hr=0x%08X", static_cast<unsigned>(hr));
    }
    return hr;
}

HRESULT WINAPI OpenAdapter10_2(void* pArgs) {
    bool shouldAttach = false;
    LONG logLevel = 0;
    wchar_t exeLower[dcf_drv::kMaxExeNameLen] = {};
    QuerySharedControlState(shouldAttach, logLevel, exeLower, dcf_drv::kMaxExeNameLen);

    if (logLevel >= 3) {
        dcf_drv::DebugLog(logLevel, 3, "nvldumd",
                         "OpenAdapter10_2 enter (exe=%ls, attach=%d)",
                         exeLower[0] ? exeLower : L"<unknown>",
                         shouldAttach ? 1 : 0);
    }

    if (!EnsureDx1xLoaded() || !g_dx1x.OpenAdapter10_2) {
        dcf_drv::DebugLog(logLevel > 1 ? logLevel : 1, 1, "nvldumd",
                         "OpenAdapter10_2 init failed (exe=%ls, dir=%d, comp=%p, mod=%p, err=%lu)",
                         exeLower[0] ? exeLower : L"<unknown>",
                         g_driverDirReady ? 1 : 0,
                         static_cast<void*>(g_depInfo.hNvGpuComp64),
                         static_cast<void*>(g_dx1x.hMod),
                         GetLastError());
        return E_FAIL;
    }

    HRESULT hr = g_dx1x.OpenAdapter10_2(pArgs);
    if (FAILED(hr) || logLevel >= 3) {
        dcf_drv::DebugLog(logLevel > 1 ? logLevel : 1, FAILED(hr) ? 1 : 3, "nvldumd",
                         "OpenAdapter10_2 real driver returned hr=0x%08X (exe=%ls)",
                         static_cast<unsigned>(hr),
                         exeLower[0] ? exeLower : L"<unknown>");
    }

    if (FAILED(hr) || tls_inOpenAdapter10_2) {
        return hr;
    }

    if (!shouldAttach) {
        // Zero-overhead raw passthrough: original adapter & DDI function pointers untouched
        return hr;
    }

    tls_inOpenAdapter10_2 = true;
    dcf_drv::DebugLog(logLevel, 2, "nvldumd", "Attaching static DDI11 capture on OpenAdapter10_2");
    HRESULT capHr = dcf::AttachAdapter10_2(static_cast<D3D10DDIARG_OPENADAPTER*>(pArgs), g_dx1x.hMod);
    if (FAILED(capHr)) {
        dcf_drv::DebugLog(logLevel > 1 ? logLevel : 1, 1, "nvldumd",
                         "AttachAdapter10_2 failed (hr=0x%08X), continuing with passthrough",
                         static_cast<unsigned>(capHr));
    }
    tls_inOpenAdapter10_2 = false;

    return hr;
}

HRESULT WINAPI OpenAdapter12(void* pArgs) {
    const LONG logLevel = QueryControlLogLevel();
    if (!EnsureDx1xLoaded() || !g_dx1x.OpenAdapter12) {
        dcf_drv::DebugLog(logLevel > 1 ? logLevel : 1, 1, "nvldumd",
                         "OpenAdapter12 init failed (dir=%d comp=%p mod=%p err=%lu)",
                         g_driverDirReady ? 1 : 0, static_cast<void*>(g_depInfo.hNvGpuComp64),
                         static_cast<void*>(g_dx1x.hMod), GetLastError());
        return E_FAIL;
    }
    HRESULT hr = g_dx1x.OpenAdapter12(pArgs);
#ifdef DCF_DDI12
    if (SUCCEEDED(hr)) {
        bool attach = false;
        LONG level = 0;
        wchar_t exe[dcf_drv::kMaxExeNameLen] = {};
        QuerySharedControlState(attach, level, exe, dcf_drv::kMaxExeNameLen);
        if (attach && !dcf::AttachAdapter12(pArgs)) {
            dcf_drv::DebugLog(level, 1, "ddi12", "Unsupported adapter, continuing with passthrough");
        }
    }
#endif
    if (logLevel >= 3 || FAILED(hr)) {
        dcf_drv::DebugLog(logLevel > 1 ? logLevel : 1, 3, "nvldumd",
                         "OpenAdapter12 -> hr=0x%08X", static_cast<unsigned>(hr));
    }
    return hr;
}

BOOL WINAPI QueryOglResource(void* pQuery) {
    if (!EnsureDx9Loaded() || !g_dx9.QueryOglResource) return FALSE;
    return g_dx9.QueryOglResource(pQuery);
}

HRESULT WINAPI NVAPI_Thunk(uint64_t hDevice, uint32_t method, void* data, size_t dataSize) {
    if (!EnsureDx1xLoaded() || !g_dx1x.NVAPI_Thunk) return E_FAIL;
    return g_dx1x.NVAPI_Thunk(hDevice, method, data, dataSize);
}

void* __cdecl NVDEV_Thunk(uint32_t id) {
    if (!EnsureDx1xLoaded() || !g_dx1x.NVDEV_Thunk) return nullptr;
    return g_dx1x.NVDEV_Thunk(id);
}

HRESULT WINAPI NVENCODEAPI_Thunk(uint64_t hDevice, uint32_t method, void* data, size_t dataSize) {
    if (!EnsureDx1xLoaded() || !g_dx1x.NVENCODEAPI_Thunk) return E_FAIL;
    return g_dx1x.NVENCODEAPI_Thunk(hDevice, method, data, dataSize);
}

bool __cdecl useCFGModules() {
    PROCESS_MITIGATION_CONTROL_FLOW_GUARD_POLICY policy = {};
    if (!GetProcessMitigationPolicy(GetCurrentProcess(),
                                    ProcessControlFlowGuardPolicy,
                                    &policy,
                                    sizeof(policy))) {
        return false;
    }
    return policy.EnableControlFlowGuard != 0;
}

uint32_t __cdecl GetNvCameraUsageMode() {
    return 0u;
}

void* __cdecl getNvldumdHeapFunctionTable() {
    return const_cast<NvldumdHeapFunctionTable*>(&g_heapStubTable);
}

} // extern "C"
