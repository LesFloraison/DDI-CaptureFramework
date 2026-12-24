#include "launcher/launcher_app.h"

#include <commctrl.h>
#include <commdlg.h>
#include <shellapi.h>
#include <shobjidl.h>

#include <algorithm>
#include <cstdio>
#include <cwchar>
#include <memory>
#include <sstream>

namespace dcf_launcher {
namespace {

constexpr UINT_PTR kTimerFastPollId   = 1;
constexpr UINT_PTR kTimerHealthPollId = 2;

constexpr UINT WM_APP_LOG           = WM_APP + 1;
constexpr UINT WM_APP_TASK_DONE     = WM_APP + 2;
constexpr UINT WM_APP_CAPTURE_EVENT = WM_APP + 3;

enum ControlId : int {
    IDC_BANNER = 100,
    IDC_CMB_API,
    IDC_BTN_ENABLE_PROXY,
    IDC_BTN_DISABLE_PROXY,
    IDC_BTN_BOOT_ROLLBACK,
    IDC_BTN_REFRESH_HEALTH,
    IDC_CMB_PRESET,
    IDC_BTN_SAVE_PRESET,
    IDC_BTN_SAVEAS_PRESET,
    IDC_BTN_DEL_PRESET,
    IDC_EDT_TARGET_EXE,
    IDC_BTN_BROWSE_EXE,
    IDC_EDT_ARGS,
    IDC_EDT_WORKDIR,
    IDC_BTN_BROWSE_WORKDIR,
    IDC_CMB_MODE,
    IDC_EDT_WHITELIST,
    IDC_EDT_OUTDIR,
    IDC_BTN_BROWSE_OUTDIR,
    IDC_CMB_HOTKEY,
    IDC_CMB_LOGLEVEL,
    IDC_EDT_VIEWER,
    IDC_BTN_BROWSE_VIEWER,
    IDC_CHK_FORCE_NV,
    IDC_CHK_AUTO_RESTORE,
    IDC_BTN_LAUNCH,
    IDC_BTN_CAPTURE_NOW,
    IDC_BTN_AUDIT_MODS,
    IDC_LV_PROCS,
    IDC_LV_HISTORY,
    IDC_BTN_OPEN_FOLDER,
    IDC_BTN_VERIFY_RDC,
    IDC_BTN_OPEN_VIEWER,
    IDC_EDT_LOG,
    IDC_BTN_CLEAR_LOG,
};

struct BgTaskArgs {
    HWND         hwnd      = nullptr;
    int          kind      = 0;
    std::wstring repoRoot;
    std::wstring param;
    std::wstring extraDir;
    LONG api;
};

std::wstring ResolveRenderDocBinDir(const std::wstring& viewerExePath) {
    if (!viewerExePath.empty()) {
        size_t slash = viewerExePath.find_last_of(L"\\/");
        if (slash != std::wstring::npos && slash > 0) {
            return viewerExePath.substr(0, slash);
        }
    }
    wchar_t envBuf[MAX_PATH] = {};
    DWORD envLen = GetEnvironmentVariableW(L"RENDERDOC_DIR", envBuf, MAX_PATH);
    if (envLen > 0 && envLen < MAX_PATH) {
        return envBuf;
    }
    wchar_t pfBuf[MAX_PATH] = {};
    DWORD pfLen = GetEnvironmentVariableW(L"ProgramFiles", pfBuf, MAX_PATH);
    if (pfLen > 0 && pfLen < MAX_PATH) {
        std::wstring cand = std::wstring(pfBuf) + L"\\RenderDoc";
        DWORD attr = GetFileAttributesW(cand.c_str());
        if (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY) != 0) {
            return cand;
        }
    }
    return {};
}

struct TaskDoneMsg {
    int  kind     = 0;
    int  exitCode = 0;
};

std::wstring GetWindowTextStr(HWND hwnd) {
    int len = GetWindowTextLengthW(hwnd);
    if (len <= 0) return {};
    std::wstring s(static_cast<size_t>(len + 1), L'\0');
    int copied = GetWindowTextW(hwnd, s.data(), len + 1);
    s.resize(copied > 0 ? static_cast<size_t>(copied) : 0);
    return s;
}

std::wstring FormatBytesHuman(uint64_t bytes) {
    wchar_t buf[64] = {};
    if (bytes >= 1024ULL * 1024ULL) {
        _snwprintf_s(buf, _countof(buf), _TRUNCATE, L"%.2f MiB",
                     static_cast<double>(bytes) / (1024.0 * 1024.0));
    } else if (bytes >= 1024ULL) {
        _snwprintf_s(buf, _countof(buf), _TRUNCATE, L"%.1f KiB",
                     static_cast<double>(bytes) / 1024.0);
    } else {
        _snwprintf_s(buf, _countof(buf), _TRUNCATE, L"%llu B",
                     static_cast<unsigned long long>(bytes));
    }
    return buf;
}

std::wstring StateToDisplay(dcf_drv::CaptureState st) {
    switch (st) {
        case dcf_drv::CAP_IDLE:      return L"Idle";
        case dcf_drv::CAP_ARMED:     return L"Armed";
        case dcf_drv::CAP_RECORDING: return L"Recording";
        case dcf_drv::CAP_FLUSHING:  return L"Flushing";
        case dcf_drv::CAP_ERROR:     return L"Error";
        default:                    return L"Unknown";
    }
}

void SetListViewSubItemIfChanged(HWND lv, int row, int col, const std::wstring& text) {
    wchar_t cur[512] = {};
    LVITEMW item = {};
    item.iSubItem   = col;
    item.pszText    = cur;
    item.cchTextMax = _countof(cur);
    SendMessageW(lv, LVM_GETITEMTEXTW, static_cast<WPARAM>(row), reinterpret_cast<LPARAM>(&item));
    if (text != cur) {
        LVITEMW set = {};
        set.iSubItem = col;
        set.pszText  = const_cast<LPWSTR>(text.c_str());
        SendMessageW(lv, LVM_SETITEMTEXTW, static_cast<WPARAM>(row), reinterpret_cast<LPARAM>(&set));
    }
}

bool BrowseOpenFile(HWND owner, const wchar_t* filter, const wchar_t* title, std::wstring& outPath) {
    wchar_t buf[MAX_PATH] = {};
    OPENFILENAMEW ofn = {};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner   = owner;
    ofn.lpstrFilter = filter;
    ofn.lpstrFile   = buf;
    ofn.nMaxFile    = MAX_PATH;
    ofn.lpstrTitle  = title;
    ofn.Flags       = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
    if (GetOpenFileNameW(&ofn)) {
        outPath = buf;
        return true;
    }
    return false;
}

bool BrowseFolder(HWND owner, const wchar_t* title, std::wstring& outDir) {
    IFileDialog* pfd = nullptr;
    HRESULT hr = CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER,
                                  IID_PPV_ARGS(&pfd));
    if (FAILED(hr) || !pfd) return false;

    DWORD opts = 0;
    pfd->GetOptions(&opts);
    pfd->SetOptions(opts | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM | FOS_NOCHANGEDIR);
    pfd->SetTitle(title);

    bool ok = false;
    if (SUCCEEDED(pfd->Show(owner))) {
        IShellItem* psi = nullptr;
        if (SUCCEEDED(pfd->GetResult(&psi)) && psi) {
            PWSTR pszPath = nullptr;
            if (SUCCEEDED(psi->GetDisplayName(SIGDN_FILESYSPATH, &pszPath)) && pszPath) {
                outDir = pszPath;
                CoTaskMemFree(pszPath);
                ok = true;
            }
            psi->Release();
        }
    }
    pfd->Release();
    return ok;
}

struct PromptDialogState {
    bool         accepted = false;
    bool         done     = false;
    std::wstring text;
    HWND         edt      = nullptr;
    HFONT        font     = nullptr;
};

LRESULT CALLBACK PromptWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    auto* st = reinterpret_cast<PromptDialogState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    switch (msg) {
        case WM_CREATE: {
            auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
            st = static_cast<PromptDialogState*>(cs->lpCreateParams);
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(st));
            RECT rc = {};
            GetClientRect(hwnd, &rc);
            int w = rc.right - rc.left;
            HWND lbl = CreateWindowExW(0, L"STATIC", L"Preset Name:",
                                       WS_CHILD | WS_VISIBLE, 14, 12, w - 28, 20,
                                       hwnd, nullptr, cs->hInstance, nullptr);
            st->edt = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", st->text.c_str(),
                                      WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_AUTOHSCROLL,
                                      14, 36, w - 28, 26, hwnd,
                                      reinterpret_cast<HMENU>(101), cs->hInstance, nullptr);
            HWND okBtn = CreateWindowExW(0, L"BUTTON", L"OK",
                                         WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_DEFPUSHBUTTON,
                                         w - 180, 74, 78, 28, hwnd,
                                         reinterpret_cast<HMENU>(IDOK), cs->hInstance, nullptr);
            HWND cancelBtn = CreateWindowExW(0, L"BUTTON", L"Cancel",
                                             WS_CHILD | WS_VISIBLE | WS_TABSTOP,
                                             w - 92, 74, 78, 28, hwnd,
                                             reinterpret_cast<HMENU>(IDCANCEL), cs->hInstance, nullptr);
            if (st->font) {
                SendMessageW(lbl, WM_SETFONT, reinterpret_cast<WPARAM>(st->font), TRUE);
                SendMessageW(st->edt, WM_SETFONT, reinterpret_cast<WPARAM>(st->font), TRUE);
                SendMessageW(okBtn, WM_SETFONT, reinterpret_cast<WPARAM>(st->font), TRUE);
                SendMessageW(cancelBtn, WM_SETFONT, reinterpret_cast<WPARAM>(st->font), TRUE);
            }
            SetFocus(st->edt);
            SendMessageW(st->edt, EM_SETSEL, 0, -1);
            return 0;
        }
        case WM_COMMAND:
            if (LOWORD(wp) == IDOK && st) {
                st->text     = GetWindowTextStr(st->edt);
                st->accepted = !st->text.empty();
                st->done     = true;
                DestroyWindow(hwnd);
                return 0;
            } else if (LOWORD(wp) == IDCANCEL && st) {
                st->accepted = false;
                st->done     = true;
                DestroyWindow(hwnd);
                return 0;
            }
            break;
        case WM_CLOSE:
            if (st) {
                st->accepted = false;
                st->done     = true;
            }
            DestroyWindow(hwnd);
            return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

