#include "launcher/launcher_config.h"

#include <algorithm>
#include <cwctype>
#include <sstream>

namespace dcf_launcher {
namespace {

std::string WideToUtf8(const std::wstring& w) {
    if (w.empty()) return {};
    int needed = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()),
                                     nullptr, 0, nullptr, nullptr);
    if (needed <= 0) return {};
    std::string out(static_cast<size_t>(needed), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()),
                        out.data(), needed, nullptr, nullptr);
    return out;
}

std::wstring Utf8ToWide(const std::string& s) {
    if (s.empty()) return {};
    int needed = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()),
                                     nullptr, 0);
    if (needed <= 0) return {};
    std::wstring out(static_cast<size_t>(needed), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()),
                        out.data(), needed);
    return out;
}

std::string TrimAscii(const std::string& s) {
    size_t a = 0;
    while (a < s.size() && (s[a] == ' ' || s[a] == '\t' || s[a] == '\r' || s[a] == '\n')) ++a;
    size_t b = s.size();
    while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' || s[b - 1] == '\r' || s[b - 1] == '\n')) --b;
    return s.substr(a, b - a);
}

bool FileExists(const std::wstring& path) {
    DWORD attr = GetFileAttributesW(path.c_str());
    return attr != INVALID_FILE_ATTRIBUTES && !(attr & FILE_ATTRIBUTE_DIRECTORY);
}

std::wstring SanitizePresetName(const std::wstring& name) {
    std::wstring res = name;
    for (wchar_t& c : res) {
        if (c == L'[' || c == L']' || c == L'\r' || c == L'\n') c = L'_';
    }
    return res;
}

} // namespace

std::wstring BinaryDirectory() {
    wchar_t path[MAX_PATH] = {};
    const DWORD size = GetModuleFileNameW(nullptr, path, MAX_PATH);
    if (!size || size >= MAX_PATH) return {};
    const std::wstring full(path, size);
    return full.substr(0, full.find_last_of(L"\\/"));
}

std::wstring ExtractExeBasenameLower(const std::wstring& path) {
    if (path.empty()) return {};
    size_t pos = path.find_last_of(L"\\/");
    std::wstring base = (pos == std::wstring::npos) ? path : path.substr(pos + 1);
    for (wchar_t& c : base) {
        c = static_cast<wchar_t>(towlower(c));
    }
    return base;
}

std::wstring HotkeyVkToName(int vk) {
    switch (vk) {
        case VK_F9:       return L"F9";
        case VK_F10:      return L"F10";
        case VK_F11:      return L"F11";
        case VK_F12:      return L"F12";
        case VK_SNAPSHOT: return L"PrintScreen";
        case VK_PAUSE:    return L"Pause";
        default:          return L"F12";
    }
}

void SeedDefaultPresets(const std::wstring& repoRoot, LauncherSettings& settings) {
    if (settings.captureDir.empty() && !repoRoot.empty()) {
        settings.captureDir = repoRoot + L"\\captures";
    }
    if (!settings.presets.empty()) {
        return;
    }

    if (!repoRoot.empty()) {
        const std::wstring relDir = BinaryDirectory();
        for (const wchar_t* name : { L"sample_advanced", L"sample_triangle", L"sample_hot_trigger",
                                     L"sample_d3d12_triangle", L"sample_d3d12_advanced",
                                     L"sample_d3d12_hot_trigger", L"sample_d3d12_queues" }) {
            const std::wstring path = relDir + L"\\" + name + L".exe";
            if (!FileExists(path)) continue;
            TargetPreset p;
            p.name         = name;
            p.api          = wcsstr(name, L"_d3d12_") ? 12 : 11;
            p.exePath      = path;
            p.args         = L"--frames 0";
            p.workDir      = relDir;
            p.whitelistCsv = ExtractExeBasenameLower(path);
            settings.presets.push_back(std::move(p));
        }
    }

    if (settings.presets.empty()) {
        TargetPreset p;
        p.name               = L"Default";
        p.filterMode         = dcf_drv::MODE_WHITELIST;
        p.forceNvidiaGpuPref = true;
        settings.presets.push_back(std::move(p));
    }

    settings.activePresetName = settings.presets.front().name;
}

