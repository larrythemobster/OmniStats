#include <gtest/gtest.h>
#include <memory>
#include <type_traits>
#include <vector>
#include "core/config/Config.hpp"
#include "ui/window/D3D11Device.hpp"
#include "ui/window/OverlayWindow.hpp"
#include "ui/window/WindowUtils.hpp"

TEST(WindowUtils, IdleWaitWakesForAnAlreadyInspectedHotkeyWithoutConsumingIt) {
    MSG msg{};
    constexpr UINT hotkey = WM_APP + 123;
    PeekMessageW(&msg, nullptr, 0, 0, PM_NOREMOVE);
    ASSERT_TRUE(PostThreadMessageW(GetCurrentThreadId(), hotkey, VK_F5, 0));
    ASSERT_TRUE(PeekMessageW(&msg, nullptr, hotkey, hotkey, PM_NOREMOVE));
    EXPECT_EQ(WaitForWindowInput(0), WAIT_OBJECT_0);
    ASSERT_TRUE(PeekMessageW(&msg, nullptr, hotkey, hotkey, PM_REMOVE));
    EXPECT_EQ(msg.wParam, VK_F5);
}

TEST(WindowUtils, ComputeCenteredRect_CentersCorrectly) {
    RECT monitor{0, 0, 1920, 1080};
    RECT r = ComputeCenteredRect(monitor, 1024, 768);
    EXPECT_EQ(r.right - r.left, 1024);
    EXPECT_EQ(r.bottom - r.top, 768);
    EXPECT_EQ(r.left, (1920 - 1024) / 2);
    EXPECT_EQ(r.top, (1080 - 768) / 2);
}

TEST(WindowUtils, DashboardRestoresHeaderAfterUpperMonitorDisconnects) {
    const RECT work{0, 48, 1920, 1080};
    const RECT saved{300, -716, 1324, 52};
    const auto fitted = FitDashboardToWorkArea(saved, work, 1.0f);
    EXPECT_EQ(fitted.left, saved.left);
    EXPECT_EQ(fitted.top, work.top);
    EXPECT_EQ(fitted.bottom - fitted.top, 768);
    EXPECT_EQ(fitted.right, saved.right);
}

TEST(WindowUtils, DashboardFitsAfterDpiIncreaseWithoutCoveringTaskbar) {
    const RECT work{-1600, 0, -40, 960};
    const auto scaled = FitDashboardToWorkArea({-850, 500, -50, 1000}, work, 1.5f);
    EXPECT_EQ(scaled.right, work.right);
    EXPECT_EQ(scaled.bottom, work.bottom);
    EXPECT_EQ(scaled.right - scaled.left, 1200);
    EXPECT_EQ(scaled.bottom - scaled.top, 750);

    const auto oversized = FitDashboardToWorkArea(scaled, work, 2.0f);
    EXPECT_TRUE(EqualRect(&oversized, &work));
}

TEST(WindowUtils, DashboardKeepsReachableBoundsOnNegativeCoordinateScreen) {
    const RECT work{-1920, -1080, 0, -40};
    const RECT saved{-1720, -850, -620, -200};
    const auto fitted = FitDashboardToWorkArea(saved, work, 1.25f);
    EXPECT_TRUE(EqualRect(&fitted, &saved));
}

TEST(WindowUtils, DashboardRecoveryCentersOnMainWorkAreaAndClearsStalePlacement) {
    MONITORINFO monitor{sizeof(monitor)};
    ASSERT_TRUE(GetMonitorInfoW(MonitorFromPoint({0, 0}, MONITOR_DEFAULTTOPRIMARY), &monitor));
    const RECT& work = monitor.rcWork;
    OverlayWindow window;
    ASSERT_TRUE(window.Create(nullptr, nullptr, DefWindowProcW));
    ASSERT_TRUE(SetWindowPos(window.Handle(), nullptr, -29000, -29000, 900, 600, SWP_NOACTIVATE | SWP_NOZORDER));
    window.CenterDashboardOnPrimary();
    RECT actual{};
    ASSERT_TRUE(GetWindowRect(window.Handle(), &actual));
    EXPECT_GE(actual.left, work.left);
    EXPECT_GE(actual.top, work.top);
    EXPECT_LE(actual.right, work.right);
    EXPECT_LE(actual.bottom, work.bottom);
    EXPECT_NEAR(actual.left - work.left, work.right - actual.right, 1);
    EXPECT_NEAR(actual.top - work.top, work.bottom - actual.bottom, 1);

    ConfigData stale;
    stale.second_monitor_has_bounds = true;
    stale.second_monitor_x = -29000;
    stale.second_monitor_y = -29000;
    window.PositionDashboard(stale, false);
    RECT restored{};
    ASSERT_TRUE(GetWindowRect(window.Handle(), &restored));
    EXPECT_TRUE(EqualRect(&actual, &restored));
}

