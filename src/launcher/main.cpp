#include "launcher/launcher_app.h"

#include <commctrl.h>
#include <objbase.h>
#include <windows.h>

namespace {

LONG WINAPI LauncherUnhandledExceptionFilter(EXCEPTION_POINTERS* /*ex*/) {
    std::wstring repoRoot;
    if (dcf_launcher::FindRepoRoot(repoRoot)) {
        std::wstring msg;
        dcf_launcher::EmergencyRestoreRegistryNative(repoRoot, msg);
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

} // namespace

int WINAPI wWinMain(HINSTANCE hInstance, HINSTANCE /*hPrevInstance*/, PWSTR /*lpCmdLine*/, int /*nCmdShow*/) {
    SetUnhandledExceptionFilter(LauncherUnhandledExceptionFilter);
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);

    INITCOMMONCONTROLSEX icc = {};
    icc.dwSize = sizeof(icc);
    icc.dwICC  = ICC_LISTVIEW_CLASSES | ICC_STANDARD_CLASSES;
    InitCommonControlsEx(&icc);

    dcf_launcher::LauncherApp app(hInstance);
    int exitCode = 1;
    if (app.Create()) {
        exitCode = app.RunMessageLoop();
    }

    CoUninitialize();
    return exitCode;
}
