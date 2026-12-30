#include "RmlUiControllerStateFixture.hpp"
#include "../LiveMatchStoreTestAccess.hpp"
#include "core/reducer/TelemetryReducer.hpp"
#include "core/effects/EffectRouter.hpp"
#include <RmlUi/Core/DataModelHandle.h>
#include <RmlUi/Core/ElementText.h>

namespace {
    struct ProbeMode {
        Rml::String label;
    };

    constexpr const char* kBindingProbeRml =
        "<span id='binding-probe'>"
        "<span id='binding-probe-if' data-if='probe_visible'>Visible</span>"
        "<span data-for='mode : probe_modes'><span class='binding-probe-row'>{{mode.label}}</span></span>"
        "</span>";

    ConfigData HistoryWidgetsConfig() {
        auto config = Config::Read();
        config.second_monitor_mode = true;
        config.dashboard_layout = DashboardLayout::DefaultLayout();
        config.show_previous_games_summary = true;
        config.show_streaks_stats = true;
        config.show_longest_loss_streak = true;
        return config;
    }

    std::string DirectText(Rml::Element* element) {
        if (element) {
            if (auto* text = dynamic_cast<Rml::ElementText*>(element->GetFirstChild())) return text->GetText();
        }
        return {};
    }

    Rml::Element* FindLabeledRow(Rml::Element* root, const char* rowSelector, const char* labelSelector, std::string_view label) {
        Rml::ElementList rows;
        root->QuerySelectorAll(rows, rowSelector);
        for (auto* row : rows)
            if (DirectText(row->QuerySelector(labelSelector)) == label) return row;
        return nullptr;
    }

    MatchSaveSnapshot SavedWidgetMatch(bool win) {
        MatchSaveSnapshot match;
        match.arenaName = "DFH Stadium";
        match.playlistId = 11;
        match.matchGuid = "saved-widget-match";
        match.endedAtUnixMs = 1'700'100'000'000LL;
        match.myPrimaryId = "Steam|A";
        match.myTeam = 0;
        match.winnerTeam = win ? 0 : 1;
        match.validResult = true;
        match.score[0] = win ? 3 : 1;
        match.score[1] = win ? 1 : 3;
        match.roster[match.myPrimaryId] = PlayerData{.primaryId = match.myPrimaryId, .name = "Player", .team = 0, .mmr = 1200};
        return match;
    }
}

TEST_F(RmlUiControllerStateTest, PreviousGamesKeepsSessionRecordWhileHistoryIsLoadingOrEmpty) {
    WarpDevice warp;
    if (!warp.Create(1200, 900)) GTEST_SKIP() << "WARP not available.";
    auto config = HistoryWidgetsConfig();
    config.second_monitor_mode = false;
    config.overlay_layout = OverlayLayout::DefaultOverlayLayout();
    auto state = std::make_shared<UiState>();
    LiveMatchStoreTestAccess::Update(*state->liveMatch, [](MatchState& ms) {
        ms.sessionTotals.wins = 3;
        ms.sessionTotals.losses = 2;
    });

    auto db = std::make_shared<DatabaseManager>();
    ASSERT_TRUE(db->Initialize(":memory:"));
    RmlUiController controller(state, db);
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1200, 900, 1.0f));
    LiveMatchStoreTestAccess::SetLocalPrimaryId(*state->liveMatch, "Steam|A");
    state->SetOverlayVisible(true);
    controller.Update(config);
    RmlContext(controller)->Update();
    auto* widget = OverlayRoot(controller)->QuerySelector("[data-live-widget='previous-games']");
    ASSERT_NE(widget, nullptr);
    EXPECT_EQ(DirectText(widget->QuerySelector(".previous-games-header .card-title")), "Previous Games");
    EXPECT_EQ(DirectText(widget->QuerySelector(".muted")), "Loading saved match history...");
    EXPECT_TRUE(DirectText(widget->QuerySelector(".previous-games-footer > div")).starts_with("Current session:"));
    EXPECT_EQ(DirectText(widget->QuerySelector(".previous-games-footer .win > span")), "3");
    EXPECT_EQ(DirectText(widget->QuerySelector(".previous-games-footer .loss > span")), "2");

    ASSERT_TRUE(WaitForTestCondition([&] { return db->RecentMatchesModel().Read().state == database::ReadState::Ready; }));
    controller.Update(config, false);
    RmlContext(controller)->Update();
    widget = OverlayRoot(controller)->QuerySelector("[data-live-widget='previous-games']");
    ASSERT_NE(widget, nullptr);
    EXPECT_EQ(DirectText(widget->QuerySelector(".muted")), "No saved games in local history.");
    EXPECT_EQ(DirectText(widget->QuerySelector(".previous-games-footer .win > span")), "3");
    EXPECT_EQ(DirectText(widget->QuerySelector(".previous-games-footer .loss > span")), "2");
}

TEST_F(RmlUiControllerStateTest, PreviousGamesReplacesTheMatchingPendingCardWithTheSavedRating) {
    WarpDevice warp;
    if (!warp.Create(1200, 900)) GTEST_SKIP() << "WARP not available.";
    using namespace database::repository;
    auto state = std::make_shared<UiState>();
    auto db = std::make_shared<DatabaseManager>();
    ASSERT_TRUE(db->Initialize(":memory:"));
    LiveMatchStoreTestAccess::SetLocalPrimaryId(*state->liveMatch, "Steam|A");
    MatchSaveSnapshot match;
    match.arenaName = "DFH Stadium";
    match.playlistId = 11;
    match.matchGuid = "pending-card";
    match.myPrimaryId = "Steam|A";
    match.myTeam = 0;
    match.winnerTeam = 1;
    match.validResult = true;
    match.resultPending = true;
    match.score[0] = match.score[1] = 1;
    match.endedAtUnixMs = 2'000;
    match.ratingCapture = MatchRatingCapture{"pending-generation", 1};
    const auto side = [](int mmr, int count, int64_t at) {
        return RatingSide{RatingSideState::Observed, mmr, RatingEvidence{"Tracker", at, count, "11", at, at}};
    };
    match.localRating = MatchRatingAttribution{.ratingKey = "2v2", .segment = "pending-generation:1", .ordinal = 1, .coverage = RatingCoverage::Open, .pendingOutcomeJson = R"({"v":1,"disappeared":false})", .pre = side(1200, 20, 1000)};
    match.roster[match.myPrimaryId] = PlayerData{.primaryId = match.myPrimaryId, .name = "A", .team = 0, .mmr = 1200};
    SideEffects pending;
    pending.provisionalSaveSnapshot = match;
    db->AcceptHistoryEffects(HistoryOverlayInputFromEffects(pending));
    auto other = match;
    other.matchGuid = "other-card";
    other.myPrimaryId = "Steam|B";
    pending.provisionalSaveSnapshot = other;
    db->AcceptHistoryEffects(HistoryOverlayInputFromEffects(pending));
    auto config = HistoryWidgetsConfig();
    config.previous_games_limit = 2;
    RmlUiController controller(state, db);
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1200, 900, 1.0f));
    controller.Update(config);
    auto& recent = db->RecentMatchesModel();
    EXPECT_EQ(recent.ObservedKey(), RecentMatchesKey({"Steam|A", 2 * kPreviousGamesMaxLimit}));
    auto* context = RmlContext(controller);
    const auto widget = [&] { return DashboardRoot(controller)->QuerySelector("[data-live-widget='previous-games']"); };
    context->Update();
    ASSERT_NE(widget(), nullptr);
    auto* pendingCard = widget()->QuerySelector(".match-pending");
    ASSERT_NE(pendingCard, nullptr);
    EXPECT_EQ(DirectText(pendingCard->QuerySelector(".match-mmr")), "–");
    EXPECT_EQ(DirectText(pendingCard->QuerySelector(".match-score")), "Pending");
    EXPECT_EQ(DirectText(pendingCard->QuerySelector(".match-review-line .grow")), "Last score 1-1");
    EXPECT_EQ(pendingCard->GetAttribute<Rml::String>("data-match-guid", ""), "pending-card");
    EXPECT_EQ(pendingCard->GetAttribute<Rml::String>("data-action", ""), "history-open");
    EXPECT_TRUE(pendingCard->GetAttribute<Rml::String>("data-match-id", "").empty());
    EXPECT_EQ(widget()->QuerySelector(".match-loss"), nullptr);
    EXPECT_EQ(widget()->QuerySelector(".match-win"), nullptr);
    EXPECT_EQ(widget()->QuerySelector("[data-match-guid='other-card']"), nullptr);
    ASSERT_EQ(Snapshot(controller).recentSavedMatches.size(), 1u);
    auto* review = pendingCard->QuerySelector(".match-review-action");
    ASSERT_NE(review, nullptr);
    Click(controller, review);
    ASSERT_TRUE(IsHistoryVisible(controller));
    ASSERT_TRUE(HistoryModel(controller).IsDetailOpen());
    db->SaveMatch(match);
    ASSERT_TRUE(WaitForTestCondition([&] {
        controller.Update(config, false);
        return static_cast<bool>(HistoryModel(controller).Detail());
    }));
    const auto& detail = *HistoryModel(controller).Detail();
    EXPECT_EQ(detail.matchGuid, "pending-card");
    EXPECT_EQ(detail.accountPrimaryId, "Steam|A");
    EXPECT_TRUE(detail.pending);
    EXPECT_TRUE(HistoryModel(controller).CanSetResult());
    Click(controller, HistoryDocument(controller)->QuerySelector("[data-action='history-close']"));
    ASSERT_TRUE(WaitForTestCondition([&] { return recent.Read().state == database::ReadState::Ready; }));
    controller.Update(config, false);
    ASSERT_EQ(Snapshot(controller).recentSavedMatches.size(), 1u);
    EXPECT_TRUE(Snapshot(controller).recentSavedMatches.front().pendingTrackerConfirmation);
    EXPECT_GT(Snapshot(controller).recentSavedMatches.front().matchId, 0);

    auto accepted = *match.localRating;
    accepted.coverage = RatingCoverage::Covered;
    accepted.post = side(1209, 21, 2000);
    SideEffects confirm;
    confirm.ratingSpans.push_back({MatchRatingWrite{*match.ratingCapture, match.matchGuid, match.myPrimaryId, accepted, true}});
    db->AcceptHistoryEffects(HistoryOverlayInputFromEffects(confirm));
    controller.Update(config, false);
    context->Update();
    ASSERT_NE(widget(), nullptr);
    EXPECT_EQ(widget()->QuerySelector(".match-pending"), nullptr);
    auto* winCard = widget()->QuerySelector(".match-win");
    ASSERT_NE(winCard, nullptr);
    EXPECT_EQ(DirectText(winCard->QuerySelector(".match-mmr")), "1209 (+9)");
    EXPECT_EQ(DirectText(winCard->QuerySelector(".match-score")), "Win");
    EXPECT_EQ(winCard->GetAttribute<Rml::String>("data-action", ""), "history-open");
    EXPECT_FALSE(winCard->GetAttribute<Rml::String>("data-match-id", "").empty());
    ASSERT_EQ(Snapshot(controller).recentSavedMatches.size(), 1u);
    EXPECT_TRUE(Snapshot(controller).recentSavedMatches.front().win);
    ASSERT_TRUE(db->ApplyRatingSpan(confirm.ratingSpans.front()));
    ASSERT_TRUE(WaitForTestCondition([&] { return recent.Read().state == database::ReadState::Ready; }));
    controller.Update(config, false);
    ASSERT_EQ(Snapshot(controller).recentSavedMatches.size(), 1u);
    EXPECT_EQ(Snapshot(controller).recentSavedMatches.front().mmr, 1209);
    EXPECT_FALSE(Snapshot(controller).recentSavedMatches.front().pendingTrackerConfirmation);
    EXPECT_GT(Snapshot(controller).recentSavedMatches.front().matchId, 0);

    LiveMatchStoreTestAccess::SetLocalPrimaryId(*state->liveMatch, "Steam|B");
    controller.Update(config, false);
    context->Update();
    ASSERT_NE(widget(), nullptr);
    EXPECT_EQ(widget()->QuerySelector("[data-match-guid='pending-card']"), nullptr);
    EXPECT_EQ(widget()->QuerySelector("[data-match-guid='other-card']"), nullptr);
    LiveMatchStoreTestAccess::SetLocalPrimaryId(*state->liveMatch, "Steam|A");
    controller.Update(config, false);
    context->Update();
    ASSERT_NE(widget(), nullptr);
    EXPECT_EQ(DirectText(widget()->QuerySelector(".muted")), "Loading saved match history...");
}

