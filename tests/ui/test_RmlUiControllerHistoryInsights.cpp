#include "RmlUiControllerStateFixture.hpp"
#include "../LiveMatchStoreTestAccess.hpp"
#include "../database/TempDirectory.hpp"
#include "core/session/SessionCore.hpp"
#include "core/state/MatchCardUrl.hpp"
#include <RmlUi/Core/ElementText.h>
#include <sqlite3.h>
#include <ctime>

// Closing Rocket League hides the overlay, and the host stops calling Update()
// while hidden. The pending recap must keep the window drawn, or the recap
// is never opened.
TEST_F(RmlUiControllerStateTest, PendingSessionRecapKeepsOverlayDrawn) {
    auto state = std::make_shared<UiState>();
    RmlUiController controller(state, nullptr);
    EXPECT_FALSE(controller.WantsAttention());
    LiveMatchStoreTestAccess::Update(*state->liveMatch, [](MatchState& ms) { ++ms.recapSequence; });
    EXPECT_TRUE(controller.WantsAttention());
}

TEST(HistoryView, GroupsTimeOrderedMatchesByDayAndHoldsTotalsForAnUnfinishedDay) {
    const auto noon = [](int day) {
        std::tm local{.tm_hour = 12, .tm_mday = day, .tm_mon = 0, .tm_year = 124, .tm_isdst = -1};
        return static_cast<int64_t>(std::mktime(&local));
    };
    const MatchRow rows[] = {
        {.matchId = 5, .timestampUnix = noon(3), .pending = true},
        {.matchId = 4, .timestampUnix = noon(2) + 60, .win = true, .mmrDelta = 9},
        {.matchId = 3, .timestampUnix = noon(2), .win = false, .mmrDelta = -12, .mmrDeltaStatus = HistoryRatingStatus::Estimated},
        {.matchId = 2, .timestampUnix = noon(1), .win = true},
    };
    HistoryView view;
    view.SetPage(rows, 9);
    const auto& list = view.Rows();
    ASSERT_EQ(list.size(), 4u);
    EXPECT_EQ(list[0].day, "03 Jan 2024");
    EXPECT_EQ(list[0].day_record, "");
    EXPECT_EQ(list[1].day, "02 Jan 2024");
    EXPECT_EQ(list[1].day_record, "1W 1L");
    EXPECT_EQ(list[1].day_mmr, "~-3 MMR");
    EXPECT_EQ(list[1].day_tone, -1);
    EXPECT_EQ(list[2].day, "");
    EXPECT_EQ(list[3].day, "01 Jan 2024");
    EXPECT_EQ(list[3].day_record, "");

    view.SetPage(rows, 4);
    EXPECT_EQ(view.Rows()[3].day_record, "1W 0L");
    EXPECT_EQ(view.Rows()[3].day_mmr, "");

    view.SetSortFilter("biggest_win");
    view.SetPage(rows, 4);
    for (const auto& row : view.Rows())
        EXPECT_EQ(row.day, "");
}

TEST_F(RmlUiControllerStateTest, MissedRecapSnapshotsShowOnlyLatestWhileBothSessionsPersist) {
    using namespace std::chrono_literals;
    WarpDevice warp;
    ASSERT_TRUE(warp.Create(1280, 800));
    Config::Update([](ConfigData& config) {
        config.reset_session_on_close = true;
        config.show_session_recap_on_close = true;
        config.enable_auto_updates = true;
    },
                   false);
    auto state = std::make_shared<UiState>();
    auto db = std::make_shared<DatabaseManager>();
    ASSERT_TRUE(db->Initialize(":memory:"));
    RmlUiController controller(state, nullptr);
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1280, 800, 1.0f));
    EXPECT_FALSE(controller.WantsAttention());

    SessionCore core(*state);
    SessionTimestamp stamp{std::chrono::steady_clock::now(), std::chrono::system_clock::time_point(1700000000s)};
    const auto closeSession = [&](int wins) {
        LiveMatchStoreTestAccess::Update(*state->liveMatch, [&](MatchState& match) {
            match.myPrimaryId = "Steam|1";
            match.sessionTotals.wins = wins;
            match.sessionStartedAtUnix = std::chrono::duration_cast<std::chrono::seconds>(stamp.wall.time_since_epoch()).count() - 60;
        });
        core.Process({TelemetryEvents::ClockUpdatedSecondsEvent{}, stamp});
        auto effects = core.Process({TelemetryDisconnected{.rlRunning = false}, stamp});
        EffectRouter::Route(std::move(effects), db, nullptr, nullptr, nullptr, state);
        stamp.wall += 1h;
    };
    closeSession(2);
    closeSession(7);
    EXPECT_TRUE(controller.WantsAttention());
    controller.Update(Config::Read());
    controller.Render();
    auto* insights = InsightsDocument(controller);
    ASSERT_TRUE(insights->IsVisible());
    auto* wins = insights->QuerySelector(".recap-record .win");
    ASSERT_NE(wins, nullptr);
    EXPECT_EQ(wins->GetInnerRML(), "7");
    auto* close = insights->QuerySelector("[data-action='insights-close']");
    ASSERT_NE(close, nullptr);
    close->DispatchEvent("click", Rml::Dictionary{});
    controller.Update(Config::Read());
    EXPECT_FALSE(insights->IsVisible());
    EXPECT_FALSE(controller.WantsAttention());

    db->StopAndDrain();
    const auto sessions = db->ListSessions("Steam|1", 0, 10);
    ASSERT_EQ(sessions.size(), 2u);
    EXPECT_EQ(sessions[0].totals.wins, 7);
    EXPECT_EQ(sessions[1].totals.wins, 2);
}

TEST_F(RmlUiControllerStateTest, RecapBindsUnknownSeparatelyFromKnownZero) {
    WarpDevice warp;
    ASSERT_TRUE(warp.Create(1280, 800));
    auto state = std::make_shared<UiState>();
    LiveMatchStoreTestAccess::Update(*state->liveMatch, [](MatchState& ms) {
        ms.lastSessionRecap.valid = true;
        ms.lastSessionRecap.source = "backfill";
        ms.lastSessionRecap.totals.wins = 1;
        ms.lastSessionRecap.ordinaryUnknownFields.insert("goals");
        ++ms.recapSequence;
    });
    RmlUiController controller(state, nullptr);
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1280, 800, 1.0f));
    controller.Update(Config::Read(), false);
    controller.Render();
    auto* insights = InsightsDocument(controller);
    ASSERT_TRUE(insights->IsVisible());
    Rml::ElementList cells;
    insights->QuerySelectorAll(cells, ".recap-strip-cell");
    ASSERT_GE(cells.size(), 6u);
    ASSERT_NE(cells[0]->QuerySelector(".recap-strip-value"), nullptr);
    EXPECT_EQ(cells[0]->QuerySelector(".recap-strip-value")->GetInnerRML(), "–");
    auto* tooltip = cells[0]->QuerySelector(".tooltip-bubble");
    ASSERT_NE(tooltip, nullptr);
    EXPECT_EQ(tooltip->GetInnerRML(), "Unknown: incomplete match data");
    EXPECT_EQ(cells[1]->QuerySelector(".recap-strip-value")->GetInnerRML(), "0");
    EXPECT_EQ(cells[5]->QuerySelector(".recap-strip-value")->GetInnerRML(), "–");
}

TEST_F(RmlUiControllerStateTest, AutomaticSessionRecapExpiresWithoutDiscardingSavedRecap) {
    for (bool dashboard : {false, true}) {
        SCOPED_TRACE(dashboard);
        Config::Update([&](ConfigData& c) { c.second_monitor_mode = dashboard; }, true);
        WarpDevice warp;
        if (!warp.Create(1280, 800)) GTEST_SKIP() << "WARP not available.";
        auto state = std::make_shared<UiState>();
        LiveMatchStoreTestAccess::Update(*state->liveMatch, [](MatchState& ms) {
            ms.lastSessionRecap.valid = true;
            ms.lastSessionRecap.totals.wins = 4;
            ms.lastSessionRecap.totals.losses = 2;
        });
        RmlUiController controller(state, nullptr);
        ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1280, 800, 1.0f));
        LiveMatchStoreTestAccess::Update(*state->liveMatch, [](MatchState& ms) { ++ms.recapSequence; });
        const int64_t openedAt = RmlUiDetail::SteadyNowMs();
        controller.Update(Config::Read(), false);
        controller.Render();
        ASSERT_TRUE(InsightsDocument(controller)->IsVisible());
        ASSERT_TRUE(RecapDismissAt(controller).has_value());
        EXPECT_GE(*RecapDismissAt(controller), openedAt + 300'000);

        const int64_t beforeExpiry = RmlUiDetail::SteadyNowMs() + 60'000;
        SetRecapDismissAt(controller, beforeExpiry);
        LiveMatchStoreTestAccess::Update(*state->liveMatch, [](MatchState& ms) { ms.currentMatch.goals += 1; });
        controller.Update(Config::Read(), false);
        controller.Render();
        EXPECT_TRUE(InsightsDocument(controller)->IsVisible());
        EXPECT_EQ(RecapDismissAt(controller), beforeExpiry);

        SetRecapDismissAt(controller, RmlUiDetail::SteadyNowMs() - 1);
        controller.Update(Config::Read(), false);
        controller.Render();
        EXPECT_FALSE(InsightsDocument(controller)->IsVisible());
        EXPECT_FALSE(controller.WantsAttention());
        EXPECT_FALSE(RecapDismissAt(controller).has_value());
        EXPECT_TRUE(state->liveMatch->GetSnapshot()->lastSessionRecap.valid);
        EXPECT_EQ(state->liveMatch->GetSnapshot()->lastSessionRecap.totals.wins, 4);

        controller.OpenInsights();
        controller.Update(Config::Read(), false);
        controller.Render();
        EXPECT_TRUE(InsightsDocument(controller)->IsVisible());
        EXPECT_TRUE(InsightsShowEndedSession(controller));
        EXPECT_FALSE(RecapDismissAt(controller).has_value());
    }
}

TEST_F(RmlUiControllerStateTest, LayoutClicksRestartAutomaticRecapTimeoutButHoverDoesNot) {
    WarpDevice warp;
    if (!warp.Create(1280, 800)) GTEST_SKIP() << "WARP not available.";
    auto state = std::make_shared<UiState>();
    RmlUiController controller(state, nullptr);
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1280, 800, 1.0f));
    LiveMatchStoreTestAccess::Update(*state->liveMatch, [](MatchState& ms) { ++ms.recapSequence; });
    controller.Update(Config::Read(), false);
    controller.Render();

    auto* card = InsightsDocument(controller)->GetElementById("recap-card");
    ASSERT_NE(card, nullptr);
    const auto offset = card->GetAbsoluteOffset(Rml::BoxArea::Border);
    const int64_t originalDeadline = RmlUiDetail::SteadyNowMs() + 60'000;
    SetRecapDismissAt(controller, originalDeadline);
    RmlContext(controller)->ProcessMouseMove(static_cast<int>(offset.x + 20), static_cast<int>(offset.y + 20), 0);
    EXPECT_EQ(RecapDismissAt(controller), originalDeadline);

    const int64_t pressedAt = RmlUiDetail::SteadyNowMs();
    RmlContext(controller)->ProcessMouseButtonDown(0, 0);
    ASSERT_TRUE(RecapDismissAt(controller).has_value());
    EXPECT_GE(*RecapDismissAt(controller), pressedAt + 300'000);
    SetRecapDismissAt(controller, originalDeadline);
    const int64_t clickedAt = RmlUiDetail::SteadyNowMs();
    RmlContext(controller)->ProcessMouseButtonUp(0, 0);
    ASSERT_TRUE(RecapDismissAt(controller).has_value());
    EXPECT_GE(*RecapDismissAt(controller), clickedAt + 300'000);
    controller.Update(Config::Read(), false);
    controller.Render();
    EXPECT_TRUE(InsightsDocument(controller)->IsVisible());

    auto* backdrop = InsightsDocument(controller)->QuerySelector(".view-backdrop");
    ASSERT_NE(backdrop, nullptr);
    SetRecapDismissAt(controller, originalDeadline);
    const int64_t layoutClickedAt = RmlUiDetail::SteadyNowMs();
    backdrop->DispatchEvent("click", Rml::Dictionary{});
    EXPECT_GE(*RecapDismissAt(controller), layoutClickedAt + 300'000);
}

TEST_F(RmlUiControllerStateTest, ClosingAutomaticRecapClearsTimeoutBeforeManualReopen) {
    WarpDevice warp;
    if (!warp.Create(1280, 800)) GTEST_SKIP() << "WARP not available.";
    auto state = std::make_shared<UiState>();
    RmlUiController controller(state, nullptr);
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1280, 800, 1.0f));
    LiveMatchStoreTestAccess::Update(*state->liveMatch, [](MatchState& ms) { ++ms.recapSequence; });
    controller.Update(Config::Read(), false);
    controller.Render();
    auto* close = InsightsDocument(controller)->QuerySelector("[data-action='insights-close']");
    ASSERT_NE(close, nullptr);
    close->DispatchEvent("click", Rml::Dictionary{});
    EXPECT_FALSE(InsightsDocument(controller)->IsVisible());
    EXPECT_FALSE(RecapDismissAt(controller).has_value());

    controller.OpenInsights();
    controller.Update(Config::Read(), false);
    controller.Render();
    EXPECT_TRUE(InsightsDocument(controller)->IsVisible());
    EXPECT_FALSE(RecapDismissAt(controller).has_value());

    LiveMatchStoreTestAccess::Update(*state->liveMatch, [](MatchState& ms) { ++ms.recapSequence; });
    const int64_t reopenedAt = RmlUiDetail::SteadyNowMs();
    controller.Update(Config::Read(), false);
    ASSERT_TRUE(RecapDismissAt(controller).has_value());
    EXPECT_GE(*RecapDismissAt(controller), reopenedAt + 300'000);
}

TEST_F(RmlUiControllerStateTest, InsightsButtonShowsEndedSessionAfterReset) {
    WarpDevice warp;
    if (!warp.Create(1280, 800)) GTEST_SKIP() << "WARP not available.";
    auto state = std::make_shared<UiState>();
    LiveMatchStoreTestAccess::Update(*state->liveMatch, [](MatchState& ms) {
        ms.lastSessionRecap.valid = true;
        ms.lastSessionRecap.totals.wins = 4;
        ms.lastSessionRecap.totals.losses = 2;
    });
    RmlUiController controller(state, nullptr);
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1280, 800, 1.0f));
    controller.Update(Config::Read(), false);
    controller.OpenInsights();
    EXPECT_TRUE(InsightsShowEndedSession(controller));

    // With games in the live session, the button shows the live session.
    controller.Shutdown();
    LiveMatchStoreTestAccess::Update(*state->liveMatch, [](MatchState& ms) {
        ms.sessionTotals.wins = 1;
    });
    RmlUiController live(state, nullptr);
    ASSERT_TRUE(live.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1280, 800, 1.0f));
    live.Update(Config::Read(), false);
    live.OpenInsights();
    EXPECT_FALSE(InsightsShowEndedSession(live));
}

TEST_F(RmlUiControllerStateTest, RecapCardRendersAndCapturesToPng) {
    WarpDevice warp;
    if (!warp.Create(1280, 800)) GTEST_SKIP() << "WARP not available.";
    auto state = std::make_shared<UiState>();
    LiveMatchStoreTestAccess::Update(*state->liveMatch, [](MatchState& ms) {
        ms.sessionTotals.wins = 3;
        ms.sessionTotals.losses = 1;
        ms.sessionTotals.goals = 5;
        ms.sessionGamemodes["2v2"] = {3, 1, 4};
    });
    RmlUiController controller(state, nullptr);
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1280, 800, 1.0f));
    controller.Update(Config::Read(), false);
    ShowRecap(controller);
    controller.Render();

    Rml::Element* card = InsightsDocument(controller)->GetElementById("recap-card");
    ASSERT_NE(card, nullptr);
    const Rml::Vector2f offset = card->GetAbsoluteOffset(Rml::BoxArea::Border);
    const Rml::Vector2f size = card->GetBox().GetSize(Rml::BoxArea::Border);
    ASSERT_GT(size.x, 300.0f);
    ASSERT_GT(size.y, 100.0f);

    const std::filesystem::path path = std::filesystem::temp_directory_path() / "omnistats_recap_test.png";
    std::filesystem::remove(path);
    std::string error;
    ASSERT_TRUE(RmlCapture::SaveBoundRenderTargetRegion(warp.context.Get(), static_cast<int>(offset.x), static_cast<int>(offset.y),
                                                        static_cast<int>(size.x), static_cast<int>(size.y),
                                                        card->GetComputedValues().border_top_left_radius(), path.wstring(), error))
        << error;
    EXPECT_GT(std::filesystem::file_size(path), 1024u);
    UINT width = 0, height = 0;
    const std::vector<unsigned char> png = DecodePngBgra(path, width, height);
    ASSERT_FALSE(png.empty());
    const auto alphaAt = [&](UINT x, UINT y) { return png[(static_cast<size_t>(y) * width + x) * 4 + 3]; };
    EXPECT_EQ(alphaAt(0, 0), 0);
    EXPECT_EQ(alphaAt(width - 1, 0), 0);
    EXPECT_EQ(alphaAt(0, height - 1), 0);
    EXPECT_EQ(alphaAt(width - 1, height - 1), 0);
    EXPECT_EQ(alphaAt(width / 2, height / 2), 255);
    std::filesystem::remove(path);
}

