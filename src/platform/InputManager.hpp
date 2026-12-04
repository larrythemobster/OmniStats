#pragma once
#include <windows.h>
#include "platform/OverlayHoldState.hpp"
#include <memory>
#include <cstdint>
#include <functional>
#include <stop_token>
#include <thread>

class SessionState;

#ifndef OMNISTATS_ENABLE_LOW_LEVEL_HOOK
#define OMNISTATS_ENABLE_LOW_LEVEL_HOOK 0
#endif

class TelemetryManager;

class InputManager {
  public:
    enum HotKeyId : int {
        HotKeyMenu = 1,
        HotKeyCycle = 2,
        HotKeyExpand = 3,
        HotKeySession = 4,
        HotKeyDashboardEdit = 5,
        HotKeyPanLeft = 6,
        HotKeyPanRight = 7,
        HotKeyLifetimeGraph = 8,
    };

    InputManager(std::shared_ptr<SessionState> state, std::shared_ptr<TelemetryManager> telemetry = nullptr);
    ~InputManager();

    enum class StopResult { Stopped,
                            TimedOut };

    // Lifecycle methods run on the window's message-pump thread.
    void Start();
    StopResult Stop();
    static bool HandleWindowMessage(UINT msg, WPARAM wParam, LPARAM lParam);

  private:
    friend class InputManagerActionTest;
    friend class RmlUiControllerStateTest;
    friend class InputManagerShutdownTest;
    struct WorkerState;
    using WorkerHook = std::function<void(const WorkerState&, std::stop_token)>;

    enum : UINT {
        HotKeyMessage = WM_APP + 0x100,
        OverlayHoldMessage,
        RefreshOverlayMessage,
        CaptureKeyMessage,
        ControllerButtonsMessage,
        ControllerStatusMessage,
    };
    enum class HotKeyScope { Always,
                             Overlay,
                             Graph };
    static constexpr int EscapeHotKey = 0;

    InputManager(std::shared_ptr<SessionState> state, std::shared_ptr<TelemetryManager> telemetry,
                 WorkerHook beforeKeyboardLoop, WorkerHook beforeGamepadScan);

    static void KeyboardThreadLoop(std::shared_ptr<WorkerState> workers);
    static void GamepadThreadLoop(std::shared_ptr<WorkerState> workers);
    static LRESULT CALLBACK WindowProc(HWND window, UINT msg, WPARAM wParam, LPARAM lParam);
    static bool PostHotKey(const WorkerState& worker, int id, HotKeyScope scope = HotKeyScope::Always);
#if OMNISTATS_ENABLE_LOW_LEVEL_HOOK
    static LRESULT CALLBACK LowLevelKeyboardProc(int nCode, WPARAM wParam, LPARAM lParam);
#endif
    void StartMessageWindow();
    void PublishBindings();
    void RefreshOverlay();

    std::shared_ptr<WorkerState> m_workers;
    std::shared_ptr<TelemetryManager> m_telemetry;
    std::thread m_keyboardThread;
    std::thread m_gamepadThread;
    HWND m_window = nullptr;
    bool m_sdlStarted = false;
    OverlayHoldState m_overlayHolds;
    bool m_showExtraPlaylists = true;
    bool m_graphDefaultLifetime = false;
    uint64_t m_cachedConfigRevision = UINT64_MAX;
    StopResult m_stopResult = StopResult::Stopped;
    static inline thread_local InputManager* g_instance = nullptr;
};
