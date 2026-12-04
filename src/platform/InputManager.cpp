#include "platform/InputManager.hpp"
#include "core/config/Config.hpp"
#include "core/state/LiveMatchStore.hpp"
#include "core/state/SessionState.hpp"
#include "network/telemetry/TelemetryManager.hpp"
#define SDL_MAIN_HANDLED
#include <SDL2/SDL.h>
#include <iostream>
#include <chrono>
#include <algorithm>
#include <array>
#include <atomic>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <stop_token>
#include <string>
#include <system_error>

namespace {
    constexpr int STICK_DEADZONE = 20000;
    constexpr int GAMEPAD_STICK_LS_UP = 22;
    constexpr int GAMEPAD_STICK_LS_DOWN = 23;
    constexpr int GAMEPAD_STICK_LS_LEFT = 24;
    constexpr int GAMEPAD_STICK_LS_RIGHT = 25;
    constexpr int GAMEPAD_STICK_RS_UP = 26;
    constexpr int GAMEPAD_STICK_RS_DOWN = 27;
    constexpr int GAMEPAD_STICK_RS_LEFT = 28;
    constexpr int GAMEPAD_STICK_RS_RIGHT = 29;
    constexpr int MAX_TRACKED_BUTTONS = 35;
    constexpr auto SDL_INPUT_FLAGS = SDL_INIT_GAMECONTROLLER | SDL_INIT_JOYSTICK;
    constexpr auto STOP_TIMEOUT = std::chrono::seconds(2);

    enum class Action : size_t { Overlay,
                                 Cycle,
                                 Expand,
                                 Session,
                                 Menu,
                                 PanLeft,
                                 PanRight,
                                 Lifetime,
                                 Count };

    struct Binding {
        int key = -1;
        int button = -1;
        bool raw = false;
        int rawButton = -1;
    };

    struct BindingSnapshot {
        std::array<Binding, static_cast<size_t>(Action::Count)> bindings{};

        const Binding& operator[](Action action) const {
            return bindings[static_cast<size_t>(action)];
        }
        Binding& operator[](Action action) {
            return bindings[static_cast<size_t>(action)];
        }
    };

    struct CallStatus {
        std::atomic<const char*> current{"starting"};

        template <class Function, class... Args>
        decltype(auto) Run(const char* name, Function function, Args... args) {
            struct Restore {
                std::atomic<const char*>& current;
                const char* previous;
                ~Restore() {
                    current.store(previous, std::memory_order_relaxed);
                }
            } restore{current, current.load(std::memory_order_relaxed)};
            current.store(name, std::memory_order_relaxed);
            return function(args...);
        }
    };

    bool JoinUntil(std::thread& thread, std::chrono::steady_clock::time_point deadline,
                   const char* name, const CallStatus& status) {
        if (!thread.joinable()) return true;
        const auto remaining = std::chrono::ceil<std::chrono::milliseconds>(
            deadline - std::chrono::steady_clock::now());
        const DWORD waitMs = remaining.count() > 0 ? static_cast<DWORD>(remaining.count()) : 0;
        if (WaitForSingleObject(thread.native_handle(), waitMs) == WAIT_OBJECT_0) {
            thread.join();
            return true;
        }
        std::cout << "[InputManager] " << name << " thread did not stop before the deadline ("
                  << status.current.load(std::memory_order_relaxed) << "); detaching.\n";
        thread.detach();
        return false;
    }

    bool IsRocketLeagueForeground() {
        HWND foreground = GetForegroundWindow();
        if (!foreground) {
            return false;
        }

        char className[256] = {0};
        if (GetClassNameA(foreground, className, sizeof(className)) > 0 &&
            std::strcmp(className, "LaunchUnrealUWindowsClient") == 0) {
            return true;
        }

        char windowTitle[256] = {0};
        DWORD_PTR textLength = 0;
        if (SendMessageTimeoutA(foreground, WM_GETTEXT, sizeof(windowTitle),
                                reinterpret_cast<LPARAM>(windowTitle),
                                SMTO_ABORTIFHUNG | SMTO_BLOCK, 50, &textLength) == 0 ||
            textLength == 0) {
            return false;
        }

        return std::strcmp(windowTitle, "Rocket League (64-bit, DX11)") == 0 ||
               std::strcmp(windowTitle, "Rocket League (32-bit, DX11)") == 0 ||
               std::strcmp(windowTitle, "Rocket League") == 0;
    }

    void ToggleDashboardEditMode(SessionState& state) {
        const bool current = state.ui.dashboardLayoutEditMode.load();
        state.ui.dashboardLayoutEditMode.store(!current);
        if (current) {
            Config::RequestSave();
        } else {
            Config::Update([](ConfigData& c) { c.overlay_layout.toolboxOpen = false; });
        }
    }

    void ToggleSettingsMenu(SessionState& state) {
        const bool showMenu = !state.ui.showMenu.load();
        state.ui.showMenu = showMenu;
        const bool wasEditing = state.ui.dashboardLayoutEditMode.exchange(false);
        if (!showMenu && wasEditing) Config::RequestSave();
    }

    void HandleEscape(SessionState& state) {
        const bool wasEditing = state.ui.dashboardLayoutEditMode.exchange(false);
        state.ui.showMenu = false;
        state.ui.showOverlay = false;
        if (wasEditing) Config::RequestSave();
    }

    MmrCategory NextMmrCategory(MmrCategory current, bool showExtraPlaylists) {
        if (current == MmrCategory::Best)
            return MmrCategory::OneVOne;
        if (current == MmrCategory::OneVOne)
            return MmrCategory::TwoVTwo;
        if (current == MmrCategory::TwoVTwo)
            return MmrCategory::ThreeVThree;
        if (current == MmrCategory::ThreeVThree)
            return showExtraPlaylists ? MmrCategory::Hoops : MmrCategory::Casual;
        if (current == MmrCategory::Hoops)
            return showExtraPlaylists ? MmrCategory::Rumble : MmrCategory::Casual;
        if (current == MmrCategory::Rumble)
            return showExtraPlaylists ? MmrCategory::Dropshot : MmrCategory::Casual;
        if (current == MmrCategory::Dropshot)
            return showExtraPlaylists ? MmrCategory::SnowDay : MmrCategory::Casual;
        if (current == MmrCategory::SnowDay)
            return showExtraPlaylists ? MmrCategory::Heatseeker : MmrCategory::Casual;
        if (current == MmrCategory::Heatseeker)
            return MmrCategory::Casual;
        if (current == MmrCategory::Casual)
            return MmrCategory::Tourny;
        return MmrCategory::Best;
    }

