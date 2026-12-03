#pragma once
#include <windows.h>
#include <memory>
#include <cstdint>
#include <functional>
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

    static void HandleHotKeyAction(
        SessionState& state,
        int hotKeyId,
        bool showExtraPlaylists,
        bool graphDefaultLifetime,
        TelemetryManager* telemetry);

    InputManager(std::shared_ptr<SessionState> state, std::shared_ptr<TelemetryManager> telemetry = nullptr);
    ~InputManager();

    enum class StopResult { Stopped,
                            TimedOut };

    // Lifecycle methods run on the window's message-pump thread.
    void Start();
    StopResult Stop();
    static bool HandleWindowMessage(UINT msg, WPARAM wParam, LPARAM lParam);

  private:
    friend class InputManagerShutdownTest;
    struct WorkerState;

    InputManager(std::shared_ptr<SessionState> state, std::shared_ptr<TelemetryManager> telemetry,
                 std::function<void()> beforeGamepadScan);

    static void KeyboardThreadLoop(std::shared_ptr<WorkerState> workers);
    static void GamepadThreadLoop(std::shared_ptr<WorkerState> workers);
    static void CALLBACK OnOwnerTimer(HWND, UINT, UINT_PTR timerId, DWORD);
#if OMNISTATS_ENABLE_LOW_LEVEL_HOOK
    static LRESULT CALLBACK LowLevelKeyboardProc(int nCode, WPARAM wParam, LPARAM lParam);
#endif
    void PublishBindings();
    void ApplyPendingEffects();

    std::shared_ptr<WorkerState> m_workers;
    std::thread m_keyboardThread;
    std::thread m_gamepadThread;
    UINT_PTR m_ownerTimer = 0;
    uint64_t m_cachedConfigRevision = UINT64_MAX;
    StopResult m_stopResult = StopResult::Stopped;
    static inline thread_local InputManager* g_instance = nullptr;
};
