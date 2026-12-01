#include <gtest/gtest.h>
#include "core/state/store/HistoryStore.hpp"
#include "core/state/store/InsightsStore.hpp"

TEST(HistoryLifetimeRequestsTest, OnlyCurrentAccountAndPlaylistCanPublish) {
    stores::HistoryStore history;
    const auto a = history.RequestLifetimeMmr("Steam|A", "2v2");
    history.PublishLifetimeMmr(a, {1}, {1000.0f});
    EXPECT_EQ(history.RequestLifetimeMmr("Steam|A", "2v2"), a);
    const auto b = history.RequestLifetimeMmr("Steam|B", "1v1");
    EXPECT_NE(a, b);
    EXPECT_TRUE(history.GetSnapshot()->lifetimeMmrY.empty());
    const auto version = history.GetSnapshot()->version;
    history.PublishLifetimeMmr(a, {2}, {1100.0f});
    EXPECT_EQ(history.GetSnapshot()->version, version);
    EXPECT_FALSE(history.LifetimeMmrRefreshRequest("Steam|A", "2v2"));
    history.PublishLifetimeMmr(b, {3}, {1200.0f});
    EXPECT_EQ(history.GetSnapshot()->lifetimeMmrY, std::vector<float>{1200.0f});

    const auto aAgain = history.RequestLifetimeMmr("Steam|A", "2v2");
    EXPECT_NE(aAgain, a);
    history.PublishLifetimeMmr(a, {4}, {1300.0f});
    history.PublishLifetimeMmr(b, {5}, {1400.0f});
    EXPECT_TRUE(history.GetSnapshot()->lifetimeMmrY.empty());
    history.PublishLifetimeMmr(aAgain, {6}, {1500.0f});
    EXPECT_EQ(history.GetSnapshot()->lifetimeMmrY, std::vector<float>{1500.0f});
}

TEST(HistoryLifetimeRequestsTest, CacheResetInvalidatesOutstandingResult) {
    stores::HistoryStore history;
    const auto original = history.RequestLifetimeMmr("Steam|A", "2v2");
    history.Mutate([](auto& data) { data.InvalidateLifetimeMmr(); });
    history.PublishLifetimeMmr(original, {1}, {1000.0f});
    EXPECT_TRUE(history.GetSnapshot()->lifetimeMmrY.empty());
    const auto fresh = history.RequestLifetimeMmr("Steam|A", "2v2");
    EXPECT_NE(original, fresh);
    history.PublishLifetimeMmr(fresh, {2}, {1200.0f});
    EXPECT_EQ(history.GetSnapshot()->lifetimeMmrY, std::vector<float>{1200.0f});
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
