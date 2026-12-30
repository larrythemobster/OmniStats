#include "platform/InputManager.hpp"
#include "platform/KeyPressSimulator.hpp"
#include "core/config/Config.hpp"
#include "core/state/LiveMatchStore.hpp"
#include "ui/UiState.hpp"
#include "ui/rml/services/ShortcutBindings.hpp"
#include <nlohmann/json.hpp>
#include "network/telemetry/TelemetryManager.hpp"
#include "utils/ShutdownJoin.hpp"
#define SDL_MAIN_HANDLED
#include <SDL2/SDL.h>
#include <iostream>
#include <chrono>
#include <algorithm>
#include <array>
#include <atomic>
#include <condition_variable>
#include <utility>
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

    bool IsRocketLeagueForeground() {
        // Avoid opening the foreground process on every keyboard and controller poll.
        static thread_local HWND lastWindow = nullptr;
        static thread_local bool isGame = false;
        const HWND foreground = GetForegroundWindow();
        if (foreground != lastWindow) {
            lastWindow = foreground;
            isGame = IsRocketLeagueWindow(foreground);
        }
        return isGame;
    }

    void ToggleDashboardEditMode(UiState& state) {
        const bool current = state.ui.dashboardLayoutEditMode;
        state.ui.dashboardLayoutEditMode = !current;
        state.ui.showMenu = false;
        if (current) {
            Config::RequestSave();
        } else {
            Config::Update([](ConfigData& c) { c.overlay_layout.toolboxOpen = false; });
        }
    }

    void ToggleSettingsMenu(UiState& state) {
        const bool showMenu = !state.ui.showMenu;
        state.ui.showMenu = showMenu;
        const bool wasEditing = std::exchange(state.ui.dashboardLayoutEditMode, false);
        if (wasEditing) Config::RequestSave();
    }

    void HandleEscape(UiState& state) {
        const bool wasEditing = std::exchange(state.ui.dashboardLayoutEditMode, false);
        state.ui.showMenu = false;
        state.SetOverlayVisible(false);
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

    void CycleMmrCategory(UiState& state) {
        const auto config = Config::Read();
        const auto match = state.liveMatch->GetSnapshot();
        auto& ui = state.ui;
        ui.UpdateRankCategories(config, *match);
        const auto nextRoster = NextMmrCategory(ui.rosterMmrCategory, config.show_extra_playlists);
        ui.SelectRosterCategory(nextRoster, match->activeMatchGeneration);
        if (config.graph_follow_current_playlist) {
            const auto next = NextMmrCategory(ui.graphMmrCategory, config.show_extra_playlists);
            ui.SelectGraphCategory(next == MmrCategory::Best ? MmrCategory::OneVOne : next, match->activeMatchGeneration);
        }
        Config::Update([nextRoster](ConfigData& c) { c.mmr_category = MmrCategoryToString(nextRoster); });
    }

    void PanGraph(UiState& state, int direction) {
        if (direction == 0) return;
        int total = 0;
        if (state.ui.showLifetimeGraph) {
            total = state.ui.lifetimeGraphPointCount;
        } else {
            const auto playlist = MmrCategoryToString(state.ui.graphMmrCategory);
            const auto graph = state.liveMatch->GetSnapshot()->sessionGraph;
            if (const auto* account = graph->SelectAccount(state.ui.graphAccount)) {
                if (const auto* series = account->FindPlaylist(playlist))
                    total = static_cast<int>(series->visible.size());
            }
        }
        constexpr int kVisibleMatches = 25;
        if (total <= kVisibleMatches) return;
        const int maxOffset = total - kVisibleMatches;
        constexpr int step = 5;
        const int currentOffset = state.ui.graphOffset;
        const int newOffset = std::clamp(currentOffset - direction * step, 0, maxOffset);
        state.ui.graphOffset = newOffset;
    }

    void ExpandActiveView(UiState& state, bool graphDefaultLifetime, TelemetryManager* telemetry) {
        if (state.ui.showSessionView) {
            if (!state.ui.showGraphView) {
                state.SetGraphVisible(true);
                state.ui.showLifetimeGraph = graphDefaultLifetime;
                state.ui.graphOffset = 0;
                if (telemetry) telemetry->RecordMilestone(TelemetryManager::Milestone::MmrGraphView);
            } else if (state.ui.showLifetimeGraph == graphDefaultLifetime) {
                state.ui.showLifetimeGraph = !graphDefaultLifetime;
                state.ui.graphOffset = 0;
            } else {
                state.SetGraphVisible(false);
                state.ui.showLifetimeGraph = graphDefaultLifetime;
                state.ui.graphOffset = 0;
            }
        } else if (state.ui.showOverlay) {
            state.ui.h2hExpanded = !state.ui.h2hExpanded;
        }
    }

    void ToggleSessionView(UiState& state, bool graphDefaultLifetime) {
        const bool showSessionView = !state.ui.showSessionView;
        state.ui.showSessionView = showSessionView;
        if (!showSessionView) {
            state.SetGraphVisible(false);
            state.ui.showLifetimeGraph = graphDefaultLifetime;
            state.ui.graphOffset = 0;
        }
    }

    // Switches every graph between this session and lifetime history without
    // opening or closing any card.
    void ToggleLifetimeGraph(UiState& state) {
        state.ui.showLifetimeGraph = !state.ui.showLifetimeGraph;
        state.ui.graphOffset = 0;
    }
    void PerformHotKeyAction(UiState& state, int id, bool graphDefaultLifetime, TelemetryManager* telemetry) {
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

int InputBindings::SelectDevice(const std::vector<ControllerDevice>& devices, std::string_view preferred,
                                const std::function<bool(int)>& open) {
    for (bool mapped : {true, false}) {
        for (int i = 0; i < static_cast<int>(devices.size()); ++i) {
            const auto& device = devices[i];
            if (device.mapped == mapped && (preferred.empty() || preferred == device.id) && open(i)) return i;
        }
    }
    return -1;
}

void InputBindings::SwitchProfile(ConfigData& config, const ControllerDevice& device) {
    using Json = nlohmann::json;
    auto profiles = Json::parse(config.gamepad_profiles, nullptr, false);
    if (!profiles.is_object()) profiles = Json::object();
    const auto active = profiles.find("active");
    const auto previous = active != profiles.end() && active->is_string() ? active->get<std::string>() : "legacy";
    if (previous == device.id) return;

    // The ordinary config fields are authoritative for the active device, including offline edits.
    Json saved = Json::object();
    for (const auto& bind : ShortcutBindings::Controller)
        saved[bind.profileKey] = {config.*bind.button, config.*bind.raw, config.*bind.rawButton};
    profiles[previous] = std::move(saved);
    profiles["active"] = device.id;
    const auto& layout = profiles.contains(device.id) ? profiles.at(device.id) : profiles["legacy"];
    for (const auto& bind : ShortcutBindings::Controller) {
        const auto values = layout.find(bind.profileKey);
        if (values != layout.end() && values->is_array() && values->size() == 3 &&
            (*values)[0].is_number_integer() && (*values)[1].is_boolean() && (*values)[2].is_number_integer()) {
            config.*bind.button = (*values)[0].get<int>();
            config.*bind.raw = (*values)[1].get<bool>();
            config.*bind.rawButton = (*values)[2].get<int>();
        } else {
            config.*bind.button = -1;
            config.*bind.raw = false;
            config.*bind.rawButton = -1;
        }
        if (!device.mapped && !(config.*bind.raw)) {
            // Back has an explicit legacy raw default. Mapped stick directions have no raw equivalent.
            const bool back = bind.target == BindCaptureTarget::GamepadOverlay &&
                              config.*bind.button == SDL_CONTROLLER_BUTTON_BACK && config.*bind.rawButton == 4;
            config.*bind.raw = back;
            config.*bind.button = -1;
            if (!back) config.*bind.rawButton = -1;
        }
    }
    config.gamepad_profiles = profiles.dump();
}

bool InputBindings::ApplyDevice(UiState& state, const ControllerDevice* device) {
    auto& ui = state.ui;
    const int instance = device ? device->instance : -1;
    if (device && instance == ui.controllerInstance && ui.controllerIsGameController == device->mapped) return false;
    ui.controllerInstance = instance;
    ui.controllerDebugName = device ? device->name : "";
    ui.controllerIsGameController = device && device->mapped;
    ui.controllerConnected = device != nullptr;
    state.status->lastControllerButtonPressed.store(-1);
    state.status->lastRawControllerButtonPressed.store(-1);
    return true;
}

struct InputManager::WorkerState {
    WorkerState(std::shared_ptr<UiStatus> status, WorkerHook beforeKeyboardLoop, WorkerHook beforeGamepadScan)
        : status(std::move(status)), beforeKeyboardLoop(std::move(beforeKeyboardLoop)),
          beforeGamepadScan(std::move(beforeGamepadScan)) {}

    const std::shared_ptr<UiStatus> status;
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
    std::string preferredDevice;
    std::atomic<bool> rescanDevices{false};
    std::condition_variable_any gamepadWake;
    std::mutex gamepadWakeMutex;
    struct ControllerStatus {
        std::vector<ControllerDevice> devices;
        int selected = -1;
    };
    std::mutex controllerStatusMutex;
    ControllerStatus controllerStatus;
    std::atomic<bool> controllerReady{false};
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

    void PostControllerStatus(std::vector<ControllerDevice> devices, int selected) {
        if (!status || stop.stop_requested()) return;
        std::lock_guard lock(controllerStatusMutex);
        if (controllerStatus.devices == devices && controllerStatus.selected == selected) return;
        controllerReady.store(false);
        controllerStatus = {std::move(devices), selected};
        Post(ControllerStatusMessage);
    }

    void PostOverlayHeld(OverlayHoldSource source, bool held, bool& postedHeld) {
        if (held != postedHeld) {
            if (Post(OverlayHoldMessage, static_cast<WPARAM>(source), held)) postedHeld = held;
        } else if (status && !status->inputCaptureActive.load(std::memory_order_relaxed) &&
                   ((status->inputView.load(std::memory_order_relaxed) & UiStatus::OverlayHeldView) != 0) != requestedOverlayVisible.load() &&
                   !overlayRefreshPending.test_and_set()) {
            // Capture and match reset can leave visibility out of sync without a new hold edge.
            if (!Post(RefreshOverlayMessage)) overlayRefreshPending.clear();
        }
    }
};

bool InputManager::PostHotKey(const WorkerState& worker, int id, HotKeyScope scope) {
    return worker.Post(HotKeyMessage, static_cast<WPARAM>(id), static_cast<LPARAM>(scope));
}

InputManager::InputManager(std::shared_ptr<UiState> state, std::shared_ptr<TelemetryManager> telemetry)
    : InputManager(std::move(state), std::move(telemetry), {}, {}) {}

InputManager::InputManager(std::shared_ptr<UiState> state, std::shared_ptr<TelemetryManager> telemetry,
                           WorkerHook beforeKeyboardLoop, WorkerHook beforeGamepadScan)
    : m_workers(std::make_shared<WorkerState>(state ? state->status : nullptr, std::move(beforeKeyboardLoop), std::move(beforeGamepadScan))),
      m_state(std::move(state)),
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
    m_workers->controllerStatus = {};
    m_workers->controllerReady.store(false);
    m_overlayHolds = {};
    Config::SetRevisionNotificationWindow(m_window);
    m_cachedConfigRevision = UINT64_MAX;
    PublishBindings();
}

InputManager::StopResult InputManager::Stop() {
    if (g_instance == this) {
        SetGlobalMenuKey(-1);
        g_instance = nullptr;
    }
    if (!m_window) return m_stopResult;
    const auto deadline = ShutdownJoin::Deadline();
    Config::SetRevisionNotificationWindow(nullptr);

    auto& workers = *m_workers;
    workers.stop.request_stop();
    if (const DWORD id = workers.keyboardThreadId.exchange(0)) PostThreadMessage(id, WM_QUIT, 0, 0);
    DestroyWindow(m_window);
    m_window = nullptr;

    const bool keyboardStopped = ShutdownJoin::JoinUntil(m_keyboardThread, deadline, "InputManager: keyboard", &workers.keyboardCall.current);
    const bool gamepadStopped = ShutdownJoin::JoinUntil(m_gamepadThread, deadline, "InputManager: gamepad", &workers.gamepadCall.current);
#if OMNISTATS_ENABLE_LOW_LEVEL_HOOK
    workers.Unhook();
#endif
    if (m_state) {
        m_state->SetOverlayVisible(false);
        m_state->ui.controllerDevices.clear();
        InputBindings::ApplyDevice(*m_state, nullptr);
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

bool InputManager::SetGlobalMenuKey(int key) {
    auto* owner = g_instance;
    if (!owner) return false;
    const HWND hwnd = owner->m_window;
    const bool accepted = owner->m_globalMenu.Replace(key, [hwnd](int id, UINT modifiers, int vk) { return RegisterHotKey(hwnd, id, modifiers, vk); }, [hwnd](int id) { UnregisterHotKey(hwnd, id); });
    if (accepted) {
        owner->m_requestedGlobalKey = key;
        if (owner->m_state) owner->m_state->ui.globalShortcutUnavailable = false;
    }
    return accepted;
}

void InputManager::PublishBindings() {
    const uint64_t revision = Config::Revision();
    if (m_cachedConfigRevision == revision) return;

    const ConfigData conf = Config::Read();
    if (m_requestedGlobalKey != conf.key_menu_global && !SetGlobalMenuKey(conf.key_menu_global)) {
        m_requestedGlobalKey = conf.key_menu_global;
        if (m_state) m_state->ui.globalShortcutUnavailable = true;
    }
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
    if (m_workers->preferredDevice != conf.gamepad_device) {
        m_workers->preferredDevice = conf.gamepad_device;
        m_workers->rescanDevices.store(true);
    }
    m_cachedConfigRevision = revision;
}

void InputManager::RefreshOverlay() {
    if (m_state && !m_state->status->inputCaptureActive.load(std::memory_order_relaxed)) {
        m_state->SetOverlayVisible(m_overlayHolds.Visible());
    }
}

LRESULT CALLBACK InputManager::WindowProc(HWND window, UINT msg, WPARAM wParam, LPARAM lParam) {
    auto* owner = g_instance;
    if (!owner || window != owner->m_window) return DefWindowProcW(window, msg, wParam, lParam);

    auto& worker = *owner->m_workers;
    const auto& uiState = owner->m_state;
    switch (msg) {
    case WM_HOTKEY:
        if (uiState && !worker.status->inputCaptureActive.load() &&
            static_cast<int>(wParam) == owner->m_globalMenu.id && HIWORD(lParam) == owner->m_globalMenu.key)
            ToggleSettingsMenu(*uiState);
        return 0;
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
        if (uiState && worker.status->inputCaptureActive.load(std::memory_order_relaxed)) {
            uiState->ui.lastKeyboardKeyPressed = static_cast<int>(wParam);
        }
        return 0;
    case ControllerButtonsMessage:
        if (worker.status && (HIWORD(wParam) || !worker.status->inputCaptureActive.load(std::memory_order_relaxed))) {
            if (const int mapped = LOWORD(wParam)) worker.status->lastControllerButtonPressed.store(mapped - 1);
            if (lParam) worker.status->lastRawControllerButtonPressed.store(static_cast<int>(lParam) - 1);
        }
        return 0;
    case ControllerStatusMessage:
        if (uiState) {
            auto& ui = uiState->ui;
            std::lock_guard lock(worker.controllerStatusMutex);
            const auto& status = worker.controllerStatus;
            ui.controllerDevices = status.devices;
            ++ui.controllerRevision;
            const auto* device = status.selected >= 0 ? &status.devices[status.selected] : nullptr;
            if (InputBindings::ApplyDevice(*uiState, device) && device) {
                Config::Update([device](ConfigData& c) { InputBindings::SwitchProfile(c, *device); }, false);
                owner->PublishBindings();
            }
            worker.controllerReady.store(true);
        }
        return 0;
    case HotKeyMessage:
        if (uiState && !worker.status->inputCaptureActive.load(std::memory_order_relaxed)) {
            auto& state = *uiState;
            const auto scope = static_cast<HotKeyScope>(lParam);
            if (scope == HotKeyScope::Game && !IsRocketLeagueForeground()) return 0;
            if (scope == HotKeyScope::Overlay && !state.ui.showOverlay) return 0;
            if (scope == HotKeyScope::Graph && !state.ui.showGraphView) return 0;
            PerformHotKeyAction(state, static_cast<int>(wParam), owner->m_graphDefaultLifetime, owner->m_telemetry.get());
        }
        return 0;
    default:
        return DefWindowProcW(window, msg, wParam, lParam);
    }
}

bool InputManager::HandleWindowMessage(UINT msg, WPARAM wParam, LPARAM lParam) {
    const auto* owner = g_instance;
    if (!owner || !owner->m_state) {
        return false;
    }

    auto& state = *owner->m_state;
    if ((msg == WM_KEYDOWN || msg == WM_SYSKEYDOWN) &&
        state.status->inputCaptureActive.load(std::memory_order_relaxed)) {
        state.ui.lastKeyboardKeyPressed = static_cast<int>(wParam);
        return false;
    }

    if (msg != WM_KEYDOWN || (!state.ui.showMenu && !state.ui.dashboardLayoutEditMode)) return false;
    if (wParam >= VK_F1 && wParam <= VK_F24 && !(GetKeyState(VK_CONTROL) & 0x8000) &&
        !(GetKeyState(VK_SHIFT) & 0x8000) && !(GetKeyState(VK_MENU) & 0x8000) &&
        static_cast<int>(wParam) == owner->m_workers->ReadBindings()[Action::Menu].key) {
        if (!(lParam & (1L << 30))) ToggleSettingsMenu(state);
        return true;
    }
    if (wParam == VK_ESCAPE) {
        HandleEscape(state);
        return true;
    }
    if (wParam == 'E' && (GetKeyState(VK_CONTROL) & 0x8000) &&
        !(GetKeyState(VK_SHIFT) & 0x8000) && !(GetKeyState(VK_MENU) & 0x8000)) {
        if (!(lParam & (1L << 30))) ToggleDashboardEditMode(state);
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
    std::array<InputBindings::KeyEdge, static_cast<size_t>(Action::Count)> edges{};
    bool overlayHeld = false;
    const auto down = [&](int key) {
        return key > 0 && key < 256 && (call.Run("GetAsyncKeyState", GetAsyncKeyState, key) & 0x8000) != 0;
    };

    while (!stop.stop_requested()) {
        while (!stop.stop_requested() &&
               call.Run("PeekMessage", PeekMessage, &msg, nullptr, 0, 0, PM_REMOVE)) {
            if (msg.message == WM_QUIT) {
                w.stop.request_stop();
                break;
            }
            TranslateMessage(&msg);
            call.Run("DispatchMessage", DispatchMessage, &msg);
        }
        if (stop.stop_requested()) break;

        // RegisterHotKey consumes input system-wide, even during the gap between focus polls.
        const bool inGame = w.status && !w.status->inputCaptureActive.load(std::memory_order_relaxed) &&
                            call.Run("foreground window query", IsRocketLeagueForeground);
        bool held = false;
        if (inGame) {
            const auto bindings = w.ReadBindings();
            const bool alt = down(VK_MENU);
            const bool ctrl = down(VK_CONTROL);
            const bool shift = down(VK_SHIFT);
            const bool win = down(VK_LWIN) || down(VK_RWIN);
            const bool graph = (w.status->inputView.load(std::memory_order_relaxed) & UiStatus::GraphView) != 0;
            held = !alt && down(bindings[Action::Overlay].key);
            auto dispatch = [&](Action action, HotKeyId id, bool enabled = true) {
                const int key = bindings[action].key;
                const bool plain = !win && (!alt || ShortcutBindings::IsAlt(key)) &&
                                   (!ctrl || key == VK_CONTROL || key == VK_LCONTROL || key == VK_RCONTROL) &&
                                   (!shift || key == VK_SHIFT || key == VK_LSHIFT || key == VK_RSHIFT);
                if (edges[static_cast<size_t>(action)].Pressed(key, down(key), enabled && plain))
                    PostHotKey(w, id, HotKeyScope::Game);
            };
            dispatch(Action::Menu, HotKeyMenu);
            dispatch(Action::Cycle, HotKeyCycle);
            dispatch(Action::Expand, HotKeyExpand);
            dispatch(Action::Session, HotKeySession);
            dispatch(Action::Lifetime, HotKeyLifetimeGraph);
            dispatch(Action::PanLeft, HotKeyPanLeft, graph);
            dispatch(Action::PanRight, HotKeyPanRight, graph);
        } else {
            edges = {};
        }
        w.PostOverlayHeld(OverlayHoldSource::Keyboard, held, overlayHeld);
        if (!stop.stop_requested())
            call.Run("MsgWaitForMultipleObjectsEx", MsgWaitForMultipleObjectsEx, 0, nullptr, 8, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
    }
#endif
    w.keyboardThreadId.store(0);
}

#if OMNISTATS_ENABLE_LOW_LEVEL_HOOK
LRESULT CALLBACK InputManager::LowLevelKeyboardProc(int nCode, WPARAM wParam, LPARAM lParam) {
    auto* w = WorkerState::hookState;
    if (!w || w->stop.stop_requested() || nCode != HC_ACTION || !w->status) {
        return CallNextHookEx(nullptr, nCode, wParam, lParam);
    }

    w->keyboardCall.Run("low-level keyboard callback", [&] {
        const DWORD vk = reinterpret_cast<const KBDLLHOOKSTRUCT*>(lParam)->vkCode;
        const bool keyDown = wParam == WM_KEYDOWN || wParam == WM_SYSKEYDOWN;
        const bool capturing = w->status->inputCaptureActive.load(std::memory_order_relaxed);
        if (keyDown && capturing) {
            DWORD pid = 0;
            GetWindowThreadProcessId(GetForegroundWindow(), &pid);
            if (pid == GetCurrentProcessId()) w->Post(CaptureKeyMessage, vk);
        }

        const auto bindings = w->ReadBindings();
        const auto key = [&](Action action) { return static_cast<DWORD>(bindings[action].key); };
        const auto dispatch = [&](int id) { PostHotKey(*w, id, HotKeyScope::Game); };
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
        if (!IsRocketLeagueForeground() || (keyDown && ShortcutBindings::IsAlt(vk))) {
            w->sessionKeyDown = w->menuKeyDown = false;
            if (w->hookOverlayHeld) w->PostOverlayHeld(OverlayHoldSource::Keyboard, false, w->hookOverlayHeld);
            return;
        }
        if (vk == keyOverlay) {
            const bool isAltDown = (GetAsyncKeyState(VK_MENU) & 0x8000) != 0;
            w->PostOverlayHeld(OverlayHoldSource::Keyboard, keyDown && !isAltDown, w->hookOverlayHeld);
            return;
        }
        if (keyDown && ((GetAsyncKeyState(VK_CONTROL) | GetAsyncKeyState(VK_SHIFT) |
                         GetAsyncKeyState(VK_MENU) | GetAsyncKeyState(VK_LWIN) | GetAsyncKeyState(VK_RWIN)) &
                        0x8000))
            return;
        if (vk == key(Action::Menu)) {
            if (keyDown && !w->menuKeyDown) dispatch(HotKeyMenu);
            w->menuKeyDown = keyDown;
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
    int instance = -1;
    bool firstSample = true;
    bool overlayHeld = false;
    int lastReportedMapped = -1;
    int lastReportedRaw = -1;

    auto resetPreviousStates = [&]() {
        std::fill_n(prevControllerStates, MAX_TRACKED_BUTTONS, false);
        std::fill_n(prevRawControllerStates, 256, false);
        w.PostOverlayHeld(OverlayHoldSource::Gamepad, false, overlayHeld);
        lastReportedMapped = lastReportedRaw = -1;
    };

    auto closeDevice = [&] {
        if (controller) call.Run("SDL_GameControllerClose", SDL_GameControllerClose, controller);
        if (fallbackJoystick) call.Run("SDL_JoystickClose", SDL_JoystickClose, fallbackJoystick);
        controller = nullptr;
        fallbackJoystick = nullptr;
        instance = -1;
        firstSample = true;
        resetPreviousStates();
    };

    while (!stop.stop_requested()) {
        const auto now = std::chrono::steady_clock::now();

        if (w.rescanDevices.exchange(false) || now - lastScan >= std::chrono::seconds(2)) {
            lastScan = now;
            if (w.beforeGamepadScan) call.Run("simulated joystick scan", [&] { w.beforeGamepadScan(w, stop); });
            if (stop.stop_requested()) break;
            std::string preferred;
            {
                std::lock_guard lock(w.bindingsMutex);
                preferred = w.preferredDevice;
            }
            call.Run("SDL_JoystickUpdate", SDL_JoystickUpdate);
            if (stop.stop_requested()) break;
            // Device indices stay valid only while the joystick list is locked.
            call.Run("SDL_LockJoysticks", SDL_LockJoysticks);
            const int count = stop.stop_requested() ? 0 : call.Run("SDL_NumJoysticks", SDL_NumJoysticks);
            std::vector<ControllerDevice> devices;
            for (int i = 0; i < count && !stop.stop_requested(); ++i) {
                const bool mapped = call.Run("SDL_IsGameController", SDL_IsGameController, i) == SDL_TRUE;
                const char* name = call.Run("SDL_JoystickNameForIndex", SDL_JoystickNameForIndex, i);
                char guid[33]{};
                SDL_JoystickGetGUIDString(call.Run("SDL_JoystickGetDeviceGUID", SDL_JoystickGetDeviceGUID, i), guid, sizeof(guid));
                const auto id = std::string(mapped ? "pad:" : "raw:") + guid;
                int slot = 1;
                for (const auto& other : devices)
                    if (other.id.starts_with(id)) ++slot;
                const auto suffix = slot > 1 ? " #" + std::to_string(slot) : std::string{};
                devices.push_back({id + suffix, (name ? name : "Controller") + suffix,
                                   call.Run("SDL_JoystickGetDeviceInstanceID", SDL_JoystickGetDeviceInstanceID, i), mapped});
            }
            const int selected = InputBindings::SelectDevice(devices, preferred, [&](int index) {
                if (stop.stop_requested() || devices[index].instance < 0) return false;
                const auto& device = devices[index];
                if (device.instance == instance && device.mapped == (controller != nullptr)) return true;
                SDL_GameController* nextPad = nullptr;
                SDL_Joystick* nextJoystick = nullptr;
                if (device.mapped)
                    nextPad = call.Run("SDL_GameControllerOpen", SDL_GameControllerOpen, index);
                else
                    nextJoystick = call.Run("SDL_JoystickOpen", SDL_JoystickOpen, index);
                if (!nextPad && !nextJoystick) return false;
                closeDevice();
                controller = nextPad;
                fallbackJoystick = nextJoystick;
                instance = device.instance;
                return true;
            });
            call.Run("SDL_UnlockJoysticks", SDL_UnlockJoysticks);
            if (stop.stop_requested()) break;
            if (selected < 0 && instance >= 0) closeDevice();
            w.PostControllerStatus(std::move(devices), selected);
        }

        if (stop.stop_requested()) break;
        if (w.status && w.controllerReady.load()) {
            const auto& status = *w.status;
            const auto bindings = call.Run("bindings snapshot", [&] { return w.ReadBindings(); });
            const bool inputCaptureActive = status.inputCaptureActive.load(std::memory_order_relaxed);
            auto reportButtons = [&](int mapped, int raw) {
                const bool reportMapped = mapped >= 0 && (inputCaptureActive || mapped != lastReportedMapped);
                const bool reportRaw = raw >= 0 && (inputCaptureActive || raw != lastReportedRaw);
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
                const bool inGame = !inputCaptureActive && IsRocketLeagueForeground();
                w.PostOverlayHeld(OverlayHoldSource::Gamepad, inGame && held(Action::Overlay, false), overlayHeld);
                if (inputCaptureActive || stop.stop_requested()) return;
                auto dispatch = [&](Action action, int id, HotKeyScope scope = HotKeyScope::Always) {
                    if (pressed(action)) PostHotKey(w, id, scope);
                };
                dispatch(Action::Menu, HotKeyMenu);
                if (!inGame) return;
                dispatch(Action::Cycle, HotKeyCycle, HotKeyScope::Overlay);
                dispatch(Action::Expand, HotKeyExpand, HotKeyScope::Overlay);
                dispatch(Action::Session, HotKeySession, HotKeyScope::Overlay);
                dispatch(Action::PanLeft, HotKeyPanLeft, HotKeyScope::Graph);
                dispatch(Action::PanRight, HotKeyPanRight, HotKeyScope::Graph);
            };

            if (controller != nullptr) {
                if (!call.Run("SDL_GameControllerGetAttached", SDL_GameControllerGetAttached, controller)) {
                    closeDevice();
                    w.PostControllerStatus({}, -1);
                    lastScan = now - std::chrono::seconds(2);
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
                        if (currentStates[b] && !prevControllerStates[b]) lastMapped = b;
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
                        if (currentStates[i] && !prevControllerStates[i]) lastMapped = i;
                    }

                    SDL_Joystick* rawJoystick = call.Run("SDL_GameControllerGetJoystick", SDL_GameControllerGetJoystick, controller);
                    const int rawButtonCount = rawJoystick && !stop.stop_requested()
                                                   ? call.Run("SDL_JoystickNumButtons", SDL_JoystickNumButtons, rawJoystick)
                                                   : 0;
                    for (int b = 0; b < rawButtonCount && b < 256 && !stop.stop_requested(); ++b) {
                        if (call.Run("SDL_JoystickGetButton", SDL_JoystickGetButton, rawJoystick, b)) {
                            currentRawControllerStates[b] = true;
                            if (!prevRawControllerStates[b]) lastRaw = b;
                        }
                    }

                    if (stop.stop_requested()) break;
                    if (!firstSample) {
                        reportButtons(lastMapped, lastRaw);
                        call.Run("gamepad action", dispatchButtons, currentStates, prevControllerStates,
                                 MAX_TRACKED_BUTTONS, currentRawControllerStates, prevRawControllerStates);
                    }
                    firstSample = false;
                    std::copy_n(currentStates, MAX_TRACKED_BUTTONS, prevControllerStates);
                    std::copy_n(currentRawControllerStates, 256, prevRawControllerStates);
                }
            } else if (fallbackJoystick != nullptr) {
                if (!call.Run("SDL_JoystickGetAttached", SDL_JoystickGetAttached, fallbackJoystick)) {
                    closeDevice();
                    w.PostControllerStatus({}, -1);
                    lastScan = now - std::chrono::seconds(2);
                } else {
                    if (stop.stop_requested()) break;
                    call.Run("SDL_JoystickUpdate", SDL_JoystickUpdate);
                    if (stop.stop_requested()) break;
                    const int numButtons = call.Run("SDL_JoystickNumButtons", SDL_JoystickNumButtons, fallbackJoystick);

                    bool currentStates[256] = {false};
                    int lastRaw = -1;
                    for (int b = 0; b < numButtons && b < 256 && !stop.stop_requested(); ++b) {
                        currentStates[b] = call.Run("SDL_JoystickGetButton", SDL_JoystickGetButton, fallbackJoystick, b) != 0;
                        if (currentStates[b] && !prevRawControllerStates[b]) lastRaw = b;
                    }

                    if (stop.stop_requested()) break;
                    if (!firstSample) {
                        reportButtons(-1, lastRaw);
                        call.Run("gamepad action", dispatchButtons, nullptr, nullptr, 0, currentStates, prevRawControllerStates);
                    }
                    firstSample = false;
                    std::copy_n(currentStates, 256, prevRawControllerStates);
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