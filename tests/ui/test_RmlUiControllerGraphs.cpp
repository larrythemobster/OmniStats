#include "../SessionTestState.hpp"
#include "../LiveMatchStoreTestAccess.hpp"
#include "RmlUiControllerStateFixture.hpp"
#include "core/game/RankTiers.hpp"
#include "core/reducer/TelemetryReducer.hpp"
#include "network/telemetry/TelemetryManager.hpp"
#include <algorithm>
#include <RmlUi/Core/ElementText.h>
#include <span>

namespace {
    std::string TextOf(Rml::Element* element) {
        if (element) {
            if (const auto* text = dynamic_cast<Rml::ElementText*>(element->GetFirstChild()))
                return text->GetText();
        }
        return {};
    }

    bool HasDomGraphTooltip(Rml::Element* graph, std::string_view text) {
        if (!graph) return false;
        Rml::ElementList tooltips;
        graph->QuerySelectorAll(tooltips, ".graph-hover-row .tooltip-bubble");
        return std::any_of(tooltips.begin(), tooltips.end(), [&](auto* tooltip) {
            return TextOf(tooltip).find(text) != std::string::npos;
        });
    }

    void SeedLifetimeGraph(DatabaseManager& db, std::span<const int> ratings, const std::vector<bool>& estimated = {}, size_t first = 0) {
        MatchSaveSnapshot match;
        match.arenaName = "DFH Stadium";
        match.playlistId = 11;
        match.myPrimaryId = "Steam|graph";
        match.myTeam = match.winnerTeam = 0;
        match.validResult = true;
        match.score[0] = 3;
        match.score[1] = 1;
        auto& player = match.roster[match.myPrimaryId];
        player.primaryId = match.myPrimaryId;
        player.team = 0;
        for (size_t i = 0; i < ratings.size(); ++i) {
            match.matchGuid = "lifetime-ui-" + std::to_string(first + i);
            match.endedAtUnixMs = 1'700'000'000'000LL + static_cast<int64_t>(first + i) * 60'000;
            player.mmr = ratings[i];
            match.localMmrNeedsReconciliation = !estimated.empty() && estimated[i];
            db.SaveMatch(match);
        }
    }

    bool WaitForLifetimeGraph(DatabaseManager& db) {
        return WaitForTestCondition([&] { return db.LifetimeMmrModel().Read().state == database::ReadState::Ready; });
    }
}

TEST_F(RmlUiControllerStateTest, FollowFlagsSelectIndependentRankCategories) {
    auto state = std::make_shared<UiState>();
    RmlUiController controller(state, nullptr);
    ConfigData config = Config::Read();
    config.mmr_category = "best";
    config.graph_mmr_category = "3v3";
    config.rank_progress_mmr_category = "2v2";
    config.auto_switch_mmr_category = false;
    config.graph_follow_current_playlist = true;
    config.rank_progress_follow_current_playlist = false;
    const auto ctx = MakeReducerContext();
    LiveMatchStoreTestAccess::ApplyEvent(*state->liveMatch, TelemetryEvents::MatchCreatedEvent{.matchGuid = "ones"}, ctx);
    LiveMatchStoreTestAccess::ApplyEvent(*state->liveMatch, TelemetryEvents::MatchInitializedEvent{.matchGuid = "ones"}, ctx);
    controller.Update(config);
    EXPECT_EQ(state->ui.graphMmrCategory, MmrCategory::ThreeVThree);

    LiveMatchStoreTestAccess::ApplyEvent(*state->liveMatch, TelemetryEvents::UpdateStateEvent{.matchGuid = "ones", .playlistId = 10}, ctx);
    controller.Update(config);
    EXPECT_EQ(state->ui.rosterMmrCategory, MmrCategory::Best);
    EXPECT_EQ(state->ui.graphMmrCategory, MmrCategory::OneVOne);
    EXPECT_EQ(state->ui.rankProgressMmrCategory, MmrCategory::TwoVTwo);

    config.graph_follow_current_playlist = false;
    config.rank_progress_follow_current_playlist = true;
    config.auto_switch_mmr_category = true;
    controller.Update(config);
    EXPECT_EQ(state->ui.rosterMmrCategory, MmrCategory::OneVOne);
    EXPECT_EQ(state->ui.graphMmrCategory, MmrCategory::ThreeVThree);
    EXPECT_EQ(state->ui.rankProgressMmrCategory, MmrCategory::OneVOne);

    config.rank_progress_follow_current_playlist = false;
    config.graph_follow_current_playlist = true;
    controller.Update(config);
    EXPECT_EQ(state->ui.graphMmrCategory, MmrCategory::OneVOne);
    EXPECT_EQ(state->ui.rankProgressMmrCategory, MmrCategory::TwoVTwo);
}

TEST_F(RmlUiControllerStateTest, CycleOverridesRosterAndGraphUntilTheNextMatch) {
    Config::Update([](ConfigData& c) {
        c.auto_switch_mmr_category = true;
        c.graph_follow_current_playlist = true;
        c.rank_progress_follow_current_playlist = true;
    },
                   false);
    auto state = std::make_shared<UiState>();
    RmlUiController controller(state, nullptr);
    const auto ctx = MakeReducerContext();
    LiveMatchStoreTestAccess::ApplyEvent(*state->liveMatch, TelemetryEvents::MatchCreatedEvent{.matchGuid = "first"}, ctx);
    TelemetryEvents::UpdateStateEvent update{.matchGuid = "first", .playlistId = 11};
    LiveMatchStoreTestAccess::ApplyEvent(*state->liveMatch, update, ctx);
    DispatchGraphHotKey(state, InputManager::HotKeyCycle);
    controller.Update(Config::Read());
    EXPECT_EQ(state->ui.rosterMmrCategory, MmrCategory::ThreeVThree);
    EXPECT_EQ(state->ui.graphMmrCategory, MmrCategory::ThreeVThree);
    EXPECT_EQ(state->ui.rankProgressMmrCategory, MmrCategory::TwoVTwo);
    EXPECT_EQ(Config::Read().graph_mmr_category, "2v2");

    state->ui.graphOffset = 5;
    LiveMatchStoreTestAccess::ApplyEvent(*state->liveMatch, update, ctx);
    controller.Update(Config::Read());
    EXPECT_EQ(state->ui.rosterMmrCategory, MmrCategory::ThreeVThree);
    EXPECT_EQ(state->ui.graphMmrCategory, MmrCategory::ThreeVThree);
    EXPECT_EQ(state->ui.graphOffset, 5);

    LiveMatchStoreTestAccess::ApplyEvent(*state->liveMatch, TelemetryEvents::MatchCreatedEvent{.matchGuid = "second"}, ctx);
    update.matchGuid = "second";
    LiveMatchStoreTestAccess::ApplyEvent(*state->liveMatch, update, ctx);
    controller.Update(Config::Read());
    EXPECT_EQ(state->ui.rosterMmrCategory, MmrCategory::TwoVTwo);
    EXPECT_EQ(state->ui.graphMmrCategory, MmrCategory::TwoVTwo);
    EXPECT_EQ(state->ui.graphOffset, 0);
}

TEST_F(RmlUiControllerStateTest, OnlyPlayableVisiblePlaylistsChangeFollowedCategories) {
    struct Case {
        int playlistId;
        bool spectator = false;
        bool replay = false;
        bool savedReplay = false;
    };
    for (const auto [playlistId, spectator, replay, savedReplay] : {Case{6}, Case{9}, Case{999}, Case{27},
                                                                    Case{11, true}, Case{11, false, true}, Case{11, false, false, true}}) {
        SCOPED_TRACE(playlistId);
        auto state = std::make_shared<UiState>();
        RmlUiController controller(state, nullptr);
        ConfigData config = Config::Read();
        config.graph_mmr_category = "3v3";
        config.rank_progress_mmr_category = "1v1";
        config.mmr_category = "best";
        config.auto_switch_mmr_category = true;
        config.rank_progress_follow_current_playlist = true;
        config.show_extra_playlists = false;
        const auto ctx = MakeReducerContext();
        LiveMatchStoreTestAccess::ApplyEvent(*state->liveMatch, TelemetryEvents::MatchCreatedEvent{.matchGuid = "lobby"}, ctx);
        if (savedReplay) LiveMatchStoreTestAccess::ApplyEvent(*state->liveMatch, TelemetryEvents::ReplayCreatedEvent{}, ctx);
        LiveMatchStoreTestAccess::ApplyEvent(*state->liveMatch, TelemetryEvents::UpdateStateEvent{.matchGuid = "lobby", .playlistId = playlistId, .bReplay = replay, .bSpectator = spectator},
                                             ctx);
        controller.Update(config);
        EXPECT_EQ(state->ui.rosterMmrCategory, MmrCategory::Best);
        EXPECT_EQ(state->ui.graphMmrCategory, MmrCategory::ThreeVThree);
        EXPECT_EQ(state->ui.rankProgressMmrCategory, MmrCategory::Best);
    }
}

TEST_F(RmlUiControllerStateTest, RankProgressFollowsCycledRosterOutsideAMatch) {
    Config::Update([](ConfigData& c) {
        c.mmr_category = "2v2";
        c.rank_progress_mmr_category = "2v2";
        c.rank_progress_follow_current_playlist = true;
        c.show_extra_playlists = false;
    },
                   false);
    auto state = std::make_shared<UiState>();
    RmlUiController controller(state, nullptr);
    controller.Update(Config::Read());
    EXPECT_EQ(state->ui.rankProgressMmrCategory, MmrCategory::TwoVTwo);

    DispatchGraphHotKey(state, InputManager::HotKeyCycle);
    controller.Update(Config::Read());
    EXPECT_EQ(state->ui.rosterMmrCategory, MmrCategory::ThreeVThree);
    EXPECT_EQ(state->ui.rankProgressMmrCategory, MmrCategory::ThreeVThree);

    Config::Update([](ConfigData& c) { c.rank_progress_follow_current_playlist = false; }, false);
    DispatchGraphHotKey(state, InputManager::HotKeyCycle);
    controller.Update(Config::Read());
    EXPECT_NE(state->ui.rosterMmrCategory, MmrCategory::TwoVTwo);
    EXPECT_EQ(state->ui.rankProgressMmrCategory, MmrCategory::TwoVTwo);
}