TEST_F(RmlUiControllerStateTest, BuildTrendSectionsIncludesLobbyStrengthSection) {
    std::vector<MatchOutcome> outcomes;
    std::vector<MatchMmrContext> mmrContext;
    for (int i = 0; i < 12; ++i) {
        const int64_t ts = 1'800'000'000 + i * 600;
        const bool win = (i % 2 == 0);
        outcomes.push_back({ts, 20, "Doubles", win});
        mmrContext.push_back({ts, "Doubles", win, 1000 + i * 5, false, 1000.0, 1080.0, 2, 2});
    }

    const TrendsReport trends = Insights::ComputeTrends(outcomes);
    const GapReport gap = Insights::ComputeGapTrends(mmrContext, "2v2");
    const std::vector<TrendSection> sections = InsightsView::BuildTrendSections(trends, gap);

    ASSERT_EQ(sections.size(), 5u);
    EXPECT_EQ(sections[0].title, "BY PLAYLIST");
    EXPECT_EQ(sections[1].title, "TIME OF DAY");
    EXPECT_EQ(sections[2].title, "GAMES INTO A SITTING");
    EXPECT_EQ(sections[3].title, "AFTER THE PREVIOUS GAME");
    EXPECT_EQ(sections[4].title, "LOBBY STRENGTH");
    EXPECT_NE(sections[4].subtitle.find("10 games"), std::string::npos);
    ASSERT_GE(sections[4].rows.size(), 5u);
    EXPECT_EQ(sections[4].rows[0].label, "Much stronger (+75 or more)");
    EXPECT_EQ(sections[4].rows[0].rate, "50%");
    EXPECT_EQ(sections[4].rows[0].games, "12 games");
    EXPECT_EQ(sections[4].rows[1].label, "Stronger (+25 to +75)");
    EXPECT_EQ(sections[4].rows[1].interval, "Need 10 more");
    EXPECT_TRUE(sections[4].rows[1].width.empty());
    EXPECT_EQ(sections[4].rows[2].label, "Even (±25)");
    EXPECT_EQ(sections[4].rows[3].label, "Weaker (-25 to -75)");
    EXPECT_EQ(sections[4].rows[4].label, "Much weaker (-75 or less)");

    const GapReport emptyGap = Insights::ComputeGapTrends(mmrContext, "1v1");
    const std::vector<TrendSection> emptySections = InsightsView::BuildTrendSections(trends, emptyGap);
    ASSERT_EQ(emptySections.size(), 5u);
    ASSERT_EQ(emptySections[4].rows.size(), 1u);
    EXPECT_NE(emptySections[4].rows[0].label.find("both full teams"), std::string::npos);
}

TEST(InsightsTrendView, SeparatesUncertainRatesFromCountsAndMissingMeasurements) {
    TrendsReport trends{.games = 100, .wins = 50, .byPlaylist = {{"Duel", 1, 1}, {"Doubles", 30, 24}}};
    Playstyle::AnalyticsTrendsReport analytics;
    analytics.totalKickoffs = 20;
    analytics.kickoffGames = 5;
    for (int i = 0; i < 4; ++i)
        analytics.teamFirstTouch.AddGame(1, 1);
    analytics.teamFirstTouch.AddGame(0, 16);
    const auto sections = InsightsView::BuildTrendSections(trends, {}, analytics);
    const auto& playlists = sections.front().rows;
    ASSERT_EQ(playlists.size(), 2u);
    EXPECT_EQ(playlists[0].rate, "100%");
    EXPECT_EQ(playlists[0].interval, "21% to 100%");
    EXPECT_EQ(playlists[0].tone, 0);
    EXPECT_GT(playlists[1].tone, 0);
    const auto& kickoffs = sections.back().rows;
    ASSERT_EQ(kickoffs.size(), 4u);
    EXPECT_EQ(kickoffs[0].rate, "80%");
    EXPECT_EQ(kickoffs[0].games, "5 games");
    EXPECT_EQ(kickoffs[0].interval, "20 kickoffs");
    EXPECT_EQ(kickoffs[1].games, "Unknown");
    EXPECT_TRUE(kickoffs[1].interval.empty());
    EXPECT_TRUE(kickoffs[2].width.empty());
    EXPECT_TRUE(kickoffs[2].interval.empty());
}

TEST_F(RmlUiControllerStateTest, SeasonTabRendersSummaryRewardAndPreviousSeason) {
    WarpDevice warp;
    if (!warp.Create(1280, 800)) GTEST_SKIP() << "WARP not available.";
    auto state = std::make_shared<UiState>();
    RmlUiController controller(state, nullptr);
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1280, 800, 1.0f));

    SeasonSummary current;
    current.season = {20, 1'700'000'000, 1'710'000'000, "rocket_league"};
    current.wins = 12;
    current.losses = 8;
    current.winRate = 0.6;
    current.totalMmrChange = 45;
    current.peakMmr = 1250;
    current.peakRank = "Champion II";
    current.playlists["2v2"] = {9, 6, 35};
    current.playlists["1v1"] = {3, 2, 10};
    SeasonSummary previous;
    previous.season = {19, 1'690'000'000, 1'700'000'000, "rocket_league"};
    previous.wins = 4;
    previous.losses = 6;
    previous.winRate = 0.4;
    previous.peakMmr = 1180;
    previous.peakRank = "Champion I";
    const std::vector<SeasonSummary> summaries{current, previous};
    const TrackedAccounts::SeasonReward reward{20, 4, 7, 1'705'000'000};

    ShowSeason(controller, summaries, reward, 1'705'000'000);
    controller.Render();
    RmlContext(controller)->Update();
    auto* doc = InsightsDocument(controller);
    ASSERT_NE(doc, nullptr);
    ASSERT_TRUE(doc->IsVisible());
    auto* card = doc->GetElementById("season-card");
    ASSERT_NE(card, nullptr);
    EXPECT_NE(card->GetInnerRML().find("SEASON 20"), std::string::npos);
    EXPECT_NE(card->GetInnerRML().find("20 ranked games"), std::string::npos);
    EXPECT_NE(card->GetInnerRML().find("60%"), std::string::npos);
    EXPECT_NE(card->GetInnerRML().find("1250"), std::string::npos);
    ASSERT_NE(card->QuerySelector(".reward-row"), nullptr);
    auto* rewardCount = card->QuerySelector(".reward-count");
    auto* rewardTier = card->QuerySelector(".reward-tier");
    ASSERT_NE(rewardCount, nullptr);
    ASSERT_NE(rewardTier, nullptr);
    EXPECT_NE(rewardCount->GetInnerRML().find("7 / 10"), std::string::npos);
    EXPECT_NE(rewardTier->GetInnerRML().find("Diamond"), std::string::npos);
    Rml::ElementList rows;
    card->QuerySelectorAll(rows, ".recap-mode-row");
    EXPECT_EQ(std::count_if(rows.begin(), rows.end(), [](Rml::Element* row) { return row->IsVisible(); }), 2);
    EXPECT_NE(card->GetInnerRML().find("Season 19"), std::string::npos);

    ShowSeason(controller, summaries, reward, 1'705'000'000, 19);
    controller.Render();
    RmlContext(controller)->Update();
    card = doc->GetElementById("season-card");
    ASSERT_NE(card, nullptr);
    EXPECT_NE(card->GetInnerRML().find("SEASON 19"), std::string::npos);
    auto* previousReward = card->QuerySelector(".reward-row");
    EXPECT_TRUE(!previousReward || !previousReward->IsVisible());
}

TEST_F(RmlUiControllerStateTest, SeasonTabRefreshesRewardsWithoutReloadingSummaries) {
    WarpDevice warp;
    if (!warp.Create(1280, 800)) GTEST_SKIP() << "WARP not available.";
    const auto now = static_cast<int64_t>(std::time(nullptr));
    const std::string account = "Steam|76561198000000001";
    auto state = std::make_shared<UiState>();
    LiveMatchStoreTestAccess::Update(*state->liveMatch, [&](MatchState& game) { game.myPrimaryId = account; });
    auto db = std::make_shared<DatabaseManager>();
    ASSERT_TRUE(db->Initialize(":memory:"));
    ASSERT_TRUE(db->UpsertSeasons({{20, now - 3600, now + 86400 * 30, "rocket_league"}}));
    const auto identity = TrackedAccounts::FromPrimaryId(account);
    ASSERT_TRUE(identity);
    ASSERT_EQ(db->RegisterTrackedAccount(TrackedAccounts::MakeRecord(
                  *identity, "Player", "Player", TrackedAccounts::DiscoverySource::Manual)),
              TrackedAccountInsertResult::Inserted);
    ASSERT_TRUE(db->SaveTrackedAccountRewards(account, 20, 4, 7, now - 1));

    auto fetcher = std::make_shared<MmrService>(state->liveMatch);
    auto worker = std::make_shared<WorkQueue>();
    auto accounts = std::make_shared<AccountManagerService>(db, fetcher, [now] { return now; }, worker);
    accounts->Start();
    worker->Drain();

    RmlUiController controller(state, db, accounts);
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1280, 800, 1.0f));
    OpenSeason(controller);
    auto& season = db->SeasonSummariesModel();
    ASSERT_TRUE(WaitForTestCondition([&] { return season.Read().state == database::ReadState::Ready; }));
    RefreshSeasonAt(controller, now, true);
    controller.Render();
    auto* doc = InsightsDocument(controller);
    ASSERT_NE(doc, nullptr);
    const auto hasReward = [&](std::string_view text) {
        const auto* reward = doc->QuerySelector(".reward-count");
        return reward && reward->GetInnerRML().find(text) != std::string::npos;
    };
    ASSERT_TRUE(hasReward("7 / 10"));
    const auto revision = season.Read().revision;

    ASSERT_EQ(fetcher->Queue().EnqueueTrackedAccount(account, "Player"), TrackedEnqueueResult::Queued);
    const auto request = fetcher->TakeNextTrackerRequest();
    ASSERT_TRUE(request);
    NormalizedProfileResult profile;
    profile.seasonRewards = SeasonRewards{4, 8};
    fetcher->PublishProfileResult(*request, profile);
    worker->Drain();

    RefreshSeasonAt(controller, now);
    controller.Render();
    EXPECT_TRUE(hasReward("8 / 10"));
    EXPECT_EQ(season.Read().revision, revision);
}

TEST_F(RmlUiControllerStateTest, SeasonCalendarChangesUpdateTheChipAndOpenHistoryFilter) {
    WarpDevice warp;
    if (!warp.Create(1280, 800)) GTEST_SKIP() << "WARP not available.";
    const auto now = static_cast<int64_t>(std::time(nullptr));
    auto state = std::make_shared<UiState>();
    LiveMatchStoreTestAccess::Update(*state->liveMatch, [](MatchState& game) { game.myPrimaryId = "Steam|season-history"; });
    auto db = std::make_shared<DatabaseManager>();
    ASSERT_TRUE(db->Initialize(":memory:"));
    ASSERT_TRUE(db->UpsertSeasons({{20, now - 3600, now + 86400, "rocket_league"}}));
    auto config = Config::Read();
    config.second_monitor_mode = true;
    config.show_season_countdown = true;
    config.show_season_recap = false;
    config.season_reminder_days = 0;
    RmlUiController controller(state, db);
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1280, 800, 1.0f));
    controller.Update(config, true);
    const auto ready = [&] { return db->SeasonSummariesModel().Read().state == database::ReadState::Ready; };
    ASSERT_TRUE(WaitForTestCondition(ready));
    controller.Update(config, false);

    const auto chip = [&] { return Document(controller)->GetElementById("season-topbar-root"); };
    ASSERT_NE(chip(), nullptr);
    EXPECT_NE(chip()->GetInnerRML().find("Season 20"), std::string::npos);
    OpenSeason(controller);
    ASSERT_TRUE(ViewAction(controller, "season-history"));
    EXPECT_TRUE(IsHistoryVisible(controller));
    EXPECT_EQ(HistoryModel(controller).DateFilter(), "this_season");
    EXPECT_EQ(HistoryModel(controller).BuildQuery(0, 1, now).fromUnix, now - 3600);

    ASSERT_TRUE(db->UpsertSeasons({{21, now - 1800, now + 86400 * 30, "rocket_league"}}));
    ASSERT_TRUE(WaitForTestCondition(ready));
    controller.Update(config, false);
    ASSERT_NE(chip(), nullptr);
    EXPECT_NE(chip()->GetInnerRML().find("Season 21"), std::string::npos);
    EXPECT_EQ(HistoryModel(controller).BuildQuery(0, 1, now).fromUnix, now - 1800);
}

TEST_F(RmlUiControllerStateTest, SeasonTabOpensEndedSeasonsAndTheirWrapped) {
    WarpDevice warp;
    if (!warp.Create(1280, 800)) GTEST_SKIP() << "WARP not available.";
    constexpr int64_t kDay = 86400;
    const auto now = static_cast<int64_t>(std::time(nullptr));
    const std::string account = "Steam|season-wrapped-history";
    auto state = std::make_shared<UiState>();
    LiveMatchStoreTestAccess::Update(*state->liveMatch, [&](MatchState& game) { game.myPrimaryId = account; });
    auto db = std::make_shared<DatabaseManager>();
    ASSERT_TRUE(db->Initialize(":memory:"));
    ASSERT_TRUE(db->UpsertSeasons({{20, now - 3600, now + kDay * 30, "rocket_league"},
                                   {19, now - kDay * 100, now - kDay * 10, "rocket_league"},
                                   {18, now - kDay * 200, now - kDay * 110, "rocket_league"}}));
    MatchSaveSnapshot match;
    match.matchGuid = "season-18-match";
    match.arenaName = "DFH Stadium";
    match.playlistId = 11;
    match.myTeam = match.winnerTeam = 0;
    match.validResult = true;
    match.myPrimaryId = account;
    match.endedAtUnixMs = (now - kDay * 150) * 1000;
    match.roster[account] = PlayerData{.primaryId = account, .team = 0, .mmr = 1200};
    db->SaveMatch(match);

    RmlUiController controller(state, db);
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1280, 800, 1.0f));
    OpenSeason(controller);
    ASSERT_TRUE(WaitForTestCondition([&] { return db->SeasonSummariesModel().Read().state == database::ReadState::Ready; }));
    RefreshSeasonAt(controller, now, true);
    auto* doc = InsightsDocument(controller);
    ASSERT_NE(doc, nullptr);
    const auto render = [&] {
        controller.Render();
        RmlContext(controller)->Update();
    };
    const auto visible = [&](const char* selector) {
        auto* element = doc->QuerySelector(selector);
        return element && element->IsVisible();
    };
    const auto cardHas = [&](const char* text) {
        auto* card = doc->GetElementById("season-card");
        return card && card->GetInnerRML().find(text) != std::string::npos;
    };
    render();
    Rml::ElementList steps;
    doc->QuerySelectorAll(steps, "#season-body .recap-stepper button");
    ASSERT_EQ(steps.size(), 3u);
    Rml::Element* back = steps[2];
    const auto& model = InsightsModel(controller);
    EXPECT_TRUE(cardHas("SEASON 20"));
    EXPECT_EQ(model.WrappedSeason(), 0);
    EXPECT_EQ(model.SeasonHistoryFilter(), "this_season");
    EXPECT_FALSE(back->IsVisible());

    Rml::ElementList rows;
    doc->QuerySelectorAll(rows, ".past-row.item");
    const auto row = std::find_if(rows.begin(), rows.end(), [](Rml::Element* e) { return e->GetAttribute<Rml::String>("data-season", "") == "18"; });
    ASSERT_NE(row, rows.end());
    Click(controller, *row);
    render();
    EXPECT_TRUE(cardHas("SEASON 18"));
    EXPECT_TRUE(cardHas("ran 90 days"));
    EXPECT_EQ(model.WrappedSeason(), 18);
    EXPECT_EQ(model.SeasonHistoryFilter(), "");
    EXPECT_TRUE(visible("[data-action='season-share-wrapped']"));
    auto* hideNames = doc->GetElementById("hide-season-names");
    ASSERT_TRUE(hideNames && hideNames->IsVisible());
    EXPECT_TRUE(model.HideSeasonNames());
    hideNames->Click();
    render();
    EXPECT_FALSE(model.HideSeasonNames());
    RefreshSeasonAt(controller, now, true);
    EXPECT_FALSE(model.HideSeasonNames());
    EXPECT_FALSE(visible("[data-action='season-history']"));
    ViewAction(controller, "season-history");
    EXPECT_FALSE(IsHistoryVisible(controller));

    EXPECT_TRUE(back->IsVisible());
    EXPECT_TRUE(steps[0]->HasAttribute("disabled"));
    Click(controller, steps[1]);
    render();
    EXPECT_TRUE(cardHas("SEASON 19"));
    EXPECT_EQ(model.WrappedSeason(), 0);
    EXPECT_EQ(model.SeasonHistoryFilter(), "last_season");

    Click(controller, back);
    render();
    EXPECT_TRUE(cardHas("SEASON 20"));
    EXPECT_FALSE(back->IsVisible());
}

