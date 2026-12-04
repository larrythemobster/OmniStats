#include <gtest/gtest.h>
#include "platform/InputManager.hpp"
#include "platform/KeyPressSimulator.hpp"
#include "core/config/Config.hpp"
#include "core/state/SessionState.hpp"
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
    std::shared_ptr<SessionState> m_state = std::make_shared<SessionState>();
    std::shared_ptr<TelemetryManager> m_telemetry = std::make_shared<TelemetryManager>();
    std::unique_ptr<InputManager> m_manager;
};

TEST_F(InputManagerActionTest, SessionPanelTogglesWithoutOverlayActivation) {
    m_state->ui.showOverlay.store(false);

    Dispatch(InputManager::HotKeySession);
    EXPECT_TRUE(m_state->ui.showSessionView.load());
    EXPECT_FALSE(m_state->ui.showMenu.load());

    Dispatch(InputManager::HotKeySession);
    EXPECT_FALSE(m_state->ui.showSessionView.load());
}

TEST_F(InputManagerActionTest, ClosingSessionPanelAlsoClosesGraphSubview) {
    m_state->ui.showOverlay.store(false);
    m_state->ui.showSessionView.store(true);
    m_state->ui.showGraphView.store(true);

    Dispatch(InputManager::HotKeySession);
    EXPECT_FALSE(m_state->ui.showSessionView.load());
    EXPECT_FALSE(m_state->ui.showGraphView.load());
}

TEST_F(InputManagerActionTest, OverlayRemainsVisibleUntilBothSourcesRelease) {
    ASSERT_TRUE(PostHold(OverlayHoldSource::Keyboard, true));
    ASSERT_TRUE(PostHold(OverlayHoldSource::Gamepad, true));
    EXPECT_FALSE(m_state->ui.showOverlay.load());
    EXPECT_FALSE(m_telemetry->HasMilestone(TelemetryManager::Milestone::OverlayToggle));
    PumpMessages();
    EXPECT_TRUE(m_state->ui.showOverlay.load());
    EXPECT_TRUE(m_telemetry->HasMilestone(TelemetryManager::Milestone::OverlayToggle));

    Dispatch(InputManager::HotKeySession);
    ASSERT_TRUE(PostHold(OverlayHoldSource::Keyboard, false));
    PumpMessages();
    EXPECT_TRUE(m_state->ui.showOverlay.load());
    ASSERT_TRUE(PostHold(OverlayHoldSource::Gamepad, false));
    PumpMessages();
    EXPECT_FALSE(m_state->ui.showOverlay.load());
    EXPECT_TRUE(m_state->ui.showSessionView.load());
}

TEST_F(InputManagerActionTest, HiddenWindowAppliesPostedHotkeyOnceWithoutTakingFocus) {
    EXPECT_FALSE(IsWindowVisible(Window()));
    const HWND before = GetFocus();
    ASSERT_TRUE(PostHotKey(InputManager::HotKeySession));
    EXPECT_FALSE(m_state->ui.showSessionView.load());

    ASSERT_TRUE(PumpOneHotKey());
    EXPECT_TRUE(m_state->ui.showSessionView.load());
    EXPECT_FALSE(PumpOneHotKey());
    EXPECT_EQ(GetFocus(), before);
}

TEST_F(InputManagerActionTest, GamepadActionUsesAnEarlierHoldFromTheSamePoll) {
    ASSERT_TRUE(PostHotKey(InputManager::HotKeySession, HotKeyScope::Overlay));
    ASSERT_TRUE(PostHold(OverlayHoldSource::Gamepad, true));
    ASSERT_TRUE(PumpOneHotKey());
    EXPECT_FALSE(m_state->ui.showSessionView.load());
    ASSERT_TRUE(PostHotKey(InputManager::HotKeySession, HotKeyScope::Overlay));
    PumpMessages();
    EXPECT_TRUE(m_state->ui.showSessionView.load());
}

