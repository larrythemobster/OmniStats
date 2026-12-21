#include <gtest/gtest.h>

#include "core/game/RankTiers.hpp"
#include "core/state/SessionTypes.hpp"
#include "ui/rml/widgets/RecapGraph.hpp"

#include <algorithm>
#include <array>
#include <cmath>

namespace {
    using Status = HistoryRatingStatus;

    MatchRow Game(int before, int after, std::string_view mode = "casual") {
        MatchRow row;
        row.gamemode = mode;
        row.ranked = mode != "casual";
        row.mmrBefore = before;
        row.mmrAfter = after;
        row.mmrDelta = after - before;
        row.mmrBeforeStatus = row.mmrAfterStatus = row.mmrDeltaStatus = Status::Observed;
        return row;
    }
} // namespace

TEST(RecapGraphTest, CasualUsesOneRatingBucketAcrossModesAndNoRankLines) {
    std::array games{Game(810, 890), Game(890, 850)};
    games[0].playlistId = 2;
    games[1].playlistId = 3;
    const auto plot = RecapGraph::Build(games, "casual", true);
    EXPECT_EQ(plot.start, 810);
    EXPECT_EQ(plot.finish, 850);
    EXPECT_EQ(plot.startY, "100%");
    ASSERT_EQ(plot.points.size(), 2u);
    EXPECT_EQ(plot.points[0].x, "50%");
    EXPECT_EQ(plot.points[0].y, "0%");
    EXPECT_EQ(plot.points[1].x, "100%");
    EXPECT_EQ(plot.points[1].y, "50%");
    ASSERT_EQ(plot.curves.size(), 1u);
    EXPECT_EQ(plot.curves.front(), "0,1;0.5,0;1,0.5");
    EXPECT_TRUE(plot.boundaries.empty());
}

TEST(RecapGraphTest, StartUsesOnlyTheFirstGameAndPropagatesEstimates) {
    std::array games{Game(727, 736), Game(736, 743)};
    games[0].mmrBefore.reset();
    games[0].mmrBeforeStatus = Status::Unknown;
    games[0].mmrDeltaStatus = Status::Estimated;
    games[1].mmrAfterStatus = games[1].mmrDeltaStatus = Status::Estimated;
    const auto derived = RecapGraph::Build(games, "casual", true);
    EXPECT_EQ(derived.start, 727);
    EXPECT_TRUE(derived.startEstimated);
    EXPECT_TRUE(derived.finishEstimated);
    EXPECT_EQ(derived.finish, 743);

    games[0].mmrDelta.reset();
    const auto unknown = RecapGraph::Build(games, "casual", true);
    EXPECT_FALSE(unknown.start);
    EXPECT_TRUE(unknown.startY.empty());
    EXPECT_EQ(unknown.points.front().x, "0%");
    ASSERT_EQ(unknown.curves.size(), 1u);
    EXPECT_EQ(unknown.curves.front(), "0,1;1,0");
}

TEST(RecapGraphTest, MissingPostsKeepTheirSlotsAndNeverBorrowANeighbor) {
    std::array games{Game(670, 680), Game(680, 690), Game(690, 680), Game(680, 670), Game(670, 681)};
    games[1].mmrAfter.reset();
    games[4].mmrAfterStatus = Status::Unknown;
    const auto plot = RecapGraph::Build(games, "casual", true);
    ASSERT_EQ(plot.points.size(), games.size());
    EXPECT_EQ(plot.high, 680);
    EXPECT_FALSE(plot.points[1].rated);
    EXPECT_EQ(plot.points[1].x, "40%");
    EXPECT_FALSE(plot.points[4].rated);
    EXPECT_FALSE(plot.finish);
    ASSERT_EQ(plot.curves.size(), 2u);
    EXPECT_EQ(plot.curves[0], "0,1;0.2,0");
    EXPECT_EQ(plot.curves[1], "0.6,0;0.8,1");
}