TEST(InsightsSessionView, RestartShowsMostRecentSavedSessionUntilTheFirstNewMatch) {
    InsightsView view;
    SessionRecap live{.valid = true, .account = "Steam|A"};
    SessionRecap recent{.valid = true, .endedAtUnix = 1000, .id = 21, .account = "Steam|A"};
    recent.totals.wins = 2;
    recent.gamemodes["casual"] = {2, 0, 2};
    auto older = recent;
    older.id = 20;
    view.SetLiveAndEndedSession(live, {}, false);
    view.SetHistory(live.account, true, {}, {}, {}, {recent, older});
    EXPECT_EQ(view.DisplayedRecap().id, 21);
    EXPECT_FALSE(view.DisplayedIsLive());
    EXPECT_EQ(view.RecapTitle(), "My last session");
    EXPECT_EQ(view.RecapMmrLabel(), "Casual MMR change");
    view.SetLiveAndEndedSession(live, {}, false);
    EXPECT_EQ(view.DisplayedRecap().id, 21);
    live.totals.losses = 1;
    view.SetLiveAndEndedSession(live, {}, false);
    EXPECT_TRUE(view.DisplayedIsLive());
    EXPECT_EQ(view.DisplayedRecap().Games(), 1);
    ASSERT_TRUE(view.OpenSessionById(20));
    ++live.totals.wins;
    view.SetLiveAndEndedSession(live, {}, false);
    EXPECT_EQ(view.DisplayedRecap().id, 20);
    view.ClearArchivedSelection();
    view.SetLiveAndEndedSession({.valid = true, .account = "Steam|B"}, {}, false);
    EXPECT_FALSE(view.RecapHasGames());
}

TEST(InsightsSessionView, HistoryRefreshRebindsDisplayedRecapAndComparisonById) {
    InsightsView view;
    SessionRecap selected{.valid = true, .endedAtUnix = 1000, .id = 11, .account = "Steam|A"};
    selected.totals.wins = 1;
    SessionRecap previous = selected;
    previous.id = 10;
    previous.totals.mmrChangeByPlaylist["2v2"] = 5;
    view.SetSessions({selected, previous});
    ASSERT_TRUE(view.OpenSessionById(11));
    view.ToggleCompareWithPrevious();
    ASSERT_TRUE(view.IsComparingWithPrevious());

    selected.totals.losses = 1;
    selected.totals.mmrChangeByPlaylist["2v2"] = 12;
    auto newer = previous;
    newer.id = 12;
    view.SetHistory("Steam|A", true, {}, {}, {}, {newer, selected, previous});
    EXPECT_TRUE(view.ViewingArchivedSession());
    EXPECT_EQ(view.SelectedSessionIndex(), 1u);
    EXPECT_EQ(view.DisplayedRecap().id, 11);
    EXPECT_EQ(view.DisplayedRecap().Games(), 2);
    EXPECT_EQ(view.RecapMmr(), "+12");
    EXPECT_TRUE(view.IsComparingWithPrevious());
    ASSERT_GT(view.CompareRows().size(), 3u);
    EXPECT_EQ(view.CompareRows()[3].delta, "+7");
    view.SetSessions({});
    EXPECT_FALSE(view.ViewingArchivedSession());
    EXPECT_FALSE(view.RecapHasGames());
}

TEST(InsightsSessionView, ConfirmationsFollowTransientRecapIntoDatabaseWithoutMatchingTimestampSibling) {
    InsightsView view;
    SessionRecap ended{.valid = true, .endedAtUnix = 1000, .account = "Steam|A", .ratingGeneration = "gen-A"};
    ended.totals.wins = 1;
    auto sibling = ended;
    sibling.id = 22;
    sibling.ratingGeneration = "gen-B";
    view.SetLiveAndEndedSession({}, ended, true);
    view.SetSessions({sibling});
    ASSERT_EQ(view.SessionRows().size(), 2u);
    ASSERT_TRUE(view.OpenSession(0));
    ended.totals.losses = 1;
    view.SetLiveAndEndedSession({}, ended, true);
    EXPECT_EQ(view.DisplayedRecap().Games(), 2);
    ended.id = 21;
    ended.totals.goals = 4;
    view.SetSessions({sibling, ended});
    EXPECT_EQ(view.SelectedSessionIndex(), 1u);
    EXPECT_EQ(view.DisplayedRecap().id, 21);
    EXPECT_EQ(view.DisplayedRecap().totals.goals, 4);
    EXPECT_EQ(view.SessionRows().size(), 2u);
}

TEST(InsightsSessionView, PartialChangeShowsCoverageWithoutAComparisonDelta) {
    InsightsView view;
    SessionRecap live{.valid = true, .account = "Steam|A"};
    live.totals.wins = 2;
    live.totals.SetRating({.ranked = {SessionRating::Status::Partial, 10, 1, 2}});
    SessionRecap previous{.valid = true, .endedAtUnix = 1000, .id = 1, .account = "Steam|A"};
    previous.totals.wins = 1;
    previous.totals.SetRating({.ranked = {SessionRating::Status::Complete, 6, 1, 1}});
    view.SetLiveAndEndedSession(live, {}, false);
    view.SetSessions({previous});
    EXPECT_EQ(view.RecapMmr(), "+10");
    EXPECT_NE(view.RecapMmrLabel().find("1/2 confirmed"), std::string::npos);
    ASSERT_EQ(view.SessionRows().size(), 2u);
    EXPECT_EQ(view.SessionRows()[0].mmr_coverage, "1/2 confirmed");
    ASSERT_GT(view.CompareRows().size(), 3u);
    EXPECT_EQ(view.CompareRows()[3].current_coverage, "1/2 confirmed");
    EXPECT_EQ(view.CompareRows()[3].delta, "–");
    EXPECT_EQ(view.CompareRows()[3].tone, 0);

    live.totals.SetRating({.ranked = {SessionRating::Status::Complete, 15, 2, 2}});
    view.SetLiveAndEndedSession(live, {}, false);
    EXPECT_EQ(view.CompareRows()[3].delta, "+9");
    EXPECT_TRUE(view.SessionRows()[0].mmr_coverage.empty());
    previous.totals.SetRating({.ranked = {SessionRating::Status::Unknown, {}, 1, 2}});
    view.SetSessions({previous});
    EXPECT_EQ(view.CompareRows()[3].previous_coverage, "1/2 confirmed");
    EXPECT_EQ(view.CompareRows()[3].delta, "–");
}

TEST_F(RmlUiControllerStateTest, SessionsTabRendersRowsOpensArchivedRecapAndComparesWithPrevious) {
    WarpDevice warp;
    if (!warp.Create(1280, 800)) GTEST_SKIP() << "WARP not available.";

    const std::string pid = "Steam|sessions-ui";
    auto state = std::make_shared<UiState>();
    auto db = std::make_shared<DatabaseManager>();
    ASSERT_TRUE(db->Initialize(":memory:"));

    // Seed 6 archived sessions (enough for top/bottom 10% best/worst badges) plus 1 backfilled session without MMR.
    const int mmrDeltas[] = {35, 18, 9, -4, -12, -28};
    for (int i = 0; i < 6; ++i) {
        SessionRecap s;
        s.valid = true;
        s.account = pid;
        s.startedAtUnix = 1'770'000'000 + i * 10'000;
        s.endedAtUnix = s.startedAtUnix + 3600;
        s.sessionGeneration = static_cast<uint64_t>(i + 1);
        s.totals.wins = 3 + (i % 2);
        s.totals.losses = 2;
        s.totals.goals = 4 + i;
        s.totals.saves = 3;
        s.totals.mmrChangeByPlaylist["2v2"] = mmrDeltas[i];
        s.gamemodes["2v2"] = {s.totals.wins, s.totals.losses, s.totals.wins + s.totals.losses};
        ASSERT_GT(db->SaveSession(s), 0);
    }
    {
        SessionRecap backfilled;
        backfilled.valid = true;
        backfilled.account = pid;
        backfilled.source = "backfill";
        backfilled.startedAtUnix = 1'769'900'000;
        backfilled.endedAtUnix = 1'769'901'800;
        backfilled.totals.wins = 2;
        backfilled.totals.losses = 1;
        ASSERT_GT(db->SaveSession(backfilled), 0);
    }

    LiveMatchStoreTestAccess::Update(*state->liveMatch, [&](MatchState& ms) {
        ms.myPrimaryId = pid;
        ms.sessionTotals.wins = 1;
        ms.sessionTotals.losses = 0;
        ms.sessionTotals.mmrChangeByPlaylist["2v2"] = 10;
    });

    RmlUiController controller(state, db);
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1280, 800, 1.0f));
    controller.Update(Config::Read(), false);
    controller.OpenInsights();
    ASSERT_TRUE(WaitForTestCondition([&] { return db->InsightsModel().Read().state == database::ReadState::Ready; }));
    controller.Update(Config::Read(), false);
    controller.Render();

    Rml::ElementDocument* doc = InsightsDocument(controller);
    ASSERT_NE(doc, nullptr);

    // Switch to Sessions tab.
    Rml::ElementList tabs;
    doc->QuerySelectorAll(tabs, "[data-action='insights-tab'][data-tab='sessions']");
    ASSERT_EQ(tabs.size(), 1u);
    Click(controller, tabs.front());
    controller.Render();

    Rml::ElementList sessionRows;
    doc->QuerySelectorAll(sessionRows, ".session-row.item");
    // 1 Live session + 7 archived sessions = 8 rows.
    ASSERT_EQ(sessionRows.size(), 8u);
    EXPECT_NE(sessionRows[0]->GetInnerRML().find("Live"), std::string::npos);

    // Verify Best (+35) and Worst (-28) badges and "–" for unknown MMR exist in the rendered table.
    Rml::Element* table = doc->QuerySelector(".sessions-table");
    ASSERT_NE(table, nullptr);
    const std::string tableRml = table->GetInnerRML();
    EXPECT_NE(tableRml.find("Best"), std::string::npos);
    EXPECT_NE(tableRml.find("Worst"), std::string::npos);
    EXPECT_NE(tableRml.find("–"), std::string::npos);

    // Clicking an archived session opens it in the Recap tab and populates the recap card.
    Click(controller, sessionRows[1]);
    controller.Render();

    Rml::Element* card = doc->GetElementById("recap-card");
    ASSERT_NE(card, nullptr);
    EXPECT_NE(card->GetInnerRML().find("-28"), std::string::npos);

    // Toggle "Compare with previous" and verify comparison rows render.
    Rml::ElementList compareBtns;
    doc->QuerySelectorAll(compareBtns, "[data-action='recap-compare']");
    ASSERT_EQ(compareBtns.size(), 1u);
    Click(controller, compareBtns.front());
    controller.Render();
    EXPECT_NE(card->GetInnerRML().find("Compared with"), std::string::npos);

    // Step to the next older session via › button.
    Rml::ElementList nextBtns;
    doc->QuerySelectorAll(nextBtns, "[data-action='recap-next-session']");
    ASSERT_EQ(nextBtns.size(), 1u);
    Click(controller, nextBtns.front());
    controller.Render();
    EXPECT_NE(card->GetInnerRML().find("-12"), std::string::npos);
    Rml::Element* stepLabel = doc->QuerySelector(".recap-stepper .label.mono");
    ASSERT_NE(stepLabel, nullptr);
    EXPECT_EQ(stepLabel->GetInnerRML(), "3 / 8");

    Rml::ElementList prevBtns;
    doc->QuerySelectorAll(prevBtns, "[data-action='recap-prev-session']");
    ASSERT_EQ(prevBtns.size(), 1u);
    EXPECT_FALSE(prevBtns.front()->HasAttribute("disabled"));
    Click(controller, prevBtns.front());
    controller.Render();
    EXPECT_EQ(stepLabel->GetInnerRML(), "2 / 8");

    for (int i = 0; i < 10; ++i) {
        Click(controller, nextBtns.front());
        controller.Render();
    }
    EXPECT_EQ(stepLabel->GetInnerRML(), "8 / 8");
    EXPECT_TRUE(nextBtns.front()->HasAttribute("disabled"));
    EXPECT_FALSE(prevBtns.front()->HasAttribute("disabled"));
}

namespace {
    template <typename Predicate>
    bool WaitForHistoryResponse(RmlUiController& controller, Predicate ready) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
        do {
            controller.Update(Config::Read(), false);
            if (ready()) {
                controller.Render();
                return true;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        } while (std::chrono::steady_clock::now() < deadline);
        return false;
    }
} // namespace

