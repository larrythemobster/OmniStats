#include <algorithm>
#include <gtest/gtest.h>

#include "ui/rml/views/ProInsightsView.hpp"

namespace {
    using Mode = ProInsightsView::Mode;
    using State = EntitlementSnapshot::State;

    TEST(ProInsightsView, ModeFollowsEntitlementOfferAndEngine) {
        EXPECT_EQ(ProInsightsView::ModeFor({.state = State::Active}, true), Mode::Pro);
        EXPECT_EQ(ProInsightsView::ModeFor({.state = State::Active}, false), Mode::Preview);
        EXPECT_EQ(ProInsightsView::ModeFor({.state = State::Inactive, .offerEnabled = true}, true), Mode::Preview);
        EXPECT_EQ(ProInsightsView::ModeFor({.state = State::SignedOut, .offerEnabled = true}, true), Mode::Preview);
        EXPECT_EQ(ProInsightsView::ModeFor({.state = State::Inactive}, true), Mode::Hidden);
        EXPECT_EQ(ProInsightsView::ModeFor({.state = State::Error}, true), Mode::Hidden);
        EXPECT_EQ(ProInsightsView::ModeFor({.state = State::Error, .offerEnabled = true}, true), Mode::Hidden);
        EXPECT_EQ(ProInsightsView::ModeFor({.state = State::Unknown, .offerEnabled = true}, true), Mode::Hidden);
    }

    TEST(ProInsightsView, PreviewShowsSamplesAndHiddenClearsThem) {
        ProInsightsView view;
        EXPECT_TRUE(view.SetMode(Mode::Preview));
        EXPECT_FALSE(view.SetMode(Mode::Preview));
        EXPECT_FALSE(view.CoachFindings().empty());
        EXPECT_FALSE(view.TopFinding().empty());
        EXPECT_FALSE(view.CoachRecurring().empty());
        ASSERT_FALSE(view.CoachPractice().empty());
        EXPECT_EQ(view.CoachPractice().front().status, "Improving");
        EXPECT_TRUE(view.CoachPractice().front().detail.starts_with("Goal from "));
        EXPECT_FALSE(view.TrendWeeks().empty());
        EXPECT_FALSE(view.TrendOverview().weeks.empty());
        EXPECT_FALSE(view.Duos().empty());
        EXPECT_FALSE(view.WrappedStats().empty());
        EXPECT_TRUE(view.SetMode(Mode::Hidden));
        EXPECT_TRUE(view.CoachFindings().empty());
        EXPECT_TRUE(view.CoachRecurring().empty());
        EXPECT_TRUE(view.CoachPractice().empty());
        EXPECT_TRUE(view.TrendWeeks().empty());
        EXPECT_TRUE(view.TrendOverview().weeks.empty());
        EXPECT_TRUE(view.TrendOverview().seasons.empty());
        EXPECT_TRUE(view.TrendOverview().winRate.empty());
        EXPECT_TRUE(view.TrendOverview().zeroBoost.empty());
        EXPECT_TRUE(view.Duos().empty());
        EXPECT_TRUE(view.WrappedStats().empty());
    }

    TEST(ProInsightsView, FreeCoachKeepsOnlyTheEligibleSessionAndClearsUnavailableReports) {
        ProInsightsView view;
        view.SetMode(Mode::Preview);
        FreeCoachReport free{.hasSession = true, .sessionMatches = 3, .baselineMatches = 12, .sessionId = 90, .playlistId = 11};
        view.SetFreeCoach(free);
        EXPECT_FALSE(view.FreeCoachReady());
        EXPECT_NE(view.FreeCoachCounts().find("Doubles"), std::string::npos);
        EXPECT_NE(view.FreeCoachCounts().find("3 of 5"), std::string::npos);
        EXPECT_NE(view.FreeCoachCounts().find("12 of 20"), std::string::npos);
        EXPECT_EQ(view.FreeCoachSessionId(), 90);
        EXPECT_EQ(view.FreeCoachPlaylistId(), 11);

        view.Overview().SetPage("coach-example");
        free.report = {.locked = false, .sessionMatches = 5, .baselineMatches = 23, .playlist = "Doubles", .findings = {{.id = "zero_boost", .headline = "Time on zero boost: 27%"}}};
        free.sessionAtUnix = 1795737600;
        free.nextAtUnix = free.sessionAtUnix + ProEngine::WeekSeconds;
        view.SetFreeCoach(free);
        EXPECT_TRUE(view.FreeCoachReady());
        EXPECT_EQ(view.Overview().Page(), "coach");
        EXPECT_EQ(view.TopFinding(), "Time on zero boost: 27%");
        EXPECT_TRUE(view.CoachRecurring().empty());
        EXPECT_TRUE(view.CoachPractice().empty());
        EXPECT_TRUE(view.FreeCoachCounts().empty());

        free.report = {};
        view.SetFreeCoach(free);
        EXPECT_FALSE(view.FreeCoachReady());
        EXPECT_EQ(view.FreeCoachSessionId(), 0);
        EXPECT_TRUE(view.FreeCoachCounts().empty());
        EXPECT_NE(view.FreeCoachStatus().find("no longer available"), std::string::npos);
        EXPECT_NE(view.FreeCoachStatus().find("2026"), std::string::npos);
        view.SetMode(Mode::Pro);
        EXPECT_TRUE(view.FreeCoachStatus().empty());
        EXPECT_TRUE(view.CoachFindings().empty());
    }