TEST(WindowUtils, ResizeRecoversWhenNoDrawableTargetSurvives) {
    EXPECT_TRUE(D3D11Device::NeedsRecovery(E_FAIL, false));
    EXPECT_TRUE(D3D11Device::NeedsRecovery(DXGI_ERROR_INVALID_CALL, false));
    EXPECT_TRUE(D3D11Device::NeedsRecovery(S_OK, false));
    EXPECT_TRUE(D3D11Device::NeedsRecovery(DXGI_ERROR_DEVICE_RESET, true));
    EXPECT_TRUE(D3D11Device::NeedsRecovery(DXGI_ERROR_DRIVER_INTERNAL_ERROR, true));
    EXPECT_FALSE(D3D11Device::NeedsRecovery(DXGI_ERROR_INVALID_CALL, true));
    EXPECT_FALSE(D3D11Device::NeedsRecovery(S_OK, true));
}

TEST(WindowUtils, OverlayFollowsGameMonitorAndReclaimsFullBoundsAfterDashboard) {
    std::vector<RECT> monitors;
    ASSERT_TRUE(EnumDisplayMonitors(nullptr, nullptr, [](HMONITOR, HDC, LPRECT bounds, LPARAM data) -> BOOL {
        reinterpret_cast<std::vector<RECT>*>(data)->push_back(*bounds);
        return TRUE; }, reinterpret_cast<LPARAM>(&monitors)));
    ASSERT_FALSE(monitors.empty());
    const std::unique_ptr<std::remove_pointer_t<HWND>, decltype(&DestroyWindow)> game(
        CreateWindowExW(0, L"STATIC", nullptr, WS_POPUP, 0, 0, 32, 32, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr),
        DestroyWindow);
    ASSERT_TRUE(game);
    OverlayWindow overlay;
    ASSERT_TRUE(overlay.Create(nullptr, nullptr, DefWindowProcW));
    ConfigData dashboard;
    dashboard.second_monitor_mode = true;
    size_t display = 0;
    for (const RECT& bounds : monitors) {
        ASSERT_TRUE(SetWindowPos(game.get(), nullptr, bounds.left, bounds.top, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE));
        overlay.FollowGameWindow(game.get());
        RECT actual{};
        ASSERT_TRUE(GetWindowRect(overlay.Handle(), &actual));
        EXPECT_TRUE(EqualRect(&bounds, &actual));
        const auto dpi = GetDpiForWindow(game.get());
        ASSERT_GT(dpi, 0u);
        testing::Test::RecordProperty("display_dpi_" + std::to_string(++display), static_cast<int>(dpi));
        EXPECT_EQ(GetDpiForWindow(overlay.Handle()), dpi);

        overlay.PositionDashboard(dashboard, true);
        overlay.FollowGameWindow(game.get());
        ASSERT_TRUE(GetWindowRect(overlay.Handle(), &actual));
        EXPECT_TRUE(EqualRect(&bounds, &actual));
        EXPECT_EQ(GetDpiForWindow(overlay.Handle()), dpi);
    }
    EXPECT_FALSE(IsWindowVisible(overlay.Handle()));
}

TEST(WindowUtils, ComputeWindowStyles_OverlayIsClickThroughUntilMenuOpens) {
    LONG style = WS_OVERLAPPEDWINDOW, ex = WS_EX_APPWINDOW;
    ComputeWindowStyles(false, false, style, ex);
    EXPECT_TRUE((style & WS_POPUP) != 0);
    EXPECT_TRUE((ex & WS_EX_TOPMOST) != 0);
    EXPECT_EQ(ex & (WS_EX_LAYERED | WS_EX_TRANSPARENT), WS_EX_LAYERED | WS_EX_TRANSPARENT);
    EXPECT_EQ(ex & WS_EX_APPWINDOW, 0);

    ComputeWindowStyles(false, true, style, ex);
    EXPECT_TRUE((ex & WS_EX_LAYERED) != 0);
    EXPECT_EQ(ex & WS_EX_TRANSPARENT, 0);

    ComputeWindowStyles(false, false, style, ex);
    EXPECT_EQ(ex & (WS_EX_LAYERED | WS_EX_TRANSPARENT), WS_EX_LAYERED | WS_EX_TRANSPARENT);
}

TEST(WindowUtils, ComputeWindowStyles_SecondMonitor) {
    LONG style = WS_POPUP, ex = WS_EX_LAYERED | WS_EX_TOPMOST | WS_EX_TRANSPARENT | WS_EX_TOOLWINDOW;
    ComputeWindowStyles(true, true, style, ex);
    EXPECT_TRUE((style & WS_OVERLAPPEDWINDOW) != 0);
    EXPECT_TRUE((ex & WS_EX_APPWINDOW) != 0);
    EXPECT_EQ(ex & WS_EX_LAYERED, 0);
    EXPECT_EQ(ex & WS_EX_TOPMOST, 0);
    EXPECT_EQ(ex & WS_EX_TRANSPARENT, 0);
    EXPECT_EQ(ex & WS_EX_TOOLWINDOW, 0);
}