TEST_F(RmlUiControllerStateTest, PreviousGamesDoesNotInventScoresForMissingObservations) {
    WarpDevice warp;
    if (!warp.Create(1200, 900)) GTEST_SKIP() << "WARP not available.";
    RmlUiController controller(std::make_shared<UiState>(), nullptr);
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1200, 900, 1.0f));
    controller.Update(HistoryWidgetsConfig());
    RmlRenderSnapshot snap;
    snap.recentMatchesRevision = 1;
    snap.recentSavedMatchesLoaded = true;
    snap.recentSavedMatches = {
        {.matchId = 7, .mmr = 1200, .win = true, .pendingTrackerConfirmation = true, .mmrDelta = 8, .hasScore = false},
        {.matchId = 6, .ourScore = 3, .win = true, .hasScore = false},
    };
    RefreshPreviousGamesBinding(controller, snap);
    auto* row = DashboardRoot(controller)->QuerySelector(".match-pending");
    ASSERT_NE(row, nullptr);
    EXPECT_EQ(row->GetAttribute<Rml::String>("data-match-id", ""), "7");
    EXPECT_EQ(DirectText(row->QuerySelector(".match-review-line .grow")), "No score recorded");
    EXPECT_EQ(DirectText(row->QuerySelector(".match-mmr")), "–");
    EXPECT_EQ(DirectText(DashboardRoot(controller)->QuerySelector(".match-win .match-score")), "Win");
}

TEST_F(RmlUiControllerStateTest, RecentCardsUseMatchOwnedDeltas) {
    WarpDevice warp;
    if (!warp.Create(1200, 900)) GTEST_SKIP() << "WARP not available.";
    RmlUiController controller(std::make_shared<UiState>(), nullptr);
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1200, 900, 1.0f));
    controller.Update(HistoryWidgetsConfig());
    RmlRenderSnapshot snap;
    snap.recentMatchesRevision = 1;
    snap.recentSavedMatchesLoaded = true;
    snap.recentSavedMatches = {
        {.mmr = 1230, .mmrStatus = HistoryRatingStatus::Observed, .mmrDelta = 10, .mmrDeltaStatus = HistoryRatingStatus::Observed},
        {.mmr = 1239, .mmrEstimated = true, .mmrStatus = HistoryRatingStatus::Estimated, .mmrDelta = 9, .mmrDeltaStatus = HistoryRatingStatus::Estimated},
        {.mmr = 1300, .mmrStatus = HistoryRatingStatus::Observed},
        {.mmr = 1190, .mmrStatus = HistoryRatingStatus::Legacy, .mmrDelta = -10, .mmrDeltaStatus = HistoryRatingStatus::Legacy},
        {.mmr = 1300, .mmrStatus = HistoryRatingStatus::Observed, .mmrDelta = 0, .mmrDeltaStatus = HistoryRatingStatus::Observed},
        {.mmr = 1281, .mmrStatus = HistoryRatingStatus::Observed, .mmrDelta = 10, .mmrDeltaStatus = HistoryRatingStatus::Estimated},
        {},
    };
    RefreshPreviousGamesBinding(controller, snap);
    auto* widget = DashboardRoot(controller)->QuerySelector("[data-live-widget='previous-games']");
    ASSERT_NE(widget, nullptr);
    Rml::ElementList ratings;
    widget->QuerySelectorAll(ratings, ".match-data .match-mmr");
    ASSERT_EQ(ratings.size(), 7u);
    EXPECT_EQ(DirectText(widget->GetParentNode()->QuerySelector(".dashboard-widget-title .label")), "last 7 games");
    EXPECT_EQ(DirectText(ratings[0]), "1230 (+10)");
    EXPECT_EQ(DirectText(ratings[1]), "~1239 (+9)");
    EXPECT_EQ(DirectText(ratings[2]), "1300");
    EXPECT_EQ(DirectText(ratings[3]), "1190 (-10)");
    EXPECT_TRUE(ratings[3]->IsClassSet("tooltip-host"));
    EXPECT_EQ(DirectText(ratings[3]->QuerySelector(".tooltip-bubble")), "Recorded by older versions");
    EXPECT_EQ(DirectText(ratings[4]), "1300 (+0)");
    EXPECT_EQ(DirectText(ratings[5]), "1281 (~+10)");
    EXPECT_EQ(DirectText(ratings[6]), "–");
}

