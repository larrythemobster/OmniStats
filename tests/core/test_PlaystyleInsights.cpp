#include <gtest/gtest.h>

#include "core/game/PlaystyleInsights.hpp"

#include <algorithm>

namespace {

    AnalyticsMatchRow CreateMatchSample(bool win,
                                        float bpm,
                                        float supersonicPct,
                                        float avgHitSpeed,
                                        int hits,
                                        const std::string& playlist = "2v2",
                                        int playlistId = 11,
                                        const std::string& arena = "DFH Stadium") {
        AnalyticsMatchRow row;
        row.win = win;
        row.playlist = playlist;
        row.playlistId = playlistId;
        row.arena = arena;
        row.myTeam = 0;
        row.ourScore = win ? 3 : 1;
        row.theirScore = win ? 1 : 3;

        MatchAnalytics ma;
        ma.playSeconds = 300.0f;
        ma.possessionSeconds[0] = 160.0f;
        ma.possessionSeconds[1] = 140.0f;

        PlayerAnalytics pa;
        pa.primaryId = "local_player";
        pa.team = 0;
        pa.hits = hits;
        pa.hitSpeedSum = avgHitSpeed * static_cast<float>(hits);
        pa.aerialHits = 3;
        pa.firstTouches = 2;
        pa.demosInflicted = 1;
        pa.demosTaken = 1;

        CarTelemetry ct;
        ct.sampledSeconds = 300.0f;
        ct.distance = 300.0f * (55.0f / 0.036f);
        ct.boostUsed = static_cast<int>(bpm * (300.0f / 60.0f));
        ct.boostIntegral = 15000.0f;
        ct.zeroBoostSeconds = 30.0f;
        ct.fullBoostSeconds = 30.0f;
        ct.supersonicSeconds = (supersonicPct / 100.0f) * 300.0f;
        ct.boostSpeedSeconds = 60.0f;
        ct.slowSeconds = 150.0f;
        ct.airSeconds = 45.0f;
        ct.wallSeconds = 30.0f;
        ct.bigPads = 12;
        ct.smallPads = 25;
        ct.powerslideCount = 35;

        pa.car = ct;
        ma.players.push_back(pa);

        KickoffRecord ko1;
        ko1.possessionTeam = 0;
        KickoffRecord ko2;
        ko2.possessionTeam = 1;
        ma.kickoffs.push_back(ko1);
        ma.kickoffs.push_back(ko2);

        row.analytics = std::move(ma);
        return row;
    }

} // namespace

TEST(PlaystyleInsightsTest, EmptyMatchesYieldEmptyState) {
    const auto report = Playstyle::ComputePlaystyle({}, "local_player");
    EXPECT_EQ(report.totalMatchesWithTelemetry, 0);
    EXPECT_FALSE(report.emptyMessage.empty());
    EXPECT_TRUE(report.topSplits.empty());
    EXPECT_TRUE(report.recentForm.empty());
}

TEST(PlaystyleInsightsTest, MatchesWithoutLocalMeasurementsAreSkipped) {
    std::vector<AnalyticsMatchRow> matches;
    AnalyticsMatchRow rowWithoutAnalytics;
    matches.push_back(rowWithoutAnalytics);

    AnalyticsMatchRow rowWithPlayerNoCar;
    MatchAnalytics ma;
    PlayerAnalytics pa;
    pa.primaryId = "p1";
    ma.players.push_back(pa);
    rowWithPlayerNoCar.analytics = ma;
    matches.push_back(rowWithPlayerNoCar);

    const auto report = Playstyle::ComputePlaystyle(matches, "local_player");
    EXPECT_EQ(report.totalMatchesWithTelemetry, 0);
    EXPECT_FALSE(report.emptyMessage.empty());
}

TEST(PlaystyleInsightsTest, PlaylistFilteringWorks) {
    std::vector<AnalyticsMatchRow> matches;
    matches.push_back(CreateMatchSample(true, 400.0f, 20.0f, 65.0f, 30, "2v2", 11));
    matches.push_back(CreateMatchSample(false, 350.0f, 15.0f, 60.0f, 25, "1v1", 10));
    matches.push_back(CreateMatchSample(true, 420.0f, 22.0f, 70.0f, 35, "3v3", 13));

    const auto allReport = Playstyle::ComputePlaystyle(matches, "local_player");
    EXPECT_EQ(allReport.totalMatchesWithTelemetry, 3);

    const auto doublesReport = Playstyle::ComputePlaystyle(matches, "local_player", "2v2");
    EXPECT_EQ(doublesReport.totalMatchesWithTelemetry, 1);

    const auto duelReport = Playstyle::ComputePlaystyle(matches, "local_player", "1v1");
    EXPECT_EQ(duelReport.totalMatchesWithTelemetry, 1);

    const auto standardReport = Playstyle::ComputePlaystyle(matches, "local_player", "3v3");
    EXPECT_EQ(standardReport.totalMatchesWithTelemetry, 1);
}