TEST(WindowUtils, ShouldRaiseSecondMonitorWindow_TriggersOnlyOnTransition) {
    // True when transitioning to active in second-monitor mode while visible
    EXPECT_TRUE(ShouldRaiseSecondMonitorWindow(true, true, false, true));

    // False if RL was already active on previous frame (prevent repeated Z-order churn)
    EXPECT_FALSE(ShouldRaiseSecondMonitorWindow(true, true, true, true));

    // False if RL is not active
    EXPECT_FALSE(ShouldRaiseSecondMonitorWindow(true, false, false, true));
    EXPECT_FALSE(ShouldRaiseSecondMonitorWindow(true, false, true, true));

    // False if window is not visible
    EXPECT_FALSE(ShouldRaiseSecondMonitorWindow(true, true, false, false));

    // False if not in second monitor mode (overlay mode manages HWND_TOPMOST separately)
    EXPECT_FALSE(ShouldRaiseSecondMonitorWindow(false, true, false, true));
}

TEST(WindowUtils, ShouldRaiseSecondMonitorWindow_SimulatedFocusLifecycle) {
    bool wasRLActive = false;
    bool secondMonitorMode = true;

    // Frame 1: RL is inactive (browser/Discord focused) -> do not raise
    bool isRLActive = false;
    EXPECT_FALSE(ShouldRaiseSecondMonitorWindow(secondMonitorMode, isRLActive, wasRLActive, true));
    wasRLActive = isRLActive;

    // Frame 2: Alt+Tab back to RL -> raise dashboard
    isRLActive = true;
    EXPECT_TRUE(ShouldRaiseSecondMonitorWindow(secondMonitorMode, isRLActive, wasRLActive, true));
    wasRLActive = isRLActive;

    // Frame 3: Still in RL -> do not raise again
    EXPECT_FALSE(ShouldRaiseSecondMonitorWindow(secondMonitorMode, isRLActive, wasRLActive, true));
    wasRLActive = isRLActive;

    // Frame 4: Alt+Tab to another window -> do not raise
    isRLActive = false;
    EXPECT_FALSE(ShouldRaiseSecondMonitorWindow(secondMonitorMode, isRLActive, wasRLActive, true));
    wasRLActive = isRLActive;

    // Frame 5: Alt+Tab directly back to RL -> raise dashboard again
    isRLActive = true;
    EXPECT_TRUE(ShouldRaiseSecondMonitorWindow(secondMonitorMode, isRLActive, wasRLActive, true));
    wasRLActive = isRLActive;
}

TEST(WindowUtils, ResolveRocketLeagueFocus_OverlayInheritsFocusOnlyFromRocketLeague) {
    bool lastWasRL = false;

    EXPECT_TRUE(ResolveRocketLeagueFocus(ForegroundKind::RocketLeague, false, lastWasRL));
    // Opening Settings activates the overlay from inside Rocket League.
    EXPECT_TRUE(ResolveRocketLeagueFocus(ForegroundKind::Overlay, false, lastWasRL));

    // Tabbing out to another app hides it.
    EXPECT_FALSE(ResolveRocketLeagueFocus(ForegroundKind::Other, false, lastWasRL));
    // Clicking the overlay afterwards must not bring it back.
    EXPECT_FALSE(ResolveRocketLeagueFocus(ForegroundKind::Overlay, false, lastWasRL));

    EXPECT_TRUE(ResolveRocketLeagueFocus(ForegroundKind::RocketLeague, false, lastWasRL));
    // Rocket League minimizes on alt-tab and Windows hands activation to the topmost overlay.
    EXPECT_FALSE(ResolveRocketLeagueFocus(ForegroundKind::Overlay, true, lastWasRL));

    EXPECT_FALSE(ResolveRocketLeagueFocus(ForegroundKind::RocketLeague, true, lastWasRL));
    EXPECT_FALSE(ResolveRocketLeagueFocus(ForegroundKind::Overlay, false, lastWasRL));

    EXPECT_TRUE(ResolveRocketLeagueFocus(ForegroundKind::RocketLeague, false, lastWasRL));
    EXPECT_FALSE(ResolveRocketLeagueFocus(ForegroundKind::None, false, lastWasRL));
    EXPECT_TRUE(ResolveRocketLeagueFocus(ForegroundKind::Overlay, false, lastWasRL));
}

TEST(WindowUtils, SecondMonitorMinimumSize_ScalesWithDpi) {
    SIZE normal = GetSecondMonitorMinimumSize(1.0f);
    EXPECT_EQ(normal.cx, 800);
    EXPECT_EQ(normal.cy, 500);

    SIZE scaled = GetSecondMonitorMinimumSize(1.25f);
    EXPECT_EQ(scaled.cx, 1000);
    EXPECT_EQ(scaled.cy, 625);
}

TEST(WindowUtils, ClampSecondMonitorSize_RepairsUndersizedBounds) {
    int width = 640;
    int height = 360;
    ClampSecondMonitorSize(width, height, 1.0f);
    EXPECT_EQ(width, 800);
    EXPECT_EQ(height, 500);

    width = 1200;
    height = 700;
    ClampSecondMonitorSize(width, height, 1.0f);
    EXPECT_EQ(width, 1200);
    EXPECT_EQ(height, 700);
}