bool LoadSettings(const std::wstring& iniPath, const std::wstring& repoRoot, LauncherSettings& out) {
    out = LauncherSettings{};
    if (!repoRoot.empty()) {
        out.captureDir = repoRoot + L"\\captures";
    }

    HANDLE hFile = CreateFileW(iniPath.c_str(), GENERIC_READ, FILE_SHARE_READ,
                               nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hFile == INVALID_HANDLE_VALUE) {
        SeedDefaultPresets(repoRoot, out);
        return false;
    }

    LARGE_INTEGER fsize = {};
    if (!GetFileSizeEx(hFile, &fsize) || fsize.QuadPart <= 0 || fsize.QuadPart > 4 * 1024 * 1024) {
        CloseHandle(hFile);
        SeedDefaultPresets(repoRoot, out);
        return false;
    }

    std::string content(static_cast<size_t>(fsize.QuadPart), '\0');
    DWORD bytesRead = 0;
    BOOL ok = ReadFile(hFile, content.data(), static_cast<DWORD>(content.size()), &bytesRead, nullptr);
    CloseHandle(hFile);
    if (!ok) {
        SeedDefaultPresets(repoRoot, out);
        return false;
    }
    content.resize(bytesRead);

    // Strip UTF-8 BOM if present
    if (content.size() >= 3 &&
        static_cast<unsigned char>(content[0]) == 0xEF &&
        static_cast<unsigned char>(content[1]) == 0xBB &&
        static_cast<unsigned char>(content[2]) == 0xBF) {
        content.erase(0, 3);
    }

    std::istringstream iss(content);
    std::string line;
    std::string currentSection;
    TargetPreset* currentPreset = nullptr;

    while (std::getline(iss, line)) {
        line = TrimAscii(line);
        if (line.empty() || line[0] == ';' || line[0] == '#') continue;

        if (line.front() == '[' && line.back() == ']') {
            currentSection = line.substr(1, line.size() - 2);
            currentPreset = nullptr;
            if (currentSection.rfind("preset:", 0) == 0) {
                TargetPreset p;
                p.name = Utf8ToWide(currentSection.substr(7));
                if (!p.name.empty()) {
                    out.presets.push_back(std::move(p));
                    currentPreset = &out.presets.back();
                }
            }
            continue;
        }

        const size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        const std::string key = TrimAscii(line.substr(0, eq));
        const std::string val = TrimAscii(line.substr(eq + 1));
        const std::wstring wval = Utf8ToWide(val);

        if (currentSection == "global") {
            if (key == "captureDir" && !wval.empty()) {
                out.captureDir = wval;
            } else if (key == "viewerExePath") {
                out.viewerExePath = wval;
            } else if (key == "hotkeyVk") {
                int vk = std::atoi(val.c_str());
                if (vk > 0) out.hotkeyVk = vk;
            } else if (key == "logLevel") {
                out.logLevel = std::clamp(std::atoi(val.c_str()), 0, 3);
            } else if (key == "autoRestoreOnExit") {
                out.autoRestoreOnExit = (std::atoi(val.c_str()) != 0);
            } else if (key == "activePresetName") {
                out.activePresetName = wval;
            }
        } else if (currentPreset != nullptr) {
            if (key == "api") {
                currentPreset->api = val == "12" ? 12 : 11;
            } else if (key == "exePath") {
                currentPreset->exePath = wval;
            } else if (key == "args") {
                currentPreset->args = wval;
            } else if (key == "workDir") {
                currentPreset->workDir = wval;
            } else if (key == "filterMode") {
                int m = std::atoi(val.c_str());
                currentPreset->filterMode = (m == dcf_drv::MODE_WILDCARD) ? dcf_drv::MODE_WILDCARD
                                                                         : dcf_drv::MODE_WHITELIST;
            } else if (key == "whitelistCsv") {
                currentPreset->whitelistCsv = wval;
            } else if (key == "forceNvidiaGpuPref") {
                currentPreset->forceNvidiaGpuPref = (std::atoi(val.c_str()) != 0);
            }
        }
    }

    SeedDefaultPresets(repoRoot, out);
    return true;
}

bool SaveSettings(const std::wstring& iniPath, const LauncherSettings& settings) {
    std::ostringstream oss;
    // UTF-8 BOM for clean Windows notepad readability
    oss << "\xEF\xBB\xBF";
    oss << "[global]\r\n";
    oss << "captureDir=" << WideToUtf8(settings.captureDir) << "\r\n";
    oss << "viewerExePath=" << WideToUtf8(settings.viewerExePath) << "\r\n";
    oss << "hotkeyVk=" << settings.hotkeyVk << "\r\n";
    oss << "logLevel=" << settings.logLevel << "\r\n";
    oss << "autoRestoreOnExit=" << (settings.autoRestoreOnExit ? 1 : 0) << "\r\n";
    oss << "activePresetName=" << WideToUtf8(SanitizePresetName(settings.activePresetName)) << "\r\n\r\n";

    for (const auto& p : settings.presets) {
        if (p.name.empty()) continue;
        oss << "[preset:" << WideToUtf8(SanitizePresetName(p.name)) << "]\r\n";
        oss << "api=" << p.api << "\r\n";
        oss << "exePath=" << WideToUtf8(p.exePath) << "\r\n";
        oss << "args=" << WideToUtf8(p.args) << "\r\n";
        oss << "workDir=" << WideToUtf8(p.workDir) << "\r\n";
        oss << "filterMode=" << p.filterMode << "\r\n";
        oss << "whitelistCsv=" << WideToUtf8(p.whitelistCsv) << "\r\n";
        oss << "forceNvidiaGpuPref=" << (p.forceNvidiaGpuPref ? 1 : 0) << "\r\n\r\n";
    }

    const std::string data = oss.str();
    HANDLE hFile = CreateFileW(iniPath.c_str(), GENERIC_WRITE, 0, nullptr,
                               CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hFile == INVALID_HANDLE_VALUE) {
        return false;
    }

    DWORD written = 0;
    BOOL ok = WriteFile(hFile, data.data(), static_cast<DWORD>(data.size()), &written, nullptr);
    CloseHandle(hFile);
    return ok && written == data.size();
}

} // namespace dcf_launcher