TEST_F(RmlUiControllerStateTest, HistoryViewOpensClosesAndOpensDetail) {
    WarpDevice warp;
    if (!warp.Create(1280, 800)) GTEST_SKIP() << "WARP not available.";

    auto state = std::make_shared<UiState>();
    auto db = std::make_shared<DatabaseManager>();
    ASSERT_TRUE(db->Initialize(":memory:"));

    const std::string me = "Steam|76561198000000001|0";
    LiveMatchStoreTestAccess::Update(*state->liveMatch, [&](MatchState& ms) {
        ms.myPrimaryId = me;
    });

    for (int i = 0; i < 2; ++i) {
        MatchSaveSnapshot snap;
        snap.arenaName = i == 0 ? "DFH Stadium" : "Mannfield";
        snap.matchGuid = "ui-hist-guid-" + std::to_string(i + 1);
        snap.playlistId = 11;
        snap.myTeam = 0;
        snap.winnerTeam = i == 0 ? 0 : 1;
        snap.validResult = true;
        snap.score[0] = i == 0 ? 3 : 1;
        snap.score[1] = i == 0 ? 1 : 2;
        snap.endedAtUnixMs = 1'700'100'000'000LL + i * 600'000LL;
        snap.durationSeconds = 300.0f;
        snap.myPrimaryId = me;
        snap.roster[me] = PlayerData{.primaryId = me, .name = "Me", .team = 0, .mmr = 1200 + i * 9, .goals = 2, .saves = 1, .shots = 4};
        snap.roster["Epic|zylo"] = PlayerData{.primaryId = "Epic|zylo", .name = "Zylo", .team = 0, .mmr = 1190, .goals = 1, .assists = 1};
        snap.roster["PS4|opp1"] = PlayerData{.primaryId = "PS4|opp1", .name = "Opp1", .team = 1, .mmr = 1205, .goals = 1};
        snap.roster["XboxOne|opp2"] = PlayerData{.primaryId = "XboxOne|opp2", .name = "Opp Two+X", .team = 1, .mmr = 1195, .saves = 2};
        snap.roster["Unknown|bot"] = PlayerData{.primaryId = "Unknown|bot", .name = "Bot", .team = 1};
        snap.roster["Epic|nameless"] = PlayerData{.primaryId = "Epic|nameless", .team = 1};
        db->SaveMatch(snap);
    }
    ASSERT_EQ(sqlite3_exec(db->GetRawDb(), "DELETE FROM MatchPlayerStats;", nullptr, nullptr, nullptr), SQLITE_OK);

    RmlUiController controller(state, db);
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1280, 800, 1.0f));
    auto config = Config::Read();
    config.show_previous_games_summary = true;
    config.overlay_layout = OverlayLayout::DefaultOverlayLayout();
    for (auto& container : config.overlay_layout.containers) {
        if (container.id == "previous_games") container.visibility.mode = OverlayLayout::Visibility::Always;
    }
    controller.Update(config);
    EXPECT_FALSE(controller.WantsAttention());
    EXPECT_FALSE(IsHistoryVisible(controller));

    // 1. Open History view; overlay stays drawn and interactive while open
    controller.OpenHistory();
    EXPECT_TRUE(IsHistoryVisible(controller));
    EXPECT_TRUE(controller.WantsAttention());
    EXPECT_TRUE(controller.WantsInteraction());

    ASSERT_TRUE(WaitForHistoryResponse(controller, [&] { return !HistoryModel(controller).IsLoading(); }));

    EXPECT_EQ(HistoryModel(controller).TotalCount(), 2);
    ASSERT_EQ(HistoryModel(controller).Rows().size(), 2u);
    EXPECT_EQ(HistoryModel(controller).Rows()[0].arena, "Mannfield");
    EXPECT_EQ(HistoryModel(controller).Rows()[0].mmr_delta, "+9");
    EXPECT_EQ(HistoryDocument(controller)->QuerySelector(".history-count"), nullptr);
    auto* headerSubtitle = HistoryDocument(controller)->QuerySelector(".view-header .label");
    ASSERT_NE(headerSubtitle, nullptr);
    EXPECT_EQ(headerSubtitle->GetInnerRML(), "2 matches");

    // 3. Click a row in HistoryDocument to open Match Detail modal
    Rml::ElementList rowElements;
    ASSERT_NE(HistoryDocument(controller), nullptr);
    HistoryDocument(controller)->QuerySelectorAll(rowElements, ".history-row.item");
    ASSERT_FALSE(rowElements.empty());
    Click(controller, rowElements.front());

    ASSERT_TRUE(WaitForHistoryResponse(controller, [&] { return static_cast<bool>(HistoryModel(controller).Detail()); }));

    EXPECT_TRUE(HistoryModel(controller).IsDetailOpen());
    ASSERT_TRUE(HistoryModel(controller).Detail());
    EXPECT_EQ(HistoryModel(controller).Detail()->matchId, 2);
    EXPECT_NE(HistoryDocument(controller)->GetElementById("history-detail-modal"), nullptr);

    auto* hideNames = HistoryDocument(controller)->GetElementById("hide-match-names");
    ASSERT_NE(hideNames, nullptr);
    EXPECT_EQ(HistoryModel(controller).FormatScoreboardText().find("Zylo"), std::string::npos);
    hideNames->Click();
    controller.Render();
    const std::string summaryText = HistoryModel(controller).FormatScoreboardText();
    EXPECT_NE(summaryText.find("Mannfield"), std::string::npos);
    EXPECT_NE(summaryText.find("1200 → 1209 (+9)"), std::string::npos);
    EXPECT_NE(summaryText.find("Zylo"), std::string::npos);
    EXPECT_NE(summaryText.find("With 1-0"), std::string::npos);
    EXPECT_NE(summaryText.find("Vs 1-0"), std::string::npos);

    auto* scoreboard = HistoryDocument(controller)->QuerySelector("[data-tab='scoreboard']");
    ASSERT_NE(scoreboard, nullptr);
    Click(controller, scoreboard);
    controller.Render();
    Rml::ElementList playerNames;
    HistoryDocument(controller)->QuerySelectorAll(playerNames, ".history-sb-name");
    const auto expectProfile = [&](const char* name, bool opens) {
        SCOPED_TRACE(name);
        const auto it = std::find_if(playerNames.begin(), playerNames.end(), [=](auto* element) {
            return element->GetInnerRML() == name;
        });
        ASSERT_NE(it, playerNames.end());
        EXPECT_NE((*it)->GetComputedValues().display(), Rml::Style::Display::None);
        EXPECT_EQ((*it)->IsClassSet("player-link"), opens);
        EXPECT_EQ((*it)->GetAttribute<Rml::String>("data-action", ""), opens ? "player-profile-open" : "");
    };
    expectProfile("Me", true);
    expectProfile("Zylo", true);
    expectProfile("Opp Two+X", true);
    expectProfile("Bot", false);
    expectProfile("Opponent 1", false);
    EXPECT_EQ(summaryText.find("Epic|nameless"), std::string::npos);

    // 4. First Escape closes detail modal; a later filter query must not reopen it; second Escape closes History view
    EXPECT_TRUE(controller.ProcessWindowMessage(nullptr, WM_KEYDOWN, VK_ESCAPE, 0));
    EXPECT_FALSE(HistoryModel(controller).IsDetailOpen());
    EXPECT_TRUE(IsHistoryVisible(controller));

    auto* lossFilter = HistoryDocument(controller)->QuerySelector("[data-action='history-filter'][data-result='loss']");
    ASSERT_NE(lossFilter, nullptr);
    Click(controller, lossFilter);
    ASSERT_TRUE(WaitForHistoryResponse(controller, [&] { return !HistoryModel(controller).IsLoading(); }));
    EXPECT_EQ(HistoryModel(controller).TotalCount(), 1);
    EXPECT_FALSE(HistoryModel(controller).IsDetailOpen());

    EXPECT_TRUE(controller.ProcessWindowMessage(nullptr, WM_KEYDOWN, VK_ESCAPE, 0));
    EXPECT_FALSE(IsHistoryVisible(controller));
    EXPECT_FALSE(controller.WantsAttention());

    // Previous Games links remain available. The in-game summary only offers actions while the overlay is interactive.
    controller.Update(config, false);
    RmlContext(controller)->Update();
    auto* previousGames = OverlayRoot(controller)->QuerySelector("[data-live-widget='previous-games']");
    ASSERT_NE(previousGames, nullptr);
    EXPECT_NE(previousGames->QuerySelector(".previous-games-view-all[data-action='history-open']"), nullptr);
    EXPECT_NE(previousGames->QuerySelector(".match-data[data-action='history-open'][data-match-id='2']"), nullptr);

    LiveMatchStoreTestAccess::Update(*state->liveMatch, [](MatchState& ms) {
        ms.matchGuid = "ui-hist-guid-2";
        ms.lastMatchWasVoid = false;
        ms.matchSummaryMyTeam = 0;
        ms.matchSummaryWinnerTeam = 1;
        ms.matchSummaryScore = {1, 2};
        ++ms.summarySequence;
        ms.summaryMatchGeneration = ms.activeMatchGeneration;
        ms.matchSummaryStartMs = RmlUiDetail::SteadyNowMs();
    });
    config.show_match_summary = true;
    controller.Update(config);
    controller.Render();
    auto* summary = OverlayRoot(controller)->QuerySelector("[data-card='match-summary']");
    ASSERT_NE(summary, nullptr);
    EXPECT_EQ(summary->QuerySelector(".match-summary-actions"), nullptr);

    state->ui.showMenu = true;
    controller.Update(config, false);
    controller.Render();
    ASSERT_NE(OverlayRoot(controller), nullptr);
    auto* detailsBtn = OverlayRoot(controller)->QuerySelector("[data-action='history-open'][data-source='match-summary']");
    ASSERT_NE(detailsBtn, nullptr);
    Click(controller, detailsBtn);

    ASSERT_TRUE(WaitForHistoryResponse(controller, [&] { return static_cast<bool>(HistoryModel(controller).Detail()); }));
    EXPECT_TRUE(IsHistoryVisible(controller));
    EXPECT_TRUE(HistoryModel(controller).IsDetailOpen());
    ASSERT_TRUE(HistoryModel(controller).Detail());
    EXPECT_EQ(HistoryModel(controller).Detail()->matchId, 2);
    controller.OpenHistory();
    EXPECT_TRUE(controller.ProcessWindowMessage(nullptr, WM_KEYDOWN, VK_ESCAPE, 0));
    EXPECT_TRUE(controller.ProcessWindowMessage(nullptr, WM_KEYDOWN, VK_ESCAPE, 0));
}

TEST_F(RmlUiControllerStateTest, HistoryStepsThroughMissingAndRecordedScoresInFilteredOrder) {
    WarpDevice warp;
    if (!warp.Create(1280, 800)) GTEST_SKIP() << "WARP not available.";
    auto state = std::make_shared<UiState>();
    auto db = std::make_shared<DatabaseManager>();
    ASSERT_TRUE(db->Initialize(":memory:"));
    ASSERT_EQ(sqlite3_exec(db->GetRawDb(), R"(
        INSERT INTO Matches(id,timestamp,match_guid,gamemode,win,our_score,their_score)
        VALUES(1,'2024-01-01 12:00:00','unknown','2v2',1,NULL,NULL),
              (2,'2024-01-01 12:10:00','home','2v2',0,0,0),
              (3,'2024-01-01 12:20:00','partial-home','2v2',0,NULL,2),
              (4,'2024-01-01 12:30:00','partial-visitor','2v2',1,3,NULL),
              (5,'2024-01-01 12:40:00','visitor','2v2',1,0,0);
        INSERT INTO MatchPlayers(match_id,primary_id,name,team,mmr,is_opponent)
        SELECT id,'Steam|scores','Me',CASE WHEN id IN (4,5) THEN 1 ELSE 0 END,1200,0 FROM Matches;
    )",
                           nullptr, nullptr, nullptr),
              SQLITE_OK);
    LiveMatchStoreTestAccess::SetLocalPrimaryId(*state->liveMatch, "Steam|scores");
    RmlUiController controller(state, db);
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1280, 800, 1.0f));
    controller.Update(Config::Read(), false);
    controller.OpenHistory();
    auto* doc = HistoryDocument(controller);
    auto& view = HistoryModel(controller);
    ASSERT_TRUE(WaitForHistoryResponse(controller, [&] { return !view.IsLoading() && view.Rows().size() == 5; }));
    auto* filters = doc->GetElementById("history-more-filters");
    ASSERT_NE(filters, nullptr);
    filters->Click();
    controller.Render();
    auto* oldest = doc->QuerySelector("[data-sort='oldest']");
    ASSERT_NE(oldest, nullptr);
    oldest->Click();
    ASSERT_TRUE(WaitForHistoryResponse(controller, [&] {
        return !view.IsLoading() && !view.Rows().empty() && view.Rows().front().match_id == "1";
    }));
    ASSERT_EQ(view.Rows().size(), 5u);
    auto* first = doc->QuerySelector(".history-row.item");
    ASSERT_NE(first, nullptr);
    first->Click();
    for (int id = 1; id <= 5; ++id) {
        SCOPED_TRACE(id);
        ASSERT_TRUE(WaitForHistoryResponse(controller, [&] { return view.Detail() && view.Detail()->matchId == id; }));
        const bool hasScore = id == 2 || id == 5;
        const bool win = id == 1 || id == 4 || id == 5;
        const auto& row = view.Rows()[id - 1];
        EXPECT_EQ(row.result, win ? "Win" : "Loss");
        EXPECT_EQ(row.score, hasScore ? "0-0" : "No score");
        EXPECT_TRUE(row.badges.empty());
        EXPECT_EQ(view.Detail()->hasScore, hasScore);
        EXPECT_EQ(doc->QuerySelector(".history-detail-result")->GetInnerRML(), win ? "WIN" : "LOSS");
        EXPECT_EQ(doc->QuerySelector(".history-detail-score")->GetInnerRML(), hasScore ? "0 - 0" : "No score");
        EXPECT_EQ(doc->QuerySelector("[data-action='history-share-card']")->IsVisible(), hasScore);
        EXPECT_TRUE(view.FormatScoreboardText().starts_with(std::string(win ? "WIN " : "LOSS ") + (hasScore ? "0-0" : "No score")));
        auto* goals = doc->QuerySelector(".history-compare-row .history-cmp-our.mono");
        ASSERT_EQ(goals != nullptr, hasScore);
        if (goals) EXPECT_EQ(goals->GetInnerRML(), "0");
        auto* next = doc->GetElementById("history-next");
        ASSERT_NE(next, nullptr);
        EXPECT_EQ(next->HasAttribute("disabled"), id == 5);
        if (id != 5) next->Click();
    }
    doc->QuerySelector("[data-tab='scoreboard']")->Click();
    controller.Render();
    doc->GetElementById("history-previous")->Click();
    ASSERT_TRUE(WaitForHistoryResponse(controller, [&] { return view.Detail() && view.Detail()->matchId == 4; }));
    EXPECT_EQ(view.DetailTab(), "scoreboard");
    doc->QuerySelector("[data-action='history-close-detail']")->Click();
    EXPECT_FALSE(view.IsDetailOpen());
    EXPECT_EQ(view.SortFilter(), "oldest");
}

TEST_F(RmlUiControllerStateTest, HistoryCollapsedFiltersClearOneConstraintAndReload) {
    WarpDevice warp;
    if (!warp.Create(800, 600)) GTEST_SKIP() << "WARP not available.";
    auto state = std::make_shared<UiState>();
    auto db = std::make_shared<DatabaseManager>();
    ASSERT_TRUE(db->Initialize(":memory:"));
    ASSERT_EQ(sqlite3_exec(db->GetRawDb(), R"(
        INSERT INTO Matches(id,timestamp,match_guid,gamemode,arena,win,playlist_id)
        VALUES(1,'2024-01-01 12:00:00','one','2v2','Mannfield',1,11),
              (2,'2024-01-01 12:10:00','two','2v2','DFH Stadium',1,11);
        INSERT INTO MatchPlayers(match_id,primary_id,name,team,mmr,is_opponent)
        VALUES(1,'Steam|filters','Me',0,1200,0),(1,'Epic|mate','Mate',0,1200,0),
              (2,'Steam|filters','Me',0,1200,0),(2,'Epic|other','Other',0,1200,0);
    )",
                           nullptr, nullptr, nullptr),
              SQLITE_OK);
    LiveMatchStoreTestAccess::SetLocalPrimaryId(*state->liveMatch, "Steam|filters");
    RmlUiController controller(state, db);
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 800, 600, 1.0f));
    controller.Update(Config::Read(), false);
    controller.OpenHistory();
    auto* doc = HistoryDocument(controller);
    auto& view = HistoryModel(controller);
    ASSERT_TRUE(WaitForHistoryResponse(controller, [&] { return !view.IsLoading() && view.TotalCount() == 2; }));
    view.SetLineup("Mate", {"Epic|mate"}, 11);
    view.SetArenaFilter("Mannfield");
    view.SetAgainstPlayer("Other");
    view.SetDateFilter("7d");
    view.SetSortFilter("oldest");
    controller.Render();
    auto* wins = doc->QuerySelector("[data-result='win']");
    ASSERT_NE(wins, nullptr);
    wins->Click();
    ASSERT_TRUE(WaitForHistoryResponse(controller, [&] { return !view.IsLoading() && view.TotalCount() == 0; }));
    auto* active = doc->QuerySelector(".history-active-filters");
    ASSERT_NE(active, nullptr);
    Rml::ElementList filters;
    active->QuerySelectorAll(filters, "button");
    ASSERT_EQ(filters.size(), 5u);
    for (auto* filter : filters) {
        ASSERT_TRUE(filter->IsVisible());
        EXPECT_LE(filter->GetAbsoluteOffset().x + filter->GetOffsetWidth(), 800.0f);
    }
    filters[0]->Click();
    ASSERT_TRUE(WaitForHistoryResponse(controller, [&] { return !view.IsLoading() && view.DateFilter() == "all"; }));
    EXPECT_EQ(view.SortFilter(), "oldest");
    filters[3]->Click();
    ASSERT_TRUE(WaitForHistoryResponse(controller, [&] { return !view.IsLoading() && view.TotalCount() == 1; }));
    EXPECT_TRUE(view.AgainstPlayer().empty());
    EXPECT_EQ(view.ArenaFilter(), "Mannfield");
    EXPECT_EQ(view.BuildQuery().lineupPlaylistId, 11);
    filters[4]->Click();
    ASSERT_TRUE(WaitForHistoryResponse(controller, [&] { return !view.IsLoading() && view.ArenaFilter().empty(); }));
    EXPECT_EQ(view.TotalCount(), 1);
    filters[2]->Click();
    ASSERT_TRUE(WaitForHistoryResponse(controller, [&] { return !view.IsLoading() && view.TotalCount() == 2; }));
    EXPECT_TRUE(view.WithPlayer().empty());
    EXPECT_TRUE(view.BuildQuery().teammateIds.empty());
    EXPECT_EQ(view.BuildQuery().lineupPlaylistId, -1);
    EXPECT_EQ(view.PlaylistFilter(), "2v2");
    EXPECT_EQ(view.ResultFilter(), "win");
    EXPECT_EQ(view.Rows().front().match_id, "1");
    filters[1]->Click();
    ASSERT_TRUE(WaitForHistoryResponse(controller, [&] { return !view.IsLoading() && view.SortFilter() == "newest"; }));
    EXPECT_EQ(view.Rows().front().match_id, "2");
    EXPECT_FALSE(active->IsVisible());
}

