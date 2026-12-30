#include "RmlUiControllerStateFixture.hpp"

#include "ui/rml/views/PlayerProfileView.hpp"
#include "ui/rml/widgets/RankHistoryChart.hpp"

#include <sstream>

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

    std::vector<float> LineX(const RankChartView::Line& line) {
        std::vector<float> xs;
        std::istringstream points(line.points);
        for (std::string point; std::getline(points, point, ';');)
            xs.push_back(std::stof(point));
        return xs;
    }
}

TEST(RankHistoryChart, KeepsElapsedTimeAndBreaksTheLineBetweenDistantReadings) {
    const auto build = [](const std::vector<TrackedAccounts::RankObservation>& readings) {
        const RankChartSeries series{"Main", "#111111", readings};
        return BuildRankChart(std::span(&series, 1), "2v2", kNow, 250.0f, false);
    };
    // Daily readings, two months untracked, daily readings, then ten days untracked.
    std::vector<TrackedAccounts::RankObservation> readings;
    for (int i = 0; i < 6; ++i)
        readings.push_back(At(1000 + i * 9, kNow - (80 - i) * kDay));
    for (int i = 0; i < 6; ++i)
        readings.push_back(At(1100 + i * 9, kNow - (15 - i) * kDay));
    const auto chart = build(readings);
    EXPECT_NE(chart.gap.find("60 days without readings"), std::string::npos);
    ASSERT_EQ(chart.lines.size(), 2u);
    const auto before = LineX(chart.lines[0]);
    const auto after = LineX(chart.lines[1]);
    ASSERT_EQ(before.size(), 6u);
    ASSERT_EQ(after.size(), 6u);
    EXPECT_FLOAT_EQ(before.front(), 0.0f);
    EXPECT_FLOAT_EQ(before.back(), 5.0f / 70.0f);
    EXPECT_FLOAT_EQ(after.front(), 65.0f / 70.0f);
    EXPECT_FLOAT_EQ(after.back(), 1.0f);
    EXPECT_EQ(chart.breaks.size(), 2u);
    EXPECT_TRUE(chart.stale);
    EXPECT_NE(chart.ticks.back().text, "Now");

    const auto steady = build({At(1000, kNow - kDay), At(1001, kNow - 11 * 3600), At(1001, kNow)});
    EXPECT_TRUE(steady.gap.empty());
    ASSERT_EQ(steady.lines.size(), 1u);
    const auto xs = LineX(steady.lines.front());
    ASSERT_EQ(xs.size(), 3u);
    EXPECT_FLOAT_EQ(xs[1], 13.0f / 24.0f);
    EXPECT_FLOAT_EQ(xs.back(), 1.0f);
    EXPECT_FALSE(steady.stale);
}

