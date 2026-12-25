#include "RmlUiControllerStateFixture.hpp"

#include "ui/rml/views/PlayerProfileView.hpp"
#include "ui/rml/widgets/RankHistoryChart.hpp"

namespace {
    constexpr const char* kPlayer = "Steam|76561198000000007";
    constexpr int64_t kNow = 1713000000;
    constexpr int64_t kDay = 86400;

    TrackedAccounts::RankObservation At(int mmr, int64_t when, std::string playlist = "2v2") {
        return {kPlayer, std::move(playlist), mmr, {}, {}, "OmniStats history", when};
    }

    AccountManagerService::PlayerHistory History(std::vector<TrackedAccounts::RankObservation> doubles) {
        AccountManagerService::PlayerHistory history{kPlayer, AccountManagerService::PlayerHistory::State::Ready, {}};
        if (!doubles.empty()) history.playlists["2v2"] = std::move(doubles);
        return history;
    }

    PlayerProfileView Opened(std::string playlist = "2v2") {
        PlayerProfileView view;
        PlayerProfileRequest request;
        request.primaryId = kPlayer;
        request.name = "Zylo";
        request.playlist = std::move(playlist);
        view.Open(std::move(request));
        return view;
    }

    size_t CountLines(const RankChartView& chart, std::string_view style) {
        return std::count_if(chart.lines.begin(), chart.lines.end(), [&](const auto& line) { return line.css_class == style; });
    }
}

TEST(RankHistoryChart, FadesTimeWithoutReadingsAndReportsEveryAccountInTheHoverDetails) {
    const std::vector<TrackedAccounts::RankObservation> first = {At(1000, kNow - 40 * kDay), At(1020, kNow - 39 * kDay), At(1020, kNow - 38 * kDay), At(990, kNow - 3600)};
    const std::vector<TrackedAccounts::RankObservation> second = {At(1100, kNow - 39 * kDay)};
    const std::vector<RankChartSeries> series = {{"Main", "#111111", first}, {"Alt", "#222222", second}};
    const auto chart = BuildRankChart(series, "2v2", kNow, 250.0f, false);
    ASSERT_TRUE(chart.has_points);
    EXPECT_FALSE(chart.bands.empty());
    EXPECT_EQ(chart.ends.size(), 2u);
    EXPECT_EQ(CountLines(chart, "graph-polyline held"), 2u); // 38 days for Main, 39 for Alt

    ASSERT_EQ(chart.columns.size(), 3u); // the repeated 1020 is not a change
    EXPECT_EQ(chart.columns[0].rows.size(), 1u);
    ASSERT_EQ(chart.columns[1].rows.size(), 2u);
    EXPECT_EQ(chart.columns[1].rows[0].change, "+20");
    EXPECT_EQ(chart.columns[2].rows[0].change, "-30");
    EXPECT_EQ(chart.columns[2].rows[1].mmr, "1100");
    EXPECT_EQ(chart.columns[2].rows[1].change, "");
}

TEST(RankHistoryChart, HandlesNoReadingsOneReadingAndVeryLongHistories) {
    const auto build = [](const std::vector<TrackedAccounts::RankObservation>& readings) {
        const RankChartSeries series{"Main", "#111111", readings};
        return BuildRankChart(std::span(&series, 1), "2v2", kNow, 250.0f, false);
    };
    EXPECT_FALSE(build({}).has_points);

    const auto single = build({At(1000, kNow)});
    EXPECT_TRUE(single.has_points);
    EXPECT_EQ(single.columns.size(), 1u);

    std::vector<TrackedAccounts::RankObservation> many;
    for (int i = 0; i < 480; ++i)
        many.push_back(At(1000 + i % 7, kNow - (480 - i) * 3600));
    const auto dense = build(many);
    EXPECT_LE(dense.columns.size(), 72u);
    EXPECT_EQ(dense.columns.back().rows[0].mmr, std::to_string(many.back().mmr));
}

TEST(PlayerProfileView, AddsTheLiveRatingAndStartsEachPeriodFromTheRatingHeldAtThatTime) {
    auto view = Opened();
    view.SetHistory(History({At(1000, kNow - 20 * kDay), At(1040, kNow - 10 * kDay), At(1030, kNow - 2 * kDay)}), kNow);
    view.SetRatings({{"2v2", {1050, "Champion I Div I"}}, {"1v1", {800, {}}}}, kNow);
    ASSERT_EQ(view.Cards().size(), 2u);
    EXPECT_EQ(view.SelectedPlaylist(), "2v2");
    ASSERT_EQ(view.Changes().size(), 4u);
    EXPECT_EQ(view.Changes()[0].mmr, "1050");
    EXPECT_EQ(view.Changes()[0].change, "+20");
    EXPECT_EQ(view.Changes()[3].change, "First");

    view.SelectWindow("week");
    ASSERT_FALSE(view.Chart().columns.empty());
    EXPECT_EQ(view.Chart().columns.front().rows[0].mmr, "1040");

    view.SelectPlaylist("1v1");
    EXPECT_EQ(view.SelectedPlaylist(), "1v1");
    view.SelectPlaylist("3v3"); // nothing to show there
    EXPECT_EQ(view.SelectedPlaylist(), "1v1");
}

TEST(PlayerProfileView, ExplainsWhyThereIsNoHistory) {
    using State = AccountManagerService::PlayerHistory::State;
    auto view = Opened();
    EXPECT_EQ(view.Note(), "Loading rank history...");
    view.SetHistory(History({}), kNow);
    EXPECT_FALSE(view.Chart().has_points);
    EXPECT_NE(view.Note().find("No rank history yet"), std::string::npos);
    view.SetHistory(History({At(1000, kNow)}), kNow);
    EXPECT_NE(view.Note().find("Only one rank saved"), std::string::npos);
    view.SetHistory({kPlayer, State::Unavailable, {}}, kNow);
    EXPECT_NE(view.Note().find("Sign in to OmniStats"), std::string::npos);
    view.SetHistory({kPlayer, State::Failed, {}}, kNow);
    EXPECT_NE(view.Note().find("Couldn't load"), std::string::npos);
}