TEST_F(RmlUiControllerStateTest, HistoryLoadMoreRetainsRowsAndSelectionAfterWrite) {
    WarpDevice warp;
    if (!warp.Create(1280, 800)) GTEST_SKIP() << "WARP not available.";

    auto state = std::make_shared<UiState>();
    auto db = std::make_shared<DatabaseManager>();
    ASSERT_TRUE(db->Initialize(":memory:"));

    const std::string me = "Steam|hist_more_user";
    LiveMatchStoreTestAccess::Update(*state->liveMatch, [&](MatchState& ms) { ms.myPrimaryId = me; });
    const int matchCount = HistoryView::kPageSize + 1;
    const auto saveMatch = [&](int i) {
        MatchSaveSnapshot snap;
        snap.arenaName = "DFH Stadium";
        snap.matchGuid = "hist-more-" + std::to_string(i);
        snap.playlistId = 11;
        snap.myTeam = 0;
        snap.winnerTeam = 0;
        snap.validResult = true;
        snap.score[0] = 2;
        snap.score[1] = 1;
        snap.endedAtUnixMs = 1'700'100'000'000LL + i * 600'000LL;
        snap.myPrimaryId = me;
        snap.roster[me] = PlayerData{.primaryId = me, .name = "Me", .team = 0, .mmr = 1200};
        db->SaveMatch(snap);
    };
    for (int i = 0; i < matchCount; ++i)
        saveMatch(i);

    RmlUiController controller(state, db);
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1280, 800, 1.0f));
    controller.Update(Config::Read(), false);

    controller.OpenHistory();
    ASSERT_TRUE(WaitForHistoryResponse(controller, [&] { return !HistoryModel(controller).IsLoading(); }));
    ASSERT_EQ(HistoryModel(controller).Rows().size(), static_cast<size_t>(HistoryView::kPageSize));

    auto* more = HistoryDocument(controller)->QuerySelector("[data-action='history-more']");
    ASSERT_NE(more, nullptr);
    Click(controller, more);
    Click(controller, more);
    EXPECT_EQ(HistoryModel(controller).Rows().size(), static_cast<size_t>(HistoryView::kPageSize));
    ASSERT_TRUE(WaitForHistoryResponse(controller, [&] { return !HistoryModel(controller).IsLoading(); }));
    EXPECT_EQ(HistoryModel(controller).Rows().size(), static_cast<size_t>(matchCount));

    Rml::ElementList rowElements;
    HistoryDocument(controller)->QuerySelectorAll(rowElements, ".history-row.item");
    ASSERT_FALSE(rowElements.empty());
    Click(controller, rowElements.front());
    ASSERT_TRUE(WaitForHistoryResponse(controller, [&] { return static_cast<bool>(HistoryModel(controller).Detail()); }));
    EXPECT_TRUE(HistoryModel(controller).IsDetailOpen());
    EXPECT_EQ(HistoryModel(controller).Rows().size(), static_cast<size_t>(matchCount));

    auto* body = HistoryDocument(controller)->QuerySelector(".view-body");
    ASSERT_NE(body, nullptr);
    body->SetScrollTop(180.0f);
    const float scrollTop = body->GetScrollTop();
    ASSERT_GT(scrollTop, 0.0f);
    const auto selected = HistoryModel(controller).Detail()->matchId;
    saveMatch(matchCount);
    ASSERT_TRUE(WaitForHistoryResponse(controller, [&] {
        return !HistoryModel(controller).IsLoading() && HistoryModel(controller).TotalCount() == matchCount + 1;
    }));
    EXPECT_EQ(HistoryModel(controller).Rows().size(), static_cast<size_t>(matchCount + 1));
    ASSERT_TRUE(HistoryModel(controller).Detail());
    EXPECT_EQ(HistoryModel(controller).Detail()->matchId, selected);
    EXPECT_FLOAT_EQ(body->GetScrollTop(), scrollTop);
}

TEST_F(RmlUiControllerStateTest, HistoryDeletionReviewNamesLockedFilesAndRequiresASecondReview) {
    WarpDevice warp;
    if (!warp.Create(800, 600)) GTEST_SKIP() << "WARP not available.";
    TempDirectory temp;
    auto state = std::make_shared<UiState>();
    state->ui.showMenu = true;
    auto db = std::make_shared<DatabaseManager>();
    ASSERT_TRUE(db->Initialize((temp.path / "omnistats.db").string()));
    database::sqlite::Connection(db->GetRawDb(), false).Execute(R"(
        INSERT INTO Matches(id, match_guid) VALUES (1, 'one'), (2, 'two');
        INSERT INTO PlayerNotes(platform, account_id, note, created_at, updated_at) VALUES ('Epic', 'foe', 'Fast', 1, 1);
        INSERT INTO ProCoachingReports(account, playlist_id, first_match_id, last_match_at, session_matches, baseline_matches, saved_at)
        VALUES ('Steam|self', 11, 1, 10, 2, 0, 10);
    )");
    const auto upgrade = temp.path / "omnistats.db.bak-v3";
    const auto repair = temp.path / "omnistats.db.bak-fk-123";
    std::ofstream(upgrade) << "old";
    std::ofstream(repair) << "repair";
    SessionCoreThread core(state, db);
    core.Start();
    RmlUiController controller(state, db);
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 800, 600, 1.25f));
    SelectDataSettings(controller);
    const auto violations = database::RenderThreadGuard::ViolationCount();
    database::RenderThreadGuard renderThread;
    controller.Update(Config::Read(), false);
    auto* root = SettingsRoot(controller);
    const auto confirm = [&] { return root->QuerySelector("[data-action='confirm-delete-history']"); };
    const auto cancel = [&] { return root->QuerySelector("[data-action='cancel-delete-history']"); };
    Click(controller, root->QuerySelector("[data-action='delete-history']"));
    EXPECT_EQ(confirm(), nullptr);
    ASSERT_TRUE(WaitForHistoryResponse(controller, confirm));
    ASSERT_NE(cancel(), nullptr);
    EXPECT_EQ(RmlContext(controller)->GetFocusElement(), cancel());
    const auto review = root->QuerySelector(".history-review")->GetInnerRML();
    for (const char* text : {"Removed", "Matches: 2", "Coaching reports: 1", "Challenges: 0", "Kept", "Notes: 1",
                             "Rank goals: 0", "Replay upload records: 0", "omnistats.db.bak-v3", "omnistats.db.bak-fk-123"})
        EXPECT_NE(review.find(text), std::string::npos) << text;
    EXPECT_LE(confirm()->GetAbsoluteTop() + confirm()->GetOffsetHeight(), 600.f);
    HANDLE locked = CreateFileW(upgrade.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    ASSERT_NE(locked, INVALID_HANDLE_VALUE);
    Click(controller, confirm());
    const auto retry = [&] { return root->QuerySelector("[data-action='retry-history-review']"); };
    const bool failed = WaitForHistoryResponse(controller, retry);
    CloseHandle(locked);
    ASSERT_TRUE(failed);
    EXPECT_EQ(confirm(), nullptr);
    EXPECT_NE(root->QuerySelector(".history-review")->GetInnerRML().find("omnistats.db.bak-v3"), std::string::npos);
    EXPECT_TRUE(std::filesystem::exists(upgrade));
    EXPECT_FALSE(std::filesystem::exists(repair));
    Click(controller, retry());
    ASSERT_TRUE(WaitForHistoryResponse(controller, confirm));
    const auto remaining = root->QuerySelector(".history-review")->GetInnerRML();
    EXPECT_NE(remaining.find("Matches: 2"), std::string::npos);
    EXPECT_EQ(remaining.find("omnistats.db.bak-fk-123"), std::string::npos);
    EXPECT_EQ(RmlContext(controller)->GetFocusElement(), cancel());
    Click(controller, cancel());
    EXPECT_EQ(confirm(), nullptr);
    EXPECT_TRUE(std::filesystem::exists(upgrade));
    EXPECT_EQ(database::RenderThreadGuard::ViolationCount(), violations);
}

TEST_F(RmlUiControllerStateTest, RestoreBackupConfirmsTheSelectedCopyAndRejectsAChangedFile) {
    WarpDevice warp;
    if (!warp.Create(800, 600)) GTEST_SKIP() << "WARP not available.";
    TempDirectory temp;
    auto state = std::make_shared<UiState>();
    state->ui.showMenu = true;
    auto db = std::make_shared<DatabaseManager>();
    ASSERT_TRUE(db->Initialize((temp.path / "omnistats.db").string()));
    const auto folder = temp.path / "backups";
    std::filesystem::create_directory(folder);
    const auto file = folder / "before-restore-2024-01-02-120000.db";
    std::ofstream(file, std::ios::binary) << std::string(2048, 'a');
    std::tm local{.tm_min = 34, .tm_hour = 12, .tm_mday = 2, .tm_mon = 0, .tm_year = 124, .tm_isdst = -1};
    const auto stamp = std::chrono::system_clock::from_time_t(std::mktime(&local));
    std::filesystem::last_write_time(file, std::chrono::clock_cast<std::filesystem::file_time_type::clock>(stamp));
    std::ofstream(folder / "omnistats-2024-01-03-120000.db") << "other";
    RmlUiController controller(state, db);
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 800, 600, 1.25f));
    SelectDataSettings(controller);
    auto* root = SettingsRoot(controller);
    const auto selected = [&] { return root->QuerySelector("[data-file='before-restore-2024-01-02-120000.db']"); };
    ASSERT_TRUE(WaitForHistoryResponse(controller, selected));
    Click(controller, selected());
    auto* dialog = root->QuerySelector(".data-review");
    ASSERT_NE(dialog, nullptr);
    auto* cancel = dialog->QuerySelector("[data-action='cancel-restore-backup']");
    ASSERT_NE(cancel, nullptr);
    EXPECT_EQ(RmlContext(controller)->GetFocusElement(), cancel);
    const auto text = dialog->GetInnerRML();
    EXPECT_NE(text.find(file.filename().string()), std::string::npos);
    EXPECT_NE(text.find("2024, 12:34"), std::string::npos);
    EXPECT_NE(text.find("Before a restore"), std::string::npos);
    EXPECT_NE(text.find("2.0 KB"), std::string::npos);
    EXPECT_EQ(text.find("omnistats-2024-01-03"), std::string::npos);
    EXPECT_TRUE(controller.ProcessWindowMessage(nullptr, WM_KEYDOWN, VK_ESCAPE, 0));
    EXPECT_EQ(root->QuerySelector(".data-review"), nullptr);
    EXPECT_EQ(RmlContext(controller)->GetFocusElement(), selected());
    Click(controller, selected());
    std::ofstream(file) << "different";
    Click(controller, root->QuerySelector("[data-action='confirm-restore-backup']"));
    ASSERT_TRUE(WaitForHistoryResponse(controller, [&] { return ToastMessage(controller).find("changed or is missing") != std::string::npos; }));
    EXPECT_FALSE(std::filesystem::exists(folder / "restore.txt"));
}

TEST_F(RmlUiControllerStateTest, HistoryDeleteClosesDetailBeforeItsIdCanBeReused) {
    WarpDevice warp;
    if (!warp.Create(1280, 800)) GTEST_SKIP() << "WARP not available.";
    auto state = std::make_shared<UiState>();
    auto db = std::make_shared<DatabaseManager>();
    ASSERT_TRUE(db->Initialize(":memory:"));
    const auto save = [&](const char* guid) {
        MatchSaveSnapshot match;
        match.matchGuid = guid;
        match.arenaName = "DFH Stadium";
        match.playlistId = 11;
        match.myTeam = match.winnerTeam = 0;
        match.validResult = true;
        match.myPrimaryId = "Steam|history-delete";
        match.roster[match.myPrimaryId] = PlayerData{.primaryId = match.myPrimaryId, .team = 0, .mmr = 1200};
        db->SaveMatch(match);
    };
    save("deleted-guid");
    SessionCoreThread core(state, db);
    core.Start();
    RmlUiController controller(state, db);
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1280, 800, 1.0f));
    controller.Update(Config::Read(), false);
    controller.OpenHistory();
    auto* doc = HistoryDocument(controller);
    ASSERT_NE(doc, nullptr);
    auto open = doc->CreateElement("button");
    open->SetAttribute("data-action", "history-open");
    open->SetAttribute("data-match-id", "1");
    Click(controller, open.get());
    auto& history = HistoryModel(controller);
    ASSERT_TRUE(WaitForHistoryResponse(controller, [&] { return static_cast<bool>(history.Detail()); }));
    EXPECT_EQ(history.Detail()->matchGuid, "deleted-guid");

    state->ui.showMenu = true;
    SelectDataSettings(controller);
    controller.Update(Config::Read(), false);
    auto* settings = SettingsRoot(controller);
    Click(controller, settings->QuerySelector("[data-action='delete-history']"));
    const auto confirm = [&] { return settings->QuerySelector("[data-action='confirm-delete-history']"); };
    ASSERT_TRUE(WaitForHistoryResponse(controller, confirm));
    Click(controller, confirm());
    EXPECT_FALSE(history.IsDetailOpen());
    Click(controller, open.get());
    EXPECT_FALSE(history.IsDetailOpen());
    ASSERT_TRUE(WaitForHistoryResponse(controller, [&] { return ToastMessage(controller) == "Deleted local history and saved player identity."; }));

    save("reused-guid");
    MatchDetail newDetail;
    ASSERT_TRUE(db->GetMatchDetail(1, newDetail, ""));
    EXPECT_EQ(newDetail.matchGuid, "reused-guid");
    controller.Update(Config::Read(), false);
    EXPECT_FALSE(history.IsDetailOpen());
    EXPECT_FALSE(history.Detail());
}

TEST_F(RmlUiControllerStateTest, HistoryPendingFilterLetsYouSetTheResult) {
    WarpDevice warp;
    if (!warp.Create(1280, 800)) GTEST_SKIP() << "WARP not available.";
    auto state = std::make_shared<UiState>();
    auto db = std::make_shared<DatabaseManager>();
    ASSERT_TRUE(db->Initialize(":memory:"));
    for (const bool pending : {false, true}) {
        MatchSaveSnapshot match;
        match.matchGuid = pending ? "left-early" : "finished";
        match.arenaName = "DFH Stadium";
        match.playlistId = 11;
        match.myTeam = match.winnerTeam = 0;
        match.score[0] = 2;
        match.validResult = true;
        match.resultPending = pending;
        match.myPrimaryId = "Steam|pending";
        match.roster[match.myPrimaryId] = PlayerData{.primaryId = match.myPrimaryId, .name = "Nova", .team = 0, .mmr = 1200};
        db->SaveMatch(match);
    }
    LiveMatchStoreTestAccess::SetLocalPrimaryId(*state->liveMatch, "Steam|pending");
    RmlUiController controller(state, db);
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1280, 800, 1.0f));
    controller.Update(Config::Read(), false);
    controller.OpenHistory();
    auto& history = HistoryModel(controller);
    ASSERT_TRUE(WaitForHistoryResponse(controller, [&] { return !history.IsLoading() && history.Rows().size() == 1; }));
    auto* doc = HistoryDocument(controller);
    Click(controller, doc->QuerySelector("[data-result='pending']"));
    ASSERT_TRUE(WaitForHistoryResponse(controller, [&] { return !history.IsLoading() && history.Rows().size() == 1 && history.Rows().front().pending; }));
    EXPECT_EQ(history.Rows().front().result, "Pending");
    EXPECT_EQ(history.Rows().front().mmr_delta, "–");
    EXPECT_TRUE(history.Rows().front().day_record.empty());
    Click(controller, doc->QuerySelector(".history-row.item"));
    ASSERT_TRUE(WaitForHistoryResponse(controller, [&] { return static_cast<bool>(history.Detail()); }));
    controller.Update(Config::Read(), false);
    EXPECT_EQ(doc->QuerySelector(".history-detail-result")->GetInnerRML(), "PENDING");

    controller.Render();
    auto* status = doc->QuerySelector(".history-pending-status");
    ASSERT_NE(status, nullptr);
    const auto statusText = [&] {
        const auto* text = dynamic_cast<Rml::ElementText*>(status->GetFirstChild());
        return text ? text->GetText() : Rml::String{};
    };
    EXPECT_EQ(statusText(), "Can't confirm automatically");
    const auto publish = [&](std::vector<PendingRankStatusEntry> checks) {
        LiveMatchStoreTestAccess::Update(*state->liveMatch, [&](MatchState& ms) {
            ms.pendingRankChecks = std::make_shared<const std::vector<PendingRankStatusEntry>>(std::move(checks));
        });
        controller.Update(Config::Read(), false);
        controller.Render();
    };
    publish({{"Steam|pending", "left-early", PendingRankCheck::Checking}});
    EXPECT_EQ(statusText(), "Checking for an updated rank");
    publish({{"Steam|pending", "left-early", PendingRankCheck::Waiting}});
    EXPECT_EQ(statusText(), "Waiting for the next rank update");
    publish({{"Steam|other", "left-early", PendingRankCheck::Checking},
             {"Steam|pending", "other-game", PendingRankCheck::Waiting}});
    EXPECT_EQ(statusText(), "Can't confirm automatically");
    auto* resultBlock = doc->QuerySelector(".history-pending-result");
    ASSERT_NE(resultBlock, nullptr);
    EXPECT_NE(resultBlock->GetInnerRML().find("Result for Nova"), std::string::npos);
    EXPECT_EQ(resultBlock->QuerySelector("[data-action='history-delete-match']"), nullptr);
    ASSERT_TRUE(doc->QuerySelector("[data-choice='loss']")->IsVisible(true));
    Click(controller, doc->QuerySelector("[data-choice='win']"));
    controller.Render();
    EXPECT_EQ(doc->QuerySelector("[data-action='history-save-result']")->GetInnerRML(), "Save win");
    Click(controller, doc->GetElementById("history-cancel-result"));
    controller.Render();
    EXPECT_TRUE(history.ChosenResult().empty());
    EXPECT_TRUE(history.Detail()->pending);
    EXPECT_FALSE(doc->QuerySelector("[data-action='history-save-result']")->IsVisible(true));
    Click(controller, doc->QuerySelector("[data-choice='loss']"));
    controller.Update(Config::Read(), false);
    controller.Render();
    EXPECT_FALSE(doc->QuerySelector("[data-choice='loss']")->IsVisible(true));
    auto* save = doc->QuerySelector("[data-action='history-save-result']");
    ASSERT_NE(save, nullptr);
    EXPECT_TRUE(save->IsVisible(true));
    EXPECT_EQ(save->GetInnerRML(), "Save loss");
    EXPECT_NE(resultBlock->GetInnerRML().find("Save a loss for Nova?"), std::string::npos);
    Click(controller, save);
    ASSERT_TRUE(WaitForHistoryResponse(controller, [&] { return ToastMessage(controller) == "Saved as a loss."; }));
    EXPECT_FALSE(history.IsDetailOpen());
    ASSERT_TRUE(WaitForHistoryResponse(controller, [&] { return !history.IsLoading() && history.Rows().empty(); }));
    Click(controller, doc->QuerySelector("[data-result='loss']"));
    ASSERT_TRUE(WaitForHistoryResponse(controller, [&] { return !history.IsLoading() && history.Rows().size() == 1; }));
    EXPECT_EQ(history.Rows().front().result, "Loss");
}