TEST_F(RmlUiControllerStateTest, HiddenExtraPlaylistsRestoreSettingsAndLiveCards) {
    WarpDevice warp;
    if (!warp.Create(1440, 900)) GTEST_SKIP() << "WARP not available.";
    Config::Update([](ConfigData& c) {
        c.show_extra_playlists = true;
        c.auto_switch_mmr_category = false;
        c.graph_follow_current_playlist = false;
        c.rank_progress_follow_current_playlist = false;
        c.mmr_category = "hoops";
        c.graph_mmr_category = "rumble";
        c.rank_progress_mmr_category = "snowday";
        c.streaming_playlist = "dropshot";
    },
                   false);
    auto state = std::make_shared<UiState>();
    state->ui.showMenu = true;
    RmlUiController controller(state, nullptr);
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1440, 900, 1.0f));
    SetSettingsPage(controller, 8);
    controller.Update(Config::Read(), true);
    controller.Render();
    auto* root = SettingsRoot(controller);
    const auto check = [&](const char* key, const char* expected) {
        auto* picker = dynamic_cast<Rml::ElementFormControlSelect*>(root->QuerySelector(std::string("[data-setting='") + key + "']"));
        ASSERT_NE(picker, nullptr);
        EXPECT_EQ(picker->GetValue(), expected);
    };
    const auto toggle = [&] {
        auto* control = root->QuerySelector("[data-setting='show_extra_playlists']");
        ASSERT_NE(control, nullptr);
        control->Click();
        controller.Update(Config::Read(), true, Config::Revision());
    };
    toggle();
    check("mmr_category", "best");
    check("graph_mmr_category", "2v2");
    check("rank_progress_mmr_category", "2v2");
    EXPECT_EQ(state->ui.rosterMmrCategory, MmrCategory::Best);
    EXPECT_EQ(state->ui.graphMmrCategory, MmrCategory::TwoVTwo);
    EXPECT_EQ(state->ui.rankProgressMmrCategory, MmrCategory::TwoVTwo);
    EXPECT_EQ(Config::Read().streaming_playlist, "dropshot");
    toggle();
    check("mmr_category", "hoops");
    check("graph_mmr_category", "rumble");
    check("rank_progress_mmr_category", "snowday");
    EXPECT_EQ(state->ui.rosterMmrCategory, MmrCategory::Hoops);
    EXPECT_EQ(state->ui.graphMmrCategory, MmrCategory::Rumble);
    EXPECT_EQ(state->ui.rankProgressMmrCategory, MmrCategory::SnowDay);
}

TEST_F(RmlUiControllerStateTest, ExtraPlaylistOverridesReturnUnlessReplacedWhileHidden) {
    UiPresentation ui;
    ConfigData config;
    const LiveMatchSnapshot match{};
    ui.SelectRosterCategory(MmrCategory::Hoops, 0);
    ui.SelectGraphCategory(MmrCategory::Rumble, 0);
    config.show_extra_playlists = false;
    ui.UpdateRankCategories(config, match);
    EXPECT_EQ(ui.rosterMmrCategory, MmrCategory::Best);
    EXPECT_EQ(ui.graphMmrCategory, MmrCategory::TwoVTwo);
    ui.SelectRosterCategory(MmrCategory::OneVOne, 0);
    config.show_extra_playlists = true;
    ui.UpdateRankCategories(config, match);
    EXPECT_EQ(ui.rosterMmrCategory, MmrCategory::OneVOne);
    EXPECT_EQ(ui.graphMmrCategory, MmrCategory::Rumble);
}

TEST_F(RmlUiControllerStateTest, FollowUsesCasualAndVisibleExtraPlaylists) {
    auto state = std::make_shared<UiState>();
    RmlUiController controller(state, nullptr);
    ConfigData config = Config::Read();
    config.auto_switch_mmr_category = true;
    config.rank_progress_follow_current_playlist = true;
    config.show_extra_playlists = true;
    const auto ctx = MakeReducerContext();
    for (const auto [id, category] : {std::pair{2, MmrCategory::Casual}, std::pair{27, MmrCategory::Hoops}}) {
        const auto guid = std::to_string(id);
        LiveMatchStoreTestAccess::ApplyEvent(*state->liveMatch, TelemetryEvents::MatchCreatedEvent{.matchGuid = guid}, ctx);
        LiveMatchStoreTestAccess::ApplyEvent(*state->liveMatch, TelemetryEvents::UpdateStateEvent{.matchGuid = guid, .playlistId = id}, ctx);
        controller.Update(config);
        EXPECT_EQ(state->ui.rosterMmrCategory, category);
        EXPECT_EQ(state->ui.graphMmrCategory, category);
        EXPECT_EQ(state->ui.rankProgressMmrCategory, category);
    }
}

TEST_F(RmlUiControllerStateTest, F7CyclesPreferredGraphOtherGraphAndStats) {
    WarpDevice warp;
    ASSERT_TRUE(warp.Create(1280, 900));
    auto state = std::make_shared<UiState>();
    auto telemetry = std::make_shared<TelemetryManager>();
    state->ui.showSessionView = true;
    RmlUiController controller(state, nullptr);
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1280, 900, 1.0f));
    for (bool lifetime : {false, true}) {
        SCOPED_TRACE(lifetime);
        Config::Update([=](ConfigData& c) { c.graph_default_lifetime = lifetime; }, false);
        state->ui.graphOffset = 10;
        const auto expand = [&] {
            DispatchGraphHotKey(state, InputManager::HotKeyExpand, telemetry);
            controller.Update(Config::Read());
            controller.Render();
            return TextOf(OverlayRoot(controller)->QuerySelector("[data-card='session-view'] .card-title"));
        };
        EXPECT_EQ(expand(), lifetime ? "Lifetime MMR · 2v2" : "Session MMR · 2v2");
        EXPECT_EQ(state->ui.graphOffset, 0);
        EXPECT_TRUE(telemetry->HasMilestone(TelemetryManager::Milestone::MmrGraphView));
        EXPECT_EQ(expand(), lifetime ? "Session MMR · 2v2" : "Lifetime MMR · 2v2");
        EXPECT_EQ(expand(), "Session · 2v2");
        EXPECT_EQ(state->ui.showLifetimeGraph, lifetime);
    }
}

TEST_F(RmlUiControllerStateTest, GraphCategoryChangeClearsThePreviousLifetimeSeries) {
    auto state = std::make_shared<UiState>();
    auto db = std::make_shared<DatabaseManager>();
    ASSERT_TRUE(db->Initialize(":memory:"));
    const int ratings[] = {1200};
    SeedLifetimeGraph(*db, ratings);
    Config::Update([](ConfigData& c) { c.last_primary_id = "Steam|graph"; }, true);
    ConfigData config = Config::Read();

    RmlUiController controller(state, db);
    controller.Update(config);
    ASSERT_TRUE(WaitForLifetimeGraph(*db));
    controller.Update(config);
    ASSERT_TRUE(Snapshot(controller).lifetimeMmr.value);
    EXPECT_EQ(Snapshot(controller).lifetimeMmr.value->ratings, std::vector<float>{1200.0f});

    state->ui.SelectGraphCategory(MmrCategory::OneVOne, 0);
    controller.Update(config);
    EXPECT_EQ(db->LifetimeMmrModel().ObservedKey(), LifetimeMmrKey({"Steam|graph", "1v1"}));
    EXPECT_EQ(Snapshot(controller).lifetimeMmr.state, database::ReadState::Loading);
    EXPECT_FALSE(Snapshot(controller).lifetimeMmr.value);
    ASSERT_TRUE(WaitForLifetimeGraph(*db));
    controller.Update(config);
    ASSERT_TRUE(Snapshot(controller).lifetimeMmr.value);
    EXPECT_TRUE(Snapshot(controller).lifetimeMmr.value->ratings.empty());
}

TEST_F(RmlUiControllerStateTest, EmptyGraphShowsAppropriateGuidanceWithoutNavigationControls) {
    auto state = std::make_shared<UiState>();
    RmlUiController controller(state, nullptr);

    // Session Graph empty state
    state->ui.showLifetimeGraph = false;
    controller.Update(Config::Read());
    const auto& session = GraphView(controller);
    EXPECT_FALSE(session.has_points);
    EXPECT_EQ(session.pan.size(), 0u);
    EXPECT_EQ(session.empty_text, "No MMR data for 2v2 this session.");
    EXPECT_TRUE(session.alternate_category.empty());

    // Lifetime Graph empty state
    state->ui.showLifetimeGraph = true;
    controller.Update(Config::Read());
    const auto& lifetime = GraphView(controller);
    EXPECT_FALSE(lifetime.has_points);
    EXPECT_EQ(lifetime.pan.size(), 0u);
    EXPECT_EQ(lifetime.empty_text, "No saved MMR for 2v2 yet.");
    EXPECT_TRUE(lifetime.alternate_category.empty());
}