TEST(RankHistoryChart, ReportsEveryAccountInTheHoverDetails) {
    const std::vector<TrackedAccounts::RankObservation> first = {At(1000, kNow - 40 * kDay), At(1020, kNow - 39 * kDay), At(1020, kNow - 38 * kDay), At(990, kNow - 3600)};
    const std::vector<TrackedAccounts::RankObservation> second = {At(1100, kNow - 39 * kDay)};
    const std::vector<RankChartSeries> series = {{"Main", "#111111", first}, {"Alt", "#222222", second}};
    const auto chart = BuildRankChart(series, "2v2", kNow, 250.0f, false);
    ASSERT_TRUE(chart.has_points);
    EXPECT_FALSE(chart.bands.empty());
    ASSERT_EQ(chart.ends.size(), 2u);
    EXPECT_EQ(chart.ends[0].x, "100%");
    EXPECT_NEAR(std::stof(chart.ends[1].x), 100.0f / (40.0f - 1.0f / 24.0f), 0.001f);
    ASSERT_EQ(chart.lines.size(), 1u); // the singleton account is a dot, never a line
    EXPECT_EQ(chart.lines.front().color, series.front().color);
    EXPECT_LT(LineX(chart.lines.front()).back(), 0.06f);

    ASSERT_EQ(chart.columns.size(), 4u);
    EXPECT_EQ(chart.columns[0].rows.size(), 1u);
    ASSERT_EQ(chart.columns[1].rows.size(), 2u);
    EXPECT_EQ(chart.columns[1].rows[0].change, "+20");
    EXPECT_EQ(chart.columns[2].rows[0].change, "");
    EXPECT_EQ(chart.columns[2].rows[0].dot_class, "rank-chart-dot");
    const auto& latest = chart.columns.back().rows;
    ASSERT_EQ(latest.size(), 2u);
    EXPECT_EQ(latest[0].change, "-30");
    EXPECT_EQ(latest[1].mmr, "1100");
    EXPECT_EQ(latest[1].change, "");
    EXPECT_EQ(latest[1].earlier, "38d earlier");
    EXPECT_EQ(latest[0].dot_class, "rank-chart-dot");
    EXPECT_EQ(latest[1].dot_class, "rank-chart-dot off");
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
    EXPECT_TRUE(single.lines.empty());
    ASSERT_EQ(single.ends.size(), 1u);
    EXPECT_EQ(single.ends[0].x, "100%");

    std::vector<TrackedAccounts::RankObservation> many;
    for (int i = 0; i < 480; ++i)
        many.push_back(At(1000 + i % 7, kNow - (480 - i) * 3600));
    const auto dense = build(many);
    EXPECT_LE(dense.columns.size(), 72u);
    EXPECT_EQ(dense.columns.back().rows[0].mmr, std::to_string(many.back().mmr));
    EXPECT_EQ(dense.columns.back().rows[0].change, "+1");
}

TEST(PlayerProfileView, UsesPriorRatingForChangeWithoutDrawingAnInventedReading) {
    auto view = Opened();
    view.SetHistory(History({At(1000, kNow - 20 * kDay), At(1040, kNow - 10 * kDay), At(1030, kNow - 2 * kDay)}), kNow);
    view.SetRatings({{"2v2", {1050, "Champion I Div I"}}, {"1v1", {800, {}}}}, kNow);
    ASSERT_EQ(view.Cards().size(), 2u);
    EXPECT_EQ(view.SelectedPlaylist(), "2v2");
    ASSERT_EQ(view.Days().size(), 4u);
    EXPECT_EQ(view.Days()[0].date, "Today");
    EXPECT_EQ(view.Days()[0].mmr, "1050");
    EXPECT_EQ(view.Days()[0].change, "+20");
    EXPECT_EQ(view.Days()[3].change, "First");
    EXPECT_EQ(view.Cards()[1].change, "+50");

    view.SelectWindow("week");
    ASSERT_FALSE(view.Chart().columns.empty());
    EXPECT_EQ(view.Chart().columns.front().rows[0].mmr, "1030");
    EXPECT_EQ(view.Cards()[1].change, "+10");

    view.SelectPlaylist("1v1");
    EXPECT_EQ(view.SelectedPlaylist(), "1v1");
    view.SelectPlaylist("3v3"); // nothing to show there
    EXPECT_EQ(view.SelectedPlaylist(), "1v1");
}

TEST(PlayerProfileView, EmptyWindowHasNoFabricatedBaselineAndAllRestoresTheLastReading) {
    auto view = Opened();
    view.SetHistory(History({At(1000, kNow - 40 * kDay), At(1050, kNow - 35 * kDay)}), kNow);
    EXPECT_FALSE(view.Chart().has_points);
    ASSERT_EQ(view.Cards().size(), 1u);
    EXPECT_TRUE(view.Cards().front().points.empty());
    EXPECT_NE(view.Note().find("Choose All"), std::string::npos);
    view.SelectWindow("all");
    EXPECT_TRUE(view.Chart().has_points);
    EXPECT_TRUE(view.Chart().stale);
    ASSERT_EQ(view.Chart().columns.size(), 2u);
    EXPECT_EQ(view.Chart().columns.back().rows.front().mmr, "1050");
}

