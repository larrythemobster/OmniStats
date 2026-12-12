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
    }

    TEST(ProInsightsView, PreviewShowsSamplesAndHiddenClearsThem) {
        ProInsightsView view;
        EXPECT_TRUE(view.SetMode(Mode::Preview));
        EXPECT_FALSE(view.SetMode(Mode::Preview));
        EXPECT_FALSE(view.CoachFindings().empty());
        EXPECT_FALSE(view.TopFinding().empty());
        EXPECT_FALSE(view.TrendWeeks().empty());
        EXPECT_FALSE(view.Duos().empty());
        EXPECT_FALSE(view.WrappedStats().empty());
        EXPECT_TRUE(view.SetMode(Mode::Hidden));
        EXPECT_TRUE(view.CoachFindings().empty());
        EXPECT_TRUE(view.TrendWeeks().empty());
        EXPECT_TRUE(view.Duos().empty());
        EXPECT_TRUE(view.WrappedStats().empty());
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

    TEST(ProInsightsView, PartyRowsShowRecordAndTone) {
        ProInsightsView view;
        view.SetMode(Mode::Pro);
        ProEngine::DuoReport report{.locked = false};
        ProEngine::PartyResult good{.teammates = {{"Epic|a|0", "Ace"}}, .playlistId = 11, .wins = 8, .losses = 2};
        good.together.goalsFor = 3.1f;
        good.together.goalsAgainst = 1.9f;
        good.delta.winRate = 0.15f;
        good.summary = "You win 15 points more often with Ace. Keep queueing together.";
        ProEngine::PartyResult bad{.teammates = {{"Epic|b|0", "Bolt"}, {"Epic|c|0", "Cog"}}, .playlistId = 13, .wins = 3, .losses = 9};
        bad.delta.winRate = -0.3f;
        report.duos.push_back(good);
        report.trios.push_back(bad);
        view.SetDuo(report, {{11, "Doubles"}, {13, "Standard"}});
        ASSERT_EQ(view.Duos().size(), 1u);
        EXPECT_EQ(view.Duos()[0].record, "8-2");
        EXPECT_EQ(view.Duos()[0].delta, "+15 pts");
        EXPECT_EQ(view.Duos()[0].tone, 1);
        EXPECT_EQ(view.Duos()[0].goals, "3.1 / 1.9");
        EXPECT_EQ(view.Duos()[0].playlist, "Doubles");
    }

    TEST(ProInsightsView, CoachSessionsStepWithinBounds) {
        ProInsightsView view;
        view.SetMode(Mode::Pro);
        view.SetCoachSessions({{"30", "Latest"}, {"20", "Older"}, {"10", "Oldest"}}, 0);
        EXPECT_EQ(view.SelectedCoachSession(), 30);
        EXPECT_FALSE(view.StepCoachSession(-1));
        EXPECT_TRUE(view.StepCoachSession(2));
        EXPECT_EQ(view.SelectedCoachSession(), 10);
        EXPECT_FALSE(view.StepCoachSession(1));
        view.SetCoachSessions({}, 5);
        EXPECT_EQ(view.SelectedCoachSession(), 0);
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
