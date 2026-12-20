#include "ui/window/ForegroundDetector.hpp"
#include "platform/KeyPressSimulator.hpp"

namespace {
    HWND FindRocketLeagueWindow() {
        if (HWND hwnd = FindWindowA("LaunchUnrealUWindowsClient", nullptr); IsRocketLeagueWindow(hwnd)) return hwnd;
        for (const char* title : {"Rocket League (64-bit, DX11)", "Rocket League (32-bit, DX11)", "Rocket League"}) {
            if (HWND hwnd = FindWindowA(nullptr, title); IsRocketLeagueWindow(hwnd)) return hwnd;
        }
        return nullptr;
    }
}

bool IsRocketLeagueWindow(std::string_view className, std::string_view windowTitle) {
    if (className == "LaunchUnrealUWindowsClient") {
        return true;
    }
    const bool browserOrExplorer = className.find("Chrome") != std::string_view::npos ||
                                   className.find("Mozilla") != std::string_view::npos ||
                                   className.find("IEFrame") != std::string_view::npos ||
                                   className.find("CabinetWClass") != std::string_view::npos;
    if (!browserOrExplorer) {
        if (windowTitle == "Rocket League (64-bit, DX11)" ||
            windowTitle == "Rocket League (32-bit, DX11)" ||
            windowTitle == "Rocket League") {
            return true;
        }
    }
    return false;
}

ForegroundKind ClassifyForegroundWindow(
    std::string_view className,
    std::string_view windowTitle,
    bool isOverlayHwnd,
    bool isCachedRlHwnd) {
    if (isOverlayHwnd) {
        return ForegroundKind::Overlay;
    }
    if (isCachedRlHwnd) {
        return ForegroundKind::RocketLeague;
    }
    if (IsRocketLeagueWindow(className, windowTitle)) {
        return ForegroundKind::RocketLeague;
    }
    return ForegroundKind::Other;
}

void ForegroundDetector::Initialize(HWND overlayHwnd) {
    Shutdown();
    m_overlayHwnd = overlayHwnd;
    m_lastFindWindow = std::chrono::steady_clock::now();
    m_cachedRlHwnd = FindRocketLeagueWindow();
    SyncForeground();
}

void ForegroundDetector::Shutdown() {
    m_overlayHwnd = nullptr;
    m_cachedRlHwnd = nullptr;
    m_lastFindWindow = {};
    m_lastForegroundHwnd = nullptr;
    m_foregroundKind = ForegroundKind::None;
    m_isRLActive = false;
    m_lastExternalForegroundWasRL = false;
}

void ForegroundDetector::SyncForeground() {
    // EVENT_SYSTEM_FOREGROUND hooks miss activations the overlay itself causes, so poll the live foreground.
    const HWND fg = GetForegroundWindow();
    if (fg == m_lastForegroundHwnd) return;
    m_lastForegroundHwnd = fg;
    UpdateFromHwnd(fg);
}

bool ForegroundDetector::IsRocketLeagueActive() noexcept {
    SyncForeground();
    const HWND rlHwnd = CachedRocketLeagueWindow();
    const bool unavailable = !rlHwnd || IsIconic(rlHwnd);
    m_isRLActive = ResolveRocketLeagueFocus(m_foregroundKind, unavailable, m_lastExternalForegroundWasRL);
    return m_isRLActive;
}

HWND ForegroundDetector::CachedRocketLeagueWindow() noexcept {
    if (m_cachedRlHwnd && !IsWindow(m_cachedRlHwnd)) {
        m_cachedRlHwnd = nullptr;
        if (m_foregroundKind == ForegroundKind::RocketLeague) {
            m_foregroundKind = ForegroundKind::None;
        }
    }
    const auto now = std::chrono::steady_clock::now();
    if (!m_cachedRlHwnd &&
        std::chrono::duration_cast<std::chrono::seconds>(now - m_lastFindWindow).count() >= 2) {
        m_lastFindWindow = now;
        m_cachedRlHwnd = FindRocketLeagueWindow();
    }
    return m_cachedRlHwnd;
}

void ForegroundDetector::UpdateFromHwnd(HWND fg) {
    if (!fg) {
        m_foregroundKind = ForegroundKind::None;
        m_isRLActive = ResolveRocketLeagueFocus(ForegroundKind::None, true, m_lastExternalForegroundWasRL);
        return;
    }

    const bool isCachedRL = (m_cachedRlHwnd && fg == m_cachedRlHwnd);
    const bool isOverlay = (fg == m_overlayHwnd);

    char className[256]{};
    wchar_t wideTitle[256]{};
    char title[256]{};
    GetClassNameA(fg, className, sizeof(className));
    GetWindowTextW(fg, wideTitle, static_cast<int>(sizeof(wideTitle) / sizeof(wideTitle[0])));
    WideCharToMultiByte(CP_ACP, 0, wideTitle, -1, title, static_cast<int>(sizeof(title)), nullptr, nullptr);

    ForegroundKind kind = ClassifyForegroundWindow(className, title, isOverlay, isCachedRL);
    if (kind == ForegroundKind::RocketLeague && !isCachedRL && !IsRocketLeagueWindow(fg))
        kind = ForegroundKind::Other;

    bool rlUnavailable = !m_cachedRlHwnd || !IsWindow(m_cachedRlHwnd) || IsIconic(m_cachedRlHwnd);
    if (kind == ForegroundKind::RocketLeague) {
        m_cachedRlHwnd = fg;
        rlUnavailable = IsIconic(fg) != FALSE;
    }

    m_foregroundKind = kind;
    m_isRLActive = ResolveRocketLeagueFocus(kind, rlUnavailable, m_lastExternalForegroundWasRL);
}
