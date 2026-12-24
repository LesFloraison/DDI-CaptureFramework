#include "launcher/env_monitor.h"
#include "launcher/launcher_config.h"

#include <dxgi.h>
#include <psapi.h>

#include <algorithm>
#include <cwctype>
#include <sstream>

namespace dcf_launcher {
namespace {

constexpr const wchar_t* kDisplayClassRegKey =
    L"SYSTEM\\CurrentControlSet\\Control\\Class\\{4d36e968-e325-11ce-bfc1-08002be10318}";
constexpr const wchar_t* kGpuPrefRegKey =
    L"Software\\Microsoft\\DirectX\\UserGpuPreferences";

std::wstring ToLowerCopy(std::wstring s) {
    for (wchar_t& c : s) {
        c = static_cast<wchar_t>(towlower(c));
    }
    return s;
}

bool ContainsIgnoreCase(const std::wstring& hay, const std::wstring& needle) {
    if (needle.empty()) return true;
    const std::wstring h = ToLowerCopy(hay);
    const std::wstring n = ToLowerCopy(needle);
    return h.find(n) != std::wstring::npos;
}

bool EndsWithIgnoreCase(const std::wstring& str, const std::wstring& suffix) {
    if (str.size() < suffix.size()) return false;
    return _wcsicmp(str.c_str() + str.size() - suffix.size(), suffix.c_str()) == 0;
}

bool StartsWithIgnoreCase(const std::wstring& str, const std::wstring& prefix) {
    if (str.size() < prefix.size()) return false;
    return _wcsnicmp(str.c_str(), prefix.c_str(), prefix.size()) == 0;
}

bool FileExists(const std::wstring& path) {
    DWORD attr = GetFileAttributesW(path.c_str());
    return attr != INVALID_FILE_ATTRIBUTES && !(attr & FILE_ATTRIBUTE_DIRECTORY);
}

std::wstring Utf8OrAcpToWide(const std::string& bytes) {
    if (bytes.empty()) return {};
    int wlen = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS,
                                   bytes.data(), static_cast<int>(bytes.size()),
                                   nullptr, 0);
    UINT cp = CP_UTF8;
    if (wlen <= 0) {
        cp = CP_ACP;
        wlen = MultiByteToWideChar(cp, 0, bytes.data(), static_cast<int>(bytes.size()),
                                   nullptr, 0);
    }
    if (wlen <= 0) return {};
    std::wstring out(static_cast<size_t>(wlen), L'\0');
    MultiByteToWideChar(cp, 0, bytes.data(), static_cast<int>(bytes.size()),
                        out.data(), wlen);
    return out;
}

bool ReadUtf8File(const std::wstring& path, std::string& outBytes) {
    outBytes.clear();
    HANDLE hFile = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                               nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hFile == INVALID_HANDLE_VALUE) return false;

    LARGE_INTEGER sz = {};
    if (!GetFileSizeEx(hFile, &sz) || sz.QuadPart <= 0 || sz.QuadPart > 1024 * 1024) {
        CloseHandle(hFile);
        return false;
    }
    outBytes.resize(static_cast<size_t>(sz.QuadPart));
    DWORD read = 0;
    BOOL ok = ReadFile(hFile, outBytes.data(), static_cast<DWORD>(outBytes.size()), &read, nullptr);
    CloseHandle(hFile);
    if (!ok) return false;
    outBytes.resize(read);
    return true;
}

std::wstring UnescapeJsonString(const std::string& raw) {
    std::string unescaped;
    unescaped.reserve(raw.size());
    for (size_t i = 0; i < raw.size(); ++i) {
        if (raw[i] == '\\' && i + 1 < raw.size()) {
            char next = raw[++i];
            if (next == '\\') unescaped.push_back('\\');
            else if (next == '"') unescaped.push_back('"');
            else if (next == '/') unescaped.push_back('/');
            else unescaped.push_back(next);
        } else {
            unescaped.push_back(raw[i]);
        }
    }
    return Utf8OrAcpToWide(unescaped);
}

bool ExtractJsonStringField(const std::string& json, const char* key, std::wstring& outVal) {
    std::string pat = std::string("\"") + key + "\"";
    size_t pos = json.find(pat);
    if (pos == std::string::npos) return false;
    pos = json.find(':', pos + pat.size());
    if (pos == std::string::npos) return false;
    pos = json.find('"', pos + 1);
    if (pos == std::string::npos) return false;
    ++pos;
    std::string val;
    while (pos < json.size()) {
        char c = json[pos++];
        if (c == '\\' && pos < json.size()) {
            val.push_back(c);
            val.push_back(json[pos++]);
            continue;
        }
        if (c == '"') break;
        val.push_back(c);
    }
    outVal = UnescapeJsonString(val);
    return true;
}

