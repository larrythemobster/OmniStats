#include <gtest/gtest.h>
#include "../SessionTestState.hpp"
#include "platform/InputManager.hpp"
#include "platform/KeyPressSimulator.hpp"
#include "core/config/Config.hpp"
#include "ui/UiState.hpp"
#include "ui/rml/services/ShortcutBindings.hpp"
#include "network/telemetry/TelemetryManager.hpp"
#define SDL_MAIN_HANDLED
#include <SDL2/SDL.h>
#include <chrono>
#include <condition_variable>
#include <future>
#include <memory>
#include <mutex>
#include <semaphore>

TEST(KeyPressSimulatorTest, ForegroundGuardRequiresRocketLeagueProcessNotTitle) {
    EXPECT_TRUE(IsRocketLeagueImagePath(L"C:\\Games\\rocketleague\\Binaries\\Win64\\RocketLeague.exe"));
    EXPECT_TRUE(IsRocketLeagueImagePath(L"D:/Epic/rocketleague.EXE"));
    EXPECT_FALSE(IsRocketLeagueImagePath(L"C:\\Program Files\\Browser\\browser.exe"));
    EXPECT_FALSE(IsRocketLeagueImagePath(L"C:\\Tools\\NotRocketLeague.exe"));
    EXPECT_FALSE(IsRocketLeagueWindow(nullptr));

    HWND impostor = CreateWindowExW(0, L"STATIC", L"Rocket League (64-bit, DX11)", WS_POPUP, 0, 0, 10, 10, nullptr, nullptr,
                                    GetModuleHandleW(nullptr), nullptr);
    ASSERT_NE(impostor, nullptr);
    EXPECT_FALSE(IsRocketLeagueWindow(impostor));
    DestroyWindow(impostor);
}

TEST(InputShortcutTest, DefaultAndLegacyMenuKeysNeverClaimUnmodifiedWindowsInput) {
    const ConfigData defaults;
    EXPECT_EQ(defaults.key_menu, VK_F5);
    InputBindings::GlobalMenu registration;
    auto unexpected = [](auto...) { ADD_FAILURE() << "No Windows registration expected"; return false; };
    EXPECT_TRUE(registration.Replace(defaults.key_menu_global, unexpected, unexpected));
    EXPECT_FALSE(registration.Replace('A', unexpected, unexpected));
    EXPECT_FALSE(registration.Replace(VK_TAB, unexpected, unexpected));

    for (const int key : {VK_F5, static_cast<int>('A')}) {
        InputBindings::KeyEdge edge;
        EXPECT_FALSE(edge.Pressed(key, false, false));
        EXPECT_FALSE(edge.Pressed(key, true, false));
        EXPECT_FALSE(edge.Pressed(key, true, true));
        EXPECT_FALSE(edge.Pressed(key, false, true));
        EXPECT_TRUE(edge.Pressed(key, true, true));
        EXPECT_FALSE(edge.Pressed(key, true, true));
        EXPECT_FALSE(edge.Pressed(VK_F10, true, true));
    }
}

TEST(InputShortcutTest, GlobalConflictKeepsThePreviousCombinationUntilReplacementSucceeds) {
    InputBindings::GlobalMenu registration;
    std::vector<int> released;
    auto acquire = [](int, UINT modifiers, int key) {
        EXPECT_EQ(modifiers, MOD_CONTROL | MOD_SHIFT | MOD_NOREPEAT);
        return key != VK_F8;
    };
    auto release = [&](int id) { released.push_back(id); };
    ASSERT_TRUE(registration.Replace(VK_F10, acquire, release));
    const int first = registration.id;
    EXPECT_FALSE(registration.Replace(VK_F8, acquire, release));
    EXPECT_TRUE(released.empty());
    EXPECT_EQ(registration.id, first);
    EXPECT_EQ(registration.key, VK_F10);
    ASSERT_TRUE(registration.Replace(VK_F11, acquire, release));
    EXPECT_NE(registration.id, first);
    EXPECT_EQ(released, std::vector<int>{first});
    const int second = registration.id;
    ASSERT_TRUE(registration.Replace(-1, acquire, release));
    EXPECT_EQ(released, (std::vector<int>{first, second}));
    EXPECT_EQ(registration.key, -1);
}

