#include "Overlay.hpp"

#include <chrono>
#include <dwmapi.h>
#define SDL_MAIN_HANDLED
#include <SDL2/SDL.h>
#include <iomanip>
#include <iostream>
#include <string>
#include <tuple>
#include <utility>

#include "app/ProcessSetup.hpp"
#include "database/RenderThreadGuard.hpp"
#include "network/ExternalUpdaterLauncher.hpp"
#include "platform/InputManager.hpp"
#include "ui/window/WindowUtils.hpp"
#include "ui/rml/controller/RmlUiController.hpp"
#include <timeapi.h>

#pragma comment(lib, "dwmapi.lib")
#pragma comment(lib, "shell32.lib")

namespace {
    bool s_isQuitting = false;
    // A driver update or reset can leave no usable device for several seconds.
    constexpr ULONGLONG kDeviceRecoveryMs = 30'000;
    constexpr DWORD kDeviceRetryMs = 500;

    bool IsRmlInputMessage(UINT msg) {
        switch (msg) {
        case WM_LBUTTONDOWN:
        case WM_LBUTTONUP:
        case WM_LBUTTONDBLCLK:
        case WM_RBUTTONDOWN:
        case WM_RBUTTONUP:
        case WM_RBUTTONDBLCLK:
        case WM_MBUTTONDOWN:
        case WM_MBUTTONUP:
        case WM_MBUTTONDBLCLK:
        case WM_MOUSEMOVE:
        case WM_MOUSELEAVE:
        case WM_CAPTURECHANGED:
        case WM_CANCELMODE:
        case WM_SETTINGCHANGE:
        case WM_MOUSEWHEEL:
        case WM_MOUSEHWHEEL:
        case WM_SETFOCUS:
        case WM_KILLFOCUS:
        case WM_KEYDOWN:
        case WM_KEYUP:
        case WM_SYSKEYDOWN:
        case WM_SYSKEYUP:
        case WM_CHAR:
            return true;
        default:
            return false;
        }
    }
}