TEST_F(RmlUiControllerStateTest, EmptyDashboardGraphOffersOnlyPlayedModesWithoutMixingTheirRatings) {
    WarpDevice warp;
    ASSERT_TRUE(warp.Create(1280, 900));
    auto state = std::make_shared<UiState>();
    SeedGraph(*state, "2v2", {1100.0f, 1110.0f}, 1110, "");
    Config::Update([](ConfigData& config) {
        config.second_monitor_mode = true;
        config.graph_mmr_category = "3v3";
        config.graph_follow_current_playlist = false;
        config.dashboard_layout = DashboardLayout::DefaultLayout();
    },
                   false);
    RmlUiController controller(state, nullptr);
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1280, 900, 1.0f));
    controller.Update(Config::Read(), true);
    controller.Render();
    ASSERT_FALSE(GraphView(controller).has_points);
    EXPECT_EQ(GraphView(controller).alternate_category, "2v2");
    auto* button = DashboardRoot(controller)->QuerySelector("[data-action='graph-other-playlist']");
    ASSERT_TRUE(button && button->IsVisible(true));
    Click(controller, button);
    controller.Update(Config::Read());
    controller.Render();
    EXPECT_EQ(Config::Read().graph_mmr_category, "2v2");
    EXPECT_EQ(GraphView(controller).category, "2v2");
    EXPECT_EQ(GraphView(controller).last_label, "Latest 1110");
    EXPECT_TRUE(GraphView(controller).alternate_category.empty());
    auto* alternate = DashboardRoot(controller)->QuerySelector("[data-action='graph-other-playlist']");
    EXPECT_FALSE(alternate && alternate->IsVisible(true));
}

TEST_F(RmlUiControllerStateTest, LifetimeGraphKeepsLatestTwentyFiveDottedMatchesWithPanButtonsOnly) {
    auto state = std::make_shared<UiState>();
    state->ui.showLifetimeGraph = true;
    LiveMatchStoreTestAccess::SetLocalPrimaryId(*state->liveMatch, "Steam|graph");
    auto db = std::make_shared<DatabaseManager>();
    ASSERT_TRUE(db->Initialize(":memory:"));
    std::vector<int> ratings;
    for (int mmr = 1200; mmr < 1250; ++mmr)
        ratings.push_back(mmr);
    SeedLifetimeGraph(*db, ratings);

    RmlUiController controller(state, db);
    controller.Update(Config::Read());
    ASSERT_TRUE(WaitForLifetimeGraph(*db));
    controller.Update(Config::Read(), false);
    const auto& graph = GraphView(controller);
    ASSERT_EQ(graph.pan.size(), 1u);
    EXPECT_EQ(graph.pan.value.range, "26-50 of 50");
    EXPECT_TRUE(graph.pan.value.can_pan_older);
    EXPECT_FALSE(graph.pan.value.can_pan_newer);
    EXPECT_EQ(graph.segments.size(), 1u);
    ASSERT_EQ(graph.points.size(), 25u);
    EXPECT_EQ(graph.baseline, graph.points.front().y);
    EXPECT_EQ(graph.first_label, "Point 26: 1225");
    EXPECT_EQ(graph.last_label, "Latest 1249");
    ASSERT_EQ(graph.ticks.size(), 3u);
    EXPECT_EQ(graph.ticks.front().number, 26);
    EXPECT_EQ(graph.ticks[1].number, 38);
    EXPECT_EQ(graph.ticks.back().number, 50);
    EXPECT_EQ(graph.ticks[1].x, graph.points[12].x);
    EXPECT_NE(graph.points.front().tooltip.find("2023"), std::string::npos) << graph.points.front().tooltip;
    DispatchGraphHotKey(state, InputManager::HotKeyPanLeft);
    EXPECT_EQ(state->ui.graphOffset, 5);
    controller.Update(Config::Read());
    const auto& older = GraphView(controller);
    ASSERT_FALSE(older.points.empty());
    EXPECT_EQ(older.baseline, older.points.front().y);
    EXPECT_EQ(older.first_label, "Point 21: 1220");
    EXPECT_EQ(older.last_label, "Point 45: 1244");
    ASSERT_EQ(older.ticks.size(), 3u);
    EXPECT_EQ(older.ticks.front().number, 21);
    EXPECT_EQ(older.ticks.back().number, 45);
}

TEST_F(RmlUiControllerStateTest, MmrGraphShowsLabeledDivisionBoundariesPerPlaylist) {
    auto state = std::make_shared<UiState>();
    SeedGraph(*state, "2v2", {1180.0f, 1190.0f, 1200.0f}, 1200, "Champion II Div I");
    RmlUiController controller(state, nullptr);
    controller.Update(Config::Read());

    const auto doubles = RankProgress::Compute(RankTiers::RankThresholdsForPlaylist("2v2"), 1200, "Champion II Div I");
    ASSERT_TRUE(doubles.next);
    const auto& doublesGraph = GraphView(controller);
    EXPECT_FALSE(doublesGraph.boundaries.empty());
    EXPECT_TRUE(std::any_of(doublesGraph.bands.begin(), doublesGraph.bands.end(), [&](const auto& band) {
        return !band.name.empty() && band.floor == std::to_string(doubles.next->mmr);
    }));
    EXPECT_FALSE(doublesGraph.segments.empty());

    // Switching playlists swaps the table.
    SeedGraph(*state, "3v3", {1180.0f, 1190.0f, 1200.0f}, 0, "");
    state->ui.SelectGraphCategory(MmrCategory::ThreeVThree, 0);
    controller.Update(Config::Read());
    const auto standard = RankProgress::Compute(RankTiers::RankThresholdsForPlaylist("3v3"), 1200, "");
    ASSERT_TRUE(standard.next);
    const auto& standardGraph = GraphView(controller);
    EXPECT_TRUE(std::any_of(standardGraph.boundaries.begin(), standardGraph.boundaries.end(), [&](const auto& boundary) {
        return boundary.tooltip.ends_with(" starts at " + std::to_string(standard.next->mmr) + " MMR");
    }));
    EXPECT_FALSE(HasGraphTooltip(standardGraph, "estimate"));
}

TEST_F(RmlUiControllerStateTest, WideGraphNamesTiersWhenDivisionsAreTooThinToLabel) {
    auto state = std::make_shared<UiState>();
    SeedGraph(*state, "2v2", {452.0f, 514.0f, 523.0f, 567.0f, 619.0f, 665.0f}, 452, "Platinum I Div III");
    RmlUiController controller(state, nullptr);
    controller.Update(Config::Read());

    std::vector<std::string> names;
    for (const auto& band : GraphView(controller).bands)
        if (!band.name.empty()) names.push_back(band.name);
    ASSERT_FALSE(names.empty());
    for (const auto& name : names)
        EXPECT_EQ(name.find("Div"), std::string::npos) << name;
    EXPECT_NE(std::find(names.begin(), names.end(), "Platinum I"), names.end());
}

TEST_F(RmlUiControllerStateTest, SessionGraphStartsFromThePreSessionRating) {
    auto state = std::make_shared<UiState>();
    const auto appendGame = [&](const std::string& guid, int rating, int delta, int ordinal) {
        LiveMatchStoreTestAccess::Update(*state->liveMatch, [&](MatchState& match) {
            match.mmrOwnerPrimaryId = kSelfId;
            AddGraphFixtureMatch(match, kSelfId, "2v2", guid, rating, ordinal, delta, 1000);
        });
    };
    appendGame("a", 1009, 9, 1);
    RmlUiController controller(state, nullptr);
    controller.Update(Config::Read());
    const auto& first = GraphView(controller);
    ASSERT_EQ(first.segments.size(), 1u);
    EXPECT_EQ(std::count(first.segments[0].points.begin(), first.segments[0].points.end(), ';'), 1);
    ASSERT_EQ(first.points.size(), 2u);
    EXPECT_EQ(first.first_label, "Start 1000");
    EXPECT_EQ(first.last_label, "Latest 1009");
    EXPECT_TRUE(first.neutral_label.empty());
    EXPECT_EQ(first.baseline, first.points.front().y);
    EXPECT_EQ(first.points[0].css_class, "graph-point start");
    EXPECT_TRUE(first.ticks.empty());
    EXPECT_EQ(first.points[0].tooltip, "Session start \xC2\xB7 1000 MMR");
    EXPECT_EQ(first.points[1].tooltip, "Game 1 \xC2\xB7 1009 MMR (+9)");

    appendGame("b", 1000, -9, 2);
    controller.Update(Config::Read());
    EXPECT_TRUE(HasGraphTooltip(GraphView(controller), "Game 2 \xC2\xB7 1000 MMR (-9)"));

    // Without a rank table the generic value gridlines come back and no bands are drawn.
    SeedGraph(*state, "casual", {900.0f, 910.0f}, 910, "");
    state->ui.SelectGraphCategory(MmrCategory::Casual, 0);
    controller.Update(Config::Read());
    EXPECT_TRUE(GraphView(controller).bands.empty());
    EXPECT_FALSE(GraphView(controller).grid_mid.empty());
}

TEST_F(RmlUiControllerStateTest, SingleEstimatedGraphPointDoesNotImplyAnObservedSessionStartOrChange) {
    auto state = std::make_shared<UiState>();
    LiveMatchStoreTestAccess::Update(*state->liveMatch, [&](MatchState& match) {
        match.mmrOwnerPrimaryId = kSelfId;
        AddGraphFixtureMatch(match, kSelfId, "2v2", "first", 1208, 1, std::nullopt, 0, "fixture", true);
    });
    RmlUiController controller(state, nullptr);
    controller.Update(Config::Read());
    const auto& graph = GraphView(controller);
    EXPECT_EQ(graph.first_label, "Game 1: ~1208");
    EXPECT_TRUE(graph.last_label.empty());
    EXPECT_EQ(graph.neutral_label, "Change unknown");
}

TEST_F(RmlUiControllerStateTest, MmrGraphOmitsRankLinesWithoutATableAndExplainsEmptyHistory) {
    auto state = std::make_shared<UiState>();
    SeedGraph(*state, "casual", {900.0f, 910.0f}, 910, "");
    state->ui.SelectGraphCategory(MmrCategory::Casual, 0);
    RmlUiController controller(state, nullptr);
    controller.Update(Config::Read());
    EXPECT_TRUE(GraphView(controller).boundaries.empty());

    SeedGraph(*state, "2v2", {}, 0, "");
    state->ui.SelectGraphCategory(MmrCategory::TwoVTwo, 0);
    controller.Update(Config::Read());
    EXPECT_FALSE(GraphView(controller).has_points);
    EXPECT_EQ(GraphView(controller).empty_text, "No MMR data for 2v2 this session.");
}