TEST(HistoryView, PendingConfirmationRequiresTheRecorderAndClearsWhenContextChanges) {
    HistoryView view;
    view.SetAccount("Steam|A");
    view.OpenDetail();
    MatchDetail detail{.found = true, .matchId = 1, .matchGuid = "first", .accountPrimaryId = "Steam|B", .pending = true, .canSetResult = true};
    const auto load = [&] { view.SetDetail(std::make_shared<MatchDetail>(detail)); };
    load();
    view.ChooseResult("win");
    EXPECT_TRUE(view.ChosenResult().empty());

    detail.accountPrimaryId = "Steam|A";
    detail.canSetResult = false;
    load();
    view.ChooseResult("loss");
    EXPECT_TRUE(view.ChosenResult().empty());

    detail.canSetResult = true;
    load();
    view.ChooseResult("win");
    load();
    EXPECT_EQ(view.ChosenResult(), "win");
    detail.matchId = 2;
    detail.matchGuid = "second";
    load();
    EXPECT_TRUE(view.ChosenResult().empty());
    view.ChooseResult("loss");
    detail.pending = false;
    load();
    EXPECT_FALSE(view.CanSetResult());
    EXPECT_TRUE(view.ChosenResult().empty());
    detail.pending = true;
    load();
    view.ChooseResult("loss");
    view.SetAccount("Steam|B");
    EXPECT_FALSE(view.CanSetResult());
    EXPECT_TRUE(view.ChosenResult().empty());
}

TEST_F(RmlUiControllerStateTest, HistoryShowsRetryToastOncePerFailedRead) {
    for (bool rejectDetail : {false, true}) {
        SCOPED_TRACE(rejectDetail);
        WarpDevice warp;
        if (!warp.Create(1280, 800)) GTEST_SKIP() << "WARP not available.";
        auto state = std::make_shared<UiState>();
        auto db = std::make_shared<DatabaseManager>();
        ASSERT_TRUE(db->Initialize(":memory:"));
        ASSERT_EQ(sqlite3_exec(db->GetRawDb(), R"(
            INSERT INTO Matches (id, timestamp, arena, match_guid, gamemode, win)
            VALUES (1,'2026-01-01 12:00:00','DFH Stadium','toast','2v2',1);
            INSERT INTO MatchPlayers (match_id,primary_id,name,team,mmr,is_opponent)
            VALUES (1,'Steam|toast','Me',0,1200,0);
        )",
                               nullptr, nullptr, nullptr),
                  SQLITE_OK);
        LiveMatchStoreTestAccess::SetLocalPrimaryId(*state->liveMatch, "Steam|toast");

        RmlUiController controller(state, db);
        ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1280, 800, 1.0f));
        controller.Update(Config::Read(), false);
        ASSERT_EQ(sqlite3_set_authorizer(db->GetRawDb(), [](void* context, int action, const char* table, const char* column, const char*, const char*) {
            if (action != SQLITE_READ) return SQLITE_OK;
            const bool detail = *static_cast<const bool*>(context);
            return std::string_view(table) == (detail ? "MatchPlayerStats" : "MatchPlayers") &&
                           std::string_view(column) == (detail ? "fastest_goal_time" : "mmr")
                       ? SQLITE_DENY : SQLITE_OK; }, &rejectDetail), SQLITE_OK);

        auto& history = HistoryModel(controller);
        controller.OpenHistory();
        Rml::Element* row = nullptr;
        if (rejectDetail) {
            ASSERT_TRUE(WaitForHistoryResponse(controller, [&] { return !history.IsLoading(); }));
            row = HistoryDocument(controller)->QuerySelector(".history-row.item");
            ASSERT_NE(row, nullptr);
            Click(controller, row);
        }
        const char* message = rejectDetail ? "Couldn't load match details. Retrying." : "Couldn't load match history. Retrying.";
        ASSERT_TRUE(WaitForHistoryResponse(controller, [&] { return ToastMessage(controller) == message; }));
        EXPECT_TRUE(rejectDetail ? !history.Detail() : history.Rows().empty());
        SeedExpiredToast(controller, "No new toast");
        if (row)
            Click(controller, row);
        else
            controller.OpenHistory();
        EXPECT_EQ(ToastMessage(controller), "No new toast");

        ASSERT_EQ(sqlite3_set_authorizer(db->GetRawDb(), nullptr, nullptr), SQLITE_OK);
        ASSERT_TRUE(WaitForHistoryResponse(controller, [&] {
            return rejectDetail ? static_cast<bool>(history.Detail()) : !history.IsLoading() && !history.Rows().empty();
        }));
    }
}

TEST_F(RmlUiControllerStateTest, HistoryReviewPreviewSeparatesTheSampleFromTheSelectedGame) {
    WarpDevice warp;
    if (!warp.Create(1280, 900)) GTEST_SKIP() << "WARP not available.";
    auto state = std::make_shared<UiState>();
    RmlUiController controller(state, nullptr);
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1280, 900, 1.0f));
    controller.Update(Config::Read(), false);
    controller.OpenHistory();
    auto& view = HistoryModel(controller);
    view.SetReviewMode(ProInsightsView::Mode::Preview, 1);
    view.OpenDetail();
    MatchDetail match{.found = true, .matchId = 1, .ourScore = 3, .theirScore = 4, .overtimeSeconds = 14.0f};
    view.SetDetail(std::make_shared<MatchDetail>(match));
    view.SetDetailTab("review");
    controller.Render();
    auto* doc = HistoryDocument(controller);
    auto* sample = doc->QuerySelector(".history-sample");
    ASSERT_NE(sample, nullptr);
    ASSERT_TRUE(sample->IsVisible(true));
    EXPECT_NE(sample->GetInnerRML().find("3-2 win"), std::string::npos);
    EXPECT_NE(sample->GetInnerRML().find("OT 0:16"), std::string::npos);
    EXPECT_NE(doc->QuerySelector(".history-event-list")->GetInnerRML().find("OT 0:16"), std::string::npos);
    for (const auto* selector : {".history-detail-result", ".history-detail-score", "[data-action='history-delete-match']",
                                 "[data-action='history-copy']", "[data-action='history-share-card']"}) {
        auto* element = doc->QuerySelector(selector);
        ASSERT_NE(element, nullptr);
        EXPECT_FALSE(element->IsVisible(true)) << selector;
    }
    Click(controller, doc->QuerySelector(".history-detail-actions [data-tab='overview']"));
    controller.Render();
    EXPECT_FALSE(sample->IsVisible(true));
    EXPECT_TRUE(doc->QuerySelector(".history-detail-result")->IsVisible(true));
    EXPECT_EQ(doc->QuerySelector(".history-detail-result")->GetInnerRML(), "LOSS");
    EXPECT_EQ(doc->QuerySelector(".history-detail-score")->GetInnerRML(), "3 - 4");
    EXPECT_TRUE(doc->QuerySelector("[data-action='history-delete-match']")->IsVisible(true));
}

TEST_F(RmlUiControllerStateTest, HistoryReviewOffersConnectionSettingsOnlyForMissingLiveAnalytics) {
    WarpDevice warp;
    if (!warp.Create(1280, 900)) GTEST_SKIP() << "WARP not available.";
    auto state = std::make_shared<UiState>();
    LiveMatchStoreTestAccess::SetLocalPrimaryId(*state->liveMatch, "Steam|review");
    RmlUiController controller(state, nullptr);
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1280, 900, 1.0f));
    controller.Update(Config::Read(), false);
    controller.OpenHistory();
    auto& view = HistoryModel(controller);
    view.SetReviewMode(ProInsightsView::Mode::Pro, 1);
    view.OpenDetail();
    view.SetDetailTab("review");
    MatchDetail match;
    match.found = true;
    match.accountPrimaryId = view.Account();
    ASSERT_FALSE(match.accountPrimaryId.empty());
    match.analytics.emplace().playSeconds = 300;
    view.SetDetail(std::make_shared<MatchDetail>(match));
    view.SetReview({.locked = false, .emptyReason = "No moments with a recorded game clock to review."}, {});
    controller.Render();
    auto* doc = HistoryDocument(controller);
    auto* settings = doc->QuerySelector("[data-action='history-connection-settings']");
    ASSERT_NE(settings, nullptr);
    EXPECT_FALSE(settings->IsVisible(true));

    match.analytics.reset();
    view.SetDetail(std::make_shared<MatchDetail>(match));
    view.SetReview({.locked = true}, {});
    controller.Render();
    EXPECT_FALSE(settings->IsVisible(true));
    view.SetReview({.locked = false, .emptyReason = "No analytics were recorded for this match."}, L"local.replay");
    controller.Render();
    ASSERT_TRUE(settings->IsVisible(true));
    auto* replay = doc->QuerySelector("[data-action='history-open-replay']");
    ASSERT_NE(replay, nullptr);
    EXPECT_TRUE(replay->IsVisible(true));

    settings->Click();
    controller.Update(Config::Read(), true);
    controller.Render();
    EXPECT_FALSE(IsHistoryVisible(controller));
    ASSERT_TRUE(state->ui.showMenu);
    auto* check = SettingsRoot(controller)->QuerySelector("[data-action='statsapi-check']");
    ASSERT_NE(check, nullptr);
    EXPECT_TRUE(check->IsVisible(true));
}

TEST_F(RmlUiControllerStateTest, HistoryAnonymousNamesStayConsistentAcrossTheRosterEventsAndCopy) {
    WarpDevice warp;
    if (!warp.Create(1280, 900)) GTEST_SKIP() << "WARP not available.";
    auto state = std::make_shared<UiState>();
    RmlUiController controller(state, nullptr);
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1280, 900, 1.0f));
    controller.Update(Config::Read(), false);
    controller.OpenHistory();
    auto& view = HistoryModel(controller);
    auto match = std::make_shared<MatchDetail>();
    match->found = true;
    match->accountPrimaryId = "Steam|self";
    match->ourTeam = {{.primaryId = "Steam|self", .isMe = true}, {.primaryId = "Steam|one"}, {.primaryId = "Steam|two"}};
    match->theirTeam = {{.primaryId = "Epic|opp1"}, {.primaryId = "Epic|opp2", .name = "Epic|opp2"}};
    match->events = {{.type = "goal", .actorId = "Epic|opp2", .secondaryId = "Epic|opp1"},
                     {.type = "goal", .actorId = "Steam|two", .secondaryId = "Steam|one"}};
    view.OpenDetail();
    view.SetDetail(match);
    view.SetDetailTab("scoreboard");
    controller.Render();
    Rml::ElementList names;
    HistoryDocument(controller)->QuerySelectorAll(names, ".history-sb-name");
    ASSERT_EQ(names.size(), 5u);
    const auto summary = view.FormatScoreboardText();
    EXPECT_EQ(summary.find("Steam|"), std::string::npos);
    EXPECT_EQ(summary.find("Epic|"), std::string::npos);
    size_t index = 0;
    for (const char* name : {"You", "Teammate 1", "Teammate 2", "Opponent 1", "Opponent 2"}) {
        EXPECT_EQ(names[index]->GetInnerRML(), name);
        EXPECT_FALSE(names[index]->IsClassSet("player-link"));
        EXPECT_NE(summary.find(name), std::string::npos);
        ++index;
    }
    view.SetDetailTab("events");
    controller.Render();
    Rml::ElementList events;
    HistoryDocument(controller)->QuerySelectorAll(events, ".history-event-player");
    ASSERT_EQ(events.size(), 2u);
    EXPECT_EQ(events[0]->GetInnerRML(), "Opponent 2 (assist Opponent 1)");
    EXPECT_EQ(events[1]->GetInnerRML(), "Teammate 2 (assist Teammate 1)");
}

TEST_F(RmlUiControllerStateTest, HistoryBoostDistinguishesLiveEstimatesFromReplayPickupsPerPlayer) {
    WarpDevice warp;
    if (!warp.Create(1280, 900)) GTEST_SKIP() << "WARP not available.";
    auto state = std::make_shared<UiState>();
    RmlUiController controller(state, nullptr);
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1280, 900, 1.0f));
    controller.Update(Config::Read(), false);
    controller.OpenHistory();
    auto& view = HistoryModel(controller);
    view.OpenDetail();
    view.SetDetailTab("boost");

    MatchDetail detail;
    detail.found = true;
    detail.accountPrimaryId = "Epic|me|0";
    auto& analytics = detail.analytics.emplace();
    analytics.playSeconds = 300;
    auto& me = analytics.players.emplace_back();
    me.primaryId = detail.accountPrimaryId;
    me.team = 0;
    me.name = "Me";
    auto& car = me.car.emplace();
    car.sampledSeconds = 300;
    car.bigPads = 8;
    car.smallPads = 15;
    auto mate = me;
    mate.primaryId = "Epic|mate|0";
    mate.name = "Mate";
    analytics.players.push_back(mate);
    const auto show = [&](const char* source) {
        view.SetDetail(std::make_shared<MatchDetail>(detail));
        controller.Render();
        const auto* label = HistoryDocument(controller)->QuerySelector(".pad-source");
        ASSERT_NE(label, nullptr);
        EXPECT_EQ(label->GetInnerRML(), source);
    };
    show("Estimated from live data");
    ReplayBoostReport replay;
    replay.pads = {{0, 1024, false}};
    replay.players = {{"Me", 0, "Epic", "me", 0, 6, 0, 6, {6}}};
    replay.players.front().inferredPickups = 0;
    ASSERT_EQ(ApplyReplayBoost(analytics, replay), 1);
    auto& player = analytics.players.front();
    show("Replay pickup events");
    auto* doc = HistoryDocument(controller);
    const auto* local = doc->QuerySelector(".history-scoreboard-row.self .history-car-cell.wide");
    ASSERT_NE(local, nullptr);
    EXPECT_EQ(local->GetInnerRML(), "0 / 6");
    EXPECT_NE(doc->GetInnerRML().find("~8 / 15"), std::string::npos);
    const auto* count = doc->QuerySelector(".history-map-count");
    const auto* evidence = doc->QuerySelector(".history-map-evidence");
    ASSERT_NE(count, nullptr);
    ASSERT_NE(evidence, nullptr);
    EXPECT_EQ(count->GetInnerRML(), "6 pickups, 6 shown on the map");

    player.car->smallPads = 8;
    player.replayPickups = 8;
    player.inferredPickups = 1;
    show("Replay, 1 inferred");
    EXPECT_EQ(count->GetInnerRML(), "8 pickups, 6 shown on the map");
    EXPECT_NE(evidence->GetInnerRML().find("1 inferred"), std::string::npos);
    EXPECT_NE(evidence->GetInnerRML().find("2 unmapped"), std::string::npos);
    EXPECT_EQ(doc->QuerySelector(".history-scoreboard-row.self .history-car-cell.wide")->GetInnerRML(), "~0 / 8");

    player.replayPickups.reset();
    player.inferredPickups.reset();
    show("Replay, estimates possible");
    EXPECT_EQ(count->GetInnerRML(), "8 pickups, 6 shown on the map");
    EXPECT_NE(evidence->GetInnerRML().find("2 unmapped"), std::string::npos);
    player.car = CarTelemetry{};
    show("Not measured");
    player.padsTaken.clear();
    player.car->sampledSeconds = 300;
    player.car->padsUnavailable = true;
    show("Not measured");
    EXPECT_EQ(doc->QuerySelector(".history-scoreboard-row.self .history-car-cell.wide")->GetInnerRML(), "–");

    player.car.reset();
    player.padsTaken = {6};
    player.replayPickups = 8;
    player.inferredPickups = 1;
    view.SetDetail(std::make_shared<MatchDetail>(detail));
    controller.Render();
    EXPECT_TRUE(count->IsVisible(true));
    EXPECT_EQ(count->GetInnerRML(), "8 pickups, 6 shown on the map");
    EXPECT_NE(evidence->GetInnerRML().find("1 inferred"), std::string::npos);
    player.padsTaken.clear();
    player.inferredPickups = 0;
    view.SetDetail(std::make_shared<MatchDetail>(detail));
    controller.Render();
    EXPECT_FALSE(count->IsVisible(true));
    EXPECT_NE(doc->GetInnerRML().find("8 pickups, 0 shown on the map"), std::string::npos);
}