LRESULT WINAPI WndProc(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    // Escape dismisses the innermost dialog or search before it closes Settings.
    const bool escape = msg == WM_KEYDOWN && wParam == VK_ESCAPE;
    if (!escape && InputManager::HandleWindowMessage(msg, wParam, lParam)) return 0;

    Overlay* overlay = nullptr;
    const LONG_PTR ptr = GetWindowLongPtrW(hWnd, GWLP_USERDATA);
    if (ptr != 0) overlay = reinterpret_cast<Overlay*>(ptr);
    if (overlay && msg == WM_SETTINGCHANGE && wParam == SPI_SETWORKAREA && overlay->UsesDesktopWindow())
        overlay->UpdateWindowPosition(false);

    if (overlay && overlay->m_rmlUi && IsRmlInputMessage(msg) &&
        overlay->m_rmlUi->ProcessWindowMessage(hWnd, msg, wParam, lParam)) {
        return 0;
    }

    if (escape && InputManager::HandleWindowMessage(msg, wParam, lParam)) return 0;

    switch (msg) {
    case WM_SETCURSOR:
        if (overlay && overlay->m_rmlUi && LOWORD(lParam) == HTCLIENT && overlay->m_rmlUi->ApplyMouseCursor()) {
            return TRUE;
        }
        break;

    case WM_SIZE:
        if (overlay && overlay->m_frameConfig.second_monitor_mode && !overlay->m_setupWindow && !overlay->m_applyingWindowFrame) {
            if (wParam == SIZE_MINIMIZED || wParam == SIZE_MAXIMIZED) overlay->m_restoreDashboardPending = true;
            if (wParam == SIZE_RESTORED && std::exchange(overlay->m_restoreDashboardPending, false)) {
                overlay->UpdateWindowPosition(false);
                RECT client{};
                if (GetClientRect(hWnd, &client)) lParam = MAKELPARAM(client.right, client.bottom);
            }
        }
        if (wParam != SIZE_MINIMIZED && overlay) {
            const int width = static_cast<int>(LOWORD(lParam));
            const int height = static_cast<int>(HIWORD(lParam));
            if (width > 0 && height > 0) {
                overlay->m_pendingWidth.store(width, std::memory_order_relaxed);
                overlay->m_pendingHeight.store(height, std::memory_order_relaxed);
                overlay->m_resizePending.store(true, std::memory_order_release);
                if (!overlay->m_inSizeMove) overlay->SaveSecondMonitorWindowBounds();
            }
        }
        return 0;

    case WM_ENTERSIZEMOVE:
        if (overlay) overlay->m_inSizeMove = true;
        return 0;

    case WM_MOVE:
        // During a drag, save once on WM_EXITSIZEMOVE instead of rewriting config for every pixel.
        if (overlay && !overlay->m_inSizeMove) overlay->SaveSecondMonitorWindowBounds();
        return 0;

    case WM_EXITSIZEMOVE:
        if (overlay) {
            overlay->m_inSizeMove = false;
            if (overlay->m_frameConfig.second_monitor_mode && !overlay->m_setupWindow)
                overlay->UpdateWindowPosition(false);
        }
        return 0;

    case WM_DISPLAYCHANGE:
        if (overlay) overlay->UpdateWindowPosition(false);
        return 0;

    case WM_DPICHANGED:
        if (overlay) overlay->HandleDpiChanged(LOWORD(wParam), reinterpret_cast<const RECT*>(lParam));
        return 0;

    case WM_NCCALCSIZE:
        if (wParam && ((overlay && overlay->m_frameConfig.second_monitor_mode) ||
                       (!overlay && Config::ReadFlag(&ConfigData::second_monitor_mode)))) return 0;
        break;

    case WM_NCHITTEST:
        if (overlay && overlay->m_setupWindow) {
            const LRESULT hit = DefWindowProcW(hWnd, msg, wParam, lParam);
            if (hit != HTCLIENT) return hit;
            POINT pt{static_cast<int>(static_cast<short>(LOWORD(lParam))),
                     static_cast<int>(static_cast<short>(HIWORD(lParam)))};
            ScreenToClient(hWnd, &pt);
            RECT rect{};
            GetClientRect(hWnd, &rect);
            // Header doubles as the title bar; the Skip button on its right stays clickable.
            if (pt.y <= overlay->SetupWindowPixels(64.0f) &&
                pt.x < rect.right - overlay->SetupWindowPixels(150.0f)) return HTCAPTION;
            return HTCLIENT;
        }
        if (overlay && overlay->m_frameConfig.second_monitor_mode) {
            const LRESULT hit = DefWindowProcW(hWnd, msg, wParam, lParam);
            if (hit == HTCLIENT) {
                POINT pt{static_cast<int>(static_cast<short>(LOWORD(lParam))),
                         static_cast<int>(static_cast<short>(HIWORD(lParam)))};
                ScreenToClient(hWnd, &pt);
                RECT rect{};
                GetClientRect(hWnd, &rect);
                const int width = rect.right - rect.left;
                const int height = rect.bottom - rect.top;
                if (!IsZoomed(hWnd)) {
                    const int borderSize = static_cast<int>(8.0f * overlay->m_dpiScale);
                    if (pt.x <= borderSize && pt.y <= borderSize) return HTTOPLEFT;
                    if (pt.x >= width - borderSize && pt.y <= borderSize) return HTTOPRIGHT;
                    if (pt.x <= borderSize && pt.y >= height - borderSize) return HTBOTTOMLEFT;
                    if (pt.x >= width - borderSize && pt.y >= height - borderSize) return HTBOTTOMRIGHT;
                    if (pt.x <= borderSize) return HTLEFT;
                    if (pt.x >= width - borderSize) return HTRIGHT;
                    if (pt.y <= borderSize) return HTTOP;
                    if (pt.y >= height - borderSize) return HTBOTTOM;
                }
                if (overlay->m_rmlUi && overlay->m_rmlUi->IsDashboardCaption(pt.x, pt.y)) return HTCAPTION;
            }
            return hit;
        }
        break;

    case WM_TOGGLE_MODE:
        if (overlay) Config::Update([](ConfigData& c) { c.second_monitor_mode = !c.second_monitor_mode; });
        return 0;

    case WM_OPEN_SETTINGS:
        if (overlay) overlay->m_openSettingsRequested = true;
        return 0;

    case WM_RECOVER_DASHBOARD:
        if (overlay) overlay->m_recoverDashboardRequested = true;
        return 0;

    case WM_CANCEL_UPDATE:
        if (overlay) ExternalUpdaterLauncher::CancelUpdate(*overlay->m_state);
        return 0;

    case WM_OPEN_INSIGHTS:
        if (overlay && overlay->m_rmlUi) overlay->m_rmlUi->OpenInsights();
        return 0;

    case WM_OPEN_HISTORY:
        if (overlay && overlay->m_rmlUi) overlay->m_rmlUi->OpenHistory();
        return 0;
    case WM_OPEN_ACCOUNTS:
        if (overlay && overlay->m_rmlUi) overlay->m_rmlUi->OpenAccounts();
        return 0;

    case WM_GETMINMAXINFO:
        if ((overlay && overlay->m_frameConfig.second_monitor_mode && !overlay->m_setupWindow && !overlay->m_applyingWindowFrame) ||
            (!overlay && Config::ReadFlag(&ConfigData::second_monitor_mode))) {
            auto* mmi = reinterpret_cast<MINMAXINFO*>(lParam);
            float dpiScale = overlay ? overlay->m_dpiScale : 1.0f;
            if (!overlay) {
                using GetDpiForWindowFn = UINT(WINAPI*)(HWND);
                static HMODULE user32 = GetModuleHandleW(L"user32.dll");
                static auto getDpiForWindow = user32 ? reinterpret_cast<GetDpiForWindowFn>(GetProcAddress(user32, "GetDpiForWindow")) : nullptr;
                if (getDpiForWindow) dpiScale = static_cast<float>(getDpiForWindow(hWnd)) / 96.0f;
            }
            SIZE minimum = GetSecondMonitorMinimumSize(dpiScale);
            MONITORINFO monitor{sizeof(monitor)};
            if (GetMonitorInfoW(MonitorFromWindow(hWnd, MONITOR_DEFAULTTONEAREST), &monitor)) {
                const auto& work = monitor.rcWork;
                minimum.cx = std::min(minimum.cx, work.right - work.left);
                minimum.cy = std::min(minimum.cy, work.bottom - work.top);
                // WM_NCCALCSIZE removes the nonclient border, including on maximized windows.
                mmi->ptMaxPosition = {work.left - monitor.rcMonitor.left, work.top - monitor.rcMonitor.top};
                mmi->ptMaxSize = {work.right - work.left, work.bottom - work.top};
            }
            mmi->ptMinTrackSize = {minimum.cx, minimum.cy};
            return 0;
        }
        break;

    case WM_CLOSE:
    case WM_DESTROY:
        if (!s_isQuitting) {
            s_isQuitting = true;
            PostQuitMessage(0);
        }
        return 0;
    }

    return DefWindowProcW(hWnd, msg, wParam, lParam);
}