TEST_F(RmlUiControllerStateTest, FloatingSessionGraphBindsNewPointAndReplaysHoverWithoutReplacingPlot) {
    WarpDevice warp;
    ASSERT_TRUE(warp.Create(1280, 900));
    Config::Update([](ConfigData& config) {
        config.ui_scale = 1.0f;
        config.session_view_x = 300.0f;
        config.session_view_y = 30.0f;
    },
                   false);
    auto state = std::make_shared<UiState>();
    state->ui.showOverlay = false;
    state->ui.showSessionView = true;
    state->ui.showGraphView = true;
    const auto appendGame = [&](const char* guid, int ordinal, int delta) {
        LiveMatchStoreTestAccess::Update(*state->liveMatch, [&](MatchState& match) {
            match.mmrOwnerPrimaryId = kSelfId;
            AddGraphFixtureMatch(match, kSelfId, "2v2", guid, 1009, ordinal, delta, 1000);
        });
    };
    appendGame("first", 1, 9);
    RmlUiController controller(state, nullptr);
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1280, 900, 1.0f));
    RmlContext(controller)->ActivateTheme("motion", true);
    controller.Render();

    const auto sessionCard = [&] { return OverlayRoot(controller)->QuerySelector("[data-card='session-view']"); };
    ASSERT_NE(sessionCard(), nullptr);
    auto* plot = sessionCard()->QuerySelector(".graph-wrap");
    ASSERT_NE(plot, nullptr);
    plot->SetAttribute("data-retained-graph", true);
    auto* halo = plot->QuerySelector(".graph-point-halo");
    ASSERT_NE(halo, nullptr);
    const float restingOpacity = halo->GetComputedValues().opacity();
    Rml::ElementList hits;
    plot->QuerySelectorAll(hits, ".graph-hit");
    ASSERT_EQ(hits.size(), 2u);
    auto* firstTooltip = hits.back()->GetParentNode()->QuerySelector(".tooltip-bubble");
    ASSERT_NE(firstTooltip, nullptr);
    const auto center = hits.back()->GetAbsoluteOffset() + hits.back()->GetBox().GetSize() * 0.5f;
    RmlContext(controller)->ProcessMouseMove(static_cast<int>(center.x), static_cast<int>(center.y), 0);
    controller.Render();
    ASSERT_TRUE(firstTooltip->IsVisible(true));
    EXPECT_EQ(TextOf(firstTooltip), "Game 1 \xC2\xB7 1009 MMR (+9)");

    appendGame("second", 2, 0);
    controller.Update(Config::Read());
    controller.Render();
    ASSERT_NE(sessionCard(), nullptr);
    ASSERT_EQ(sessionCard()->QuerySelector(".graph-wrap"), plot);
    EXPECT_TRUE(plot->HasAttribute("data-retained-graph"));
    hits.clear();
    plot->QuerySelectorAll(hits, ".graph-hit");
    ASSERT_EQ(hits.size(), 3u);
    auto* newTooltip = hits.back()->GetParentNode()->QuerySelector(".tooltip-bubble");
    ASSERT_NE(newTooltip, nullptr);
    EXPECT_TRUE(newTooltip->IsVisible(true));
    EXPECT_EQ(TextOf(newTooltip), "Game 2 \xC2\xB7 1009 MMR (+0)");
    EXPECT_EQ(TextOf(sessionCard()->QuerySelector(".graph-neutral-label")), "No change");
    EXPECT_GT(halo->GetComputedValues().opacity(), restingOpacity);
    EXPECT_TRUE(controller.ShouldRender());
    CaptureKickoffView(warp, controller, "graph-session-arrival.png");

    RmlContext(controller)->ActivateTheme("motion", false);
    controller.Render();
    appendGame("third", 3, 0);
    controller.Update(Config::Read());
    controller.Render();
    EXPECT_TRUE(HasDomGraphTooltip(plot, "Game 3"));
    EXPECT_FLOAT_EQ(halo->GetComputedValues().opacity(), restingOpacity);
    RmlContext(controller)->ActivateTheme("motion", true);
    controller.Render();
    EXPECT_FLOAT_EQ(halo->GetComputedValues().opacity(), restingOpacity);

    auto config = Config::Read();
    config.show_running_indicator = true;
    appendGame("fourth", 4, 0);
    controller.Update(config);
    controller.Render();
    ASSERT_NE(sessionCard(), nullptr);
    auto* remountedHalo = sessionCard()->QuerySelector(".graph-point-halo");
    ASSERT_NE(remountedHalo, nullptr);
    EXPECT_GT(remountedHalo->GetComputedValues().opacity(), restingOpacity);
    config.show_running_indicator = false;
    controller.Update(config);
    controller.Render();
    ASSERT_NE(sessionCard(), nullptr);
    remountedHalo = sessionCard()->QuerySelector(".graph-point-halo");
    ASSERT_NE(remountedHalo, nullptr);
    EXPECT_FLOAT_EQ(remountedHalo->GetComputedValues().opacity(), restingOpacity);
}

TEST_F(RmlUiControllerStateTest, DashboardLifetimeGraphHighlightsAnAppendButNotReloadOrPan) {
    WarpDevice warp;
    ASSERT_TRUE(warp.Create(1280, 900));
    Config::Update([](ConfigData& config) {
        config.second_monitor_mode = true;
        config.graph_default_lifetime = true;
        config.dashboard_layout = DashboardLayout::DefaultLayout();
        config.ui_scale = 1.0f;
    },
                   false);
    auto state = std::make_shared<UiState>();
    state->ui.showLifetimeGraph = true;
    LiveMatchStoreTestAccess::SetLocalPrimaryId(*state->liveMatch, "Steam|graph");
    auto db = std::make_shared<DatabaseManager>();
    ASSERT_TRUE(db->Initialize(":memory:"));
    std::vector<int> ratings;
    for (int i = 0; i < kVisibleLifetimeGraphMatches; ++i)
        ratings.push_back(1200 + i);
    SeedLifetimeGraph(*db, ratings);
    RmlUiController controller(state, db);
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1280, 900, 1.0f));
    RmlContext(controller)->ActivateTheme("motion", true);
    const auto refresh = [&] {
        controller.Update(Config::Read(), false);
        controller.Render();
    };
    ASSERT_TRUE(WaitForLifetimeGraph(*db));
    refresh();
    auto* graph = DashboardRoot(controller)->QuerySelector(".graph-wrap");
    ASSERT_NE(graph, nullptr);
    graph->ScrollIntoView();
    controller.Render();
    auto* halo = graph->QuerySelector(".graph-point-halo");
    ASSERT_NE(halo, nullptr);
    const float restingOpacity = halo->GetComputedValues().opacity();
    const int latest[] = {1213};
    SeedLifetimeGraph(*db, latest, {}, ratings.size());
    ASSERT_TRUE(WaitForTestCondition([&] {
        const auto history = db->LifetimeMmrModel().Read();
        return history.value && history.value->ratings.size() == ratings.size() + 1;
    }));
    refresh();
    EXPECT_EQ(GraphView(controller).points.size(), ratings.size());
    EXPECT_TRUE(HasDomGraphTooltip(graph, "Point 26"));
    EXPECT_GT(halo->GetComputedValues().opacity(), restingOpacity);
    CaptureKickoffView(warp, controller, "graph-lifetime-arrival.png");
    ASSERT_TRUE(WaitForTestCondition([&] {
        controller.Render();
        return !controller.ShouldRender();
    }));
    EXPECT_FLOAT_EQ(halo->GetComputedValues().opacity(), restingOpacity);
    EXPECT_FALSE(halo->GetComputedValues().has_local_transform());
    CaptureKickoffView(warp, controller, "graph-lifetime-settled.png");

    state->ui.graphOffset = 1;
    refresh();
    EXPECT_FALSE(HasDomGraphTooltip(graph, "Point 26"));
    EXPECT_FLOAT_EQ(halo->GetComputedValues().opacity(), restingOpacity);
    state->ui.graphOffset = 0;
    refresh();
    EXPECT_TRUE(HasDomGraphTooltip(graph, "Point 26"));
    EXPECT_FLOAT_EQ(halo->GetComputedValues().opacity(), restingOpacity);
    db->LifetimeMmrModel().InvalidateAll();
    ASSERT_TRUE(WaitForLifetimeGraph(*db));
    refresh();
    EXPECT_FLOAT_EQ(halo->GetComputedValues().opacity(), restingOpacity);
    EXPECT_FALSE(controller.ShouldRender());
}