TEST_F(InputManagerActionTest, CaptureReceivesKeyAndSuppressesQueuedHotkeyAndEscape) {
    m_state->ui.showMenu.store(true);
    m_state->ui.dashboardLayoutEditMode.store(true);
    ASSERT_TRUE(PostHotKey(InputManager::HotKeyMenu));
    m_state->ui.inputCaptureActive.store(true);
    ASSERT_TRUE(PostCapturedKey(VK_F10));
    ASSERT_TRUE(PostControllerButtons(4, 9, true));
    EXPECT_EQ(m_state->ui.lastControllerButtonPressed.load(), -1);

    PumpMessages();
    EXPECT_TRUE(m_state->ui.showMenu.load());
    EXPECT_TRUE(m_state->ui.dashboardLayoutEditMode.load());
    EXPECT_EQ(m_state->ui.lastKeyboardKeyPressed.load(), VK_F10);
    EXPECT_EQ(m_state->ui.lastControllerButtonPressed.load(), 4);
    EXPECT_EQ(m_state->ui.lastRawControllerButtonPressed.load(), 9);

    ASSERT_TRUE(PostControllerButtons(5, 10, false));
    PumpMessages();
    EXPECT_EQ(m_state->ui.lastControllerButtonPressed.load(), 4);
    EXPECT_EQ(m_state->ui.lastRawControllerButtonPressed.load(), 9);

    EXPECT_FALSE(InputManager::HandleWindowMessage(WM_KEYDOWN, VK_ESCAPE, 0));
    EXPECT_EQ(m_state->ui.lastKeyboardKeyPressed.load(), VK_ESCAPE);
    EXPECT_TRUE(m_state->ui.showMenu.load());

    m_state->ui.inputCaptureActive.store(false);
    EXPECT_TRUE(InputManager::HandleWindowMessage(WM_KEYDOWN, VK_ESCAPE, 0));
    EXPECT_FALSE(m_state->ui.showMenu.load());
    EXPECT_FALSE(m_state->ui.dashboardLayoutEditMode.load());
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
    m_state->ui.showGraphView.store(true);
    m_state->history.SetShowLifetimeGraph(true);
    m_state->ui.lifetimeGraphPointCount.store(40);
    StartWorkers([run](const WorkerState& w, std::stop_token stop) { run(true, w, stop); },
                 [run](const WorkerState& w, std::stop_token stop) { run(false, w, stop); });
    ASSERT_EQ(keyboardPosted.wait_for(2s), std::future_status::ready);
    ASSERT_EQ(gamepadPosted.wait_for(2s), std::future_status::ready);
    ASSERT_TRUE(keyboardPosted.get());
    ASSERT_TRUE(gamepadPosted.get());
    EXPECT_EQ(m_state->ui.graphOffset.load(), 0);

    for (int i = 0; i < pairs * 2; ++i) {
        SCOPED_TRACE(i);
        ASSERT_TRUE(PumpOneHotKey());
        EXPECT_EQ(m_state->ui.graphOffset.load(), i % 2 == 0 ? 5 : 0);
    }
    EXPECT_FALSE(PumpOneHotKey());
}

TEST_F(InputManagerActionTest, F7CyclesPreferredGraphOtherGraphAndStats) {
    m_state->ui.showOverlay.store(false);
    m_state->ui.showSessionView.store(true);

    for (const bool lifetime : {false, true}) {
        SCOPED_TRACE(lifetime);
        SetGraphPreferences(true, lifetime);
        m_state->ui.graphOffset.store(10);
        Dispatch(InputManager::HotKeyExpand);
        EXPECT_TRUE(m_state->ui.showGraphView.load());
        EXPECT_EQ(m_state->history.GetSnapshot()->showLifetimeGraph, lifetime);
        EXPECT_TRUE(m_telemetry->HasMilestone(TelemetryManager::Milestone::MmrGraphView));
        EXPECT_EQ(m_state->ui.graphOffset.load(), 0);

        Dispatch(InputManager::HotKeyExpand);
        EXPECT_TRUE(m_state->ui.showGraphView.load());
        EXPECT_EQ(m_state->history.GetSnapshot()->showLifetimeGraph, !lifetime);

        Dispatch(InputManager::HotKeyExpand);
        EXPECT_FALSE(m_state->ui.showGraphView.load());
        EXPECT_EQ(m_state->history.GetSnapshot()->showLifetimeGraph, lifetime);
    }
}

TEST_F(InputManagerActionTest, ClosingSessionPanelRestoresPreferredGraphAfterShortcutOverride) {
    for (const bool lifetime : {false, true}) {
        SCOPED_TRACE(lifetime);
        SetGraphPreferences(true, lifetime);
        m_state->history.SetShowLifetimeGraph(lifetime);
        Dispatch(InputManager::HotKeySession);
        Dispatch(InputManager::HotKeyExpand);
        Dispatch(InputManager::HotKeyLifetimeGraph);
        EXPECT_EQ(m_state->history.GetSnapshot()->showLifetimeGraph, !lifetime);
        m_state->ui.graphOffset.store(10);

        Dispatch(InputManager::HotKeySession);
        EXPECT_FALSE(m_state->ui.showSessionView.load());
        EXPECT_FALSE(m_state->ui.showGraphView.load());
        EXPECT_EQ(m_state->history.GetSnapshot()->showLifetimeGraph, lifetime);
        EXPECT_EQ(m_state->ui.graphOffset.load(), 0);
    }
}

