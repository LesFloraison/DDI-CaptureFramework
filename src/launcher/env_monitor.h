#pragma once

#include <windows.h>
#include <functional>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace dcf_launcher {

struct SystemHealthStatus {
    bool         hasActiveIgpu        = false;
    std::wstring igpuName;
    bool         hasNvidiaDgpu        = false;
    std::wstring dgpuName;
    bool         backupExists         = false;
    std::wstring factoryNvldumdPath;
    std::wstring regSubKey;
    std::vector<std::wstring> factorySlots;

    bool         proxyDllExists       = false;
    std::wstring expectedProxyDllPath;
    bool         slot2IsProxy         = false;
    std::wstring currentSlot2Path;
    bool         slot3IsProxy         = false;
    std::wstring currentSlot3Path;
    bool         driverVersionMatches = false;
    std::wstring backupDriverVersion;
    std::vector<std::wstring> currentSlots;

    bool IsProxy(LONG api) const { return api == 12 ? slot3IsProxy : slot2IsProxy; }

    bool         bootRollbackReady    = false;
    std::wstring bootRollbackState;
};

struct ModuleAuditResult {
    bool                      ok            = false;
    bool                      zeroExtraDlls = false;
    DWORD                     pid           = 0;
    int                       totalModules  = 0;
    int                       nvldumdxCount = 0;
    int                       nvwgf2umxCount = 0;
    std::vector<std::wstring> nvldumdxPaths;
    std::vector<std::wstring> nvwgf2umxPaths;
    std::vector<std::wstring> extraRepoDlls;
    std::wstring              summary;
};

using LogLineCallback = std::function<void(const std::wstring&)>;

// Tracks and cleanly restores HKCU\Software\Microsoft\DirectX\UserGpuPreferences overrides.
class GpuPreferenceGuard {
public:
    bool ApplyHighPerformanceGpu(const std::wstring& exePath);
    void RestoreAll();

private:
    struct BackupEntry {
        std::wstring origKeyName;
        bool         hadPrev = false;
        std::wstring prevVal;
    };
    std::unordered_map<std::wstring, BackupEntry> backups_;
};

bool FindRepoRoot(std::wstring& outRepoRoot);
SystemHealthStatus QuerySystemHealth(const std::wstring& repoRoot,
                                     bool queryBootTask,
                                     const SystemHealthStatus* prevCached = nullptr);

ModuleAuditResult AuditProcessModules(DWORD pid,
                                      const std::wstring& repoRoot,
                                      const std::wstring& expectedNvldumdPath);

int RunPowerShellScript(const std::wstring& scriptPath,
                        const std::wstring& args,
                        const LogLineCallback& onLine);

int RunProcessCaptureOutput(const std::wstring& exePath,
                            const std::wstring& args,
                            const std::wstring& extraPathDir,
                            const LogLineCallback& onLine);

bool EmergencyRestoreRegistryNative(const std::wstring& repoRoot, std::wstring& outMsg);

} // namespace dcf_launcher
