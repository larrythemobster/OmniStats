#include "platform/InputManager.hpp"
#include "core/config/Config.hpp"
#include "core/state/SessionState.hpp"
#include "platform/OverlayHoldState.hpp"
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
#include <system_error>
#include <vector>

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
        bool showExtraPlaylists = true;
        bool graphDefaultLifetime = false;

        const Binding& operator[](Action action) const {
            return bindings[static_cast<size_t>(action)];
        }
        Binding& operator[](Action action) {
            return bindings[static_cast<size_t>(action)];
        }
    };

    struct OwnerEffect {
        enum Kind { None,
                    Save,
                    CloseToolbox,
                    SaveCategories,
                    GraphMilestone } kind = None;
        MmrCategory roster{};
        MmrCategory graph{};

        void Apply(TelemetryManager* telemetry) const {
            switch (kind) {
            case None:
                break;
            case Save:
                Config::RequestSave();
                break;
            case CloseToolbox:
                Config::Update([](ConfigData& c) { c.overlay_layout.toolboxOpen = false; });
                break;
            case SaveCategories:
                Config::Update([this](ConfigData& config) {
                    config.mmr_category = MmrCategoryToString(roster);
                    if (!config.graph_follow_current_playlist) config.graph_mmr_category = MmrCategoryToString(graph);
                });
                break;
            case GraphMilestone:
                if (telemetry) telemetry->RecordMilestone(TelemetryManager::Milestone::MmrGraphView);
                break;
            }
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

    OwnerEffect ToggleDashboardEditMode(SessionState& state) {
        const bool current = state.ui.dashboardLayoutEditMode.load();
        state.ui.dashboardLayoutEditMode.store(!current);
        return {current ? OwnerEffect::Save : OwnerEffect::CloseToolbox};
    }

    OwnerEffect ToggleSettingsMenu(SessionState& state) {
        const bool showMenu = !state.ui.showMenu.load();
        state.ui.showMenu = showMenu;
        const bool wasEditing = state.ui.dashboardLayoutEditMode.exchange(false);
        return {!showMenu && wasEditing ? OwnerEffect::Save : OwnerEffect::None};
    }

    OwnerEffect HandleEscape(SessionState& state) {
        const bool wasEditing = state.ui.dashboardLayoutEditMode.exchange(false);
        state.ui.showMenu = false;
        state.ui.showOverlay = false;
        return {wasEditing ? OwnerEffect::Save : OwnerEffect::None};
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

    OwnerEffect CycleMmrCategory(SessionState& state, bool showExtraPlaylists) {
        const auto nextRoster = NextMmrCategory(state.ui.rosterMmrCategory.load(), showExtraPlaylists);
        state.ui.rosterMmrCategory.store(nextRoster);
        const auto nextGraph = NextGraphMmrCategory(state.ui.graphMmrCategory.load(), showExtraPlaylists);
        state.SelectGraphPlaylist(nextGraph);
        return {OwnerEffect::SaveCategories, nextRoster, nextGraph};
    }

    void PanGraph(SessionState& state, int direction) {
        if (direction == 0) return;
        const auto category = state.ui.graphMmrCategory.load();
        const std::string playlist = MmrCategoryToString(category);
        int total = 0;
        const auto history = state.history.GetSnapshot();
        if (history->showLifetimeGraph) {
            total = static_cast<int>(history->lifetimeMmr->ratings.size());
        } else {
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

    OwnerEffect ExpandActiveView(SessionState& state, bool graphDefaultLifetime) {
        if (state.ui.showSessionView.load()) {
            if (!state.ui.showGraphView.load()) {
                state.ui.showGraphView.store(true);
                state.history.SetShowLifetimeGraph(graphDefaultLifetime);
                state.ui.graphOffset.store(0);
                return {OwnerEffect::GraphMilestone};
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
        return {};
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
    OwnerEffect PerformHotKeyAction(SessionState& state, int id, const BindingSnapshot& bindings) {
        switch (id) {
        case InputManager::HotKeyMenu:
            return ToggleSettingsMenu(state);
        case InputManager::HotKeyCycle:
            return CycleMmrCategory(state, bindings.showExtraPlaylists);
        case InputManager::HotKeyExpand:
            return ExpandActiveView(state, bindings.graphDefaultLifetime);
        case InputManager::HotKeySession:
            ToggleSessionView(state, bindings.graphDefaultLifetime);
            break;
        case InputManager::HotKeyDashboardEdit:
            if (state.ui.showMenu.load()) return ToggleDashboardEditMode(state);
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
        return {};
    }
} // namespace

struct InputManager::WorkerState {
    WorkerState(std::shared_ptr<SessionState> state, std::shared_ptr<TelemetryManager> telemetry,
                std::function<void()> beforeGamepadScan)
        : state(std::move(state)), telemetry(std::move(telemetry)), beforeGamepadScan(std::move(beforeGamepadScan)) {}

    const std::shared_ptr<SessionState> state;
    const std::shared_ptr<TelemetryManager> telemetry;
    const std::function<void()> beforeGamepadScan;
    std::shared_ptr<WorkerState> retainedOnTimeout;
    std::stop_source stop;
    std::atomic<DWORD> keyboardThreadId{0};
    CallStatus keyboardCall;
    CallStatus gamepadCall;
    std::mutex bindingsMutex;
    BindingSnapshot bindings;
    std::condition_variable_any gamepadWake;
    std::mutex gamepadWakeMutex;
    std::mutex overlayHoldMutex;
    OverlayHoldState overlayHolds;
    std::mutex effectsMutex;
    std::vector<OwnerEffect> effects;
    std::atomic<bool> overlayMilestonePending{false};
#if OMNISTATS_ENABLE_LOW_LEVEL_HOOK
    std::atomic<HHOOK> hook{nullptr};
    static inline thread_local WorkerState* hookState = nullptr;
    int hookOverlayKey = -1;
    int hookSessionKey = -1;
    int hookMenuKey = -1;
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

    template <class ActionHandler>
    void DispatchEffect(ActionHandler handle) {
        std::lock_guard lock(effectsMutex);
        if (stop.stop_requested()) return;
        const auto effect = handle();
        if (effect.kind != OwnerEffect::None) effects.push_back(effect);
    }

    void Dispatch(int id, const BindingSnapshot& snapshot) {
        DispatchEffect([&] { return PerformHotKeyAction(*state, id, snapshot); });
    }

    void SetOverlayHeld(OverlayHoldSource source, bool held) {
        std::lock_guard lock(overlayHoldMutex);
        if (stop.stop_requested()) return;
        if (held && telemetry && !telemetry->HasMilestone(TelemetryManager::Milestone::OverlayToggle)) {
            overlayMilestonePending.store(true, std::memory_order_relaxed);
        }
        overlayHolds.Set(source, held);
        if (state && !state->ui.inputCaptureActive.load(std::memory_order_relaxed)) {
            state->ui.showOverlay.store(overlayHolds.Visible(), std::memory_order_relaxed);
            if (stop.stop_requested()) state->ui.showOverlay.store(false, std::memory_order_relaxed);
        }
    }
};

void InputManager::HandleHotKeyAction(SessionState& state, int hotKeyId, bool showExtraPlaylists,
                                      bool graphDefaultLifetime, TelemetryManager* telemetry) {
    PerformHotKeyAction(state, hotKeyId, {.showExtraPlaylists = showExtraPlaylists, .graphDefaultLifetime = graphDefaultLifetime}).Apply(telemetry);
}

InputManager::InputManager(std::shared_ptr<SessionState> state, std::shared_ptr<TelemetryManager> telemetry)
    : InputManager(std::move(state), std::move(telemetry), {}) {}

InputManager::InputManager(std::shared_ptr<SessionState> state, std::shared_ptr<TelemetryManager> telemetry,
                           std::function<void()> beforeGamepadScan)
    : m_workers(std::make_shared<WorkerState>(std::move(state), std::move(telemetry), std::move(beforeGamepadScan))) {
    g_instance = this;
}

InputManager::~InputManager() {
    Stop();
}

void InputManager::Start() {
    if (m_ownerTimer || m_stopResult == StopResult::TimedOut) return;
    m_workers->stop = std::stop_source{};
    m_workers->overlayHolds = {};
    PublishBindings();

    // The overlay's message pump dispatches this timer even when its window is hidden.
    m_ownerTimer = SetTimer(nullptr, 0, USER_TIMER_MINIMUM, OnOwnerTimer);
    if (!m_ownerTimer) throw std::system_error(static_cast<int>(GetLastError()), std::system_category(), "SetTimer for InputManager");
    g_instance = this;

    SDL_SetMainReady();
    SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, "1");
    SDL_Init(SDL_INPUT_FLAGS);

    m_keyboardThread = std::thread(KeyboardThreadLoop, m_workers);
    m_gamepadThread = std::thread(GamepadThreadLoop, m_workers);
}

InputManager::StopResult InputManager::Stop() {
    if (g_instance == this) g_instance = nullptr;
    if (!m_ownerTimer) return m_stopResult;
    const auto deadline = std::chrono::steady_clock::now() + STOP_TIMEOUT;
    KillTimer(nullptr, m_ownerTimer);
    m_ownerTimer = 0;

    auto& workers = *m_workers;
    workers.stop.request_stop();
    if (const DWORD id = workers.keyboardThreadId.exchange(0)) PostThreadMessage(id, WM_QUIT, 0, 0);

    const bool keyboardStopped = JoinUntil(m_keyboardThread, deadline, "Keyboard", workers.keyboardCall);
    const bool gamepadStopped = JoinUntil(m_gamepadThread, deadline, "Gamepad", workers.gamepadCall);
#if OMNISTATS_ENABLE_LOW_LEVEL_HOOK
    workers.Unhook();
#endif
    if (workers.state) workers.state->ui.showOverlay.store(false, std::memory_order_relaxed);

    if (!keyboardStopped || !gamepadStopped) {
        // Keep SDL and the worker's entire dependency chain alive during process shutdown.
        workers.retainedOnTimeout = m_workers;
        m_stopResult = StopResult::TimedOut;
    } else {
        ApplyPendingEffects();
        SDL_QuitSubSystem(SDL_INPUT_FLAGS);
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
    snapshot.showExtraPlaylists = conf.show_extra_playlists;
    snapshot.graphDefaultLifetime = conf.graph_default_lifetime;

    std::lock_guard lock(m_workers->bindingsMutex);
    m_workers->bindings = snapshot;
    m_cachedConfigRevision = revision;
}

void InputManager::ApplyPendingEffects() {
    auto& workers = *m_workers;
    std::vector<OwnerEffect> effects;
    {
        std::unique_lock lock(workers.effectsMutex, std::defer_lock);
        if (!m_ownerTimer)
            lock.lock();
        else if (!lock.try_lock())
            return;
        effects.swap(workers.effects);
    }
    for (const auto& effect : effects)
        effect.Apply(workers.telemetry.get());
    if (workers.overlayMilestonePending.exchange(false)) {
        workers.telemetry->RecordMilestone(TelemetryManager::Milestone::OverlayToggle);
    }
}

void CALLBACK InputManager::OnOwnerTimer(HWND, UINT, UINT_PTR timerId, DWORD) {
    if (auto* owner = g_instance; owner && timerId == owner->m_ownerTimer) {
        owner->ApplyPendingEffects();
        owner->PublishBindings();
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
        HandleEscape(state).Apply(nullptr);
        return true;
    }

    return false;
}

void InputManager::KeyboardThreadLoop(std::shared_ptr<WorkerState> workers) {
    auto& w = *workers;
    const auto stop = w.stop.get_token();
    auto& call = w.keyboardCall;
    MSG msg;
    call.Run("PeekMessage (queue creation)", PeekMessage, &msg, nullptr, WM_USER, WM_USER, PM_NOREMOVE);
    // Publish only after the message queue exists. The exchange also pairs with Stop if it won the race.
    w.keyboardThreadId.exchange(GetCurrentThreadId());
    if (stop.stop_requested()) {
        w.keyboardThreadId.store(0);
        return;
    }

#if OMNISTATS_ENABLE_LOW_LEVEL_HOOK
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
                    call.Run("hotkey action", [&] { w.Dispatch(static_cast<int>(msg.wParam), bindings); });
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
            call.Run("overlay hold", [&] { w.SetOverlayHeld(OverlayHoldSource::Keyboard, keyboardHeld); });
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
        if (keyDown) st.ui.lastKeyboardKeyPressed.store(static_cast<int>(vk));

        const auto bindings = w->ReadBindings();
        const auto key = [&](Action action) { return static_cast<DWORD>(bindings[action].key); };
        const auto dispatch = [&](int id) { w->Dispatch(id, bindings); };
        const auto keyOverlay = key(Action::Overlay);
        if (static_cast<DWORD>(w->hookOverlayKey) != keyOverlay) {
            w->SetOverlayHeld(OverlayHoldSource::Keyboard, false);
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
        if (st.ui.inputCaptureActive.load(std::memory_order_relaxed)) {
            w->sessionKeyDown = false;
            w->menuKeyDown = false;
            if (vk == keyOverlay && !keyDown) w->SetOverlayHeld(OverlayHoldSource::Keyboard, false);
            return;
        }
        if (vk == keyOverlay) {
            const bool isAltDown = (GetKeyState(VK_MENU) & 0x8000) != 0;
            w->SetOverlayHeld(OverlayHoldSource::Keyboard, keyDown && !isAltDown);
            return;
        }
        if (wParam == WM_KEYDOWN) {
            if (vk == key(Action::Cycle)) dispatch(HotKeyCycle);
            if (vk == key(Action::Expand)) dispatch(HotKeyExpand);
            if (vk == key(Action::Lifetime)) dispatch(HotKeyLifetimeGraph);
            if (st.ui.showGraphView.load()) {
                if (vk == key(Action::PanLeft)) dispatch(HotKeyPanLeft);
                if (vk == key(Action::PanRight)) dispatch(HotKeyPanRight);
            }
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
            if (vk == 'E' && st.ui.showMenu.load() && (GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0) {
                dispatch(HotKeyDashboardEdit);
            }
            if (vk == VK_ESCAPE) w->DispatchEffect([&] { return HandleEscape(st); });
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

    auto resetPreviousStates = [&]() {
        std::fill_n(prevControllerStates, MAX_TRACKED_BUTTONS, false);
        std::fill_n(prevRawControllerStates, 256, false);
        std::fill_n(prevFallbackStates, 256, false);
    };

    auto updateDebugInfo = [&](const char* name, bool isGameController, bool connected) {
        if (w.state) {
            auto& ui = w.state->ui;
            ui.controllerIsGameController.store(isGameController);
            ui.controllerConnected.store(connected);
            {
                std::lock_guard<std::mutex> lock(ui.controllerDebugMutex);
                ui.controllerDebugName = name ? name : "Unknown";
            }
        }
    };

    while (!stop.stop_requested()) {
        const auto now = std::chrono::steady_clock::now();

        if (controller == nullptr && fallbackJoystick == nullptr && now - lastScan >= std::chrono::seconds(2)) {
            lastScan = now;
            if (w.beforeGamepadScan) call.Run("simulated joystick scan", [&w] { w.beforeGamepadScan(); });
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
                w.SetOverlayHeld(OverlayHoldSource::Gamepad, !inputCaptureActive && held(Action::Overlay, false));
                if (inputCaptureActive || stop.stop_requested()) return;
                const bool overlayVisible = st->ui.showOverlay.load();
                auto dispatch = [&](Action action, int id) {
                    if (pressed(action)) w.Dispatch(id, bindings);
                };
                if (overlayVisible) {
                    dispatch(Action::Cycle, HotKeyCycle);
                    dispatch(Action::Expand, HotKeyExpand);
                    dispatch(Action::Session, HotKeySession);
                }
                dispatch(Action::Menu, HotKeyMenu);
                if (st->ui.showGraphView.load()) {
                    dispatch(Action::PanLeft, HotKeyPanLeft);
                    dispatch(Action::PanRight, HotKeyPanRight);
                }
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

                    for (int b = 0; b < SDL_CONTROLLER_BUTTON_MAX && b < MAX_TRACKED_BUTTONS && !stop.stop_requested(); ++b) {
                        currentStates[b] = call.Run("SDL_GameControllerGetButton", SDL_GameControllerGetButton,
                                                    controller, static_cast<SDL_GameControllerButton>(b)) != 0;
                        if (currentStates[b]) st->ui.lastControllerButtonPressed.store(b);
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
                        if (currentStates[i]) st->ui.lastControllerButtonPressed.store(i);
                    }

                    SDL_Joystick* rawJoystick = call.Run("SDL_GameControllerGetJoystick", SDL_GameControllerGetJoystick, controller);
                    const int rawButtonCount = rawJoystick && !stop.stop_requested()
                                                   ? call.Run("SDL_JoystickNumButtons", SDL_JoystickNumButtons, rawJoystick)
                                                   : 0;
                    for (int b = 0; b < rawButtonCount && b < 256 && !stop.stop_requested(); ++b) {
                        if (call.Run("SDL_JoystickGetButton", SDL_JoystickGetButton, rawJoystick, b)) {
                            currentRawControllerStates[b] = true;
                            st->ui.lastRawControllerButtonPressed.store(b);
                        }
                    }

                    if (stop.stop_requested()) break;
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
                    for (int b = 0; b < numButtons && b < 256 && !stop.stop_requested(); ++b) {
                        currentStates[b] = call.Run("SDL_JoystickGetButton", SDL_JoystickGetButton, fallbackJoystick, b) != 0;
                        if (currentStates[b]) {
                            st->ui.lastControllerButtonPressed.store(b);
                            st->ui.lastRawControllerButtonPressed.store(b);
                        }
                    }

                    if (stop.stop_requested()) break;
                    call.Run("gamepad action", dispatchButtons, currentStates, prevFallbackStates,
                             256, currentStates, prevFallbackStates);
                    std::copy_n(currentStates, 256, prevFallbackStates);
                }
            }
        }
        const bool hasController = controller != nullptr || fallbackJoystick != nullptr;
        if (!hasController) call.Run("overlay hold", [&] { w.SetOverlayHeld(OverlayHoldSource::Gamepad, false); });
        const auto sleepDuration = hasController ? std::chrono::milliseconds(16) : std::chrono::milliseconds(250);
        std::unique_lock lock(w.gamepadWakeMutex);
        call.Run("gamepad wake wait", [&] { w.gamepadWake.wait_for(lock, stop, sleepDuration, [] { return false; }); });
    }

    if (controller) call.Run("SDL_GameControllerClose", SDL_GameControllerClose, controller);
    if (fallbackJoystick) call.Run("SDL_JoystickClose", SDL_JoystickClose, fallbackJoystick);
    if (w.state) {
        w.state->ui.controllerIsGameController.store(false);
        w.state->ui.controllerConnected.store(false);
    }
}