    TEST(ProInsightsView, LockedReportsAskForARefresh) {
        ProInsightsView view;
        view.SetMode(Mode::Pro);
        view.SetCoach({.locked = true});
        EXPECT_TRUE(view.CoachFindings().empty());
        EXPECT_TRUE(view.TopFinding().empty());
        view.SetWrapped({.locked = true}, {});
        EXPECT_TRUE(view.WrappedStats().empty());
    }

    TEST(ProInsightsView, TrendMetricPicksTheSeriesValues) {
        ProInsightsView view;
        view.SetMode(Mode::Pro);
        ProEngine::ProTrendsReport report{.locked = false};
        ProEngine::PlaylistSeries series{.playlistId = 11, .playlist = "Doubles"};
        series.weekly.push_back({.startsAtUnix = 1764547200, .matches = 9, .metrics = {.winRate = 0.6f, .demosTaken = 1.5f}});
        series.weekly.push_back({.startsAtUnix = 1765152000, .matches = 12, .metrics = {.winRate = 0.25f, .demosTaken = 3.0f}});
        report.playlists.push_back(series);
        view.SetTrends(report);
        ASSERT_EQ(view.TrendWeeks().size(), 2u);
        EXPECT_EQ(view.TrendWeeks()[0].value, "25%");
        EXPECT_EQ(view.TrendWeeks()[0].games, "12 games");
        view.SetTrendMetric("demos_taken");
        EXPECT_EQ(view.TrendWeeks()[0].value, "3.0");
        EXPECT_EQ(view.TrendWeeks()[0].width, "100%");
        EXPECT_EQ(view.TrendWeeks()[1].width, "50%");
        view.SetTrendMetric("unknown");
        EXPECT_EQ(view.TrendWeeks()[0].value, "25%");
    }

    TEST(ProInsightsView, RecentTrendsKeepTheLatestFourWeeksInOrderAndCompareOnlyTheLastTwoSeasons) {
        ProInsightsView view;
        ProEngine::ProTrendsReport report{.locked = false};
        auto& series = report.playlists.emplace_back();
        series.playlistId = 11;
        series.playlist = "Doubles";
        constexpr int64_t december = 1764547200;
        for (int i = 0; i < 5; ++i)
            series.weekly.push_back({.startsAtUnix = december + i * ProEngine::WeekSeconds, .matches = 10 + i, .metrics = {.winRate = i == 1 ? 0.4545f : 0.5f, .possessionShare = 0.48f, .zeroBoostShare = 0.0f}});
        series.seasons = {{.season = 21, .matches = 100, .metrics = {.winRate = 0.60f}},
                          {.season = 23, .matches = 100, .metrics = {.winRate = 0.49f, .zeroBoostShare = 0.17f}},
                          {.season = 24, .matches = 100, .metrics = {.winRate = 0.56f, .zeroBoostShare = 0.13f}}};
        view.SetTrends(report);
        const auto& overview = view.TrendOverview();
        ASSERT_EQ(overview.weeks.size(), 4u);
        EXPECT_EQ(overview.period, "Latest 4 qualifying weeks · 50 games");
        EXPECT_EQ(overview.weeks.front().date, "08 Dec 2025");
        EXPECT_EQ(overview.weeks.front().games, 11);
        EXPECT_EQ(overview.weeks.front().rate, "45%");
        EXPECT_EQ(overview.weeks.front().tone, -1);
        EXPECT_EQ(overview.weeks.back().date, "29 Dec 2025");
        EXPECT_TRUE(overview.weeks.back().gap.empty());
        EXPECT_EQ(overview.weeks.back().rate, "50%");
        EXPECT_EQ(overview.weeks.back().tone, 0);
        EXPECT_EQ(overview.weeks.back().possession, "48%");
        EXPECT_EQ(overview.weeks.back().zeroBoost, "0%");
        EXPECT_EQ(overview.seasons, "Season 23 (100 games) → Season 24 (100 games)");
        EXPECT_EQ(overview.winRate, "49% → 56%");
        EXPECT_EQ(overview.zeroBoost, "17% → 13%");
        view.SetTrendMetric("possession");
        ASSERT_EQ(view.TrendWeeks().size(), 5u);
        EXPECT_EQ(view.TrendWeeks().front().value, "48%");
        EXPECT_EQ(overview.weeks.back().rate, "50%");
    }

    TEST(ProInsightsView, SwitchingTrendPlaylistsKeepsPartialSamplesAndClearsMissingPeriods) {
        ProInsightsView view;
        ProEngine::ProTrendsReport report{.locked = false};
        report.playlists.push_back({.playlistId = 11, .playlist = "Doubles", .weekly = {{.startsAtUnix = 1764547200, .matches = 10, .metrics = {.winRate = 0.5f}}, {.startsAtUnix = 1765756800, .matches = 17, .metrics = {.winRate = 0.0f, .zeroBoostShare = 0.12f, .zeroBoostGames = 4}}}});
        report.playlists.push_back({.playlistId = 13, .playlist = "Standard", .seasons = {{.season = 24, .matches = 20, .metrics = {.winRate = 0.75f}}}});
        view.SetTrends(report);
        const auto& overview = view.TrendOverview();
        ASSERT_EQ(overview.weeks.size(), 2u);
        EXPECT_EQ(overview.period, "Latest 2 qualifying weeks · 27 games");
        EXPECT_TRUE(overview.weeks.front().gap.empty());
        EXPECT_EQ(overview.weeks.back().gap, "1 week below the 5-game minimum");
        EXPECT_EQ(overview.weeks.back().rate, "0%");
        EXPECT_EQ(overview.weeks.back().possession, "No data");
        EXPECT_EQ(overview.weeks.back().zeroBoost, "12% (4/17)");
        view.SetTrendPlaylist("13");
        EXPECT_TRUE(overview.weeks.empty());
        EXPECT_TRUE(overview.period.empty());
        EXPECT_EQ(overview.seasons, "Season 24 (20 games)");
        EXPECT_EQ(overview.winRate, "75%");
        EXPECT_EQ(overview.zeroBoost, "No data");
        view.SetTrendPlaylist("11");
        EXPECT_TRUE(overview.seasons.empty());
        EXPECT_TRUE(overview.winRate.empty());
        EXPECT_TRUE(overview.zeroBoost.empty());
    }