bool PromptPresetNameModal(HWND parent, HINSTANCE hInst, HFONT font, std::wstring& inOutName) {
    static bool registered = false;
    static constexpr const wchar_t* kPromptClass = L"RdLauncherPromptWnd";
    if (!registered) {
        WNDCLASSW wc = {};
        wc.lpfnWndProc   = PromptWndProc;
        wc.hInstance     = hInst;
        wc.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_WINDOW + 1);
        wc.lpszClassName = kPromptClass;
        wc.hCursor       = LoadCursorW(nullptr, IDC_ARROW);
        RegisterClassW(&wc);
        registered = true;
    }

    PromptDialogState state;
    state.text = inOutName;
    state.font = font;

    RECT pr = {};
    GetWindowRect(parent, &pr);
    const int dlgW = 360;
    const int dlgH = 152;
    const int x = pr.left + ((pr.right - pr.left) - dlgW) / 2;
    const int y = pr.top + ((pr.bottom - pr.top) - dlgH) / 2;

    EnableWindow(parent, FALSE);
    HWND dlg = CreateWindowExW(WS_EX_DLGMODALFRAME, kPromptClass, L"Save Preset As",
                               WS_POPUP | WS_CAPTION | WS_SYSMENU | WS_VISIBLE,
                               x, y, dlgW, dlgH, parent, nullptr, hInst, &state);
    MSG msg = {};
    while (!state.done && IsWindow(dlg) && GetMessageW(&msg, nullptr, 0, 0) > 0) {
        if (!IsDialogMessageW(dlg, &msg)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    }
    EnableWindow(parent, TRUE);
    SetForegroundWindow(parent);

    if (state.accepted) {
        inOutName = state.text;
        return true;
    }
    return false;
}

int HotkeyIndexToVk(int idx) {
    switch (idx) {
        case 0: return VK_F12;
        case 1: return VK_F11;
        case 2: return VK_F10;
        case 3: return VK_F9;
        case 4: return VK_SNAPSHOT;
        case 5: return VK_PAUSE;
        default: return VK_F12;
    }
}

int HotkeyVkToIndex(int vk) {
    switch (vk) {
        case VK_F12:      return 0;
        case VK_F11:      return 1;
        case VK_F10:      return 2;
        case VK_F9:       return 3;
        case VK_SNAPSHOT: return 4;
        case VK_PAUSE:    return 5;
        default:          return 0;
    }
}

} // namespace

LauncherApp::LauncherApp(HINSTANCE hInst) : hInst_(hInst) {}

LauncherApp::~LauncherApp() {
    if (hWorkerThread_) {
        WaitForSingleObject(hWorkerThread_, 5000);
        CloseHandle(hWorkerThread_);
        hWorkerThread_ = nullptr;
    }
    if (fontUi_)          DeleteObject(fontUi_);
    if (fontBold_)        DeleteObject(fontBold_);
    if (fontBannerTitle_) DeleteObject(fontBannerTitle_);
    if (fontLog_)         DeleteObject(fontLog_);
}

bool LauncherApp::Create() {
    if (!FindRepoRoot(repoRoot_)) {
        MessageBoxW(nullptr,
                    L"Could not locate repository root (missing scripts\\enable_proxy.ps1).",
                    L"DDI-CaptureFramework Launcher", MB_ICONERROR | MB_OK);
        return false;
    }

    wchar_t exeDir[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, exeDir, MAX_PATH);
    wchar_t* slash = wcsrchr(exeDir, L'\\');
    if (slash) *slash = L'\0';
    iniPath_ = std::wstring(exeDir) + L"\\dcf_launcher_presets.ini";

    LoadSettings(iniPath_, repoRoot_, settings_);

    WNDCLASSEXW wc = {};
    wc.cbSize        = sizeof(wc);
    wc.lpfnWndProc   = MainWndProc;
    wc.hInstance     = hInst_;
    wc.hCursor       = LoadCursorW(nullptr, IDC_ARROW);
    wc.hIcon         = LoadIconW(nullptr, IDI_APPLICATION);
    wc.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_WINDOW + 1);
    wc.lpszClassName = L"DcfLauncherWnd";
    if (!RegisterClassExW(&wc)) {
        return false;
    }

    // Query system DPI before creating window
    HDC screenDc = GetDC(nullptr);
    if (screenDc) {
        dpi_ = static_cast<UINT>(GetDeviceCaps(screenDc, LOGPIXELSX));
        ReleaseDC(nullptr, screenDc);
    }

    const int winW = S(1180);
    const int winH = S(820);
    hwnd_ = CreateWindowExW(
        0,
        wc.lpszClassName,
        L"DDI-CaptureFramework Launcher (Single nvldumdx.dll + 32 MiB Ring Offload)",
        WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN,
        CW_USEDEFAULT, CW_USEDEFAULT, winW, winH,
        nullptr, nullptr, hInst_, this);

    if (!hwnd_) {
        return false;
    }

    ShowWindow(hwnd_, SW_SHOW);
    UpdateWindow(hwnd_);
    return true;
}

int LauncherApp::RunMessageLoop() {
    MSG msg = {};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        if (!IsDialogMessageW(hwnd_, &msg)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    }
    return static_cast<int>(msg.wParam);
}