Overlay::Overlay(std::shared_ptr<UiState> state,
                 std::shared_ptr<DatabaseManager> dbManager,
                 std::shared_ptr<AccountManagerService> accounts,
                 std::shared_ptr<RemoteConfig> remoteConfig,
                 std::shared_ptr<Tournaments::TournamentScheduleService> tournamentService,
                 std::shared_ptr<TelemetryManager> telemetry,
                 std::shared_ptr<AccountClient> accountClient)
    : m_state(std::move(state)), m_dbManager(std::move(dbManager)), m_accounts(std::move(accounts)),
      m_accountClient(std::move(accountClient)), m_remoteConfig(std::move(remoteConfig)), m_tournamentService(std::move(tournamentService)), m_telemetry(std::move(telemetry)) {}

Overlay::~Overlay() {
    Shutdown();
}

bool Overlay::Initialize() {
    s_isQuitting = false;
    const HICON appIconBig = LoadAppIcon(32, 32);
    const HICON appIconSmall = LoadAppIcon(16, 16);

    m_window = std::make_unique<OverlayWindow>();
    if (!m_window->Create(appIconBig, appIconSmall, WndProc)) return false;

    m_hwnd = m_window->Handle();
    m_dpiScale = m_window->DpiScale();
    SetWindowLongPtrW(m_hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(this));
    AppShell::ProcessSetup::NotifyWindowReady();
    m_foreground = std::make_unique<ForegroundDetector>();
    m_foreground->Initialize(m_hwnd);

    m_trayIcon = std::make_unique<TrayIcon>(m_hwnd);
    if (!m_trayIcon->Initialize()) {
        std::cout << "[Tray] Tray icon failed to initialize. Continuing without tray icon.\n";
        m_trayIcon.reset();
    }

    m_frameConfig = Config::Read();
    m_lastSecondMonitorMode = m_frameConfig.second_monitor_mode;
    UpdateWindowStyle();
    UpdateWindowPosition();

    m_d3d11 = std::make_unique<D3D11Device>();
    for (int attempt = 0; !m_d3d11->Create(m_hwnd); ++attempt) {
        if (attempt == 9) return false;
        Sleep(kDeviceRetryMs);
    }
    UpdateWindowStyle();

    RECT client{};
    GetClientRect(m_hwnd, &client);
    const int width = std::max(client.right - client.left, 1L);
    const int height = std::max(client.bottom - client.top, 1L);

    m_rmlUi = std::make_unique<RmlUiController>(m_state, m_dbManager, m_accounts, m_remoteConfig, m_tournamentService, m_telemetry, m_accountClient);
    if (!m_rmlUi->Initialize(m_hwnd, m_d3d11->Device(), m_d3d11->Context(), width, height, m_dpiScale)) {
        std::cout << "[RmlUi] Failed to initialize UI.\n";
        return false;
    }
    SyncSetupWindow();

    m_timerPeriodSet = timeBeginPeriod(1) == TIMERR_NOERROR;
    if (m_setupWindow) ShowWindow(m_hwnd, SW_SHOW);
    return true;
}