TEST_F(RmlUiControllerStateTest, HistoryFieldHoverConnectsOnlyScoringRoundAndRotatesForOrange) {
    WarpDevice warp;
    if (!warp.Create(1280, 900)) GTEST_SKIP() << "WARP not available.";
    Config::Update([](ConfigData& c) { c.imperial_units = false; }, true);
    auto state = std::make_shared<UiState>();
    RmlUiController controller(state, nullptr);
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1280, 900, 1.0f));
    controller.Update(Config::Read(), false);
    controller.OpenHistory();

    MatchDetail detail;
    detail.found = true;
    detail.accountPrimaryId = "Steam|map";
    detail.arena = "DFH Stadium";
    detail.playlist = "2v2";
    detail.ourScore = 3;
    detail.theirScore = 1;
    detail.hasPlayerStats = true;
    detail.durationSeconds = 100.0f;
    MatchDetailPlayer local;
    local.primaryId = detail.accountPrimaryId;
    local.name = "Map player";
    local.team = 1;
    local.isMe = true;
    detail.ourTeam.push_back(local);
    detail.analytics.emplace();
    auto& analytics = *detail.analytics;
    analytics.playSeconds = 100.0f;
    PlayerAnalytics player;
    player.primaryId = local.primaryId;
    player.name = local.name;
    player.team = 1;
    analytics.players.push_back(player);
    analytics.hits = {
        {10.0f, local.primaryId, 1, {2048.0f, 2560.0f, 200.0f}, 60.0f},
        {25.0f, local.primaryId, 1, {-2048.0f, -2560.0f, 400.0f}, 120.0f},
        {55.0f, local.primaryId, 1, {1000.0f, -1000.0f, 100.0f}, 80.0f},
        {80.0f, "Steam|opponent", 0, {2000.0f, 3000.0f, 100.0f}, 90.0f}};
    GoalRecord first;
    first.playSeconds = 30.0f;
    first.clockSeconds = 270.0f;
    first.team = 1;
    first.scorerId = local.primaryId;
    first.scorerName = local.name;
    first.assisterName = "Teammate";
    first.goalSpeed = 110.0f;
    first.location = FieldPoint{100.0f, -5300.0f, 200.0f};
    first.scoreAfter = {0, 1};
    analytics.goals.push_back(first);
    auto missingImpact = first;
    missingImpact.playSeconds = 60.0f;
    missingImpact.location.reset();
    analytics.goals.push_back(missingImpact);
    auto opponentGoal = first;
    opponentGoal.playSeconds = 90.0f;
    opponentGoal.team = 0;
    opponentGoal.scorerId = "Steam|opponent";
    opponentGoal.scorerName = "Opponent";
    opponentGoal.location = FieldPoint{-200.0f, 5300.0f, 200.0f};
    opponentGoal.scoreAfter = {1, 2};
    analytics.goals.push_back(opponentGoal);
    auto noRoundTouch = first;
    noRoundTouch.playSeconds = 100.0f;
    noRoundTouch.location = FieldPoint{-600.0f, -5300.0f, 200.0f};
    analytics.goals.push_back(noRoundTouch);

    auto& view = HistoryModel(controller);
    view.OpenDetail();
    view.SetDetail(std::make_shared<MatchDetail>(detail));
    view.SetDetailTab("field");
    controller.Render();
    auto* doc = HistoryDocument(controller);
    Rml::ElementList goals;
    doc->QuerySelectorAll(goals, ".pitch-goal-event");
    ASSERT_EQ(goals.size(), 3u);
    auto* path = goals[0]->QuerySelector(".pitch-goal-path");
    auto* goal = goals[0]->QuerySelector(".pitch-goal");
    auto* tooltip = goals[0]->QuerySelector(".pitch-tooltip");
    ASSERT_NE(path, nullptr);
    ASSERT_NE(goal, nullptr);
    ASSERT_NE(tooltip, nullptr);
    float tx = 0, ty = 0, gx = 0, gy = 0;
    ASSERT_EQ(std::sscanf(path->GetAttribute<Rml::String>("points", "").c_str(), "%f,%f;%f,%f", &tx, &ty, &gx, &gy), 4);
    EXPECT_FLOAT_EQ(tx, 0.75f);
    EXPECT_FLOAT_EQ(ty, 0.25f);
    EXPECT_NEAR(gx, 0.4878f, 0.0001f);
    EXPECT_FLOAT_EQ(gy, 0.02f);
    EXPECT_NE(goals[1]->QuerySelector(".pitch-goal-path"), nullptr);
    auto* absentPath = goals[2]->QuerySelector(".pitch-goal-path");
    ASSERT_NE(absentPath, nullptr);
    EXPECT_EQ(absentPath->GetComputedValues().display(), Rml::Style::Display::None);
    EXPECT_EQ(path->GetComputedValues().visibility(), Rml::Style::Visibility::Hidden);
    EXPECT_EQ(tooltip->GetComputedValues().display(), Rml::Style::Display::None);
    const auto hover = [&](Rml::Element* element) {
        const auto at = element->GetAbsoluteOffset() + Rml::Vector2f(8.0f, 8.0f);
        RmlContext(controller)->ProcessMouseMove(static_cast<int>(at.x), static_cast<int>(at.y), 0);
        controller.Render();
    };
    const auto capture = [&](const char* filename) {
        if (const char* dir = std::getenv("OMNISTATS_CAPTURE_DIR"); dir && *dir) {
            std::filesystem::create_directories(dir);
            const float clear[4] = {0.0f, 0.0f, 0.0f, 1.0f};
            warp.context->ClearRenderTargetView(warp.target.Get(), clear);
            controller.Render();
            std::string error;
            EXPECT_TRUE(RmlCapture::SaveBoundRenderTargetRegion(warp.context.Get(), 0, 0, 1280, 900, 0.0f,
                                                                (std::filesystem::path(dir) / filename).wstring(), error))
                << error;
        }
    };
    hover(goal);
    EXPECT_EQ(path->GetComputedValues().visibility(), Rml::Style::Visibility::Visible);
    EXPECT_NE(tooltip->GetComputedValues().display(), Rml::Style::Display::None);
    capture("history-goal-hover.png");
    Rml::ElementList touches;
    doc->QuerySelectorAll(touches, ".pitch-dot");
    ASSERT_EQ(touches.size(), 3u);
    hover(touches[0]);
    EXPECT_EQ(path->GetComputedValues().visibility(), Rml::Style::Visibility::Hidden);
    auto* touchTooltip = touches[0]->QuerySelector(".pitch-tooltip");
    ASSERT_NE(touchTooltip, nullptr);
    EXPECT_NE(touchTooltip->GetComputedValues().display(), Rml::Style::Display::None);
    const auto displayedSpeed = [](Rml::Element* element) {
        int value = -1;
        char unit[16]{};
        std::sscanf(element->GetInnerRML().c_str(), "%d %15s", &value, unit);
        return std::pair{value, std::string(unit)};
    };
    EXPECT_EQ(displayedSpeed(touches[0]->QuerySelector(".pitch-tooltip-stat")), (std::pair{60, std::string("km/h")}));
    capture("history-touch-hover.png");
    Config::Update([](ConfigData& c) { c.imperial_units = true; }, true);
    view.SetDetail(std::make_shared<MatchDetail>(detail));
    controller.Render();
    auto* speed = doc->QuerySelector(".pitch-dot .pitch-tooltip-stat");
    ASSERT_NE(speed, nullptr);
    EXPECT_EQ(displayedSpeed(speed), (std::pair{37, std::string("mph")}));
}

TEST_F(RmlUiControllerStateTest, HistoryViewSetSeasonOptionsAndBuildQueryBoundaries) {
    HistoryView view;

    const std::vector<SeasonRecord> seasons = {
        {22, 1'000'000LL, 1'900'000LL, "rocket_league"},
        {23, 2'000'000LL, 2'800'000LL, "rocket_league"},
        {24, 3'000'000LL, 4'000'000LL, "rocket_league"},
    };

    EXPECT_FALSE(view.SetSeasonOptions(true, seasons));

    const int64_t nowUnix = 3'500'000LL; // inside season 24

    view.SetDateFilter("this_season");
    EXPECT_EQ(view.DateFilter(), "this_season");
    const auto qThis = view.BuildQuery(0, 50, nowUnix);
    EXPECT_EQ(qThis.fromUnix, 3'000'000LL);
    EXPECT_EQ(qThis.toUnix, 4'000'000LL);

    view.SetDateFilter("last_season");
    EXPECT_EQ(view.DateFilter(), "last_season");
    const auto qLast = view.BuildQuery(0, 50, nowUnix);
    EXPECT_EQ(qLast.fromUnix, 2'000'000LL);
    EXPECT_EQ(qLast.toUnix, 2'999'999LL);

    const auto qUnknown = view.BuildQuery(0, 50, 500'000LL);
    EXPECT_EQ(qUnknown.fromUnix, 1);
    EXPECT_EQ(qUnknown.toUnix, 1);

    view.SetDateFilter("this_season");
    EXPECT_TRUE(view.SetSeasonOptions(false, {}));
    EXPECT_EQ(view.DateFilter(), "all");

    EXPECT_FALSE(view.SetSeasonOptions(true, seasons));
    view.SetDateFilter("last_season");
    EXPECT_TRUE(view.SetSeasonOptions(false, {}));
    EXPECT_EQ(view.DateFilter(), "all");

    EXPECT_FALSE(view.SetSeasonOptions(true, seasons));
    view.SetDateFilter("7d");
    EXPECT_FALSE(view.SetSeasonOptions(false, {}));
    EXPECT_EQ(view.DateFilter(), "7d");
}

TEST_F(RmlUiControllerStateTest, HistoryBadgesStayInsideTheirColumnWithoutOverlapping) {
    for (const auto [width, height] : {std::pair{960, 1032}, std::pair{800, 600}}) {
        WarpDevice warp;
        if (!warp.Create(width, height)) GTEST_SKIP() << "WARP not available.";
        auto state = std::make_shared<UiState>();
        LiveMatchStoreTestAccess::Update(*state->liveMatch, [](MatchState& ms) { ms.myPrimaryId = "Steam|badges"; });
        RmlUiController controller(state, nullptr);
        ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), width, height, 1.0f));
        controller.Update(Config::Read(), false);
        controller.OpenHistory();
        std::vector<MatchRow> rows;
        const auto row = [&](bool mvp, bool overtime, bool comeback, bool blownLead, bool lateWinner, bool endedEarly) {
            MatchRow match;
            match.matchId = static_cast<int64_t>(rows.size() + 1);
            match.playlist = "2v2";
            match.arena = "Utopia Coliseum (Dusk)";
            match.teammates = {"OverallHawk1081"};
            match.win = !blownLead;
            match.mvp = mvp;
            match.overtime = overtime;
            match.endedEarly = endedEarly;
            ScorelineSummary scoreline;
            scoreline.comeback = comeback;
            scoreline.blownLead = blownLead;
            scoreline.lateWinner = lateWinner;
            match.scoreline = scoreline;
            rows.push_back(match);
        };
        row(true, false, true, false, false, false);
        row(false, true, false, true, false, false);
        row(false, false, true, false, false, true);
        row(false, false, true, false, true, false);
        row(true, true, true, false, true, true);
        row(false, false, false, true, true, false);
        auto& history = HistoryModel(controller);
        history.SetPage(rows, static_cast<int>(rows.size()));
        controller.Render();
        controller.Render();

        Rml::ElementList cells;
        HistoryDocument(controller)->QuerySelectorAll(cells, ".history-row.item .history-cell-badges");
        ASSERT_EQ(cells.size(), rows.size());
        EXPECT_NE(cells[3]->GetInnerRML().find("Late win"), std::string::npos);
        EXPECT_EQ(cells.back()->GetInnerRML().find("Late win"), std::string::npos) << "a loss to a late goal is not a late win";
        for (auto* cell : cells) {
            const auto cellLeft = cell->GetAbsoluteOffset(Rml::BoxArea::Border).x;
            const auto cellRight = cellLeft + cell->GetOffsetWidth();
            Rml::ElementList badges;
            cell->QuerySelectorAll(badges, ".badge");
            badges.erase(std::remove_if(badges.begin(), badges.end(), [](Rml::Element* badge) { return !badge->IsVisible(); }), badges.end());
            ASSERT_FALSE(badges.empty());
            for (size_t i = 0; i < badges.size(); ++i) {
                const auto a = badges[i]->GetAbsoluteOffset(Rml::BoxArea::Border);
                EXPECT_GE(a.x + 0.5f, cellLeft) << width;
                EXPECT_LE(a.x + badges[i]->GetOffsetWidth(), cellRight + 0.5f) << width;
                for (size_t j = i + 1; j < badges.size(); ++j) {
                    const auto b = badges[j]->GetAbsoluteOffset(Rml::BoxArea::Border);
                    const bool separate = a.x + badges[i]->GetOffsetWidth() <= b.x + 0.5f || b.x + badges[j]->GetOffsetWidth() <= a.x + 0.5f ||
                                          a.y + badges[i]->GetOffsetHeight() <= b.y + 0.5f || b.y + badges[j]->GetOffsetHeight() <= a.y + 0.5f;
                    EXPECT_TRUE(separate) << width << ": " << badges[i]->GetInnerRML() << " overlaps " << badges[j]->GetInnerRML();
                }
            }
        }
    }
}