bool ExtractJsonStringArray(const std::string& json, const char* key, std::vector<std::wstring>& outArr) {
    outArr.clear();
    std::string pat = std::string("\"") + key + "\"";
    size_t pos = json.find(pat);
    if (pos == std::string::npos) return false;
    pos = json.find('[', pos + pat.size());
    if (pos == std::string::npos) return false;
    ++pos;
    while (pos < json.size()) {
        while (pos < json.size() && (json[pos] == ' ' || json[pos] == '\t' ||
                                     json[pos] == '\r' || json[pos] == '\n' || json[pos] == ',')) {
            ++pos;
        }
        if (pos >= json.size() || json[pos] == ']') break;
        if (json[pos] != '"') { ++pos; continue; }
        ++pos;
        std::string item;
        while (pos < json.size()) {
            char c = json[pos++];
            if (c == '\\' && pos < json.size()) {
                item.push_back(c);
                item.push_back(json[pos++]);
                continue;
            }
            if (c == '"') break;
            item.push_back(c);
        }
        outArr.push_back(UnescapeJsonString(item));
    }
    return !outArr.empty();
}

void QueryDxgiAdapters(SystemHealthStatus& st) {
    IDXGIFactory1* factory = nullptr;
    if (FAILED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), reinterpret_cast<void**>(&factory))) || !factory) {
        return;
    }

    for (UINT i = 0;; ++i) {
        IDXGIAdapter1* adp = nullptr;
        if (factory->EnumAdapters1(i, &adp) == DXGI_ERROR_NOT_FOUND) break;
        DXGI_ADAPTER_DESC1 desc = {};
        if (SUCCEEDED(adp->GetDesc1(&desc))) {
            const bool isSoftware = (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0 || desc.VendorId == 0x1414u;
            if (!isSoftware) {
                if (desc.VendorId == 0x10DEu) {
                    if (!st.hasNvidiaDgpu) {
                        st.hasNvidiaDgpu = true;
                        st.dgpuName      = desc.Description;
                    }
                } else {
                    if (!st.hasActiveIgpu) {
                        st.hasActiveIgpu = true;
                        st.igpuName      = desc.Description;
                    }
                }
            }
        }
        adp->Release();
    }

    factory->Release();
}

void QueryNvidiaRegistrySlots(SystemHealthStatus& st) {
    HKEY hClass = nullptr;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, kDisplayClassRegKey, 0, KEY_READ, &hClass) != ERROR_SUCCESS) {
        return;
    }

    for (DWORD idx = 0;; ++idx) {
        wchar_t subName[32] = {};
        DWORD subLen = _countof(subName);
        if (RegEnumKeyExW(hClass, idx, subName, &subLen, nullptr, nullptr, nullptr, nullptr) != ERROR_SUCCESS) {
            break;
        }
        if (subLen != 4 || (!st.regSubKey.empty() && st.regSubKey != subName)) continue;

        HKEY hSub = nullptr;
        if (RegOpenKeyExW(hClass, subName, 0, KEY_READ, &hSub) != ERROR_SUCCESS) continue;

        wchar_t desc[256] = {};
        DWORD descBytes = sizeof(desc);
        DWORD type = 0;
        if (RegQueryValueExW(hSub, L"DriverDesc", nullptr, &type,
                             reinterpret_cast<LPBYTE>(desc), &descBytes) == ERROR_SUCCESS &&
            type == REG_SZ && wcsstr(desc, L"NVIDIA") != nullptr) {

            wchar_t multi[4096] = {};
            DWORD multiBytes = sizeof(multi);
            if (RegQueryValueExW(hSub, L"UserModeDriverName", nullptr, &type,
                                 reinterpret_cast<LPBYTE>(multi), &multiBytes) == ERROR_SUCCESS &&
                type == REG_MULTI_SZ) {

                std::vector<std::wstring> slots;
                const wchar_t* p = multi;
                const wchar_t* end = multi + (multiBytes / sizeof(wchar_t));
                while (p < end && *p != L'\0') {
                    slots.emplace_back(p);
                    p += wcslen(p) + 1;
                }
                st.currentSlots = slots;
                wchar_t version[128] = {};
                DWORD versionBytes = sizeof(version);
                st.driverVersionMatches = !st.backupDriverVersion.empty() &&
                    RegQueryValueExW(hSub, L"DriverVersion", nullptr, &type,
                        reinterpret_cast<LPBYTE>(version), &versionBytes) == ERROR_SUCCESS &&
                    type == REG_SZ && st.backupDriverVersion == version;
                if (slots.size() >= 4) {
                    st.currentSlot3Path = slots[3];
                    st.slot3IsProxy = !st.expectedProxyDllPath.empty() &&
                        _wcsicmp(slots[3].c_str(), st.expectedProxyDllPath.c_str()) == 0;
                }
                if (slots.size() >= 3) {
                    st.currentSlot2Path = slots[2];
                    if (st.regSubKey.empty()) {
                        st.regSubKey = subName;
                    }
                    if (!st.expectedProxyDllPath.empty() &&
                        _wcsicmp(slots[2].c_str(), st.expectedProxyDllPath.c_str()) == 0) {
                        st.slot2IsProxy = true;
                    }
                }
                RegCloseKey(hSub);
                break;
            }
        }
        RegCloseKey(hSub);
    }

    RegCloseKey(hClass);
}