LRESULT CALLBACK LauncherApp::MainWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    LauncherApp* app = nullptr;
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
        app = static_cast<LauncherApp*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(app));
        app->hwnd_ = hwnd;
    } else {
        app = reinterpret_cast<LauncherApp*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }

    if (app) {
        return app->HandleMessage(msg, wp, lp);
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

void LauncherApp::RecreateFonts() {
    if (fontUi_)          DeleteObject(fontUi_);
    if (fontBold_)        DeleteObject(fontBold_);
    if (fontBannerTitle_) DeleteObject(fontBannerTitle_);
    if (fontLog_)         DeleteObject(fontLog_);

    fontUi_ = CreateFontW(-S(14), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                          OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                          DEFAULT_PITCH | FF_SWISS, L"Segoe UI");
    fontBold_ = CreateFontW(-S(14), 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                            OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                            DEFAULT_PITCH | FF_SWISS, L"Segoe UI");
    fontBannerTitle_ = CreateFontW(-S(18), 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                                   OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                                   DEFAULT_PITCH | FF_SWISS, L"Segoe UI");
    fontLog_ = CreateFontW(-S(13), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                           OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                           FIXED_PITCH | FF_MODERN, L"Consolas");

    auto applyFont = [&](HWND ctl, HFONT f) {
        if (ctl && f) SendMessageW(ctl, WM_SETFONT, reinterpret_cast<WPARAM>(f), TRUE);
    };

    HWND normalCtls[] = {
        grpSafety_, lblHealthLine1_, lblHealthLine2_,
        cmbApi_, btnEnableProxy_, btnDisableProxy_, btnBootRollback_, btnRefreshHealth_,
        grpConfig_, lblPreset_, cmbPreset_, btnSavePreset_, btnSaveAsPreset_, btnDelPreset_,
        lblTargetExe_, edtTargetExe_, btnBrowseExe_, lblArgs_, edtArgs_,
        lblWorkDir_, edtWorkDir_, btnBrowseWorkDir_,
        lblMode_, cmbMode_, lblWhitelist_, edtWhitelist_, lblOutDir_, edtOutDir_, btnBrowseOutDir_,
        lblHotkey_, cmbHotkey_, lblLogLevel_, cmbLogLevel_, lblViewer_, edtViewer_, btnBrowseViewer_,
        chkForceNvidia_, chkAutoRestore_, btnAuditMods_,
        grpProcs_, lvProcs_,
        grpHistory_, lvHistory_, btnOpenFolder_, btnVerifyRdc_, btnOpenViewer_,
        grpLog_, btnClearLog_
    };
    for (HWND c : normalCtls) applyFont(c, fontUi_);

    applyFont(btnLaunch_, fontBold_);
    applyFont(btnCaptureNow_, fontBold_);
    applyFont(edtLog_, fontLog_);
}

void LauncherApp::CreateControls() {
    auto mk = [&](DWORD ex, const wchar_t* cls, const wchar_t* text, DWORD style, int id) -> HWND {
        return CreateWindowExW(ex, cls, text, WS_CHILD | WS_VISIBLE | style,
                               0, 0, 10, 10, hwnd_,
                               reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)),
                               hInst_, nullptr);
    };

    ctlBanner_ = mk(0, L"STATIC", L"", SS_OWNERDRAW, IDC_BANNER);

    // System & Safety group
    grpSafety_        = mk(0, L"BUTTON", L"System Safety && Driver Status", BS_GROUPBOX, 0);
    lblHealthLine1_   = mk(0, L"STATIC", L"Probing GPU adapters and UMD registry...", SS_NOPREFIX, 0);
    lblHealthLine2_   = mk(0, L"STATIC", L"", SS_NOPREFIX, 0);
    cmbApi_           = mk(0, L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_TABSTOP, IDC_CMB_API);
    for (const wchar_t* api : { L"D3D11", L"D3D12" }) {
        SendMessageW(cmbApi_, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(api));
    }
    btnEnableProxy_   = mk(0, L"BUTTON", L"Enable Proxy", WS_TABSTOP, IDC_BTN_ENABLE_PROXY);
    btnDisableProxy_  = mk(0, L"BUTTON", L"Restore Selected API", WS_TABSTOP, IDC_BTN_DISABLE_PROXY);
    btnBootRollback_  = mk(0, L"BUTTON", L"Install Boot Rollback", WS_TABSTOP, IDC_BTN_BOOT_ROLLBACK);
    btnRefreshHealth_ = mk(0, L"BUTTON", L"Refresh Status", WS_TABSTOP, IDC_BTN_REFRESH_HEALTH);

    // Target & Capture configuration group
    grpConfig_       = mk(0, L"BUTTON", L"Target Program && Capture Configuration", BS_GROUPBOX, 0);
    lblPreset_       = mk(0, L"STATIC", L"Preset:", SS_CENTERIMAGE, 0);
    cmbPreset_       = mk(0, L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_VSCROLL | WS_TABSTOP, IDC_CMB_PRESET);
    btnSavePreset_   = mk(0, L"BUTTON", L"Save", WS_TABSTOP, IDC_BTN_SAVE_PRESET);
    btnSaveAsPreset_ = mk(0, L"BUTTON", L"Save As...", WS_TABSTOP, IDC_BTN_SAVEAS_PRESET);
    btnDelPreset_    = mk(0, L"BUTTON", L"Delete", WS_TABSTOP, IDC_BTN_DEL_PRESET);

    lblTargetExe_     = mk(0, L"STATIC", L"Target EXE:", SS_CENTERIMAGE, 0);
    edtTargetExe_     = mk(WS_EX_CLIENTEDGE, L"EDIT", L"", ES_AUTOHSCROLL | WS_TABSTOP, IDC_EDT_TARGET_EXE);
    btnBrowseExe_     = mk(0, L"BUTTON", L"Browse...", WS_TABSTOP, IDC_BTN_BROWSE_EXE);
    lblArgs_          = mk(0, L"STATIC", L"Args:", SS_CENTERIMAGE, 0);
    edtArgs_          = mk(WS_EX_CLIENTEDGE, L"EDIT", L"", ES_AUTOHSCROLL | WS_TABSTOP, IDC_EDT_ARGS);
    lblWorkDir_       = mk(0, L"STATIC", L"Work Dir:", SS_CENTERIMAGE, 0);
    edtWorkDir_       = mk(WS_EX_CLIENTEDGE, L"EDIT", L"", ES_AUTOHSCROLL | WS_TABSTOP, IDC_EDT_WORKDIR);
    btnBrowseWorkDir_ = mk(0, L"BUTTON", L"Browse...", WS_TABSTOP, IDC_BTN_BROWSE_WORKDIR);

    lblMode_         = mk(0, L"STATIC", L"Mode:", SS_CENTERIMAGE, 0);
    cmbMode_         = mk(0, L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_VSCROLL | WS_TABSTOP, IDC_CMB_MODE);
    SendMessageW(cmbMode_, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"Whitelist (Recommended)"));
    SendMessageW(cmbMode_, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"Wildcard (*)"));

    lblWhitelist_    = mk(0, L"STATIC", L"Whitelist:", SS_CENTERIMAGE, 0);
    edtWhitelist_    = mk(WS_EX_CLIENTEDGE, L"EDIT", L"", ES_AUTOHSCROLL | WS_TABSTOP, IDC_EDT_WHITELIST);
    lblOutDir_       = mk(0, L"STATIC", L"Output Dir:", SS_CENTERIMAGE, 0);
    edtOutDir_       = mk(WS_EX_CLIENTEDGE, L"EDIT", L"", ES_AUTOHSCROLL | WS_TABSTOP, IDC_EDT_OUTDIR);
    btnBrowseOutDir_ = mk(0, L"BUTTON", L"Browse...", WS_TABSTOP, IDC_BTN_BROWSE_OUTDIR);

    lblHotkey_       = mk(0, L"STATIC", L"Hotkey:", SS_CENTERIMAGE, 0);
    cmbHotkey_       = mk(0, L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_VSCROLL | WS_TABSTOP, IDC_CMB_HOTKEY);
    for (const wchar_t* hk : { L"F12", L"F11", L"F10", L"F9", L"PrintScreen", L"Pause" }) {
        SendMessageW(cmbHotkey_, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(hk));
    }

    lblLogLevel_     = mk(0, L"STATIC", L"Log Level:", SS_CENTERIMAGE, 0);
    cmbLogLevel_     = mk(0, L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_VSCROLL | WS_TABSTOP, IDC_CMB_LOGLEVEL);
    for (const wchar_t* ll : { L"0 - Off", L"1 - Error", L"2 - Info", L"3 - Debug" }) {
        SendMessageW(cmbLogLevel_, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(ll));
    }

    lblViewer_       = mk(0, L"STATIC", L"RDC Viewer:", SS_CENTERIMAGE, 0);
    edtViewer_       = mk(WS_EX_CLIENTEDGE, L"EDIT", L"", ES_AUTOHSCROLL | WS_TABSTOP, IDC_EDT_VIEWER);
    btnBrowseViewer_ = mk(0, L"BUTTON", L"Browse...", WS_TABSTOP, IDC_BTN_BROWSE_VIEWER);

    chkForceNvidia_  = mk(0, L"BUTTON", L"Force NVIDIA High-Perf GPU (MSHybrid, auto-restore)",
                          BS_AUTOCHECKBOX | WS_TABSTOP, IDC_CHK_FORCE_NV);
    chkAutoRestore_  = mk(0, L"BUTTON", L"Auto-restore factory UMD on launcher exit",
                          BS_AUTOCHECKBOX | WS_TABSTOP, IDC_CHK_AUTO_RESTORE);
    btnLaunch_       = mk(0, L"BUTTON", L"Launch Target", WS_TABSTOP | BS_DEFPUSHBUTTON, IDC_BTN_LAUNCH);
    btnCaptureNow_   = mk(0, L"BUTTON", L"Capture Now", WS_TABSTOP, IDC_BTN_CAPTURE_NOW);
    btnAuditMods_    = mk(0, L"BUTTON", L"Audit 0-Extra-DLL", WS_TABSTOP, IDC_BTN_AUDIT_MODS);

    // Attached processes ListView
    grpProcs_ = mk(0, L"BUTTON", L"Attached Processes (Live)", BS_GROUPBOX, 0);
    lvProcs_  = mk(WS_EX_CLIENTEDGE, WC_LISTVIEWW, L"",
                   LVS_REPORT | LVS_SINGLESEL | LVS_SHOWSELALWAYS | WS_TABSTOP, IDC_LV_PROCS);
    ListView_SetExtendedListViewStyle(lvProcs_, LVS_EX_FULLROWSELECT | LVS_EX_DOUBLEBUFFER | LVS_EX_GRIDLINES);

    auto addCol = [](HWND lv, int idx, const wchar_t* title, int width) {
        LVCOLUMNW col = {};
        col.mask    = LVCF_TEXT | LVCF_WIDTH | LVCF_SUBITEM;
        col.pszText = const_cast<LPWSTR>(title);
        col.cx      = width;
        col.iSubItem= idx;
        SendMessageW(lv, LVM_INSERTCOLUMNW, static_cast<WPARAM>(idx), reinterpret_cast<LPARAM>(&col));
    };
    addCol(lvProcs_, 0, L"PID", S(72));
    addCol(lvProcs_, 1, L"Process", S(190));
    addCol(lvProcs_, 2, L"State", S(95));
    addCol(lvProcs_, 3, L"Frames", S(95));
    addCol(lvProcs_, 4, L"FPS", S(75));
    addCol(lvProcs_, 5, L"Caps", S(65));
    addCol(lvProcs_, 6, L"API", S(72));
    addCol(lvProcs_, 7, L"Last Capture", S(448));

    // Bottom left: Capture History
    grpHistory_    = mk(0, L"BUTTON", L"Session Captures (.rdc)", BS_GROUPBOX, 0);
    lvHistory_     = mk(WS_EX_CLIENTEDGE, WC_LISTVIEWW, L"",
                        LVS_REPORT | LVS_SINGLESEL | LVS_SHOWSELALWAYS | WS_TABSTOP, IDC_LV_HISTORY);
    ListView_SetExtendedListViewStyle(lvHistory_, LVS_EX_FULLROWSELECT | LVS_EX_DOUBLEBUFFER | LVS_EX_GRIDLINES);
    addCol(lvHistory_, 0, L"Time", S(74));
    addCol(lvHistory_, 1, L"Target / API", S(166));
    addCol(lvHistory_, 2, L"Frame", S(65));
    addCol(lvHistory_, 3, L"Raw", S(84));
    addCol(lvHistory_, 4, L"LZ4", S(84));
    addCol(lvHistory_, 5, L"ms", S(52));
    addCol(lvHistory_, 6, L"File", S(240));

    btnOpenFolder_ = mk(0, L"BUTTON", L"Open Folder", WS_TABSTOP, IDC_BTN_OPEN_FOLDER);
    btnVerifyRdc_  = mk(0, L"BUTTON", L"Verify (rdc_verify)", WS_TABSTOP, IDC_BTN_VERIFY_RDC);
    btnOpenViewer_ = mk(0, L"BUTTON", L"Open in Viewer", WS_TABSTOP, IDC_BTN_OPEN_VIEWER);

    // Bottom right: Live Log
    grpLog_      = mk(0, L"BUTTON", L"Live Event && Module Audit Log", BS_GROUPBOX, 0);
    edtLog_      = mk(WS_EX_CLIENTEDGE, L"EDIT", L"",
                      ES_MULTILINE | ES_AUTOVSCROLL | ES_READONLY | WS_VSCROLL | WS_TABSTOP, IDC_EDT_LOG);
    btnClearLog_ = mk(0, L"BUTTON", L"Clear Log", WS_TABSTOP, IDC_BTN_CLEAR_LOG);

    RecreateFonts();
}