class InputManagerActionTest : public ::testing::Test {
  protected:
    using WorkerState = InputManager::WorkerState;
    using WorkerHook = InputManager::WorkerHook;
    using HotKeyScope = InputManager::HotKeyScope;

    void SetUp() override {
        SetGraphPreferences(true, false);
        m_manager = std::make_unique<InputManager>(m_state, m_telemetry);
        m_manager->StartMessageWindow();
    }

    void TearDown() override {
        m_manager.reset();
        Config::Update([this](ConfigData& config) { config = m_originalConfig; }, false);
    }

    static void SetGraphPreferences(bool showExtraPlaylists, bool graphDefaultLifetime) {
        Config::Update([=](ConfigData& config) {
            config.show_extra_playlists = showExtraPlaylists;
            config.graph_default_lifetime = graphDefaultLifetime;
        },
                       false);
    }

    static bool PostHotKey(const WorkerState& worker, InputManager::HotKeyId id, HotKeyScope scope) {
        return InputManager::PostHotKey(worker, id, scope);
    }

    bool PostHotKey(InputManager::HotKeyId id, HotKeyScope scope = HotKeyScope::Always) {
        return PostHotKey(*m_manager->m_workers, id, scope);
    }

    bool PostHold(OverlayHoldSource source, bool held) {
        return PostMessageW(Window(), InputManager::OverlayHoldMessage, static_cast<WPARAM>(source), held);
    }

    bool PostCapturedKey(int key) {
        return PostMessageW(Window(), InputManager::CaptureKeyMessage, key, 0);
    }

    bool PostControllerButtons(int mapped, int raw, bool captured) {
        return PostMessageW(Window(), InputManager::ControllerButtonsMessage, MAKEWPARAM(mapped + 1, captured), raw + 1);
    }

    void Dispatch(InputManager::HotKeyId id) {
        ASSERT_TRUE(PostHotKey(id));
        PumpMessages();
    }

    void PumpMessages() {
        MSG message{};
        while (PeekMessageW(&message, Window(), 0, 0, PM_REMOVE)) {
            DispatchMessageW(&message);
        }
    }

    bool PumpOneHotKey() {
        MSG message{};
        if (!PeekMessageW(&message, Window(), InputManager::HotKeyMessage, InputManager::HotKeyMessage, PM_REMOVE)) return false;
        DispatchMessageW(&message);
        return true;
    }

    void StartWorkers(WorkerHook keyboard, WorkerHook gamepad) {
        m_manager.reset();
        m_manager = std::unique_ptr<InputManager>(new InputManager(m_state, m_telemetry, std::move(keyboard), std::move(gamepad)));
        m_manager->Start();
    }

    HWND Window() const {
        return m_manager->m_window;
    }

    ConfigData m_originalConfig = Config::Read();
    std::shared_ptr<UiState> m_state = std::make_shared<UiState>();
    std::shared_ptr<TelemetryManager> m_telemetry = std::make_shared<TelemetryManager>();
    std::unique_ptr<InputManager> m_manager;
};