    TEST(ProInsightsView, SparseTrendsDistinguishOneBaselineFromSeparatedSamples) {
        ProInsightsView view;
        ProEngine::ProTrendsReport report{.locked = false};
        auto& series = report.playlists.emplace_back();
        series.playlistId = 11;
        constexpr int64_t monday = 1764547200;
        series.weekly.push_back({.startsAtUnix = monday, .matches = 20, .metrics = {.winRate = 0.5f}});
        view.SetTrends(report);
        const auto& overview = view.TrendOverview();
        EXPECT_EQ(overview.period, "Weekly baseline · 10 wins in 20 games");
        EXPECT_NE(overview.sample.find("another week"), std::string::npos);
        EXPECT_NE(overview.sample.find("Monday at 00:00 UTC"), std::string::npos);

        series.weekly.push_back({.startsAtUnix = monday + 104 * ProEngine::WeekSeconds, .matches = 9, .metrics = {.winRate = 1.0f}});
        series.seasons = {{.season = 20, .matches = 20, .metrics = {.winRate = 0.5f}},
                          {.season = 23, .matches = 9, .metrics = {.winRate = 1.0f, .zeroBoostShare = 0.0f, .zeroBoostGames = 7}}};
        view.SetTrends(report);
        ASSERT_EQ(overview.weeks.size(), 2u);
        EXPECT_EQ(overview.weeks.back().gap, "103 weeks below the 5-game minimum");
        EXPECT_EQ(overview.weeks.back().tone, 1);
        EXPECT_EQ(overview.winRate, "50% / 100%");
        EXPECT_EQ(overview.zeroBoost, "No data / 0% (7/9)");
        ASSERT_EQ(view.TrendWeeks().size(), 2u);
        EXPECT_TRUE(view.TrendWeeks().front().gap.empty());
        EXPECT_EQ(view.TrendWeeks().front().label, "29 Nov 2027");
        EXPECT_EQ(view.TrendWeeks().back().gap, "103 weeks without a qualifying reading");
        EXPECT_EQ(view.TrendWeeks().back().label, "01 Dec 2025");
    }

    TEST(ProInsightsView, PartyRowsShowBothSamplesAndExpandOnlyTheSelectedReport) {
        ProInsightsView view;
        view.SetMode(Mode::Pro);
        ProEngine::DuoReport report{.locked = false};
        auto& p = report.duos.emplace_back();
        p.teammates = {{"Epic|a|0", "Ace"}};
        p.playlistId = 11;
        p.wins = 8;
        p.losses = 2;
        p.withoutGames = 20;
        p.together.winRate = 0.8f;
        p.without.winRate = 0.65f;
        p.delta.winRate = 0.15f;
        p.together.kickoffPossessionRate = 0.75f;
        p.together.kickoffFirstTouchRate = 0.25f;
        p.togetherSamples.kickoffPossessions = 32;
        p.togetherSamples.firstTouches = 40;
        p.together.kickoffPossessionGames = 8;
        p.together.firstTouchGames = 10;
        p.overtimeWins = 2;
        p.overtimeLosses = 1;
        p.togetherLeads = {.measured = 9, .trailed = 4, .comebacks = 2, .led = 0};
        p.withoutLeads = {.measured = 20, .trailed = 8, .comebacks = 1, .led = 12, .blownLeads = 5};
        p.bestWinStreak = 5;
        p.currentStreak = -2;
        report.duos.push_back({.teammates = {{"Epic|b|0", "Bolt"}}, .playlistId = 11, .wins = 3, .losses = 2});
        view.SetDuo(report, {{11, "Doubles"}});
        ASSERT_EQ(view.Duos().size(), 2u);
        const auto& row = view.Duos().front();
        EXPECT_EQ(row.record, "8-2");
        EXPECT_EQ(row.delta, "+15.0 pp");
        EXPECT_EQ(row.tone, 0);
        EXPECT_EQ(row.togetherRate, "80.0%");
        EXPECT_EQ(row.withoutRate, "65.0%");
        EXPECT_NE(row.summary.find("chance"), std::string::npos);
        EXPECT_NE(row.intervals.find("95% intervals"), std::string::npos);
        EXPECT_NE(row.intervals.find("ranges overlap"), std::string::npos);
        EXPECT_TRUE(row.replayMetrics.empty());
        EXPECT_NE(row.replaySample.find("Save replays"), std::string::npos);
        EXPECT_EQ(row.samples, "10 together, 20 without");
        EXPECT_EQ(row.playlist, "Doubles");
        view.ToggleParty(row.index);
        EXPECT_TRUE(row.expanded);
        EXPECT_FALSE(row.methodOpen);
        view.ToggleParty(row.index, true);
        EXPECT_TRUE(row.methodOpen);
        EXPECT_TRUE(row.expanded);
        EXPECT_FALSE(view.Duos()[1].methodOpen);
        EXPECT_FALSE(view.Duos()[1].expanded);
        EXPECT_TRUE(view.Duos()[1].withoutRate.empty());
        EXPECT_TRUE(view.Duos()[1].delta.empty());
        for (const auto& metric : view.Duos()[1].metrics) {
            EXPECT_TRUE(metric.without.empty());
            EXPECT_TRUE(metric.difference.empty());
        }
        std::map<std::string, std::string> values;
        for (const auto& metric : row.metrics)
            values[metric.label] = metric.together;
        EXPECT_EQ(values["Team possession 3s after kickoff"], "75.0% · 8 games · 32 kickoffs");
        EXPECT_EQ(values["Team first touch at kickoff"], "25.0% · 10 games · 40 kickoffs");
        EXPECT_EQ(values["Overtime record"], "2-1");
        EXPECT_EQ(values["Time on zero boost"], "–");
        EXPECT_EQ(values["Comebacks"], "2 of 4 games trailing");
        EXPECT_EQ(values["Blown leads"], "Never led (9 games)");
        EXPECT_EQ(values["Win streaks"], "Best 5 · Now L2");
        std::map<std::string, std::string> without;
        for (const auto& metric : row.metrics)
            without[metric.label] = metric.without;
        EXPECT_EQ(without["Blown leads"], "5 of 12 games leading");
        for (const auto& metric : view.Duos()[1].metrics)
            if (metric.label == "Comebacks") EXPECT_EQ(metric.together, "–");
        view.ToggleParty(row.index);
        EXPECT_FALSE(row.expanded);
        EXPECT_FALSE(row.methodOpen);
    }