void QueryBootRollbackTask(SystemHealthStatus& st) {
    st.bootRollbackReady = false;
    st.bootRollbackState = L"Unknown";

    std::vector<std::wstring> lines;
    int rc = RunProcessCaptureOutput(L"schtasks.exe", L"/Query /TN DCF_BootRestoreUMD /FO LIST",
                                     L"", [&](const std::wstring& ln) { lines.push_back(ln); });
    if (rc != 0) {
        st.bootRollbackReady = false;
        st.bootRollbackState = L"Not Installed";
        return;
    }

    for (const auto& ln : lines) {
        if (ContainsIgnoreCase(ln, L"Ready") || ln.find(L"就绪") != std::wstring::npos) {
            st.bootRollbackReady = true;
            st.bootRollbackState = L"Ready";
            return;
        }
        if (ContainsIgnoreCase(ln, L"Running") || ln.find(L"正在运行") != std::wstring::npos) {
            st.bootRollbackReady = true;
            st.bootRollbackState = L"Running";
            return;
        }
    }
    st.bootRollbackReady = true;
    st.bootRollbackState = L"Installed";
}

int RunCommandWithPipe(const std::wstring& fullCmdLine,
                       const std::wstring& extraPathDir,
                       const LogLineCallback& onLine) {
    SECURITY_ATTRIBUTES sa = {};
    sa.nLength        = sizeof(sa);
    sa.bInheritHandle = TRUE;

    HANDLE hRead = nullptr, hWrite = nullptr;
    if (!CreatePipe(&hRead, &hWrite, &sa, 0)) {
        return -1;
    }
    SetHandleInformation(hRead, HANDLE_FLAG_INHERIT, 0);

    STARTUPINFOW si = {};
    si.cb         = sizeof(si);
    si.dwFlags    = STARTF_USESHOWWINDOW | STARTF_USESTDHANDLES;
    si.wShowWindow= SW_HIDE;
    si.hStdOutput = hWrite;
    si.hStdError  = hWrite;
    si.hStdInput  = GetStdHandle(STD_INPUT_HANDLE);

    // Optional PATH override block if extraPathDir is provided
    std::vector<wchar_t> envBlock;
    LPVOID pEnv = nullptr;
    DWORD createFlags = CREATE_NO_WINDOW;
    if (!extraPathDir.empty()) {
        LPWCH origEnv = GetEnvironmentStringsW();
        if (origEnv) {
            const wchar_t* cur = origEnv;
            while (*cur) {
                std::wstring entry(cur);
                if (StartsWithIgnoreCase(entry, L"PATH=")) {
                    entry = L"PATH=" + extraPathDir + L";" + entry.substr(5);
                }
                envBlock.insert(envBlock.end(), entry.begin(), entry.end());
                envBlock.push_back(L'\0');
                cur += wcslen(cur) + 1;
            }
            envBlock.push_back(L'\0');
            FreeEnvironmentStringsW(origEnv);
            pEnv = envBlock.data();
            createFlags |= CREATE_UNICODE_ENVIRONMENT;
        }
    }

    std::wstring mutableCmd = fullCmdLine;
    PROCESS_INFORMATION pi = {};
    BOOL ok = CreateProcessW(nullptr, mutableCmd.data(), nullptr, nullptr, TRUE,
                             createFlags, pEnv, nullptr, &si, &pi);
    CloseHandle(hWrite);

    if (!ok) {
        CloseHandle(hRead);
        return -1;
    }

    std::string pending;
    char buf[2048] = {};
    DWORD bytesRead = 0;
    while (ReadFile(hRead, buf, sizeof(buf), &bytesRead, nullptr) && bytesRead > 0) {
        pending.append(buf, bytesRead);
        size_t nl = 0;
        while ((nl = pending.find('\n')) != std::string::npos) {
            std::string one = pending.substr(0, nl);
            if (!one.empty() && one.back() == '\r') one.pop_back();
            if (!one.empty() && onLine) {
                onLine(Utf8OrAcpToWide(one));
            }
            pending.erase(0, nl + 1);
        }
    }
    if (!pending.empty()) {
        if (pending.back() == '\r') pending.pop_back();
        if (!pending.empty() && onLine) {
            onLine(Utf8OrAcpToWide(pending));
        }
    }
    CloseHandle(hRead);

    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD exitCode = 1;
    GetExitCodeProcess(pi.hProcess, &exitCode);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return static_cast<int>(exitCode);
}

} // namespace

