#include "RmlUiControllerStateFixture.hpp"

#include "core/reducer/TelemetryReducer.hpp"

#include <array>
#include <chrono>
#include <malloc.h>
#include <new>
#include <numeric>
#include <string_view>

namespace {
    thread_local bool countTimingAllocations = false;
    thread_local size_t timingAllocations = 0;

    void* AllocateForTiming(size_t size, size_t alignment = 0) {
        size = std::max(size, size_t{1});
        for (;;) {
            void* memory = alignment ? _aligned_malloc(size, alignment) : std::malloc(size);
            if (memory) {
                if (countTimingAllocations) ++timingAllocations;
                return memory;
            }
            if (const auto handler = std::get_new_handler())
                handler();
            else
                throw std::bad_alloc{};
        }
    }

    struct CountAllocations {
        CountAllocations() {
            timingAllocations = 0;
            countTimingAllocations = true;
        }
        ~CountAllocations() {
            countTimingAllocations = false;
        }
    };
}

void* operator new(size_t size) {
    return AllocateForTiming(size);
}
void* operator new[](size_t size) {
    return AllocateForTiming(size);
}
void* operator new(size_t size, std::align_val_t alignment) {
    return AllocateForTiming(size, static_cast<size_t>(alignment));
}
void* operator new[](size_t size, std::align_val_t alignment) {
    return AllocateForTiming(size, static_cast<size_t>(alignment));
}
void operator delete(void* p) noexcept {
    std::free(p);
}
void operator delete[](void* p) noexcept {
    std::free(p);
}
void operator delete(void* p, size_t) noexcept {
    std::free(p);
}
void operator delete[](void* p, size_t) noexcept {
    std::free(p);
}
void operator delete(void* p, std::align_val_t) noexcept {
    _aligned_free(p);
}
void operator delete[](void* p, std::align_val_t) noexcept {
    _aligned_free(p);
}
void operator delete(void* p, size_t, std::align_val_t) noexcept {
    _aligned_free(p);
}
void operator delete[](void* p, size_t, std::align_val_t) noexcept {
    _aligned_free(p);
}

namespace {
    constexpr int kWidth = 1920;
    constexpr int kHeight = 1080;
    constexpr int kWarmup = 24;
    constexpr int kIterations = 300;
    constexpr size_t kRounds = 6;
    constexpr int kGraphStartMmr = 1200;
    constexpr int kSessionMatches = 30;
    constexpr char kPlaylist[] = "2v2";
    constexpr char kSelfName[] = "Local Player";
    constexpr char kLiveGuid[] = "ui-timing-live";

    enum class Scenario { Steady,
                          Tick,
                          Roster,
                          Recent,
                          Account,
                          GraphPoint,
                          GraphPan,
                          Visibility,
                          Layout };

    struct ScenarioRuns {
        Scenario scenario;
        const char* name;
        std::array<double, kRounds> medianUs{};
        std::array<double, kRounds> maxUs{};
        std::array<size_t, kRounds> medianAllocations{};
        size_t maxAllocations = 0;
    };

    constexpr std::array kScenarios{
        ScenarioRuns{Scenario::Steady, "steady"},
        ScenarioRuns{Scenario::Tick, "tick"},
        ScenarioRuns{Scenario::Roster, "roster"},
        ScenarioRuns{Scenario::Recent, "recent"},
        ScenarioRuns{Scenario::Account, "account"},
        ScenarioRuns{Scenario::GraphPoint, "graph-point"},
        ScenarioRuns{Scenario::GraphPan, "graph-pan"},
        ScenarioRuns{Scenario::Visibility, "visibility"},
        ScenarioRuns{Scenario::Layout, "layout"},
    };

    bool TimingRequested() {
        const char* value = std::getenv("OMNISTATS_UI_TIMING");
        return value && std::string_view(value) == "1";
    }

    bool IncludesScenario(std::string_view filter, std::string_view name) {
        while (!filter.empty()) {
            const auto comma = filter.find(',');
            auto token = filter.substr(0, comma);
            const auto first = token.find_first_not_of(" \t");
            if (first != std::string_view::npos && token.substr(first, token.find_last_not_of(" \t") - first + 1) == name)
                return true;
            if (comma == std::string_view::npos) break;
            filter.remove_prefix(comma + 1);
        }
        return false;
    }

