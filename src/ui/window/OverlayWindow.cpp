#include "ui/window/OverlayWindow.hpp"
#include "core/config/Config.hpp"
#include "ui/window/WindowUtils.hpp"
#include <algorithm>
#include <dwmapi.h>
#include <shellscalingapi.h>
#include <iostream>

#pragma comment(lib, "dwmapi.lib")
#pragma comment(lib, "shcore.lib")

OverlayWindow::OverlayWindow() {}

bool OverlayWindow::Create(HICON appIconBig, HICON appIconSmall, WNDPROC wndProc) {
    m_wc = {sizeof(m_wc), CS_CLASSDC, wndProc, 0L, 0L, GetModuleHandle(nullptr),
            appIconBig, nullptr, nullptr, nullptr, kOverlayWindowClass, appIconSmall};
    if (!RegisterClassExW(&m_wc)) {
        DWORD err = GetLastError();
        if (err != ERROR_CLASS_ALREADY_EXISTS) {
            std::cout << "[Overlay] Failed to register window class. Error=" << err << "\n";
            return false;
        }
        m_classRegistered = false;
    } else {
        m_classRegistered = true;
    }

    m_hwnd = CreateWindowExW(
        WS_EX_TOPMOST | WS_EX_TRANSPARENT | WS_EX_LAYERED | WS_EX_NOREDIRECTIONBITMAP | WS_EX_TOOLWINDOW,
        m_wc.lpszClassName, L"OmniStats",
        WS_POPUP, 0, 0, 1, 1, nullptr, nullptr, m_wc.hInstance, nullptr);

    if (!m_hwnd) return false;

    UpdateStyle(false, false, true);
    SetWindowTextW(m_hwnd, L"OmniStats");

    SendMessageW(m_hwnd, WM_SETICON, ICON_BIG, reinterpret_cast<LPARAM>(appIconBig));
    SendMessageW(m_hwnd, WM_SETICON, ICON_SMALL, reinterpret_cast<LPARAM>(appIconSmall));

    m_frameExtended = false;
    // DPI detection
    UINT dpi = 96;
    typedef UINT(WINAPI * GetDpiForWindow_t)(HWND);
    static HMODULE user32 = GetModuleHandleW(L"user32.dll");
    static GetDpiForWindow_t pGetDpiForWindow = user32 ? (GetDpiForWindow_t)GetProcAddress(user32, "GetDpiForWindow") : nullptr;
    if (pGetDpiForWindow && m_hwnd) {
        dpi = pGetDpiForWindow(m_hwnd);
    } else {
        typedef UINT(WINAPI * GetDpiForSystem_t)();
        static GetDpiForSystem_t pGetDpiForSystem = user32 ? (GetDpiForSystem_t)GetProcAddress(user32, "GetDpiForSystem") : nullptr;
        if (pGetDpiForSystem) {
            dpi = pGetDpiForSystem();
        }
    }
    float systemScale = (float)dpi / 96.0f;

    m_dpiScale = systemScale;
    if (m_dpiScale < 0.5f) m_dpiScale = 1.0f;

    return true;
}

void OverlayWindow::Destroy() {
    if (m_hwnd) {
        DestroyWindow(m_hwnd);
        m_hwnd = nullptr;
    }
    if (m_classRegistered) {
        UnregisterClassW(m_wc.lpszClassName, m_wc.hInstance);
        m_classRegistered = false;
    }
}