    MmrCategory NextGraphMmrCategory(MmrCategory current, bool showExtraPlaylists) {
        MmrCategory next = NextMmrCategory(current, showExtraPlaylists);
        return next == MmrCategory::Best ? MmrCategory::OneVOne : next;
    }

    void CycleMmrCategory(SessionState& state) {
        const auto config = Config::Read();
        const auto match = state.liveMatch->GetSnapshot();
        auto& ui = state.ui;
        ui.UpdateRankCategories(config, *match);
        const auto nextRoster = NextMmrCategory(ui.rosterMmrCategory, config.show_extra_playlists);
        const auto nextGraph = NextGraphMmrCategory(ui.graphMmrCategory, config.show_extra_playlists);
        ui.SelectRosterCategory(nextRoster, match->activeMatchGeneration);
        ui.SelectGraphCategory(nextGraph, match->activeMatchGeneration);
        Config::Update([=](ConfigData& config) {
            config.mmr_category = MmrCategoryToString(nextRoster);
            if (!config.graph_follow_current_playlist) config.graph_mmr_category = MmrCategoryToString(nextGraph);
        });
    }

    void PanGraph(SessionState& state, int direction) {
        if (direction == 0) return;
        int total = 0;
        const auto history = state.history.GetSnapshot();
        if (history->showLifetimeGraph) {
            total = state.ui.lifetimeGraphPointCount.load(std::memory_order_relaxed);
        } else {
            const auto playlist = MmrCategoryToString(state.ui.graphMmrCategory);
            const auto* account = history->graphAccount.empty() ? history.get() : history->FindAccountHistory(history->graphAccount);
            if (account && (history->graphAccount.empty() || !history->mmrOwnerPrimaryId.empty())) {
                if (const auto* series = account->FindPlaylist(playlist))
                    total = static_cast<int>(series->samples.size());
            }
        }
        constexpr int kVisibleMatches = 25;
        if (total <= kVisibleMatches) return;
        const int maxOffset = total - kVisibleMatches;
        constexpr int step = 5;
        const int currentOffset = state.ui.graphOffset.load();
        const int newOffset = std::clamp(currentOffset - direction * step, 0, maxOffset);
        state.ui.graphOffset.store(newOffset);
    }

    void ExpandActiveView(SessionState& state, bool graphDefaultLifetime, TelemetryManager* telemetry) {
        if (state.ui.showSessionView.load()) {
            if (!state.ui.showGraphView.load()) {
                state.ui.showGraphView.store(true);
                state.history.SetShowLifetimeGraph(graphDefaultLifetime);
                state.ui.graphOffset.store(0);
                if (telemetry) telemetry->RecordMilestone(TelemetryManager::Milestone::MmrGraphView);
            } else if (state.history.GetSnapshot()->showLifetimeGraph == graphDefaultLifetime) {
                state.history.SetShowLifetimeGraph(!graphDefaultLifetime);
                state.ui.graphOffset.store(0);
            } else {
                state.ui.showGraphView.store(false);
                state.history.SetShowLifetimeGraph(graphDefaultLifetime);
                state.ui.graphOffset.store(0);
            }
        } else if (state.ui.showOverlay.load()) {
            state.ui.h2hExpanded = !state.ui.h2hExpanded;
        }
    }

    void ToggleSessionView(SessionState& state, bool graphDefaultLifetime) {
        const bool showSessionView = !state.ui.showSessionView.load();
        state.ui.showSessionView.store(showSessionView);
        if (!showSessionView) {
            state.ui.showGraphView.store(false);
            state.history.SetShowLifetimeGraph(graphDefaultLifetime);
            state.ui.graphOffset.store(0);
        }
    }

    // Switches every graph between this session and lifetime history without
    // opening or closing any card.
    void ToggleLifetimeGraph(SessionState& state) {
        state.history.Mutate([](auto& history) { history.showLifetimeGraph = !history.showLifetimeGraph; });
        state.ui.graphOffset.store(0);
    }
    void PerformHotKeyAction(SessionState& state, int id, bool graphDefaultLifetime, TelemetryManager* telemetry) {
        switch (id) {
        case InputManager::HotKeyMenu:
            ToggleSettingsMenu(state);
            break;
        case InputManager::HotKeyCycle:
            CycleMmrCategory(state);
            break;
        case InputManager::HotKeyExpand:
            ExpandActiveView(state, graphDefaultLifetime, telemetry);
            break;
        case InputManager::HotKeySession:
            ToggleSessionView(state, graphDefaultLifetime);
            break;
        case InputManager::HotKeyDashboardEdit:
            if (state.ui.showMenu.load()) ToggleDashboardEditMode(state);
            break;
        case InputManager::HotKeyPanLeft:
            PanGraph(state, -1);
            break;
        case InputManager::HotKeyPanRight:
            PanGraph(state, 1);
            break;
        case InputManager::HotKeyLifetimeGraph:
            ToggleLifetimeGraph(state);
            break;
        }
    }
} // namespace

struct InputManager::WorkerState {
    WorkerState(std::shared_ptr<SessionState> state, WorkerHook beforeKeyboardLoop, WorkerHook beforeGamepadScan)
        : state(std::move(state)), beforeKeyboardLoop(std::move(beforeKeyboardLoop)),
          beforeGamepadScan(std::move(beforeGamepadScan)) {}