TEST_F(InputManagerActionTest, AltAndDuplicateKeysLeaveTheOverlayBindingIntact) {
    Config::Update([](ConfigData& c) {
        c.key_overlay = VK_TAB;
        c.key_session = VK_F8;
    },
                   false);
    InputCaptureService capture;
    capture.BeginCapture(m_state, BindCaptureTarget::KeyOverlay);
    for (int vk : {VK_MENU, VK_LMENU, VK_RMENU, VK_F8}) {
        m_state->ui.lastKeyboardKeyPressed = vk;
        ASSERT_TRUE(capture.Update(m_state));
        EXPECT_TRUE(capture.IsCapturing());
        EXPECT_FALSE(m_state->ui.shortcutError.empty());
        EXPECT_EQ(Config::Read().key_overlay, VK_TAB);
    }
    EXPECT_NE(m_state->ui.shortcutError.find("Session view"), std::string::npos);
    m_state->ui.lastKeyboardKeyPressed = VK_ESCAPE;
    ASSERT_TRUE(capture.Update(m_state));
    EXPECT_FALSE(capture.IsCapturing());
    EXPECT_TRUE(m_state->ui.shortcutError.empty());
}

TEST_F(InputManagerActionTest, GlobalCaptureRejectsTypingAndDoesNotReplaceTheGameKey) {
    const auto config = Config::Read();
    InputCaptureService capture;
    capture.BeginCapture(m_state, BindCaptureTarget::KeyGlobalMenu);
    m_state->ui.lastKeyboardKeyPressed = 'J';
    ASSERT_TRUE(capture.Update(m_state));
    EXPECT_TRUE(capture.IsCapturing());
    EXPECT_FALSE(m_state->ui.shortcutError.empty());
    EXPECT_EQ(Config::Read().key_menu_global, config.key_menu_global);
    EXPECT_EQ(Config::Read().key_menu, config.key_menu);
    capture.FinishCapture(m_state);
}

TEST_F(InputManagerActionTest, SessionPanelTogglesWithoutOverlayActivation) {
    m_state->SetOverlayVisible(false);

    Dispatch(InputManager::HotKeySession);
    EXPECT_TRUE(m_state->ui.showSessionView);
    EXPECT_FALSE(m_state->ui.showMenu);

    Dispatch(InputManager::HotKeySession);
    EXPECT_FALSE(m_state->ui.showSessionView);
}

TEST_F(InputManagerActionTest, ClosingSessionPanelAlsoClosesGraphSubview) {
    m_state->SetOverlayVisible(false);
    m_state->ui.showSessionView = true;
    m_state->SetGraphVisible(true);

    Dispatch(InputManager::HotKeySession);
    EXPECT_FALSE(m_state->ui.showSessionView);
    EXPECT_FALSE(m_state->ui.showGraphView);
}

TEST_F(InputManagerActionTest, OverlayRemainsVisibleUntilBothSourcesRelease) {
    ASSERT_TRUE(PostHold(OverlayHoldSource::Keyboard, true));
    ASSERT_TRUE(PostHold(OverlayHoldSource::Gamepad, true));
    EXPECT_FALSE(m_state->ui.showOverlay);
    EXPECT_FALSE(m_telemetry->HasMilestone(TelemetryManager::Milestone::OverlayToggle));
    PumpMessages();
    EXPECT_TRUE(m_state->ui.showOverlay);
    EXPECT_TRUE(m_telemetry->HasMilestone(TelemetryManager::Milestone::OverlayToggle));

    Dispatch(InputManager::HotKeySession);
    ASSERT_TRUE(PostHold(OverlayHoldSource::Keyboard, false));
    PumpMessages();
    EXPECT_TRUE(m_state->ui.showOverlay);
    ASSERT_TRUE(PostHold(OverlayHoldSource::Gamepad, false));
    PumpMessages();
    EXPECT_FALSE(m_state->ui.showOverlay);
    EXPECT_TRUE(m_state->ui.showSessionView);
}

TEST_F(InputManagerActionTest, HiddenWindowAppliesPostedHotkeyOnceWithoutTakingFocus) {
    EXPECT_FALSE(IsWindowVisible(Window()));
    const HWND before = GetFocus();
    ASSERT_TRUE(PostHotKey(InputManager::HotKeySession));
    EXPECT_FALSE(m_state->ui.showSessionView);

    ASSERT_TRUE(PumpOneHotKey());
    EXPECT_TRUE(m_state->ui.showSessionView);
    EXPECT_FALSE(PumpOneHotKey());
    EXPECT_EQ(GetFocus(), before);
}