TEST(RecapGraphTest, RejectsUnverifiedEdgesEvenWhenBothRatingsAreKnown) {
    std::array games{Game(734, 742), Game(742, 750), Game(795, 803), Game(803, 812)};
    games[0].mmrDelta.reset();
    games[1].mmrDeltaStatus = Status::Unknown;
    games[3].mmrDelta = 7;
    const auto plot = RecapGraph::Build(games, "casual", true);
    EXPECT_EQ(plot.start, 734);
    EXPECT_EQ(plot.finish, 812);
    EXPECT_TRUE(std::ranges::all_of(plot.points, &RecapGraph::Point::rated));
    EXPECT_TRUE(plot.curves.empty());
}

TEST(RecapGraphTest, AuthoritativePlaylistOverridesStaleModeWithoutRescalingTheSeries) {
    std::array games{Game(766, 772), Game(1490, 1499), Game(772, 767)};
    games[1].playlistId = 11;
    const auto plot = RecapGraph::Build(games, "casual", false);
    EXPECT_FALSE(plot.points[1].rated);
    EXPECT_EQ(plot.high, 772);
    ASSERT_EQ(plot.curves.size(), 1u);
    EXPECT_EQ(std::ranges::count(plot.curves.front(), ';'), 1);
}

TEST(RecapGraphTest, FlatLegacyAndPostOnlyRatingsStayVisibleWithoutInventingAStart) {
    std::array games{Game(887, 887)};
    auto& game = games.front();
    game.mmrBeforeStatus = game.mmrAfterStatus = game.mmrDeltaStatus = Status::Legacy;
    const auto flat = RecapGraph::Build(games, "casual", false);
    EXPECT_LT(flat.low, 887);
    EXPECT_GT(flat.high, 887);
    EXPECT_EQ(flat.startY, "50%");
    EXPECT_EQ(flat.points.front().y, "50%");
    ASSERT_EQ(flat.curves.size(), 1u);
    EXPECT_EQ(flat.curves.front(), "0,0.5;1,0.5");

    game.mmrBefore.reset();
    game.mmrDelta.reset();
    const auto lone = RecapGraph::Build(games, "casual", false);
    EXPECT_FALSE(lone.start);
    EXPECT_EQ(lone.finish, 887);
    EXPECT_EQ(lone.points.front().x, "50%");
    EXPECT_TRUE(lone.curves.empty());

    game.mmrAfter.reset();
    const auto missing = RecapGraph::Build(games, "casual", false);
    EXPECT_FALSE(missing.hasRatings);
    ASSERT_EQ(missing.points.size(), 1u);
    EXPECT_FALSE(missing.points.front().rated);
    EXPECT_TRUE(missing.points.front().tick);
}

TEST(RecapGraphTest, PlaylistPromotionAtAnEndpointGetsRoomButAGapIsNotAPromotion) {
    const auto table = RankTiers::RankThresholdsForPlaylist("hoops");
    const auto floor = std::ranges::find_if(table, [](const auto& entry) {
        return std::string_view(entry.tier) == "Diamond II" && std::string_view(entry.division) == "Div I";
    });
    ASSERT_NE(floor, table.end());
    const int mmr = floor->minMmr;
    std::array games{Game(mmr - 5, mmr, "hoops")};
    const auto promoted = RecapGraph::Build(games, "hoops", true);
    ASSERT_FALSE(promoted.boundaries.empty());
    const auto& boundary = promoted.boundaries.front();
    EXPECT_EQ(boundary.label, "Diamond II Div I");
    EXPECT_EQ(boundary.shortLabel, "D2");
    EXPECT_EQ(boundary.mmr, mmr);
    EXPECT_TRUE(boundary.newTier);
    EXPECT_EQ(boundary.promotionX, 1.f);
    EXPECT_EQ(boundary.y, promoted.points.front().y);
    EXPECT_GT(promoted.high, mmr);
    const auto numeric = RecapGraph::Build(games, "hoops", false);
    ASSERT_FALSE(numeric.boundaries.empty());
    EXPECT_EQ(numeric.boundaries.front().label, "Diamond 2 Div 1");

    const std::array gap{Game(mmr - 2, mmr - 1, "hoops"), Game(mmr, mmr + 1, "hoops")};
    const auto broken = RecapGraph::Build(gap, "hoops", true);
    EXPECT_TRUE(std::ranges::none_of(broken.boundaries, [mmr](const auto& b) { return b.mmr == mmr; }));
}

