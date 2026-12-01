#include <gtest/gtest.h>
#include "core/state/store/HistoryStore.hpp"
#include "core/state/store/InsightsStore.hpp"
#include "core/state/SessionState.hpp"

TEST(HistoryLifetimeRequestsTest, OnlyCurrentAccountAndPlaylistCanPublish) {
    stores::HistoryStore history;
    const auto a = history.RequestLifetimeMmr("Steam|A", "2v2");
    history.PublishLifetimeMmr(a, {1}, {1000.0f});
    EXPECT_EQ(history.RequestLifetimeMmr("Steam|A", "2v2"), a);
    const auto b = history.RequestLifetimeMmr("Steam|B", "1v1");
    EXPECT_NE(a, b);
    EXPECT_TRUE(history.GetSnapshot()->lifetimeMmr->ratings.empty());
    const auto version = history.GetSnapshot()->version;
    history.PublishLifetimeMmr(a, {2}, {1100.0f});
    EXPECT_EQ(history.GetSnapshot()->version, version);
    EXPECT_FALSE(history.LifetimeMmrRefreshRequest("Steam|A", "2v2"));
    history.PublishLifetimeMmr(b, {3}, {1200.0f});
    EXPECT_EQ(history.GetSnapshot()->lifetimeMmr->ratings, std::vector<float>{1200.0f});

    const auto aAgain = history.RequestLifetimeMmr("Steam|A", "2v2");
    EXPECT_NE(aAgain, a);
    history.PublishLifetimeMmr(a, {4}, {1300.0f});
    history.PublishLifetimeMmr(b, {5}, {1400.0f});
    EXPECT_TRUE(history.GetSnapshot()->lifetimeMmr->ratings.empty());
    history.PublishLifetimeMmr(aAgain, {6}, {1500.0f});
    EXPECT_EQ(history.GetSnapshot()->lifetimeMmr->ratings, std::vector<float>{1500.0f});
}

TEST(HistoryLifetimeRequestsTest, CacheResetInvalidatesOutstandingResult) {
    stores::HistoryStore history;
    const auto original = history.RequestLifetimeMmr("Steam|A", "2v2");
    history.Mutate([](auto& data) { data.InvalidateLifetimeMmr(); });
    history.PublishLifetimeMmr(original, {1}, {1000.0f});
    EXPECT_TRUE(history.GetSnapshot()->lifetimeMmr->ratings.empty());
    const auto fresh = history.RequestLifetimeMmr("Steam|A", "2v2");
    EXPECT_NE(original, fresh);
    history.PublishLifetimeMmr(fresh, {2}, {1200.0f});
    EXPECT_EQ(history.GetSnapshot()->lifetimeMmr->ratings, std::vector<float>{1200.0f});
}

TEST(InsightsRequestsTest, AccountReselectionRejectsEarlierResults) {
    stores::InsightsStore insights;
    const auto a = insights.RequestInsights("Steam|A");
    const auto b = insights.RequestInsights("Steam|B");
    const auto aAgain = insights.RequestInsights("Steam|A");
    EXPECT_NE(a, aAgain);
    EXPECT_EQ(insights.RequestInsights("Steam|A"), aAgain);
    insights.PublishInsights(a, "Steam|A", {}, {}, {}, {}, {});
    insights.PublishInsights(b, "Steam|B", {}, {}, {}, {}, {});
    EXPECT_FALSE(insights.GetSnapshot()->loaded);
    insights.PublishInsights(aAgain, "Steam|A", {}, {}, {}, {}, {});
    ASSERT_TRUE(insights.GetSnapshot()->loaded);
    EXPECT_EQ(insights.GetSnapshot()->primaryId, "Steam|A");
    const auto version = insights.GetSnapshot()->version;
    insights.RequestInsights("Steam|B");
    insights.UpdateSessions("Steam|A", {});
    insights.PublishInsights(aAgain, "Steam|A", {}, {}, {}, {}, {});
    EXPECT_EQ(insights.GetSnapshot()->version, version);
}

TEST(HistoryRecentRequestsTest, AccountAndLimitReselectionRejectsStaleHistory) {
    stores::HistoryStore history;
    SessionMatchSummary pending;
    pending.account = "Steam|A";
    pending.matchGuid = "pending-a";
    history.AddPendingRecentMatch(pending);
    const auto a = history.RequestRecentMatches("Steam|A", 20);
    const auto b = history.RequestRecentMatches("Steam|B", 20);
    const auto aAgain = history.RequestRecentMatches("Steam|A", 10);
    EXPECT_NE(a, aAgain);
    EXPECT_FALSE(history.RecentMatchesRefreshRequest("Steam|B", 20));
    EXPECT_FALSE(history.RecentMatchesRefreshRequest("Steam|A", 20));
    history.PublishRecentMatches(a, {pending});
    history.PublishRecentMatches(b, {});
    EXPECT_FALSE(history.GetSnapshot()->recentSavedMatchesLoaded);
    EXPECT_EQ(history.GetSnapshot()->pendingRecentMatches.size(), 1u);
    history.PublishRecentMatches(aAgain, {pending});
    ASSERT_TRUE(history.GetSnapshot()->recentSavedMatchesLoaded);
    EXPECT_EQ(history.GetSnapshot()->pendingRecentMatches.size(), 0u);
    EXPECT_EQ(history.GetSnapshot()->recentSavedMatches.size(), 1u);
    history.Mutate([](auto& data) { data.InvalidateRecentMatches(); });
    history.PublishRecentMatches(aAgain, {pending});
    EXPECT_TRUE(history.GetSnapshot()->recentSavedMatches.empty());
}