TEST_F(InputManagerActionTest, GamepadActionUsesAnEarlierHoldFromTheSamePoll) {
    ASSERT_TRUE(PostHotKey(InputManager::HotKeySession, HotKeyScope::Overlay));
    ASSERT_TRUE(PostHold(OverlayHoldSource::Gamepad, true));
    ASSERT_TRUE(PumpOneHotKey());
    EXPECT_FALSE(m_state->ui.showSessionView);
    ASSERT_TRUE(PostHotKey(InputManager::HotKeySession, HotKeyScope::Overlay));
    PumpMessages();
    EXPECT_TRUE(m_state->ui.showSessionView);
}

TEST_F(InputManagerActionTest, CaptureReceivesKeyAndSuppressesQueuedHotkeyAndEscape) {
    m_state->ui.showMenu = true;
    m_state->ui.dashboardLayoutEditMode = true;
    ASSERT_TRUE(PostHotKey(InputManager::HotKeyMenu));
    m_state->status->inputCaptureActive.store(true);
    ASSERT_TRUE(PostCapturedKey(VK_F10));
    ASSERT_TRUE(PostControllerButtons(4, 9, true));
    EXPECT_EQ(m_state->status->lastControllerButtonPressed.load(), -1);

    PumpMessages();
    EXPECT_TRUE(m_state->ui.showMenu);
    EXPECT_TRUE(m_state->ui.dashboardLayoutEditMode);
    EXPECT_EQ(m_state->ui.lastKeyboardKeyPressed, VK_F10);
    EXPECT_EQ(m_state->status->lastControllerButtonPressed.load(), 4);
    EXPECT_EQ(m_state->status->lastRawControllerButtonPressed.load(), 9);

    ASSERT_TRUE(PostControllerButtons(5, 10, false));
    PumpMessages();
    EXPECT_EQ(m_state->status->lastControllerButtonPressed.load(), 4);
    EXPECT_EQ(m_state->status->lastRawControllerButtonPressed.load(), 9);

    EXPECT_FALSE(InputManager::HandleWindowMessage(WM_KEYDOWN, VK_ESCAPE, 0));
    EXPECT_EQ(m_state->ui.lastKeyboardKeyPressed, VK_ESCAPE);
    EXPECT_TRUE(m_state->ui.showMenu);

    m_state->status->inputCaptureActive.store(false);
    EXPECT_TRUE(InputManager::HandleWindowMessage(WM_KEYDOWN, VK_ESCAPE, 0));
    EXPECT_FALSE(m_state->ui.showMenu);
    EXPECT_FALSE(m_state->ui.dashboardLayoutEditMode);
}

TEST_F(InputManagerActionTest, LayoutShortcutIsLocalNonRepeatingAndEscapeEndsEditingWithoutSettings) {
    struct KeyState {
        BYTE saved[256]{};
        ~KeyState() {
            SetKeyboardState(saved);
        }
    } keys;
    ASSERT_TRUE(GetKeyboardState(keys.saved));
    BYTE ctrl[256]{};
    ctrl[VK_CONTROL] = 0x80;
    ASSERT_TRUE(SetKeyboardState(ctrl));

    EXPECT_FALSE(InputManager::HandleWindowMessage(WM_KEYDOWN, 'E', 0));
    m_state->ui.showMenu = true;
    m_state->status->inputCaptureActive.store(true);
    EXPECT_FALSE(InputManager::HandleWindowMessage(WM_KEYDOWN, 'E', 0));
    EXPECT_EQ(m_state->ui.lastKeyboardKeyPressed, 'E');
    EXPECT_FALSE(m_state->ui.dashboardLayoutEditMode);
    m_state->status->inputCaptureActive.store(false);

    EXPECT_TRUE(InputManager::HandleWindowMessage(WM_KEYDOWN, 'E', 0));
    EXPECT_FALSE(m_state->ui.showMenu);
    EXPECT_TRUE(m_state->ui.dashboardLayoutEditMode);
    EXPECT_TRUE(InputManager::HandleWindowMessage(WM_KEYDOWN, 'E', 1L << 30));
    EXPECT_TRUE(m_state->ui.dashboardLayoutEditMode);
    EXPECT_TRUE(InputManager::HandleWindowMessage(WM_KEYDOWN, VK_ESCAPE, 0));
    EXPECT_FALSE(m_state->ui.dashboardLayoutEditMode);
    EXPECT_FALSE(InputManager::HandleWindowMessage(WM_KEYDOWN, VK_ESCAPE, 0));
}