    struct TimingConfigOverride {
        ConfigData original = Config::Read();

        explicit TimingConfigOverride(const ConfigData& config) {
            Config::Update([&](ConfigData& current) { current = config; }, false);
        }

        ~TimingConfigOverride() {
            Config::Update([&](ConfigData& current) { current = std::move(original); }, false);
            ExternalUpdaterLauncher::ShutdownBackgroundTasks();
        }
    };

    void SeedTimingMatch(MatchState& match) {
        match.myPrimaryId = kSelfId;
        match.myTeam = 0;
        match.matchGuid = kLiveGuid;
        match.uiMatchGuid = kLiveGuid;
        match.arenaName = "DFH Stadium";
        match.playlistId = 11;
        match.inMatch = true;
        match.roundEverStarted = true;
        match.localPlayerWasActive = true;
        match.localPlayerPresenceObserved = true;
        match.localPlayerPresentInLatestUpdate = true;
        match.score = {2, 1};
        match.currentMatch.goalsSelf = 1;
        match.currentMatch.savesSelf = 2;
        match.currentMatch.shotsSelf = 4;
        match.currentMatch.demosSelf = 2;
        match.currentMatch.demoedSelf = 1;
        match.currentMatch.kickoffFirstTouchSecondsOthers = 1.95f;
        match.sessionTotals.wins = 5;
        match.sessionTotals.losses = 2;
        match.sessionTotals.goals = 12;
        match.sessionTotals.saves = 8;
        match.sessionTotals.assists = 6;
        match.sessionTotals.demos = 4;
        match.sessionGamemodes[kPlaylist] = {5, 2, 7};

        const auto addPlayer = [&](const std::string& id, const char* name, int team, int mmr, const char* tier) {
            auto& player = match.roster[id];
            player.primaryId = id;
            player.name = name;
            player.team = team;
            player.mmr = mmr;
            player.rankTier = tier;
            player.fetched = true;
            player.playlists = {{"1v1", mmr - 250}, {kPlaylist, mmr}, {"3v3", mmr - 50}};
            player.playlistTiers = {{"1v1", "Diamond II Div II"}, {kPlaylist, tier}, {"3v3", "Champion I Div III"}};
        };
        addPlayer(kSelfId, kSelfName, 0, 1250, "Champion II Div II");
        addPlayer("Steam|76561198000000002|0", "Teammate", 0, 1230, "Champion II Div I");
        addPlayer(kRivalId, "Opponent One", 1, 1260, "Champion II Div III");
        addPlayer("Steam|76561198000000003|0", "Opponent Two", 1, 1240, "Champion II Div II");

        match.mmrOwnerPrimaryId = kSelfId;
        int mmr = kGraphStartMmr;
        for (int i = 1; i <= kSessionMatches; ++i) {
            const int delta = i % 3 == 0 ? -8 : 7;
            mmr += delta;
            AddGraphFixtureMatch(match, kSelfId, kPlaylist, "ui-timing-session-" + std::to_string(i),
                                 mmr, i, delta, kGraphStartMmr, "ui-timing");
        }
    }

    void SeedTimingHistory(DatabaseManager& db, const LiveMatchSnapshot& live) {
        MatchSaveSnapshot match;
        match.playlistId = 11;
        match.myPrimaryId = live.myPrimaryId;
        match.myTeam = 0;
        match.validResult = true;
        match.durationSeconds = 300.0f;
        match.roster = live.roster;
        for (int i = 0; i < 6; ++i) {
            match.matchGuid = "ui-timing-" + std::to_string(i);
            match.arenaName = i % 2 == 0 ? "Mannfield" : "DFH Stadium";
            match.winnerTeam = i % 2 == 0 ? 1 : 0;
            match.score[0] = 3;
            match.score[1] = match.winnerTeam == 0 ? 1 : 4;
            match.endedAtUnixMs = 1'700'100'000'000LL + i * 600'000LL;
            auto& player = match.roster.at(match.myPrimaryId);
            player.mmr = player.playlists.at(kPlaylist) = 1220 + i * 6;
            db.SaveMatch(match);
        }
    }

