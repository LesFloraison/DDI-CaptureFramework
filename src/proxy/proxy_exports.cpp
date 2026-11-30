#include <windows.h>
#include <cstdint>
#include <cstdlib>
#include <cwchar>
#include "common/ipc_protocol.h"
#include "common/process_filter.h"
#include "common/logging.h"

HMODULE g_hProxyModule = nullptr;

namespace {

using PFN_OpenAdapter                = HRESULT (WINAPI*)(void*);
using PFN_OpenAdapter10              = HRESULT (WINAPI*)(void*);
using PFN_OpenAdapter10_2            = HRESULT (WINAPI*)(void*);
using PFN_OpenAdapter12              = HRESULT (WINAPI*)(void*);
using PFN_QueryOglResource           = BOOL    (WINAPI*)(void*);
using PFN_NVAPI_Thunk                = HRESULT (WINAPI*)(uint64_t, uint32_t, void*, size_t);
using PFN_NVDEV_Thunk                = void*   (__cdecl*)(uint32_t);
using PFN_NVENCODEAPI_Thunk          = HRESULT (WINAPI*)(uint64_t, uint32_t, void*, size_t);
using PFN_useCFGModules              = bool    (__cdecl*)();
using PFN_GetNvCameraUsageMode       = uint32_t(__cdecl*)();
using PFN_getNvldumdHeapFunctionTable = void*  (__cdecl*)();

// Companion capture engine entrypoint (ddi11_capture.dll, loaded lazily ONLY for matched processes)
using PFN_CaptureOnOpenAdapter10_2 = HRESULT (__cdecl*)(void* pOpenAdapterArgs, HMODULE hOrigNvldumd);

struct OrigNvldumdProcs {
    HMODULE                         hOrig                       = nullptr;
    PFN_OpenAdapter                 OpenAdapter                 = nullptr;
    PFN_OpenAdapter10               OpenAdapter10               = nullptr;
    PFN_OpenAdapter10_2             OpenAdapter10_2             = nullptr;
    PFN_OpenAdapter12               OpenAdapter12               = nullptr;
    PFN_QueryOglResource            QueryOglResource            = nullptr;
    PFN_NVAPI_Thunk                 NVAPI_Thunk                 = nullptr;
    PFN_NVDEV_Thunk                 NVDEV_Thunk                 = nullptr;
    PFN_NVENCODEAPI_Thunk           NVENCODEAPI_Thunk           = nullptr;
    PFN_useCFGModules               useCFGModules               = nullptr;
    PFN_GetNvCameraUsageMode        GetNvCameraUsageMode        = nullptr;
    PFN_getNvldumdHeapFunctionTable getNvldumdHeapFunctionTable = nullptr;
};

INIT_ONCE g_origInitOnce = INIT_ONCE_STATIC_INIT;
OrigNvldumdProcs g_orig = {};

INIT_ONCE g_capInitOnce = INIT_ONCE_STATIC_INIT;
HMODULE g_hCaptureDll = nullptr;
PFN_CaptureOnOpenAdapter10_2 g_pfnCaptureOnOpenAdapter10_2 = nullptr;

// Thread-local recursion guard so capture engine internal calls never re-enter proxy capture attach
thread_local bool tls_inOpenAdapter10_2 = false;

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

bool ReadOrigPathFromCompanionFile(wchar_t* outPath, size_t outCap) {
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

    int wlen = MultiByteToWideChar(CP_UTF8, 0, start, static_cast<int>(bytesRead),
                                   outPath, static_cast<int>(outCap - 1));
    if (wlen <= 0) return false;
    outPath[wlen] = L'\0';
    return GetFileAttributesW(outPath) != INVALID_FILE_ATTRIBUTES;
}

// Self-healing fallback: read untouched Slot[0] (DX9) of the NVIDIA adapter's UserModeDriverName
bool ReadOrigPathFromRegistrySlot0(wchar_t* outPath, size_t outCap) {
    static constexpr const wchar_t* kClassKey =
        L"SYSTEM\\CurrentControlSet\\Control\\Class\\{4d36e968-e325-11ce-bfc1-08002be10318}";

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
                // Slot 0 is the first null-terminated string (DX9), untouched by our proxy
                if (wcsstr(multi, L"nvldumdx_proxy") == nullptr &&
                    GetFileAttributesW(multi) != INVALID_FILE_ATTRIBUTES) {
                    wcsncpy_s(outPath, outCap, multi, _TRUNCATE);
                    found = true;
                }
            }
        }
        RegCloseKey(hSub);
    }

    RegCloseKey(hClass);
    return found;
}