TEST(PlaystyleInsightsTest, RecentFormLast10VsPrevious40) {
    std::vector<AnalyticsMatchRow> matches;
    // 10 recent matches with high BPM (450)
    for (int i = 0; i < 10; ++i) {
        matches.push_back(CreateMatchSample(true, 450.0f, 25.0f, 70.0f, 40));
    }
    // 20 older matches with lower BPM (350)
    for (int i = 0; i < 20; ++i) {
        matches.push_back(CreateMatchSample(false, 350.0f, 15.0f, 60.0f, 30));
    }

    const auto report = Playstyle::ComputePlaystyle(matches, "local_player");
    EXPECT_EQ(report.totalMatchesWithTelemetry, 30);
    EXPECT_EQ(report.recentCount, 10);
    EXPECT_EQ(report.previousCount, 20);

    ASSERT_GE(report.recentForm.size(), 4u);
    // Boost per minute
    EXPECT_EQ(report.recentForm[0].label, "Boost per minute");
    EXPECT_EQ(report.recentForm[0].recentVal, "450");
    EXPECT_EQ(report.recentForm[0].previousVal, "350");
    EXPECT_EQ(report.recentForm[0].delta, "+100");
    EXPECT_EQ(report.recentForm[0].tone, 1);

    // Supersonic
    EXPECT_EQ(report.recentForm[1].label, "Supersonic");
    EXPECT_EQ(report.recentForm[1].recentVal, "25%");
    EXPECT_EQ(report.recentForm[1].previousVal, "15%");
    EXPECT_EQ(report.recentForm[1].delta, "+10.0 pp");
    EXPECT_EQ(report.recentForm[1].tone, 1);
}

TEST(PlaystyleInsightsTest, WinsSplitsRequiresEightWinsAndLosses) {
    std::vector<AnalyticsMatchRow> matches;
    // 7 wins and 8 losses -> not enough wins!
    for (int i = 0; i < 7; ++i)
        matches.push_back(CreateMatchSample(true, 400.0f, 20.0f, 65.0f, 30));
    for (int i = 0; i < 8; ++i)
        matches.push_back(CreateMatchSample(false, 350.0f, 15.0f, 60.0f, 25));

    const auto report = Playstyle::ComputePlaystyle(matches, "local_player");
    EXPECT_EQ(report.winsWithTelemetry, 7);
    EXPECT_EQ(report.lossesWithTelemetry, 8);
    EXPECT_TRUE(report.topSplits.empty());
    EXPECT_NE(report.splitsEmptyMessage.find("1 win."), std::string::npos);
}

TEST(PlaystyleInsightsTest, OtherCarsCannotSupplyLocalReadingsOrHideEstimatedPads) {
    auto game = CreateMatchSample(true, 400, 20, 60, 30);
    auto teammate = game.analytics->players.front();
    teammate.primaryId = "teammate";
    teammate.car->boostUsed = 0;
    teammate.car->padsFromPickupEvents = true;
    game.analytics->players.insert(game.analytics->players.begin(), teammate);
    const auto report = Playstyle::ComputePlaystyle({game}, "local_player");
    EXPECT_EQ(report.recentForm.at(0).recentVal, "400");
    EXPECT_NE(report.sampleSummary.find("estimates"), std::string::npos);
    game.analytics->players.pop_back();
    EXPECT_EQ(Playstyle::ComputePlaystyle({game}, "local_player").totalMatchesWithTelemetry, 0);
}