    const std::shared_ptr<SessionState> state;
    const WorkerHook beforeKeyboardLoop;
    const WorkerHook beforeGamepadScan;
    HWND window = nullptr;
    std::shared_ptr<WorkerState> retainedOnTimeout;
    std::stop_source stop;
    std::atomic<DWORD> keyboardThreadId{0};
    CallStatus keyboardCall;
    CallStatus gamepadCall;
    std::mutex bindingsMutex;
    BindingSnapshot bindings;
    std::condition_variable_any gamepadWake;
    std::mutex gamepadWakeMutex;
    struct ControllerStatus {
        std::string name;
        bool mapped = false;
        bool connected = false;
    };
    std::mutex controllerStatusMutex;
    ControllerStatus controllerStatus;
    std::atomic<bool> requestedOverlayVisible{false};
    std::atomic_flag overlayRefreshPending{};
#if OMNISTATS_ENABLE_LOW_LEVEL_HOOK
    std::atomic<HHOOK> hook{nullptr};
    static inline thread_local WorkerState* hookState = nullptr;
    int hookOverlayKey = -1;
    int hookSessionKey = -1;
    int hookMenuKey = -1;
    bool hookOverlayHeld = false;
    bool sessionKeyDown = false;
    bool menuKeyDown = false;

    void Unhook() {
        if (const HHOOK handle = hook.exchange(nullptr)) UnhookWindowsHookEx(handle);
    }
#endif

    BindingSnapshot ReadBindings() {
        std::lock_guard lock(bindingsMutex);
        return bindings;
    }

    bool Post(UINT msg, WPARAM wParam = 0, LPARAM lParam = 0) const {
        return !stop.stop_requested() && PostMessageW(window, msg, wParam, lParam);
    }

    void PostControllerStatus(const char* name, bool mapped, bool connected) {
        if (!state || stop.stop_requested()) return;
        {
            std::lock_guard lock(controllerStatusMutex);
            controllerStatus = {name ? name : "Unknown", mapped, connected};
        }
        Post(ControllerStatusMessage);
    }

    void PostOverlayHeld(OverlayHoldSource source, bool held, bool& postedHeld) {
        if (held != postedHeld) {
            if (Post(OverlayHoldMessage, static_cast<WPARAM>(source), held)) postedHeld = held;
        } else if (state && !state->ui.inputCaptureActive.load(std::memory_order_relaxed) &&
                   state->ui.showOverlay.load(std::memory_order_relaxed) != requestedOverlayVisible.load() &&
                   !overlayRefreshPending.test_and_set()) {
            // Capture and match reset can leave visibility out of sync without a new hold edge.
            if (!Post(RefreshOverlayMessage)) overlayRefreshPending.clear();
        }
    }
};

bool InputManager::PostHotKey(const WorkerState& worker, int id, HotKeyScope scope) {
    return worker.Post(HotKeyMessage, static_cast<WPARAM>(id), static_cast<LPARAM>(scope));
}

InputManager::InputManager(std::shared_ptr<SessionState> state, std::shared_ptr<TelemetryManager> telemetry)
    : InputManager(std::move(state), std::move(telemetry), {}, {}) {}

InputManager::InputManager(std::shared_ptr<SessionState> state, std::shared_ptr<TelemetryManager> telemetry,
                           WorkerHook beforeKeyboardLoop, WorkerHook beforeGamepadScan)
    : m_workers(std::make_shared<WorkerState>(std::move(state), std::move(beforeKeyboardLoop), std::move(beforeGamepadScan))),
      m_telemetry(std::move(telemetry)) {}

InputManager::~InputManager() {
    Stop();
}

void InputManager::Start() {
    if (m_window || m_stopResult == StopResult::TimedOut) return;
    StartMessageWindow();

    SDL_SetMainReady();
    SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, "1");
    SDL_Init(SDL_INPUT_FLAGS);
    m_sdlStarted = true;

    m_keyboardThread = std::thread(KeyboardThreadLoop, m_workers);
    m_gamepadThread = std::thread(GamepadThreadLoop, m_workers);
}

void InputManager::StartMessageWindow() {
    const HINSTANCE instance = GetModuleHandleW(nullptr);
    static const ATOM windowClass = [instance] {
        WNDCLASSW wc{};
        wc.lpfnWndProc = WindowProc;
        wc.hInstance = instance;
        wc.lpszClassName = L"OmniStats.InputManager";
        const ATOM atom = RegisterClassW(&wc);
        if (!atom) throw std::system_error(static_cast<int>(GetLastError()), std::system_category(), "RegisterClassW for InputManager");
        return atom;
    }();
    m_window = CreateWindowExW(0, MAKEINTRESOURCEW(windowClass), nullptr, 0, 0, 0, 0, 0,
                               HWND_MESSAGE, nullptr, instance, nullptr);
    if (!m_window) throw std::system_error(static_cast<int>(GetLastError()), std::system_category(), "CreateWindowExW for InputManager");

    g_instance = this;
    m_workers->window = m_window;
    m_workers->stop = std::stop_source{};
    m_workers->requestedOverlayVisible.store(false);
    m_workers->overlayRefreshPending.clear();
    m_overlayHolds = {};
    Config::SetRevisionNotificationWindow(m_window);
    PublishBindings();
}

InputManager::StopResult InputManager::Stop() {
    if (g_instance == this) g_instance = nullptr;
    if (!m_window) return m_stopResult;
    const auto deadline = std::chrono::steady_clock::now() + STOP_TIMEOUT;
    Config::SetRevisionNotificationWindow(nullptr);

    auto& workers = *m_workers;
    workers.stop.request_stop();
    if (const DWORD id = workers.keyboardThreadId.exchange(0)) PostThreadMessage(id, WM_QUIT, 0, 0);
    DestroyWindow(m_window);
    m_window = nullptr;

    const bool keyboardStopped = JoinUntil(m_keyboardThread, deadline, "Keyboard", workers.keyboardCall);
    const bool gamepadStopped = JoinUntil(m_gamepadThread, deadline, "Gamepad", workers.gamepadCall);
#if OMNISTATS_ENABLE_LOW_LEVEL_HOOK
    workers.Unhook();
#endif
    if (workers.state) {
        auto& ui = workers.state->ui;
        ui.showOverlay.store(false, std::memory_order_relaxed);
        ui.controllerIsGameController.store(false);
        ui.controllerConnected.store(false);
    }

    if (!keyboardStopped || !gamepadStopped) {
        // Leave SDL initialized for a worker that may still be inside it.
        workers.retainedOnTimeout = m_workers;
        m_stopResult = StopResult::TimedOut;
    } else if (m_sdlStarted) {
        SDL_QuitSubSystem(SDL_INPUT_FLAGS);
        m_sdlStarted = false;
    }
    return m_stopResult;
}