TEST(PlayerProfileView, HistoryRefreshDoesNotMoveARosterReadingForwardInTime) {
    auto view = Opened();
    view.SetRatings({{"2v2", {1050, {}}}}, kNow);
    const auto original = view.Chart().last_reading;
    view.SetHistory(History({At(1000, kNow - kDay)}), kNow + 11 * 3600);
    EXPECT_EQ(view.Chart().last_reading, original);
    EXPECT_TRUE(view.Chart().stale);
    view.SetHistory(History({At(1085, kNow + 12 * 3600)}), kNow + 12 * 3600);
    ASSERT_EQ(view.Cards().size(), 1u);
    EXPECT_EQ(view.Cards().front().mmr, "1085");
}

TEST(PlayerProfileView, GroupsChangesByDayAndNamesRankMoves) {
    const auto ranked = [](int mmr, int64_t when, const char* rank) {
        auto reading = At(mmr, when);
        reading.rankTier = rank;
        return reading;
    };
    auto view = Opened();
    view.SetHistory(History({ranked(1060, kNow - 9 * kDay, "Diamond III Div IV"),
                             ranked(1070, kNow - 5 * kDay, "Diamond III Div IV"),
                             ranked(1082, kNow - 5 * kDay + 60, "Champion I Div I"),
                             ranked(1090, kNow - 5 * kDay + 120, "Champion I Div I"),
                             ranked(1066, kNow - 2 * kDay, "Diamond III Div IV")}),
                    kNow);
    ASSERT_EQ(view.Days().size(), 3u);
    EXPECT_EQ(view.Days()[0].moved_from, "from Champion I");
    EXPECT_FALSE(view.Days()[0].can_open);
    const auto busy = view.Days()[1];
    EXPECT_EQ(busy.summary, "3 changes");
    EXPECT_EQ(busy.change, "+30");
    EXPECT_EQ(busy.moved_from, "from Diamond III");
    EXPECT_TRUE(busy.rows.empty());
    EXPECT_EQ(view.Days()[2].moved_from, "");

    view.ToggleDay(busy.key);
    ASSERT_EQ(view.Days()[1].rows.size(), 3u);
    EXPECT_EQ(view.Days()[1].rows[0].change, "+8");
    EXPECT_EQ(view.Days()[1].rows[2].change, "+10");
    view.ToggleDay(busy.key);
    EXPECT_TRUE(view.Days()[1].rows.empty());
}

TEST(PlayerProfileView, MarksThePeakAndNewRanksOnTheGraph) {
    auto view = Opened();
    auto reached = At(1090, kNow - 5 * kDay);
    reached.rankTier = "Champion I Div I";
    auto before = At(1060, kNow - 9 * kDay);
    before.rankTier = "Diamond III Div IV";
    view.SetHistory(History({before, reached}), kNow);
    ASSERT_EQ(view.Chart().peaks.size(), 1u);
    EXPECT_EQ(view.Chart().peaks[0].text, "Peak 1090");
    EXPECT_EQ(view.Chart().rank_ups.size(), 1u);
    view.SetHistory(History({At(1200, kNow - 60 * kDay), At(1000, kNow - 10 * kDay), At(1050, kNow - 5 * kDay), At(1020, kNow - kDay)}), kNow);
    view.SelectWindow("week");
    ASSERT_EQ(view.Chart().peaks.size(), 1u);
    EXPECT_EQ(view.Chart().peaks[0].text, "High 1050");
}

TEST(PlayerProfileView, ShowsTheSharedRecordOnlyAfterGamesTogether) {
    auto view = Opened();
    view.SetScout(std::nullopt);
    EXPECT_FALSE(view.ShowsTogether());
    PlayerScoutProfile profile;
    view.SetScout(profile);
    EXPECT_FALSE(view.ShowsTogether());
    profile.record.winsWith = 1;
    view.SetScout(profile);
    EXPECT_TRUE(view.ShowsTogether());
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