TEST(PlaystyleInsightsTest, MissingReadingsCannotBecomeZeroesOrQualifyAWinSplit) {
    std::vector<AnalyticsMatchRow> matches;
    for (int i = 0; i < 16; ++i) {
        auto& match = matches.emplace_back(CreateMatchSample(i < 8, 400, 20, 60, 30));
        match.analytics->kickoffs[0].firstTouchId = "local_player";
        match.analytics->kickoffs[1].firstTouchId = "other";
        match.analytics->possessionSeconds = i < 8 ? std::array{200.f, 100.f} : std::array{100.f, 200.f};
    }
    matches[0].analytics->possessionSeconds = {};
    matches[0].analytics->kickoffs.clear();
    matches[0].analytics->players.front().hits = 0;
    const auto report = Playstyle::ComputePlaystyle(matches, "local_player");
    EXPECT_EQ(report.totalMatchesWithTelemetry, 16);
    for (const auto* key : {"possession", "avg_hit_speed", "first_touch"}) {
        const auto it = std::ranges::find(report.metrics, key, &Playstyle::MetricSummary::key);
        ASSERT_NE(it, report.metrics.end());
        EXPECT_EQ(it->games, 15);
    }
    const auto touch = std::ranges::find(report.metrics, "first_touch", &Playstyle::MetricSummary::key);
    EXPECT_EQ(touch->formattedValue, "50%");
    EXPECT_EQ(report.recentForm.at(2).recentVal, "60 km/h");
    const auto mph = Playstyle::ComputePlaystyle(matches, "local_player", "All", true);
    EXPECT_EQ(mph.recentForm.at(2).recentVal, "37 mph");
    EXPECT_TRUE(mph.recentForm.at(2).delta.ends_with(" mph"));
    EXPECT_EQ(std::ranges::find(mph.metrics, "avg_hit_speed", &Playstyle::MetricSummary::key)->formattedValue, "37 mph");
    EXPECT_EQ(std::ranges::find(report.topSplits, "possession", &Playstyle::WinSplit::metricKey), report.topSplits.end());
}

TEST(PlaystyleInsightsTest, CarCoverageOnlyFiltersCarMetrics) {
    std::vector<AnalyticsMatchRow> matches;
    for (float seconds : {0.f, 1.f, 59.f, 60.f, 300.f}) {
        auto& match = matches.emplace_back(CreateMatchSample(true, 400, 20, 60, 30));
        match.shots = 2;
        auto& car = *match.analytics->players.front().car;
        car.sampledSeconds = seconds;
        car.zeroBoostSeconds = seconds < 60 ? seconds : 0;
        car.boostUsed = seconds == 60 ? 400 : 2000;
        car.supersonicSeconds = seconds * 0.2f;
    }
    auto& noCar = matches.emplace_back(CreateMatchSample(true, 400, 20, 60, 30));
    noCar.analytics->players.front().car.reset();
    noCar.shots = 4;
    matches.emplace_back().shots = 0;
    const auto report = Playstyle::ComputePlaystyle(matches, "local_player");
    EXPECT_EQ(report.totalMatchesWithTelemetry, 7);
    const auto metric = [&](const char* key) { return std::ranges::find(report.metrics, key, &Playstyle::MetricSummary::key); };
    for (const char* key : {"zero_boost", "bpm", "big_pads", "avg_speed", "powerslides"}) {
        ASSERT_NE(metric(key), report.metrics.end());
        EXPECT_EQ(metric(key)->games, 2);
    }
    EXPECT_FLOAT_EQ(metric("zero_boost")->overallMean, 0.f);
    EXPECT_EQ(report.recentForm.at(0).recentVal, "400");
    EXPECT_EQ(report.recentForm.at(1).recentVal, "20%");
    for (const char* key : {"hits", "avg_hit_speed", "possession", "demos_taken", "touches"}) {
        ASSERT_NE(metric(key), report.metrics.end());
        EXPECT_EQ(metric(key)->games, 6);
    }
    ASSERT_NE(metric("shots"), report.metrics.end());
    EXPECT_EQ(metric("shots")->games, 7);
    EXPECT_FLOAT_EQ(metric("shots")->overallMean, 2.f);
}

TEST(PlaystyleInsightsTest, UnavailablePadsDoNotCountAsZeroOrHideMeasuredBoost) {
    auto measured = CreateMatchSample(true, 400, 20, 60, 30);
    measured.analytics->players.front().car->padsFromPickupEvents = true;
    auto missing = CreateMatchSample(false, 300, 20, 60, 30);
    auto& car = *missing.analytics->players.front().car;
    car.padsUnavailable = true;
    car.bigPads = car.smallPads = 0;
    const auto report = Playstyle::ComputePlaystyle({measured, missing}, "local_player");
    for (const char* key : {"big_pads", "small_pads"}) {
        const auto pad = std::ranges::find(report.metrics, key, &Playstyle::MetricSummary::key);
        ASSERT_NE(pad, report.metrics.end());
        EXPECT_EQ(pad->games, 1);
        EXPECT_GT(pad->overallMean, 0.f);
    }
    EXPECT_EQ(report.sampleSummary.find("estimates"), std::string::npos);
    EXPECT_EQ(report.recentForm.at(0).recentVal, "350");
}

