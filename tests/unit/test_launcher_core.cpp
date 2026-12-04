#include "capture/ring_client.h"
#include "launcher/control_host.h"
#include "launcher/env_monitor.h"
#include "launcher/launcher_config.h"

#include <windows.h>
#include <cassert>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace {

bool Expect(bool cond, const char* msg) {
    if (!cond) {
        fprintf(stderr, "[FAIL] %s\n", msg);
        return false;
    }
    return true;
}

} // namespace

int main() {
    printf("=== Launcher Core Unit Tests ===\n");

    // 1. Preset INI save/load round-trip
    wchar_t tempDir[MAX_PATH] = {};
    GetTempPathW(MAX_PATH, tempDir);
    std::wstring iniPath = std::wstring(tempDir) + L"dcf_launcher_test.ini";
    DeleteFileW(iniPath.c_str());

    std::wstring repoRoot;
    if (!Expect(dcf_launcher::FindRepoRoot(repoRoot), "FindRepoRoot")) return 1;
    printf("[OK] FindRepoRoot -> %ls\n", repoRoot.c_str());

    dcf_launcher::LauncherSettings s1;
    s1.captureDir        = std::wstring(tempDir) + L"dcf_launcher_caps";
    s1.viewerExePath     = L"C:\\Tools\\qrenderdoc.exe";
    s1.hotkeyVk          = VK_F11;
    s1.logLevel          = 3;
    s1.autoRestoreOnExit = true;
    s1.activePresetName  = L"CustomGame";

    dcf_launcher::TargetPreset p1;
    p1.name               = L"CustomGame";
    p1.exePath            = L"D:\\Games\\MyGame.exe";
    p1.args               = L"-dx11 -windowed";
    p1.workDir            = L"D:\\Games";
    p1.filterMode         = dcf_drv::MODE_WHITELIST;
    p1.whitelistCsv       = L"mygame.exe,launcher.exe";
    p1.forceNvidiaGpuPref = false;
    s1.presets.push_back(p1);

    if (!Expect(dcf_launcher::SaveSettings(iniPath, s1), "SaveSettings")) return 2;

    dcf_launcher::LauncherSettings s2;
    if (!Expect(dcf_launcher::LoadSettings(iniPath, repoRoot, s2), "LoadSettings")) return 3;
    DeleteFileW(iniPath.c_str());

    if (!Expect(s2.hotkeyVk == VK_F11 && s2.logLevel == 3 && s2.autoRestoreOnExit, "Global settings round-trip")) return 4;
    if (!Expect(s2.viewerExePath == L"C:\\Tools\\qrenderdoc.exe", "Viewer path round-trip")) return 5;
    if (!Expect(s2.presets.size() == 1 && s2.presets[0].name == L"CustomGame" &&
                s2.presets[0].whitelistCsv == L"mygame.exe,launcher.exe" &&
                !s2.presets[0].forceNvidiaGpuPref, "Preset round-trip")) return 6;
    printf("[OK] Presets INI round-trip verified\n");

    // 2. EvaluateReadiness state machine
    dcf_launcher::SystemHealthStatus h = {};
    h.proxyDllExists = false;
    std::vector<dcf_launcher::ProcessSnapshot> emptyProcs;
    auto r = dcf_launcher::ControlHost::EvaluateReadiness(h, false, emptyProcs, VK_F12);
    if (!Expect(r.level == dcf_launcher::ReadinessLevel::NotReady, "Missing DLL -> NotReady")) return 7;

    h.proxyDllExists = true;
    r = dcf_launcher::ControlHost::EvaluateReadiness(h, false, emptyProcs, VK_F12);
    if (!Expect(r.level == dcf_launcher::ReadinessLevel::NotReady, "Ring stopped -> NotReady")) return 8;

    r = dcf_launcher::ControlHost::EvaluateReadiness(h, true, emptyProcs, VK_F12);
    if (!Expect(r.level == dcf_launcher::ReadinessLevel::NotReady, "Slot2 off -> NotReady")) return 9;

    h.slot2IsProxy = true;
    r = dcf_launcher::ControlHost::EvaluateReadiness(h, true, emptyProcs, VK_F12);
    if (!Expect(r.level == dcf_launcher::ReadinessLevel::Waiting, "Slot2 on, no procs -> Waiting")) return 10;

    dcf_launcher::ProcessSnapshot ps = {};
    ps.pid = 1234; ps.exeName = L"game.exe"; ps.state = dcf_drv::CAP_IDLE; ps.frameCount = 120;
    r = dcf_launcher::ControlHost::EvaluateReadiness(h, true, { ps }, VK_F12);
    if (!Expect(r.level == dcf_launcher::ReadinessLevel::Ready && r.attachedCount == 1, "Attached -> Ready")) return 11;

    ps.state = dcf_drv::CAP_FLUSHING;
    r = dcf_launcher::ControlHost::EvaluateReadiness(h, true, { ps }, VK_F12);
    if (!Expect(r.level == dcf_launcher::ReadinessLevel::Capturing, "Flushing -> Capturing")) return 12;
    printf("[OK] Readiness state machine verified across all 5 branches\n");

    // 3. Real non-destructive SystemHealth query
    auto liveHealth = dcf_launcher::QuerySystemHealth(repoRoot, true, nullptr);
    printf("[OK] QuerySystemHealth: iGPU=%d (%ls), dGPU=%d (%ls), slot2Proxy=%d, backup=%d, boot=%ls\n",
           liveHealth.hasActiveIgpu ? 1 : 0, liveHealth.igpuName.c_str(),
           liveHealth.hasNvidiaDgpu ? 1 : 0, liveHealth.dgpuName.c_str(),
           liveHealth.slot2IsProxy ? 1 : 0,
           liveHealth.backupExists ? 1 : 0,
           liveHealth.bootRollbackState.c_str());

    // 4. ControlHost + embedded CaptureRingSink + RingStreamClient E2E callback test
    CreateDirectoryW(s1.captureDir.c_str(), nullptr);
    bool gotEvent = false;
    dcf_ctl::CaptureCompletedEvent lastEv = {};

    dcf_launcher::ControlHost host;
    if (!Expect(host.Start(s1, &s1.presets[0], [&](const dcf_ctl::CaptureCompletedEvent& ev) {
            gotEvent = true;
            lastEv   = ev;
        }), "ControlHost::Start")) {
        return 13;
    }

    auto& client = dcf::RingStreamClient::Get();
    if (!Expect(client.BeginSession(42, 999ULL, 1000.0, L"launcher_test.exe"), "Ring BeginSession")) {
        host.Stop();
        return 14;
    }
    std::vector<uint8_t> payload(128 * 1024, 0x5Au);
    if (!Expect(client.WriteBytes(payload.data(), payload.size()), "Ring WriteBytes")) {
        client.AbortSession();
        host.Stop();
        return 15;
    }
    std::wstring savedPath;
    if (!Expect(client.EndSession(savedPath), "Ring EndSession")) {
        host.Stop();
        return 16;
    }
    client.Shutdown();
    Sleep(50);
    host.Stop();

    if (!Expect(gotEvent && lastEv.success && lastEv.frameNumber == 42 && !savedPath.empty(),
                "Embedded sink completion callback")) {
        DeleteFileW(savedPath.c_str());
        RemoveDirectoryW(s1.captureDir.c_str());
        return 17;
    }

    DeleteFileW(savedPath.c_str());
    RemoveDirectoryW(s1.captureDir.c_str());
    printf("[OK] ControlHost + embedded CaptureRingSink callback verified\n");
    printf("=== ALL LAUNCHER CORE TESTS PASSED ===\n");
    return 0;
}