void LauncherApp::LayoutControls(int clientW, int clientH) {
    const int pad     = S(10);
    const int gap     = S(8);
    const int rowH    = S(25);
    const int btnH    = S(28);
    const int innerW  = std::max(clientW - 2 * pad, S(640));

    int y = pad;

    // 1. Top Readiness Banner
    const int bannerH = S(54);
    MoveWindow(ctlBanner_, pad, y, innerW, bannerH, TRUE);
    y += bannerH + gap;

    // 2. Safety & Driver Status GroupBox
    const int safetyH = S(98);
    MoveWindow(grpSafety_, pad, y, innerW, safetyH, TRUE);
    {
        const int gx = pad + S(12);
        const int gw = innerW - S(24);
        MoveWindow(lblHealthLine1_, gx, y + S(20), gw, S(20), TRUE);
        MoveWindow(lblHealthLine2_, gx, y + S(41), gw, S(20), TRUE);

        const int by = y + S(63);
        const int bw1 = S(150), bw2 = S(150), bw3 = S(160), bw4 = S(125);
        int bx = gx;
        MoveWindow(cmbApi_, bx, by, S(100), S(100), TRUE);
        bx += S(100) + gap;
        MoveWindow(btnEnableProxy_, bx, by, bw1, btnH, TRUE);
        bx += bw1 + gap;
        MoveWindow(btnDisableProxy_, bx, by, bw2, btnH, TRUE);
        bx += bw2 + gap;
        MoveWindow(btnBootRollback_, bx, by, bw3, btnH, TRUE);
        bx += bw3 + gap;
        MoveWindow(btnRefreshHealth_, bx, by, bw4, btnH, TRUE);
    }
    y += safetyH + gap;

    // 3. Target & Capture Configuration GroupBox
    const int cfgH = S(194);
    MoveWindow(grpConfig_, pad, y, innerW, cfgH, TRUE);
    {
        const int gx  = pad + S(12);
        const int gw  = innerW - S(24);
        const int lw  = S(76);
        const int bw  = S(78);
        int ry = y + S(22);

        // Row 0: Presets
        MoveWindow(lblPreset_,       gx, ry, lw, rowH, TRUE);
        MoveWindow(cmbPreset_,       gx + lw, ry, S(260), S(200), TRUE);
        MoveWindow(btnSavePreset_,   gx + lw + S(268), ry, bw, rowH, TRUE);
        MoveWindow(btnSaveAsPreset_, gx + lw + S(268) + bw + gap, ry, S(86), rowH, TRUE);
        MoveWindow(btnDelPreset_,    gx + lw + S(268) + bw + S(86) + 2 * gap, ry, bw, rowH, TRUE);
        ry += rowH + S(6);

        // Row 1: Target EXE | Args | Work Dir
        const int seg1W = (gw * 38) / 100;
        const int seg2W = (gw * 24) / 100;
        const int seg3W = gw - seg1W - seg2W - 2 * gap;

        MoveWindow(lblTargetExe_, gx, ry, lw, rowH, TRUE);
        MoveWindow(edtTargetExe_, gx + lw, ry, seg1W - lw - bw - S(4), rowH, TRUE);
        MoveWindow(btnBrowseExe_, gx + seg1W - bw, ry, bw, rowH, TRUE);

        int x2 = gx + seg1W + gap;
        MoveWindow(lblArgs_, x2, ry, S(42), rowH, TRUE);
        MoveWindow(edtArgs_, x2 + S(42), ry, seg2W - S(42), rowH, TRUE);

        int x3 = x2 + seg2W + gap;
        MoveWindow(lblWorkDir_, x3, ry, S(64), rowH, TRUE);
        MoveWindow(edtWorkDir_, x3 + S(64), ry, seg3W - S(64) - bw - S(4), rowH, TRUE);
        MoveWindow(btnBrowseWorkDir_, x3 + seg3W - bw, ry, bw, rowH, TRUE);
        ry += rowH + S(6);

        // Row 2: Mode | Whitelist | Output Dir
        MoveWindow(lblMode_, gx, ry, lw, rowH, TRUE);
        MoveWindow(cmbMode_, gx + lw, ry, seg1W - lw, S(200), TRUE);

        MoveWindow(lblWhitelist_, x2, ry, S(68), rowH, TRUE);
        MoveWindow(edtWhitelist_, x2 + S(68), ry, seg2W - S(68), rowH, TRUE);

        MoveWindow(lblOutDir_, x3, ry, S(74), rowH, TRUE);
        MoveWindow(edtOutDir_, x3 + S(74), ry, seg3W - S(74) - bw - S(4), rowH, TRUE);
        MoveWindow(btnBrowseOutDir_, x3 + seg3W - bw, ry, bw, rowH, TRUE);
        ry += rowH + S(6);

        // Row 3: Hotkey | Log Level | Viewer
        MoveWindow(lblHotkey_, gx, ry, lw, rowH, TRUE);
        MoveWindow(cmbHotkey_, gx + lw, ry, S(140), S(200), TRUE);

        const int logX = gx + lw + S(155);
        MoveWindow(lblLogLevel_, logX, ry, S(70), rowH, TRUE);
        MoveWindow(cmbLogLevel_, logX + S(70), ry, S(115), S(200), TRUE);

        const int vwX = logX + S(200);
        const int vwW = gw - (vwX - gx);
        MoveWindow(lblViewer_, vwX, ry, S(82), rowH, TRUE);
        MoveWindow(edtViewer_, vwX + S(82), ry, vwW - S(82) - bw - S(4), rowH, TRUE);
        MoveWindow(btnBrowseViewer_, vwX + vwW - bw, ry, bw, rowH, TRUE);
        ry += rowH + S(8);

        // Row 4: Checkboxes + Main Action Buttons
        const int chkW1 = S(365);
        const int chkW2 = S(315);
        MoveWindow(chkForceNvidia_, gx, ry + S(2), chkW1, S(22), TRUE);
        MoveWindow(chkAutoRestore_, gx + chkW1 + gap, ry + S(2), chkW2, S(22), TRUE);

        const int actW1 = S(126), actW2 = S(118), actW3 = S(138);
        const int actStart = gx + gw - (actW1 + actW2 + actW3 + 2 * gap);
        MoveWindow(btnLaunch_,     actStart,                         ry - S(2), actW1, btnH, TRUE);
        MoveWindow(btnCaptureNow_, actStart + actW1 + gap,           ry - S(2), actW2, btnH, TRUE);
        MoveWindow(btnAuditMods_,  actStart + actW1 + actW2 + 2*gap, ry - S(2), actW3, btnH, TRUE);
    }
    y += cfgH + gap;

    // 4 & 5: Remaining height split between Processes ListView (42%) and Bottom Split (58%)
    const int remH = std::max(clientH - y - pad, S(220));
    const int procH = std::max((remH * 42) / 100, S(120));
    const int botH  = std::max(remH - procH - gap, S(120));

    MoveWindow(grpProcs_, pad, y, innerW, procH, TRUE);
    MoveWindow(lvProcs_, pad + S(10), y + S(20), innerW - S(20), procH - S(30), TRUE);
    y += procH + gap;

    const int leftW  = (innerW * 52) / 100;
    const int rightW = innerW - leftW - gap;

    MoveWindow(grpHistory_, pad, y, leftW, botH, TRUE);
    {
        const int hx = pad + S(10);
        const int hw = leftW - S(20);
        const int lvh = std::max(botH - S(22) - btnH - S(16), S(60));
        MoveWindow(lvHistory_, hx, y + S(20), hw, lvh, TRUE);
        const int by = y + S(26) + lvh;
        MoveWindow(btnOpenFolder_, hx, by, S(108), btnH, TRUE);
        MoveWindow(btnVerifyRdc_,  hx + S(116), by, S(140), btnH, TRUE);
        MoveWindow(btnOpenViewer_, hx + S(264), by, S(126), btnH, TRUE);
    }

    const int rx = pad + leftW + gap;
    MoveWindow(grpLog_, rx, y, rightW, botH, TRUE);
    {
        const int lx = rx + S(10);
        const int lw = rightW - S(20);
        const int edh = std::max(botH - S(22) - btnH - S(16), S(60));
        MoveWindow(edtLog_, lx, y + S(20), lw, edh, TRUE);
        MoveWindow(btnClearLog_, lx + lw - S(98), y + S(26) + edh, S(98), btnH, TRUE);
    }
}

void LauncherApp::LoadUiFromSettings() {
    SendMessageW(cmbPreset_, CB_RESETCONTENT, 0, 0);
    int activeIdx = 0;
    for (size_t i = 0; i < settings_.presets.size(); ++i) {
        SendMessageW(cmbPreset_, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(settings_.presets[i].name.c_str()));
        if (settings_.presets[i].name == settings_.activePresetName) {
            activeIdx = static_cast<int>(i);
        }
    }
    if (!settings_.presets.empty()) {
        SendMessageW(cmbPreset_, CB_SETCURSEL, static_cast<WPARAM>(activeIdx), 0);
        settings_.activePresetName = settings_.presets[static_cast<size_t>(activeIdx)].name;
    }

    const TargetPreset* p = GetActivePresetMutable();
    SendMessageW(cmbApi_, CB_SETCURSEL, p && p->api == 12 ? 1 : 0, 0);
    SetWindowTextW(edtTargetExe_, p ? p->exePath.c_str() : L"");
    SetWindowTextW(edtArgs_,      p ? p->args.c_str() : L"");
    SetWindowTextW(edtWorkDir_,   p ? p->workDir.c_str() : L"");
    SetWindowTextW(edtWhitelist_, p ? p->whitelistCsv.c_str() : L"");
    SendMessageW(cmbMode_, CB_SETCURSEL,
                 (p && p->filterMode == dcf_drv::MODE_WILDCARD) ? 1 : 0, 0);
    SendMessageW(chkForceNvidia_, BM_SETCHECK,
                 (!p || p->forceNvidiaGpuPref) ? BST_CHECKED : BST_UNCHECKED, 0);

    SetWindowTextW(edtOutDir_, settings_.captureDir.c_str());
    SetWindowTextW(edtViewer_, settings_.viewerExePath.c_str());
    SendMessageW(cmbHotkey_, CB_SETCURSEL, HotkeyVkToIndex(settings_.hotkeyVk), 0);
    SendMessageW(cmbLogLevel_, CB_SETCURSEL, std::clamp(settings_.logLevel, 0, 3), 0);
    SendMessageW(chkAutoRestore_, BM_SETCHECK,
                 settings_.autoRestoreOnExit ? BST_CHECKED : BST_UNCHECKED, 0);
}

