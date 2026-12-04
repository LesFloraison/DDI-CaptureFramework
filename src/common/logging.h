#pragma once

#include <windows.h>
#include <cstdio>
#include <cstdarg>
#include "common/paths.h"

namespace dcf_drv {

inline const wchar_t* GetDebugLogFilePath() {
    static INIT_ONCE sOnce = INIT_ONCE_STATIC_INIT;
    static wchar_t sLogPath[MAX_PATH] = {};

    InitOnceExecuteOnce(
        &sOnce,
        [](PINIT_ONCE, PVOID, PVOID*) -> BOOL {
            wchar_t dir[MAX_PATH] = {};
            if (GetDefaultCaptureDir(reinterpret_cast<const void*>(&GetDebugLogFilePath), dir, MAX_PATH)) {
                CreateDirectoryW(dir, nullptr);
                _snwprintf_s(sLogPath, MAX_PATH, _TRUNCATE, L"%s\\dcf_debug.log", dir);
            }
            return TRUE;
        },
        nullptr,
        nullptr);

    return sLogPath;
}

inline void DebugLog(LONG currentLevel, LONG msgLevel, const char* tag, const char* fmt, ...) {
    if (currentLevel < msgLevel) return;

    char buf[1024];
    int prefixLen = _snprintf_s(buf, sizeof(buf), _TRUNCATE, "[%s][pid=%lu] ", tag, GetCurrentProcessId());
    if (prefixLen < 0) prefixLen = 0;

    va_list args;
    va_start(args, fmt);
    int msgLen = _vsnprintf_s(buf + prefixLen, sizeof(buf) - static_cast<size_t>(prefixLen), _TRUNCATE, fmt, args);
    va_end(args);

    size_t total = static_cast<size_t>(prefixLen) + (msgLen > 0 ? static_cast<size_t>(msgLen) : 0);
    if (total + 2 < sizeof(buf)) {
        buf[total++] = '\n';
        buf[total] = '\0';
    }
    OutputDebugStringA(buf);

    if (currentLevel >= 3) {
        const wchar_t* logPath = GetDebugLogFilePath();
        if (logPath && logPath[0] != L'\0') {
            HANDLE hFile = CreateFileW(logPath,
                                       FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                       nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (hFile != INVALID_HANDLE_VALUE) {
                DWORD written = 0;
                WriteFile(hFile, buf, static_cast<DWORD>(total), &written, nullptr);
                CloseHandle(hFile);
            }
        }
    }
}

} // namespace dcf_drv