TEST_F(InputManagerActionTest, BothWorkersApplyAnOrderedBurstExactlyOnce) {
    using namespace std::chrono_literals;
    constexpr int pairs = 512;
    struct Burst {
        std::binary_semaphore keyboard{1};
        std::binary_semaphore gamepad{0};
        std::promise<bool> keyboardPosted;
        std::promise<bool> gamepadPosted;
        std::mutex mutex;
        std::condition_variable_any park;
    };
    auto burst = std::make_shared<Burst>();
    auto run = [burst](bool keyboard, const WorkerState& worker, std::stop_token stop) {
        auto& turn = keyboard ? burst->keyboard : burst->gamepad;
        auto& next = keyboard ? burst->gamepad : burst->keyboard;
        const auto id = keyboard ? InputManager::HotKeyPanLeft : InputManager::HotKeyPanRight;
        int sent = 0;
        while (sent < pairs && turn.try_acquire_for(2s)) {
            const bool posted = PostHotKey(worker, id, HotKeyScope::Graph);
            next.release();
            if (!posted) break;
            ++sent;
        }
        (keyboard ? burst->keyboardPosted : burst->gamepadPosted).set_value(sent == pairs);
        std::unique_lock lock(burst->mutex);
        burst->park.wait(lock, stop, [] { return false; });
    };
    auto keyboardPosted = burst->keyboardPosted.get_future();
    auto gamepadPosted = burst->gamepadPosted.get_future();
    m_state->SetGraphVisible(true);
    m_state->ui.showLifetimeGraph = true;
    m_state->ui.lifetimeGraphPointCount = 40;
    StartWorkers([run](const WorkerState& w, std::stop_token stop) { run(true, w, stop); },
                 [run](const WorkerState& w, std::stop_token stop) { run(false, w, stop); });
    ASSERT_EQ(keyboardPosted.wait_for(2s), std::future_status::ready);
    ASSERT_EQ(gamepadPosted.wait_for(2s), std::future_status::ready);
    ASSERT_TRUE(keyboardPosted.get());
    ASSERT_TRUE(gamepadPosted.get());
    EXPECT_EQ(m_state->ui.graphOffset, 0);

    for (int i = 0; i < pairs * 2; ++i) {
        SCOPED_TRACE(i);
        ASSERT_TRUE(PumpOneHotKey());
        EXPECT_EQ(m_state->ui.graphOffset, i % 2 == 0 ? 5 : 0);
    }
    EXPECT_FALSE(PumpOneHotKey());
}

TEST_F(InputManagerActionTest, ClosingSessionPanelRestoresPreferredGraphAfterShortcutOverride) {
    for (const bool lifetime : {false, true}) {
        SCOPED_TRACE(lifetime);
        SetGraphPreferences(true, lifetime);
        m_state->ui.showLifetimeGraph = lifetime;
        Dispatch(InputManager::HotKeySession);
        Dispatch(InputManager::HotKeyExpand);
        Dispatch(InputManager::HotKeyLifetimeGraph);
        EXPECT_EQ(m_state->ui.showLifetimeGraph, !lifetime);
        m_state->ui.graphOffset = 10;

        Dispatch(InputManager::HotKeySession);
        EXPECT_FALSE(m_state->ui.showSessionView);
        EXPECT_FALSE(m_state->ui.showGraphView);
        EXPECT_EQ(m_state->ui.showLifetimeGraph, lifetime);
        EXPECT_EQ(m_state->ui.graphOffset, 0);
    }
}