void LauncherApp::SyncSettingsFromUi() {
    settings_.captureDir        = GetWindowTextStr(edtOutDir_);
    settings_.viewerExePath     = GetWindowTextStr(edtViewer_);
    settings_.hotkeyVk          = HotkeyIndexToVk(static_cast<int>(SendMessageW(cmbHotkey_, CB_GETCURSEL, 0, 0)));
    settings_.logLevel          = std::clamp(static_cast<int>(SendMessageW(cmbLogLevel_, CB_GETCURSEL, 0, 0)), 0, 3);
    settings_.autoRestoreOnExit = (SendMessageW(chkAutoRestore_, BM_GETCHECK, 0, 0) == BST_CHECKED);

    if (TargetPreset* p = GetActivePresetMutable()) {
        p->api                = SendMessageW(cmbApi_, CB_GETCURSEL, 0, 0) == 1 ? 12 : 11;
        p->exePath            = GetWindowTextStr(edtTargetExe_);
        p->args               = GetWindowTextStr(edtArgs_);
        p->workDir            = GetWindowTextStr(edtWorkDir_);
        p->whitelistCsv       = GetWindowTextStr(edtWhitelist_);
        p->filterMode         = (SendMessageW(cmbMode_, CB_GETCURSEL, 0, 0) == 1)
                                    ? dcf_drv::MODE_WILDCARD
                                    : dcf_drv::MODE_WHITELIST;
        p->forceNvidiaGpuPref = (SendMessageW(chkForceNvidia_, BM_GETCHECK, 0, 0) == BST_CHECKED);
    }

    host_.ApplySettings(settings_, GetActivePresetMutable());
}

TargetPreset* LauncherApp::GetActivePresetMutable() {
    for (auto& p : settings_.presets) {
        if (p.name == settings_.activePresetName) return &p;
    }
    return settings_.presets.empty() ? nullptr : &settings_.presets.front();
}

LONG LauncherApp::SelectedApi() {
    const auto* preset = GetActivePresetMutable();
    return preset ? preset->api : 11;
}

void LauncherApp::RefreshHealth(bool queryBootTask) {
    health_ = QuerySystemHealth(repoRoot_, queryBootTask, &health_);
    UpdateHealthUi();
    UpdateReadinessBanner();
}

void LauncherApp::UpdateHealthUi() {
    std::wostringstream l1;
    l1 << L"iGPU: " << (health_.hasActiveIgpu ? (L"OK (" + health_.igpuName + L")") : L"NONE (Single-GPU Guard!)")
       << L"   |   dGPU: " << (health_.hasNvidiaDgpu ? (L"OK (" + health_.dgpuName + L")") : L"Not Detected")
       << L"   |   Ring Sink: " << (host_.IsRingSinkRunning() ? L"Active (32 MiB)" : L"Stopped");

    std::wostringstream l2;
    l2 << L"D3D11 [2]: " << (health_.slot2IsProxy ? L"ON" : L"OFF")
       << L"   |   D3D12 [3]: " << (health_.slot3IsProxy ? L"ON" : L"OFF")
       << L"   |   Backup: " << (!health_.backupExists ? L"Missing" : health_.driverVersionMatches ? L"OK" : L"Driver changed")
       << L"   |   Boot Rollback: " << health_.bootRollbackState;

    SetWindowTextW(lblHealthLine1_, l1.str().c_str());
    SetWindowTextW(lblHealthLine2_, l2.str().c_str());

    SetBusyState(busyTask_);
}

void LauncherApp::UpdateReadinessBanner() {
    ReadinessStatus next = ControlHost::EvaluateReadiness(
        health_, host_.IsRingSinkRunning(), procs_, settings_.hotkeyVk, SelectedApi());
    if (next.level != readiness_.level ||
        next.headline != readiness_.headline ||
        next.detail != readiness_.detail) {
        readiness_ = std::move(next);
        InvalidateRect(ctlBanner_, nullptr, FALSE);
    }
}

void LauncherApp::DrawBanner(const DRAWITEMSTRUCT* dis) {
    if (!dis) return;
    HDC hdc = dis->hDC;
    RECT rc = dis->rcItem;

    COLORREF bg = RGB(176, 42, 55); // NotReady Red
    switch (readiness_.level) {
        case ReadinessLevel::Ready:     bg = RGB(25, 135, 84);  break;
        case ReadinessLevel::Waiting:   bg = RGB(184, 110, 0);  break;
        case ReadinessLevel::Capturing: bg = RGB(11, 94, 215);  break;
        case ReadinessLevel::Error:     bg = RGB(176, 42, 55);  break;
        case ReadinessLevel::NotReady:  bg = RGB(176, 42, 55);  break;
    }

    HBRUSH br = CreateSolidBrush(bg);
    FillRect(hdc, &rc, br);
    DeleteObject(br);

    SetBkMode(hdc, TRANSPARENT);
    SetTextColor(hdc, RGB(255, 255, 255));

    RECT titleRc = rc;
    titleRc.left   += S(14);
    titleRc.right  -= S(14);
    titleRc.top    += S(6);
    titleRc.bottom  = titleRc.top + S(24);
    HGDIOBJ oldFont = SelectObject(hdc, fontBannerTitle_ ? fontBannerTitle_ : fontUi_);
    DrawTextW(hdc, readiness_.headline.c_str(), -1, &titleRc, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);

    RECT subRc = rc;
    subRc.left   += S(14);
    subRc.right  -= S(14);
    subRc.top     = titleRc.bottom;
    subRc.bottom -= S(4);
    SelectObject(hdc, fontUi_);
    DrawTextW(hdc, readiness_.detail.c_str(), -1, &subRc, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);

    SelectObject(hdc, oldFont);
}

void LauncherApp::RefreshProcessList() {
    procs_ = host_.PollProcesses();

    // Remember currently selected PID
    DWORD selectedPid = 0;
    int selIdx = ListView_GetNextItem(lvProcs_, -1, LVNI_SELECTED);
    if (selIdx >= 0) {
        wchar_t pidBuf[32] = {};
        LVITEMW get = {};
        get.iSubItem   = 0;
        get.pszText    = pidBuf;
        get.cchTextMax = _countof(pidBuf);
        SendMessageW(lvProcs_, LVM_GETITEMTEXTW, static_cast<WPARAM>(selIdx), reinterpret_cast<LPARAM>(&get));
        selectedPid = static_cast<DWORD>(_wtoi(pidBuf));
    }

    const int curRows = ListView_GetItemCount(lvProcs_);
    const int newRows = static_cast<int>(procs_.size());
    while (ListView_GetItemCount(lvProcs_) > newRows) {
        ListView_DeleteItem(lvProcs_, ListView_GetItemCount(lvProcs_) - 1);
    }
    for (int i = curRows; i < newRows; ++i) {
        LVITEMW ins = {};
        ins.mask  = LVIF_TEXT;
        ins.iItem = i;
        ins.pszText = const_cast<LPWSTR>(L"");
        SendMessageW(lvProcs_, LVM_INSERTITEMW, 0, reinterpret_cast<LPARAM>(&ins));
    }

    int newSel = -1;
    for (int i = 0; i < newRows; ++i) {
        const auto& p = procs_[static_cast<size_t>(i)];
        wchar_t fpsBuf[32] = {};
        _snwprintf_s(fpsBuf, _countof(fpsBuf), _TRUNCATE, L"%.1f", p.fps);

        SetListViewSubItemIfChanged(lvProcs_, i, 0, std::to_wstring(p.pid));
        SetListViewSubItemIfChanged(lvProcs_, i, 1, p.exeName);
        SetListViewSubItemIfChanged(lvProcs_, i, 2, StateToDisplay(p.state));
        SetListViewSubItemIfChanged(lvProcs_, i, 3, std::to_wstring(p.frameCount));
        SetListViewSubItemIfChanged(lvProcs_, i, 4, fpsBuf);
        SetListViewSubItemIfChanged(lvProcs_, i, 5, std::to_wstring(p.captureCount));
        SetListViewSubItemIfChanged(lvProcs_, i, 6, ApiName(p.api));
        SetListViewSubItemIfChanged(lvProcs_, i, 7, p.lastCapturePath);

        if (selectedPid != 0 && p.pid == selectedPid) {
            newSel = i;
        }
    }

    if (newSel >= 0) {
        ListView_SetItemState(lvProcs_, newSel, LVIS_SELECTED | LVIS_FOCUSED, LVIS_SELECTED | LVIS_FOCUSED);
    } else if (newRows == 1 && selIdx < 0) {
        ListView_SetItemState(lvProcs_, 0, LVIS_SELECTED | LVIS_FOCUSED, LVIS_SELECTED | LVIS_FOCUSED);
    }

    UpdateReadinessBanner();
}