BOOL CALLBACK InitOrigNvldumdCallback(PINIT_ONCE, PVOID, PVOID*) {
    wchar_t origPath[MAX_PATH] = {};
    bool ok = ReadOrigPathFromCompanionFile(origPath, MAX_PATH);
    if (!ok) {
        ok = ReadOrigPathFromRegistrySlot0(origPath, MAX_PATH);
    }
    if (!ok) {
        rd_drv::DebugLog(1, 1, "nvproxy", "Failed to locate original DriverStore nvldumdx.dll");
        return FALSE;
    }

    HMODULE hOrig = LoadLibraryExW(origPath, nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    if (!hOrig) {
        rd_drv::DebugLog(1, 1, "nvproxy", "LoadLibraryExW failed for original nvldumdx.dll (err=%lu)", GetLastError());
        return FALSE;
    }

    g_orig.hOrig             = hOrig;
    g_orig.OpenAdapter       = reinterpret_cast<PFN_OpenAdapter>(GetProcAddress(hOrig, "OpenAdapter"));
    g_orig.OpenAdapter10     = reinterpret_cast<PFN_OpenAdapter10>(GetProcAddress(hOrig, "OpenAdapter10"));
    g_orig.OpenAdapter10_2   = reinterpret_cast<PFN_OpenAdapter10_2>(GetProcAddress(hOrig, "OpenAdapter10_2"));
    g_orig.OpenAdapter12     = reinterpret_cast<PFN_OpenAdapter12>(GetProcAddress(hOrig, "OpenAdapter12"));
    g_orig.QueryOglResource  = reinterpret_cast<PFN_QueryOglResource>(GetProcAddress(hOrig, "QueryOglResource"));
    g_orig.NVAPI_Thunk       = reinterpret_cast<PFN_NVAPI_Thunk>(GetProcAddress(hOrig, "NVAPI_Thunk"));
    g_orig.NVDEV_Thunk       = reinterpret_cast<PFN_NVDEV_Thunk>(GetProcAddress(hOrig, "NVDEV_Thunk"));
    g_orig.NVENCODEAPI_Thunk           = reinterpret_cast<PFN_NVENCODEAPI_Thunk>(GetProcAddress(hOrig, "NVENCODEAPI_Thunk"));
    g_orig.useCFGModules               = reinterpret_cast<PFN_useCFGModules>(GetProcAddress(hOrig, "useCFGModules"));
    g_orig.GetNvCameraUsageMode        = reinterpret_cast<PFN_GetNvCameraUsageMode>(GetProcAddress(hOrig, "GetNvCameraUsageMode"));
    g_orig.getNvldumdHeapFunctionTable = reinterpret_cast<PFN_getNvldumdHeapFunctionTable>(GetProcAddress(hOrig, "getNvldumdHeapFunctionTable"));
    return TRUE;
}

bool EnsureOrigLoaded() {
    InitOnceExecuteOnce(&g_origInitOnce, InitOrigNvldumdCallback, nullptr, nullptr);
    return g_orig.hOrig != nullptr;
}

bool CheckIfProcessShouldAttach(LONG& outLogLevel) {
    outLogLevel = 0;

    wchar_t exeLower[rd_drv::kMaxExeNameLen] = {};
    rd_drv::GetCurrentExeBasenameLower(exeLower, rd_drv::kMaxExeNameLen);
    if (rd_drv::IsHardOsBlacklisted(exeLower)) {
        return false;
    }

    HANDLE hMap = OpenFileMappingW(FILE_MAP_READ, FALSE, rd_drv::kSharedMemName);
    if (!hMap) {
        return false;
    }

    const auto* ctl = static_cast<const rd_drv::RdDrvSharedControl*>(
        MapViewOfFile(hMap, FILE_MAP_READ, 0, 0, sizeof(rd_drv::RdDrvSharedControl)));

    bool attach = false;
    if (ctl) {
        if (rd_drv::IsSharedControlValid(ctl)) {
            outLogLevel = ctl->logLevel; // Pure volatile load (safe on FILE_MAP_READ page)
            attach = rd_drv::ShouldAttachCapture(ctl, exeLower);
        }
        UnmapViewOfFile(ctl);
    }
    CloseHandle(hMap);
    return attach;
}

BOOL CALLBACK LoadCaptureDllCallback(PINIT_ONCE, PVOID, PVOID*) {
    wchar_t dir[MAX_PATH] = {};
    if (!GetProxyDirectory(dir, MAX_PATH)) return FALSE;

    wchar_t capPath[MAX_PATH] = {};
    if (_snwprintf_s(capPath, MAX_PATH, _TRUNCATE, L"%s\\ddi11_capture.dll", dir) < 0) {
        return FALSE;
    }

    if (GetFileAttributesW(capPath) == INVALID_FILE_ATTRIBUTES) {
        return FALSE;
    }

    HMODULE hCap = LoadLibraryExW(capPath, nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    if (!hCap) return FALSE;

    auto pfn = reinterpret_cast<PFN_CaptureOnOpenAdapter10_2>(
        GetProcAddress(hCap, "Capture_OnOpenAdapter10_2"));
    if (!pfn) {
        FreeLibrary(hCap);
        return FALSE;
    }

    g_hCaptureDll = hCap;
    g_pfnCaptureOnOpenAdapter10_2 = pfn;
    return TRUE;
}

} // namespace

extern "C" {

HRESULT WINAPI OpenAdapter(void* pOpen) {
    if (!EnsureOrigLoaded() || !g_orig.OpenAdapter) return E_FAIL;
    return g_orig.OpenAdapter(pOpen);
}

HRESULT WINAPI OpenAdapter10(void* pArgs) {
    if (!EnsureOrigLoaded() || !g_orig.OpenAdapter10) return E_FAIL;
    return g_orig.OpenAdapter10(pArgs);
}

HRESULT WINAPI OpenAdapter10_2(void* pArgs) {
    if (!EnsureOrigLoaded() || !g_orig.OpenAdapter10_2) return E_FAIL;

    HRESULT hr = g_orig.OpenAdapter10_2(pArgs);
    if (FAILED(hr) || tls_inOpenAdapter10_2) {
        return hr;
    }

    LONG logLevel = 0;
    if (!CheckIfProcessShouldAttach(logLevel)) {
        // Zero-overhead raw passthrough: original adapter & DDI function pointers untouched
        return hr;
    }

    tls_inOpenAdapter10_2 = true;
    InitOnceExecuteOnce(&g_capInitOnce, LoadCaptureDllCallback, nullptr, nullptr);
    if (g_pfnCaptureOnOpenAdapter10_2) {
        rd_drv::DebugLog(logLevel, 2, "nvproxy", "Attaching ddi11_capture.dll on OpenAdapter10_2");
        HRESULT capHr = g_pfnCaptureOnOpenAdapter10_2(pArgs, g_orig.hOrig);
        if (FAILED(capHr)) {
            rd_drv::DebugLog(logLevel, 1, "nvproxy",
                             "Capture_OnOpenAdapter10_2 failed (hr=0x%08X), continuing with passthrough",
                             static_cast<unsigned>(capHr));
        }
    } else {
        rd_drv::DebugLog(logLevel, 2, "nvproxy", "ddi11_capture.dll failed to load (lastErr=%lu)", GetLastError());
    }
    tls_inOpenAdapter10_2 = false;

    return hr;
}

HRESULT WINAPI OpenAdapter12(void* pArgs) {
    if (!EnsureOrigLoaded() || !g_orig.OpenAdapter12) return E_FAIL;
    return g_orig.OpenAdapter12(pArgs);
}

BOOL WINAPI QueryOglResource(void* pQuery) {
    if (!EnsureOrigLoaded() || !g_orig.QueryOglResource) return FALSE;
    return g_orig.QueryOglResource(pQuery);
}

HRESULT WINAPI NVAPI_Thunk(uint64_t hDevice, uint32_t method, void* data, size_t dataSize) {
    if (!EnsureOrigLoaded() || !g_orig.NVAPI_Thunk) return E_FAIL;
    return g_orig.NVAPI_Thunk(hDevice, method, data, dataSize);
}

void* __cdecl NVDEV_Thunk(uint32_t id) {
    if (!EnsureOrigLoaded() || !g_orig.NVDEV_Thunk) return nullptr;
    return g_orig.NVDEV_Thunk(id);
}

HRESULT WINAPI NVENCODEAPI_Thunk(uint64_t hDevice, uint32_t method, void* data, size_t dataSize) {
    if (!EnsureOrigLoaded() || !g_orig.NVENCODEAPI_Thunk) return E_FAIL;
    return g_orig.NVENCODEAPI_Thunk(hDevice, method, data, dataSize);
}

bool __cdecl useCFGModules() {
    if (!EnsureOrigLoaded() || !g_orig.useCFGModules) return false;
    return g_orig.useCFGModules();
}

uint32_t __cdecl GetNvCameraUsageMode() {
    if (!EnsureOrigLoaded() || !g_orig.GetNvCameraUsageMode) return 0;
    return g_orig.GetNvCameraUsageMode();
}

void* __cdecl getNvldumdHeapFunctionTable() {
    if (!EnsureOrigLoaded() || !g_orig.getNvldumdHeapFunctionTable) return nullptr;
    return g_orig.getNvldumdHeapFunctionTable();
}

} // extern "C"