TEST_F(InputManagerActionTest, LifetimeHotkeySwitchesTheGraphWithoutOpeningCards) {
    m_state->ui.graphOffset = 10;

    Dispatch(InputManager::HotKeyLifetimeGraph);
    EXPECT_TRUE(m_state->ui.showLifetimeGraph);
    EXPECT_FALSE(m_state->ui.showSessionView);
    EXPECT_FALSE(m_state->ui.showGraphView);
    EXPECT_EQ(m_state->ui.graphOffset, 0);

    // An open graph card stays open while it switches back.
    m_state->ui.showSessionView = true;
    m_state->SetGraphVisible(true);
    m_state->ui.graphOffset = 5;
    Dispatch(InputManager::HotKeyLifetimeGraph);
    EXPECT_FALSE(m_state->ui.showLifetimeGraph);
    EXPECT_TRUE(m_state->ui.showSessionView);
    EXPECT_TRUE(m_state->ui.showGraphView);
    EXPECT_EQ(m_state->ui.graphOffset, 0);
}

TEST_F(InputManagerActionTest, PanHotkeysScrollGraphWindow) {
    m_state->ui.showSessionView = true;
    m_state->SetGraphVisible(true);
    m_state->ui.showLifetimeGraph = true;
    m_state->ui.lifetimeGraphPointCount = 40;
    EXPECT_EQ(m_state->ui.graphOffset, 0);

    // Pan older (left)
    Dispatch(InputManager::HotKeyPanLeft);
    EXPECT_EQ(m_state->ui.graphOffset, 5);

    Dispatch(InputManager::HotKeyPanLeft);
    EXPECT_EQ(m_state->ui.graphOffset, 10);

    // Pan newer (right)
    Dispatch(InputManager::HotKeyPanRight);
    EXPECT_EQ(m_state->ui.graphOffset, 5);
}

TEST_F(InputManagerActionTest, SessionPanHotkeyClampsToVisibleSamples) {
    m_state->ui.showSessionView = true;
    m_state->SetGraphVisible(true);
    m_state->ui.showLifetimeGraph = false;
    m_state->ui.graphMmrCategory = MmrCategory::TwoVTwo;
    LiveMatchStoreTestAccess::Update(*m_state->liveMatch, [](MatchState& match) {
        match.mmrOwnerPrimaryId = "fixture";
        for (int i = 0; i < 26; ++i)
            AddGraphFixtureMatch(match, "fixture", "2v2", std::to_string(i), 1200 + i, i + 1);
        match.RecordGraphSlot("fixture", "2v2", "hidden", 0, MatchState::GraphProvisional{76, 1216});
    });

    Dispatch(InputManager::HotKeyPanLeft);
    EXPECT_EQ(m_state->ui.graphOffset, 1);
    Dispatch(InputManager::HotKeyPanRight);
    EXPECT_EQ(m_state->ui.graphOffset, 0);
}

TEST_F(InputManagerActionTest, WindowHotkeyMessagesAreNotAnInputPath) {
    EXPECT_FALSE(InputManager::HandleWindowMessage(
        WM_HOTKEY,
        InputManager::HotKeySession,
        0));
    EXPECT_FALSE(m_state->ui.showSessionView);
}

TEST_F(InputManagerActionTest, F6TemporarilyOverridesFollowedGraphPlaylist) {
    Config::Update([](ConfigData& config) {
        config.mmr_category = "best";
        config.auto_switch_mmr_category = true;
        config.graph_mmr_category = "2v2";
        config.graph_follow_current_playlist = true;
    },
                   false);
    m_state->SetOverlayVisible(false);
    m_state->ui.showSessionView = true;

    Dispatch(InputManager::HotKeyCycle);

    EXPECT_EQ(
        m_state->ui.rosterMmrCategory,
        MmrCategory::OneVOne);
    EXPECT_EQ(
        m_state->ui.graphMmrCategory,
        MmrCategory::ThreeVThree);
    const ConfigData changed = Config::Read();
    EXPECT_EQ(changed.mmr_category, "1v1");
    EXPECT_EQ(changed.graph_mmr_category, "2v2");
    EXPECT_TRUE(changed.graph_follow_current_playlist);
    EXPECT_TRUE(changed.auto_switch_mmr_category);
}