void LauncherApp::AppendLog(const std::wstring& line) {
    SYSTEMTIME st = {};
    GetLocalTime(&st);
    wchar_t prefix[32] = {};
    _snwprintf_s(prefix, _countof(prefix), _TRUNCATE, L"[%02u:%02u:%02u] ",
                 st.wHour, st.wMinute, st.wSecond);
    std::wstring entry = std::wstring(prefix) + line + L"\r\n";

    int len = GetWindowTextLengthW(edtLog_);
    if (len > 48000) {
        SetWindowTextW(edtLog_, L"");
        len = 0;
    }
    SendMessageW(edtLog_, EM_SETSEL, static_cast<WPARAM>(len), static_cast<LPARAM>(len));
    SendMessageW(edtLog_, EM_REPLACESEL, FALSE, reinterpret_cast<LPARAM>(entry.c_str()));
    SendMessageW(edtLog_, EM_SCROLLCARET, 0, 0);
}

void LauncherApp::PostLogFromWorker(const std::wstring& line) {
    if (hwnd_ && IsWindow(hwnd_)) {
        auto* msg = new std::wstring(line);
        if (!PostMessageW(hwnd_, WM_APP_LOG, 0, reinterpret_cast<LPARAM>(msg))) {
            delete msg;
        }
    }
}

void LauncherApp::OnPresetSelected() {
    int sel = static_cast<int>(SendMessageW(cmbPreset_, CB_GETCURSEL, 0, 0));
    if (sel < 0 || static_cast<size_t>(sel) >= settings_.presets.size()) return;
    SyncSettingsFromUi();
    settings_.activePresetName = settings_.presets[static_cast<size_t>(sel)].name;
    LoadUiFromSettings();
    host_.ApplySettings(settings_, GetActivePresetMutable());
    UpdateHealthUi();
    UpdateReadinessBanner();
    AppendLog(L"Switched preset to '" + settings_.activePresetName + L"'.");
}

void LauncherApp::OnSavePreset() {
    SyncSettingsFromUi();
    if (SaveSettings(iniPath_, settings_)) {
        AppendLog(L"Saved presets and settings to " + iniPath_);
    } else {
        AppendLog(L"[ERROR] Failed to write " + iniPath_);
    }
}

void LauncherApp::OnSavePresetAs() {
    SyncSettingsFromUi();
    std::wstring name = settings_.activePresetName;
    if (!PromptPresetNameModal(hwnd_, hInst_, fontUi_, name)) return;

    TargetPreset* cur = GetActivePresetMutable();
    TargetPreset copy = cur ? *cur : TargetPreset{};
    copy.name = name;

    bool replaced = false;
    for (auto& p : settings_.presets) {
        if (_wcsicmp(p.name.c_str(), name.c_str()) == 0) {
            p = copy;
            replaced = true;
            break;
        }
    }
    if (!replaced) {
        settings_.presets.push_back(std::move(copy));
    }
    settings_.activePresetName = name;
    LoadUiFromSettings();
    SaveSettings(iniPath_, settings_);
    AppendLog(L"Saved preset '" + name + L"'.");
}

void LauncherApp::OnDeletePreset() {
    if (settings_.presets.size() <= 1) {
        AppendLog(L"Cannot delete the last remaining preset.");
        return;
    }
    for (auto it = settings_.presets.begin(); it != settings_.presets.end(); ++it) {
        if (it->name == settings_.activePresetName) {
            std::wstring deleted = it->name;
            settings_.presets.erase(it);
            settings_.activePresetName = settings_.presets.front().name;
            LoadUiFromSettings();
            SyncSettingsFromUi();
            SaveSettings(iniPath_, settings_);
            AppendLog(L"Deleted preset '" + deleted + L"'.");
            return;
        }
    }
}

void LauncherApp::OnBrowseTargetExe() {
    std::wstring path;
    if (!BrowseOpenFile(hwnd_, L"Executable Files (*.exe)\0*.exe\0All Files (*.*)\0*.*\0",
                        L"Select Target Application", path)) {
        return;
    }
    SetWindowTextW(edtTargetExe_, path.c_str());

    size_t slash = path.find_last_of(L"\\/");
    if (slash != std::wstring::npos) {
        SetWindowTextW(edtWorkDir_, path.substr(0, slash).c_str());
    }
    std::wstring base = ExtractExeBasenameLower(path);
    if (!base.empty()) {
        SetWindowTextW(edtWhitelist_, base.c_str());
    }
    SyncSettingsFromUi();
}

void LauncherApp::OnBrowseWorkDir() {
    std::wstring dir;
    if (BrowseFolder(hwnd_, L"Select Working Directory", dir)) {
        SetWindowTextW(edtWorkDir_, dir.c_str());
        SyncSettingsFromUi();
    }
}

void LauncherApp::OnBrowseOutputDir() {
    std::wstring dir;
    if (BrowseFolder(hwnd_, L"Select .rdc Capture Output Directory", dir)) {
        SetWindowTextW(edtOutDir_, dir.c_str());
        SyncSettingsFromUi();
    }
}

void LauncherApp::OnBrowseViewerExe() {
    std::wstring path;
    if (BrowseOpenFile(hwnd_, L"Viewer Executables (*.exe)\0*.exe\0All Files (*.*)\0*.*\0",
                        L"Select RenderDoc GUI Executable (qrenderdoc.exe)", path)) {
        SetWindowTextW(edtViewer_, path.c_str());
        SyncSettingsFromUi();
    }
}

void LauncherApp::SetBusyState(bool busy) {
    busyTask_ = busy;
    const bool enabled = health_.IsProxy(SelectedApi());
    EnableWindow(cmbApi_, !busy);
    EnableWindow(cmbPreset_, !busy);
    EnableWindow(btnDelPreset_, !busy);
    EnableWindow(btnSaveAsPreset_, !busy);
    EnableWindow(btnEnableProxy_,  !busy && !enabled && health_.proxyDllExists);
    EnableWindow(btnDisableProxy_, !busy && enabled && health_.backupExists);
    EnableWindow(btnBootRollback_, !busy);
    EnableWindow(btnLaunch_,       !busy);
    EnableWindow(btnVerifyRdc_,    !busy);
}

bool LauncherApp::StartBgTask(BgTaskKind kind, const std::wstring& param, LONG verifyApi) {
    if (busyTask_) {
        AppendLog(L"Another background task is currently running...");
        return false;
    }
    if (hWorkerThread_) {
        WaitForSingleObject(hWorkerThread_, 2000);
        CloseHandle(hWorkerThread_);
        hWorkerThread_ = nullptr;
    }

    const std::wstring viewerPath = GetWindowTextStr(edtViewer_);
    auto* args = new BgTaskArgs{ hwnd_, static_cast<int>(kind), repoRoot_, param,
                                 ResolveRenderDocBinDir(viewerPath), verifyApi ? verifyApi : SelectedApi() };
    SetBusyState(true);
    hWorkerThread_ = CreateThread(nullptr, 0, BgWorkerProc, args, 0, nullptr);
    if (!hWorkerThread_) {
        delete args;
        SetBusyState(false);
        return false;
    }
    return true;
}

DWORD WINAPI LauncherApp::BgWorkerProc(LPVOID param) {
    std::unique_ptr<BgTaskArgs> args(static_cast<BgTaskArgs*>(param));
    auto logFn = [&](const std::wstring& line) {
        if (args->hwnd && IsWindow(args->hwnd)) {
            auto* s = new std::wstring(line);
            if (!PostMessageW(args->hwnd, WM_APP_LOG, 0, reinterpret_cast<LPARAM>(s))) {
                delete s;
            }
        }
    };

    int rc = 0;
    const BgTaskKind kind = static_cast<BgTaskKind>(args->kind);
    const std::wstring apiArgs = std::wstring(L"-Api ") + ApiName(args->api);
    const std::wstring proxyArgs = apiArgs + L" -ProxyDllPath \"" + BinaryDirectory() + L"\\nvldumdx.dll\"";
    if (kind == BgTaskKind::EnableProxy || kind == BgTaskKind::LaunchTargetAfterEnable) {
        rc = RunPowerShellScript(args->repoRoot + L"\\scripts\\enable_proxy.ps1", proxyArgs, logFn);
    } else if (kind == BgTaskKind::DisableProxy) {
        rc = RunPowerShellScript(args->repoRoot + L"\\scripts\\disable_proxy.ps1", apiArgs, logFn);
    } else if (kind == BgTaskKind::InstallBootRollback) {
        rc = RunPowerShellScript(args->repoRoot + L"\\scripts\\install_boot_rollback.ps1", L"", logFn);
    } else if (kind == BgTaskKind::VerifyRdc) {
        std::wstring rdcVerify = BinaryDirectory() + L"\\rdc_verify.exe";
        if (GetFileAttributesW(rdcVerify.c_str()) == INVALID_FILE_ATTRIBUTES) {
            logFn(L"[WARN] rdc_verify.exe not found (optional target; configure CMake with -DRENDERDOC_REPLAY_DIR=<RenderDocDir> to build it).");
            rc = 2;
        } else {
            std::wstring pngOut = args->param;
            size_t dot = pngOut.find_last_of(L'.');
            if (dot != std::wstring::npos) pngOut.replace(dot, std::wstring::npos, L".png");
            else pngOut += L".png";
            std::wstring cmdArgs = L"\"" + args->param + L"\" --expect-api " +
                                   ApiName(args->api) + L" --validate --save-png \"" + pngOut + L"\"";
            rc = RunProcessCaptureOutput(rdcVerify, cmdArgs, args->extraDir, logFn);
        }
    }

    if (args->hwnd && IsWindow(args->hwnd)) {
        auto* done = new TaskDoneMsg{ args->kind, rc };
        if (!PostMessageW(args->hwnd, WM_APP_TASK_DONE, 0, reinterpret_cast<LPARAM>(done))) {
            delete done;
        }
    }
    return 0;
}

