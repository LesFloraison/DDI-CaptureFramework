#pragma once

#include <windows.h>
#include <cwchar>

namespace dcf_drv {

// Resolves the directory containing the module that owns `addrInModule`
// (works identically for both DLLs like nvldumdx.dll and EXEs like dcf_ctl.exe).
inline bool GetModuleDirectoryFromAddress(const void* addrInModule, wchar_t* outDir, size_t outCap) {
    if (!outDir || outCap == 0) return false;
    outDir[0] = L'\0';

    HMODULE hMod = nullptr;
    if (addrInModule != nullptr) {
        if (!GetModuleHandleExW(
                GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                static_cast<LPCWSTR>(addrInModule),
                &hMod)) {
            hMod = nullptr;
        }
    }

    DWORD len = GetModuleFileNameW(hMod, outDir, static_cast<DWORD>(outCap));
    if (len == 0 || len >= outCap) {
        outDir[0] = L'\0';
        return false;
    }

    wchar_t* lastSlash = wcsrchr(outDir, L'\\');
    if (!lastSlash) lastSlash = wcsrchr(outDir, L'/');
    if (!lastSlash) {
        outDir[0] = L'\0';
        return false;
    }
    *lastSlash = L'\0';
    return outDir[0] != L'\0';
}

inline bool FileExistsPath(const wchar_t* path) {
    if (!path || path[0] == L'\0') return false;
    DWORD attr = GetFileAttributesW(path);
    return attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY) == 0;
}

// Resolves the default capture directory dynamically relative to the calling module:
//   1. Walks up to 5 parent directories looking for repository root (CMakeLists.txt + scripts\enable_proxy.ps1)
//      and returns "<repoRoot>\captures".
//   2. Falls back to "<moduleDir>\captures".
//   3. Falls back to "%TEMP%\dcf_captures".
inline bool GetDefaultCaptureDir(const void* addrInModule, wchar_t* outDir, size_t outCap) {
    if (!outDir || outCap == 0) return false;
    outDir[0] = L'\0';

    wchar_t modDir[MAX_PATH] = {};
    if (GetModuleDirectoryFromAddress(addrInModule, modDir, MAX_PATH)) {
        wchar_t cur[MAX_PATH] = {};
        wcsncpy_s(cur, MAX_PATH, modDir, _TRUNCATE);

        for (int depth = 0; depth < 6 && cur[0] != L'\0'; ++depth) {
            wchar_t probeCmake[MAX_PATH] = {};
            wchar_t probeScript[MAX_PATH] = {};
            if (_snwprintf_s(probeCmake, MAX_PATH, _TRUNCATE, L"%s\\CMakeLists.txt", cur) > 0 &&
                _snwprintf_s(probeScript, MAX_PATH, _TRUNCATE, L"%s\\scripts\\enable_proxy.ps1", cur) > 0 &&
                FileExistsPath(probeCmake) && FileExistsPath(probeScript)) {
                return _snwprintf_s(outDir, outCap, _TRUNCATE, L"%s\\captures", cur) > 0;
            }

            wchar_t* slash = wcsrchr(cur, L'\\');
            if (!slash) slash = wcsrchr(cur, L'/');
            if (!slash || slash == cur || (slash == cur + 2 && cur[1] == L':')) {
                break;
            }
            *slash = L'\0';
        }

        if (_snwprintf_s(outDir, outCap, _TRUNCATE, L"%s\\captures", modDir) > 0) {
            return true;
        }
    }

    wchar_t tempDir[MAX_PATH] = {};
    DWORD tlen = GetTempPathW(MAX_PATH, tempDir);
    if (tlen > 0 && tlen < MAX_PATH) {
        while (tlen > 0 && (tempDir[tlen - 1] == L'\\' || tempDir[tlen - 1] == L'/')) {
            tempDir[--tlen] = L'\0';
        }
        return _snwprintf_s(outDir, outCap, _TRUNCATE, L"%s\\dcf_captures", tempDir) > 0;
    }

    wcsncpy_s(outDir, outCap, L"captures", _TRUNCATE);
    return true;
}

} // namespace dcf_drv