TEST_F(RmlUiControllerStateTest, PannedGraphUsesVisibleRatingsAndDisablesBoundaryActions) {
    WarpDevice warp;
    ASSERT_TRUE(warp.Create(1200, 1000));
    Config::Update([](ConfigData& config) {
        config.second_monitor_mode = true;
        config.dashboard_layout = DashboardLayout::DefaultLayout();
    },
                   true);
    auto state = std::make_shared<UiState>();
    LiveMatchStoreTestAccess::Update(*state->liveMatch, [](MatchState& match) {
        match.myPrimaryId = match.mmrOwnerPrimaryId = kSelfId;
        for (int i = 0; i < 40; ++i)
            AddGraphFixtureMatch(match, kSelfId, "casual", "pan-" + std::to_string(i), 800 + i * 2, i + 1, 2, 798);
    });
    RmlUiController controller(state, nullptr);
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1200, 1000, 1.0f));
    controller.Render();
    state->ui.SelectGraphCategory(MmrCategory::Casual, 0);
    state->ui.graphOffset = 5;
    controller.Update(Config::Read());
    controller.Render();
    auto* select = dynamic_cast<Rml::ElementFormControl*>(
        DashboardRoot(controller)->QuerySelector("[data-setting='graph_playlist']"));
    ASSERT_NE(select, nullptr);
    EXPECT_EQ(select->GetValue(), "casual");
    EXPECT_EQ(state->ui.graphOffset, 5);
    state->ui.graphOffset = 0;
    controller.Update(Config::Read());
    controller.Render();

    auto* graph = DashboardRoot(controller)->QuerySelector("[data-widget='mmr-graph']");
    ASSERT_NE(graph, nullptr);
    auto* plot = graph->QuerySelector(".graph-wrap");
    ASSERT_NE(plot, nullptr);
    Rml::ElementList points;
    plot->QuerySelectorAll(points, ".graph-point");
    ASSERT_EQ(points.size(), 25u);
    auto* line = plot->QuerySelector(".graph-polyline");
    ASSERT_NE(line, nullptr);
    Rml::ElementList labels;
    plot->QuerySelectorAll(labels, ".graph-label");
    ASSERT_FALSE(labels.empty());
    for (auto* label : labels)
        EXPECT_GT(label->GetZIndex(), points.front()->GetZIndex());
    const float firstY = points.front()->GetAbsoluteTop();
    const float lastY = points.back()->GetAbsoluteTop();
    EXPECT_GT(firstY - lastY, plot->GetOffsetHeight() * 0.5f);

    auto* newer = graph->QuerySelector("[data-action='graph-pan-newer']");
    ASSERT_NE(newer, nullptr);
    EXPECT_TRUE(newer->HasAttribute("disabled"));
    Click(controller, newer);
    EXPECT_EQ(state->ui.graphOffset, 0);

    EXPECT_EQ(TextOf(graph->QuerySelector(".graph-range")), "16-40 of 40");
    EXPECT_EQ(graph->QuerySelector(".graph-header"), nullptr);
    EXPECT_TRUE(HasDomGraphTooltip(graph, "830 MMR"));
    EXPECT_TRUE(HasDomGraphTooltip(graph, "878 MMR"));
    EXPECT_EQ(graph->QuerySelector("[data-action='graph-zoom-in']"), nullptr);
    EXPECT_EQ(graph->QuerySelector("[data-action='graph-zoom-out']"), nullptr);
    EXPECT_EQ(graph->QuerySelector("[data-action='graph-mode']"), nullptr);
    plot->SetAttribute("data-retained-graph", true);
    for (int offset : {5, 10, 15}) {
        auto* older = DashboardRoot(controller)->QuerySelector("[data-action='graph-pan-older']");
        ASSERT_NE(older, nullptr);
        EXPECT_FALSE(older->HasAttribute("disabled"));
        Click(controller, older);
        controller.Update(Config::Read());
        controller.Render();
        EXPECT_EQ(state->ui.graphOffset, offset);
        ASSERT_EQ(DashboardRoot(controller)->QuerySelector(".graph-wrap"), plot);
        EXPECT_TRUE(plot->HasAttribute("data-retained-graph"));
        EXPECT_EQ(TextOf(graph->QuerySelector(".graph-range")),
                  std::to_string(16 - offset) + '-' + std::to_string(40 - offset) + " of 40");
        EXPECT_TRUE(HasDomGraphTooltip(graph, std::to_string(878 - 2 * offset) + " MMR"));
        const auto& visible = GraphView(controller);
        ASSERT_FALSE(visible.points.empty());
        EXPECT_EQ(visible.baseline, visible.points.front().y);
    }
    auto* older = DashboardRoot(controller)->QuerySelector("[data-action='graph-pan-older']");
    ASSERT_NE(older, nullptr);
    EXPECT_TRUE(older->HasAttribute("disabled"));
    Click(controller, older);
    EXPECT_EQ(state->ui.graphOffset, 15);
}

TEST_F(RmlUiControllerStateTest, NarrowDashboardKeepsPlaylistAndPanButtonsOnTheTitleRow) {
    WarpDevice warp;
    ASSERT_TRUE(warp.Create(1200, 900));
    auto config = Config::Read();
    config.second_monitor_mode = true;
    config.graph_default_lifetime = true;
    config.dashboard_layout = DashboardLayout::DefaultLayout();
    auto state = std::make_shared<UiState>();
    state->ui.showLifetimeGraph = true;
    LiveMatchStoreTestAccess::SetLocalPrimaryId(*state->liveMatch, "Steam|graph");
    auto db = std::make_shared<DatabaseManager>();
    ASSERT_TRUE(db->Initialize(":memory:"));
    std::vector<int> ratings;
    for (int i = 0; i < 71; ++i)
        ratings.push_back(1113 + i * 2);
    SeedLifetimeGraph(*db, ratings);
    RmlUiController controller(state, db);
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1200, 900, 1.f));
    controller.Update(config, true);
    ASSERT_TRUE(WaitForLifetimeGraph(*db));
    for (const auto [width, height] : {std::pair{1200, 900}, {806, 498}, {800, 500}, {984, 900}, {1200, 900}}) {
        SCOPED_TRACE(width);
        controller.Resize(width, height, 1.f);
        controller.Update(config, true);
        controller.Render();
        auto* root = DashboardRoot(controller);
        for (const char* id : {"live-roster", "mmr-graph"}) {
            SCOPED_TRACE(id);
            auto* card = root->QuerySelector(std::string(".dashboard-widget[data-widget='") + id + "']");
            ASSERT_NE(card, nullptr);
            auto* title = card->QuerySelector(".dashboard-widget-title .name");
            auto* menu = card->QuerySelector(".widget-controls select");
            ASSERT_TRUE(title && menu);
            const auto right = [](Rml::Element* e) { return e->GetAbsoluteLeft() + e->GetOffsetWidth(); };
            const auto fits = [&](Rml::Element* control) {
                EXPECT_TRUE(control->IsVisible(true));
                EXPECT_GE(control->GetAbsoluteLeft(), right(title));
                EXPECT_LT(control->GetAbsoluteTop(), title->GetAbsoluteTop() + title->GetOffsetHeight());
                EXPECT_LE(right(control), right(card));
            };
            fits(menu);
            if (card->GetAttribute<Rml::String>("data-widget", "") != "mmr-graph") continue;
            auto* newer = card->QuerySelector("[data-action='graph-pan-newer']");
            auto* older = card->QuerySelector("[data-action='graph-pan-older']");
            auto* range = card->QuerySelector(".graph-range");
            auto* plot = card->QuerySelector(".graph-wrap");
            ASSERT_TRUE(newer && older && range && plot);
            fits(older);
            fits(newer);
            EXPECT_GE(older->GetAbsoluteLeft(), right(menu));
            EXPECT_GE(newer->GetAbsoluteLeft(), right(older));
            EXPECT_EQ(TextOf(range), "47-71 of 71");
            EXPECT_LE(right(range), right(card));
            if (width <= 984) {
                EXPECT_GE(range->GetAbsoluteTop(), plot->GetAbsoluteTop() + plot->GetOffsetHeight());
                EXPECT_LE(range->GetAbsoluteTop() + range->GetOffsetHeight(), card->GetAbsoluteTop() + card->GetOffsetHeight());
            } else {
                fits(range);
            }
        }
        if (width == 806) CaptureKickoffView(warp, controller, "dashboard-narrow-pan.png");
    }
}

TEST_F(RmlUiControllerStateTest, LifetimeGraphDefaultSwitchesBothSurfacesAndAllowsTemporaryOverride) {
    WarpDevice warp;
    if (!warp.Create(1280, 900)) GTEST_SKIP() << "WARP not available.";

    for (const bool dashboard : {false, true}) {
        SCOPED_TRACE(dashboard);
        Config::Update([dashboard](ConfigData& c) {
            c.second_monitor_mode = dashboard;
            c.graph_default_lifetime = false;
            WidgetSettings::SetEnabled(c, DashboardLayout::WidgetId::MmrGraph, dashboard, true, 1280, 900);
        },
                       false);
        auto state = std::make_shared<UiState>();
        state->ui.showMenu = true;
        LiveMatchStoreTestAccess::SetLocalPrimaryId(*state->liveMatch, "Steam|graph");
        auto db = std::make_shared<DatabaseManager>();
        ASSERT_TRUE(db->Initialize(":memory:"));
        const int ratings[] = {1500, 1510};
        SeedLifetimeGraph(*db, ratings);
        LiveMatchStoreTestAccess::Update(*state->liveMatch, [](MatchState& match) {
            match.mmrOwnerPrimaryId = match.myPrimaryId;
            const float values[] = {1200.0f, 1210.0f};
            SeedGraphFixtureSeries(match, match.myPrimaryId, "2v2", values);
        });
        RmlUiController controller(state, db);
        ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1280, 900, 1.0f));
        ASSERT_TRUE(WaitForLifetimeGraph(*db));
        SetSettingsPage(controller, 8);
        controller.Update(Config::Read(), true);
        controller.Render();
        const auto graphRoot = [&]() { return dashboard ? DashboardRoot(controller) : OverlayRoot(controller); };
        ASSERT_NE(graphRoot()->QuerySelector(".graph-wrap"), nullptr);
        EXPECT_TRUE(HasDomGraphTooltip(graphRoot(), "1210 MMR"));
        EXPECT_FALSE(HasDomGraphTooltip(graphRoot(), "1510 MMR"));

        auto* toggle = SettingsRoot(controller)->QuerySelector("[data-setting='graph_default_lifetime']");
        ASSERT_NE(toggle, nullptr);
        state->ui.graphOffset = 10;
        Rml::Dictionary parameters;
        parameters["checked"] = true;
        toggle->DispatchEvent("change", parameters);
        controller.Update(Config::Read());
        controller.Render();
        EXPECT_TRUE(Config::Read().graph_default_lifetime);
        EXPECT_EQ(state->ui.graphOffset, 0);
        EXPECT_TRUE(HasDomGraphTooltip(graphRoot(), "1510 MMR"));
        EXPECT_FALSE(HasDomGraphTooltip(graphRoot(), "1210 MMR"));
        auto* plot = graphRoot()->QuerySelector(".graph-wrap");
        ASSERT_NE(plot, nullptr);
        Rml::ElementList baselines;
        plot->QuerySelectorAll(baselines, "mmrgraphlines.graph-baseline");
        ASSERT_EQ(baselines.size(), 1u);
        EXPECT_EQ(baselines.front()->GetAttribute<Rml::String>("dashed", ""), "1");
        EXPECT_EQ(plot->QuerySelector(".graph-line.baseline"), nullptr);

        if (const char* dir = std::getenv("OMNISTATS_CAPTURE_DIR"); dir && *dir) {
            std::filesystem::create_directories(dir);
            toggle = SettingsRoot(controller)->QuerySelector("[data-setting='graph_default_lifetime']");
            ASSERT_NE(toggle, nullptr);
            toggle->ScrollIntoView();
            const float clear[4] = {0.0f, 0.0f, 0.0f, 1.0f};
            warp.context->ClearRenderTargetView(warp.target.Get(), clear);
            controller.Render();
            std::string error;
            const auto path = std::filesystem::path(dir) / (dashboard ? "lifetime-default-dashboard.png" : "lifetime-default-overlay.png");
            EXPECT_TRUE(RmlCapture::SaveBoundRenderTargetRegion(warp.context.Get(), 0, 0, 1280, 900, 0.0f, path.wstring(), error)) << error;
        }

        DispatchGraphHotKey(state, InputManager::HotKeyLifetimeGraph);
        Config::Update([](ConfigData& c) { c.show_session_goals = !c.show_session_goals; }, false);
        controller.Update(Config::Read(), true);
        controller.Render();
        EXPECT_TRUE(Config::Read().graph_default_lifetime);
        EXPECT_TRUE(HasDomGraphTooltip(graphRoot(), "1210 MMR"));
        EXPECT_FALSE(HasDomGraphTooltip(graphRoot(), "1510 MMR"));

        toggle = SettingsRoot(controller)->QuerySelector("[data-setting='graph_default_lifetime']");
        ASSERT_NE(toggle, nullptr);
        parameters["checked"] = false;
        toggle->DispatchEvent("change", parameters);
        controller.Update(Config::Read());
        controller.Render();
        EXPECT_FALSE(Config::Read().graph_default_lifetime);
        EXPECT_TRUE(HasDomGraphTooltip(graphRoot(), "1210 MMR"));
        EXPECT_FALSE(HasDomGraphTooltip(graphRoot(), "1510 MMR"));
    }
}

