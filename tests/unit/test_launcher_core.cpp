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
    p1.api                = 12;
    p1.exePath            = L"D:\\My Games\\MyGame.exe";
    p1.args               = L"-dx12 -windowed";
    p1.workDir            = L"D:\\My Games";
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
                s2.presets[0].api == 12 && s2.presets[0].exePath == p1.exePath &&
                s2.presets[0].args == p1.args && s2.presets[0].workDir == p1.workDir &&
                dcf_launcher::TargetPreset{}.api == 11 &&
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
    ps.api = 12;
    r = dcf_launcher::ControlHost::EvaluateReadiness(h, true, { ps }, VK_F12, 12);
    if (!Expect(r.level == dcf_launcher::ReadinessLevel::NotReady, "Slot 2 does not enable D3D12")) return 18;
    h.slot3IsProxy = true;
    h.slot2IsProxy = false;
    r = dcf_launcher::ControlHost::EvaluateReadiness(h, true, { ps }, VK_F12, 12);
    if (!Expect(r.level == dcf_launcher::ReadinessLevel::Capturing, "D3D12 flushing")) return 19;
    ps.state = dcf_drv::CAP_ERROR;
    r = dcf_launcher::ControlHost::EvaluateReadiness(h, true, { ps }, VK_F12, 12);
    if (!Expect(r.level == dcf_launcher::ReadinessLevel::Error, "D3D12 error")) return 20;
    ps.api = 11;
    r = dcf_launcher::ControlHost::EvaluateReadiness(h, true, { ps }, VK_F12, 12);
    if (!Expect(r.level == dcf_launcher::ReadinessLevel::Waiting && r.attachedCount == 0,
                "D3D11 error does not affect D3D12")) return 21;
    ps.api = 12;
    ps.state = dcf_drv::CAP_IDLE;
    r = dcf_launcher::ControlHost::EvaluateReadiness(h, true, { ps }, VK_F12, 12);
    if (!Expect(r.level == dcf_launcher::ReadinessLevel::Ready &&
                r.headline.find(L"D3D12") != std::wstring::npos, "D3D12 ready")) return 22;
    printf("[OK] API-specific readiness and failure states\n");

    // 3. Real non-destructive SystemHealth query
    auto liveHealth = dcf_launcher::QuerySystemHealth(repoRoot, true, nullptr);
    printf("[OK] QuerySystemHealth: iGPU=%d (%ls), dGPU=%d (%ls), slot2Proxy=%d, backup=%d, boot=%ls\n",
           liveHealth.hasActiveIgpu ? 1 : 0, liveHealth.igpuName.c_str(),
           liveHealth.hasNvidiaDgpu ? 1 : 0, liveHealth.dgpuName.c_str(),
           liveHealth.slot2IsProxy ? 1 : 0,
           liveHealth.backupExists ? 1 : 0,
           liveHealth.bootRollbackState.c_str());

    // Avoid resetting an active controller's IPC state.
    for (const auto* name : {dcf_drv::kSharedMemName, dcf_drv::kDataRingMemName}) {
        HANDLE existing = OpenFileMappingW(FILE_MAP_READ, FALSE, name);
        if (existing) CloseHandle(existing);
        if (!Expect(!existing && GetLastError() == ERROR_FILE_NOT_FOUND, "IPC already in use")) return 27;
    }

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

    // Confirm API filtering and a retry after CAP_ERROR using a live, local IPC entry.
    HANDLE mapping = OpenFileMappingW(FILE_MAP_ALL_ACCESS, FALSE, dcf_drv::kSharedMemName);
    if (!Expect(mapping != nullptr, "Open launcher test mapping")) return 23;
    auto* ctl = static_cast<dcf_drv::DcfSharedControl*>(
        MapViewOfFile(mapping, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(dcf_drv::DcfSharedControl)));
    CloseHandle(mapping);
    if (!Expect(ctl != nullptr, "Map launcher control plane")) return 24;
    auto& proc = ctl->procs[0];
    if (!Expect(!proc.inUse, "No existing process should own the test slot")) {
        UnmapViewOfFile(ctl);
        return 25;
    }
    proc.pid = static_cast<LONG>(GetCurrentProcessId());
    proc.api = 11;
    proc.triggerSeq = 0;
    proc.inUse = 1;
    const bool rejected = !host.TriggerCapturePid(GetCurrentProcessId()) && !host.TriggerCaptureAll() &&
                          proc.triggerSeq == 0;
    proc.api = 12;
    proc.captureState = dcf_drv::CAP_ERROR;
    const auto snaps = host.PollProcesses();
    const bool matched = !snaps.empty() && snaps[0].api == 12 &&
                         host.TriggerCapturePid(GetCurrentProcessId()) && proc.triggerApi == 12 &&
                         host.TriggerCaptureAll() && proc.triggerSeq == 2;
    const auto cli = dcf_launcher::BinaryDirectory() + L"\\dcf_ctl.exe";
    bool cliOk = true;
    if (GetFileAttributesW(cli.c_str()) != INVALID_FILE_ATTRIBUTES) {
        wcscpy_s(proc.exeName, L"test render.exe");
        wcscpy_s(proc.lastCapturePath, L"D:\\capture dir\\\u5e27.rdc");
        std::wstring output;
        auto run = [&](const std::wstring& args) {
            output.clear();
            return dcf_launcher::RunProcessCaptureOutput(cli, args, L"",
                [&](const std::wstring& line) { output += line; });
        };
        const std::wstring pidArg = L" --pid " + std::to_wstring(GetCurrentProcessId());
        cliOk = run(L"list --json") == 0 &&
                output.find(L"\"api\":\"D3D12\"") != std::wstring::npos &&
                output.find(L"\\u5e27.rdc") != std::wstring::npos &&
                run(L"capture" + pidArg + L" --api D3D11") != 0 &&
                run(L"capture --api invalid --all") != 0 && proc.triggerSeq == 2 &&
                run(L"capture --api D3D12" + pidArg) == 0 && proc.triggerApi == 12 &&
                run(L"capture --exe \"TEST RENDER.EXE\" --api 12") == 0 &&
                run(L"capture --all --api D3D12") == 0 && proc.triggerSeq == 5 &&
                run(L"capture" + pidArg) == 0 && proc.triggerSeq == 6 && proc.triggerApi == 0;
    }
    ZeroMemory(&proc, sizeof(proc));
    UnmapViewOfFile(ctl);
    if (!Expect(rejected && matched, "API-specific PID, broadcast, and retry")) return 26;
    if (!Expect(cliOk, "dcf_ctl JSON, D3D12 routing and legacy PID capture")) return 28;

    auto& client = dcf::RingStreamClient::Get();
    if (!Expect(client.BeginSession(42, 999ULL, 1000.0, L"launcher_test.exe", 12), "Ring BeginSession")) {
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

    if (!Expect(gotEvent && lastEv.success && lastEv.api == 12 && lastEv.frameNumber == 42 && !savedPath.empty(),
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