void LauncherApp::OnEnableProxy(bool launchAfter) {
    RefreshHealth(false);
    if (!health_.proxyDllExists) {
        AppendLog(L"[ERROR] Missing " + health_.expectedProxyDllPath);
        return;
    }
    if (!health_.hasActiveIgpu) {
        AppendLog(L"[BLOCKED] No active non-NVIDIA iGPU detected; refusing to enable unsigned UMD proxy.");
        return;
    }
    SyncSettingsFromUi();
    AppendLog(std::wstring(L"Enabling ") + ApiName(SelectedApi()) + L" proxy " + health_.expectedProxyDllPath);
    StartBgTask(launchAfter ? BgTaskKind::LaunchTargetAfterEnable : BgTaskKind::EnableProxy);
}

void LauncherApp::OnDisableProxy() {
    AppendLog(std::wstring(L"Restoring factory driver for ") + ApiName(SelectedApi()));
    StartBgTask(BgTaskKind::DisableProxy);
}

void LauncherApp::OnInstallBootRollback() {
    AppendLog(L"Installing SYSTEM boot-time failsafe rollback task (DCF_BootRestoreUMD)...");
    StartBgTask(BgTaskKind::InstallBootRollback);
}

void LauncherApp::LaunchTargetProcessNow() {
    TargetPreset* p = GetActivePresetMutable();
    if (!p || p->exePath.empty()) {
        AppendLog(L"[ERROR] Target EXE path is empty.");
        return;
    }
    if (GetFileAttributesW(p->exePath.c_str()) == INVALID_FILE_ATTRIBUTES) {
        AppendLog(L"[ERROR] Target EXE not found: " + p->exePath);
        return;
    }

    if (p->forceNvidiaGpuPref && health_.hasActiveIgpu && health_.hasNvidiaDgpu) {
        if (gpuGuard_.ApplyHighPerformanceGpu(p->exePath)) {
            AppendLog(L"Applied temporary MSHybrid High-Performance NVIDIA preference for " +
                      ExtractExeBasenameLower(p->exePath));
        }
    }

    std::wstring workDir = p->workDir;
    if (workDir.empty()) {
        size_t slash = p->exePath.find_last_of(L"\\/");
        if (slash != std::wstring::npos) workDir = p->exePath.substr(0, slash);
    }

    std::wstring cmdLine = L"\"" + p->exePath + L"\"";
    if (!p->args.empty()) {
        cmdLine += L" " + p->args;
    }

    STARTUPINFOW si = {};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi = {};
    if (CreateProcessW(nullptr, cmdLine.data(), nullptr, nullptr, FALSE, 0, nullptr,
                       workDir.empty() ? nullptr : workDir.c_str(), &si, &pi)) {
        AppendLog(L"Launched target PID " + std::to_wstring(pi.dwProcessId) + L": " + p->exePath);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
    } else {
        AppendLog(L"[ERROR] CreateProcessW failed (err=" + std::to_wstring(GetLastError()) + L")");
    }
}

void LauncherApp::OnLaunchTarget() {
    SyncSettingsFromUi();
    SaveSettings(iniPath_, settings_);
    RefreshHealth(false);

    if (!health_.IsProxy(SelectedApi())) {
        AppendLog(std::wstring(L"Enabling proxy before launch for ") + ApiName(SelectedApi()));
        OnEnableProxy(true);
        return;
    }
    LaunchTargetProcessNow();
}

void LauncherApp::OnCaptureNow() {
    int sel = ListView_GetNextItem(lvProcs_, -1, LVNI_SELECTED);
    if (sel >= 0 && static_cast<size_t>(sel) < procs_.size()) {
        DWORD pid = procs_[static_cast<size_t>(sel)].pid;
        if (host_.TriggerCapturePid(pid)) {
            AppendLog(L"Triggered capture for PID " + std::to_wstring(pid));
        } else {
            AppendLog(L"[ERROR] Target exited or is presenting with another API. Check the API selector.");
        }
        return;
    }
    if (host_.TriggerCaptureAll()) {
        AppendLog(std::wstring(L"Triggered capture for all attached ") + ApiName(SelectedApi()) + L" processes.");
    } else {
        AppendLog(L"No attached process is presenting with the selected API.");
    }
}

void LauncherApp::OnAuditModules() {
    if (procs_.empty()) {
        AppendLog(L"No attached process selected to audit.");
        return;
    }
    int sel = ListView_GetNextItem(lvProcs_, -1, LVNI_SELECTED);
    size_t idx = (sel >= 0 && static_cast<size_t>(sel) < procs_.size()) ? static_cast<size_t>(sel) : 0;
    const DWORD pid = procs_[idx].pid;

    ModuleAuditResult res = AuditProcessModules(pid, repoRoot_, health_.expectedProxyDllPath);
    AppendLog(L"[Audit] " + res.summary);
    for (const auto& p : res.nvldumdxPaths) AppendLog(L"  nvldumdx : " + p);
    for (const auto& p : res.nvwgf2umxPaths) AppendLog(L"  nvwgf2umx: " + p);
    for (const auto& p : res.extraRepoDlls)  AppendLog(L"  [EXTRA!] : " + p);
}

