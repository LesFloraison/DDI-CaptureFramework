#pragma once

#include <windows.h>
#include <cstdio>
#include <cstdarg>

namespace rd_drv {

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
}

} // namespace rd_drv