void InputManager::PublishBindings() {
    const uint64_t revision = Config::Revision();
    if (m_cachedConfigRevision == revision) return;

    const ConfigData conf = Config::Read();
    BindingSnapshot snapshot;
    snapshot[Action::Overlay] = {conf.key_overlay, conf.gamepad_overlay, conf.gamepad_overlay_raw, conf.gamepad_overlay_raw_button};
    snapshot[Action::Cycle] = {conf.key_cycle, conf.gamepad_cycle, conf.gamepad_cycle_raw, conf.gamepad_cycle_raw_button};
    snapshot[Action::Expand] = {conf.key_expand, conf.gamepad_expand, conf.gamepad_expand_raw, conf.gamepad_expand_raw_button};
    snapshot[Action::Session] = {conf.key_session, conf.gamepad_session, conf.gamepad_session_raw, conf.gamepad_session_raw_button};
    snapshot[Action::Menu] = {conf.key_menu, conf.gamepad_menu, conf.gamepad_menu_raw, conf.gamepad_menu_raw_button};
    snapshot[Action::PanLeft] = {conf.key_graph_pan_left, conf.gamepad_graph_pan_left, conf.gamepad_graph_pan_left_raw, conf.gamepad_graph_pan_left_raw_button};
    snapshot[Action::PanRight] = {conf.key_graph_pan_right, conf.gamepad_graph_pan_right, conf.gamepad_graph_pan_right_raw, conf.gamepad_graph_pan_right_raw_button};
    snapshot[Action::Lifetime].key = conf.key_lifetime_graph;
    m_graphDefaultLifetime = conf.graph_default_lifetime;

    std::lock_guard lock(m_workers->bindingsMutex);
    m_workers->bindings = snapshot;
    m_cachedConfigRevision = revision;
}

void InputManager::RefreshOverlay() {
    if (const auto& state = m_workers->state; state && !state->ui.inputCaptureActive.load(std::memory_order_relaxed)) {
        state->ui.showOverlay.store(m_overlayHolds.Visible(), std::memory_order_relaxed);
    }
}

LRESULT CALLBACK InputManager::WindowProc(HWND window, UINT msg, WPARAM wParam, LPARAM lParam) {
    auto* owner = g_instance;
    if (!owner || window != owner->m_window) return DefWindowProcW(window, msg, wParam, lParam);

    auto& worker = *owner->m_workers;
    switch (msg) {
    case Config::RevisionChangedMessage:
        owner->PublishBindings();
        return 0;
    case OverlayHoldMessage:
        owner->m_overlayHolds.Set(static_cast<OverlayHoldSource>(wParam), lParam != 0);
        worker.requestedOverlayVisible.store(owner->m_overlayHolds.Visible());
        owner->RefreshOverlay();
        if (lParam && owner->m_telemetry) owner->m_telemetry->RecordMilestone(TelemetryManager::Milestone::OverlayToggle);
        return 0;
    case RefreshOverlayMessage:
        owner->RefreshOverlay();
        worker.overlayRefreshPending.clear();
        return 0;
    case CaptureKeyMessage:
        if (worker.state && worker.state->ui.inputCaptureActive.load(std::memory_order_relaxed)) {
            worker.state->ui.lastKeyboardKeyPressed.store(static_cast<int>(wParam));
        }
        return 0;
    case ControllerButtonsMessage:
        if (worker.state && (HIWORD(wParam) || !worker.state->ui.inputCaptureActive.load(std::memory_order_relaxed))) {
            auto& ui = worker.state->ui;
            if (const int mapped = LOWORD(wParam)) ui.lastControllerButtonPressed.store(mapped - 1);
            if (lParam) ui.lastRawControllerButtonPressed.store(static_cast<int>(lParam) - 1);
        }
        return 0;
    case ControllerStatusMessage:
        if (worker.state) {
            auto& ui = worker.state->ui;
            std::scoped_lock lock(worker.controllerStatusMutex, ui.controllerDebugMutex);
            const auto& status = worker.controllerStatus;
            ui.controllerDebugName = status.name;
            ui.controllerIsGameController.store(status.mapped);
            ui.controllerConnected.store(status.connected);
        }
        return 0;
    case HotKeyMessage:
        if (worker.state && !worker.state->ui.inputCaptureActive.load(std::memory_order_relaxed)) {
            auto& state = *worker.state;
            const auto scope = static_cast<HotKeyScope>(lParam);
            if (scope == HotKeyScope::Overlay && !state.ui.showOverlay.load()) return 0;
            if (scope == HotKeyScope::Graph && !state.ui.showGraphView.load()) return 0;
            if (wParam == EscapeHotKey) {
                HandleEscape(state);
            } else {
                PerformHotKeyAction(state, static_cast<int>(wParam), owner->m_graphDefaultLifetime, owner->m_telemetry.get());
            }
        }
        return 0;
    default:
        return DefWindowProcW(window, msg, wParam, lParam);
    }
}

bool InputManager::HandleWindowMessage(UINT msg, WPARAM wParam, LPARAM lParam) {
    (void)lParam;
    const auto* owner = g_instance;
    if (!owner || !owner->m_workers->state) {
        return false;
    }

    auto& state = *owner->m_workers->state;
    if ((msg == WM_KEYDOWN || msg == WM_SYSKEYDOWN) &&
        state.ui.inputCaptureActive.load(std::memory_order_relaxed)) {
        state.ui.lastKeyboardKeyPressed.store(static_cast<int>(wParam));
        return false;
    }

    if (msg == WM_KEYDOWN && wParam == VK_ESCAPE && state.ui.showMenu.load()) {
        HandleEscape(state);
        return true;
    }

    return false;
}

