#pragma once
#include <algorithm>
#include <windows.h>

inline constexpr wchar_t kOverlayWindowClass[] = L"OmniStats_Class";

inline DWORD WaitForWindowInput(DWORD timeoutMs) {
    return MsgWaitForMultipleObjectsEx(0, nullptr, timeoutMs, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
}

// Keep second-monitor mode large enough for the two-column dashboard to remain
// usable. Values are logical (96-DPI) pixels and are scaled for the monitor.
inline constexpr int kSecondMonitorMinWidthDp = 800;
inline constexpr int kSecondMonitorMinHeightDp = 500;

inline SIZE GetSecondMonitorMinimumSize(float dpiScale) {
    if (dpiScale < 0.5f) dpiScale = 1.0f;
    SIZE size{};
    size.cx = static_cast<LONG>(kSecondMonitorMinWidthDp * dpiScale + 0.5f);
    size.cy = static_cast<LONG>(kSecondMonitorMinHeightDp * dpiScale + 0.5f);
    return size;
}

inline void ClampSecondMonitorSize(int& width, int& height, float dpiScale) {
    const SIZE minimum = GetSecondMonitorMinimumSize(dpiScale);
    if (width < minimum.cx) width = minimum.cx;
    if (height < minimum.cy) height = minimum.cy;
}

inline RECT FitDashboardToWorkArea(const RECT& desired, const RECT& work, float dpiScale) {
    int width = desired.right - desired.left;
    int height = desired.bottom - desired.top;
    ClampSecondMonitorSize(width, height, dpiScale);
    const LONG w = std::min<LONG>(width, work.right - work.left);
    const LONG h = std::min<LONG>(height, work.bottom - work.top);
    const LONG x = std::clamp(desired.left, work.left, work.right - w);
    const LONG y = std::clamp(desired.top, work.top, work.bottom - h);
    return {x, y, x + w, y + h};
}

// Compute a centered rectangle of size (w,h) inside monitorRect
inline RECT ComputeCenteredRect(const RECT& monitorRect, int w, int h) {
    RECT r;
    int monitorW = monitorRect.right - monitorRect.left;
    int monitorH = monitorRect.bottom - monitorRect.top;
    int x = monitorRect.left + (monitorW - w) / 2;
    int y = monitorRect.top + (monitorH - h) / 2;
    r.left = x;
    r.top = y;
    r.right = x + w;
    r.bottom = y + h;
    return r;
}

// Compute window styles for overlay vs second-monitor mode and whether the settings menu is shown.
// Mutates the current style/exStyle values in place.
inline void ComputeWindowStyles(bool secondMonitorMode, bool showMenu, LONG& style, LONG& exStyle) {
    if (secondMonitorMode) {
        style &= ~WS_POPUP;
        style |= WS_OVERLAPPEDWINDOW;

        exStyle &= ~WS_EX_TOPMOST;
        exStyle &= ~WS_EX_TRANSPARENT;
        exStyle &= ~WS_EX_TOOLWINDOW;
        exStyle &= ~WS_EX_LAYERED;
        exStyle |= WS_EX_NOREDIRECTIONBITMAP | WS_EX_APPWINDOW;
    } else {
        style &= ~WS_OVERLAPPEDWINDOW;
        style |= WS_POPUP;

        // WS_EX_TRANSPARENT only passes clicks to other processes' windows when combined with WS_EX_LAYERED.
        exStyle |= WS_EX_TOPMOST | WS_EX_LAYERED | WS_EX_NOREDIRECTIONBITMAP | WS_EX_TOOLWINDOW;
        exStyle &= ~WS_EX_APPWINDOW;
        if (!showMenu)
            exStyle |= WS_EX_TRANSPARENT;
        else
            exStyle &= ~WS_EX_TRANSPARENT;
    }
}

// Determine if second-monitor dashboard should be raised to the top of the non-topmost
// window band when Rocket League regains active foreground status.
inline bool ShouldRaiseSecondMonitorWindow(bool secondMonitorMode, bool isRLActive, bool wasRLActive, bool isWindowVisible) {
    return secondMonitorMode && isRLActive && !wasRLActive && isWindowVisible;
}

enum class ForegroundKind { None,
                            Overlay,
                            RocketLeague,
                            Other };

// Windows activates the topmost overlay when Rocket League minimizes or the overlay is clicked after
// tabbing out, so the overlay only inherits focus while Rocket League was the last external foreground.
inline bool ResolveRocketLeagueFocus(ForegroundKind foreground, bool rlUnavailable, bool& lastExternalForegroundWasRL) {
    switch (foreground) {
    case ForegroundKind::None:
        return false;
    case ForegroundKind::Overlay:
        return lastExternalForegroundWasRL && !rlUnavailable;
    case ForegroundKind::RocketLeague:
        lastExternalForegroundWasRL = !rlUnavailable;
        return lastExternalForegroundWasRL;
    case ForegroundKind::Other:
        lastExternalForegroundWasRL = false;
        return false;
    }
    return false;
}
