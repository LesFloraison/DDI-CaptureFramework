#include "sample.h"

#include <charconv>

extern "C" __declspec(dllexport) DWORD NvOptimusEnablement = 1;

namespace {
LRESULT CALLBACK windowProc(HWND window, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_CLOSE || (msg == WM_KEYDOWN && wp == VK_ESCAPE)) {
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(window, msg, wp, lp);
}
} // namespace

int main(int argc, char** argv) {
    dcf_sample::Options opt;
    for (int i = 1; i < argc; ++i) {
        std::string_view arg(argv[i]);
        if (arg == "--hidden") opt.hidden = true;
        else if (arg == "--warp") opt.warp = true;
        else if (arg == "--verify") opt.verify = true;
        else if (arg == "--debug") opt.debug = true;
        else if (arg == "--frames" && i + 1 < argc) {
            const std::string_view n(argv[++i]);
            auto end = n.data() + n.size();
            auto parsed = std::from_chars(n.data(), end, opt.frames);
            if (parsed.ec != std::errc() || parsed.ptr != end) {
                std::fprintf(stderr, "[FAIL] --frames requires an unsigned integer\n");
                return 1;
            }
        } else {
            std::printf("Usage: %s [--frames N] [--hidden] [--verify] [--debug] [--warp]\n"
                        "  --frames 0 runs until ESC or close. Default: 1800.\n", argv[0]);
            return arg == "--help" ? 0 : 1;
        }
    }

    std::printf("[D3D12] " DCF_SAMPLE " PID=%lu frames=%u\n", GetCurrentProcessId(), opt.frames);
    WNDCLASSW wc{};
    wc.lpfnWndProc = windowProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"DcfSample12";
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    RECT area{0, 0, dcf_sample::extent, dcf_sample::extent};
    constexpr DWORD style = WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX;
    if (!RegisterClassW(&wc) || !AdjustWindowRect(&area, style, FALSE)) {
        std::fprintf(stderr, "[FAIL] RegisterClass/AdjustWindowRect (%lu)\n", GetLastError());
        return 2;
    }
    HWND hwnd = CreateWindowExW(0, wc.lpszClassName, L"DDI-CaptureFramework D3D12 / " DCF_SAMPLE,
                                style, CW_USEDEFAULT, CW_USEDEFAULT, area.right - area.left,
                                area.bottom - area.top, nullptr, nullptr, wc.hInstance, nullptr);
    if (!hwnd) {
        std::fprintf(stderr, "[FAIL] CreateWindowExW (%lu)\n", GetLastError());
        return 2;
    }
    if (!opt.hidden) ShowWindow(hwnd, SW_SHOWNORMAL);

    int result = 0;
    try {
        dcf_sample::run(hwnd, DCF_SAMPLE, opt);
    } catch (const std::exception& e) {
        std::fprintf(stderr, "[FAIL] %s\n", e.what());
        result = 3;
    }
    DestroyWindow(hwnd);
    return result;
}