TEST(AccountStatsRequestsTest, OldAccountAndInvalidatedResultsCannotPublish) {
    UIState ui;
    const auto a = ui.RequestDbStats("Steam|A");
    CachedDbStats stats;
    stats.currentWins = 5;
    stats.detailedStatsMatchCount = 12;
    ui.PublishDbStats(a, stats);
    EXPECT_EQ(ui.cachedDbStats.currentWins, 5);
    const auto b = ui.RequestDbStats("Steam|B");
    EXPECT_EQ(ui.cachedDbStats.currentWins, 0);
    EXPECT_EQ(ui.cachedDbStats.detailedStatsMatchCount, 12);
    EXPECT_FALSE(ui.DbStatsRefreshRequest("Steam|A"));
    const auto version = ui.dbStatsVersion.load();
    ui.PublishDbStats(a, stats);
    EXPECT_EQ(ui.dbStatsVersion.load(), version);
    EXPECT_TRUE(ui.dbStatsDirty.load());
    const auto aAgain = ui.RequestDbStats("Steam|A");
    EXPECT_NE(a, aAgain);
    ui.PublishDbStats(b, stats);
    EXPECT_EQ(ui.cachedDbStats.currentWins, 0);
    ui.PublishDbStats(aAgain, stats);
    EXPECT_EQ(ui.cachedDbStats.currentWins, 5);
    EXPECT_FALSE(ui.dbStatsDirty.load());
    ui.InvalidateDbStats();
    ui.PublishDbStats(aAgain, stats);
    EXPECT_EQ(ui.cachedDbStats.currentWins, 0);
    EXPECT_TRUE(ui.dbStatsDirty.load());
}

TEST(HistoryRecentRequestsTest, FirstLiveAccountCanReplaceStartupSelection) {
    stores::HistoryStore history;
    const auto startup = history.RequestRecentMatches("", 20);
    const auto live = history.RecentMatchesRefreshRequest("Steam|A", 20, true);
    ASSERT_TRUE(live);
    EXPECT_NE(*live, startup);
    history.PublishRecentMatches(startup, {});
    EXPECT_FALSE(history.GetSnapshot()->recentSavedMatchesLoaded);
    SessionMatchSummary match;
    match.matchGuid = "live-match";
    history.PublishRecentMatches(*live, {match});
    EXPECT_EQ(history.GetSnapshot()->recentSavedMatches.size(), 1u);
    EXPECT_FALSE(history.RecentMatchesRefreshRequest("Steam|B", 20));
}

TEST(HistoryLifetimeRequestsTest, ImmutableSeriesIsSharedAcrossUnrelatedPublications) {
    stores::HistoryStore history;
    const auto request = history.RequestLifetimeMmr("Steam|A", "2v2");
    history.PublishLifetimeMmr(request, {1, 2}, {1200.0f, 1210.0f});
    const auto before = history.GetSnapshot();
    history.SetShowLifetimeGraph(true);
    history.Mutate([](auto& data) { data.playlists["2v2"].samples.push_back(1230.0f); });
    const auto after = history.GetSnapshot();
    EXPECT_EQ(before->lifetimeMmr, after->lifetimeMmr);
    EXPECT_GT(after->version, before->version);
    history.PublishLifetimeMmr(request, {3}, {1220.0f});
    EXPECT_NE(history.GetSnapshot()->lifetimeMmr, before->lifetimeMmr);
    EXPECT_EQ(before->lifetimeMmr->ratings, (std::vector<float>{1200.0f, 1210.0f}));
    history.RequestLifetimeMmr("Steam|B", "1v1");
    EXPECT_TRUE(history.GetSnapshot()->lifetimeMmr->ratings.empty());
    EXPECT_EQ(after->lifetimeMmr->timestamps, (std::vector<int64_t>{1, 2}));
}

TEST(HistoryLifetimeRequestsTest, ViewingAnotherAccountRejectsLiveAccountRefresh) {
    stores::HistoryStore history;
    const auto live = history.RequestLifetimeMmr("Steam|A", "2v2");
    history.SetGraphAccount("Steam|B", true);
    EXPECT_TRUE(history.GetSnapshot()->showLifetimeGraph);
    EXPECT_EQ(history.GetSnapshot()->graphAccount, "Steam|B");
    EXPECT_FALSE(history.LifetimeMmrRefreshRequest("Steam|A", "2v2"));
    history.PublishLifetimeMmr(live, {1}, {1000.0f});
    EXPECT_TRUE(history.GetSnapshot()->lifetimeMmr->ratings.empty());
    const auto viewed = history.RequestLifetimeMmr("Steam|B", "2v2");
    history.PublishLifetimeMmr(viewed, {2}, {1300.0f});
    EXPECT_EQ(history.GetSnapshot()->lifetimeMmr->ratings, std::vector<float>{1300.0f});
    history.SetGraphAccount("");
    EXPECT_TRUE(history.GetSnapshot()->lifetimeMmr->ratings.empty());
    EXPECT_TRUE(history.LifetimeMmrRefreshRequest("Steam|A", "2v2"));
}