TEST_F(RmlUiControllerStateTest, OpenHistoryAutomaticallyReloadsWhenAccountChanges) {
    WarpDevice warp;
    if (!warp.Create(1280, 800)) GTEST_SKIP() << "WARP not available.";
    auto state = std::make_shared<UiState>();
    auto db = std::make_shared<DatabaseManager>();
    ASSERT_TRUE(db->Initialize(":memory:"));
    const char* seed = R"(
        INSERT INTO Matches(id,timestamp,match_guid,gamemode,win,result_pending)
        VALUES(1,'2026-01-01 12:00:00','account-one','2v2',1,0),
              (2,'2026-01-01 13:00:00','account-two','2v2',0,0);
        INSERT INTO MatchPlayers(match_id,primary_id,name,team,mmr,is_opponent)
        VALUES(1,'Steam|first','First',0,1200,0),
              (1,'Steam|second','Second',0,1300,0),
              (2,'Steam|second','Second',0,1300,0);
    )";
    ASSERT_EQ(sqlite3_exec(db->GetRawDb(), seed, nullptr, nullptr, nullptr), SQLITE_OK);
    LiveMatchStoreTestAccess::SetLocalPrimaryId(*state->liveMatch, "Steam|first");
    RmlUiController controller(state, db);
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1280, 800, 1.0f));
    controller.Update(Config::Read(), false);
    controller.OpenHistory();
    auto& model = HistoryModel(controller);
    ASSERT_TRUE(WaitForHistoryResponse(controller, [&] { return !model.IsLoading() && model.Rows().size() == 1; }));
    EXPECT_EQ(model.Rows().front().match_id, "1");
    auto* row = HistoryDocument(controller)->QuerySelector(".history-row.item");
    ASSERT_NE(row, nullptr);
    Click(controller, row);
    ASSERT_TRUE(WaitForHistoryResponse(controller, [&] { return static_cast<bool>(model.Detail()); }));
    EXPECT_EQ(model.Detail()->accountPrimaryId, "Steam|first");
    LiveMatchStoreTestAccess::SetLocalPrimaryId(*state->liveMatch, "Steam|second");
    controller.Update(Config::Read(), false);
    EXPECT_EQ(model.Account(), "Steam|second");
    EXPECT_FALSE(model.IsDetailOpen());
    EXPECT_FALSE(model.Detail());
    ASSERT_TRUE(WaitForHistoryResponse(controller, [&] { return !model.IsLoading(); }));
    ASSERT_EQ(model.Rows().size(), 2u);
    EXPECT_EQ(model.Rows().front().match_id, "2");
    auto* sameMatch = HistoryDocument(controller)->QuerySelector("[data-match-id='1']");
    ASSERT_NE(sameMatch, nullptr);
    Click(controller, sameMatch);
    EXPECT_FALSE(model.Detail());
    ASSERT_TRUE(WaitForHistoryResponse(controller, [&] { return static_cast<bool>(model.Detail()); }));
    EXPECT_EQ(model.Detail()->matchId, 1);
    EXPECT_EQ(model.Detail()->accountPrimaryId, "Steam|second");
    EXPECT_EQ(model.Detail()->mmrAfter, 1300);
}

TEST_F(RmlUiControllerStateTest, HistoryCompactListAlignsPartialStatsWithoutInventingZerosOrCasualPlaylists) {
    WarpDevice warp;
    if (!warp.Create(800, 600)) GTEST_SKIP() << "WARP not available.";
    auto state = std::make_shared<UiState>();
    RmlUiController controller(state, nullptr);
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 800, 600, 1.25f));
    controller.Update(Config::Read(), false);
    controller.OpenHistory();

    const MatchRow rows[] = {
        {.matchId = 3, .playlist = "Unknown Playlist (999)", .playlistId = 999, .ranked = false, .hasScore = false},
        {.matchId = 2, .myGoals = 0, .mySaves = 11, .myShots = 2},
        {.matchId = 1, .myGoals = 0, .myAssists = 0, .mySaves = 0, .myShots = 0},
    };
    HistoryModel(controller).SetPage(rows, 3);
    controller.Render();

    auto* doc = HistoryDocument(controller);
    auto* unknown = doc->QuerySelector("[data-match-id='3'] .history-cell-playlist .history-cell-text");
    ASSERT_NE(unknown, nullptr);
    EXPECT_EQ(unknown->GetInnerRML(), "Unknown Playlist (999)");
    auto* missing = doc->QuerySelector("[data-match-id='3'] .history-cell-stats .label");
    ASSERT_NE(missing, nullptr);
    EXPECT_TRUE(missing->IsVisible());
    EXPECT_EQ(missing->GetInnerRML(), "No stats");

    Rml::ElementList headers, partial, zeros;
    doc->QuerySelectorAll(headers, ".history-row.header .history-stat-values > span");
    doc->QuerySelectorAll(partial, "[data-match-id='2'] .history-stat-values > span");
    doc->QuerySelectorAll(zeros, "[data-match-id='1'] .history-stat-values > span");
    ASSERT_EQ(headers.size(), 4u);
    ASSERT_EQ(partial.size(), headers.size());
    ASSERT_EQ(zeros.size(), headers.size());
    const char* expected[] = {"0", "–", "11", "2"};
    for (size_t i = 0; i < headers.size(); ++i) {
        EXPECT_EQ(partial[i]->GetInnerRML(), expected[i]);
        EXPECT_EQ(zeros[i]->GetInnerRML(), "0");
        EXPECT_GT(partial[i]->GetOffsetWidth(), 0);
        EXPECT_NEAR(partial[i]->GetAbsoluteOffset().x, headers[i]->GetAbsoluteOffset().x, 1.0f);
        if (i > 0) {
            EXPECT_LE(partial[i - 1]->GetAbsoluteOffset().x + partial[i - 1]->GetOffsetWidth(),
                      partial[i]->GetAbsoluteOffset().x + 1.0f);
        }
    }
    auto* all = doc->QuerySelector("[data-playlist='All']");
    auto* pending = doc->QuerySelector("[data-result='pending']");
    ASSERT_NE(all, nullptr);
    ASSERT_NE(pending, nullptr);
    EXPECT_NEAR(all->GetAbsoluteOffset().y, pending->GetAbsoluteOffset().y, 1.0f);
    EXPECT_LT(all->GetAbsoluteOffset().x + all->GetOffsetWidth(), pending->GetAbsoluteOffset().x);
    EXPECT_LE(pending->GetAbsoluteOffset().x + pending->GetOffsetWidth(), 800.0f);
}

TEST_F(RmlUiControllerStateTest, HistoryShowsOneUpgradeDividerAndLabelsLegacyMmr) {
    WarpDevice warp;
    if (!warp.Create(1280, 800)) GTEST_SKIP() << "WARP not available.";
    auto state = std::make_shared<UiState>();
    LiveMatchStoreTestAccess::SetLocalPrimaryId(*state->liveMatch, "Steam|mixed");
    RmlUiController controller(state, nullptr);
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1280, 800, 1.0f));
    controller.Update(Config::Read(), false);
    controller.OpenHistory();

    const MatchRow rows[] = {
        {.matchId = 3, .mmrBefore = 1200, .mmrAfter = 1207, .mmrBeforeStatus = HistoryRatingStatus::Observed, .mmrAfterStatus = HistoryRatingStatus::Estimated, .mmrDelta = 7, .mmrDeltaStatus = HistoryRatingStatus::Estimated},
        {.matchId = 2, .mmrBefore = 1190, .mmrAfter = 1200, .mmrBeforeStatus = HistoryRatingStatus::Legacy, .mmrAfterStatus = HistoryRatingStatus::Legacy, .mmrDelta = 10, .mmrDeltaStatus = HistoryRatingStatus::Legacy, .beforeRatingUpgrade = true},
        {.matchId = 1, .mmrAfter = 1190, .mmrAfterStatus = HistoryRatingStatus::Legacy, .beforeRatingUpgrade = true},
    };
    HistoryModel(controller).SetPage(rows, 3);
    controller.Render();

    auto* document = HistoryDocument(controller);
    Rml::ElementList dividers;
    document->QuerySelectorAll(dividers, ".history-upgrade-divider");
    ASSERT_EQ(std::count_if(dividers.begin(), dividers.end(), [](auto* divider) { return divider->IsVisible(); }), 1);
    EXPECT_TRUE(dividers[1]->IsVisible());
    auto* legacy = document->QuerySelector("[data-match-id='2'] .history-cell-mmr");
    ASSERT_NE(legacy, nullptr);
    EXPECT_NE(legacy->GetInnerRML().find("+10"), std::string::npos);
    EXPECT_EQ(legacy->GetInnerRML().find("~+10"), std::string::npos);
    const auto* tooltip = legacy->QuerySelector(".tooltip-bubble");
    ASSERT_NE(tooltip, nullptr);
    EXPECT_EQ(tooltip->GetInnerRML(), "Recorded by older versions");
    auto* native = document->QuerySelector("[data-match-id='3'] .history-cell-mmr");
    ASSERT_NE(native, nullptr);
    EXPECT_NE(native->GetInnerRML().find("~+7"), std::string::npos);
    const auto* nativeTooltip = native->QuerySelector(".tooltip-bubble");
    ASSERT_NE(nativeTooltip, nullptr);
    EXPECT_EQ(nativeTooltip->GetInnerRML(), "1200 → ~1207");
}

TEST_F(RmlUiControllerStateTest, HistoryClipboardReportsLockedAndRejectedCopiesSeparatelyFromBrowserLaunch) {
    WarpDevice warp;
    if (!warp.Create(1280, 800)) GTEST_SKIP() << "WARP not available.";
    auto state = std::make_shared<UiState>();
    RmlUiController controller(state, nullptr);
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1280, 800, 1.0f));
    controller.Update(Config::Read(), false);

    struct Probe {
        bool locked = true;
        bool reject = false;
        bool browser = true;
        int closes = 0;
        std::wstring clipboard = L"previous";
        std::string opened;
    };
    static thread_local Probe probe;
    probe = {};
    InstallShareApi(controller, {
                                    .open = [](HWND) -> BOOL { return !probe.locked; },
                                    .empty = []() -> BOOL {
                                        probe.clipboard.clear();
                                        return TRUE;
                                    },
                                    .set = [](UINT format, HANDLE memory) -> HANDLE {
                                        EXPECT_EQ(format, CF_UNICODETEXT);
                                        if (probe.reject) return nullptr;
                                        auto* text = static_cast<const wchar_t*>(GlobalLock(memory));
                                        if (!text) return nullptr;
                                        probe.clipboard = text;
                                        GlobalUnlock(memory);
                                        GlobalFree(memory);
                                        return reinterpret_cast<HANDLE>(1);
                                    },
                                    .close = []() -> BOOL {
                                        ++probe.closes;
                                        return TRUE;
                                    },
                                    .launch = [](HWND, LPCSTR, LPCSTR url, LPCSTR, LPCSTR, INT) -> HINSTANCE {
                                        probe.opened = url;
                                        return reinterpret_cast<HINSTANCE>(static_cast<INT_PTR>(probe.browser ? 33 : 32));
                                    },
                                });
    auto detail = std::make_shared<MatchDetail>();
    detail->found = true;
    detail->ourTeam.push_back(MatchDetailPlayer{.name = "PlayerOne", .isMe = true});
    HistoryModel(controller).OpenDetail();
    HistoryModel(controller).SetDetail(detail);
    ASSERT_TRUE(ViewAction(controller, "history-copy"));
    EXPECT_EQ(probe.clipboard, L"previous");
    EXPECT_EQ(probe.closes, 0);
    EXPECT_NE(ToastMessage(controller).find("Try again"), std::string::npos);
    EXPECT_EQ(ToastMessage(controller).find("Copied"), std::string::npos);

    ASSERT_TRUE(ViewAction(controller, "history-share-card"));
    const auto anonymous = OmniStats::MatchCard::ParseMatchCardUrl(probe.opened);
    ASSERT_TRUE(anonymous);
    EXPECT_FALSE(anonymous->contains("name"));
    EXPECT_EQ(ToastMessage(controller), "Browser opened. Couldn't copy the link. Try again.");
    probe.locked = false;
    probe.reject = true;
    probe.browser = false;
    ASSERT_TRUE(ViewAction(controller, "history-share-card"));
    EXPECT_EQ(probe.closes, 1);
    EXPECT_EQ(ToastMessage(controller), "Couldn't open the browser or copy the link. Try again.");
    ASSERT_TRUE(ViewAction(controller, "pro-open-pricing"));
    EXPECT_NE(ToastMessage(controller).find("Try again"), std::string::npos);

    probe.reject = false;
    ASSERT_TRUE(ViewAction(controller, "history-share-card"));
    EXPECT_EQ(ToastMessage(controller), "Couldn't open the browser. Link copied.");
    EXPECT_EQ(probe.clipboard, std::wstring(probe.opened.begin(), probe.opened.end()));
    probe.browser = true;
    ASSERT_TRUE(ViewAction(controller, "history-share-card"));
    EXPECT_EQ(ToastMessage(controller), "Browser opened. Link copied.");
    ASSERT_TRUE(ViewAction(controller, "history-copy"));
    EXPECT_NE(probe.clipboard.find(L"You"), std::wstring::npos);
    EXPECT_EQ(probe.clipboard.find(L"PlayerOne"), std::wstring::npos);
    EXPECT_EQ(ToastMessage(controller), "Copied match summary to clipboard.");
}

TEST_F(RmlUiControllerStateTest, HistoryClipboardLabelsEstimatesAndOmitsUnknownSides) {
    MatchDetail detail;
    detail.found = true;
    detail.mmrBefore = 1200;
    detail.mmrAfter = 1210;
    detail.mmrBeforeStatus = HistoryRatingStatus::Estimated;
    detail.mmrAfterStatus = HistoryRatingStatus::Observed;
    detail.mmrDelta = 10;
    detail.mmrDeltaStatus = HistoryRatingStatus::Estimated;
    detail.ourTeam.push_back(MatchDetailPlayer{.name = "Me", .mmr = 1200, .mmrStatus = HistoryRatingStatus::Estimated});
    detail.theirTeam.push_back(MatchDetailPlayer{.name = "Other"});

    auto text = HistoryView::BuildScoreboardSummary(detail);
    EXPECT_NE(text.find("MMR: ~1200 → 1210 (~+10)"), std::string::npos);
    EXPECT_NE(text.find(" | ~1200 | "), std::string::npos);
    EXPECT_NE(text.find("Opponent 1 |  |  | "), std::string::npos);

    detail.mmrAfter.reset();
    detail.mmrDelta.reset();
    text = HistoryView::BuildScoreboardSummary(detail);
    EXPECT_NE(text.find("MMR: Pre: ~1200\n"), std::string::npos);
    EXPECT_EQ(text.find("1210"), std::string::npos);
}

TEST_F(RmlUiControllerStateTest, HistoryClipboardHidesBothTeamsAndDepartureNames) {
    MatchDetail detail;
    detail.found = true;
    detail.ourTeam.push_back(MatchDetailPlayer{.name = "Forest", .isMe = true});
    detail.ourTeam.push_back(MatchDetailPlayer{.name = "Grove"});
    detail.theirTeam.push_back(MatchDetailPlayer{.name = "River"});
    auto& analytics = detail.analytics.emplace();
    analytics.playSeconds = 300;
    auto& departure = analytics.departures.emplace_back();
    departure.team = 0;
    departure.name = "EarlierAlias";
    const auto anonymous = HistoryView::BuildScoreboardSummary(detail);
    const auto named = HistoryView::BuildScoreboardSummary(detail, /*hideNames=*/false);
    for (const char* name : {"Forest", "Grove", "River", "EarlierAlias"}) {
        EXPECT_EQ(anonymous.find(name), std::string::npos);
        EXPECT_NE(named.find(name), std::string::npos);
    }
    EXPECT_NE(anonymous.find("A teammate left the match"), std::string::npos);
    EXPECT_NE(anonymous.find("Teammate 1"), std::string::npos);
    EXPECT_NE(anonymous.find("Opponent 1"), std::string::npos);
}

TEST_F(RmlUiControllerStateTest, HistoryClipboardDoesNotSubstituteAnotherPlayersTelemetryOrIdentity) {
    MatchDetail detail;
    detail.found = true;
    detail.accountPrimaryId = "Steam|local";
    detail.ourTeam.push_back(MatchDetailPlayer{.primaryId = "Steam|missing-name"});
    auto& analytics = detail.analytics.emplace();
    analytics.playSeconds = 300.0f;
    auto& teammate = analytics.players.emplace_back();
    teammate.primaryId = "Steam|mate";
    teammate.car.emplace().sampledSeconds = 60.0f;
    teammate.car->boostUsed = 200;
    auto text = HistoryView::BuildScoreboardSummary(detail);
    EXPECT_EQ(text.find("Your Telemetry"), std::string::npos);
    EXPECT_EQ(text.find("Steam|"), std::string::npos);
    EXPECT_EQ(text.find("Possession:"), std::string::npos);
    auto& local = analytics.players.emplace_back();
    local.primaryId = detail.accountPrimaryId;
    local.car.emplace().sampledSeconds = 60.0f;
    local.car->boostUsed = 350;
    text = HistoryView::BuildScoreboardSummary(detail);
    EXPECT_NE(text.find("Your Telemetry: 350 BPM"), std::string::npos);
}

TEST_F(RmlUiControllerStateTest, HistoryClipboardKeepsLegacyScoreboardText) {
    MatchDetail detail;
    detail.found = true;
    detail.mmrBefore = 1200;
    detail.mmrAfter = 1210;
    detail.mmrDelta = 10;
    detail.mmrBeforeStatus = HistoryRatingStatus::Legacy;
    detail.mmrAfterStatus = HistoryRatingStatus::Legacy;
    detail.mmrDeltaStatus = HistoryRatingStatus::Legacy;
    const auto text = HistoryView::BuildScoreboardSummary(detail);
    EXPECT_NE(text.find("MMR: 1200 → 1210 (+10)\n"), std::string::npos);
    EXPECT_EQ(text.find("Recorded by older versions"), std::string::npos);
}
