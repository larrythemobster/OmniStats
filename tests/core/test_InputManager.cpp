#include <gtest/gtest.h>
#include "platform/InputManager.hpp"
#include "platform/KeyPressSimulator.hpp"
#include "core/config/Config.hpp"
#include "core/state/SessionState.hpp"
#define SDL_MAIN_HANDLED
#include <SDL2/SDL.h>
#include <chrono>
#include <future>
#include <memory>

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

namespace {
    class InputManagerActionTest : public ::testing::Test {
      protected:
        void TearDown() override {
            Config::Update(
                [this](ConfigData& config) { config = m_originalConfig; },
                false);
        }

        void Dispatch(
            InputManager::HotKeyId hotKeyId,
            bool showExtraPlaylists = true,
            bool graphDefaultLifetime = false) {
            InputManager::HandleHotKeyAction(
                *m_state,
                hotKeyId,
                showExtraPlaylists,
                graphDefaultLifetime,
                nullptr);
        }

        ConfigData m_originalConfig = Config::Read();
        std::shared_ptr<SessionState> m_state =
            std::make_shared<SessionState>();
    };
} // namespace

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

TEST_F(InputManagerActionTest, OverlayReleaseDoesNotCloseSessionPanel) {
    m_state->ui.showOverlay.store(true);

    Dispatch(InputManager::HotKeySession);
    m_state->ui.showOverlay.store(false);

    EXPECT_TRUE(m_state->ui.showSessionView.load());
}

TEST_F(InputManagerActionTest, OneSessionHotkeyActionTogglesExactlyOnce) {
    EXPECT_FALSE(m_state->ui.showSessionView.load());

    Dispatch(InputManager::HotKeySession);

    EXPECT_TRUE(m_state->ui.showSessionView.load());
}

TEST_F(InputManagerActionTest, F7CyclesPreferredGraphOtherGraphAndStats) {
    m_state->ui.showOverlay.store(false);
    m_state->ui.showSessionView.store(true);

    for (const bool lifetime : {false, true}) {
        SCOPED_TRACE(lifetime);
        m_state->ui.graphOffset.store(10);
        Dispatch(InputManager::HotKeyExpand, true, lifetime);
        EXPECT_TRUE(m_state->ui.showGraphView.load());
        EXPECT_EQ(m_state->history.GetSnapshot()->showLifetimeGraph, lifetime);
        EXPECT_EQ(m_state->ui.graphOffset.load(), 0);

        Dispatch(InputManager::HotKeyExpand, true, lifetime);
        EXPECT_TRUE(m_state->ui.showGraphView.load());
        EXPECT_EQ(m_state->history.GetSnapshot()->showLifetimeGraph, !lifetime);

        Dispatch(InputManager::HotKeyExpand, true, lifetime);
        EXPECT_FALSE(m_state->ui.showGraphView.load());
        EXPECT_EQ(m_state->history.GetSnapshot()->showLifetimeGraph, lifetime);
    }
}

TEST_F(InputManagerActionTest, ClosingSessionPanelRestoresPreferredGraphAfterShortcutOverride) {
    for (const bool lifetime : {false, true}) {
        SCOPED_TRACE(lifetime);
        m_state->history.SetShowLifetimeGraph(lifetime);
        Dispatch(InputManager::HotKeySession, true, lifetime);
        Dispatch(InputManager::HotKeyExpand, true, lifetime);
        Dispatch(InputManager::HotKeyLifetimeGraph, true, lifetime);
        EXPECT_EQ(m_state->history.GetSnapshot()->showLifetimeGraph, !lifetime);
        m_state->ui.graphOffset.store(10);

        Dispatch(InputManager::HotKeySession, true, lifetime);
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
    m_state->history.Mutate([](auto& history) {
        history.showLifetimeGraph = true;
        stores::LifetimeMmrSeries series;
        for (int i = 0; i < 40; ++i) {
            series.ratings.push_back(1000.0f + static_cast<float>(i));
        }
        history.lifetimeMmr = std::make_shared<const stores::LifetimeMmrSeries>(std::move(series));
    });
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
    InputManager manager(m_state);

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
    },
                   false);
    m_state->ui.rosterMmrCategory.store(MmrCategory::ThreeVThree);
    m_state->ui.graphMmrCategory.store(MmrCategory::ThreeVThree);

    Dispatch(InputManager::HotKeyCycle, false);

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
                                                     std::function<void()> beforeGamepadScan) {
        return std::unique_ptr<InputManager>(new InputManager(std::move(state), nullptr, std::move(beforeGamepadScan)));
    }

    static auto GamepadThreadHandle(InputManager& manager) {
        HANDLE handle = nullptr;
        DuplicateHandle(GetCurrentProcess(), manager.m_gamepadThread.native_handle(), GetCurrentProcess(),
                        &handle, SYNCHRONIZE, FALSE, 0);
        return std::unique_ptr<void, decltype(&CloseHandle)>(handle, CloseHandle);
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

TEST_F(InputManagerShutdownTest, TimedOutGamepadWorkerCanFinishAfterManagerDestruction) {
    using namespace std::chrono_literals;
    struct Gate {
        std::promise<void> entered;
        std::promise<void> release;
    };
    auto gate = std::make_shared<Gate>();
    auto entered = gate->entered.get_future();
    auto state = std::make_shared<SessionState>();
    std::weak_ptr<SessionState> observed = state;
    auto manager = MakeManager(std::move(state), [gate] {
        gate->entered.set_value();
        // Bound the test even if Stop regresses to an unbounded join.
        gate->release.get_future().wait_for(5s);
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
    EXPECT_TRUE(runningState->ui.controllerConnected.load());
    runningState.reset();
    EXPECT_FALSE(observed.expired());

    release.reset();
    ASSERT_EQ(WaitForSingleObject(worker.get(), 2000), WAIT_OBJECT_0);
    const auto stoppedState = observed.lock();
    ASSERT_TRUE(stoppedState);
    EXPECT_FALSE(stoppedState->ui.controllerConnected.load());
    SDL_QuitSubSystem(SDL_INIT_GAMECONTROLLER | SDL_INIT_JOYSTICK);
}