void LauncherApp::OnOpenCaptureFolder() {
    std::wstring dir = GetWindowTextStr(edtOutDir_);
    if (dir.empty()) dir = settings_.captureDir;
    ShellExecuteW(hwnd_, L"open", dir.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
}

void LauncherApp::OnVerifySelectedRdc() {
    int sel = ListView_GetNextItem(lvHistory_, -1, LVNI_SELECTED);
    if (sel < 0 || static_cast<size_t>(sel) >= history_.size()) {
        AppendLog(L"Select a capture entry from Session Captures first.");
        return;
    }
    const std::wstring& path = history_[static_cast<size_t>(sel)].filePath;
    if (health_.slot2IsProxy || health_.slot3IsProxy) {
        AppendLog(L"[WARN] A driver proxy is enabled. Restore active proxies for a factory-driver replay test.");
    }
    AppendLog(L"Running rdc_verify.exe --validate on " + path + L" ...");
    StartBgTask(BgTaskKind::VerifyRdc, path, history_[static_cast<size_t>(sel)].api);
}

void LauncherApp::OnOpenInViewer() {
    int sel = ListView_GetNextItem(lvHistory_, -1, LVNI_SELECTED);
    if (sel < 0 || static_cast<size_t>(sel) >= history_.size()) {
        AppendLog(L"Select a capture entry from Session Captures first.");
        return;
    }
    const std::wstring& rdcPath = history_[static_cast<size_t>(sel)].filePath;
    const std::wstring viewer   = GetWindowTextStr(edtViewer_);
    if (!viewer.empty() && GetFileAttributesW(viewer.c_str()) != INVALID_FILE_ATTRIBUTES) {
        std::wstring args = L"\"" + rdcPath + L"\"";
        ShellExecuteW(hwnd_, L"open", viewer.c_str(), args.c_str(), nullptr, SW_SHOWNORMAL);
    } else {
        ShellExecuteW(hwnd_, L"open", rdcPath.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    }
}

void LauncherApp::PerformExitSafetyCleanup(bool isWindowsShutdown) {
    if (cleanupDone_) return;
    cleanupDone_ = true;

    KillTimer(hwnd_, kTimerFastPollId);
    KillTimer(hwnd_, kTimerHealthPollId);

    if (hWorkerThread_) {
        WaitForSingleObject(hWorkerThread_, 15000);
        CloseHandle(hWorkerThread_);
        hWorkerThread_ = nullptr;
    }

    SyncSettingsFromUi();
    SaveSettings(iniPath_, settings_);

    if (settings_.autoRestoreOnExit) {
        SystemHealthStatus cur = QuerySystemHealth(repoRoot_, false, &health_);
        if (cur.slot2IsProxy || cur.slot3IsProxy) {
            if (isWindowsShutdown) {
                std::wstring msg;
                EmergencyRestoreRegistryNative(repoRoot_, msg);
            } else {
                const std::wstring restoreApi = cur.slot2IsProxy && cur.slot3IsProxy ? L"-Api All" :
                                                cur.slot3IsProxy ? L"-Api D3D12" : L"-Api D3D11";
                int rc = RunPowerShellScript(repoRoot_ + L"\\scripts\\disable_proxy.ps1", restoreApi, {});
                if (rc != 0) {
                    std::wstring msg;
                    EmergencyRestoreRegistryNative(repoRoot_, msg);
                }
            }
        }
    }

    gpuGuard_.RestoreAll();
    host_.Stop();
}

LRESULT LauncherApp::HandleMessage(UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
        case WM_CREATE: {
            CreateControls();
            LoadUiFromSettings();

            auto captureCb = [hwnd = hwnd_](const dcf_ctl::CaptureCompletedEvent& ev) {
                if (hwnd && IsWindow(hwnd)) {
                    auto* copy = new dcf_ctl::CaptureCompletedEvent(ev);
                    if (!PostMessageW(hwnd, WM_APP_CAPTURE_EVENT, 0, reinterpret_cast<LPARAM>(copy))) {
                        delete copy;
                    }
                }
            };
            if (!host_.Start(settings_, GetActivePresetMutable(), captureCb)) {
                AppendLog(L"[ERROR] Failed to initialize Local\\DcfSharedCtl_v2 or 32 MiB Ring Sink!");
            } else {
                AppendLog(L"Hosted control plane (Local\\DcfSharedCtl_v2) + 32 MiB Ring Sink (Local\\DcfDataRing_v2).");
            }

            RefreshHealth(true);
            SetTimer(hwnd_, kTimerFastPollId, 250, nullptr);
            SetTimer(hwnd_, kTimerHealthPollId, 2000, nullptr);
            return 0;
        }

        case WM_GETMINMAXINFO: {
            auto* mmi = reinterpret_cast<MINMAXINFO*>(lp);
            if (mmi) {
                mmi->ptMinTrackSize.x = S(1000);
                mmi->ptMinTrackSize.y = S(700);
            }
            return 0;
        }

        case WM_SIZE:
            if (wp != SIZE_MINIMIZED) {
                LayoutControls(LOWORD(lp), HIWORD(lp));
            }
            return 0;

        case WM_DPICHANGED: {
            dpi_ = HIWORD(wp);
            RecreateFonts();
            const auto* suggested = reinterpret_cast<const RECT*>(lp);
            SetWindowPos(hwnd_, nullptr,
                         suggested->left, suggested->top,
                         suggested->right - suggested->left,
                         suggested->bottom - suggested->top,
                         SWP_NOZORDER | SWP_NOACTIVATE);
            return 0;
        }

        case WM_DRAWITEM: {
            const auto* dis = reinterpret_cast<const DRAWITEMSTRUCT*>(lp);
            if (dis && dis->CtlID == IDC_BANNER) {
                DrawBanner(dis);
                return TRUE;
            }
            break;
        }

        case WM_TIMER:
            if (wp == kTimerFastPollId) {
                if (host_.PollHotkey()) {
                    AppendLog(std::wstring(L"[Hotkey] ") + ApiName(SelectedApi()) + L" capture triggered (" + HotkeyVkToName(settings_.hotkeyVk) + L").");
                }
                RefreshProcessList();
            } else if (wp == kTimerHealthPollId) {
                RefreshHealth(false);
            }
            return 0;

        case WM_APP_LOG: {
            std::unique_ptr<std::wstring> line(reinterpret_cast<std::wstring*>(lp));
            if (line) AppendLog(*line);
            return 0;
        }

        case WM_APP_TASK_DONE: {
            std::unique_ptr<TaskDoneMsg> info(reinterpret_cast<TaskDoneMsg*>(lp));
            if (hWorkerThread_) {
                CloseHandle(hWorkerThread_);
                hWorkerThread_ = nullptr;
            }
            const BgTaskKind kind = info ? static_cast<BgTaskKind>(info->kind) : BgTaskKind::None;
            const int rc = info ? info->exitCode : -1;

            SetBusyState(false);
            RefreshHealth(kind == BgTaskKind::InstallBootRollback);
            if (closeWhenReady_) {
                PostMessageW(hwnd_, WM_CLOSE, 0, 0);
                return 0;
            }

            if (kind == BgTaskKind::EnableProxy) {
                AppendLog(rc == 0 ? L"Selected UMD proxy enabled." : L"[ERROR] enable_proxy.ps1 failed.");
            } else if (kind == BgTaskKind::DisableProxy) {
                AppendLog(rc == 0 ? L"Selected API restored to the factory driver." : L"[ERROR] disable_proxy.ps1 failed.");
            } else if (kind == BgTaskKind::InstallBootRollback) {
                AppendLog(rc == 0 ? L"Boot rollback scheduled task installed." : L"[ERROR] install_boot_rollback.ps1 failed.");
            } else if (kind == BgTaskKind::LaunchTargetAfterEnable) {
                if (rc == 0 && health_.IsProxy(SelectedApi())) {
                    LaunchTargetProcessNow();
                } else {
                    AppendLog(L"[ERROR] Could not enable the selected proxy. Target launch aborted.");
                }
            } else if (kind == BgTaskKind::VerifyRdc) {
                AppendLog(rc == 0 ? L"[OK] RenderDoc rdc_verify --validate PASSED!"
                                  : L"[FAIL] RenderDoc rdc_verify exited with code " + std::to_wstring(rc));
            }
            return 0;
        }

        case WM_APP_CAPTURE_EVENT: {
            std::unique_ptr<dcf_ctl::CaptureCompletedEvent> ev(
                reinterpret_cast<dcf_ctl::CaptureCompletedEvent*>(lp));
            if (!ev) return 0;

            if (ev->success) {
                SYSTEMTIME st = {};
                GetLocalTime(&st);
                wchar_t tbuf[16] = {};
                _snwprintf_s(tbuf, _countof(tbuf), _TRUNCATE, L"%02u:%02u:%02u",
                             st.wHour, st.wMinute, st.wSecond);

                CaptureHistoryRow row;
                row.timeStr     = tbuf;
                row.api         = static_cast<LONG>(ev->api);
                row.exeName     = ev->exeName + L" / " + ApiName(row.api);
                row.frameNumber = ev->frameNumber;
                row.rawBytes    = ev->rawBytes;
                row.lz4Bytes    = ev->lz4Bytes;
                row.elapsedMs   = ev->elapsedMs;
                row.filePath    = ev->filePath;
                history_.insert(history_.begin(), row);

                LVITEMW ins = {};
                ins.mask    = LVIF_TEXT;
                ins.iItem   = 0;
                ins.pszText = const_cast<LPWSTR>(row.timeStr.c_str());
                SendMessageW(lvHistory_, LVM_INSERTITEMW, 0, reinterpret_cast<LPARAM>(&ins));
                SetListViewSubItemIfChanged(lvHistory_, 0, 1, row.exeName);
                SetListViewSubItemIfChanged(lvHistory_, 0, 2, std::to_wstring(row.frameNumber));
                SetListViewSubItemIfChanged(lvHistory_, 0, 3, FormatBytesHuman(row.rawBytes));
                SetListViewSubItemIfChanged(lvHistory_, 0, 4, FormatBytesHuman(row.lz4Bytes));
                SetListViewSubItemIfChanged(lvHistory_, 0, 5, std::to_wstring(row.elapsedMs));
                SetListViewSubItemIfChanged(lvHistory_, 0, 6, row.filePath);
                ListView_SetItemState(lvHistory_, 0, LVIS_SELECTED | LVIS_FOCUSED, LVIS_SELECTED | LVIS_FOCUSED);

                AppendLog(L"[Sink] Saved frame #" + std::to_wstring(ev->frameNumber) + L" (" +
                          FormatBytesHuman(ev->rawBytes) + L" -> " + FormatBytesHuman(ev->lz4Bytes) +
                          L" in " + std::to_wstring(ev->elapsedMs) + L" ms): " + ev->filePath);
            } else {
                AppendLog(L"[Sink ERROR] " + ev->exeName + L" (pid=" + std::to_wstring(ev->pid) +
                          L"): " + ev->message);
            }
            return 0;
        }

        case WM_COMMAND: {
            const int id   = LOWORD(wp);
            const int code = HIWORD(wp);

            if (id == IDC_CMB_PRESET && code == CBN_SELCHANGE) {
                OnPresetSelected();
                return 0;
            }
            if ((id == IDC_CMB_API || id == IDC_CMB_MODE || id == IDC_CMB_HOTKEY || id == IDC_CMB_LOGLEVEL) &&
                code == CBN_SELCHANGE) {
                SyncSettingsFromUi();
                UpdateHealthUi();
                UpdateReadinessBanner();
                return 0;
            }
            if ((id == IDC_EDT_WHITELIST || id == IDC_EDT_OUTDIR) && code == EN_KILLFOCUS) {
                SyncSettingsFromUi();
                return 0;
            }

            switch (id) {
                case IDC_BTN_ENABLE_PROXY:   OnEnableProxy(false); break;
                case IDC_BTN_DISABLE_PROXY:  OnDisableProxy(); break;
                case IDC_BTN_BOOT_ROLLBACK:  OnInstallBootRollback(); break;
                case IDC_BTN_REFRESH_HEALTH: RefreshHealth(true); AppendLog(L"Refreshed system & registry health."); break;
                case IDC_BTN_SAVE_PRESET:    OnSavePreset(); break;
                case IDC_BTN_SAVEAS_PRESET:  OnSavePresetAs(); break;
                case IDC_BTN_DEL_PRESET:     OnDeletePreset(); break;
                case IDC_BTN_BROWSE_EXE:     OnBrowseTargetExe(); break;
                case IDC_BTN_BROWSE_WORKDIR: OnBrowseWorkDir(); break;
                case IDC_BTN_BROWSE_OUTDIR:  OnBrowseOutputDir(); break;
                case IDC_BTN_BROWSE_VIEWER:  OnBrowseViewerExe(); break;
                case IDC_CHK_FORCE_NV:
                case IDC_CHK_AUTO_RESTORE:   SyncSettingsFromUi(); break;
                case IDC_BTN_LAUNCH:         OnLaunchTarget(); break;
                case IDC_BTN_CAPTURE_NOW:    OnCaptureNow(); break;
                case IDC_BTN_AUDIT_MODS:     OnAuditModules(); break;
                case IDC_BTN_OPEN_FOLDER:    OnOpenCaptureFolder(); break;
                case IDC_BTN_VERIFY_RDC:     OnVerifySelectedRdc(); break;
                case IDC_BTN_OPEN_VIEWER:    OnOpenInViewer(); break;
                case IDC_BTN_CLEAR_LOG:      SetWindowTextW(edtLog_, L""); break;
                default: break;
            }
            return 0;
        }

        case WM_QUERYENDSESSION:
            return TRUE;

        case WM_ENDSESSION:
            if (wp != FALSE) {
                PerformExitSafetyCleanup(true);
            }
            return 0;

        case WM_CLOSE: {
            // Do not race exit cleanup against an in-flight driver switch.
            if (busyTask_) {
                closeWhenReady_ = true;
                AppendLog(L"Waiting for the current operation before restoring settings...");
                return 0;
            }
            SetCursor(LoadCursorW(nullptr, IDC_WAIT));
            PerformExitSafetyCleanup(false);
            DestroyWindow(hwnd_);
            return 0;
        }

        case WM_DESTROY:
            PostQuitMessage(0);
            return 0;
    }

    return DefWindowProcW(hwnd_, msg, wp, lp);
}

} // namespace dcf_launcher
