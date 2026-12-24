#pragma once

#include "launcher/control_host.h"
#include "launcher/env_monitor.h"
#include "launcher/launcher_config.h"

#include <windows.h>
#include <string>
#include <vector>

namespace dcf_launcher {

class LauncherApp {
public:
    explicit LauncherApp(HINSTANCE hInst);
    ~LauncherApp();

    bool Create();
    int  RunMessageLoop();

private:
    enum class BgTaskKind {
        None = 0,
        EnableProxy,
        DisableProxy,
        InstallBootRollback,
        LaunchTargetAfterEnable,
        VerifyRdc,
    };

    struct CaptureHistoryRow {
        std::wstring timeStr;
        std::wstring exeName;
        LONG         api         = 11;
        uint32_t     frameNumber = 0;
        uint64_t     rawBytes    = 0;
        uint64_t     lz4Bytes    = 0;
        uint64_t     elapsedMs   = 0;
        std::wstring filePath;
    };

    static LRESULT CALLBACK MainWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);
    LRESULT HandleMessage(UINT msg, WPARAM wp, LPARAM lp);

    void CreateControls();
    void RecreateFonts();
    void LayoutControls(int clientW, int clientH);
    int  S(int px) const { return MulDiv(px, dpi_, 96); }

    void LoadUiFromSettings();
    void SyncSettingsFromUi();
    TargetPreset* GetActivePresetMutable();
    LONG SelectedApi();

    void RefreshHealth(bool queryBootTask);
    void UpdateHealthUi();
    void UpdateReadinessBanner();
    void RefreshProcessList();
    void DrawBanner(const DRAWITEMSTRUCT* dis);

    void AppendLog(const std::wstring& line);
    void PostLogFromWorker(const std::wstring& line);

    void OnPresetSelected();
    void OnSavePreset();
    void OnSavePresetAs();
    void OnDeletePreset();
    void OnBrowseTargetExe();
    void OnBrowseWorkDir();
    void OnBrowseOutputDir();
    void OnBrowseViewerExe();

    void OnEnableProxy(bool launchAfter);
    void OnDisableProxy();
    void OnInstallBootRollback();
    void OnLaunchTarget();
    void OnCaptureNow();
    void OnAuditModules();

    void OnOpenCaptureFolder();
    void OnVerifySelectedRdc();
    void OnOpenInViewer();

    void LaunchTargetProcessNow();
    bool StartBgTask(BgTaskKind kind, const std::wstring& param = L"", LONG verifyApi = 0);
    void SetBusyState(bool busy);
    void PerformExitSafetyCleanup(bool isWindowsShutdown);

    static DWORD WINAPI BgWorkerProc(LPVOID param);

    HINSTANCE         hInst_           = nullptr;
    HWND              hwnd_            = nullptr;
    UINT              dpi_             = 96;
    HFONT             fontUi_          = nullptr;
    HFONT             fontBold_        = nullptr;
    HFONT             fontBannerTitle_ = nullptr;
    HFONT             fontLog_         = nullptr;

    std::wstring      repoRoot_;
    std::wstring      iniPath_;
    LauncherSettings  settings_;
    SystemHealthStatus health_;
    GpuPreferenceGuard gpuGuard_;
    ControlHost       host_;
    std::vector<ProcessSnapshot>   procs_;
    std::vector<CaptureHistoryRow> history_;
    ReadinessStatus   readiness_;

    bool              busyTask_        = false;
    HANDLE            hWorkerThread_   = nullptr;
    bool              cleanupDone_     = false;
    bool              closeWhenReady_  = false;

    // Controls
    HWND ctlBanner_         = nullptr;
    HWND grpSafety_         = nullptr;
    HWND lblHealthLine1_    = nullptr;
    HWND lblHealthLine2_    = nullptr;
    HWND cmbApi_             = nullptr;
    HWND btnEnableProxy_    = nullptr;
    HWND btnDisableProxy_   = nullptr;
    HWND btnBootRollback_   = nullptr;
    HWND btnRefreshHealth_  = nullptr;

    HWND grpConfig_         = nullptr;
    HWND lblPreset_         = nullptr;
    HWND cmbPreset_         = nullptr;
    HWND btnSavePreset_     = nullptr;
    HWND btnSaveAsPreset_   = nullptr;
    HWND btnDelPreset_      = nullptr;

    HWND lblTargetExe_      = nullptr;
    HWND edtTargetExe_      = nullptr;
    HWND btnBrowseExe_      = nullptr;
    HWND lblArgs_           = nullptr;
    HWND edtArgs_           = nullptr;
    HWND lblWorkDir_        = nullptr;
    HWND edtWorkDir_        = nullptr;
    HWND btnBrowseWorkDir_  = nullptr;

    HWND lblMode_           = nullptr;
    HWND cmbMode_           = nullptr;
    HWND lblWhitelist_      = nullptr;
    HWND edtWhitelist_      = nullptr;
    HWND lblOutDir_         = nullptr;
    HWND edtOutDir_         = nullptr;
    HWND btnBrowseOutDir_   = nullptr;

    HWND lblHotkey_         = nullptr;
    HWND cmbHotkey_         = nullptr;
    HWND lblLogLevel_       = nullptr;
    HWND cmbLogLevel_       = nullptr;
    HWND lblViewer_         = nullptr;
    HWND edtViewer_         = nullptr;
    HWND btnBrowseViewer_   = nullptr;

    HWND chkForceNvidia_    = nullptr;
    HWND chkAutoRestore_    = nullptr;
    HWND btnLaunch_         = nullptr;
    HWND btnCaptureNow_     = nullptr;
    HWND btnAuditMods_      = nullptr;

    HWND grpProcs_          = nullptr;
    HWND lvProcs_           = nullptr;

    HWND grpHistory_        = nullptr;
    HWND lvHistory_         = nullptr;
    HWND btnOpenFolder_     = nullptr;
    HWND btnVerifyRdc_      = nullptr;
    HWND btnOpenViewer_     = nullptr;

    HWND grpLog_            = nullptr;
    HWND edtLog_            = nullptr;
    HWND btnClearLog_       = nullptr;
};

} // namespace dcf_launcher