    TEST(ProInsightsView, PartyDifferencesNeverPutSignsOnDisplayedZeroes) {
        ProInsightsView view;
        ProEngine::DuoReport report{.locked = false};
        auto& party = report.duos.emplace_back();
        party.wins = party.losses = 5;
        party.withoutGames = 12;
        party.together.winRate = party.without.winRate = 0.5f;
        party.together.mmrChange = party.without.mmrChange = 0.0f;
        party.togetherSamples.changes = 10;
        party.withoutSamples.changes = 12;
        party.delta.winRate = party.delta.mmrChange = 0.0f;
        party.together.goalsFor = party.without.goalsAgainst = 2.004f;
        party.without.goalsFor = party.together.goalsAgainst = 2.0f;
        party.together.possessionShare = 0.4996f;
        party.without.possessionShare = 0.5f;
        party.together.zeroBoostShare = 0.1006f;
        party.without.zeroBoostShare = 0.1f;
        party.delta.goalsFor = 0.004f;
        party.delta.goalsAgainst = -0.004f;
        party.delta.possessionShare = -0.0004f;
        party.delta.zeroBoostShare = 0.0006f;
        party.opponentMmr = 1200.0f;
        party.withoutOpponentMmr = 1200.25f;
        party.adjustedWinRate = party.adjustedWithoutWinRate = 0.5f;
        party.overlapGames = party.adjustedGames = party.adjustedWithoutGames = 10;
        party.togetherPositioning = {.games = 10, .spacingGames = 10, .spacingMeters = 25.01f, .offensiveThirdShare = 0.3f};
        party.withoutPositioning = {.games = 12, .spacingGames = 12, .spacingMeters = 25.02f, .offensiveThirdShare = 0.3f};
        view.SetDuo(report, {});
        const auto& row = view.Duos().front();
        EXPECT_EQ(row.delta, "0.0 pp");
        EXPECT_EQ(row.mmr, "0 MMR (10 games)");
        EXPECT_NE(row.summary.find("same win rate"), std::string::npos);
        std::map<std::string, std::string> differences;
        for (const auto& stat : row.metrics)
            differences[stat.label] = stat.difference;
        for (const auto& stat : row.replayMetrics)
            differences[stat.label] = stat.difference;
        EXPECT_EQ(differences.at("MMR per measured game"), "0.00");
        EXPECT_EQ(differences.at("Opponent MMR"), "0");
        EXPECT_EQ(differences.at("Adjusted win rate"), "0.0 pp");
        EXPECT_EQ(differences.at("Goals scored per game"), "0.00");
        EXPECT_EQ(differences.at("Goals conceded per game"), "0.00");
        EXPECT_EQ(differences.at("Team possession"), "0.0 pp");
        EXPECT_EQ(differences.at("Time on zero boost"), "+0.1 pp");
        EXPECT_EQ(differences.at("Avg. distance to teammates"), "0.0 m");
        EXPECT_EQ(differences.at("Time in offensive third"), "0.0 pp");

        party.withoutGames = 2501;
        party.without.winRate = 1251.0f / party.withoutGames;
        party.delta.winRate = *party.together.winRate - *party.without.winRate;
        view.SetDuo(report, {});
        EXPECT_EQ(view.Duos().front().delta, "0.0 pp");
        EXPECT_NE(view.Duos().front().summary.find("nearly identical"), std::string::npos);
    }