void OverlayWindow::UpdateStyle(bool secondMonitorMode, bool showMenu, bool compositionEnabled) {
    if (!m_hwnd) return;

    LONG style = GetWindowLongW(m_hwnd, GWL_STYLE);
    LONG exStyle = GetWindowLongW(m_hwnd, GWL_EXSTYLE);

    ComputeWindowStyles(secondMonitorMode, showMenu, style, exStyle);
    if (!compositionEnabled) exStyle &= ~(WS_EX_NOREDIRECTIONBITMAP | WS_EX_LAYERED);
    if (secondMonitorMode) {
        BOOL useDarkMode = TRUE;
        DwmSetWindowAttribute(m_hwnd, 20, &useDarkMode, sizeof(useDarkMode));
        int cornerPreference = 2; // DWMWCP_ROUND
        DwmSetWindowAttribute(m_hwnd, 33, &cornerPreference, sizeof(cornerPreference));
        m_frameExtended = false;

        SetWindowTextW(m_hwnd, L"OmniStats");
    } else {
        BOOL useDarkMode = FALSE;
        DwmSetWindowAttribute(m_hwnd, 20, &useDarkMode, sizeof(useDarkMode));
        int cornerPreference = 1; // DWMWCP_DONOTROUND
        DwmSetWindowAttribute(m_hwnd, 33, &cornerPreference, sizeof(cornerPreference));
    }
    COLORREF defaultBorder = 0xFFFFFFFF; // DWMWA_COLOR_DEFAULT
    DwmSetWindowAttribute(m_hwnd, 34, &defaultBorder, sizeof(defaultBorder));
    SetWindowLongW(m_hwnd, GWL_STYLE, style);
    SetWindowLongW(m_hwnd, GWL_EXSTYLE, exStyle);
    // A layered window is not composed until its attributes are set; DirectComposition supplies per-pixel alpha.
    if (exStyle & WS_EX_LAYERED) SetLayeredWindowAttributes(m_hwnd, RGB(0, 0, 0), 255, LWA_ALPHA);

    SetWindowPos(m_hwnd,
                 secondMonitorMode ? HWND_NOTOPMOST : HWND_TOPMOST,
                 0, 0, 0, 0,
                 SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_FRAMECHANGED);

    if (!secondMonitorMode) {
        RedrawWindow(m_hwnd, nullptr, nullptr, RDW_FRAME | RDW_INVALIDATE | RDW_UPDATENOW);
    }
}

void OverlayWindow::ApplySetupFrame(int width, int height, bool compositionEnabled, bool onPrimary) {
    if (!m_hwnd) return;

    LONG style = GetWindowLongW(m_hwnd, GWL_STYLE);
    LONG exStyle = GetWindowLongW(m_hwnd, GWL_EXSTYLE);
    style &= ~WS_OVERLAPPEDWINDOW;
    style |= WS_POPUP;
    exStyle &= ~(WS_EX_TOPMOST | WS_EX_TRANSPARENT | WS_EX_TOOLWINDOW | WS_EX_LAYERED);
    exStyle |= WS_EX_NOREDIRECTIONBITMAP | WS_EX_APPWINDOW;
    if (!compositionEnabled) exStyle &= ~WS_EX_NOREDIRECTIONBITMAP;
    SetWindowLongW(m_hwnd, GWL_STYLE, style);
    SetWindowLongW(m_hwnd, GWL_EXSTYLE, exStyle);

    BOOL useDarkMode = TRUE;
    DwmSetWindowAttribute(m_hwnd, 20, &useDarkMode, sizeof(useDarkMode));
    int cornerPreference = 2; // DWMWCP_ROUND
    DwmSetWindowAttribute(m_hwnd, 33, &cornerPreference, sizeof(cornerPreference));
    COLORREF border = RGB(0x2a, 0x2d, 0x36);
    DwmSetWindowAttribute(m_hwnd, 34, &border, sizeof(border));
    m_frameExtended = false;

    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    RECT work{0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN)};
    const HMONITOR monitor = onPrimary ? MonitorFromPoint({0, 0}, MONITOR_DEFAULTTOPRIMARY)
                                       : MonitorFromWindow(m_hwnd, MONITOR_DEFAULTTOPRIMARY);
    if (GetMonitorInfoW(monitor, &mi)) work = mi.rcWork;
    const int workW = work.right - work.left;
    const int workH = work.bottom - work.top;
    if (width > workW) width = workW;
    if (height > workH) height = workH;
    const int x = work.left + (workW - width) / 2;
    const int y = work.top + (workH - height) / 2;
    SetWindowPos(m_hwnd, HWND_NOTOPMOST, x, y, width, height, SWP_NOACTIVATE | SWP_FRAMECHANGED);
}

