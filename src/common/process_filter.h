#pragma once

#include <windows.h>
#include <cwctype>
#include <cwchar>
#include "ipc_protocol.h"

namespace rd_drv {

inline void GetCurrentExeBasenameLower(wchar_t* outBuf, size_t outCap) {
    if (!outBuf || outCap == 0) return;
    outBuf[0] = L'\0';

    wchar_t fullPath[MAX_PATH] = {};
    DWORD len = GetModuleFileNameW(nullptr, fullPath, MAX_PATH);
    if (len == 0 || len >= MAX_PATH) return;

    const wchar_t* base = fullPath;
    for (const wchar_t* p = fullPath; *p; ++p) {
        if (*p == L'\\' || *p == L'/') base = p + 1;
    }

    size_t i = 0;
    for (; base[i] && i + 1 < outCap; ++i) {
        outBuf[i] = static_cast<wchar_t>(towlower(base[i]));
    }
    outBuf[i] = L'\0';
}

inline bool EqualsIgnoreCase(const wchar_t* a, const wchar_t* b) {
    if (!a || !b) return false;
    while (*a && *b) {
        if (towlower(*a) != towlower(*b)) return false;
        ++a;
        ++b;
    }
    return *a == L'\0' && *b == L'\0';
}

// Critical Windows OS / shell processes that must NEVER attach capture under any mode.
inline bool IsHardOsBlacklisted(const wchar_t* exeLower) {
    static constexpr const wchar_t* kOsBlacklist[] = {
        L"dwm.exe",
        L"csrss.exe",
        L"winlogon.exe",
        L"wininit.exe",
        L"services.exe",
        L"lsass.exe",
        L"smss.exe",
        L"svchost.exe",
        L"explorer.exe",
        L"sihost.exe",
        L"taskhostw.exe",
        L"shellexperiencehost.exe",
        L"startmenuexperiencehost.exe",
        L"searchhost.exe",
        L"searchapp.exe",
        L"applicationframehost.exe",
        L"runtimebroker.exe",
        L"lockapp.exe",
        L"logonui.exe",
        L"textinputhost.exe",
        L"widgets.exe",
        L"widgetservice.exe",
        L"msedgewebview2.exe",
        L"conhost.exe",
        L"openconsole.exe",
        L"fontdrvhost.exe",
        L"audiodg.exe",
        L"spoolsv.exe",
        L"securityhealthsystray.exe",
    };

    for (const wchar_t* blocked : kOsBlacklist) {
        if (EqualsIgnoreCase(exeLower, blocked)) return true;
    }
    return false;
}

// Developer tools / desktop apps skipped automatically in Wildcard (*) mode
// (still capturable if explicitly added to Whitelist).
inline bool IsWildcardSkippedProcess(const wchar_t* exeLower) {
    static constexpr const wchar_t* kWildcardSkip[] = {
        L"devenv.exe",
        L"code.exe",
        L"antigravity.exe",
        L"windowsterminal.exe",
        L"qriderduck.exe",
        L"riderduckcmd.exe",
        L"qrenderdoc.exe",
        L"renderdoccmd.exe",
        L"rd_ctl.exe",
        L"rdc_verify.exe",
        L"taskmgr.exe",
        L"perfmon.exe",
        L"mmc.exe",
    };

    for (const wchar_t* skipped : kWildcardSkip) {
        if (EqualsIgnoreCase(exeLower, skipped)) return true;
    }
    return false;
}

inline bool ShouldAttachCapture(const RdDrvSharedControl* ctl, const wchar_t* exeLower) {
    if (!IsSharedControlValid(ctl) || !exeLower || exeLower[0] == L'\0') {
        return false;
    }
    if (IsHardOsBlacklisted(exeLower)) {
        return false;
    }

    // Pure volatile load (aligned 32-bit load is atomic on x64 and safe on FILE_MAP_READ pages;
    // NEVER use InterlockedCompareExchange on a read-only mapping because LOCK CMPXCHG faults!)
    const LONG mode = ctl->mode;

    if (mode == MODE_DISABLED) {
        return false;
    }

    if (mode == MODE_WHITELIST) {
        LONG count = ctl->whitelistCount;
        if (count < 0) count = 0;
        if (count > static_cast<LONG>(kMaxWhitelist)) count = static_cast<LONG>(kMaxWhitelist);

        for (LONG i = 0; i < count; ++i) {
            if (ctl->whitelist[i][0] != L'\0' && EqualsIgnoreCase(exeLower, ctl->whitelist[i])) {
                return true;
            }
        }
        return false;
    }

    if (mode == MODE_WILDCARD) {
        if (IsWildcardSkippedProcess(exeLower)) {
            return false;
        }
        return true;
    }

    return false;
}

} // namespace rd_drv