    TEST(ProInsightsView, ReplayStatsHaveTheirOwnSampleAndDoNotReplaceMatchStats) {
        ProInsightsView view;
        ProEngine::DuoReport report{.locked = false};
        auto& party = report.duos.emplace_back();
        party.wins = 38;
        party.losses = 2;
        party.withoutGames = 50;
        party.together.winRate = 0.95f;
        party.without.winRate = 0.2f;
        party.delta.winRate = 0.75f;
        party.adjustedWinRate = 0.9f;
        party.adjustedWithoutWinRate = 0.25f;
        party.adjustedGames = 30;
        party.adjustedWithoutGames = 40;
        party.overlapGames = 22;
        report.unknownLineupWins = 3;
        report.unknownLineupLosses = 1;
        party.togetherPositioning = {.games = 12, .spacingGames = 8, .offensiveThirdShare = 0.4f};
        party.withoutPositioning = {.games = 15, .spacingGames = 14, .offensiveThirdShare = 0.5f};
        view.SetDuo(report, {});
        ASSERT_EQ(view.Duos().size(), 1u);
        const auto& row = view.Duos().front();
        EXPECT_NE(row.intervals.find("ranges are separate"), std::string::npos);
        EXPECT_NE(row.opponentNote.find("opponent ratings"), std::string::npos);
        EXPECT_NE(row.adjustment.find("22 games per side"), std::string::npos);
        EXPECT_NE(view.UnknownLineup().find("3W 1L"), std::string::npos);
        EXPECT_EQ(row.replaySample, "Analyzed replays: 12 together, 15 without.");
        std::map<std::string, std::string> match, replay;
        for (const auto& stat : row.metrics)
            match[stat.label] = stat.together;
        for (const auto& stat : row.replayMetrics)
            replay[stat.label] = stat.together;
        EXPECT_EQ(match.at("Adjusted win rate"), "90.0% (30 games)");
        EXPECT_FALSE(match.contains("Time in offensive third"));
        EXPECT_EQ(replay.at("Time in offensive third"), "40.0%");
        EXPECT_EQ(replay.at("Avg. distance to teammates"), "8 games");
        EXPECT_FALSE(replay.contains("Adjusted win rate"));
    }

    TEST(ProInsightsView, PreviewHasEveryTrendAndSeparatesKickoffOutcomes) {
        ProInsightsView view;
        view.SetMode(Mode::Preview);
        for (const auto* metric : {"win_rate", "zero_boost", "possession", "kickoff_first_touch", "kickoff_possession",
                                   "supersonic", "aerials", "demos_taken", "goals_for"}) {
            view.SetTrendMetric(metric);
            EXPECT_EQ(view.TrendWeeks().size(), 4u) << metric;
        }
        view.SetTrendMetric("kickoff_first_touch");
        ASSERT_FALSE(view.TrendWeeks().empty());
        EXPECT_EQ(view.TrendWeeks().front().value, "56%");
        EXPECT_EQ(view.TrendWeeks().front().games, "19 games · 114 kickoffs");
        view.SetTrendMetric("kickoff_possession");
        ASSERT_FALSE(view.TrendWeeks().empty());
        EXPECT_EQ(view.TrendWeeks().front().value, "51%");
        std::map<std::string, std::string> stats;
        for (const auto& row : view.WrappedStats())
            stats[row.label] = row.value;
        EXPECT_EQ(stats.at("Team first touch at kickoff"), "54% · 297 games · 1798 kickoffs");
        EXPECT_EQ(stats.at("Team possession 3s after kickoff"), "51% · 294 games · 1762 kickoffs");
    }

    TEST(ProInsightsView, EarlyObservationReplacesThePreviousRecapFinding) {
        ProInsightsView view;
        view.SetMode(Mode::Preview);
        view.SetMode(Mode::Pro);
        view.SetCoach({.locked = false, .sessionMatches = 1, .observation = "1W 0L.", .progress = "1/5 games"});
        EXPECT_TRUE(view.CoachFindings().empty());
        EXPECT_EQ(view.TopFinding(), "1W 0L.");
        view.SetCoach({.locked = false});
        EXPECT_TRUE(view.TopFinding().empty());
    }

    TEST(ProInsightsView, BetterThanInterpolatesAndRespectsDirection) {
        const std::array<double, 7> p = {0.05, 0.06, 0.08, 0.10, 0.13, 0.16, 0.20};
        EXPECT_DOUBLE_EQ(ProInsightsView::BetterThan(0.10, p, true), 50.0);
        EXPECT_DOUBLE_EQ(ProInsightsView::BetterThan(0.10, p, false), 50.0);
        EXPECT_NEAR(ProInsightsView::BetterThan(0.115, p, true), 62.5, 1e-9);
        EXPECT_NEAR(ProInsightsView::BetterThan(0.07, p, false), 82.5, 1e-9);
        EXPECT_DOUBLE_EQ(ProInsightsView::BetterThan(0.30, p, true), 97.5);
        EXPECT_DOUBLE_EQ(ProInsightsView::BetterThan(0.01, p, false), 97.5);
    }

    TEST(ProInsightsView, ComparisonShowsHeadlineMetricsUnlessPro) {
        using CompareState = ProComparisonInput::State;
        ProInsightsView view;
        ProComparisonInput in{.state = CompareState::Ready, .playlist = "2v2", .rankGroup = "champion", .optedIn = true};
        in.percentiles["zero_boost_share"] = {0.05, 0.06, 0.08, 0.10, 0.13, 0.16, 0.20};
        in.percentiles["slow_share"] = {0.2, 0.22, 0.25, 0.3, 0.35, 0.4, 0.45};
        in.yours = {{"zero_boost_share", 0.07}, {"slow_share", 0.25}};
        in.samples = {{"zero_boost_share", 10}, {"slow_share", 1}};
        view.SetComparison(in);
        ASSERT_EQ(view.CompareRows().size(), 1u);
        EXPECT_EQ(view.CompareRows()[0].yours, "7%");
        EXPECT_NE(view.CompareRows()[0].standing.find("about 82%"), std::string::npos);
        EXPECT_EQ(view.CompareRows()[0].tone, 1);
        in.pro = true;
        view.SetComparison(in);
        ASSERT_EQ(view.CompareRows().size(), 2u);
        EXPECT_EQ(view.CompareMode(), "ready");
        const auto& early = view.CompareRows()[1];
        EXPECT_EQ(early.sample, "1 game");
        EXPECT_EQ(early.yours, "25%");
        EXPECT_EQ(early.median, "Rank median 30%");
        EXPECT_EQ(early.tone, 0);
        EXPECT_EQ(early.standing, "Provisional");
        EXPECT_TRUE(early.width.empty());
    }