TEST_F(RmlUiControllerStateTest, PreviousGamesShowsNewSavedMatchWithoutReplacingTheWidget) {
    WarpDevice warp;
    if (!warp.Create(1200, 900)) GTEST_SKIP() << "WARP not available.";
    auto state = std::make_shared<UiState>();
    auto db = std::make_shared<DatabaseManager>();
    ASSERT_TRUE(db->Initialize(":memory:"));
    LiveMatchStoreTestAccess::SetLocalPrimaryId(*state->liveMatch, "Steam|A");
    auto config = HistoryWidgetsConfig();
    config.previous_games_limit = 10;
    RmlUiController controller(state, db);
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1200, 900, 1.0f));
    controller.Update(config);
    auto& recent = db->RecentMatchesModel();
    ASSERT_TRUE(WaitForTestCondition([&] { return recent.Read().state == database::ReadState::Ready; }));
    controller.Update(config, false);
    auto* context = RmlContext(controller);
    context->Update();
    const auto widget = [&] { return DashboardRoot(controller)->QuerySelector("[data-live-widget='previous-games']"); };
    auto* before = widget();
    ASSERT_NE(before, nullptr);
    const auto title = [&] { return before->GetParentNode()->QuerySelector(".dashboard-widget-title"); };
    auto* header = title();
    ASSERT_NE(header, nullptr);
    EXPECT_EQ(before->QuerySelector(".previous-games-header"), nullptr);
    EXPECT_NE(header->QuerySelector(".previous-games-view-all[data-action='history-open']"), nullptr);
    auto* limit = header->QuerySelector(".label");
    ASSERT_NE(limit, nullptr);
    EXPECT_FALSE(limit->IsVisible());
    EXPECT_EQ(before->QuerySelector(".match-data"), nullptr);
    EXPECT_EQ(DirectText(before->QuerySelector(".muted")), "No saved games in local history.");

    const auto match = SavedWidgetMatch(true);
    db->SaveMatch(match);
    ASSERT_TRUE(WaitForTestCondition([&] {
        const auto read = recent.Read();
        return read.state == database::ReadState::Ready && read.value && !read.value->empty();
    }));
    controller.Update(config, false);
    context->Update();
    ASSERT_EQ(widget(), before);
    EXPECT_EQ(title(), header);
    EXPECT_TRUE(limit->IsVisible());
    auto* card = before->QuerySelector(".match-data[data-match-guid='saved-widget-match']");
    ASSERT_NE(card, nullptr);
    EXPECT_EQ(DirectText(card->QuerySelector(".match-score")), "W 3-1");
    EXPECT_TRUE(card->IsClassSet("match-win"));

    config.previous_games_limit = 20;
    controller.Update(config);
    context->Update();
    ASSERT_EQ(widget(), before);
    ASSERT_EQ(title(), header);
    EXPECT_EQ(DirectText(header->QuerySelector(".label")), "last game");
}

TEST_F(RmlUiControllerStateTest, PreviousGamesFillsTheDashboardColumn) {
    WarpDevice warp;
    if (!warp.Create(1200, 1500)) GTEST_SKIP() << "WARP not available.";
    auto state = std::make_shared<UiState>();
    auto db = std::make_shared<DatabaseManager>();
    ASSERT_TRUE(db->Initialize(":memory:"));
    LiveMatchStoreTestAccess::SetLocalPrimaryId(*state->liveMatch, "Steam|A");
    for (int i = 0; i < 60; ++i) {
        auto match = SavedWidgetMatch(true);
        match.matchGuid = "fill-" + std::to_string(i);
        match.endedAtUnixMs += i * 600'000LL;
        db->SaveMatch(match);
    }
    auto config = HistoryWidgetsConfig();
    config.previous_games_limit = 10;
    RmlUiController controller(state, db);
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1200, 1500, 1.0f));
    controller.Update(config);
    const auto rows = [&] {
        controller.Update(config, false);
        controller.Render();
        Rml::ElementList found;
        DashboardRoot(controller)->QuerySelectorAll(found, "[data-live-widget='previous-games'] .match-data");
        return found;
    };
    ASSERT_TRUE(WaitForTestCondition([&] { return rows().size() > 10; }));
    const auto tall = rows();
    EXPECT_EQ(rows().size(), tall.size()) << "the row count must settle";
    auto* content = DashboardRoot(controller)->QuerySelector(".dashboard-content");
    auto* column = tall.front()->Closest(".dashboard-column");
    EXPECT_LE(content->GetScrollHeight(), content->GetClientHeight() + 1.f);
    const float left = content->GetAbsoluteTop() + content->GetClientHeight() - column->GetAbsoluteTop() - column->GetOffsetHeight();
    if (tall.size() < static_cast<size_t>(kPreviousGamesMaxLimit)) {
        EXPECT_LT(left, 2 * tall.front()->GetOffsetHeight());
    }
    controller.Resize(1200, 420, 1.0f);
    column = rows().front()->Closest(".dashboard-column");
    auto* other = column->GetNextSibling();
    ASSERT_NE(other, nullptr);
    EXPECT_LE(column->GetOffsetHeight(), other->GetOffsetHeight() + 1.f) << "extra rows must not add scrolling";
    controller.Resize(700, 1500, 1.0f);
    EXPECT_EQ(rows().size(), 10u) << "stacked columns have no gap to fill";
}

TEST_F(RmlUiControllerStateTest, StreaksStatsShowsChangedAccountStatsWithoutReplacingTheWidget) {
    WarpDevice warp;
    if (!warp.Create(1200, 900)) GTEST_SKIP() << "WARP not available.";
    auto state = std::make_shared<UiState>();
    auto db = std::make_shared<DatabaseManager>();
    ASSERT_TRUE(db->Initialize(":memory:"));
    LiveMatchStoreTestAccess::SetLocalPrimaryId(*state->liveMatch, "Steam|A");
    auto config = HistoryWidgetsConfig();
    RmlUiController controller(state, db);
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1200, 900, 1.0f));
    controller.Update(config);
    auto& stats = db->AccountStatsModel();
    ASSERT_TRUE(WaitForTestCondition([&] { return stats.Read().state == database::ReadState::Ready; }));
    controller.Update(config, false);
    auto* context = RmlContext(controller);
    context->Update();
    const auto widget = [&] { return DashboardRoot(controller)->QuerySelector("[data-live-widget='streaks']"); };
    auto* before = widget();
    ASSERT_NE(before, nullptr);
    auto* list = before->QuerySelector(".metric-list");
    ASSERT_NE(list, nullptr);
    auto* current = list->QuerySelector(".metric-value");
    ASSERT_NE(current, nullptr);
    EXPECT_EQ(DirectText(current), "0");

    db->SaveMatch(SavedWidgetMatch(false));
    ASSERT_TRUE(WaitForTestCondition([&] {
        const auto read = stats.Read();
        return read.state == database::ReadState::Ready && read.value && read.value->currentLosses == 1;
    }));
    controller.Update(config, false);
    context->Update();
    ASSERT_EQ(widget(), before);
    ASSERT_EQ(before->QuerySelector(".metric-list"), list);
    ASSERT_EQ(list->QuerySelector(".metric-value"), current);
    EXPECT_EQ(DirectText(current), "-1");
    EXPECT_TRUE(current->IsClassSet("loss"));
    Rml::ElementList rows;
    list->QuerySelectorAll(rows, ".metric-row");
    ASSERT_EQ(rows.size(), 3u);
    EXPECT_EQ(DirectText(rows[2]->QuerySelector(".metric-label")), "Longest loss");
    EXPECT_EQ(DirectText(rows[2]->QuerySelector(".metric-value")), "1");

    config.show_longest_loss_streak = false;
    controller.Update(config);
    context->Update();
    ASSERT_EQ(widget(), before);
    ASSERT_EQ(before->QuerySelector(".metric-list"), list);
    rows.clear();
    list->QuerySelectorAll(rows, ".metric-row");
    EXPECT_EQ(rows.size(), 2u);
}

TEST_F(RmlUiControllerStateTest, CompactSessionKeepsLegacySignedZeroMmrChange) {
    auto state = std::make_shared<UiState>();
    ConfigData config = Config::Read();
    config.show_session_mmr_change = true;
    LiveMatchStoreTestAccess::Update(*state->liveMatch, [](MatchState& ms) {
        ms.sessionTotals.totalMmrChange = 0.0f;
    });

    RmlUiController controller(state, nullptr);
    controller.Update(config);
    const LiveValues live = ComputeLiveValues(*Snapshot(controller).live, config);
    EXPECT_EQ(live.session_mmr, "+0");
    EXPECT_EQ(live.session_mmr_tone, 0);
    EXPECT_NE(RenderCompactSession(controller).find("{{session_mmr}}"), std::string::npos);
}

TEST_F(RmlUiControllerStateTest, CompactSessionUsesFinalizedDemoTotalsOnly) {
    auto state = std::make_shared<UiState>();
    LiveMatchStoreTestAccess::Update(*state->liveMatch, [](MatchState& ms) {
        ms.sessionTotals.demos = 3;
        ms.currentMatch.demosSelf = 2;
        ms.matchFinalized = false;
    });

    ConfigData config = Config::Read();
    config.show_session_demos = true;
    RmlUiController controller(state, nullptr);
    controller.Update(config);

    const LiveValues live = ComputeLiveValues(*Snapshot(controller).live, config);
    EXPECT_EQ(live.session_demos, "3");
    EXPECT_EQ(live.demo_session_count, "5-0");
}