void OverlayWindow::FollowGameWindow(HWND game, bool force) {
    const HMONITOR target = game ? MonitorFromWindow(game, MONITOR_DEFAULTTOPRIMARY)
                                 : MonitorFromPoint({0, 0}, MONITOR_DEFAULTTOPRIMARY);
    if (!force && target == m_overlayMonitor) return;
    MONITORINFO info{sizeof(info)};
    if (!GetMonitorInfoW(target, &info)) return;
    const RECT& rect = info.rcMonitor;
    if (SetWindowPos(m_hwnd, HWND_TOPMOST, rect.left, rect.top,
                     rect.right - rect.left, rect.bottom - rect.top, SWP_NOACTIVATE)) {
        m_overlayMonitor = target;
    }
}

namespace {
    BOOL CALLBACK FindSecondary(HMONITOR monitor, HDC, LPRECT, LPARAM data) {
        MONITORINFO info{sizeof(info)};
        if (GetMonitorInfoW(monitor, &info) && !(info.dwFlags & MONITORINFOF_PRIMARY)) {
            *reinterpret_cast<HMONITOR*>(data) = monitor;
            return FALSE;
        }
        return TRUE;
    }

    float MonitorScale(HMONITOR monitor, float fallback) {
        UINT x = 0, y = 0;
        if (SUCCEEDED(GetDpiForMonitor(monitor, MDT_EFFECTIVE_DPI, &x, &y)) && x)
            return static_cast<float>(x) / 96.0f;
        return fallback;
    }

    void CenterDashboard(HWND window, HMONITOR monitor, float fallbackScale) {
        MONITORINFO info{sizeof(info)};
        if (!GetMonitorInfoW(monitor, &info)) return;
        const float scale = MonitorScale(monitor, fallbackScale);
        const int width = std::min<int>(static_cast<int>(1024 * scale), info.rcWork.right - info.rcWork.left);
        const int height = std::min<int>(static_cast<int>(768 * scale), info.rcWork.bottom - info.rcWork.top);
        const RECT rect = ComputeCenteredRect(info.rcWork, width, height);
        SetWindowPos(window, nullptr, rect.left, rect.top, width, height, SWP_NOACTIVATE | SWP_NOZORDER);
    }
}

bool OverlayWindow::PositionDashboardBounds(const RECT& desired) {
    const HMONITOR monitor = MonitorFromRect(&desired, MONITOR_DEFAULTTONULL);
    MONITORINFO info{sizeof(info)};
    if (!monitor || !GetMonitorInfoW(monitor, &info)) return false;
    const RECT rect = FitDashboardToWorkArea(desired, info.rcWork, MonitorScale(monitor, m_dpiScale));
    return SetWindowPos(m_hwnd, nullptr, rect.left, rect.top, rect.right - rect.left, rect.bottom - rect.top,
                        SWP_NOACTIVATE | SWP_NOZORDER) != FALSE;
}

void OverlayWindow::CenterDashboardOnPrimary() {
    m_overlayMonitor = nullptr;
    CenterDashboard(m_hwnd, MonitorFromPoint({0, 0}, MONITOR_DEFAULTTOPRIMARY), m_dpiScale);
}

void OverlayWindow::PositionDashboard(const ConfigData& config, bool resetPlacement) {
    m_overlayMonitor = nullptr;
    if (!resetPlacement) {
        if (IsIconic(m_hwnd) || IsZoomed(m_hwnd)) return;
        RECT current{};
        if (GetWindowRect(m_hwnd, &current) && PositionDashboardBounds(current)) return;
    } else if (config.second_monitor_has_bounds && config.second_monitor_w > 0 && config.second_monitor_h > 0 &&
               config.second_monitor_x <= LONG_MAX - config.second_monitor_w &&
               config.second_monitor_y <= LONG_MAX - config.second_monitor_h) {
        const RECT saved{config.second_monitor_x, config.second_monitor_y,
                         config.second_monitor_x + config.second_monitor_w,
                         config.second_monitor_y + config.second_monitor_h};
        if (PositionDashboardBounds(saved)) return;
    }

    HMONITOR monitor = MonitorFromPoint({0, 0}, MONITOR_DEFAULTTOPRIMARY);
    EnumDisplayMonitors(nullptr, nullptr, FindSecondary, reinterpret_cast<LPARAM>(&monitor));
    CenterDashboard(m_hwnd, monitor, m_dpiScale);
}