TEST_F(InputManagerActionTest, LifetimeHotkeySwitchesTheGraphWithoutOpeningCards) {
    m_state->ui.graphOffset.store(10);

    Dispatch(InputManager::HotKeyLifetimeGraph);
    EXPECT_TRUE(m_state->history.GetSnapshot()->showLifetimeGraph);
    EXPECT_FALSE(m_state->ui.showSessionView.load());
    EXPECT_FALSE(m_state->ui.showGraphView.load());
    EXPECT_EQ(m_state->ui.graphOffset.load(), 0);

    // An open graph card stays open while it switches back.
    m_state->ui.showSessionView.store(true);
    m_state->ui.showGraphView.store(true);
    m_state->ui.graphOffset.store(5);
    Dispatch(InputManager::HotKeyLifetimeGraph);
    EXPECT_FALSE(m_state->history.GetSnapshot()->showLifetimeGraph);
    EXPECT_TRUE(m_state->ui.showSessionView.load());
    EXPECT_TRUE(m_state->ui.showGraphView.load());
    EXPECT_EQ(m_state->ui.graphOffset.load(), 0);
}

TEST_F(InputManagerActionTest, PanHotkeysScrollGraphWindow) {
    m_state->ui.showSessionView.store(true);
    m_state->ui.showGraphView.store(true);
    m_state->history.SetShowLifetimeGraph(true);
    m_state->ui.lifetimeGraphPointCount.store(40);
    EXPECT_EQ(m_state->ui.graphOffset.load(), 0);

    // Pan older (left)
    Dispatch(InputManager::HotKeyPanLeft);
    EXPECT_EQ(m_state->ui.graphOffset.load(), 5);

    Dispatch(InputManager::HotKeyPanLeft);
    EXPECT_EQ(m_state->ui.graphOffset.load(), 10);

    // Pan newer (right)
    Dispatch(InputManager::HotKeyPanRight);
    EXPECT_EQ(m_state->ui.graphOffset.load(), 5);
}

TEST_F(InputManagerActionTest, WindowHotkeyMessagesAreNotAnInputPath) {
    EXPECT_FALSE(InputManager::HandleWindowMessage(
        WM_HOTKEY,
        InputManager::HotKeySession,
        0));
    EXPECT_FALSE(m_state->ui.showSessionView.load());
}

TEST_F(InputManagerActionTest, F6TemporarilyOverridesFollowedGraphPlaylist) {
    Config::Update([](ConfigData& config) {
        config.mmr_category = "best";
        config.auto_switch_mmr_category = true;
        config.graph_mmr_category = "2v2";
        config.graph_follow_current_playlist = true;
    },
                   false);
    m_state->ui.showOverlay.store(false);
    m_state->ui.showSessionView.store(true);
    m_state->ui.rosterMmrCategory.store(MmrCategory::Best);
    m_state->ui.graphMmrCategory.store(MmrCategory::TwoVTwo);

    Dispatch(InputManager::HotKeyCycle);

    EXPECT_EQ(
        m_state->ui.rosterMmrCategory.load(),
        MmrCategory::OneVOne);
    EXPECT_EQ(
        m_state->ui.graphMmrCategory.load(),
        MmrCategory::ThreeVThree);
    const ConfigData changed = Config::Read();
    EXPECT_EQ(changed.mmr_category, "1v1");
    EXPECT_EQ(changed.graph_mmr_category, "2v2");
    EXPECT_TRUE(changed.graph_follow_current_playlist);
    EXPECT_TRUE(changed.auto_switch_mmr_category);
}