TEST_F(RmlUiControllerStateTest, TelemetryUpdatesBoundTextWithoutRebuildingWidgets) {
    Microsoft::WRL::ComPtr<ID3D11Device> device;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> context;
    D3D_FEATURE_LEVEL featureLevel;
    if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION,
                                 &device, &featureLevel, &context))) {
        GTEST_SKIP() << "WARP not available.";
    }
    Config::Update([](ConfigData& c) {
        c.second_monitor_mode = true;
        c.show_demo_tracker_overlay = true;
        c.dashboard_layout = DashboardLayout::DefaultLayout();
        for (auto& widget : c.dashboard_layout.widgets)
            if (widget.id == DashboardLayout::WidgetId::DemoTracker) widget.zone = DashboardLayout::Zone::Right;
    },
                   true);
    auto state = std::make_shared<UiState>();
    LiveMatchStoreTestAccess::Update(*state->liveMatch, [](MatchState& ms) {
        ms.currentMatch.demosSelf = 2;
        ms.currentMatch.demoedSelf = 1;
    });
    RmlUiController controller(state, nullptr);
    ASSERT_TRUE(controller.Initialize(nullptr, device.Get(), context.Get(), 1200, 900, 1.0f));
    controller.Update(Config::Read(), false);
    controller.Render();

    const auto kdElement = [&]() -> Rml::Element* {
        Rml::ElementList elements;
        Document(controller)->QuerySelectorAll(elements, "[data-widget='demos'] .demo-kd");
        return elements.empty() ? nullptr : elements.front();
    };
    Rml::Element* before = kdElement();
    ASSERT_NE(before, nullptr);
    EXPECT_EQ(before->GetInnerRML(), "2.00");
    EXPECT_TRUE(before->IsClassSet("win"));

    LiveMatchStoreTestAccess::Update(*state->liveMatch, [](MatchState& ms) {
        ms.currentMatch.demoedSelf = 4;
    });
    controller.Update(Config::Read(), false);
    controller.Render();

    EXPECT_EQ(kdElement(), before);
    EXPECT_EQ(before->GetInnerRML(), "0.50");
    EXPECT_TRUE(before->IsClassSet("loss"));
    EXPECT_FALSE(before->IsClassSet("win"));
}

TEST_F(RmlUiControllerStateTest, RefreshedDashboardWidgetBindsInsertedConditionalAndLoop) {
    WarpDevice warp;
    if (!warp.Create(1200, 900)) GTEST_SKIP() << "WARP not available.";

    std::vector<ProbeMode> modes{{"2v2"}};
    bool visible = true;
    auto state = std::make_shared<UiState>();
    auto config = Config::Read();
    config.second_monitor_mode = true;
    config.second_monitor_show_roster = true;
    config.dashboard_layout = DashboardLayout::DefaultLayout();
    RmlUiController controller(state, nullptr);
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1200, 900, 1.0f));
    controller.Update(config);
    auto* context = RmlContext(controller);
    auto model = context->GetDataModel("live");
    ASSERT_TRUE(static_cast<bool>(model));
    auto mode = model.RegisterStruct<ProbeMode>();
    ASSERT_TRUE(static_cast<bool>(mode));
    ASSERT_TRUE(mode.RegisterMember("label", &ProbeMode::label));
    ASSERT_TRUE(model.RegisterArray<std::vector<ProbeMode>>());
    ASSERT_TRUE(model.Bind("probe_modes", &modes));
    ASSERT_TRUE(model.Bind("probe_visible", &visible));
    auto handle = model.GetModelHandle();
    const auto roster = [&] { return DashboardRoot(controller)->QuerySelector("[data-live-widget='live-roster']"); };
    const auto probe = [&] { return roster()->QuerySelector("#binding-probe"); };
    const auto rows = [&] {
        Rml::ElementList elements;
        roster()->QuerySelectorAll(elements, ".binding-probe-row");
        std::vector<std::string> values;
        for (auto* element : elements)
            values.push_back(element->GetInnerRML());
        return values;
    };

    auto* wrapper = roster();
    ASSERT_NE(wrapper, nullptr);
    ASSERT_EQ(probe(), nullptr);
    SetWidgetRml(controller, wrapper, kBindingProbeRml);
    context->Update();
    ASSERT_EQ(roster(), wrapper);
    auto* inserted = probe();
    ASSERT_NE(inserted, nullptr);
    auto* conditional = inserted->QuerySelector("#binding-probe-if");
    ASSERT_NE(conditional, nullptr);
    EXPECT_TRUE(conditional->IsVisible());
    EXPECT_EQ(rows(), (std::vector<std::string>{"2v2"}));

    visible = false;
    modes = {{"1v1"}, {"3v3"}};
    handle.DirtyVariable("probe_visible");
    handle.DirtyVariable("probe_modes");
    context->Update();
    ASSERT_EQ(probe(), inserted);
    EXPECT_FALSE(conditional->IsVisible());
    EXPECT_EQ(rows(), (std::vector<std::string>{"1v1", "3v3"}));

    visible = true;
    modes = {{"3v3"}};
    handle.DirtyVariable("probe_visible");
    handle.DirtyVariable("probe_modes");
    context->Update();
    ASSERT_EQ(probe(), inserted);
    EXPECT_TRUE(conditional->IsVisible());
    EXPECT_EQ(rows(), (std::vector<std::string>{"3v3"}));

    state->ui.dashboardLayoutEditMode = true;
    controller.Update(config, false);
    context->Update();
    ASSERT_NE(DashboardRoot(controller)->QuerySelector(".dashboard-edit-active"), nullptr);
    ASSERT_NE(roster(), nullptr);
    ASSERT_EQ(probe(), nullptr);
    SetWidgetRml(controller, roster(), kBindingProbeRml);
    context->Update();
    ASSERT_NE(probe(), nullptr);
    auto* rebuiltConditional = probe()->QuerySelector("#binding-probe-if");
    ASSERT_NE(rebuiltConditional, nullptr);
    EXPECT_TRUE(rebuiltConditional->IsVisible());
    EXPECT_EQ(rows(), (std::vector<std::string>{"3v3"}));

    visible = false;
    modes.clear();
    handle.DirtyVariable("probe_visible");
    handle.DirtyVariable("probe_modes");
    context->Update();
    EXPECT_FALSE(rebuiltConditional->IsVisible());
    EXPECT_TRUE(rows().empty());
}

TEST_F(RmlUiControllerStateTest, DashboardCardControlsShareTheTitleRowAndStayInsideTheCard) {
    WarpDevice warp;
    if (!warp.Create(1200, 900)) GTEST_SKIP() << "WARP not available.";
    auto config = Config::Read();
    config.second_monitor_mode = true;
    config.dashboard_layout = DashboardLayout::DefaultLayout();
    for (auto& placement : config.dashboard_layout.widgets)
        placement.enabled = true;
    config.show_gamemode_breakdown = true;
    auto state = std::make_shared<UiState>();
    RmlUiController controller(state, nullptr);
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1200, 900, 1.0f));
    for (const int width : {1200, 640}) {
        controller.Resize(width, 900, 1.0f);
        controller.Update(config, true);
        RmlContext(controller)->Update();
        for (const char* id : {"live-roster", "mmr-graph", "gamemodes"}) {
            SCOPED_TRACE(std::string(id) + " at " + std::to_string(width));
            auto* card = DashboardRoot(controller)->QuerySelector(std::string(".dashboard-widget[data-widget='") + id + "']");
            ASSERT_NE(card, nullptr);
            auto* name = card->QuerySelector(".dashboard-widget-title .name");
            auto* controls = card->QuerySelector(".dashboard-widget-title .widget-controls");
            ASSERT_TRUE(name && controls);
            const float right = controls->GetAbsoluteLeft() + controls->GetOffsetWidth();
            const float cardRight = card->GetAbsoluteLeft() + card->GetOffsetWidth();
            EXPECT_LE(right, cardRight);
            EXPECT_GE(right, cardRight - 12.0f);
            if (width == 1200) {
                EXPECT_LT(controls->GetAbsoluteTop(), name->GetAbsoluteTop() + name->GetOffsetHeight());
                EXPECT_GE(controls->GetAbsoluteLeft(), name->GetAbsoluteLeft() + name->GetOffsetWidth());
            }
        }
    }
}