TEST_F(InputManagerActionTest, F6CyclesOnlyRosterWhenGraphFollowIsOff) {
    Config::Update([](ConfigData& config) {
        config.mmr_category = "best";
        config.auto_switch_mmr_category = true;
        config.graph_mmr_category = "2v2";
        config.graph_follow_current_playlist = false;
    },
                   false);
    m_state->SetOverlayVisible(false);
    m_state->ui.showSessionView = false;
    m_state->ui.graphOffset = 5;

    Dispatch(InputManager::HotKeyCycle);

    EXPECT_EQ(m_state->ui.rosterMmrCategory, MmrCategory::OneVOne);
    EXPECT_EQ(m_state->ui.graphMmrCategory, MmrCategory::TwoVTwo);
    EXPECT_EQ(m_state->ui.graphOffset, 5);
    const ConfigData changed = Config::Read();
    EXPECT_EQ(changed.mmr_category, "1v1");
    EXPECT_EQ(changed.graph_mmr_category, "2v2");
    EXPECT_FALSE(changed.graph_follow_current_playlist);
    EXPECT_TRUE(changed.auto_switch_mmr_category);
}

TEST_F(InputManagerActionTest, F6PreservesHiddenExtraPlaylistRules) {
    Config::Update([](ConfigData& config) {
        config.mmr_category = "3v3";
        config.graph_mmr_category = "3v3";
        config.graph_follow_current_playlist = false;
        config.show_extra_playlists = false;
    },
                   false);

    Dispatch(InputManager::HotKeyCycle);

    EXPECT_EQ(
        m_state->ui.rosterMmrCategory,
        MmrCategory::Casual);
    EXPECT_EQ(m_state->ui.graphMmrCategory, MmrCategory::ThreeVThree);
    EXPECT_EQ(Config::Read().graph_mmr_category, "3v3");
}

class InputManagerShutdownTest : public ::testing::Test {
  protected:
    static std::unique_ptr<InputManager> MakeManager(std::shared_ptr<UiState> state,
                                                     InputManager::WorkerHook beforeGamepadScan) {
        return std::unique_ptr<InputManager>(new InputManager(std::move(state), nullptr, {}, std::move(beforeGamepadScan)));
    }

    static auto GamepadThreadHandle(InputManager& manager) {
        HANDLE handle = nullptr;
        DuplicateHandle(GetCurrentProcess(), manager.m_gamepadThread.native_handle(), GetCurrentProcess(),
                        &handle, SYNCHRONIZE, FALSE, 0);
        return std::unique_ptr<void, decltype(&CloseHandle)>(handle, CloseHandle);
    }

    static HWND Window(InputManager& manager) {
        return manager.m_window;
    }

    static bool PostMenu(const InputManager::WorkerState& worker) {
        return InputManager::PostHotKey(worker, InputManager::HotKeyMenu);
    }

    static bool TakeMenuMessage(InputManager& manager, MSG& message) {
        return PostMenu(*manager.m_workers) &&
               PeekMessageW(&message, Window(manager), InputManager::HotKeyMessage, InputManager::HotKeyMessage, PM_REMOVE);
    }
};

TEST_F(InputManagerShutdownTest, StopBeforeStartIsAnIdempotentNoOp) {
    auto state = std::make_shared<UiState>();
    InputManager manager(state);
    state->SetOverlayVisible(true);

    EXPECT_EQ(manager.Stop(), InputManager::StopResult::Stopped);
    EXPECT_EQ(manager.Stop(), InputManager::StopResult::Stopped);
    EXPECT_TRUE(state->ui.showOverlay);
}

