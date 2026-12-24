#pragma once

#include "common/ipc_protocol.h"

#include <windows.h>
#include <string>
#include <vector>

namespace dcf_launcher {

inline const wchar_t* ApiName(LONG api) {
    return api == 12 ? L"D3D12" : api == 11 ? L"D3D11" : L"Unknown";
}

struct TargetPreset {
    LONG         api                = 11;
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

std::wstring BinaryDirectory();
std::wstring ExtractExeBasenameLower(const std::wstring& path);
std::wstring HotkeyVkToName(int vk);

void SeedDefaultPresets(const std::wstring& repoRoot, LauncherSettings& settings);
bool LoadSettings(const std::wstring& iniPath, const std::wstring& repoRoot, LauncherSettings& out);
bool SaveSettings(const std::wstring& iniPath, const LauncherSettings& settings);

} // namespace dcf_launcher