TEST_F(RmlUiControllerStateTest, GamemodeWidgetKeepsScopeFocusAndHitTargetWhileRowsChange) {
    WarpDevice warp;
    if (!warp.Create(1200, 900)) GTEST_SKIP() << "WARP not available.";

    auto config = Config::Read();
    config.second_monitor_mode = true;
    config.dashboard_layout = DashboardLayout::DefaultLayout();
    config.show_gamemode_breakdown = true;
    config.gamemode_breakdown_scope = "current_session";
    config.show_gamemode_record_1v1 = false;
    config.show_gamemode_record_2v2 = true;
    config.show_gamemode_record_3v3 = false;
    for (auto& placement : config.dashboard_layout.widgets) {
        if (placement.id == DashboardLayout::WidgetId::GamemodeBreakdown) {
            placement.zone = DashboardLayout::Zone::Top;
            placement.enabled = true;
        }
    }
    Config::Update([&](ConfigData& c) { c = config; }, true);
    auto state = std::make_shared<UiState>();
    RmlUiController controller(state, nullptr);
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1200, 900, 1.0f));
    auto* context = RmlContext(controller);
    context->Update();

    auto* widget = DashboardRoot(controller)->QuerySelector("[data-live-widget='gamemodes']");
    ASSERT_NE(widget, nullptr);
    constexpr auto scopeSelector = "select[data-setting='gamemode_breakdown_scope']";
    auto* select = dynamic_cast<Rml::ElementFormControlSelect*>(widget->GetParentNode()->QuerySelector(scopeSelector));
    ASSERT_NE(select, nullptr);
    auto* row = widget->QuerySelector(".gamemode-breakdown .mono");
    ASSERT_NE(row, nullptr);
    auto* percent = row->GetNextSibling();
    ASSERT_NE(percent, nullptr);
    EXPECT_EQ(percent->GetInnerRML(), "–");
    auto* empty = widget->QuerySelector(".gamemode-breakdown > .muted");
    ASSERT_NE(empty, nullptr);
    EXPECT_FALSE(empty->IsVisible());

    const auto center = select->GetAbsoluteOffset() + Rml::Vector2f(select->GetOffsetWidth() / 2, select->GetOffsetHeight() / 2);
    context->ProcessMouseMove(static_cast<int>(center.x), static_cast<int>(center.y), 0);
    context->ProcessMouseButtonDown(0, 0);
    context->ProcessMouseButtonUp(0, 0);
    ASSERT_EQ(context->GetFocusElement(), select);
    ASSERT_TRUE(select->IsSelectBoxVisible());
    LiveMatchStoreTestAccess::Update(*state->liveMatch, [](MatchState& match) {
        match.sessionGamemodes["2v2"] = {5, 2, 7};
    });
    controller.Update(config, false);
    context->Update();
    ASSERT_EQ(DashboardRoot(controller)->QuerySelector(scopeSelector), select);
    EXPECT_EQ(context->GetFocusElement(), select);
    EXPECT_TRUE(select->IsSelectBoxVisible());
    ASSERT_EQ(widget->QuerySelector(".gamemode-breakdown .mono"), row);
    EXPECT_EQ(row->GetInnerRML(), "5-2");
    EXPECT_EQ(percent->GetInnerRML(), "71.4%");

    select->HideSelectBox();
    select->SetValue("all_time");
    EXPECT_EQ(Config::Read().gamemode_breakdown_scope, "all_time");
    config = Config::Read();
    controller.Update(config);
    context->Update();
    ASSERT_EQ(widget->QuerySelector(".gamemode-breakdown .mono"), row);
    EXPECT_EQ(row->GetInnerRML(), "0-0");
    EXPECT_EQ(percent->GetInnerRML(), "–");

    config.show_gamemode_record_2v2 = false;
    controller.Update(config);
    context->Update();
    ASSERT_EQ(DashboardRoot(controller)->QuerySelector(scopeSelector), select);
    EXPECT_EQ(context->GetFocusElement(), select);
    EXPECT_EQ(widget->QuerySelector(".gamemode-breakdown .mono"), nullptr);
    EXPECT_TRUE(empty->IsVisible());
    EXPECT_EQ(empty->GetInnerRML(), "No gamemodes selected.");

    config.show_gamemode_record_2v2 = true;
    config.gamemode_breakdown_scope = "current_session";
    controller.Update(config);
    context->Update();
    ASSERT_EQ(DashboardRoot(controller)->QuerySelector(scopeSelector), select);
    EXPECT_EQ(select->GetValue(), "current_session");
    EXPECT_EQ(context->GetFocusElement(), select);
    row = widget->QuerySelector(".gamemode-breakdown .mono");
    ASSERT_NE(row, nullptr);
    EXPECT_EQ(row->GetInnerRML(), "5-2");
    EXPECT_FALSE(empty->IsVisible());
}

TEST_F(RmlUiControllerStateTest, DemoTrackerFormatsKdClassesAndSpacing) {
    // 1. Check DemoKdClass logic
    EXPECT_STREQ(RmlUiController::DemoKdClass(0, 0), "muted");
    EXPECT_STREQ(RmlUiController::DemoKdClass(0, 1), "loss");
    EXPECT_STREQ(RmlUiController::DemoKdClass(1, 4), "loss");
    EXPECT_STREQ(RmlUiController::DemoKdClass(4, 13), "loss");
    EXPECT_STREQ(RmlUiController::DemoKdClass(13, 4), "win");
    EXPECT_STREQ(RmlUiController::DemoKdClass(2, 0), "win");
    EXPECT_STREQ(RmlUiController::DemoKdClass(5, 2), "win");
    EXPECT_STREQ(RmlUiController::DemoKdClass(1, 1), "muted");
    EXPECT_STREQ(RmlUiController::DemoKdClass(4, 4), "muted");
    EXPECT_STREQ(RmlUiController::DemoKdClass(1, 0), "muted");

    // 2. A 0-0 game has no K/D yet.
    auto state = std::make_shared<UiState>();
    RmlUiController controller(state, nullptr);
    const ConfigData config = Config::Read();
    controller.Update(config);
    LiveValues live = ComputeLiveValues(*Snapshot(controller).live, config);
    EXPECT_EQ(live.demo_game_count, "0-0");
    EXPECT_EQ(live.demo_game_kd, "–");
    EXPECT_EQ(live.demo_game_tone, 0);
    EXPECT_NE(RenderDemoTracker(controller).find("style='margin-left:6dp'"), std::string::npos);

    // 3. 13-4 formats with two decimals and reads as winning.
    LiveMatchStoreTestAccess::Update(*state->liveMatch, [](MatchState& ms) {
        ms.currentMatch.demosSelf = 13;
        ms.currentMatch.demoedSelf = 4;
    });
    controller.Update(config);
    live = ComputeLiveValues(*Snapshot(controller).live, config);
    EXPECT_EQ(live.demo_game_count, "13-4");
    EXPECT_EQ(live.demo_game_kd, "3.25");
    EXPECT_EQ(live.demo_game_tone, 1);
    EXPECT_EQ(RmlUiController::FormatDemoKd(4, 0), "4.00");
}

TEST_F(RmlUiControllerStateTest, FastestKickoffLiveValueImprovesAndResetsForNewMatch) {
    WarpDevice warp;
    if (!warp.Create(1280, 900)) GTEST_SKIP() << "WARP not available.";
    Config::Update([](ConfigData& c) {
        c.second_monitor_mode = true;
        c.dashboard_layout = DashboardLayout::DefaultLayout();
        for (auto& widget : c.dashboard_layout.widgets)
            if (widget.id == DashboardLayout::WidgetId::LiveMatchStats) widget.zone = DashboardLayout::Zone::Left;
    },
                   true);
    auto state = std::make_shared<UiState>();
    RmlUiController controller(state, nullptr);
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1280, 900, 1.0f));
    controller.Update(Config::Read(), false);
    controller.Render();

    const auto valueElement = [&]() -> Rml::Element* {
        auto* row = FindLabeledRow(Document(controller), "[data-widget='live-match'] .metric-row", ".metric-label", "Quickest kickoff touch");
        return row ? row->QuerySelector(".match-stat-lobby") : nullptr;
    };
    auto* value = valueElement();
    ASSERT_NE(value, nullptr);
    EXPECT_FALSE(value->IsVisible(true));
    EXPECT_EQ(value->GetInnerRML(), "–");
    auto* self = value->GetParentNode()->QuerySelector(".match-stat-self");
    ASSERT_NE(self, nullptr);
    LiveMatchStoreTestAccess::Update(*state->liveMatch, [](MatchState& ms) { ms.currentMatch.kickoffFirstTouchSecondsOthers = 1.95f; });
    controller.Update(Config::Read(), false);
    controller.Render();
    EXPECT_EQ(valueElement(), value);
    EXPECT_TRUE(value->IsVisible(true));
    EXPECT_EQ(value->GetInnerRML(), "1.95 s");
    Rml::ElementList rows;
    Document(controller)->QuerySelectorAll(rows, "[data-widget='live-match'] .metric-row");
    std::vector<std::string> visible;
    for (auto* row : rows)
        if (row->IsVisible(true)) visible.push_back(DirectText(row->QuerySelector(".metric-label")));
    EXPECT_EQ(visible, (std::vector<std::string>{"Match highlights", "Quickest kickoff touch"}));
    EXPECT_EQ(self->GetInnerRML(), "–");
    LiveMatchStoreTestAccess::Update(*state->liveMatch, [](MatchState& ms) { ms.currentMatch.kickoffFirstTouchSecondsSelf = 1.2f; });
    controller.Update(Config::Read(), false);
    controller.Render();
    EXPECT_EQ(self->GetInnerRML(), "1.20 s");
    EXPECT_EQ(value->GetInnerRML(), "1.95 s");
    CaptureKickoffView(warp, controller, "kickoff-live.png");
    LiveMatchStoreTestAccess::Update(*state->liveMatch, [](MatchState& ms) { ms.currentMatch.kickoffFirstTouchSecondsOthers = 1.1f; });
    controller.Update(Config::Read(), false);
    controller.Render();
    EXPECT_EQ(value->GetInnerRML(), "1.10 s");
    EXPECT_EQ(self->GetInnerRML(), "1.20 s");
    LiveMatchStoreTestAccess::Update(*state->liveMatch, [](MatchState& ms) { ms.ResetMatch("Stadium_P"); });
    controller.Update(Config::Read(), false);
    controller.Render();
    value = valueElement();
    ASSERT_NE(value, nullptr);
    EXPECT_EQ(value->GetInnerRML(), "–");
    EXPECT_EQ(value->GetParentNode()->QuerySelector(".match-stat-self")->GetInnerRML(), "–");
}