TEST(RecapGraphTest, PromotionUsesTheLastHeldAscentInTheSelectedPlaylist) {
    constexpr int floor = 1195;
    std::array games{Game(floor - 5, floor + 5, "2v2"), Game(floor + 5, floor - 5, "2v2"),
                     Game(740, 750, "hoops"), Game(floor - 5, floor + 5, "2v2")};
    const int doubles[] = {0, 1, 3};
    const auto plot = RecapGraph::Build(games, "2v2", true, 600.f, doubles);
    ASSERT_EQ(plot.boundaries.size(), 1u);
    const auto& line = plot.boundaries.front();
    EXPECT_EQ(line.mmr, floor);
    EXPECT_TRUE(line.newTier);
    ASSERT_TRUE(line.promotionX);
    EXPECT_FLOAT_EQ(*line.promotionX, 2.5f / 3.f);

    games.back().playlistId = 27;
    const auto mismatch = RecapGraph::Build(games, "2v2", true, 600.f, doubles);
    ASSERT_FALSE(mismatch.boundaries.empty());
    EXPECT_FALSE(mismatch.boundaries.front().promotionX);
}

TEST(RecapGraphTest, ReferenceLinesDoNotCelebrateDemotionsGapsOrUnconfirmedRatings) {
    constexpr int floor = 1195;
    const auto check = [](std::span<const MatchRow> games) {
        const auto plot = RecapGraph::Build(games, "2v2", true);
        ASSERT_FALSE(plot.boundaries.empty());
        EXPECT_FALSE(plot.boundaries.front().promotionX);
    };
    check(std::array{Game(floor + 4, floor - 4, "2v2")});
    check(std::array{Game(floor - 4, floor + 4, "2v2"), Game(floor + 4, floor - 2, "2v2")});
    check(std::array{Game(floor - 4, floor + 4, "2v2"), Game(floor + 9, floor + 10, "2v2")});
    for (auto status : {Status::Estimated, Status::Legacy}) {
        std::array games{Game(floor - 4, floor + 4, "2v2")};
        games[0].mmrAfterStatus = status;
        check(games);
        games[0].mmrAfterStatus = Status::Observed;
        games[0].mmrDeltaStatus = status;
        check(games);
        games[0].mmrDeltaStatus = Status::Observed;
        games[0].mmrBeforeStatus = status;
        check(games);
    }
    std::array missing{Game(floor - 4, floor + 4, "2v2")};
    missing[0].mmrBefore.reset();
    missing[0].mmrBeforeStatus = Status::Unknown;
    check(missing);
}

TEST(RecapGraphTest, CrowdedAxesThinLabelsWithoutDroppingSelectableGames) {
    std::vector<MatchRow> games;
    for (int i = 0; i < 36; ++i)
        games.push_back(Game(816 + i * 9, 825 + i * 9, "3v3"));
    constexpr float width = 240.f;
    const auto plot = RecapGraph::Build(games, "3v3", true, width);
    ASSERT_EQ(plot.points.size(), games.size());
    EXPECT_TRUE(plot.points.back().tick);
    double previous = 0;
    for (const auto& point : plot.points) {
        EXPECT_TRUE(point.rated);
        if (!point.tick) continue;
        const double x = std::stod(point.x) * width / 100;
        EXPECT_GE(x - previous, 30);
        previous = x;
    }
    ASSERT_GE(plot.boundaries.size(), 2u);
    for (const auto& a : plot.boundaries) {
        const double y = std::stod(a.y);
        EXPECT_GE(y, 15);
        EXPECT_LE(y, 85);
        for (const auto& b : plot.boundaries) {
            if (&a != &b) EXPECT_GE(std::abs(y - std::stod(b.y)), 20);
        }
    }
}