bool GpuPreferenceGuard::ApplyHighPerformanceGpu(const std::wstring& exePath) {
    if (exePath.empty()) return false;
    const std::wstring keyLower = ToLowerCopy(exePath);

    HKEY hKey = nullptr;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, kGpuPrefRegKey, 0, nullptr, 0,
                        KEY_READ | KEY_WRITE, nullptr, &hKey, nullptr) != ERROR_SUCCESS) {
        return false;
    }

    if (backups_.find(keyLower) == backups_.end()) {
        BackupEntry entry;
        entry.origKeyName = exePath;
        wchar_t buf[512] = {};
        DWORD bufBytes = sizeof(buf);
        DWORD type = 0;
        if (RegQueryValueExW(hKey, exePath.c_str(), nullptr, &type,
                             reinterpret_cast<LPBYTE>(buf), &bufBytes) == ERROR_SUCCESS &&
            type == REG_SZ) {
            entry.hadPrev = true;
            entry.prevVal = buf;
        }
        backups_.emplace(keyLower, std::move(entry));
    }

    static constexpr const wchar_t* kPrefVal = L"GpuPreference=2;";
    const DWORD bytes = static_cast<DWORD>((wcslen(kPrefVal) + 1) * sizeof(wchar_t));
    LONG res = RegSetValueExW(hKey, exePath.c_str(), 0, REG_SZ,
                              reinterpret_cast<const BYTE*>(kPrefVal), bytes);
    RegCloseKey(hKey);
    return res == ERROR_SUCCESS;
}

void GpuPreferenceGuard::RestoreAll() {
    if (backups_.empty()) return;

    HKEY hKey = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, kGpuPrefRegKey, 0, KEY_WRITE, &hKey) != ERROR_SUCCESS) {
        backups_.clear();
        return;
    }

    for (const auto& kv : backups_) {
        const auto& e = kv.second;
        if (e.hadPrev) {
            const DWORD bytes = static_cast<DWORD>((e.prevVal.size() + 1) * sizeof(wchar_t));
            RegSetValueExW(hKey, e.origKeyName.c_str(), 0, REG_SZ,
                           reinterpret_cast<const BYTE*>(e.prevVal.c_str()), bytes);
        } else {
            RegDeleteValueW(hKey, e.origKeyName.c_str());
        }
    }

    RegCloseKey(hKey);
    backups_.clear();
}

bool FindRepoRoot(std::wstring& outRepoRoot) {
    outRepoRoot.clear();
    wchar_t exePath[MAX_PATH] = {};
    DWORD len = GetModuleFileNameW(nullptr, exePath, MAX_PATH);
    if (len == 0 || len >= MAX_PATH) return false;

    std::wstring dir(exePath);
    for (int depth = 0; depth < 6; ++depth) {
        size_t slash = dir.find_last_of(L"\\/");
        if (slash == std::wstring::npos) break;
        dir.resize(slash);

        if (FileExists(dir + L"\\CMakeLists.txt") &&
            FileExists(dir + L"\\scripts\\enable_proxy.ps1")) {
            outRepoRoot = dir;
            return true;
        }
    }
    return false;
}

