#include "launcher/control_host.h"

#include "common/process_filter.h"

#include <sddl.h>
#include <algorithm>
#include <cwctype>
#include <sstream>

namespace dcf_launcher {
namespace {

bool IsPidAlive(DWORD pid) {
    if (pid == 0) return false;
    HANDLE h = OpenProcess(SYNCHRONIZE, FALSE, pid);
    if (!h) {
        return GetLastError() == ERROR_ACCESS_DENIED;
    }
    bool alive = (WaitForSingleObject(h, 0) == WAIT_TIMEOUT);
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

std::vector<std::wstring> ParseCsvLower(const std::wstring& csv) {
    std::vector<std::wstring> out;
    size_t start = 0;
    while (start < csv.size()) {
        size_t comma = csv.find_first_of(L",;", start);
        std::wstring item = (comma == std::wstring::npos)
                                ? csv.substr(start)
                                : csv.substr(start, comma - start);

        size_t a = 0;
        while (a < item.size() && iswspace(item[a])) ++a;
        size_t b = item.size();
        while (b > a && iswspace(item[b - 1])) --b;
        item = item.substr(a, b - a);
        for (wchar_t& c : item) c = static_cast<wchar_t>(towlower(c));

        if (!item.empty()) {
            bool dup = false;
            for (const auto& ex : out) {
                if (ex == item) { dup = true; break; }
            }
            if (!dup) out.push_back(std::move(item));
        }

        if (comma == std::wstring::npos) break;
        start = comma + 1;
    }
    return out;
}

} // namespace

ControlHost::~ControlHost() {
    Stop();
}

bool ControlHost::Start(const LauncherSettings& settings,
                        const TargetPreset* activePreset,
                        dcf_ctl::CaptureEventCallback onCaptureEvent) {
    Stop();

    SECURITY_ATTRIBUTES sa = {};
    sa.nLength        = sizeof(sa);
    sa.bInheritHandle = FALSE;
    PSECURITY_DESCRIPTOR pSD = nullptr;
    if (ConvertStringSecurityDescriptorToSecurityDescriptorW(
            L"D:(A;;GA;;;AU)(A;;GA;;;WD)S:(ML;;NW;;;LW)", SDDL_REVISION_1, &pSD, nullptr)) {
        sa.lpSecurityDescriptor = pSD;
    }

    hMap_ = CreateFileMappingW(INVALID_HANDLE_VALUE, pSD ? &sa : nullptr,
                               PAGE_READWRITE, 0, sizeof(dcf_drv::DcfSharedControl),
                               dcf_drv::kSharedMemName);
    DWORD createErr = GetLastError();
    if (pSD) LocalFree(pSD);
    if (!hMap_) {
        return false;
    }

    ctl_ = static_cast<dcf_drv::DcfSharedControl*>(
        MapViewOfFile(hMap_, FILE_MAP_READ | FILE_MAP_WRITE, 0, 0,
                      sizeof(dcf_drv::DcfSharedControl)));
    if (!ctl_) {
        Stop();
        return false;
    }

    if (createErr == ERROR_ALREADY_EXISTS && !dcf_drv::IsSharedControlValid(ctl_)) {
        Stop();
        return false;
    }
    if (createErr != ERROR_ALREADY_EXISTS) {
        ZeroMemory(ctl_, sizeof(*ctl_));
        ctl_->magic      = dcf_drv::kSharedMagic;
        ctl_->version    = dcf_drv::kSharedVersion;
        ctl_->structSize = sizeof(dcf_drv::DcfSharedControl);
    }

    ApplySettings(settings, activePreset);

    ringSink_.SetEventCallback(std::move(onCaptureEvent));
    if (!ringSink_.Start(ctl_)) {
        Stop();
        return false;
    }

    return true;
}

void ControlHost::Stop() {
    ringSink_.Stop();
    ringSink_.SetEventCallback(nullptr);
    if (ctl_) {
        UnmapViewOfFile(ctl_);
        ctl_ = nullptr;
    }
    if (hMap_) {
        CloseHandle(hMap_);
        hMap_ = nullptr;
    }
    fpsTracks_.clear();
    hotkeyWasDown_ = false;
}

void ControlHost::ApplySettings(const LauncherSettings& settings, const TargetPreset* activePreset) {
    if (!ctl_) return;

    InterlockedExchange(&ctl_->hotkeyVk, settings.hotkeyVk > 0 ? settings.hotkeyVk : VK_F12);
    InterlockedExchange(&ctl_->logLevel, std::clamp(settings.logLevel, 0, 3));

    if (!settings.captureDir.empty()) {
        EnsureDirectoryTree(settings.captureDir);
        wcsncpy_s(ctl_->captureDir, dcf_drv::kMaxPathLen, settings.captureDir.c_str(), _TRUNCATE);
    }

    api_ = activePreset ? activePreset->api : 11;
    const int mode = activePreset ? activePreset->filterMode : dcf_drv::MODE_WHITELIST;
    InterlockedExchange(&ctl_->mode, mode);

    std::wstring wlCsv = activePreset ? activePreset->whitelistCsv : L"";
    if (wlCsv.empty() && activePreset && !activePreset->exePath.empty()) {
        wlCsv = ExtractExeBasenameLower(activePreset->exePath);
    }

    const auto items = ParseCsvLower(wlCsv);
    const LONG count = static_cast<LONG>(std::min<size_t>(items.size(), dcf_drv::kMaxWhitelist));
    for (LONG i = 0; i < count; ++i) {
        wcsncpy_s(ctl_->whitelist[i], dcf_drv::kMaxExeNameLen, items[static_cast<size_t>(i)].c_str(), _TRUNCATE);
    }
    for (LONG i = count; i < static_cast<LONG>(dcf_drv::kMaxWhitelist); ++i) {
        ctl_->whitelist[i][0] = L'\0';
    }
    InterlockedExchange(&ctl_->whitelistCount, count);
}

bool ControlHost::PollHotkey() {
    if (!ctl_) return false;
    const LONG vk = InterlockedCompareExchange(&ctl_->hotkeyVk, 0, 0);
    if (vk <= 0) return false;

    const bool isDown = (GetAsyncKeyState(static_cast<int>(vk)) & 0x8000) != 0;
    const bool triggered = (isDown && !hotkeyWasDown_);
    hotkeyWasDown_ = isDown;

    return triggered && TriggerCaptureAll();
}

std::vector<ProcessSnapshot> ControlHost::PollProcesses() {
    std::vector<ProcessSnapshot> list;
    if (!ctl_) return list;

    const ULONGLONG nowMs = GetTickCount64();
    std::unordered_map<DWORD, bool> seen;

    for (uint32_t i = 0; i < dcf_drv::kMaxProcs; ++i) {
        auto& e = ctl_->procs[i];
        if (InterlockedCompareExchange(&e.inUse, 0, 0) == 0) continue;

        const DWORD pid = static_cast<DWORD>(InterlockedCompareExchange(&e.pid, 0, 0));
        if (pid == 0) continue; // Registered before the producer finishes filling the entry.
        if (!IsPidAlive(pid)) {
            InterlockedExchange(&e.inUse, 0);
            continue;
        }

        ProcessSnapshot snap;
        snap.pid             = pid;
        snap.api             = InterlockedCompareExchange(&e.api, 0, 0);
        snap.exeName         = e.exeName;
        snap.state           = static_cast<dcf_drv::CaptureState>(InterlockedCompareExchange(&e.captureState, 0, 0));
        snap.frameCount      = InterlockedCompareExchange64(&e.frameCount, 0, 0);
        snap.captureCount    = InterlockedCompareExchange(&e.captureCount, 0, 0);
        snap.lastCapturePath = e.lastCapturePath;

        auto& tr = fpsTracks_[pid];
        if (tr.lastTickMs == 0) {
            tr.lastTickMs = nowMs;
            tr.lastFrames = snap.frameCount;
            tr.fps        = 0.0;
        } else {
            const ULONGLONG dtMs = nowMs - tr.lastTickMs;
            if (dtMs >= 500) {
                const int64_t df = snap.frameCount - tr.lastFrames;
                if (df >= 0) {
                    tr.fps = (static_cast<double>(df) * 1000.0) / static_cast<double>(dtMs);
                }
                tr.lastTickMs = nowMs;
                tr.lastFrames = snap.frameCount;
            }
        }
        snap.fps = tr.fps;
        seen[pid] = true;
        list.push_back(std::move(snap));
    }

    for (auto it = fpsTracks_.begin(); it != fpsTracks_.end();) {
        if (seen.find(it->first) == seen.end()) {
            it = fpsTracks_.erase(it);
        } else {
            ++it;
        }
    }

    return list;
}

namespace {
bool TriggerMatching(dcf_drv::DcfSharedControl* ctl, LONG api, DWORD pid) {
    if (!ctl) return false;
    bool triggered = false;
    for (auto& e : ctl->procs) {
        if (!e.inUse || (pid && static_cast<DWORD>(e.pid) != pid)) continue;
        if (e.api != api) continue;
        InterlockedExchange(&e.triggerApi, api);
        InterlockedIncrement(&e.triggerSeq);
        triggered = true;
    }
    return triggered;
}
} // namespace

bool ControlHost::TriggerCapturePid(DWORD pid) {
    return pid && TriggerMatching(ctl_, api_, pid);
}

bool ControlHost::TriggerCaptureAll() {
    return TriggerMatching(ctl_, api_, 0);
}

ReadinessStatus ControlHost::EvaluateReadiness(const SystemHealthStatus& health,
                                                 bool ringRunning,
                                                 const std::vector<ProcessSnapshot>& procs,
                                                 int hotkeyVk,
                                                 LONG api) {
    ReadinessStatus rs;
    const std::wstring name = ApiName(api);

    bool hasCapturing = false;
    bool hasError     = false;
    for (const auto& p : procs) {
        if (p.api != api) continue;
        ++rs.attachedCount;
        if (p.frameCount > 0) ++rs.activeCount;
        if (p.state == dcf_drv::CAP_RECORDING || p.state == dcf_drv::CAP_FLUSHING ||
            p.state == dcf_drv::CAP_ARMED) {
            hasCapturing = true;
        } else if (p.state == dcf_drv::CAP_ERROR) {
            hasError = true;
        }
    }

    if (!health.proxyDllExists) {
        rs.level    = ReadinessLevel::NotReady;
        rs.headline = L"NOT READY - Single UMD DLL Missing";
        rs.detail   = L"Expected " + health.expectedProxyDllPath + L". Build Release targets first.";
        return rs;
    }

    if (!ringRunning) {
        rs.level    = ReadinessLevel::NotReady;
        rs.headline = L"NOT READY - Out-of-Process Ring Sink Stopped";
        rs.detail   = L"32 MiB shared-memory ring sink (Local\\DcfDataRing_v2) is inactive.";
        return rs;
    }

    if (!health.IsProxy(api)) {
        rs.level    = ReadinessLevel::NotReady;
        rs.headline = L"NOT READY - " + name + L" UMD proxy is off";
        rs.detail   = health.hasActiveIgpu
                          ? L"Click Enable Proxy or Launch Target to enable the selected API."
                          : L"No active non-NVIDIA iGPU detected! Single-GPU safety guard active.";
        return rs;
    }

    if (hasCapturing) {
        rs.level    = ReadinessLevel::Capturing;
        rs.headline = L"CAPTURING - Streaming Frame via 32 MiB Ring Offload";
        rs.detail   = name + L" capture and out-of-process .rdc write in progress...";
        return rs;
    }

    if (hasError) {
        rs.level    = ReadinessLevel::Error;
        rs.headline = L"CAPTURE ERROR - Check Live Log";
        rs.detail   = L"An attached process reported CAP_ERROR on last capture attempt.";
        return rs;
    }

    if (rs.activeCount > 0) {
        rs.level = ReadinessLevel::Ready;
        std::wostringstream hl;
        hl << L"READY TO CAPTURE (" << rs.attachedCount << L" " << name << L" process"
           << (rs.attachedCount > 1 ? L"es" : L"") << L" attached)";
        rs.headline = hl.str();

        std::wostringstream dt;
        dt << L"Press " << HotkeyVkToName(hotkeyVk) << L" or click 'Capture Now' | "
           << L"Active rendering processes: " << rs.activeCount
           << L" | 0-extra-DLL single nvldumdx.dll active";
        rs.detail = dt.str();
        return rs;
    }

    rs.level    = ReadinessLevel::Waiting;
    rs.headline = L"WAITING - No " + name + L" frames yet";
    rs.detail   = L"Launch a whitelisted " + name + L" app here or externally. Capture with " +
                  HotkeyVkToName(hotkeyVk) + L".";
    return rs;
}

} // namespace dcf_launcher
