#pragma once
#include <windows.h>

struct ConfigData;

class OverlayWindow {
  public:
    OverlayWindow();
    ~OverlayWindow() {
        Destroy();
    }

    OverlayWindow(const OverlayWindow&) = delete;
    OverlayWindow& operator=(const OverlayWindow&) = delete;

    bool Create(HICON appIconBig, HICON appIconSmall, WNDPROC wndProc);
    void Destroy();

    void UpdateStyle(bool secondMonitorMode, bool showMenu, bool compositionEnabled);
    void FollowGameWindow(HWND game, bool force = false);
    void PositionDashboard(const ConfigData& config, bool resetPlacement);
    bool PositionDashboardBounds(const RECT& desired);
    void CenterDashboardOnPrimary();
    // Compact, centered, rounded app window used while first-run setup is open.
    void ApplySetupFrame(int width, int height, bool compositionEnabled, bool onPrimary = false);
    void SetDpiScale(float dpiScale) {
        m_dpiScale = dpiScale;
    }

    HWND Handle() const {
        return m_hwnd;
    }
    float DpiScale() const {
        return m_dpiScale;
    }

  private:
    HWND m_hwnd = nullptr;
    HMONITOR m_overlayMonitor = nullptr;
    WNDCLASSEXW m_wc = {};
    bool m_classRegistered = false;
    float m_dpiScale = 1.0f;
    bool m_frameExtended = false;
};