SystemHealthStatus QuerySystemHealth(const std::wstring& repoRoot,
                                     bool queryBootTask,
                                     const SystemHealthStatus* prevCached) {
    SystemHealthStatus st;
    if (!repoRoot.empty()) {
        st.expectedProxyDllPath = BinaryDirectory() + L"\\nvldumdx.dll";
        st.proxyDllExists       = FileExists(st.expectedProxyDllPath);

        std::string json;
        if (ReadUtf8File(repoRoot + L"\\backups\\orig_umd.json", json)) {
            st.backupExists = ExtractJsonStringArray(json, "UserModeDriverName", st.factorySlots) &&
                              st.factorySlots.size() >= 4;
            ExtractJsonStringField(json, "OriginalNvldumdPath", st.factoryNvldumdPath);
            ExtractJsonStringField(json, "SubKey", st.regSubKey);
            ExtractJsonStringField(json, "DriverVersion", st.backupDriverVersion);
        }
    }

    QueryDxgiAdapters(st);
    QueryNvidiaRegistrySlots(st);

    if (queryBootTask) {
        QueryBootRollbackTask(st);
    } else if (prevCached) {
        st.bootRollbackReady = prevCached->bootRollbackReady;
        st.bootRollbackState = prevCached->bootRollbackState;
    } else {
        st.bootRollbackState = L"Pending";
    }
    return st;
}

ModuleAuditResult AuditProcessModules(DWORD pid,
                                      const std::wstring& repoRoot,
                                      const std::wstring& expectedNvldumdPath) {
    ModuleAuditResult res;
    res.pid = pid;

    HANDLE hProc = OpenProcess(PROCESS_QUERY_INFORMATION | PROCESS_VM_READ, FALSE, pid);
    if (!hProc) {
        res.summary = L"Failed to open process PID " + std::to_wstring(pid) +
                      L" (err=" + std::to_wstring(GetLastError()) + L")";
        return res;
    }

    DWORD needed = 0;
    EnumProcessModulesEx(hProc, nullptr, 0, &needed, LIST_MODULES_ALL);
    std::vector<HMODULE> mods(needed / sizeof(HMODULE) + 32);
    if (!EnumProcessModulesEx(hProc, mods.data(),
                              static_cast<DWORD>(mods.size() * sizeof(HMODULE)),
                              &needed, LIST_MODULES_ALL)) {
        CloseHandle(hProc);
        res.summary = L"EnumProcessModulesEx failed (err=" + std::to_wstring(GetLastError()) + L")";
        return res;
    }

    const size_t count = needed / sizeof(HMODULE);
    if (count > mods.size()) {
        CloseHandle(hProc);
        res.summary = L"Process modules changed during the audit. Retry after startup.";
        return res;
    }
    res.totalModules   = static_cast<int>(count);

    for (size_t i = 0; i < count; ++i) {
        wchar_t modPath[MAX_PATH] = {};
        if (GetModuleFileNameExW(hProc, mods[i], modPath, MAX_PATH) == 0) continue;
        std::wstring pathStr(modPath);

        if (EndsWithIgnoreCase(pathStr, L"\\nvldumdx.dll")) {
            ++res.nvldumdxCount;
            res.nvldumdxPaths.push_back(pathStr);
        } else if (EndsWithIgnoreCase(pathStr, L"\\nvwgf2umx.dll")) {
            ++res.nvwgf2umxCount;
            res.nvwgf2umxPaths.push_back(pathStr);
        }

        if (!repoRoot.empty() && StartsWithIgnoreCase(pathStr, repoRoot + L"\\")) {
            if (!EndsWithIgnoreCase(pathStr, L".exe") &&
                _wcsicmp(pathStr.c_str(), expectedNvldumdPath.c_str()) != 0) {
                res.extraRepoDlls.push_back(pathStr);
            }
        }
    }

    CloseHandle(hProc);
    res.ok = true;

    const bool nvldOk = (res.nvldumdxCount == 1) &&
                        !res.nvldumdxPaths.empty() &&
                        _wcsicmp(res.nvldumdxPaths[0].c_str(), expectedNvldumdPath.c_str()) == 0;
    const bool wgfOk  = (res.nvwgf2umxCount == 1) &&
                        !res.nvwgf2umxPaths.empty() &&
                        ContainsIgnoreCase(res.nvwgf2umxPaths[0], L"DriverStore");
    res.zeroExtraDlls = nvldOk && wgfOk && res.extraRepoDlls.empty();

    std::wostringstream oss;
    oss << L"PID " << pid << L" (" << res.totalModules << L" modules): "
        << (res.zeroExtraDlls ? L"PASS - 0 extra DLLs" : L"FAIL - Module mismatch")
        << L" | nvldumdx=" << res.nvldumdxCount
        << L", nvwgf2umx=" << res.nvwgf2umxCount
        << L", extraRepoDlls=" << res.extraRepoDlls.size();
    res.summary = oss.str();
    return res;
}