    TEST(ProReplayHabitsView, UsesStatSpecificCoverageAndSeparatesUnknownPositions) {
        ProReplayHabitsView view;
        ProEngine::ReplayHabitsReport report{.locked = false, .matches = 33, .winGames = 10, .lossGames = 9, .decisions = {{"Whiffs", false, {4, 0.0f}, {}}, {"50/50s won", true, {6, 0.5f, 24}, {5, 0.2f, 15}}}, .conceded = {.goals = 6, .games = 2, .lastBack = 2, .lastBackGoals = 4, .atGoal = 2, .atLastTouch = 3}, .totalWins = 13, .totalLosses = 20};
        view.SetReport(report);
        EXPECT_NE(view.Coverage().find("10 of 13 wins"), std::string::npos);
        EXPECT_NE(view.Coverage().find("9 of 20 losses"), std::string::npos);
        ASSERT_EQ(view.Decisions().size(), 2u);
        EXPECT_EQ(view.Decisions()[0].winSample, "4 games");
        EXPECT_EQ(view.Decisions()[0].lossSample, "Not measured");
        EXPECT_EQ(view.Decisions()[1].winSample, "24 contests");
        EXPECT_EQ(view.Decisions()[1].lossSample, "15 contests");
        EXPECT_EQ(view.Decisions()[1].losses, "20%");
        ASSERT_EQ(view.Conceded().size(), 4u);
        EXPECT_EQ(view.Conceded()[0].value, "2 of 4 · 50% · 2 unknown");
        EXPECT_EQ(view.Conceded()[2].value, "Unknown");
        EXPECT_EQ(view.Conceded()[3].value, "Unknown");
        EXPECT_NE(view.GoalTiming().find("last touch: 3"), std::string::npos);
        EXPECT_NE(view.GoalTiming().find("At goal: 2"), std::string::npos);
        EXPECT_NE(view.GoalTiming().find("Timing unknown: 1"), std::string::npos);
    }

    TEST(ProReplayHabitsView, MixedClusterKeepsEachClockAndOpensOnlyLocalReplays) {
        ProReplayHabitsView view;
        ProEngine::ReplayHabitsReport report{.locked = false, .matches = 2, .lossGames = 2, .conceded = {.goals = 3, .games = 2, .aheadOfBall = 1, .atGoal = 1, .atLastTouch = 1}, .moments = {{.matchGuid = "other"}}, .totalLosses = 2};
        report.conceded.spots = {
            {.x = -900, .y = -4300, .atGoal = false, .matchGuid = "local", .at = ReplayClock{113, 72}},
            {.x = -900, .y = -4300, .aheadOfBall = true, .atGoal = true, .at = ReplayClock{911, 12, true}},
            {.x = -900, .y = -4300}};
        view.SetReport(report);
        ASSERT_EQ(view.Clusters().size(), 1u);
        const auto& zone = view.Clusters().front();
        EXPECT_EQ(zone.ahead, 1);
        ASSERT_EQ(zone.plays.size(), 3u);
        EXPECT_EQ(zone.plays[0].index, -1);
        EXPECT_NE(zone.plays[0].position.find("Timing unknown"), std::string::npos);
        EXPECT_EQ(zone.plays[1].clock, "+0:12");
        EXPECT_EQ(zone.plays[1].index, -1);
        EXPECT_EQ(zone.plays[2].clock, "1:12");
        const int index = zone.plays[2].index;
        ASSERT_NE(view.Moment(index), nullptr);
        EXPECT_EQ(view.Moment(index)->matchGuid, "local");
        EXPECT_EQ(view.Moment(index)->at.frame, 113);
        ASSERT_TRUE(view.SelectCluster(0));
        EXPECT_EQ(view.SelectedCluster(), 0);
        view.SetReport({});
        EXPECT_EQ(view.SelectedCluster(), -1);
        EXPECT_EQ(view.Moment(index), nullptr);
        EXPECT_FALSE(view.SelectCluster(0));
    }

    TEST(ProFieldMapsView, PartialTotalsNeverImplyAllPickupsWereMapped) {
        ProFieldMapsView view;
        ProEngine::FieldMapsReport report{.locked = false};
        report.wins = {.matches = 2, .padGames = 2, .mappedPickups = 21, .inferredPickups = 4, .unmappedPickups = 2, .padGamesWithTotals = 2};
        report.losses = report.wins;
        report.losses.padGamesWithTotals = 1;
        view.SetReport(report);
        ASSERT_EQ(view.Columns().size(), 2u);
        EXPECT_NE(view.Columns()[0].padSample.find("23 pickups, 21 mapped"), std::string::npos);
        EXPECT_NE(view.Columns()[0].padSample.find("4 inferred"), std::string::npos);
        EXPECT_NE(view.Columns()[1].padSample.find("Totals incomplete"), std::string::npos);
        EXPECT_EQ(view.Columns()[1].padSample.find("23 pickups"), std::string::npos);
    }