    template <class Model>
    void RefreshTimingModel(DatabaseManager& db, Model& model, const char* sql) {
        const auto revision = model.Read().revision;
        ASSERT_EQ(sqlite3_exec(db.GetRawDb(), sql, nullptr, nullptr, nullptr), SQLITE_OK);
        model.Invalidate(kSelfId);
        ASSERT_TRUE(WaitForTestCondition([&] {
            const auto next = model.Read();
            return next.state == database::ReadState::Ready && next.revision != revision;
        })) << sql;
    }

    template <class T, size_t N>
    T Median(std::array<T, N>& values) {
        std::sort(values.begin(), values.end());
        return std::midpoint(values[(N - 1) / 2], values[N / 2]);
    }

    void MeasureUiThread(bool dashboard) {
        std::vector<ScenarioRuns> selected;
        const char* filter = std::getenv("OMNISTATS_UI_TIMING_SCENARIOS");
        for (const auto& scenario : kScenarios) {
            if (dashboard && scenario.scenario == Scenario::Visibility) continue;
            if (!filter || !*filter || IncludesScenario(filter, scenario.name)) selected.push_back(scenario);
        }
        if (selected.empty()) GTEST_SKIP() << "No selected scenarios for this view.";

        WarpDevice warp;
        if (!warp.Create(kWidth, kHeight)) GTEST_SKIP() << "WARP not available.";
        ConfigData config;
        config.onboarding_completed = true;
        config.privacy_policy_accepted_version = Config::CurrentPrivacyPolicyVersion;
        config.terms_accepted_version = Config::CurrentTermsVersion;
        config.account_link_prompt_shown = true;
        config.last_primary_id = kSelfId;
        config.second_monitor_mode = dashboard;
        config.show_running_indicator = false;
        config.enable_mmr_tracking = true;
        config.mmr_category = kPlaylist;
        const TimingConfigOverride configOverride(config);

        auto state = std::make_shared<UiState>();
        LiveMatchStoreTestAccess::Update(*state->liveMatch, SeedTimingMatch);
        if (!dashboard) {
            state->SetOverlayVisible(true);
            state->ui.h2hExpanded = true;
            state->ui.showSessionView = true;
            state->SetGraphVisible(true);
        }
        auto db = std::make_shared<DatabaseManager>();
        ASSERT_TRUE(db->Initialize(":memory:"));
        SeedTimingHistory(*db, *state->liveMatch->GetSnapshot());

        state->ui.showLifetimeGraph = true;
        RmlUiController controller(state, db);
        ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), kWidth, kHeight, 1.0f));
        controller.Update(config);
        ASSERT_TRUE(WaitForTestCondition([&] {
            return db->AccountStatsModel().Read().state == database::ReadState::Ready &&
                   db->RecentMatchesModel().Read().state == database::ReadState::Ready &&
                   db->LifetimeMmrModel().Read().state == database::ReadState::Ready;
        }));
        auto* context = Rml::GetContext("omnistats");
        ASSERT_NE(context, nullptr);
        const char* rootId = dashboard ? "dashboard-root" : "overlay-root";
        Rml::Element* root = nullptr;
        for (int i = 0; i < context->GetNumDocuments() && !root; ++i)
            root = context->GetDocument(i)->GetElementById(rootId);
        ASSERT_NE(root, nullptr);
        controller.Update(config, false);
        context->Update();
        ASSERT_NE(root->QuerySelector("[data-match-guid='ui-timing-5']"), nullptr);
        ASSERT_NE(root->QuerySelector(".graph-plot"), nullptr);
        state->ui.showLifetimeGraph = false;
        controller.Update(config, false);
        context->Update();
        ASSERT_NE(root->QuerySelector(".graph-range"), nullptr);

        auto graphWidget = std::find_if(config.dashboard_layout.widgets.begin(), config.dashboard_layout.widgets.end(),
                                        [](const auto& widget) { return widget.id == DashboardLayout::WidgetId::MmrGraph; });
        ASSERT_NE(graphWidget, config.dashboard_layout.widgets.end());
        const float graphHeight = graphWidget->height;
        auto& overlayContainer = config.overlay_layout.containers.front();
        const float overlayX = overlayContainer.x;
        const auto reducerContext = MakeReducerContext(ReducerSettings(config));
        TelemetryEvents::TelemetryEvent tick = TelemetryEvents::UpdateStateEvent{
            .matchGuid = kLiveGuid, .players = {{.primaryId = kSelfId, .name = kSelfName}}};
        auto& tickPlayer = std::get<TelemetryEvents::UpdateStateEvent>(tick).players.front();

        const auto mutate = [&](Scenario scenario, bool alternate) {
            switch (scenario) {
            case Scenario::Steady:
                break;
            case Scenario::Tick: {
                // UpdateState publishes counters without invalidating the roster metadata.
                const auto metadata = state->liveMatch->GetSnapshot()->rosterMetadataVersion;
                tickPlayer.saves = alternate ? 3 : 2;
                LiveMatchStoreTestAccess::ApplyEvent(*state->liveMatch, tick, reducerContext);
                const auto snapshot = state->liveMatch->GetSnapshot();
                ASSERT_EQ(snapshot->rosterMetadataVersion, metadata);
                ASSERT_EQ(snapshot->currentMatch.savesSelf, *tickPlayer.saves);
                break;
            }
            case Scenario::Roster:
                LiveMatchStoreTestAccess::Update(*state->liveMatch, [&](MatchState& match) {
                    auto& rival = match.roster.at(kRivalId);
                    rival.playlists.at(kPlaylist) = alternate ? 1275 : 1260;
                    rival.playlistTiers.at(kPlaylist) = alternate ? "Champion II Div IV" : "Champion II Div III";
                });
                break;
            case Scenario::Recent:
                RefreshTimingModel(*db, db->RecentMatchesModel(), alternate ? "UPDATE Matches SET our_score=4 WHERE match_guid='ui-timing-5';" : "UPDATE Matches SET our_score=3 WHERE match_guid='ui-timing-5';");
                break;
            case Scenario::Account:
                RefreshTimingModel(*db, db->AccountStatsModel(), alternate ? "UPDATE Matches SET win=0 WHERE match_guid='ui-timing-5';" : "UPDATE Matches SET win=1 WHERE match_guid='ui-timing-5';");
                break;
            case Scenario::GraphPoint:
                LiveMatchStoreTestAccess::Update(*state->liveMatch, [&](MatchState& match) {
                    auto& last = match.ratingMembers.back();
                    const auto& pre = last.attribution->pre.mmr;
                    const int delta = kSessionMatches % 3 == 0 ? -8 : 7;
                    last.attribution->post.mmr = *pre + delta + (alternate ? 9 : 0);
                    match.RecordGraphSlot(last.account, last.key, last.guid, kGraphStartMmr);
                });
                break;
            case Scenario::GraphPan:
                state->ui.graphOffset = alternate ? 1 : 0;
                break;
            case Scenario::Visibility:
                state->SetOverlayVisible(!alternate);
                break;
            case Scenario::Layout:
                if (dashboard)
                    graphWidget->height = graphHeight + (alternate ? 24.0f : 0.0f);
                else
                    overlayContainer.x = overlayX - (alternate ? 24.0f : 0.0f);
                break;
            }
        };

        for (size_t round = 0; round < kRounds; ++round) {
            for (size_t index = 0; index < selected.size(); ++index) {
                auto& run = selected[(index + round) % selected.size()];
                SCOPED_TRACE(run.name);
                const bool configChanged = run.scenario == Scenario::Layout;
                const auto update = [&] {
                    controller.Update(config, configChanged);
                    context->Update();
                };
                std::array<double, kIterations> microseconds;
                std::array<size_t, kIterations> allocations;
                for (int i = -kWarmup; i < kIterations; ++i) {
                    ASSERT_NO_FATAL_FAILURE(mutate(run.scenario, i % 2 == 0));
                    if (i < 0) {
                        update();
                        continue;
                    }
                    const auto start = std::chrono::steady_clock::now();
                    {
                        const CountAllocations count;
                        update();
                    }
                    const auto elapsed = std::chrono::steady_clock::now() - start;
                    const auto sample = static_cast<size_t>(i);
                    microseconds[sample] = std::chrono::duration<double, std::micro>(elapsed).count();
                    allocations[sample] = timingAllocations;
                }
                run.medianUs[round] = Median(microseconds);
                run.maxUs[round] = microseconds.back();
                run.medianAllocations[round] = Median(allocations);
                run.maxAllocations = std::max(run.maxAllocations, allocations.back());
            }
        }

        std::ofstream output;
        if (const char* path = std::getenv("OMNISTATS_UI_TIMING_OUT"); path && *path) {
            output.open(std::filesystem::path(path), std::ios::app);
            ASSERT_TRUE(output.is_open()) << "Could not open timing output: " << path;
        }
        const char* surface = dashboard ? "dashboard" : "overlay";
        for (auto& run : selected) {
            char line[160];
            std::snprintf(line, sizeof(line), "UITIMING surface=%s scenario=%s median_us=%.2f max_us=%.2f alloc_median=%zu alloc_max=%zu\n",
                          surface, run.name, Median(run.medianUs), Median(run.maxUs), Median(run.medianAllocations), run.maxAllocations);
            std::printf("%s", line);
            if (output.is_open()) output << line;
        }
        if (output.is_open()) {
            output.close();
            ASSERT_TRUE(output) << "Could not write timing output";
        }
    }
}