int RunPowerShellScript(const std::wstring& scriptPath,
                        const std::wstring& args,
                        const LogLineCallback& onLine) {
    std::wstring cmd = L"powershell.exe -NoProfile -ExecutionPolicy Bypass -File \"" + scriptPath + L"\"";
    if (!args.empty()) {
        cmd += L" " + args;
    }
    return RunCommandWithPipe(cmd, L"", onLine);
}

int RunProcessCaptureOutput(const std::wstring& exePath,
                            const std::wstring& args,
                            const std::wstring& extraPathDir,
                            const LogLineCallback& onLine) {
    std::wstring cmd = L"\"" + exePath + L"\"";
    if (!args.empty()) {
        cmd += L" " + args;
    }
    return RunCommandWithPipe(cmd, extraPathDir, onLine);
}

bool EmergencyRestoreRegistryNative(const std::wstring& repoRoot, std::wstring& outMsg) {
    SystemHealthStatus st = QuerySystemHealth(repoRoot, false, nullptr);
    if (!st.backupExists || st.factorySlots.size() < 4 || st.regSubKey.empty()) {
        outMsg = L"Factory backup orig_umd.json missing or invalid.";
        return false;
    }

    if (!st.driverVersionMatches || st.currentSlots.size() != st.factorySlots.size()) {
        outMsg = L"Driver version or registry layout changed. Restore aborted.";
        return false;
    }
    if (!st.slot2IsProxy && !st.slot3IsProxy) {
        outMsg = L"No slot points to this proxy.";
        return true;
    }
    wchar_t systemDir[MAX_PATH] = {};
    const UINT dirSize = GetSystemDirectoryW(systemDir, MAX_PATH);
    if (!dirSize || dirSize >= MAX_PATH) {
        outMsg = L"Could not resolve the system DriverStore path.";
        return false;
    }
    const std::wstring store = std::wstring(systemDir) + L"\\DriverStore\\FileRepository\\";
    // Emergency cleanup only restores slots redirected to this build.
    for (size_t i = 0; i < st.currentSlots.size(); ++i) {
        if ((i == 2 && st.slot2IsProxy) || (i == 3 && st.slot3IsProxy)) {
            if (!StartsWithIgnoreCase(st.factorySlots[i], store) ||
                !EndsWithIgnoreCase(st.factorySlots[i], L"\\nvldumdx.dll") ||
                st.factorySlots[i].find(L"..") != std::wstring::npos ||
                !FileExists(st.factorySlots[i])) {
                outMsg = L"Invalid factory UMD path.";
                return false;
            }
            st.currentSlots[i] = st.factorySlots[i];
        }
    }

    const std::wstring keyPath = std::wstring(kDisplayClassRegKey) + L"\\" + st.regSubKey;
    HKEY hKey = nullptr;
    LONG err = RegOpenKeyExW(HKEY_LOCAL_MACHINE, keyPath.c_str(), 0, KEY_SET_VALUE, &hKey);
    if (err != ERROR_SUCCESS) {
        outMsg = L"RegOpenKeyExW failed (err=" + std::to_wstring(err) + L").";
        return false;
    }

    std::vector<wchar_t> multiSz;
    for (const auto& s : st.currentSlots) {
        multiSz.insert(multiSz.end(), s.begin(), s.end());
        multiSz.push_back(L'\0');
    }
    multiSz.push_back(L'\0');

    err = RegSetValueExW(hKey, L"UserModeDriverName", 0, REG_MULTI_SZ,
                         reinterpret_cast<const BYTE*>(multiSz.data()),
                         static_cast<DWORD>(multiSz.size() * sizeof(wchar_t)));
    RegCloseKey(hKey);
    if (err != ERROR_SUCCESS) {
        outMsg = L"RegSetValueExW failed (err=" + std::to_wstring(err) + L").";
        return false;
    }

    SystemHealthStatus verified;
    verified.regSubKey = st.regSubKey;
    QueryNvidiaRegistrySlots(verified);
    if (verified.currentSlots != st.currentSlots) {
        outMsg = L"Native registry restore readback mismatch.";
        return false;
    }
    outMsg = L"Emergency native registry restore succeeded on [" + st.regSubKey + L"].";
    return true;
}

} // namespace dcf_launcher