void Overlay::UpdateWindowStyle() {
    if (!m_window) return;
    const bool compositionEnabled = !m_d3d11 || m_d3d11->DCompDevice() != nullptr;
    if (m_setupWindow) {
        m_window->ApplySetupFrame(SetupWindowPixels(680.0f), SetupWindowPixels(540.0f), compositionEnabled);
        return;
    }
    const bool interactiveOverlay = m_rmlUi && m_rmlUi->WantsInteraction();
    m_applyingWindowFrame = true;
    m_window->UpdateStyle(m_frameConfig.second_monitor_mode, interactiveOverlay, compositionEnabled);
    m_applyingWindowFrame = false;
}

int Overlay::SetupWindowPixels(float dp) const {
    return static_cast<int>(dp * m_dpiScale * RmlUiDetail::SanitizedUiScale(m_frameConfig.ui_scale) + 0.5f);
}

void Overlay::SyncSetupWindow() {
    const bool setup = m_rmlUi && m_rmlUi->IsOnboardingVisible();
    if (setup == m_setupWindow) return;
    m_setupWindow = setup;
    UpdateWindowStyle();
    if (!setup) UpdateWindowPosition();
    if (m_rmlUi) m_rmlUi->RequestRender();
}

void Overlay::RunLoop() {
    database::RenderThreadGuard renderThread;
    bool done = false;
    bool hadExplicitUi = false;
    bool wasRLActive = false;
    auto nextFrame = std::chrono::steady_clock::now();
    auto lastUiDataUpdate = nextFrame - std::chrono::milliseconds(100);
    uint64_t lastConfigRevision = Config::Revision();
    bool updateChecksConsented = Config::HasCurrentConsent(m_frameConfig);
    // The revision edge must survive iterations that never reach the UI update
    // below (window hidden, focus-transition delay, device revalidation).
    // Consuming it at read time would drop config commits made while hidden and
    // leave the controller rendering the previous mode's DOM.
    bool configDirty = false;
    const auto inputSignature = [this] {
        const auto& ui = m_state->ui;
        return std::tuple{ui.showOverlay, ui.showMenu, ui.showSessionView, ui.showGraphView, ui.h2hExpanded,
                          ui.dashboardLayoutEditMode, ui.showLifetimeGraph, ui.graphOffset};
    };
    auto lastInputSignature = inputSignature();
    ExternalUpdaterLauncher::PeriodicUpdateCheckPoll updateCheckPoll;
    bool trayUpdatePending = false;

    while (!done) {
        if (m_state->ui.appExitRequested) break;

        MSG msg{};
        // Bound each batch so continuous input cannot starve presentation.
        for (int i = 0; i < 64 && PeekMessageW(&msg, nullptr, 0U, 0U, PM_REMOVE); ++i) {
            if (msg.message == WM_QUIT) {
                done = true;
                break;
            }
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        if (done || m_state->ui.appExitRequested) break;

        if (m_deviceLostAt != 0) {
            if (GetTickCount64() < m_deviceRetryAt) {
                WaitForWindowInput(50);
                continue;
            }
            if (RetryLostDevice()) continue;
            ShowGraphicsError();
            break;
        }

        // Let discrete overlay shortcuts bypass the cap without mouse traffic resetting the deadline.
        const auto frameStart = std::chrono::steady_clock::now();
        if (frameStart < nextFrame && inputSignature() == lastInputSignature) {
            WaitForWindowInput(static_cast<DWORD>(std::chrono::ceil<std::chrono::milliseconds>(nextFrame - frameStart).count()));
            continue;
        }

        if (SDL_WasInit(SDL_INIT_GAMECONTROLLER | SDL_INIT_JOYSTICK) != 0) {
            SDL_Event event;
            while (SDL_PollEvent(&event)) {
            }
        }

        const uint64_t configRevision = Config::Revision();
        if (configRevision != lastConfigRevision) {
            m_frameConfig = Config::Read();
            updateChecksConsented = Config::HasCurrentConsent(m_frameConfig);
            lastConfigRevision = configRevision;
            configDirty = true;
        }
        if (m_consentHandler && updateChecksConsented) {
            const auto handler = std::move(m_consentHandler);
            m_consentHandler = nullptr;
            handler();
        }
        ExternalUpdaterLauncher::PollUpdatePreparation(*m_state, updateChecksConsented, m_frameConfig.enable_auto_updates);
        if (m_state->ui.appExitRequested) break;
        if (m_trayIcon && m_state->ui.updateDownloading != trayUpdatePending) {
            trayUpdatePending = m_state->ui.updateDownloading;
            m_trayIcon->SetUpdatePending(trayUpdatePending);
        }
        if (updateCheckPoll.Due(GetTickCount64(), updateChecksConsented)) {
            ExternalUpdaterLauncher::StartBackgroundUpdateCheck(
                m_state->status, ExternalUpdaterLauncher::BackgroundUpdateCheckReason::Periodic);
        }
        const bool configChanged = configDirty;
        if (m_frameConfig.second_monitor_mode != m_lastSecondMonitorMode) {
            m_lastSecondMonitorMode = m_frameConfig.second_monitor_mode;
            m_restoreDashboardPending = false;
            UpdateWindowStyle();
            UpdateWindowPosition();
        }

        const bool recoverDashboard = std::exchange(m_recoverDashboardRequested, false) && m_frameConfig.second_monitor_mode;
        if (recoverDashboard) RecoverDashboard();
        const bool isRLActive = m_foreground->IsRocketLeagueActive();
        const HWND cachedRlHwnd = m_foreground->CachedRocketLeagueWindow();
        if (cachedRlHwnd || !m_frameConfig.second_monitor_mode) m_showRecoveredDashboard = false;
        if (!UsesDesktopWindow()) m_window->FollowGameWindow(cachedRlHwnd);

        if (m_resizePending.exchange(false, std::memory_order_acq_rel)) {
            const int width = m_pendingWidth.load(std::memory_order_relaxed);
            const int height = m_pendingHeight.load(std::memory_order_relaxed);
            if (width > 0 && height > 0) ResizeSwapChain(width, height);
        } else if (m_dpiPending) {
            m_rmlUi->SetDpiScale(m_dpiScale);
        }
        m_dpiPending = false;

        if (m_deviceLostAt != 0) continue;
        if (!m_d3d11->RenderTargetView()) {
            HandleDeviceLost("missing render target", E_FAIL);
            continue;
        }

        const bool requestedSettings = std::exchange(m_openSettingsRequested, false);
        if (requestedSettings) m_rmlUi->OpenSettings();
        const bool explicitUi = m_rmlUi->HasExplicitUi();
        const bool activate = requestedSettings || recoverDashboard || (explicitUi && !hadExplicitUi);
        hadExplicitUi = explicitUi;

        bool shouldDraw = true;
        if (m_frameConfig.require_rl_focus) {
            shouldDraw = m_frameConfig.second_monitor_mode ? cachedRlHwnd != nullptr || m_showRecoveredDashboard : isRLActive;
        }
        if (!shouldDraw && m_rmlUi->WantsAttention()) shouldDraw = true;
        if (!shouldDraw) {
            if (IsWindowVisible(m_hwnd)) {
                if (lastInputSignature != inputSignature() || m_rmlUi->HasPendingInteractionUpdate()) {
                    m_rmlUi->Update(m_frameConfig, configChanged, lastConfigRevision);
                    lastInputSignature = inputSignature();
                    configDirty = false;
                }
                ShowWindow(m_hwnd, SW_HIDE);
            }
            wasRLActive = false;
            WaitForWindowInput(50);
            continue;
        }

        if (m_frameConfig.require_rl_focus && !m_frameConfig.second_monitor_mode && isRLActive && !wasRLActive &&
            m_d3d11 && m_d3d11->Device()) {
            const HRESULT deviceReason = m_d3d11->Device()->GetDeviceRemovedReason();
            if (deviceReason != S_OK) {
                std::cout << "[D3D11] Device unhealthy after Rocket League focus transition: 0x"
                          << std::hex << deviceReason << std::dec << "\n";
                HandleDeviceLost("Rocket League focus transition", deviceReason);
                continue;
            }
        }

        const bool wasVisible = IsWindowVisible(m_hwnd) != FALSE;
        if (!wasVisible) {
            UpdateWindowStyle();
            ShowWindow(m_hwnd, SW_SHOWNOACTIVATE);
            m_rmlUi->RequestRender();
            SetWindowPos(m_hwnd,
                         UsesDesktopWindow() ? HWND_NOTOPMOST : HWND_TOPMOST,
                         0, 0, 0, 0,
                         SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW | SWP_FRAMECHANGED);
            if (m_frameConfig.second_monitor_mode && isRLActive) {
                SetWindowPos(m_hwnd, HWND_TOP, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
            }
            UpdateWindow(m_hwnd);
        } else if (ShouldRaiseSecondMonitorWindow(m_frameConfig.second_monitor_mode, isRLActive, wasRLActive, true)) {
            SetWindowPos(m_hwnd, HWND_TOP, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
        }
        wasRLActive = isRLActive;

        // RmlUi layout/animation/rendering still runs every rendered frame, but
        // telemetry snapshots and DOM data reconciliation do not need to run at
        // 60-240 Hz. Ten updates per second is responsive for live stats and
        // removes a large amount of repeated map/string/allocation work. Config
        // commits are applied immediately regardless of this cadence.
        const auto uiNow = std::chrono::steady_clock::now();
        const int64_t uiNowMs = RmlUiDetail::SteadyNowMs();
        const auto nextVisibilityWakeMs = m_rmlUi->NextVisibilityWakeMs();
        const bool visibilityWakeDue = nextVisibilityWakeMs.has_value() && uiNowMs >= *nextVisibilityWakeMs;
        constexpr auto kUiDataInterval = std::chrono::milliseconds(100);
        const auto currentInputSignature = inputSignature();
        const bool inputChanged = currentInputSignature != lastInputSignature;
        if (configChanged || inputChanged || visibilityWakeDue || m_rmlUi->HasPendingInteractionUpdate() ||
            uiNow - lastUiDataUpdate >= kUiDataInterval) {
            m_rmlUi->Update(m_frameConfig, configChanged, lastConfigRevision);
            configDirty = false;
            lastUiDataUpdate = uiNow;
            lastInputSignature = currentInputSignature;
        }
        SyncSetupWindow();
        const bool needsInteract = m_rmlUi->WantsInteraction();
        const bool isClickThrough = (GetWindowLong(m_hwnd, GWL_EXSTYLE) & WS_EX_TRANSPARENT) != 0;
        if (needsInteract && isClickThrough) {
            LONG exStyle = GetWindowLong(m_hwnd, GWL_EXSTYLE);
            exStyle &= ~WS_EX_TRANSPARENT;
            SetWindowLong(m_hwnd, GWL_EXSTYLE, exStyle);
            SetWindowPos(m_hwnd,
                         UsesDesktopWindow() ? HWND_NOTOPMOST : HWND_TOPMOST,
                         0, 0, 0, 0,
                         SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_FRAMECHANGED);
        } else if (!needsInteract && !isClickThrough && !UsesDesktopWindow()) {
            LONG exStyle = GetWindowLong(m_hwnd, GWL_EXSTYLE);
            exStyle |= WS_EX_TRANSPARENT;
            SetWindowLong(m_hwnd, GWL_EXSTYLE, exStyle);
            SetWindowPos(m_hwnd, HWND_TOPMOST, 0, 0, 0, 0,
                         SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_FRAMECHANGED);
            if (isRLActive && cachedRlHwnd && GetForegroundWindow() == m_hwnd) SetForegroundWindow(cachedRlHwnd);
        }
        if (needsInteract && activate) {
            if (IsIconic(m_hwnd)) ShowWindow(m_hwnd, SW_RESTORE);
            SetForegroundWindow(m_hwnd);
        }

        const bool renderFrame = m_rmlUi->ShouldRender();
        if (renderFrame) {
            const float clearColor[4] = {0.0f, 0.0f, 0.0f, UsesDesktopWindow() ? 1.0f : 0.0f};
            m_d3d11->Context()->OMSetRenderTargets(1, m_d3d11->RenderTargetViewAddress(), nullptr);
            m_d3d11->Context()->ClearRenderTargetView(m_d3d11->RenderTargetView(), clearColor);
            m_rmlUi->Render();

            const UINT syncInterval = m_frameConfig.vsync ? 1U : 0U;
            const HRESULT presentHr = m_d3d11->SwapChain()->Present(syncInterval, 0);
            if (D3D11Device::IsDeviceLost(presentHr)) {
                HandleDeviceLost("Present", presentHr);
                continue;
            }
            if (FAILED(presentHr)) {
                std::cout << "[D3D11] Present failed: 0x" << std::hex << presentHr << std::dec << "\n";
            }
        }

        if (!m_frameConfig.vsync || !renderFrame) {
            const int frameCap = m_frameConfig.overlay_fps_cap > 0 ? m_frameConfig.overlay_fps_cap : 60;
            const auto interval = std::chrono::duration<double>(1.0 / frameCap);
            if (renderFrame)
                nextFrame = frameStart + std::chrono::duration_cast<std::chrono::steady_clock::duration>(interval);
            else
                WaitForWindowInput(static_cast<DWORD>(std::chrono::ceil<std::chrono::milliseconds>(interval).count()));
        }
    }
}

void Overlay::ShutdownBackgroundTasks() {
    if (m_rmlUi) {
        m_rmlUi->ShutdownBackgroundTasks();
    }
    if (m_trayIcon) {
        m_trayIcon->Shutdown();
        m_trayIcon.reset();
    }
}

void Overlay::Shutdown() {
    ShutdownBackgroundTasks();
    if (m_timerPeriodSet) {
        timeEndPeriod(1);
        m_timerPeriodSet = false;
    }
    if (m_foreground) {
        m_foreground->Shutdown();
        m_foreground.reset();
    }
    if (m_rmlUi) {
        m_rmlUi->Shutdown();
        m_rmlUi.reset();
    }
    if (m_d3d11) {
        m_d3d11->Shutdown();
        m_d3d11.reset();
    }
    if (m_window) {
        m_window->Destroy();
        m_window.reset();
    }
    m_hwnd = nullptr;
}

void Overlay::UpdateWindowPosition(bool resetSecondMonitorPlacement) {
    if (!m_window || !m_hwnd) return;
    if (m_setupWindow) {
        UpdateWindowStyle();
        return;
    }
    if (m_frameConfig.second_monitor_mode) {
        m_applyingWindowFrame = true;
        m_window->PositionDashboard(m_frameConfig, resetSecondMonitorPlacement);
        m_applyingWindowFrame = false;
        if (!resetSecondMonitorPlacement || m_frameConfig.second_monitor_has_bounds)
            SaveSecondMonitorWindowBounds(true);
    } else {
        m_window->FollowGameWindow(m_foreground->CachedRocketLeagueWindow(), true);
    }
}

void Overlay::RecoverDashboard() {
    m_applyingWindowFrame = true;
    m_restoreDashboardPending = false;
    if (IsIconic(m_hwnd)) ShowWindow(m_hwnd, SW_RESTORE);
    if (IsZoomed(m_hwnd)) ShowWindow(m_hwnd, SW_RESTORE);
    if (m_setupWindow) {
        m_window->ApplySetupFrame(SetupWindowPixels(680.0f), SetupWindowPixels(540.0f),
                                  m_d3d11->DCompDevice() != nullptr, true);
    } else {
        m_window->CenterDashboardOnPrimary();
        m_showRecoveredDashboard = true;
    }
    m_applyingWindowFrame = false;
    SaveSecondMonitorWindowBounds(true);
    m_rmlUi->RequestRender();
}

void Overlay::SaveSecondMonitorWindowBounds(bool force) {
    if (!m_hwnd || m_applyingWindowFrame || m_restoreDashboardPending || m_setupWindow || IsIconic(m_hwnd) || IsZoomed(m_hwnd)) return;
    if (!force && GetForegroundWindow() != m_hwnd && (GetAsyncKeyState(VK_LBUTTON) & 0x8000) == 0) return;

    const ConfigData& config = m_frameConfig;
    if (!config.second_monitor_mode) return;

    RECT rect{};
    if (!GetWindowRect(m_hwnd, &rect)) return;
    const int x = rect.left;
    const int y = rect.top;
    const int width = rect.right - rect.left;
    const int height = rect.bottom - rect.top;
    if (width <= 0 || height <= 0) return;
    if (config.second_monitor_has_bounds && config.second_monitor_x == x && config.second_monitor_y == y &&
        config.second_monitor_w == width && config.second_monitor_h == height) return;

    Config::Update([=](ConfigData& c) {
        c.second_monitor_has_bounds = true;
        c.second_monitor_x = x;
        c.second_monitor_y = y;
        c.second_monitor_w = width;
        c.second_monitor_h = height;
    });
}

void Overlay::HandleDpiChanged(UINT dpi, const RECT* suggestedRect) {
    if (dpi == 0) return;
    m_dpiScale = static_cast<float>(dpi) / 96.0f;
    if (m_dpiScale < 0.5f) m_dpiScale = 1.0f;
    if (m_window) m_window->SetDpiScale(m_dpiScale);

    // The suggested size preserves logical dimensions, not full monitor coverage.
    if (m_setupWindow && !m_applyingWindowFrame) {
        UpdateWindowStyle();
    } else if (m_frameConfig.second_monitor_mode && !m_applyingWindowFrame && suggestedRect &&
               !IsIconic(m_hwnd) && !IsZoomed(m_hwnd)) {
        m_applyingWindowFrame = true;
        if (!m_window->PositionDashboardBounds(*suggestedRect)) m_window->CenterDashboardOnPrimary();
        m_applyingWindowFrame = false;
        if (!m_inSizeMove) SaveSecondMonitorWindowBounds(true);
    }
    // WM_SIZE may still be in flight. Reflow once with the final dimensions.
    m_dpiPending = true;
}

void Overlay::ResizeSwapChain(int width, int height) {
    if (!m_d3d11) return;
    const HRESULT hr = m_d3d11->ResizeBuffers(width, height);
    if (D3D11Device::NeedsRecovery(hr, m_d3d11->RenderTargetView() != nullptr)) {
        HandleDeviceLost("ResizeBuffers", hr);
        return;
    }
    if (FAILED(hr)) {
        std::cout << "[D3D11] Resize failed for " << width << "x" << height << ": 0x" << std::hex << hr << std::dec << "\n";
    } else if (m_rmlUi) {
        m_rmlUi->Resize(width, height, m_dpiScale);
    }
}

bool Overlay::RecreateD3DDevice() {
    if (!m_hwnd || !m_d3d11) return false;

    if (m_rmlUi) m_rmlUi->Shutdown();
    m_d3d11->Shutdown();
    if (!m_d3d11->Create(m_hwnd)) {
        std::cout << "[D3D11] Failed to recreate D3D device.\n";
        return false;
    }
    UpdateWindowStyle();

    RECT client{};
    GetClientRect(m_hwnd, &client);
    const int width = std::max(client.right - client.left, 1L);
    const int height = std::max(client.bottom - client.top, 1L);
    if (!m_rmlUi) m_rmlUi = std::make_unique<RmlUiController>(m_state, m_dbManager, m_accounts, m_remoteConfig, m_tournamentService, m_telemetry, m_accountClient);
    if (!m_rmlUi->Initialize(m_hwnd, m_d3d11->Device(), m_d3d11->Context(), width, height, m_dpiScale)) {
        std::cout << "[RmlUi] Failed to reinitialize UI after D3D device recreation.\n";
        return false;
    }
    m_rmlUi->RecheckInterruptedSetup();
    m_rmlUi->RequestRender();
    return true;
}

void Overlay::HandleDeviceLost(const char* reason, HRESULT hr) {
    const char* errorName = "Unknown";
    if (hr == DXGI_ERROR_DEVICE_REMOVED)
        errorName = "DXGI_ERROR_DEVICE_REMOVED";
    else if (hr == DXGI_ERROR_DEVICE_RESET)
        errorName = "DXGI_ERROR_DEVICE_RESET";
    else if (hr == DXGI_ERROR_DEVICE_HUNG)
        errorName = "DXGI_ERROR_DEVICE_HUNG";
    else if (hr == DXGI_ERROR_DRIVER_INTERNAL_ERROR)
        errorName = "DXGI_ERROR_DRIVER_INTERNAL_ERROR";

    std::cout << "[D3D11] Device lost (" << errorName << ") during " << reason
              << ": 0x" << std::hex << hr << std::dec << ". Recreating device.\n";
    if (RecreateD3DDevice()) {
        std::cout << "[D3D11] Device recreated successfully.\n";
        return;
    }
    std::cout << "[D3D11] Device recreation failed; retrying.\n";
    // A half-initialized controller must not receive window messages while waiting.
    m_rmlUi.reset();
    m_deviceLostAt = GetTickCount64();
    m_deviceRetryAt = m_deviceLostAt + kDeviceRetryMs;
}

bool Overlay::RetryLostDevice() {
    if (RecreateD3DDevice()) {
        std::cout << "[D3D11] Device recovered after " << GetTickCount64() - m_deviceLostAt << " ms.\n";
        m_deviceLostAt = 0;
        return true;
    }
    m_rmlUi.reset();
    const ULONGLONG now = GetTickCount64();
    m_deviceRetryAt = now + kDeviceRetryMs;
    return now - m_deviceLostAt < kDeviceRecoveryMs;
}

void Overlay::ShowGraphicsError() {
    MessageBoxW(nullptr,
                L"OmniStats could not use your graphics card, so it has to close.\n\n"
                L"Start OmniStats again. If this keeps happening, restart your PC or update your graphics driver.",
                L"OmniStats graphics error", MB_OK | MB_ICONERROR | MB_SETFOREGROUND);
}