TEST_F(InputManagerActionTest, F6CyclesRosterAndManualGraphWhenFollowIsOff) {
    Config::Update([](ConfigData& config) {
        config.mmr_category = "best";
        config.auto_switch_mmr_category = true;
        config.graph_mmr_category = "2v2";
        config.graph_follow_current_playlist = false;
    },
                   false);
    m_state->ui.showOverlay.store(false);
    m_state->ui.showSessionView.store(false);
    m_state->ui.rosterMmrCategory.store(MmrCategory::Best);
    m_state->ui.graphMmrCategory.store(MmrCategory::TwoVTwo);

    Dispatch(InputManager::HotKeyCycle);

    EXPECT_EQ(
        m_state->ui.rosterMmrCategory.load(),
        MmrCategory::OneVOne);
    EXPECT_EQ(
        m_state->ui.graphMmrCategory.load(),
        MmrCategory::ThreeVThree);
    const ConfigData changed = Config::Read();
    EXPECT_EQ(changed.mmr_category, "1v1");
    EXPECT_EQ(changed.graph_mmr_category, "3v3");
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
    m_state->ui.rosterMmrCategory.store(MmrCategory::ThreeVThree);
    m_state->ui.graphMmrCategory.store(MmrCategory::ThreeVThree);

    Dispatch(InputManager::HotKeyCycle);

    EXPECT_EQ(
        m_state->ui.rosterMmrCategory.load(),
        MmrCategory::Casual);
    EXPECT_EQ(
        m_state->ui.graphMmrCategory.load(),
        MmrCategory::Casual);
}

class InputManagerShutdownTest : public ::testing::Test {
  protected:
    static std::unique_ptr<InputManager> MakeManager(std::shared_ptr<SessionState> state,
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
    auto state = std::make_shared<SessionState>();
    InputManager manager(state);
    state->ui.showOverlay.store(true);

    EXPECT_EQ(manager.Stop(), InputManager::StopResult::Stopped);
    EXPECT_EQ(manager.Stop(), InputManager::StopResult::Stopped);
    EXPECT_TRUE(state->ui.showOverlay.load());
}

TEST_F(InputManagerShutdownTest, ImmediateStopDoesNotNeedAPublishedKeyboardThreadId) {
    auto state = std::make_shared<SessionState>();
    InputManager manager(state);
    state->ui.showOverlay.store(true);

    manager.Start();
    EXPECT_EQ(manager.Stop(), InputManager::StopResult::Stopped);
    EXPECT_EQ(manager.Stop(), InputManager::StopResult::Stopped);
    EXPECT_FALSE(state->ui.showOverlay.load());

    state->ui.showMenu.store(true);
    EXPECT_FALSE(InputManager::HandleWindowMessage(WM_KEYDOWN, VK_ESCAPE, 0));
    EXPECT_TRUE(state->ui.showMenu.load());
}

TEST_F(InputManagerShutdownTest, MessageDispatchedAfterStopDoesNothing) {
    auto state = std::make_shared<SessionState>();
    InputManager manager(state);
    manager.Start();

    MSG delivered{};
    ASSERT_TRUE(TakeMenuMessage(manager, delivered));
    DispatchMessageW(&delivered);
    ASSERT_TRUE(state->ui.showMenu.load());

    MSG late{};
    ASSERT_TRUE(TakeMenuMessage(manager, late));
    EXPECT_EQ(manager.Stop(), InputManager::StopResult::Stopped);
    EXPECT_FALSE(IsWindow(late.hwnd));
    EXPECT_FALSE(PostMessageW(late.hwnd, late.message, late.wParam, late.lParam));
    DispatchMessageW(&late);
    EXPECT_TRUE(state->ui.showMenu.load());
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
    auto state = std::make_shared<SessionState>();
    std::weak_ptr<SessionState> observed = state;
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
    runningState->ui.controllerConnected.store(true);
    const auto start = std::chrono::steady_clock::now();
    ASSERT_EQ(manager->Stop(), InputManager::StopResult::TimedOut);
    const auto elapsed = std::chrono::steady_clock::now() - start;
    EXPECT_LT(elapsed, 2500ms);
    EXPECT_EQ(manager->Stop(), InputManager::StopResult::TimedOut);
    manager.reset();
    EXPECT_FALSE(runningState->ui.controllerConnected.load());
    runningState.reset();
    EXPECT_FALSE(observed.expired());

    release.reset();
    ASSERT_EQ(WaitForSingleObject(worker.get(), 2000), WAIT_OBJECT_0);
    ASSERT_EQ(latePost.wait_for(0s), std::future_status::ready);
    EXPECT_FALSE(latePost.get());
    const auto stoppedState = observed.lock();
    ASSERT_TRUE(stoppedState);
    EXPECT_FALSE(stoppedState->ui.controllerConnected.load());
    EXPECT_FALSE(stoppedState->ui.showMenu.load());
    SDL_QuitSubSystem(SDL_INIT_GAMECONTROLLER | SDL_INIT_JOYSTICK);
}