TEST_F(RmlUiControllerStateTest, RenderSnapshotSharesImmutableLifetimeSeries) {
    auto state = std::make_shared<UiState>();
    LiveMatchStoreTestAccess::SetLocalPrimaryId(*state->liveMatch, "Steam|graph");
    auto db = std::make_shared<DatabaseManager>();
    ASSERT_TRUE(db->Initialize(":memory:"));
    const int ratings[] = {1200};
    SeedLifetimeGraph(*db, ratings);
    RmlUiController controller(state, db);
    controller.Update(Config::Read());
    ASSERT_TRUE(WaitForLifetimeGraph(*db));
    controller.Update(Config::Read());
    const auto before = Snapshot(controller).lifetimeMmr.value;
    ASSERT_TRUE(before);
    state->ui.showLifetimeGraph = true;
    controller.Update(Config::Read());
    EXPECT_EQ(Snapshot(controller).lifetimeMmr.value, before);
    const int replacement[] = {1210};
    std::string error;
    ASSERT_TRUE(db->DeleteLocalMatchHistory(error)) << error;
    SeedLifetimeGraph(*db, replacement);
    ASSERT_TRUE(WaitForLifetimeGraph(*db));
    controller.Update(Config::Read());
    ASSERT_TRUE(Snapshot(controller).lifetimeMmr.value);
    EXPECT_EQ(Snapshot(controller).lifetimeMmr.value->ratings, std::vector<float>{1210.0f});
    EXPECT_EQ(before->ratings, std::vector<float>{1200.0f});
}

TEST_F(RmlUiControllerStateTest, RankBandsUseBottomAlignedLabelsAndFullWidthPlot) {
    WarpDevice warp;
    ASSERT_TRUE(warp.Create(1100, 620));
    auto state = std::make_shared<UiState>();
    RmlUiController controller(state, nullptr);
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1100, 620, 1.0f));
    ConfigData config = Config::Read();
    config.use_roman_numerals = true;
    const std::vector<std::pair<std::string, std::vector<float>>> examples = {
        {"one-game", {1205.0f}},
        {"promotion", {1184.0f, 1198.0f, 1208.0f, 1199.0f, 1217.0f, 1230.0f, 1244.0f, 1257.0f}},
        {"long-session", {1190.0f, 1200.0f, 1191.0f, 1204.0f, 1217.0f, 1205.0f, 1216.0f, 1225.0f, 1237.0f, 1228.0f, 1238.0f, 1250.0f, 1262.0f, 1251.0f, 1263.0f, 1275.0f, 1287.0f, 1277.0f, 1289.0f, 1301.0f, 1314.0f, 1303.0f, 1315.0f, 1326.0f, 1338.0f}}};
    for (const auto& [name, ratings] : examples) {
        SCOPED_TRACE(name);
        LiveMatchStoreTestAccess::Update(*state->liveMatch, [](MatchState& match) { match.StartNewSession(1700000000); });
        SeedGraph(*state, "2v2", ratings, static_cast<int>(ratings.back()), "", static_cast<int>(ratings.front()) - 10);
        controller.Update(config, true);
        auto* root = OverlayRoot(controller);
        root->SetInnerRML("<div id='rank-graph-preview' class='card' style='position:absolute;left:20dp;top:20dp;width:390dp;padding:12dp'>"
                          "<div class='card-title'>MMR Graph</div>" +
                          GraphMarkup(controller) + "</div>"
                                                    "<div id='rank-graph-wide' class='card' style='position:absolute;left:460dp;top:20dp;width:580dp;padding:12dp'>"
                                                    "<div class='card-title'>MMR Graph</div>" +
                          GraphMarkup(controller) + "</div>");
        RmlContext(controller)->Update();
        const float clear[4] = {0.0f, 0.0f, 0.0f, 1.0f};
        warp.context->ClearRenderTargetView(warp.target.Get(), clear);
        controller.Render();
        Rml::ElementList cards;
        root->QuerySelectorAll(cards, ".card");
        ASSERT_EQ(cards.size(), 2u);
        for (auto* card : cards) {
            auto* plot = card->QuerySelector(".graph-wrap");
            ASSERT_NE(plot, nullptr);
            auto* area = plot->QuerySelector(".graph-plot");
            auto* line = plot->QuerySelector(".graph-polyline");
            ASSERT_NE(area, nullptr);
            ASSERT_NE(line, nullptr);
            Rml::ElementList labels, floors, points, hits;
            plot->QuerySelectorAll(labels, ".graph-band-label");
            plot->QuerySelectorAll(floors, ".graph-rank-label");
            plot->QuerySelectorAll(points, ".graph-point");
            plot->QuerySelectorAll(hits, ".graph-hit");
            ASSERT_FALSE(labels.empty());
            ASSERT_FALSE(floors.empty());
            ASSERT_FALSE(points.empty());
            ASSERT_EQ(hits.size(), points.size());
            auto* halo = plot->QuerySelector(".graph-point-halo");
            auto* baseline = plot->QuerySelector(".graph-baseline");
            ASSERT_NE(halo, nullptr);
            ASSERT_NE(baseline, nullptr);
            const auto right = [](Rml::Element* element) { return element->GetAbsoluteLeft() + element->GetOffsetWidth(); };
            EXPECT_NEAR(baseline->GetAbsoluteLeft(), line->GetAbsoluteLeft(), 1.0f);
            EXPECT_NEAR(right(baseline), right(line), 1.0f);
            for (auto* label : labels) {
                auto* band = label->GetParentNode();
                EXPECT_GE(label->GetAbsoluteTop(), band->GetAbsoluteTop() - 1.0f);
                EXPECT_NEAR(label->GetAbsoluteTop() + label->GetOffsetHeight(),
                            band->GetAbsoluteTop() + band->GetOffsetHeight() - 2.0f, 2.0f);
                EXPECT_GT(label->GetZIndex(), points.front()->GetZIndex());
                EXPECT_LE(right(label), points.front()->GetAbsoluteLeft()) << "the line must not cross a rank name";
            }
            for (auto* floor : floors) {
                EXPECT_GT(floor->GetZIndex(), points.front()->GetZIndex());
                EXPECT_LE(right(points.back()), floor->GetAbsoluteLeft() + 1.0f) << "the latest point must not cover a threshold";
            }
            EXPECT_GT(line->GetOffsetWidth(), area->GetOffsetWidth() * 0.5f);
            EXPECT_GE(halo->GetAbsoluteLeft(), area->GetAbsoluteLeft());
            EXPECT_LE(right(halo), right(area));
            EXPECT_NEAR(points.front()->GetAbsoluteLeft() + points.front()->GetOffsetWidth() * 0.5f, line->GetAbsoluteLeft(), 1.5f);
            EXPECT_NEAR(halo->GetAbsoluteLeft() + halo->GetOffsetWidth() * 0.5f, right(line), 1.5f);
            for (size_t i = 0; i < points.size(); ++i) {
                EXPECT_NEAR(hits[i]->GetAbsoluteLeft() + hits[i]->GetOffsetWidth() * 0.5f,
                            points[i]->GetAbsoluteLeft() + points[i]->GetOffsetWidth() * 0.5f, 1.5f);
            }
            std::istringstream encoded(line->GetAttribute<Rml::String>("points", ""));
            for (auto* point : points) {
                float x, y;
                char comma;
                ASSERT_TRUE(bool(encoded >> x >> comma >> y));
                ASSERT_EQ(comma, ',');
                if (encoded.peek() == ';') encoded.get();
                EXPECT_NEAR(point->GetAbsoluteLeft() + point->GetOffsetWidth() * 0.5f,
                            line->GetAbsoluteLeft() + x * line->GetOffsetWidth(), 1.5f);
                EXPECT_NEAR(point->GetAbsoluteTop() + point->GetOffsetHeight() * 0.5f,
                            line->GetAbsoluteTop() + y * line->GetOffsetHeight(), 1.5f);
            }
            const auto bottom = [](Rml::Element* element) { return element->GetAbsoluteTop() + element->GetOffsetHeight(); };
            Rml::ElementList ticks;
            plot->QuerySelectorAll(ticks, ".graph-tick");
            if (name == "long-session") {
                ASSERT_EQ(ticks.size(), 3u);
                const size_t games[] = {1, 13, 25};
                ASSERT_EQ(points.size(), ratings.size() + 1);
                for (size_t i = 0; i < ticks.size(); ++i) {
                    auto* tick = ticks[i];
                    auto* point = points[games[i]];
                    EXPECT_EQ(TextOf(tick), "#" + std::to_string(games[i]));
                    EXPECT_NEAR(tick->GetAbsoluteLeft() + tick->GetOffsetWidth() * 0.5f,
                                point->GetAbsoluteLeft() + point->GetOffsetWidth() * 0.5f, 1.5f);
                    EXPECT_GE(tick->GetAbsoluteTop(), bottom(area) - 1.0f);
                    EXPECT_LE(bottom(tick), bottom(plot));
                    if (i) EXPECT_LT(right(ticks[i - 1]), tick->GetAbsoluteLeft());
                }
            } else {
                EXPECT_TRUE(ticks.empty());
                EXPECT_NEAR(bottom(plot) - bottom(area), 1.0f, 1.0f);
            }
            EXPECT_NEAR(area->GetAbsoluteTop() - plot->GetAbsoluteTop(), 1.0f, 1.0f);
            Rml::ElementList bands;
            area->QuerySelectorAll(bands, ".graph-band");
            ASSERT_FALSE(bands.empty());
            float top = area->GetAbsoluteTop();
            for (auto* band : bands) {
                EXPECT_NEAR(band->GetAbsoluteLeft(), area->GetAbsoluteLeft(), 1.0f);
                EXPECT_NEAR(band->GetOffsetWidth(), area->GetOffsetWidth(), 1.0f);
                EXPECT_NEAR(band->GetAbsoluteTop(), top, 2.0f);
                top = band->GetAbsoluteTop() + band->GetOffsetHeight();
            }
            EXPECT_NEAR(top, area->GetAbsoluteTop() + area->GetOffsetHeight(), 2.0f);
        }
        if (const char* dir = std::getenv("OMNISTATS_CAPTURE_DIR"); dir && *dir) {
            std::filesystem::create_directories(dir);
            std::string error;
            EXPECT_TRUE(RmlCapture::SaveBoundRenderTargetRegion(warp.context.Get(), 0, 0, 1100, 325, 0.0f,
                                                                (std::filesystem::path(dir) / ("rank-graph-" + name + ".png")).wstring(), error))
                << error;
        }
        auto* card = cards.front();
        auto* line = card->QuerySelector(".graph-polyline");
        auto* full = card->QuerySelector(".graph-band-label");
        auto* abbreviated = card->QuerySelector(".graph-band-short");
        ASSERT_NE(full, nullptr);
        ASSERT_NE(abbreviated, nullptr);
        ASSERT_NE(line, nullptr);
        ASSERT_TRUE(card->SetProperty("width", "220dp"));
        controller.Render();
        EXPECT_EQ(TextOf(card->QuerySelector(".graph-first")), "Start " + std::to_string(static_cast<int>(ratings.front()) - 10));
        EXPECT_EQ(TextOf(card->QuerySelector(".graph-last")), "Latest " + std::to_string(static_cast<int>(ratings.back())));
        for (const auto* selector : {".graph-first", ".graph-last", ".graph-neutral-label"}) {
            auto* label = card->QuerySelector(selector);
            if (label && label->IsVisible(true)) {
                EXPECT_GE(label->GetAbsoluteLeft(), card->GetAbsoluteLeft());
                EXPECT_LE(label->GetAbsoluteLeft() + label->GetOffsetWidth(), card->GetAbsoluteLeft() + card->GetOffsetWidth());
                EXPECT_LE(label->GetAbsoluteTop() + label->GetOffsetHeight(), line->GetAbsoluteTop());
            }
        }
        EXPECT_FALSE(full->IsVisible(true));
        EXPECT_TRUE(abbreviated->IsVisible(true));
        EXPECT_FALSE(TextOf(abbreviated).empty());
        EXPECT_GT(line->GetOffsetWidth(), 0.0f);
        ASSERT_TRUE(card->SetProperty("width", "390dp"));
        controller.Render();
        EXPECT_TRUE(full->IsVisible(true));
        EXPECT_FALSE(abbreviated->IsVisible(true));
    }
}