TEST_F(InputManagerShutdownTest, ImmediateStopDoesNotNeedAPublishedKeyboardThreadId) {
    auto state = std::make_shared<UiState>();
    InputManager manager(state);
    state->SetOverlayVisible(true);

    manager.Start();
    EXPECT_EQ(manager.Stop(), InputManager::StopResult::Stopped);
    EXPECT_EQ(manager.Stop(), InputManager::StopResult::Stopped);
    EXPECT_FALSE(state->ui.showOverlay);

    state->ui.showMenu = true;
    EXPECT_FALSE(InputManager::HandleWindowMessage(WM_KEYDOWN, VK_ESCAPE, 0));
    EXPECT_TRUE(state->ui.showMenu);
}

TEST_F(InputManagerShutdownTest, MessageDispatchedAfterStopDoesNothing) {
    auto state = std::make_shared<UiState>();
    InputManager manager(state);
    manager.Start();

    MSG delivered{};
    ASSERT_TRUE(TakeMenuMessage(manager, delivered));
    DispatchMessageW(&delivered);
    ASSERT_TRUE(state->ui.showMenu);

    MSG late{};
    ASSERT_TRUE(TakeMenuMessage(manager, late));
    EXPECT_EQ(manager.Stop(), InputManager::StopResult::Stopped);
    EXPECT_FALSE(IsWindow(late.hwnd));
    EXPECT_FALSE(PostMessageW(late.hwnd, late.message, late.wParam, late.lParam));
    DispatchMessageW(&late);
    EXPECT_TRUE(state->ui.showMenu);
}

TEST_F(InputManagerShutdownTest, TimedOutGamepadWorkerCanFinishAfterManagerDestruction) {
    using namespace std::chrono_literals;
    struct Gate {
        std::promise<void> entered;
        std::promise<void> release;
        std::promise<bool> latePost;
    };
    auto gate = std::make_shared<Gate>();
    auto entered = gate->entered.get_future();
    auto latePost = gate->latePost.get_future();
    auto state = std::make_shared<UiState>();
    std::weak_ptr<UiState> observed = state;
    auto manager = MakeManager(std::move(state), [gate](const auto& worker, std::stop_token) {
        gate->entered.set_value();
        // Bound the test even if Stop regresses to an unbounded join.
        gate->release.get_future().wait_for(5s);
        gate->latePost.set_value(PostMenu(worker));
    });
    auto release = std::unique_ptr<Gate, void (*)(Gate*)>(gate.get(), [](Gate* g) { g->release.set_value(); });
    manager->Start();
    ASSERT_EQ(entered.wait_for(2s), std::future_status::ready);
    const auto worker = GamepadThreadHandle(*manager);
    ASSERT_TRUE(worker);

    auto runningState = observed.lock();
    ASSERT_TRUE(runningState);
    runningState->ui.controllerConnected = true;
    const auto start = std::chrono::steady_clock::now();
    ASSERT_EQ(manager->Stop(), InputManager::StopResult::TimedOut);
    const auto elapsed = std::chrono::steady_clock::now() - start;
    EXPECT_LT(elapsed, 2500ms);
    EXPECT_EQ(manager->Stop(), InputManager::StopResult::TimedOut);
    manager.reset();
    EXPECT_FALSE(runningState->ui.controllerConnected);
    runningState.reset();
    EXPECT_TRUE(observed.expired());

    release.reset();
    ASSERT_EQ(WaitForSingleObject(worker.get(), 2000), WAIT_OBJECT_0);
    ASSERT_EQ(latePost.wait_for(0s), std::future_status::ready);
    EXPECT_FALSE(latePost.get());
    SDL_QuitSubSystem(SDL_INIT_GAMECONTROLLER | SDL_INIT_JOYSTICK);
}