TEST_F(RmlUiControllerStateTest, LiveStatsDistinguishPlayerAndLobbyValuesFromMissingData) {
    WarpDevice warp;
    if (!warp.Create(1200, 900)) GTEST_SKIP() << "WARP not available.";
    auto config = Config::Read();
    config.second_monitor_mode = true;
    config.dashboard_layout = DashboardLayout::DefaultLayout();
    auto state = std::make_shared<UiState>();
    RmlUiController controller(state, nullptr);
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1200, 900, 1.0f));
    controller.Update(config);
    controller.Render();

    const auto row = [&](std::string_view label) {
        return FindLabeledRow(Document(controller), "[data-widget='live-match'] .metric-row", ".metric-label", label);
    };
    const auto values = [](Rml::Element* metric) {
        Rml::ElementList cells;
        metric->QuerySelectorAll(cells, ".match-stat-value");
        std::vector<std::string> text;
        for (auto* cell : cells)
            text.push_back(DirectText(cell));
        return text;
    };
    auto* stats = Document(controller)->QuerySelector("[data-widget='live-match'] .match-stats");
    ASSERT_NE(stats, nullptr);
    auto* waiting = stats->QuerySelector(".label");
    ASSERT_NE(waiting, nullptr);
    EXPECT_TRUE(waiting->IsVisible());
    auto* goals = row("Goals");
    ASSERT_NE(goals, nullptr);
    EXPECT_FALSE(goals->IsVisible());
    EXPECT_EQ(values(goals), (std::vector<std::string>{"–", "–"}));
    auto* ownGoals = row("Own goals");
    ASSERT_NE(ownGoals, nullptr);
    EXPECT_FALSE(ownGoals->IsVisible());

    LiveMatchStoreTestAccess::Update(*state->liveMatch, [](MatchState& ms) {
        ms.inMatch = true;
        ms.myTeam = 0;
        ms.currentMatch.goals = 3;
        ms.currentMatch.saves = 6;
        ms.currentMatch.savesSelf = 2;
        ms.currentMatch.ownGoals = 1;
    });
    controller.Update(config, false);
    controller.Render();
    EXPECT_FALSE(waiting->IsVisible());
    auto* header = row("Performance");
    ASSERT_NE(header, nullptr);
    EXPECT_TRUE(header->IsVisible());
    EXPECT_EQ(values(header), (std::vector<std::string>{"You", "Lobby"}));
    auto* highlights = row("Match highlights");
    ASSERT_NE(highlights, nullptr);
    EXPECT_TRUE(highlights->IsVisible(true));
    EXPECT_EQ(values(highlights), (std::vector<std::string>{"You", "Lobby"}));
    goals = row("Goals");
    ASSERT_NE(goals, nullptr);
    EXPECT_TRUE(goals->IsVisible());
    EXPECT_EQ(values(goals), (std::vector<std::string>{"0", "3"}));
    auto* saves = row("Saves");
    ASSERT_NE(saves, nullptr);
    EXPECT_EQ(values(saves), (std::vector<std::string>{"2", "6"}));
    ownGoals = row("Own goals");
    ASSERT_NE(ownGoals, nullptr);
    EXPECT_TRUE(ownGoals->IsVisible());

    const float height = stats->GetOffsetHeight();
    LiveMatchStoreTestAccess::Update(*state->liveMatch, [](MatchState& ms) {
        ms.spectating = true;
        ms.currentMatch.kickoffFirstTouchSecondsOthers = 1.95f;
        ms.currentMatch.maxGoalSpeed = 120.0f;
    });
    controller.Update(config, false);
    controller.Render();
    EXPECT_FLOAT_EQ(stats->GetOffsetHeight(), height);
    goals = row("Goals");
    ASSERT_NE(goals, nullptr);
    EXPECT_EQ(values(goals), (std::vector<std::string>{"–", "3"}));
}

TEST_F(RmlUiControllerStateTest, HistoryKickoffFirstHitAveragesMeasuredTeams) {
    WarpDevice warp;
    if (!warp.Create(1280, 900)) GTEST_SKIP() << "WARP not available.";
    auto state = std::make_shared<UiState>();
    RmlUiController controller(state, nullptr);
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1280, 900, 1.0f));
    controller.Update(Config::Read(), false);
    controller.OpenHistory();
    MatchDetail detail;
    detail.found = true;
    detail.hasPlayerStats = true;
    MatchDetailPlayer local;
    local.team = 1;
    detail.ourTeam.push_back(local);
    detail.analytics.emplace();
    KickoffRecord ours, oursAgain, theirs, missing;
    ours.firstTouchTeam = 1;
    ours.firstTouchSeconds = 1.5f;
    oursAgain.firstTouchTeam = 1;
    oursAgain.firstTouchSeconds = 2.4f;
    theirs.firstTouchTeam = 0;
    theirs.firstTouchSeconds = 2.5f;
    missing.firstTouchTeam = 1;
    detail.analytics->kickoffs = {ours, oursAgain, theirs, missing};
    auto& view = HistoryModel(controller);
    view.OpenDetail();
    view.SetDetail(std::make_shared<MatchDetail>(detail));
    controller.Render();
    const auto compareRow = [&]() {
        return FindLabeledRow(HistoryDocument(controller), ".history-compare-row", ".history-cmp-label", "Avg kickoff first hit");
    };
    auto* row = compareRow();
    ASSERT_NE(row, nullptr);
    auto* ourValue = row->QuerySelector(".history-cmp-our");
    auto* theirValue = row->QuerySelector(".history-cmp-their");
    ASSERT_NE(ourValue, nullptr);
    ASSERT_NE(theirValue, nullptr);
    EXPECT_EQ(ourValue->GetInnerRML(), "1.95 s");
    EXPECT_EQ(theirValue->GetInnerRML(), "2.50 s");
    EXPECT_FALSE(ourValue->IsClassSet("label"));
    EXPECT_TRUE(theirValue->IsClassSet("label"));
    CaptureKickoffView(warp, controller, "kickoff-history.png");
    detail.analytics->kickoffs = {theirs, missing};
    view.SetDetail(std::make_shared<MatchDetail>(detail));
    controller.Render();
    row = compareRow();
    ASSERT_NE(row, nullptr);
    ourValue = row->QuerySelector(".history-cmp-our");
    theirValue = row->QuerySelector(".history-cmp-their");
    ASSERT_NE(ourValue, nullptr);
    ASSERT_NE(theirValue, nullptr);
    EXPECT_EQ(ourValue->GetInnerRML(), "–");
    EXPECT_EQ(theirValue->GetInnerRML(), "2.50 s");
    EXPECT_FALSE(ourValue->IsClassSet("label"));
    EXPECT_FALSE(theirValue->IsClassSet("label"));

    theirs.firstTouchId = "opponent";
    theirs.additionalFirstTouches.push_back({"local", 1});
    detail.analytics->kickoffs = {theirs};
    view.SetDetail(std::make_shared<MatchDetail>(detail));
    controller.Render();
    row = compareRow();
    ASSERT_NE(row, nullptr);
    EXPECT_EQ(row->QuerySelector(".history-cmp-our")->GetInnerRML(), "2.50 s");
    EXPECT_EQ(row->QuerySelector(".history-cmp-their")->GetInnerRML(), "2.50 s");
    CaptureKickoffView(warp, controller, "kickoff-shared.png");
}

TEST_F(RmlUiControllerStateTest, HistoryTeamStatsDoNotTreatMissingShotsAsZero) {
    WarpDevice warp;
    if (!warp.Create(1280, 900)) GTEST_SKIP() << "WARP not available.";
    auto state = std::make_shared<UiState>();
    RmlUiController controller(state, nullptr);
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1280, 900, 1.0f));
    controller.Update(Config::Read(), false);
    controller.OpenHistory();

    MatchDetail detail;
    detail.found = detail.hasPlayerStats = true;
    detail.ourScore = 3;
    detail.ourTeam = {
        MatchDetailPlayer{.hasStats = true, .goals = 2, .assists = 0, .saves = 1, .shots = 4},
        MatchDetailPlayer{.hasStats = true, .goals = 0, .assists = 0, .saves = 0}};
    detail.theirTeam = {
        MatchDetailPlayer{.team = 1, .isOpponent = true, .hasStats = true, .goals = 0, .assists = 0, .saves = 2, .shots = 3}};
    auto& view = HistoryModel(controller);
    view.OpenDetail();
    const auto render = [&] {
        view.SetDetail(std::make_shared<MatchDetail>(detail));
        controller.Render();
    };
    const auto expectRow = [&](const char* label, const char* ours, const char* theirs) {
        auto* row = FindLabeledRow(HistoryDocument(controller), ".history-compare-row", ".history-cmp-label", label);
        ASSERT_NE(row, nullptr);
        EXPECT_EQ(DirectText(row->QuerySelector(".history-cmp-our")), ours);
        EXPECT_EQ(DirectText(row->QuerySelector(".history-cmp-their")), theirs);
    };
    render();
    expectRow("Shots", "–", "3");
    expectRow("Shooting %", "–", "0%");
    expectRow("Assists", "0", "0");

    detail.ourTeam[1].shots = 0;
    detail.theirTeam[0].shots = 0;
    render();
    expectRow("Shots", "4", "0");
    expectRow("Shooting %", "50%", "–");

    detail.ourTeam[0].shots = 0;
    render();
    EXPECT_EQ(FindLabeledRow(HistoryDocument(controller), ".history-compare-row", ".history-cmp-label", "Shooting %"), nullptr);
}