TEST_F(RmlUiControllerStateTest, DashboardGraphResizePersistsAndSurvivesLiveRefresh) {
    WarpDevice warp;
    ASSERT_TRUE(warp.Create(1280, 1000));
    Config::Update([](ConfigData& c) {
        c.second_monitor_mode = true;
        c.ui_scale = 1.0f;
        c.dashboard_layout = DashboardLayout::DefaultLayout();
        for (auto& placement : c.dashboard_layout.widgets)
            if (placement.id == DashboardLayout::WidgetId::MmrGraph) placement.height = 220.0f;
    },
                   false);
    auto state = std::make_shared<UiState>();
    SeedGraph(*state, "2v2", {1180.0f, 1190.0f, 1200.0f}, 1200, "Champion II Div I");
    RmlUiController controller(state, nullptr);
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1280, 1000, 1.0f));
    controller.Update(Config::Read(), true);
    controller.Render();
    const auto graph = [&] { return DashboardRoot(controller)->QuerySelector(".graph-wrap"); };
    auto* handle = DashboardRoot(controller)->QuerySelector("[data-action='graph-resize']");
    ASSERT_NE(handle, nullptr);
    ASSERT_NE(graph(), nullptr);
    EXPECT_NEAR(graph()->GetOffsetHeight(), 220.0f, 2.0f);
    Rml::Dictionary parameters;
    parameters["mouse_x"] = 800.0f;
    parameters["mouse_y"] = 500.0f;
    handle->DispatchEvent("mousedown", parameters);
    parameters["mouse_y"] = 700.0f;
    handle->DispatchEvent("mousemove", parameters);
    controller.Render();
    EXPECT_NEAR(graph()->GetOffsetHeight(), 420.0f, 2.0f);
    controller.ProcessWindowMessage(nullptr, WM_CAPTURECHANGED, 0, 0);
    controller.Render();
    EXPECT_NEAR(graph()->GetOffsetHeight(), 220.0f, 2.0f);
    parameters["mouse_y"] = 500.0f;
    handle->DispatchEvent("mousedown", parameters);
    parameters["mouse_y"] = 700.0f;
    handle->DispatchEvent("mousemove", parameters);
    handle->DispatchEvent("mouseup", parameters);
    controller.Update(Config::Read(), true);
    controller.Render();
    const auto config = Config::Read();
    auto placement = std::find_if(config.dashboard_layout.widgets.begin(), config.dashboard_layout.widgets.end(),
                                  [](const auto& w) { return w.id == DashboardLayout::WidgetId::MmrGraph; });
    ASSERT_NE(placement, config.dashboard_layout.widgets.end());
    EXPECT_NEAR(placement->height, 420.0f, 2.0f);
    ASSERT_NE(graph(), nullptr);
    EXPECT_NEAR(graph()->GetOffsetHeight(), 420.0f, 2.0f);
    LiveMatchStoreTestAccess::Update(*state->liveMatch, [](MatchState& match) {
        match.roster.at(kSelfId).playlists.at("2v2") = 1210;
        AddGraphFixtureMatch(match, kSelfId, "2v2", "graph-refresh", 1210, 4);
    });
    controller.Update(Config::Read());
    controller.Render();
    EXPECT_NEAR(graph()->GetOffsetHeight(), 420.0f, 2.0f);
    EXPECT_TRUE(HasDomGraphTooltip(graph(), "1210 MMR"));
    EXPECT_EQ(DashboardLayout::GraphHeight(-5.0f), 220.0f);
    EXPECT_EQ(DashboardLayout::GraphHeight(100.0f), 190.0f);
    EXPECT_EQ(DashboardLayout::GraphHeight(9999.0f), 720.0f);
    auto* area = graph()->QuerySelector(".graph-plot");
    ASSERT_NE(area, nullptr);
    EXPECT_NEAR(graph()->GetAbsoluteTop() + graph()->GetOffsetHeight() -
                    (area->GetAbsoluteTop() + area->GetOffsetHeight()),
                1.0f, 1.0f);
    EXPECT_NEAR(area->GetAbsoluteTop() - graph()->GetAbsoluteTop(), 1.0f, 1.0f);
    EXPECT_EQ(graph()->QuerySelector(".graph-axis-label"), nullptr);

    controller.Resize(1280, 720, 1.f);
    controller.Update(config, false);
    controller.Render();
    EXPECT_NEAR(graph()->GetOffsetHeight(), 210.f, 2.f);
    handle = DashboardRoot(controller)->QuerySelector("[data-action='graph-resize']");
    ASSERT_NE(handle, nullptr);
    parameters["mouse_y"] = 300.f;
    handle->DispatchEvent("mousedown", parameters);
    parameters["mouse_y"] = 330.f;
    handle->DispatchEvent("mousemove", parameters);
    controller.Render();
    EXPECT_NEAR(graph()->GetOffsetHeight(), 240.f, 2.f);
    controller.ProcessWindowMessage(nullptr, WM_CAPTURECHANGED, 0, 0);
    controller.Render();
    EXPECT_NEAR(graph()->GetOffsetHeight(), 210.f, 2.f);
    controller.Resize(1280, 1000, 1.f);
    controller.Update(config, false);
    controller.Render();
    EXPECT_NEAR(graph()->GetOffsetHeight(), 420.f, 2.f);
    if (const char* dir = std::getenv("OMNISTATS_CAPTURE_DIR"); dir && *dir) {
        std::filesystem::create_directories(dir);
        graph()->ScrollIntoView();
        const float clear[4] = {0.0f, 0.0f, 0.0f, 1.0f};
        warp.context->ClearRenderTargetView(warp.target.Get(), clear);
        controller.Render();
        std::string error;
        EXPECT_TRUE(RmlCapture::SaveBoundRenderTargetRegion(warp.context.Get(), 0, 0, 1280, 1000, 0.0f,
                                                            (std::filesystem::path(dir) / "resized-graph.png").wstring(), error))
            << error;
    }
}

