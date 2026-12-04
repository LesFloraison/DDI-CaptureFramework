#pragma once

#include "common/ipc_protocol.h"

#include <windows.h>
#include <string>
#include <vector>

namespace dcf_launcher {

struct TargetPreset {
    std::wstring name;
    std::wstring exePath;
    std::wstring args;
    std::wstring workDir;
    int          filterMode         = dcf_drv::MODE_WHITELIST;
    std::wstring whitelistCsv;
    bool         forceNvidiaGpuPref = true;
};

struct LauncherSettings {
    std::wstring              captureDir;
    std::wstring              viewerExePath;
    int                       hotkeyVk          = VK_F12;
    int                       logLevel          = 2;
    bool                      autoRestoreOnExit = true;
    std::wstring              activePresetName;
    std::vector<TargetPreset> presets;
};

std::wstring ExtractExeBasenameLower(const std::wstring& path);
std::wstring HotkeyVkToName(int vk);

void SeedDefaultPresets(const std::wstring& repoRoot, LauncherSettings& settings);
bool LoadSettings(const std::wstring& iniPath, const std::wstring& repoRoot, LauncherSettings& out);
bool SaveSettings(const std::wstring& iniPath, const LauncherSettings& settings);

} // namespace dcf_launcher
