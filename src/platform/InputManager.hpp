#pragma once
#include <windows.h>
#include "platform/OverlayHoldState.hpp"
#include <memory>
#include <cstdint>
#include <functional>
#include <stop_token>
#include <thread>
#include <string_view>
#include <vector>

class UiState;
struct ConfigData;
struct ControllerDevice;

namespace InputBindings {
    struct GlobalMenu {
        int key = -1;
        int id = 0;

        template <class Acquire, class Release>
        bool Replace(int requested, Acquire acquire, Release release) {
            if (requested == key) return true;
            const int nextId = id == 1 ? 2 : 1;
            if (requested != -1 && (requested < VK_F1 || requested > VK_F24 ||
                                    !acquire(nextId, MOD_CONTROL | MOD_SHIFT | MOD_NOREPEAT, requested)))
                return false;
            if (key != -1) release(id);
            key = requested;
            id = nextId;
            return true;
        }
    };

    struct KeyEdge {
        int previous = -1;
        bool held = false;

        bool Pressed(int key, bool down, bool allowed) {
            const bool pressed = allowed && key > 0 && key == previous && down && !held;
            previous = key;
            held = down;
            return pressed;
        }
    };

    int SelectDevice(const std::vector<ControllerDevice>& devices, std::string_view preferred,
                     const std::function<bool(int)>& open);
    void SwitchProfile(ConfigData& config, const ControllerDevice& device);
    bool ApplyDevice(UiState& state, const ControllerDevice* device);
}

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
        HotKeyPanLeft = 6,
        HotKeyPanRight = 7,
        HotKeyLifetimeGraph = 8,
    };

    InputManager(std::shared_ptr<UiState> state, std::shared_ptr<TelemetryManager> telemetry = nullptr);
    ~InputManager();

    enum class StopResult { Stopped,
                            TimedOut };

    // Lifecycle methods run on the window's message-pump thread.
    void Start();
    StopResult Stop();
    static bool HandleWindowMessage(UINT msg, WPARAM wParam, LPARAM lParam);
    static bool SetGlobalMenuKey(int key);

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
                             Game,
                             Overlay,
                             Graph };

    InputManager(std::shared_ptr<UiState> state, std::shared_ptr<TelemetryManager> telemetry,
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
    std::shared_ptr<UiState> m_state;
    std::shared_ptr<TelemetryManager> m_telemetry;
    std::thread m_keyboardThread;
    std::thread m_gamepadThread;
    HWND m_window = nullptr;
    bool m_sdlStarted = false;
    InputBindings::GlobalMenu m_globalMenu;
    int m_requestedGlobalKey = -1;
    OverlayHoldState m_overlayHolds;
    bool m_graphDefaultLifetime = false;
    uint64_t m_cachedConfigRevision = UINT64_MAX;
    StopResult m_stopResult = StopResult::Stopped;
    static inline thread_local InputManager* g_instance = nullptr;
};