TEST(PlaystyleInsightsTest, ShortCoverageCannotQualifyCarSplitsOrReplaceMissingRecentData) {
    std::vector<AnalyticsMatchRow> matches;
    for (int i = 0; i < 20; ++i) {
        auto& match = matches.emplace_back(CreateMatchSample(i < 10, 400, 20, 60, 30));
        match.goals = i < 10 ? 3 : 1;
        if (i < 10) match.analytics->players.front().car->sampledSeconds = 59;
    }
    const auto report = Playstyle::ComputePlaystyle(matches, "local_player");
    EXPECT_EQ(report.recentForm.at(0).previousVal, "400");
    EXPECT_TRUE(report.recentForm.at(0).delta.empty());
    ASSERT_EQ(report.topSplits.size(), 1u);
    EXPECT_EQ(report.topSplits.front().metricKey, "goals");
}

TEST(PlaystyleInsightsTest, ScoreboardOnlyGamesDoNotAddUnmeasuredStats) {
    AnalyticsMatchRow match;
    match.shots = 3;
    const auto report = Playstyle::ComputePlaystyle({match}, "local_player");
    ASSERT_EQ(report.metrics.size(), 1u);
    EXPECT_EQ(report.metrics.front().key, "shots");
    EXPECT_FLOAT_EQ(report.metrics.front().overallMean, 3.f);
    EXPECT_TRUE(report.recentForm.empty());

    match.shots.reset();
    match.demos = 2;
    match.localStats.emplace().demoed = 1;
    const auto demos = Playstyle::ComputePlaystyle({match}, "local_player");
    const auto inflicted = std::ranges::find(demos.metrics, "demos_inflicted", &Playstyle::MetricSummary::key);
    const auto taken = std::ranges::find(demos.metrics, "demos_taken", &Playstyle::MetricSummary::key);
    ASSERT_NE(inflicted, demos.metrics.end());
    ASSERT_NE(taken, demos.metrics.end());
    EXPECT_FLOAT_EQ(inflicted->overallMean, 2.f);
    EXPECT_FLOAT_EQ(taken->overallMean, 1.f);
}

TEST(PlaystyleInsightsTest, PersonalFirstTouchAndTeamOutcomesUseMeasuredGameRates) {
    std::vector<AnalyticsMatchRow> games;
    for (int i = 0; i < 5; ++i) {
        auto& match = games.emplace_back(CreateMatchSample(true, 400, 20, 60, 30));
        match.analytics->players.front().car.reset();
        KickoffRecord ko;
        ko.firstTouchId = i < 4 ? "local_player" : "teammate";
        ko.firstTouchTeam = 0;
        ko.possessionTeam = i < 4 ? 0 : 1;
        match.analytics->kickoffs.assign(i < 4 ? 1 : 16, ko);
    }
    auto& unknown = games.emplace_back(CreateMatchSample(true, 400, 20, 60, 30));
    unknown.analytics->kickoffs = {KickoffRecord{}};
    const auto report = Playstyle::ComputePlaystyle(games, "local_player");
    const auto touch = std::ranges::find(report.metrics, "first_touch", &Playstyle::MetricSummary::key);
    ASSERT_NE(touch, report.metrics.end());
    EXPECT_EQ(touch->games, 5);
    EXPECT_EQ(touch->formattedValue, "80%");
    EXPECT_NE(touch->label.find("20 kickoffs"), std::string::npos);
    const auto trends = Playstyle::ComputeAnalyticsTrends(games);
    EXPECT_EQ(trends.teamPossession.games, 5);
    EXPECT_EQ(trends.teamPossession.attempts, 20);
    EXPECT_DOUBLE_EQ(trends.teamPossession.rate, 0.8);
    EXPECT_DOUBLE_EQ(trends.teamFirstTouch.rate, 1.0);
}