TEST_F(RmlUiControllerStateTest, SessionHotkeyToFirstFrame) {
    WarpDevice warp;
    ASSERT_TRUE(warp.Create(1280, 900));
    auto config = Config::Read();
    config.ResetLayouts();
    config.second_monitor_mode = false;
    config.show_session_record = true;
    config.show_session_goals = true;
    config.ui_scale = 1.f;
    const TimingConfigOverride configOverride(config);
    auto state = std::make_shared<UiState>();
    LiveMatchStoreTestAccess::Update(*state->liveMatch, SeedTimingMatch);
    state->SetOverlayVisible(true);
    RmlUiController controller(state, nullptr);
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1280, 900, 1.f));
    auto* context = RmlContext(controller);
    auto* root = OverlayRoot(controller);
    controller.Render();
    InputManager hotkeys(state);
    StartHotkeys(hotkeys);
    auto* roster = root->QuerySelector("[data-live-widget='live-roster']");
    ASSERT_NE(roster, nullptr);
    ASSERT_TRUE(roster->IsVisible(true));
    roster->SetAttribute("data-retained", true);
    const auto card = [&] { return root->QuerySelector("[data-card='session-view']"); };
    const auto toggle = [&](InputManager::HotKeyId key) {
        DispatchGraphHotKey(hotkeys, key);
        controller.Update(config, false);
        controller.Render();
    };
    for (const bool motion : {true, false}) {
        SCOPED_TRACE(motion);
        context->ActivateTheme("motion", motion);
        controller.Render();
        std::array<double, 7> open{}, close{};
        for (size_t i = 0; i < (TimingRequested() ? open.size() : 2u); ++i) {
            const auto start = std::chrono::steady_clock::now();
            ASSERT_NO_FATAL_FAILURE(toggle(InputManager::HotKeySession));
            open[i] = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
            ASSERT_NE(card(), nullptr);
            EXPECT_TRUE(card()->IsVisible(true));
            EXPECT_GT(card()->GetOffsetHeight(), 0.f);
            if (motion)
                EXPECT_LT(card()->GetComputedValues().opacity(), 1.f);
            else
                EXPECT_FLOAT_EQ(card()->GetComputedValues().opacity(), 1.f);
            EXPECT_NE(card()->GetInnerRML().find("Record"), std::string::npos);
            if (i == 0 && motion) CaptureKickoffView(warp, controller, "f8-open.png");
            const auto hideStart = std::chrono::steady_clock::now();
            ASSERT_NO_FATAL_FAILURE(toggle(InputManager::HotKeySession));
            close[i] = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - hideStart).count();
            if (motion)
                EXPECT_TRUE(WaitForHidden(controller, config, card()));
            else
                EXPECT_FALSE(card()->IsVisible(true));
            EXPECT_FALSE(controller.WantsInteraction());
        }
        if (TimingRequested())
            std::printf("F8 hotkey to render submission (ms): motion %d, open median %.2f, close median %.2f\n", motion, Median(open), Median(close));
        ASSERT_NO_FATAL_FAILURE(toggle(InputManager::HotKeySession));
        ASSERT_NO_FATAL_FAILURE(toggle(InputManager::HotKeyExpand));
        EXPECT_NE(card()->QuerySelector(".graph-plot"), nullptr);
        ASSERT_NO_FATAL_FAILURE(toggle(InputManager::HotKeySession));
        EXPECT_EQ(card()->QuerySelector(".graph-plot") != nullptr, motion) << "the graph stays until the card has faded";
        ASSERT_TRUE(WaitForHidden(controller, config, card()));
        controller.Update(config, false);
        EXPECT_EQ(card()->QuerySelector(".graph-plot"), nullptr);
        ASSERT_NO_FATAL_FAILURE(toggle(InputManager::HotKeySession));
        EXPECT_TRUE(card()->IsVisible(true));
        EXPECT_EQ(card()->QuerySelector(".graph-plot"), nullptr);
        ASSERT_NO_FATAL_FAILURE(toggle(InputManager::HotKeySession));
        ASSERT_TRUE(WaitForHidden(controller, config, card()));
        ASSERT_EQ(root->QuerySelector("[data-retained]"), roster);
        EXPECT_TRUE(roster->IsVisible(true));
        EXPECT_FALSE(controller.ShouldRender());
    }
}