    TEST(ProReplayHabitsView, EmptyPageNamesTheStepThatIsMissing) {
        ProReplayHabitsView view;
        const auto note = [&](ProReplayHabitsView::Setup setup) {
            view.SetSetup(std::move(setup));
            return view.EmptyNote();
        };
        EXPECT_NE(note({{}, false, true, "Backspace"}).find("Turn on Analyze saved replays"), std::string::npos);
        EXPECT_NE(note({{.waiting = true}, true, true, "Backspace"}).find("still reading"), std::string::npos);
        EXPECT_NE(note({{.saved = true}, true, true, "Backspace"}).find("couldn't read"), std::string::npos);
        EXPECT_NE(note({{}, true, false, "Backspace"}).find("Turn on Auto-save"), std::string::npos);
        EXPECT_NE(note({{}, true, true, ""}).find("Set your save-replay key"), std::string::npos);
        EXPECT_NE(note({{}, true, true, "Backspace"}).find("presses Backspace"), std::string::npos);
        EXPECT_FALSE(view.SetSetup({{}, true, true, "Backspace"}));
    }

    TEST(ProInsightsView, RankEstimatesNeedMeasuredGamesNotKickoffOrRankGroupCounts) {
        ProInsightsView view;
        ProComparisonInput in{.state = ProComparisonInput::State::Ready, .matches = 4200};
        const char* rate = "kickoff_possession_won_rate";
        in.percentiles[rate] = {0.25, 0.3, 0.4, 0.5, 0.6, 0.7, 0.75};
        in.yours[rate] = 0.8;
        in.samples[rate] = 30;
        view.SetComparison(in);
        ASSERT_EQ(view.CompareRows().size(), 1u);
        EXPECT_EQ(view.CompareRows().front().standing, "Provisional");
        in.samples["kickoff_possession_won"] = ProEngine::PartyResult::MinComparisonGames - 1;
        view.SetComparison(in);
        EXPECT_EQ(view.CompareRows().front().sample, "30 kickoffs · 9 games");
        EXPECT_EQ(view.CompareRows().front().tone, 0);
        EXPECT_TRUE(view.CompareRows().front().width.empty());
        ++in.samples["kickoff_possession_won"];
        view.SetComparison(in);
        EXPECT_EQ(view.CompareRows().front().tone, 1);
        EXPECT_FALSE(view.CompareRows().front().width.empty());
        EXPECT_TRUE(view.CompareRows().front().median.empty());
    }

    TEST(ProInsightsView, ComparisonPromptsOnlyWhenItCanHelp) {
        using CompareState = ProComparisonInput::State;
        ProInsightsView view;
        view.SetComparison({.state = CompareState::NeedsSharing, .playlist = "2v2", .rankGroup = "gold"});
        EXPECT_EQ(view.CompareMode(), "hidden");
        view.SetComparison({.state = CompareState::NeedsSharing, .playlist = "2v2", .rankGroup = "gold", .offerEnabled = true});
        EXPECT_EQ(view.CompareMode(), "share");
        view.SetComparison({.state = CompareState::NeedsSharing, .playlist = "2v2", .rankGroup = "gold", .optedIn = true});
        EXPECT_EQ(view.CompareMode(), "message");
        view.SetComparison({.state = CompareState::Collecting, .playlist = "2v2", .rankGroup = "gold"});
        EXPECT_EQ(view.CompareMode(), "message");
        view.SetComparison({.state = CompareState::Error});
        EXPECT_EQ(view.CompareMode(), "hidden");
    }

    TEST(ProInsightsView, ChallengeFailureIdentifiesTheAttemptedMetricAndPlaylist) {
        ProEngine::ChallengePlan plan{.label = "Time on zero boost", .unavailableReason = "You have 0 of 20 measured games in the last 30 days.", .needsMoreMeasurements = true};
        const auto boost = ProInsightsView::ChallengeUnavailable(plan, "zero_boost", 11);
        EXPECT_TRUE(boost.starts_with("Time on zero boost · Doubles: You have 0 of 20 measured games"));
        EXPECT_NE(boost.find("60 seconds of recorded car data"), std::string::npos);
        plan.label = "Team possession";
        const auto possession = ProInsightsView::ChallengeUnavailable(plan, "possession", 2);
        EXPECT_TRUE(possession.starts_with("Team possession · Casual Doubles: You have 0 of 20 measured games"));
        EXPECT_NE(possession.find("recorded team possession"), std::string::npos);
        plan.needsMoreMeasurements = false;
        plan.unavailableReason = "The challenge couldn't be saved.";
        EXPECT_EQ(ProInsightsView::ChallengeUnavailable(plan, "possession", 2),
                  "Team possession · Casual Doubles: The challenge couldn't be saved.");
    }

    TEST(ProInsightsView, ChallengeNoteOnlyAfterNewGames) {
        if (!ProEngine::Available()) GTEST_SKIP() << "Built without the Pro engine.";
        ProChallengeState state{.challenge = {.id = 3, .metric = "zero_boost", .target = 8, .baseline = 11, .games = 5}};
        state.progress = {.played = 3, .met = 2, .remaining = 2, .average = 9.4f};
        EXPECT_EQ(ProInsightsView::ChallengeNote(state), "");
        state.recorded = 1;
        EXPECT_EQ(ProInsightsView::ChallengeNote(state), "Challenge: 3 of 5 games, averaging 9% (target 8% or less).");
        state.progress = {.played = 5, .met = 4, .average = 7.2f, .status = ProProgress::ChallengeStatus::Completed};
        EXPECT_EQ(ProInsightsView::ChallengeNote(state), "Challenge completed: you averaged 7% over 5 games (target 8% or less).");
        state.progress.status = ProProgress::ChallengeStatus::Failed;
        EXPECT_NE(ProInsightsView::ChallengeNote(state).find("Challenge missed"), std::string::npos);
    }