void InputManager::KeyboardThreadLoop(std::shared_ptr<WorkerState> workers) {
    auto& w = *workers;
    const auto stop = w.stop.get_token();
    auto& call = w.keyboardCall;
    if (w.beforeKeyboardLoop) call.Run("keyboard test hook", [&] { w.beforeKeyboardLoop(w, stop); });
    if (stop.stop_requested()) return;
    MSG msg;
    call.Run("PeekMessage (queue creation)", PeekMessage, &msg, nullptr, WM_USER, WM_USER, PM_NOREMOVE);
    // Publish only after the message queue exists. The exchange also pairs with Stop if it won the race.
    w.keyboardThreadId.exchange(GetCurrentThreadId());
    if (stop.stop_requested()) {
        w.keyboardThreadId.store(0);
        return;
    }

#if OMNISTATS_ENABLE_LOW_LEVEL_HOOK
    w.hookOverlayKey = w.hookSessionKey = w.hookMenuKey = -1;
    w.hookOverlayHeld = w.sessionKeyDown = w.menuKeyDown = false;
    WorkerState::hookState = &w;
    const HHOOK hook = call.Run("SetWindowsHookEx", SetWindowsHookEx, WH_KEYBOARD_LL, LowLevelKeyboardProc,
                                GetModuleHandle(nullptr), 0);
    w.hook.exchange(hook);
    if (!hook) call.Run("OutputDebugString", OutputDebugStringA, "[Input] Failed to install keyboard hook.\n");
    while (hook && !stop.stop_requested()) {
        if (call.Run("GetMessage", GetMessage, &msg, nullptr, 0, 0) <= 0 || stop.stop_requested()) break;
        TranslateMessage(&msg);
        call.Run("DispatchMessage", DispatchMessage, &msg);
    }
    call.Run("UnhookWindowsHookEx", [&w] { w.Unhook(); });
    WorkerState::hookState = nullptr;
#else
    int registeredMenuKey = -1;
    int registeredCycleKey = -1;
    int registeredExpandKey = -1;
    int registeredSessionKey = -1;
    int registeredPanLeftKey = -1;
    int registeredPanRightKey = -1;
    int registeredLifetimeKey = -1;
    bool registeredDashboardEdit = false;
    bool overlayHeld = false;
    auto unregisterRegisteredHotkeys = [&]() {
        call.Run("UnregisterHotKey", [&] {
            UnregisterHotKey(nullptr, HotKeyMenu);
            UnregisterHotKey(nullptr, HotKeyCycle);
            UnregisterHotKey(nullptr, HotKeyExpand);
            UnregisterHotKey(nullptr, HotKeySession);
            UnregisterHotKey(nullptr, HotKeyDashboardEdit);
            UnregisterHotKey(nullptr, HotKeyPanLeft);
            UnregisterHotKey(nullptr, HotKeyPanRight);
            UnregisterHotKey(nullptr, HotKeyLifetimeGraph);
        });
        registeredMenuKey = -1;
        registeredCycleKey = -1;
        registeredExpandKey = -1;
        registeredSessionKey = -1;
        registeredPanLeftKey = -1;
        registeredPanRightKey = -1;
        registeredLifetimeKey = -1;
        registeredDashboardEdit = false;
    };

    auto registerHotKeyIfNeeded = [&](int id, int key, int& registeredKey) {
        if (stop.stop_requested() || registeredKey == key) {
            return;
        }

        if (registeredKey != -1) {
            call.Run("UnregisterHotKey", UnregisterHotKey, nullptr, id);
            registeredKey = -1;
        }

        if (key <= 0) {
            return;
        }

        // RegisterHotKey suppresses held-key repeats at the OS message source.
        if (call.Run("RegisterHotKey", RegisterHotKey, nullptr, id, MOD_NOREPEAT, static_cast<UINT>(key))) {
            registeredKey = key;
        } else {
            char message[128];
            std::snprintf(message, sizeof(message), "[Input] Failed to register hotkey %d for key %d. Error: %lu\n",
                          id, key, GetLastError());
            call.Run("OutputDebugString", OutputDebugStringA, message);
        }
    };

    auto registerDashboardEditIfNeeded = [&]() {
        if (stop.stop_requested() || registeredDashboardEdit) {
            return;
        }
        if (call.Run("RegisterHotKey", RegisterHotKey, nullptr, HotKeyDashboardEdit, MOD_CONTROL | MOD_NOREPEAT, 'E')) {
            registeredDashboardEdit = true;
        } else {
            char message[96];
            std::snprintf(message, sizeof(message), "[Input] Failed to register dashboard edit hotkey. Error: %lu\n",
                          GetLastError());
            call.Run("OutputDebugString", OutputDebugStringA, message);
        }
    };

    while (!stop.stop_requested()) {
        const auto bindings = call.Run("bindings snapshot", [&] { return w.ReadBindings(); });
        const auto key = [&](Action action) { return bindings[action].key; };
        const bool inputCaptureActive = w.state && w.state->ui.inputCaptureActive.load(std::memory_order_relaxed);

        if (inputCaptureActive) {
            unregisterRegisteredHotkeys();
        } else {
            registerHotKeyIfNeeded(HotKeyMenu, key(Action::Menu), registeredMenuKey);
            registerHotKeyIfNeeded(HotKeyCycle, key(Action::Cycle), registeredCycleKey);
            registerHotKeyIfNeeded(HotKeyExpand, key(Action::Expand), registeredExpandKey);
            registerHotKeyIfNeeded(HotKeySession, key(Action::Session), registeredSessionKey);
            registerHotKeyIfNeeded(HotKeyLifetimeGraph, key(Action::Lifetime), registeredLifetimeKey);
            registerDashboardEditIfNeeded();
            if (w.state && w.state->ui.showGraphView.load(std::memory_order_relaxed)) {
                registerHotKeyIfNeeded(HotKeyPanLeft, key(Action::PanLeft), registeredPanLeftKey);
                registerHotKeyIfNeeded(HotKeyPanRight, key(Action::PanRight), registeredPanRightKey);
            } else {
                if (registeredPanLeftKey != -1) {
                    call.Run("UnregisterHotKey", UnregisterHotKey, nullptr, HotKeyPanLeft);
                    registeredPanLeftKey = -1;
                }
                if (registeredPanRightKey != -1) {
                    call.Run("UnregisterHotKey", UnregisterHotKey, nullptr, HotKeyPanRight);
                    registeredPanRightKey = -1;
                }
            }
        }
        while (!stop.stop_requested() &&
               call.Run("PeekMessage", PeekMessage, &msg, nullptr, 0, 0, PM_REMOVE)) {
            if (msg.message == WM_QUIT) {
                w.stop.request_stop();
                break;
            }
            if (msg.message == WM_HOTKEY) {
                if (w.state && !w.state->ui.inputCaptureActive.load(std::memory_order_relaxed)) {
                    call.Run("post hotkey", [&] { PostHotKey(w, static_cast<int>(msg.wParam)); });
                }
            } else {
                TranslateMessage(&msg);
                call.Run("DispatchMessage", DispatchMessage, &msg);
            }
        }

        if (stop.stop_requested()) {
            break;
        }

        if (w.state) {
            const int keyOverlay = key(Action::Overlay);
            const bool keyboardHeld = !inputCaptureActive &&
                                      call.Run("foreground window query (SendMessageTimeout)", IsRocketLeagueForeground) &&
                                      !stop.stop_requested() &&
                                      (call.Run("GetAsyncKeyState", GetAsyncKeyState, VK_MENU) & 0x8000) == 0 &&
                                      keyOverlay > 0 && keyOverlay < 256 &&
                                      (call.Run("GetAsyncKeyState", GetAsyncKeyState, keyOverlay) & 0x8000) != 0;
            call.Run("post overlay hold", [&] { w.PostOverlayHeld(OverlayHoldSource::Keyboard, keyboardHeld, overlayHeld); });
        }

        // The overlay key is polled, so this wait bounds how late a press or release is seen.
        if (!stop.stop_requested()) {
            call.Run("MsgWaitForMultipleObjectsEx", MsgWaitForMultipleObjectsEx, 0, nullptr, 8, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
        }
    }

    unregisterRegisteredHotkeys();
#endif
    w.keyboardThreadId.store(0);
}

#if OMNISTATS_ENABLE_LOW_LEVEL_HOOK
LRESULT CALLBACK InputManager::LowLevelKeyboardProc(int nCode, WPARAM wParam, LPARAM lParam) {
    auto* w = WorkerState::hookState;
    if (!w || w->stop.stop_requested() || nCode != HC_ACTION || !w->state) {
        return CallNextHookEx(nullptr, nCode, wParam, lParam);
    }

    w->keyboardCall.Run("low-level keyboard callback", [&] {
        auto& st = *w->state;
        const DWORD vk = reinterpret_cast<const KBDLLHOOKSTRUCT*>(lParam)->vkCode;
        const bool keyDown = wParam == WM_KEYDOWN || wParam == WM_SYSKEYDOWN;
        const bool capturing = st.ui.inputCaptureActive.load(std::memory_order_relaxed);
        if (keyDown && capturing) w->Post(CaptureKeyMessage, vk);

        const auto bindings = w->ReadBindings();
        const auto key = [&](Action action) { return static_cast<DWORD>(bindings[action].key); };
        const auto dispatch = [&](int id) { PostHotKey(*w, id); };
        const auto keyOverlay = key(Action::Overlay);
        if (static_cast<DWORD>(w->hookOverlayKey) != keyOverlay) {
            w->PostOverlayHeld(OverlayHoldSource::Keyboard, false, w->hookOverlayHeld);
            w->hookOverlayKey = bindings[Action::Overlay].key;
        }
        if (w->hookSessionKey != bindings[Action::Session].key) {
            w->sessionKeyDown = false;
            w->hookSessionKey = bindings[Action::Session].key;
        }
        if (w->hookMenuKey != bindings[Action::Menu].key) {
            w->menuKeyDown = false;
            w->hookMenuKey = bindings[Action::Menu].key;
        }
        if (capturing) {
            w->sessionKeyDown = false;
            w->menuKeyDown = false;
            if (vk == keyOverlay && !keyDown) w->PostOverlayHeld(OverlayHoldSource::Keyboard, false, w->hookOverlayHeld);
            return;
        }
        if (vk == keyOverlay) {
            const bool isAltDown = (GetKeyState(VK_MENU) & 0x8000) != 0;
            w->PostOverlayHeld(OverlayHoldSource::Keyboard, keyDown && !isAltDown, w->hookOverlayHeld);
            return;
        }
        if (wParam == WM_KEYDOWN) {
            if (vk == key(Action::Cycle)) dispatch(HotKeyCycle);
            if (vk == key(Action::Expand)) dispatch(HotKeyExpand);
            if (vk == key(Action::Lifetime)) dispatch(HotKeyLifetimeGraph);
            if (vk == key(Action::PanLeft)) PostHotKey(*w, HotKeyPanLeft, HotKeyScope::Graph);
            if (vk == key(Action::PanRight)) PostHotKey(*w, HotKeyPanRight, HotKeyScope::Graph);
        }
        if (vk == key(Action::Session)) {
            if (keyDown && !w->sessionKeyDown) dispatch(HotKeySession);
            w->sessionKeyDown = keyDown;
        }
        if (vk == key(Action::Menu)) {
            if (keyDown && !w->menuKeyDown) dispatch(HotKeyMenu);
            w->menuKeyDown = keyDown;
        }
        if (wParam == WM_KEYDOWN) {
            if (vk == 'E' && (GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0) {
                dispatch(HotKeyDashboardEdit);
            }
            if (vk == VK_ESCAPE) dispatch(EscapeHotKey);
        }
    });
    return w->keyboardCall.Run("CallNextHookEx", CallNextHookEx, nullptr, nCode, wParam, lParam);
}
#endif

void InputManager::GamepadThreadLoop(std::shared_ptr<WorkerState> workers) {
    auto& w = *workers;
    const auto stop = w.stop.get_token();
    auto& call = w.gamepadCall;
    SDL_GameController* controller = nullptr;
    SDL_Joystick* fallbackJoystick = nullptr;
    auto lastScan = std::chrono::steady_clock::now() - std::chrono::seconds(2);

    bool prevControllerStates[MAX_TRACKED_BUTTONS] = {false};
    bool prevRawControllerStates[256] = {false};
    bool prevFallbackStates[256] = {false};
    bool overlayHeld = false;
    int lastReportedMapped = -1;
    int lastReportedRaw = -1;

    auto resetPreviousStates = [&]() {
        std::fill_n(prevControllerStates, MAX_TRACKED_BUTTONS, false);
        std::fill_n(prevRawControllerStates, 256, false);
        std::fill_n(prevFallbackStates, 256, false);
        lastReportedMapped = lastReportedRaw = -1;
    };

    auto updateDebugInfo = [&](const char* name, bool mapped, bool connected) {
        w.PostControllerStatus(name, mapped, connected);
    };

    while (!stop.stop_requested()) {
        const auto now = std::chrono::steady_clock::now();

        if (controller == nullptr && fallbackJoystick == nullptr && now - lastScan >= std::chrono::seconds(2)) {
            lastScan = now;
            if (w.beforeGamepadScan) call.Run("simulated joystick scan", [&] { w.beforeGamepadScan(w, stop); });
            if (stop.stop_requested()) break;
            // Device indices stay valid only while the joystick list is locked.
            call.Run("SDL_LockJoysticks", SDL_LockJoysticks);
            const int deviceCount = stop.stop_requested() ? 0 : call.Run("SDL_NumJoysticks", SDL_NumJoysticks);

            for (int i = 0; i < deviceCount && !stop.stop_requested(); ++i) {
                if (call.Run("SDL_IsGameController", SDL_IsGameController, i) == SDL_TRUE && !stop.stop_requested()) {
                    controller = call.Run("SDL_GameControllerOpen", SDL_GameControllerOpen, i);
                    if (controller) break;
                }
            }

            if (!controller) {
                for (int i = 0; i < deviceCount && !stop.stop_requested(); ++i) {
                    fallbackJoystick = call.Run("SDL_JoystickOpen", SDL_JoystickOpen, i);
                    if (fallbackJoystick) break;
                }
            }
            call.Run("SDL_UnlockJoysticks", SDL_UnlockJoysticks);
            if (!stop.stop_requested()) {
                if (controller) {
                    const char* name = call.Run("SDL_GameControllerName", SDL_GameControllerName, controller);
                    call.Run("controller debug info", updateDebugInfo, name, true, true);
                } else if (fallbackJoystick) {
                    const char* name = call.Run("SDL_JoystickName", SDL_JoystickName, fallbackJoystick);
                    call.Run("joystick debug info", updateDebugInfo, name, false, true);
                }
            }
        }

        if (stop.stop_requested()) break;
        if (w.state) {
            auto& st = w.state;
            const auto bindings = call.Run("bindings snapshot", [&] { return w.ReadBindings(); });
            const bool inputCaptureActive = st->ui.inputCaptureActive.load(std::memory_order_relaxed);
            auto reportButtons = [&](int mapped, int raw) {
                const bool reportMapped = mapped >= 0 && (mapped != lastReportedMapped ||
                                                          (inputCaptureActive && mapped != st->ui.lastControllerButtonPressed.load()));
                const bool reportRaw = raw >= 0 && (raw != lastReportedRaw ||
                                                    (inputCaptureActive && raw != st->ui.lastRawControllerButtonPressed.load()));
                if ((reportMapped || reportRaw) &&
                    w.Post(ControllerButtonsMessage, MAKEWPARAM(reportMapped ? mapped + 1 : 0, inputCaptureActive),
                           reportRaw ? raw + 1 : 0)) {
                    if (reportMapped) lastReportedMapped = mapped;
                    if (reportRaw) lastReportedRaw = raw;
                }
            };
            auto dispatchButtons = [&](const bool* current, const bool* previous, int count,
                                       const bool* raw, const bool* previousRaw) {
                auto held = [&](Action action, bool previousState) {
                    const auto& binding = bindings[action];
                    const int index = binding.raw ? binding.rawButton : binding.button;
                    const int limit = binding.raw ? 256 : count;
                    if (index < 0 || index >= limit) return false;
                    const bool* states = binding.raw ? (previousState ? previousRaw : raw)
                                                     : (previousState ? previous : current);
                    return states[index];
                };
                auto pressed = [&](Action action) { return held(action, false) && !held(action, true); };
                w.PostOverlayHeld(OverlayHoldSource::Gamepad, !inputCaptureActive && held(Action::Overlay, false), overlayHeld);
                if (inputCaptureActive || stop.stop_requested()) return;
                auto dispatch = [&](Action action, int id, HotKeyScope scope = HotKeyScope::Always) {
                    if (pressed(action)) PostHotKey(w, id, scope);
                };
                dispatch(Action::Cycle, HotKeyCycle, HotKeyScope::Overlay);
                dispatch(Action::Expand, HotKeyExpand, HotKeyScope::Overlay);
                dispatch(Action::Session, HotKeySession, HotKeyScope::Overlay);
                dispatch(Action::Menu, HotKeyMenu);
                dispatch(Action::PanLeft, HotKeyPanLeft, HotKeyScope::Graph);
                dispatch(Action::PanRight, HotKeyPanRight, HotKeyScope::Graph);
            };

            if (controller != nullptr) {
                if (!call.Run("SDL_GameControllerGetAttached", SDL_GameControllerGetAttached, controller)) {
                    call.Run("SDL_GameControllerClose", SDL_GameControllerClose, controller);
                    controller = nullptr;
                    resetPreviousStates();
                    lastScan = now - std::chrono::seconds(2);
                    if (!stop.stop_requested()) call.Run("controller debug info", updateDebugInfo, "", false, false);
                } else {
                    if (stop.stop_requested()) break;
                    call.Run("SDL_GameControllerUpdate", SDL_GameControllerUpdate);
                    if (stop.stop_requested()) break;

                    bool currentStates[MAX_TRACKED_BUTTONS] = {false};
                    bool currentRawControllerStates[256] = {false};
                    int lastMapped = -1;
                    int lastRaw = -1;

                    for (int b = 0; b < SDL_CONTROLLER_BUTTON_MAX && b < MAX_TRACKED_BUTTONS && !stop.stop_requested(); ++b) {
                        currentStates[b] = call.Run("SDL_GameControllerGetButton", SDL_GameControllerGetButton,
                                                    controller, static_cast<SDL_GameControllerButton>(b)) != 0;
                        if (currentStates[b]) lastMapped = b;
                    }

                    const auto axis = [&](SDL_GameControllerAxis a) {
                        if (stop.stop_requested()) return Sint16{0};
                        return call.Run("SDL_GameControllerGetAxis", SDL_GameControllerGetAxis, controller, a);
                    };
                    const auto lx = axis(SDL_CONTROLLER_AXIS_LEFTX);
                    const auto ly = axis(SDL_CONTROLLER_AXIS_LEFTY);
                    const auto rx = axis(SDL_CONTROLLER_AXIS_RIGHTX);
                    const auto ry = axis(SDL_CONTROLLER_AXIS_RIGHTY);
                    if (stop.stop_requested()) break;
                    currentStates[GAMEPAD_STICK_LS_UP] = ly < -STICK_DEADZONE;
                    currentStates[GAMEPAD_STICK_LS_DOWN] = ly > STICK_DEADZONE;
                    currentStates[GAMEPAD_STICK_LS_LEFT] = lx < -STICK_DEADZONE;
                    currentStates[GAMEPAD_STICK_LS_RIGHT] = lx > STICK_DEADZONE;
                    currentStates[GAMEPAD_STICK_RS_UP] = ry < -STICK_DEADZONE;
                    currentStates[GAMEPAD_STICK_RS_DOWN] = ry > STICK_DEADZONE;
                    currentStates[GAMEPAD_STICK_RS_LEFT] = rx < -STICK_DEADZONE;
                    currentStates[GAMEPAD_STICK_RS_RIGHT] = rx > STICK_DEADZONE;

                    for (int i = GAMEPAD_STICK_LS_UP; i <= GAMEPAD_STICK_RS_RIGHT; ++i) {
                        if (currentStates[i]) lastMapped = i;
                    }

                    SDL_Joystick* rawJoystick = call.Run("SDL_GameControllerGetJoystick", SDL_GameControllerGetJoystick, controller);
                    const int rawButtonCount = rawJoystick && !stop.stop_requested()
                                                   ? call.Run("SDL_JoystickNumButtons", SDL_JoystickNumButtons, rawJoystick)
                                                   : 0;
                    for (int b = 0; b < rawButtonCount && b < 256 && !stop.stop_requested(); ++b) {
                        if (call.Run("SDL_JoystickGetButton", SDL_JoystickGetButton, rawJoystick, b)) {
                            currentRawControllerStates[b] = true;
                            lastRaw = b;
                        }
                    }

                    if (stop.stop_requested()) break;
                    reportButtons(lastMapped, lastRaw);
                    call.Run("gamepad action", dispatchButtons, currentStates, prevControllerStates,
                             MAX_TRACKED_BUTTONS, currentRawControllerStates, prevRawControllerStates);
                    std::copy_n(currentStates, MAX_TRACKED_BUTTONS, prevControllerStates);
                    std::copy_n(currentRawControllerStates, 256, prevRawControllerStates);
                }
            } else if (fallbackJoystick != nullptr) {
                if (!call.Run("SDL_JoystickGetAttached", SDL_JoystickGetAttached, fallbackJoystick)) {
                    call.Run("SDL_JoystickClose", SDL_JoystickClose, fallbackJoystick);
                    fallbackJoystick = nullptr;
                    resetPreviousStates();
                    lastScan = now - std::chrono::seconds(2);
                    if (!stop.stop_requested()) call.Run("joystick debug info", updateDebugInfo, "", false, false);
                } else {
                    if (stop.stop_requested()) break;
                    call.Run("SDL_JoystickUpdate", SDL_JoystickUpdate);
                    if (stop.stop_requested()) break;
                    const int numButtons = call.Run("SDL_JoystickNumButtons", SDL_JoystickNumButtons, fallbackJoystick);

                    bool currentStates[256] = {false};
                    int lastRaw = -1;
                    for (int b = 0; b < numButtons && b < 256 && !stop.stop_requested(); ++b) {
                        currentStates[b] = call.Run("SDL_JoystickGetButton", SDL_JoystickGetButton, fallbackJoystick, b) != 0;
                        if (currentStates[b]) lastRaw = b;
                    }

                    if (stop.stop_requested()) break;
                    reportButtons(lastRaw, lastRaw);
                    call.Run("gamepad action", dispatchButtons, currentStates, prevFallbackStates,
                             256, currentStates, prevFallbackStates);
                    std::copy_n(currentStates, 256, prevFallbackStates);
                }
            }
        }
        const bool hasController = controller != nullptr || fallbackJoystick != nullptr;
        if (!hasController) call.Run("post overlay hold", [&] { w.PostOverlayHeld(OverlayHoldSource::Gamepad, false, overlayHeld); });
        const auto sleepDuration = hasController ? std::chrono::milliseconds(16) : std::chrono::milliseconds(250);
        std::unique_lock lock(w.gamepadWakeMutex);
        call.Run("gamepad wake wait", [&] { w.gamepadWake.wait_for(lock, stop, sleepDuration, [] { return false; }); });
    }

    if (controller) call.Run("SDL_GameControllerClose", SDL_GameControllerClose, controller);
    if (fallbackJoystick) call.Run("SDL_JoystickClose", SDL_JoystickClose, fallbackJoystick);
}