TEST_F(RmlUiControllerStateTest, DemoTrackerHonorsItsOwnRuleInMainMenuAndMatches) {
    using Id = DashboardLayout::WidgetId;
    using Visibility = OverlayLayout::Visibility;
    WarpDevice warp;
    if (!warp.Create(1280, 800)) GTEST_SKIP() << "WARP not available.";
    auto state = std::make_shared<UiState>();
    ConfigData config = Config::Read();
    config.overlay_layout = OverlayLayout::DefaultOverlayLayout();
    config.second_monitor_mode = false;
    config.show_demo_tracker_overlay = true;
    config.show_streaks_stats = true;
    RmlUiController controller(state, nullptr);
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1280, 800, 1.0f));
    const auto check = [&](bool tab, bool visible) {
        state->SetOverlayVisible(tab);
        controller.Update(config, true);
        controller.Render();
        auto* tracker = OverlayRoot(controller)->QuerySelector("[data-live-widget='demos']");
        auto* streaks = OverlayRoot(controller)->QuerySelector("[data-live-widget='streaks']");
        ASSERT_NE(tracker, nullptr);
        ASSERT_NE(streaks, nullptr);
        if (!visible) EXPECT_TRUE(WaitForHidden(controller, config, tracker));
        EXPECT_EQ(tracker->IsVisible(true), visible);
        EXPECT_EQ(streaks->IsVisible(true), tab);
    };
    check(false, true);
    if (const char* dir = std::getenv("OMNISTATS_CAPTURE_DIR"); dir && *dir) {
        std::filesystem::create_directories(dir);
        std::string error;
        EXPECT_TRUE(RmlCapture::SaveBoundRenderTargetRegion(warp.context.Get(), 0, 0, 1280, 800, 0.0f,
                                                            (std::filesystem::path(dir) / "demo-tracker-menu.png").wstring(), error))
            << error;
    }
    check(true, true);
    check(false, true);

    auto& rule = config.overlay_layout.widgetVisibility[Id::DemoTracker];
    rule.mode = Visibility::KeyHeld;
    check(false, false);
    check(true, true);
    LiveMatchStoreTestAccess::Update(*state->liveMatch, [](MatchState& match) { match.inMatch = true; });
    check(false, false);
    check(true, true);
    rule.mode = Visibility::Always;
    rule.hideDuringReplay = true;
    check(false, true);
    LiveMatchStoreTestAccess::Update(*state->liveMatch, [](MatchState& match) { match.inGoalReplay = true; });
    check(false, false);
    check(true, false);
    rule.hideDuringReplay = false;
    check(true, true);
}

TEST_F(RmlUiControllerStateTest, OldLayoutPreservesDemoTrackerInMatchWithoutTabAndHonorsReplayHide) {
    WarpDevice warp;
    if (!warp.Create(1280, 800)) GTEST_SKIP() << "WARP not available.";

    auto state = std::make_shared<UiState>();
    LiveMatchStoreTestAccess::Update(*state->liveMatch, [](MatchState& ms) {
        ms.inMatch = true;
    });
    state->SetOverlayVisible(false);

    ConfigData config = Config::Read();
    config.show_demo_tracker_overlay = true;
    config.show_streaks_stats = true;

    OverlayLayout::ContainerConfig demoContainer;
    demoContainer.id = "demo_tracker";
    demoContainer.widgets = {
        DashboardLayout::WidgetId::DemoTracker,
        DashboardLayout::WidgetId::StreaksStats,
        DashboardLayout::WidgetId::SessionStats};
    demoContainer.visibility.mode = OverlayLayout::Visibility::KeyHeld;
    demoContainer.visibility.hideDuringReplay = true;
    config.overlay_layout.containers = {demoContainer};
    config.overlay_layout.disabledWidgets.clear();
    config.overlay_layout.widgetVisibility.clear();

    RmlUiController controller(state, nullptr);
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1280, 800, 1.0f));
    controller.Update(config, true);

    // Without Tab held in a match, only DemoTracker renders in the docked container.
    auto* context = RmlContext(controller);
    context->Update();
    auto* card = OverlayRoot(controller)->QuerySelector("[data-container='demo_tracker']");
    ASSERT_NE(card, nullptr);
    ASSERT_TRUE(card->IsVisible());
    const float demoWidth = card->GetOffsetWidth();
    for (const auto* id : {"demos", "streaks", "session"}) {
        auto* widget = card->QuerySelector(std::string("[data-live-widget='") + id + "']");
        ASSERT_NE(widget, nullptr);
        EXPECT_EQ(widget->IsVisible(true), std::string_view(id) == "demos");
    }

    state->SetOverlayVisible(true);
    controller.Update(config, false);
    context->Update();
    ASSERT_EQ(OverlayRoot(controller)->QuerySelector("[data-container='demo_tracker']"), card);
    EXPECT_GT(card->GetOffsetWidth(), demoWidth);

    state->SetOverlayVisible(false);
    controller.Update(config, false);
    context->Update();
    ASSERT_EQ(OverlayRoot(controller)->QuerySelector("[data-container='demo_tracker']"), card);
    EXPECT_FLOAT_EQ(card->GetOffsetWidth(), demoWidth);

    // With hideDuringReplay enabled and inGoalReplay active, DemoTracker also hides.
    LiveMatchStoreTestAccess::Update(*state->liveMatch, [](MatchState& ms) { ms.inGoalReplay = true; });
    EXPECT_TRUE(WaitForHidden(controller, config, card));
    ASSERT_EQ(OverlayRoot(controller)->QuerySelector("[data-container='demo_tracker']"), card);
}

TEST_F(RmlUiControllerStateTest, MatchSummaryPrefersPodiumStartTimestampForCurrentMatch) {
    auto state = std::make_shared<UiState>();
    const int64_t nowMs = RmlUiDetail::SteadyNowMs();
    LiveMatchStoreTestAccess::Update(*state->liveMatch, [nowMs](MatchState& ms) {
        ms.inMatch = true;
        ms.matchGuid = "podium";
        ms.matchFinalized = true;
        ms.summarySequence = 1;
        ms.summaryMatchGeneration = ms.activeMatchGeneration;
        ms.lastMatchStartMs = nowMs - 40000;
        ms.matchSummaryStartMs = nowMs - 25000;
    });
    ReducerContext context;
    context.nowMs = nowMs - 5000;
    LiveMatchStoreTestAccess::ApplyEvent(*state->liveMatch, TelemetryEvents::PodiumStartEvent{"podium"}, context);

    ConfigData config = Config::Read();
    config.show_match_summary = true;
    config.match_summary_seconds = 20;

    RmlUiController controller(state, nullptr);
    controller.Update(config, true);
    EXPECT_EQ(controller.NextVisibilityWakeMs(), std::optional<int64_t>(nowMs - 5000 + 20000));
}

TEST_F(RmlUiControllerStateTest, SkippedOverlayResetAndStaleSummaryAreConsumedOnce) {
    auto state = std::make_shared<UiState>();
    ConfigData config = Config::Read();
    config.show_match_summary = true;
    RmlUiController controller(state, nullptr);
    state->ui.showOverlay = true;
    LiveMatchStoreTestAccess::Update(*state->liveMatch, [](MatchState& match) { match.ResetMatch("previous"); });
    LiveMatchStoreTestAccess::Update(*state->liveMatch, [](MatchState& match) { match.ResetMatch("current"); });
    LiveMatchStoreTestAccess::Update(*state->liveMatch, [](MatchState& match) {
        match.summarySequence = 1;
        match.summaryMatchGeneration = 1;
        match.activeMatchGeneration = 2;
        match.matchSummaryStartMs = RmlUiDetail::SteadyNowMs();
    });

    controller.Update(config, true);
    EXPECT_FALSE(state->ui.showOverlay);
    EXPECT_EQ(controller.NextVisibilityWakeMs(), std::nullopt);
    state->ui.showOverlay = true;
    controller.Update(config);
    EXPECT_TRUE(state->ui.showOverlay);
}