TEST(PlaystyleInsightsTest, SharedFirstTouchCountsWhenLocalPlayerIsListedSecond) {
    auto match = CreateMatchSample(true, 400, 20, 60, 30);
    auto& kickoffs = match.analytics->kickoffs;
    kickoffs[0].firstTouchId = "opponent";
    kickoffs[0].additionalFirstTouches.push_back({"local_player", 0});
    kickoffs[1].firstTouchId = "opponent";
    const auto report = Playstyle::ComputePlaystyle({match}, "local_player");
    const auto touch = std::ranges::find(report.metrics, "first_touch", &Playstyle::MetricSummary::key);
    ASSERT_NE(touch, report.metrics.end());
    EXPECT_EQ(touch->formattedValue, "50%");
}

TEST(PlaystyleInsightsTest, KickoffGoalAveragesRequireAnObservedKickoffAndKnownTeam) {
    auto scored = CreateMatchSample(true, 400, 20, 60, 30);
    scored.analytics->kickoffs[0].goalTeam = 0;
    auto unknown = scored;
    unknown.myTeam = -1;
    auto missing = scored;
    missing.analytics->kickoffs.clear();
    const auto report = Playstyle::ComputeAnalyticsTrends({scored, unknown, missing});
    EXPECT_EQ(report.kickoffGames, 1);
    EXPECT_EQ(report.teamPossession.attempts, 2);
    EXPECT_FLOAT_EQ(report.goalsAfterKickoffForPerGame, 1.0f);
}

TEST(PlaystyleInsightsTest, WinsSplitsComputesStandardizedEffectSize) {
    std::vector<AnalyticsMatchRow> matches;
    // 10 wins with high BPM (500) and 10 losses with lower BPM (300)
    for (int i = 0; i < 10; ++i)
        matches.push_back(CreateMatchSample(true, 500.0f, 25.0f, 75.0f, 40));
    for (int i = 0; i < 10; ++i)
        matches.push_back(CreateMatchSample(false, 300.0f, 15.0f, 55.0f, 25));

    const auto report = Playstyle::ComputePlaystyle(matches, "local_player");
    EXPECT_EQ(report.winsWithTelemetry, 10);
    EXPECT_EQ(report.lossesWithTelemetry, 10);
    EXPECT_TRUE(report.splitsEmptyMessage.empty());
    EXPECT_FALSE(report.topSplits.empty());
    EXPECT_LE(report.topSplits.size(), 5u);

    // First split should have positive effect size
    EXPECT_GT(report.topSplits[0].effectSize, 0.0f);
    EXPECT_FALSE(report.topSplits[0].sentence.empty());
}

TEST(PlaystyleInsightsTest, AnalyticsTrendsClutchArenasKickoffsLength) {
    std::vector<AnalyticsMatchRow> matches;
    // Match 1: OT win in DFH Stadium
    auto m1 = CreateMatchSample(true, 400.0f, 20.0f, 65.0f, 30, "2v2", 11, "DFH Stadium");
    m1.analytics->endedInOvertime = true;
    m1.ourScore = 3;
    m1.theirScore = 2; // one-goal game
    GoalRecord g1;
    g1.team = 0; // scored first
    m1.analytics->goals.push_back(g1);
    matches.push_back(m1);

    // Match 2: Regulation loss in DFH Stadium
    auto m2 = CreateMatchSample(false, 380.0f, 18.0f, 60.0f, 28, "2v2", 11, "DFH Stadium");
    m2.ourScore = 0;
    m2.theirScore = 3;
    GoalRecord g2;
    g2.team = 1; // conceded first
    m2.analytics->goals.push_back(g2);
    matches.push_back(m2);

    // Match 3: Win in Mannfield
    auto m3 = CreateMatchSample(true, 410.0f, 22.0f, 68.0f, 32, "2v2", 11, "Mannfield");
    matches.push_back(m3);

    const auto report = Playstyle::ComputeAnalyticsTrends(matches, "All");
    EXPECT_EQ(report.overtimeGames.games, 1);
    EXPECT_EQ(report.overtimeGames.wins, 1);
    EXPECT_EQ(report.oneGoalGames.games, 1);
    EXPECT_EQ(report.scoredFirst.games, 1);
    EXPECT_EQ(report.concededFirst.games, 1);
    EXPECT_EQ(report.totalKickoffs, 6);
    EXPECT_EQ(report.teamPossession.games, 3);
    EXPECT_DOUBLE_EQ(report.teamPossession.rate, 0.5);
    EXPECT_EQ(report.regulationGames.games, 2);
    EXPECT_EQ(report.overtimeLengthGames.games, 1);
}
