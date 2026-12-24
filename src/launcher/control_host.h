#pragma once

#include "common/ipc_protocol.h"
#include "ctl/ring_sink.h"
#include "launcher/env_monitor.h"
#include "launcher/launcher_config.h"

#include <windows.h>
#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

namespace dcf_launcher {

enum class ReadinessLevel {
    NotReady  = 0,
    Waiting   = 1,
    Ready     = 2,
    Capturing = 3,
    Error     = 4,
};

struct ReadinessStatus {
    ReadinessLevel level         = ReadinessLevel::NotReady;
    std::wstring   headline;
    std::wstring   detail;
    int            attachedCount = 0;
    int            activeCount   = 0;
};

struct ProcessSnapshot {
    LONG                 api          = 11;
    DWORD                pid          = 0;
    std::wstring         exeName;
    dcf_drv::CaptureState state        = dcf_drv::CAP_IDLE;
    int64_t              frameCount   = 0;
    double               fps          = 0.0;
    int32_t              captureCount = 0;
    std::wstring         lastCapturePath;
};

// Hosts Local\DcfSharedCtl_v2 + embedded 32 MiB CaptureRingSink inside dcf_launcher.exe.
class ControlHost {
public:
    ControlHost() = default;
    ~ControlHost();

    ControlHost(const ControlHost&) = delete;
    ControlHost& operator=(const ControlHost&) = delete;

    bool Start(const LauncherSettings& settings,
               const TargetPreset* activePreset,
               dcf_ctl::CaptureEventCallback onCaptureEvent);
    void Stop();

    void ApplySettings(const LauncherSettings& settings, const TargetPreset* activePreset);
    bool PollHotkey();
    std::vector<ProcessSnapshot> PollProcesses();

    bool TriggerCapturePid(DWORD pid);
    bool TriggerCaptureAll();
    bool IsControlPlaneActive() const { return ctl_ != nullptr; }
    bool IsRingSinkRunning() const { return ringSink_.IsRunning(); }

    static ReadinessStatus EvaluateReadiness(const SystemHealthStatus& health,
                                             bool ringRunning,
                                             const std::vector<ProcessSnapshot>& procs,
                                             int hotkeyVk,
                                             LONG api = 11);

private:
    struct FpsTrack {
        int64_t   lastFrames = 0;
        ULONGLONG lastTickMs = 0;
        double    fps        = 0.0;
    };

    HANDLE                             hMap_       = nullptr;
    dcf_drv::DcfSharedControl*        ctl_        = nullptr;
    dcf_ctl::CaptureRingSink            ringSink_;
    bool                               hotkeyWasDown_ = false;
    LONG                               api_           = 11;
    std::unordered_map<DWORD, FpsTrack> fpsTracks_;
};

} // namespace dcf_launcher