TEST_F(RmlUiControllerStateTest, LastGoalSpeedSitsBelowMaxAndFollowsUnitSetting) {
    auto state = std::make_shared<UiState>();
    RmlUiController controller(state, nullptr);
    ConfigData config = Config::Read();
    config.imperial_units = false;
    controller.Update(config);

    const std::string card = RenderLiveMatch(controller);
    const size_t maxRow = card.find("Max goal speed");
    const size_t lastRow = card.find("Last goal speed");
    ASSERT_NE(maxRow, std::string::npos);
    ASSERT_NE(lastRow, std::string::npos);
    EXPECT_LT(maxRow, lastRow);

    LiveMatchSnapshot snap;
    EXPECT_EQ(ComputeLiveValues(snap, config).match_stats.last_goal_speed.you, "–");
    snap.lastGoalSpeed = 160.0f;
    snap.lastGoalSpeedSelf = 143.0f;
    auto speed = ComputeLiveValues(snap, config).match_stats.last_goal_speed;
    EXPECT_EQ(speed.you, "143 km/h");
    EXPECT_EQ(speed.lobby, "160 km/h");
    config.imperial_units = true;
    speed = ComputeLiveValues(snap, config).match_stats.last_goal_speed;
    EXPECT_EQ(speed.you, "89 mph");
    EXPECT_EQ(speed.lobby, "99 mph");
}

TEST_F(RmlUiControllerStateTest, CompactTournamentCountdownFitsBothSurfaces) {
    WarpDevice warp;
    if (!warp.Create(1000, 500)) GTEST_SKIP() << "WARP not available.";
    auto state = std::make_shared<UiState>();
    RmlUiController controller(state, nullptr);
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1000, 500, 1.0f));
    Tournaments::ScheduleSnapshot snapshot;
    snapshot.status = Tournaments::ScheduleStatus::Ready;
    snapshot.group = "US";
    snapshot.slots = {{1000 + 22860, false, "2v2 Pentathlon", 2, Tournaments::SecondChance{"2v2 Pentathlon (2nd Chance)", 1000 + 23760}}};
    const std::string countdown = TournamentUi::RenderWidget(snapshot, 1000);
    const std::string second = TournamentUi::RenderWidget(snapshot, 1000 + 22860);
    EXPECT_NE(TournamentUi::RenderTopbar(snapshot, 1000, false, 10).find("Second Chance"), std::string::npos);
    OverlayRoot(controller)->SetInnerRML("<div id='compact-overlay' class='card' style='position:absolute;left:24dp;top:24dp;width:320dp'>" + countdown + "</div>"
                                                                                                                                                          "<div id='compact-dashboard' class='card tournament-dashboard' style='position:absolute;left:400dp;top:24dp'>" +
                                         second + "</div>");
    RmlContext(controller)->Update();
    controller.Render();
    if (const char* dir = std::getenv("OMNISTATS_CAPTURE_DIR"); dir && *dir) {
        const auto path = std::filesystem::path(dir) / "tournament-second-chance.png";
        std::string error;
        EXPECT_TRUE(RmlCapture::SaveBoundRenderTargetRegion(warp.context.Get(), 0, 0, 760, 110, 0.0f,
                                                            path.wstring(), error))
            << error;
    }
    for (const char* id : {"compact-overlay", "compact-dashboard"}) {
        auto* card = Document(controller)->GetElementById(id);
        ASSERT_NE(card, nullptr);
        const bool secondChance = std::string_view(id) == "compact-dashboard";
        auto* name = card->QuerySelector(".tournament-name");
        auto* status = card->QuerySelector(".tournament-status");
        auto* time = card->QuerySelector(".tournament-remaining");
        ASSERT_NE(name, nullptr);
        ASSERT_NE(status, nullptr);
        ASSERT_NE(time, nullptr);
        EXPECT_EQ(DirectText(name), "2v2 Pentathlon");
        EXPECT_EQ(DirectText(status), secondChance ? "US · Second Chance" : "US · Main event");
        EXPECT_EQ(DirectText(time), secondChance ? "15m" : "6h 21m");
        for (auto* line : {name, status}) {
            EXPECT_LE(line->GetScrollWidth(), line->GetClientWidth() + 1.0f);
            EXPECT_LE(line->GetAbsoluteLeft() + line->GetOffsetWidth(), time->GetAbsoluteLeft());
        }
        EXPECT_GE(status->GetAbsoluteTop(), name->GetAbsoluteTop() + name->GetOffsetHeight() - 1.0f);
        EXPECT_LE(status->GetAbsoluteTop() + status->GetOffsetHeight(), card->GetAbsoluteTop() + card->GetOffsetHeight());
        EXPECT_LE(time->GetAbsoluteLeft() + time->GetOffsetWidth(), card->GetAbsoluteLeft() + card->GetOffsetWidth());
    }
}

TEST_F(RmlUiControllerStateTest, RenderFrameRetainsPublishedLiveStateUntilNextUpdate) {
    auto state = std::make_shared<UiState>();
    LiveMatchStoreTestAccess::Update(*state->liveMatch, [](MatchState& match) {
        match.myPrimaryId = "Steam|render";
        match.roster[match.myPrimaryId] = PlayerData{.primaryId = match.myPrimaryId, .name = "Player", .team = 0, .mmr = 1200};
        match.sessionTotals.wins = 1;
        match.sessionGamemodes["2v2"] = {1, 0, 1};
    });
    RmlUiController controller(state, nullptr);
    controller.Update(Config::Read());
    const auto frame = Snapshot(controller).live;
    EXPECT_EQ(frame, state->liveMatch->GetSnapshot());
    LiveMatchStoreTestAccess::Update(*state->liveMatch, [](MatchState& match) {
        match.roster.at(match.myPrimaryId).mmr = 1210;
        match.sessionTotals.wins = 2;
        match.sessionGamemodes["2v2"] = {2, 0, 2};
    });
    EXPECT_EQ(Snapshot(controller).live, frame);
    EXPECT_EQ(frame->roster.at("Steam|render").mmr, 1200);
    EXPECT_EQ(frame->sessionTotals.wins, 1);
    controller.Update(Config::Read());
    EXPECT_EQ(Snapshot(controller).live, state->liveMatch->GetSnapshot());
    EXPECT_NE(Snapshot(controller).live, frame);
    EXPECT_EQ(Snapshot(controller).live->roster.at("Steam|render").mmr, 1210);
    EXPECT_EQ(Snapshot(controller).live->sessionGamemodes.at("2v2").wins, 2);
    EXPECT_EQ(frame->sessionTotals.wins, 1);
}

TEST(RmlLiveModelTest, RefreshTracksStatisticsAndFormattingOptions) {
    RmlLiveModel model;
    ConfigData config;
    config.imperial_units = false;
    config.crossbar_display_mode = "raw";
    LiveMatchSnapshot initial;
    initial.inMatch = true;
    initial.arenaName = "DFH Stadium";
    initial.lastGoalSpeed = 160.0f;
    initial.lastGoalSpeedSelf = 143.0f;
    initial.currentMatch.boostPickedUpSelf = 25;
    initial.currentMatch.maxImpactForce = 1000.0f;
    initial.currentMatch.demosSelf = 2;
    auto publish = [&](const LiveMatchSnapshot& snapshot) {
        return model.Refresh(std::make_shared<const LiveMatchSnapshot>(snapshot), config, StatsApiConfig::Connection::Receiving);
    };
    EXPECT_TRUE(publish(initial));
    EXPECT_EQ(model.Values().match_stats.last_goal_speed.you, "143 km/h");
    EXPECT_EQ(model.Values().session_boost, "25");

    initial.timeSeconds = 299.0f;
    initial.roster["Steam|other"].mmr = 1200;
    EXPECT_FALSE(publish(initial));
    config.imperial_units = true;
    EXPECT_TRUE(publish(initial));
    EXPECT_EQ(model.Values().match_stats.last_goal_speed.you, "89 mph");
    const auto raw = model.Values().match_stats.hardest_crossbar.lobby;
    config.crossbar_display_mode = "speed";
    EXPECT_TRUE(publish(initial));
    EXPECT_NE(model.Values().match_stats.hardest_crossbar.lobby, raw);
    initial.currentMatch.demosSelf = 3;
    EXPECT_TRUE(publish(initial));
    EXPECT_EQ(model.Values().demo_game_count, "3-0");
    initial.matchFinalized = true;
    EXPECT_TRUE(publish(initial));
    EXPECT_EQ(model.Values().session_boost, "0");
    EXPECT_EQ(model.Values().demo_session_count, "0-0");
    initial.sessionTotals.wins = 1;
    EXPECT_TRUE(publish(initial));
    EXPECT_EQ(model.Values().session_record, ComputeLiveValues(initial, config).session_record);
    initial.inMatch = false;
    EXPECT_TRUE(publish(initial));
    EXPECT_EQ(model.Values().dashboard_status, "WAITING IN LOBBY");
    EXPECT_FALSE(publish(initial));
    auto idle = std::make_shared<const LiveMatchSnapshot>(initial);
    EXPECT_TRUE(model.Refresh(idle, config, StatsApiConfig::Connection::Disconnected));
    EXPECT_EQ(model.Values().dashboard_status, "DISCONNECTED");
    EXPECT_TRUE(model.Refresh(idle, config, StatsApiConfig::Connection::WaitingForData));
    EXPECT_EQ(model.Values().dashboard_status, "WAITING FOR DATA");
}