TEST_F(RmlUiControllerStateTest, DashboardSettingsInputTiming) {
    if (!TimingRequested()) GTEST_SKIP() << "Set OMNISTATS_UI_TIMING=1 to measure dashboard inputs.";
    WarpDevice warp;
    if (!warp.Create(1071, 1032)) GTEST_SKIP() << "WARP not available.";
    auto config = Config::Read();
    config.second_monitor_mode = true;
    config.show_running_indicator = false;
    config.last_primary_id = kSelfId;
    const TimingConfigOverride configOverride(config);
    auto state = std::make_shared<UiState>();
    LiveMatchStoreTestAccess::Update(*state->liveMatch, SeedTimingMatch);
    auto db = std::make_shared<DatabaseManager>();
    ASSERT_TRUE(db->Initialize(":memory:"));
    SeedTimingHistory(*db, *state->liveMatch->GetSnapshot());
    RmlUiController controller(state, db);
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1071, 1032, 1.0f));
    auto* context = RmlContext(controller);
    ASSERT_TRUE(WaitForTestCondition([&] {
        controller.Update(config, false);
        controller.Render();
        return DashboardRoot(controller)->QuerySelector("[data-match-guid='ui-timing-5']") != nullptr;
    }));
    const auto measure = [&](Rml::Element* button, double& ms) {
        ASSERT_NE(button, nullptr);
        const auto point = button->GetAbsoluteOffset() + button->GetBox().GetSize() * 0.5f;
        context->ProcessMouseMove(static_cast<int>(point.x), static_cast<int>(point.y), 0);
        const auto start = std::chrono::steady_clock::now();
        context->ProcessMouseButtonDown(0, 0);
        context->ProcessMouseButtonUp(0, 0);
        controller.Update(config, false);
        controller.Render();
        ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
    };
    std::array<double, 7> open{}, close{};
    for (size_t i = 0; i < open.size(); ++i) {
        ASSERT_NO_FATAL_FAILURE(measure(DashboardRoot(controller)->QuerySelector("[data-action='open-settings']"), open[i]));
        ASSERT_NE(SettingsRoot(controller)->QuerySelector(".layout-map"), nullptr);
        ASSERT_NO_FATAL_FAILURE(measure(SettingsRoot(controller)->QuerySelector("[data-action='close-settings']"), close[i]));
        ASSERT_FALSE(state->ui.showMenu);
    }
    std::printf("Dashboard button to render submission (ms): open median %.2f, close median %.2f\n", Median(open), Median(close));
}