    TEST(ProInsightsView, PartialTrendAndSeasonStatsShowTheMeasurementsThatCounted) {
        ProInsightsView view;
        ProEngine::ProTrendsReport trends{.locked = false};
        auto& playlist = trends.playlists.emplace_back();
        playlist.playlistId = 11;
        playlist.weekly.push_back({.matches = 19, .metrics = {.zeroBoostShare = 0.10f, .zeroBoostGames = 2}});
        view.SetTrends(trends);
        view.SetTrendMetric("zero_boost");
        ASSERT_EQ(view.TrendWeeks().size(), 1u);
        EXPECT_EQ(view.TrendWeeks().front().games, "2 of 19 games");

        ProEngine::WrappedFull season{.locked = false};
        season.metrics.oneGoalGames = 2;
        season.metrics.overtimeGames = 4;
        season.metrics.overtimeWinRate = 0.75f;
        view.SetWrapped(season, {});
        std::map<std::string, std::string> stats;
        for (const auto& row : view.WrappedStats())
            stats[row.label] = row.value;
        EXPECT_EQ(stats.at("One-goal wins outside OT"), "2 of 3 needed");
        EXPECT_EQ(stats.at("Overtimes won"), "75% · 4 games");
        EXPECT_FALSE(stats.contains("Goals / assists / saves"));

        season.fastestGoalKph = 100.0f;
        season.fastestGoalMatchId = 59;
        view.SetMode(Mode::Pro);
        const auto fastest = [&] {
            const auto& rows = view.WrappedStats();
            const auto row = std::ranges::find(rows, "Highest goal speed", [](const auto& r) { return std::string(r.label); });
            return row == rows.end() ? std::string() : std::string(row->value);
        };
        view.SetWrapped(season, {});
        EXPECT_EQ(fastest(), "100 km/h");
        EXPECT_EQ(view.WrappedSpeedMatchId(), 59);
        view.SetImperialUnits(true);
        EXPECT_EQ(fastest(), "62 mph");
        view.SetMode(Mode::Preview);
        EXPECT_EQ(view.WrappedSpeedMatchId(), 0);
    }

    TEST(ProInsightsView, TiedRankCutoffsDoNotImplyAnExactStanding) {
        ProInsightsView view;
        ProComparisonInput in{.state = ProComparisonInput::State::Ready, .playlist = "2v2", .rankGroup = "gold"};
        in.percentiles["kickoff_possession_won_rate"] = {0, 0, 0.25, 0.5, 0.5, 0.75, 1};
        in.yours["kickoff_possession_won_rate"] = 0.5;
        in.samples["kickoff_possession_won_rate"] = 24;
        in.samples["kickoff_possession_won"] = 12;
        view.SetComparison(in);
        ASSERT_EQ(view.CompareRows().size(), 1u);
        const auto& row = view.CompareRows().front();
        EXPECT_EQ(row.sample, "24 kickoffs · 12 games");
        EXPECT_TRUE(row.width.empty());
        EXPECT_EQ(row.standing, "At the median");
        EXPECT_EQ(row.tone, 0);
        in.yours.clear();
        view.SetComparison(in);
        EXPECT_EQ(view.CompareMode(), "message");
        EXPECT_TRUE(view.CompareRows().empty());
    }

    TEST(ProInsightsView, ChallengeShowsNextMeasurementAndDistinguishesHitsFromTheAverage) {
        if (!ProEngine::Available()) GTEST_SKIP() << "Built without the Pro engine.";
        ProInsightsView view;
        ProChallengeState state{.challenge = {.id = 7, .playlistId = 11, .metric = "zero_boost", .target = 8, .baseline = 11, .baselineMatches = 25, .games = 5}};
        for (int i = 0; i < 4; ++i)
            state.matches.push_back({.challengeId = 7, .matchId = i + 1, .value = 8, .met = true});
        state.progress = ProEngine::EvaluateChallenge(state.challenge, state.matches);
        view.SetChallenges(state, {}, {{11, "Doubles"}}, "");
        EXPECT_NE(view.ActiveChallenge().progress.find("1 more game in Doubles"), std::string::npos);
        EXPECT_NE(view.ActiveChallenge().progress.find("60 seconds"), std::string::npos);
        EXPECT_NE(view.ActiveChallenge().detail.find("25 measured games"), std::string::npos);

        state.matches.push_back({.challengeId = 7, .matchId = 5, .value = 9});
        state.progress = ProEngine::EvaluateChallenge(state.challenge, state.matches);
        view.SetChallenges(std::nullopt, {state}, {{11, "Doubles"}}, "");
        ASSERT_EQ(view.PastChallengeRows().size(), 1u);
        const auto& row = view.PastChallengeRows().front();
        EXPECT_EQ(row.status, "Missed");
        EXPECT_NE(row.detail.find("just above 8%"), std::string::npos);
        EXPECT_NE(row.detail.find("4 of 5 games on target"), std::string::npos);
        EXPECT_NE(row.measurements.find("9.0%"), std::string::npos);
    }

    TEST(ProInsightsView, CoachPlaylistMustBeOffered) {
        ProInsightsView view;
        view.SetCoachPlaylists({{"11", "Doubles"}, {"13", "Standard"}}, "13");
        EXPECT_EQ(view.SelectedCoachPlaylist(), 13);
        EXPECT_FALSE(view.SelectCoachPlaylist("10"));
        EXPECT_TRUE(view.SelectCoachPlaylist("11"));
        view.SetCoachPlaylists({{"10", "Duel"}}, "11");
        EXPECT_EQ(view.SelectedCoachPlaylist(), 10);
        view.SetCoachPlaylists({}, "11");
        EXPECT_EQ(view.SelectedCoachPlaylist(), -1);
    }
}