TEST_F(RmlUiControllerStateTest, ViewingGraphAccountDoesNotChangeRecordingIdentity) {
    auto state = std::make_shared<UiState>();
    Config::Update([](ConfigData& c) { c.last_primary_id = "Steam|A"; }, false);
    LiveMatchStoreTestAccess::SetLocalPrimaryId(*state->liveMatch, "Steam|A");
    LiveMatchStoreTestAccess::Update(*state->liveMatch, [](MatchState& match) {
        match.mmrOwnerPrimaryId = "Steam|A";
        const float local[] = {1000.0f, 1010.0f};
        const float other[] = {1500.0f, 1510.0f};
        SeedGraphFixtureSeries(match, "Steam|A", "2v2", local);
        SeedGraphFixtureSeries(match, "Steam|B", "2v2", other);
    });
    auto db = std::make_shared<DatabaseManager>();
    ASSERT_TRUE(db->Initialize(":memory:"));
    auto& lifetime = db->LifetimeMmrModel();
    RmlUiController controller(state, db);
    controller.Update(Config::Read());
    const auto graph = Snapshot(controller).sessionGraph;
    EXPECT_EQ(lifetime.ObservedKey(), LifetimeMmrKey({"Steam|A", "2v2"}));
    state->ui.graphAccount = "Steam|B";
    state->ui.showLifetimeGraph = true;
    controller.Update(Config::Read());
    EXPECT_EQ(lifetime.ObservedKey(), LifetimeMmrKey({"Steam|B", "2v2"}));
    EXPECT_EQ(Snapshot(controller).lifetimeMmr.state, database::ReadState::Loading);
    EXPECT_EQ(Config::Read().last_primary_id, "Steam|A");
    EXPECT_EQ(state->liveMatch->GetSnapshot()->myPrimaryId, "Steam|A");
    EXPECT_TRUE(Snapshot(controller).showLifetimeGraph);
    state->ui.showLifetimeGraph = false;
    controller.Update(Config::Read());
    EXPECT_EQ(Snapshot(controller).sessionGraph, graph);
    EXPECT_TRUE(HasGraphTooltip(GraphView(controller), "1510 MMR"));
    EXPECT_FALSE(HasGraphTooltip(GraphView(controller), "1010 MMR"));
    state->ui.graphAccount.clear();
    controller.Update(Config::Read());
    EXPECT_EQ(lifetime.ObservedKey(), LifetimeMmrKey({"Steam|A", "2v2"}));
    EXPECT_TRUE(HasGraphTooltip(GraphView(controller), "1010 MMR"));
}

TEST_F(RmlUiControllerStateTest, DashboardGraphUsesOnlyPlaylistSelectorAndLifetimeShortcut) {
    WarpDevice warp;
    ASSERT_TRUE(warp.Create(1280, 900));
    Config::Update([](ConfigData& c) {
        c.second_monitor_mode = true;
        c.graph_follow_current_playlist = true;
        c.graph_mmr_category = "2v2";
        c.graph_default_lifetime = false;
        c.key_lifetime_graph = VK_F9;
        c.dashboard_layout = DashboardLayout::DefaultLayout();
    },
                   false);
    auto state = std::make_shared<UiState>();
    SeedGraph(*state, "2v2", {1180.0f, 1190.0f}, 1190, "");
    SeedGraph(*state, "1v1", {1010.0f, 1020.0f}, 1020, "");
    RmlUiController controller(state, nullptr);
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1280, 900, 1.0f));
    controller.Update(Config::Read(), true);
    controller.Render();
    const auto select = [&](const char* key) {
        return dynamic_cast<Rml::ElementFormControl*>(DashboardRoot(controller)->QuerySelector(std::string("[data-setting='") + key + "']"));
    };
    EXPECT_EQ(select("graph_account"), nullptr);
    EXPECT_EQ(select("graph_mode"), nullptr);
    EXPECT_EQ(DashboardRoot(controller)->QuerySelector("[data-action='graph-follow']"), nullptr);
    ASSERT_NE(select("graph_playlist"), nullptr);
    auto* graphCard = DashboardRoot(controller)->QuerySelector("[data-widget='mmr-graph']");
    ASSERT_NE(graphCard, nullptr);
    Rml::ElementList controls;
    graphCard->QuerySelectorAll(controls, ".widget-controls");
    ASSERT_EQ(controls.size(), 1u);
    EXPECT_EQ(TextOf(controls.front()->QuerySelector(".label")), "Session (F9)");
    select("graph_playlist")->SetValue("1v1");
    controller.Update(Config::Read(), false);
    controller.Render();
    EXPECT_EQ(state->ui.graphMmrCategory, MmrCategory::OneVOne);
    EXPECT_EQ(Config::Read().graph_mmr_category, "2v2");
    graphCard = DashboardRoot(controller)->QuerySelector("[data-widget='mmr-graph']");
    ASSERT_NE(graphCard, nullptr);
    EXPECT_TRUE(HasDomGraphTooltip(graphCard, "1020 MMR"));
    DispatchGraphHotKey(state, InputManager::HotKeyLifetimeGraph);
    controller.Update(Config::Read(), false);
    controller.Render();
    EXPECT_TRUE(state->ui.showLifetimeGraph);
    EXPECT_FALSE(Config::Read().graph_default_lifetime);
    graphCard = DashboardRoot(controller)->QuerySelector("[data-widget='mmr-graph']");
    ASSERT_NE(graphCard, nullptr);
    EXPECT_EQ(TextOf(graphCard->QuerySelector(".widget-controls .label")), "Lifetime (F9)");
    DispatchGraphHotKey(state, InputManager::HotKeyLifetimeGraph);
    controller.Update(Config::Read(), false);
    EXPECT_FALSE(state->ui.showLifetimeGraph);
    EXPECT_TRUE(Config::Read().graph_follow_current_playlist);
    EXPECT_EQ(Config::Read().graph_mmr_category, "2v2");
}

TEST_F(RmlUiControllerStateTest, LifetimeGraphDistinguishesEstimatedLossFromConfirmedRecovery) {
    auto state = std::make_shared<UiState>();
    LiveMatchStoreTestAccess::SetLocalPrimaryId(*state->liveMatch, "Steam|graph");
    state->ui.showLifetimeGraph = true;
    auto db = std::make_shared<DatabaseManager>();
    ASSERT_TRUE(db->Initialize(":memory:"));
    const int ratings[] = {1236, 1227};
    SeedLifetimeGraph(*db, ratings, {false, true});
    using namespace database::repository;
    MatchSaveSnapshot match;
    match.arenaName = "DFH Stadium";
    match.playlistId = 11;
    match.myTeam = match.winnerTeam = 0;
    match.validResult = true;
    match.myPrimaryId = "Steam|graph";
    match.roster[match.myPrimaryId] = PlayerData{.primaryId = match.myPrimaryId, .name = "Local", .team = 0};
    const auto side = [](int mmr, int count, int64_t at) {
        return RatingSide{RatingSideState::Observed, mmr, RatingEvidence{"Tracker", at, count, "11", at, at}};
    };
    for (int i = 0; i < 3; ++i) {
        match.matchGuid = "native-graph-" + std::to_string(i);
        match.endedAtUnixMs = 1'700'001'000'000LL + i * 60'000;
        match.ratingCapture = MatchRatingCapture{"native-graph", i + 1};
        const auto at = match.endedAtUnixMs;
        match.localRating = MatchRatingAttribution{.ratingKey = "2v2", .segment = "native-graph:" + std::to_string(i), .ordinal = 1, .coverage = i == 0 ? RatingCoverage::Open : RatingCoverage::Covered, .pre = i == 0 ? side(1300, 20, at - 1000) : i == 1 ? side(1299, 21, at - 1000)
                                                                                                                                                                                                                                                             : RatingSide{},
                                                   .post = i == 0 ? RatingSide{RatingSideState::Estimated, 1291} : side(i == 1 ? 1310 : 1330, 21 + i, at)};
        db->SaveMatch(match);
    }
    RmlUiController controller(state, db);
    controller.Update(Config::Read());
    ASSERT_TRUE(WaitForLifetimeGraph(*db));
    controller.Update(Config::Read(), false);
    const auto& graph = GraphView(controller);
    const auto hasPointClass = [&](std::string_view cssClass) {
        return std::any_of(graph.points.begin(), graph.points.end(), [&](const auto& point) {
            return point.css_class == cssClass || point.css_class == std::string(cssClass) + " current";
        });
    };
    EXPECT_TRUE(hasPointClass("graph-point loss estimated"));
    EXPECT_TRUE(hasPointClass("graph-point win"));
    EXPECT_TRUE(HasGraphTooltip(graph, "1227 MMR (-9)"));
    EXPECT_TRUE(HasGraphTooltip(graph, "1227 MMR (-9) \xC2\xB7 Recorded by older versions"));
    EXPECT_TRUE(HasGraphTooltip(graph, "1291 MMR (~-9)"));
    EXPECT_TRUE(HasGraphTooltip(graph, "1310 MMR (+11)"));
    ASSERT_FALSE(graph.points.empty());
    EXPECT_TRUE(graph.points.back().tooltip.ends_with("1330 MMR"));
    EXPECT_FALSE(HasGraphTooltip(graph, "1310 MMR (+19)"));
    EXPECT_FALSE(graph.upgrade_x.empty());
    EXPECT_TRUE(HasGraphTooltip(graph, "estimated MMR"));
    EXPECT_FALSE(HasGraphTooltip(graph, "pending Tracker confirmation"));
    EXPECT_FALSE(hasPointClass("graph-point neutral estimated"));
}
