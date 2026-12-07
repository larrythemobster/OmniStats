#include "../SessionTestState.hpp"
#include "../LiveMatchStoreTestAccess.hpp"
#include "RmlUiControllerStateFixture.hpp"
#include "core/game/RankTiers.hpp"
#include "core/reducer/TelemetryReducer.hpp"
#include "network/telemetry/TelemetryManager.hpp"
#include <algorithm>
#include <regex>
#include <span>

namespace {
    void SeedLifetimeGraph(DatabaseManager& db, std::span<const int> ratings, const std::vector<bool>& estimated = {}) {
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
            match.matchGuid = "lifetime-ui-" + std::to_string(i);
            match.endedAtUnixMs = 1'700'000'000'000LL + static_cast<int64_t>(i) * 60'000;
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
        EXPECT_EQ(state->ui.rankProgressMmrCategory, MmrCategory::OneVOne);
    }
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
    auto state = std::make_shared<UiState>();
    auto telemetry = std::make_shared<TelemetryManager>();
    state->ui.showSessionView = true;
    RmlUiController controller(state, nullptr);
    for (bool lifetime : {false, true}) {
        SCOPED_TRACE(lifetime);
        Config::Update([=](ConfigData& c) { c.graph_default_lifetime = lifetime; }, false);
        state->ui.graphOffset = 10;
        const auto expand = [&] {
            DispatchGraphHotKey(state, InputManager::HotKeyExpand, telemetry);
            controller.Update(Config::Read());
            return RenderSessionView(controller);
        };
        EXPECT_NE(expand().find(lifetime ? "LIFETIME MMR" : "SESSION MMR"), std::string::npos);
        EXPECT_EQ(state->ui.graphOffset, 0);
        EXPECT_TRUE(telemetry->HasMilestone(TelemetryManager::Milestone::MmrGraphView));
        EXPECT_NE(expand().find(lifetime ? "SESSION MMR" : "LIFETIME MMR"), std::string::npos);
        const auto stats = expand();
        EXPECT_EQ(stats.find("SESSION MMR"), std::string::npos);
        EXPECT_EQ(stats.find("LIFETIME MMR"), std::string::npos);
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
    const std::string sessionHtml = RenderGraph(controller);
    EXPECT_EQ(sessionHtml.find("data-action='graph-pan"), std::string::npos);
    EXPECT_EQ(sessionHtml.find("data-action='graph-zoom"), std::string::npos);
    EXPECT_EQ(sessionHtml.find("data-action='graph-mode"), std::string::npos);
    EXPECT_NE(sessionHtml.find("No MMR data for 2v2 this session."), std::string::npos);
    EXPECT_NE(sessionHtml.find("Play a match to start plotting!"), std::string::npos);

    // Lifetime Graph empty state
    state->ui.showLifetimeGraph = true;
    controller.Update(Config::Read());
    const std::string lifetimeHtml = RenderGraph(controller);
    EXPECT_EQ(lifetimeHtml.find("data-action='graph-pan"), std::string::npos);
    EXPECT_EQ(lifetimeHtml.find("data-action='graph-zoom"), std::string::npos);
    EXPECT_EQ(lifetimeHtml.find("data-action='graph-mode"), std::string::npos);
    EXPECT_NE(lifetimeHtml.find("No lifetime MMR history in database yet."), std::string::npos);
    EXPECT_NE(lifetimeHtml.find("Play matches to populate database records!"), std::string::npos);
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
    const std::string html = RenderGraph(controller);

    EXPECT_NE(html.find("26-50 of 50"), std::string::npos);
    EXPECT_NE(html.find("data-action='graph-pan-older'"), std::string::npos);
    EXPECT_NE(html.find("data-action='graph-pan-newer'"), std::string::npos);
    EXPECT_EQ(html.find("data-action='graph-zoom-in'"), std::string::npos);
    EXPECT_EQ(html.find("data-action='graph-zoom-out'"), std::string::npos);
    EXPECT_EQ(html.find("data-action='graph-mode'"), std::string::npos);
    EXPECT_NE(html.find("<mmrgraphlines class='graph-polyline'"), std::string::npos);
    EXPECT_EQ(html.find("graph-axis-label"), std::string::npos);
    EXPECT_NE(html.find("class='graph-point"), std::string::npos);
    const std::string baseline = "<mmrgraphlines class='graph-baseline' dashed='1'";
    const size_t baselinePos = html.find(baseline);
    ASSERT_NE(baselinePos, std::string::npos);
    EXPECT_EQ(html.find(baseline, baselinePos + baseline.size()), std::string::npos);
    EXPECT_EQ(html.find("class='graph-line baseline'"), std::string::npos);
    DispatchGraphHotKey(state, InputManager::HotKeyPanLeft);
    EXPECT_EQ(state->ui.graphOffset, 5);
}

TEST_F(RmlUiControllerStateTest, MmrGraphShowsLabeledDivisionBoundariesPerPlaylist) {
    auto state = std::make_shared<UiState>();
    SeedGraph(*state, "2v2", {1180.0f, 1190.0f, 1200.0f}, 1200, "Champion II Div I");
    RmlUiController controller(state, nullptr);
    controller.Update(Config::Read());

    const auto doubles = RankProgress::Compute(RankTiers::RankThresholdsForPlaylist("2v2"), 1200, "Champion II Div I");
    ASSERT_TRUE(doubles.next);
    std::string html = RenderGraph(controller);
    EXPECT_EQ(html.find("rank-progress"), std::string::npos);
    EXPECT_NE(html.find("graph-rank-line"), std::string::npos);
    EXPECT_NE(html.find("graph-band-label"), std::string::npos);
    EXPECT_NE(html.find("'>" + std::to_string(doubles.next->mmr) + "</div>"), std::string::npos);
    EXPECT_NE(html.find("mmrgraphlines"), std::string::npos);

    // Switching playlists swaps the table.
    SeedGraph(*state, "3v3", {1180.0f, 1190.0f, 1200.0f}, 0, "");
    state->ui.SelectGraphCategory(MmrCategory::ThreeVThree, 0);
    controller.Update(Config::Read());
    const auto standard = RankProgress::Compute(RankTiers::RankThresholdsForPlaylist("3v3"), 1200, "");
    ASSERT_TRUE(standard.next);
    html = RenderGraph(controller);
    EXPECT_NE(html.find(" starts at " + std::to_string(standard.next->mmr) + " MMR"), std::string::npos);
    EXPECT_EQ(html.find("estimate"), std::string::npos);
}

TEST_F(RmlUiControllerStateTest, WideGraphNamesTiersWhenDivisionsAreTooThinToLabel) {
    auto state = std::make_shared<UiState>();
    SeedGraph(*state, "2v2", {452.0f, 514.0f, 523.0f, 567.0f, 619.0f, 665.0f}, 452, "Platinum I Div III");
    RmlUiController controller(state, nullptr);
    controller.Update(Config::Read());

    const std::string html = RenderGraph(controller);
    const std::regex label("class='graph-band-label' data-rank-color='[^']*'>([^<]*)<");
    std::vector<std::string> names;
    for (auto it = std::sregex_iterator(html.begin(), html.end(), label); it != std::sregex_iterator(); ++it)
        names.push_back((*it)[1]);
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
    std::string html = RenderGraph(controller);

    // One game still draws a segment: session start, then the game.
    const size_t polyline = html.find("points='");
    ASSERT_NE(polyline, std::string::npos);
    EXPECT_NE(html.find(';', polyline), std::string::npos);
    EXPECT_NE(html.find("graph-point start"), std::string::npos);
    EXPECT_NE(html.find("Session start \xC2\xB7 1000 MMR"), std::string::npos);
    EXPECT_NE(html.find("Game 1 \xC2\xB7 1009 MMR (+9)"), std::string::npos);
    EXPECT_EQ(html.find("graph-axis-label"), std::string::npos);

    appendGame("b", 1000, -9, 2);
    controller.Update(Config::Read());
    html = RenderGraph(controller);
    EXPECT_NE(html.find("Game 2 \xC2\xB7 1000 MMR (-9)"), std::string::npos);

    // Without a rank table the generic value gridlines come back and no bands are drawn.
    SeedGraph(*state, "casual", {900.0f, 910.0f}, 910, "");
    state->ui.SelectGraphCategory(MmrCategory::Casual, 0);
    controller.Update(Config::Read());
    html = RenderGraph(controller);
    EXPECT_EQ(html.find("graph-band"), std::string::npos);
    EXPECT_NE(html.find("graph-gridline"), std::string::npos);
}

TEST_F(RmlUiControllerStateTest, MmrGraphOmitsRankLinesWithoutATableAndExplainsEmptyHistory) {
    auto state = std::make_shared<UiState>();
    SeedGraph(*state, "casual", {900.0f, 910.0f}, 910, "");
    state->ui.SelectGraphCategory(MmrCategory::Casual, 0);
    RmlUiController controller(state, nullptr);
    controller.Update(Config::Read());
    std::string html = RenderGraph(controller);
    EXPECT_EQ(html.find("graph-rank-line"), std::string::npos);

    SeedGraph(*state, "2v2", {}, 0, "");
    state->ui.SelectGraphCategory(MmrCategory::TwoVTwo, 0);
    controller.Update(Config::Read());
    html = RenderGraph(controller);
    EXPECT_NE(html.find("No MMR data"), std::string::npos);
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
    std::vector<float> ratings;
    for (int i = 0; i < 40; ++i)
        ratings.push_back(800.0f + i * 2.0f);
    SeedGraph(*state, "casual", std::move(ratings), 878, "", 100);
    state->ui.SelectGraphCategory(MmrCategory::Casual, 0);
    RmlUiController controller(state, nullptr);
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1200, 1000, 1.0f));
    controller.Update(Config::Read());
    controller.Render();

    auto* graph = DashboardRoot(controller)->QuerySelector("[data-widget='mmr-graph']");
    ASSERT_NE(graph, nullptr);
    auto* plot = graph->QuerySelector(".graph-wrap");
    ASSERT_NE(plot, nullptr);
    Rml::ElementList points;
    plot->QuerySelectorAll(points, ".graph-point");
    ASSERT_EQ(points.size(), 25u);
    const float firstY = points.front()->GetAbsoluteTop();
    const float lastY = points.back()->GetAbsoluteTop();
    EXPECT_GT(firstY - lastY, plot->GetOffsetHeight() * 0.5f);

    auto* newer = graph->QuerySelector("[data-action='graph-pan-newer']");
    ASSERT_NE(newer, nullptr);
    EXPECT_TRUE(newer->HasAttribute("disabled"));
    Click(controller, newer);
    EXPECT_EQ(state->ui.graphOffset, 0);

    for (int offset : {5, 10, 15}) {
        auto* older = DashboardRoot(controller)->QuerySelector("[data-action='graph-pan-older']");
        ASSERT_NE(older, nullptr);
        EXPECT_FALSE(older->HasAttribute("disabled"));
        Click(controller, older);
        controller.Update(Config::Read());
        controller.Render();
        EXPECT_EQ(state->ui.graphOffset, offset);
    }
    auto* older = DashboardRoot(controller)->QuerySelector("[data-action='graph-pan-older']");
    ASSERT_NE(older, nullptr);
    EXPECT_TRUE(older->HasAttribute("disabled"));
    Click(controller, older);
    EXPECT_EQ(state->ui.graphOffset, 15);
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
        const auto graphRoot = [&]() { return dashboard ? DashboardRoot(controller) : OverlayRoot(controller); };
        ASSERT_NE(graphRoot()->QuerySelector(".graph-wrap"), nullptr);
        EXPECT_NE(graphRoot()->GetInnerRML().find("1210 MMR"), std::string::npos);
        EXPECT_EQ(graphRoot()->GetInnerRML().find("1510 MMR"), std::string::npos);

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
        EXPECT_NE(graphRoot()->GetInnerRML().find("1510 MMR"), std::string::npos);
        EXPECT_EQ(graphRoot()->GetInnerRML().find("1210 MMR"), std::string::npos);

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
        EXPECT_TRUE(Config::Read().graph_default_lifetime);
        EXPECT_NE(graphRoot()->GetInnerRML().find("1210 MMR"), std::string::npos);
        EXPECT_EQ(graphRoot()->GetInnerRML().find("1510 MMR"), std::string::npos);

        toggle = SettingsRoot(controller)->QuerySelector("[data-setting='graph_default_lifetime']");
        ASSERT_NE(toggle, nullptr);
        parameters["checked"] = false;
        toggle->DispatchEvent("change", parameters);
        controller.Update(Config::Read());
        EXPECT_FALSE(Config::Read().graph_default_lifetime);
        EXPECT_NE(graphRoot()->GetInnerRML().find("1210 MMR"), std::string::npos);
        EXPECT_EQ(graphRoot()->GetInnerRML().find("1510 MMR"), std::string::npos);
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
                          RenderGraph(controller) + "</div>"
                                                    "<div id='rank-graph-wide' class='card' style='position:absolute;left:460dp;top:20dp;width:580dp;padding:12dp'>"
                                                    "<div class='card-title'>MMR Graph</div>" +
                          RenderGraph(controller) + "</div>");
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
            Rml::ElementList labels, points;
            plot->QuerySelectorAll(labels, ".graph-band-label");
            plot->QuerySelectorAll(points, ".graph-point");
            ASSERT_FALSE(labels.empty());
            ASSERT_FALSE(points.empty());
            for (auto* label : labels) {
                auto* band = label->GetParentNode();
                EXPECT_GE(label->GetAbsoluteTop(), band->GetAbsoluteTop() - 1.0f);
                EXPECT_NEAR(label->GetAbsoluteTop() + label->GetOffsetHeight(),
                            band->GetAbsoluteTop() + band->GetOffsetHeight() - 2.0f, 2.0f);
            }
            EXPECT_LT(points.front()->GetAbsoluteLeft() - area->GetAbsoluteLeft(), area->GetOffsetWidth() * 0.08f);
            EXPECT_GT(points.back()->GetAbsoluteLeft() - area->GetAbsoluteLeft(), area->GetOffsetWidth() * 0.9f);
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
            EXPECT_NEAR(plot->GetAbsoluteTop() + plot->GetOffsetHeight() -
                            (area->GetAbsoluteTop() + area->GetOffsetHeight()),
                        1.0f, 1.0f);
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
            EXPECT_EQ(plot->QuerySelector(".graph-axis-label"), nullptr);
        }
        if (const char* dir = std::getenv("OMNISTATS_CAPTURE_DIR"); dir && *dir) {
            std::filesystem::create_directories(dir);
            std::string error;
            EXPECT_TRUE(RmlCapture::SaveBoundRenderTargetRegion(warp.context.Get(), 0, 0, 1100, 325, 0.0f,
                                                                (std::filesystem::path(dir) / ("rank-graph-" + name + ".png")).wstring(), error))
                << error;
        }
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
    EXPECT_NE(graph()->GetInnerRML().find("1210 MMR"), std::string::npos);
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
    EXPECT_NE(RenderGraph(controller).find("1510 MMR"), std::string::npos);
    EXPECT_EQ(RenderGraph(controller).find("1010 MMR"), std::string::npos);
    state->ui.graphAccount.clear();
    controller.Update(Config::Read());
    EXPECT_EQ(lifetime.ObservedKey(), LifetimeMmrKey({"Steam|A", "2v2"}));
    EXPECT_NE(RenderGraph(controller).find("1010 MMR"), std::string::npos);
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
    EXPECT_EQ(controls.size(), 1u);
    EXPECT_NE(graphCard->GetInnerRML().find("Session (F9)"), std::string::npos);
    select("graph_playlist")->SetValue("1v1");
    controller.Update(Config::Read(), false);
    controller.Render();
    EXPECT_EQ(state->ui.graphMmrCategory, MmrCategory::OneVOne);
    EXPECT_EQ(Config::Read().graph_mmr_category, "2v2");
    EXPECT_NE(RenderGraph(controller).find("1020 MMR"), std::string::npos);
    DispatchGraphHotKey(state, InputManager::HotKeyLifetimeGraph);
    controller.Update(Config::Read(), false);
    EXPECT_TRUE(state->ui.showLifetimeGraph);
    EXPECT_FALSE(Config::Read().graph_default_lifetime);
    graphCard = DashboardRoot(controller)->QuerySelector("[data-widget='mmr-graph']");
    ASSERT_NE(graphCard, nullptr);
    EXPECT_NE(graphCard->GetInnerRML().find("Lifetime (F9)"), std::string::npos);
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
    const auto html = RenderGraph(controller);
    EXPECT_NE(html.find("class='graph-point loss estimated'"), std::string::npos);
    EXPECT_NE(html.find("class='graph-point win'"), std::string::npos);
    EXPECT_NE(html.find("1227 MMR (-9)"), std::string::npos);
    EXPECT_NE(html.find("1227 MMR (-9) \xC2\xB7 Recorded by older versions"), std::string::npos);
    EXPECT_NE(html.find("1291 MMR (~-9)"), std::string::npos);
    EXPECT_NE(html.find("1310 MMR (+11)"), std::string::npos);
    EXPECT_NE(html.find("1330 MMR</span>"), std::string::npos);
    EXPECT_EQ(html.find("1310 MMR (+19)"), std::string::npos);
    const auto divider = html.find("class='graph-upgrade-divider'");
    ASSERT_NE(divider, std::string::npos);
    EXPECT_EQ(html.find("class='graph-upgrade-divider'", divider + 1), std::string::npos);
    EXPECT_NE(html.find("estimated MMR"), std::string::npos);
    EXPECT_EQ(html.find("pending Tracker confirmation"), std::string::npos);
    EXPECT_EQ(html.find("class='graph-point neutral estimated'"), std::string::npos);
}