TEST_F(RmlUiControllerStateTest, DashboardPreviewReorderTiming) {
    if (!TimingRequested()) GTEST_SKIP() << "Set OMNISTATS_UI_TIMING=1 to measure dashboard reorder.";
    WarpDevice warp;
    if (!warp.Create(1071, 1032)) GTEST_SKIP() << "WARP not available.";
    auto config = Config::Read();
    config.ResetLayouts();
    config.second_monitor_mode = true;
    config.onboarding_checklist_pending = false;
    config.last_primary_id = kSelfId;
    config.ui_scale = 1;
    const TimingConfigOverride configOverride(config);
    auto state = std::make_shared<UiState>();
    state->ui.showMenu = true;
    LiveMatchStoreTestAccess::Update(*state->liveMatch, SeedTimingMatch);
    auto db = std::make_shared<DatabaseManager>();
    ASSERT_TRUE(db->Initialize(":memory:"));
    SeedTimingHistory(*db, *state->liveMatch->GetSnapshot());
    RmlUiController controller(state, db);
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1071, 1032, 1.0f));
    ASSERT_TRUE(WaitForTestCondition([&] {
        controller.Update(config, false);
        controller.Render();
        return DashboardRoot(controller)->QuerySelector("[data-match-guid='ui-timing-5']") != nullptr;
    }));
    auto* settings = SettingsRoot(controller);
    Rml::ElementList blocks;
    settings->QuerySelectorAll(blocks, ".desk .layout-block");
    ASSERT_EQ(blocks.size(), 10u);
    const auto point = [](Rml::Element* card, float y) {
        return MAKELPARAM(static_cast<int>(card->GetAbsoluteLeft() + card->GetOffsetWidth() * 0.5f),
                          static_cast<int>(card->GetAbsoluteTop() + card->GetOffsetHeight() * y));
    };
    using Clock = std::chrono::steady_clock;
    const auto ms = [](auto start) { return std::chrono::duration<double, std::milli>(Clock::now() - start).count(); };
    std::array<double, 9> motion{}, follow{}, release{}, update{}, frame{};
    std::array<size_t, 9> allocations{};
    for (size_t i = 0; i < frame.size(); ++i) {
        const bool after = i % 2 == 0;
        auto* roster = settings->QuerySelector(".desk [data-card='live-roster']");
        auto* stats = settings->QuerySelector(".desk [data-card='live-match']");
        ASSERT_NE(roster, nullptr);
        ASSERT_NE(stats, nullptr);
        const auto from = point(roster, 0.5f), to = point(stats, after ? 0.75f : 0.25f);
        controller.ProcessWindowMessage(nullptr, WM_MOUSEMOVE, 0, from);
        controller.Render();
        controller.ProcessWindowMessage(nullptr, WM_LBUTTONDOWN, MK_LBUTTON, from);
        const auto move = Clock::now();
        controller.ProcessWindowMessage(nullptr, WM_MOUSEMOVE, MK_LBUTTON, to);
        controller.Render();
        motion[i] = ms(move);
        const auto next = Clock::now();
        controller.ProcessWindowMessage(nullptr, WM_MOUSEMOVE, MK_LBUTTON, MAKELPARAM(LOWORD(to) + 2, HIWORD(to)));
        controller.Render();
        follow[i] = ms(next);
        {
            CountAllocations count;
            const auto start = Clock::now();
            controller.ProcessWindowMessage(nullptr, WM_LBUTTONUP, 0, to);
            release[i] = ms(start);
            controller.Update(Config::Read(), true, Config::Revision());
            update[i] = ms(start) - release[i];
            controller.Render();
            frame[i] = ms(start);
            allocations[i] = timingAllocations;
        }
        for (auto* root : {settings, DashboardRoot(controller)}) {
            const bool preview = root == settings;
            auto* a = root->QuerySelector(preview ? ".desk [data-card='live-roster']" : ".dashboard-widget[data-widget='live-roster']");
            auto* b = root->QuerySelector(preview ? ".desk [data-card='live-match']" : ".dashboard-widget[data-widget='live-match']");
            ASSERT_NE(a, nullptr);
            ASSERT_NE(b, nullptr);
            ASSERT_EQ(a->GetAbsoluteTop() > b->GetAbsoluteTop(), after);
        }
    }
    std::printf("Dashboard drag to render submission: pickup %.2f ms, follow %.2f ms, mouseup %.2f ms, update %.2f ms, release to frame %.2f ms, allocations %zu (medians)\n",
                Median(motion), Median(follow), Median(release), Median(update), Median(frame), Median(allocations));
}

TEST(UiThreadTiming, Dashboard) {
    if (!TimingRequested()) GTEST_SKIP() << "Set OMNISTATS_UI_TIMING=1 to measure UI update timing.";
    MeasureUiThread(true);
}

TEST(UiThreadTiming, Overlay) {
    if (!TimingRequested()) GTEST_SKIP() << "Set OMNISTATS_UI_TIMING=1 to measure UI update timing.";
    MeasureUiThread(false);
}
