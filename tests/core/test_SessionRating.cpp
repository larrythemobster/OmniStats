#include <gtest/gtest.h>

#include "core/state/SessionRating.hpp"

namespace {
    using namespace database::repository;
    using namespace SessionRating;

    RatingSide Observed(int mmr, int count) {
        return {.state = RatingSideState::Observed, .mmr = mmr, .evidence = RatingEvidence{.source = "Tracker", .receivedAtMs = count + 1, .count = count, .scope = "11", .effectiveFromMs = count + 1, .effectiveToMs = count + 1}};
    }

    Member Game(int order, std::string segment, int ordinal, RatingSide pre, RatingSide post) {
        return {order, "Steam|A", std::to_string(order), "2v2", false, MatchRatingAttribution{.ratingKey = "2v2", .segment = std::move(segment), .ordinal = ordinal, .coverage = RatingCoverage::Covered, .pre = std::move(pre), .post = std::move(post)}};
    }
}

TEST(SessionRatingFold, CountsOnlyVerifiedSpansAndNeverSubtractsAcrossReset) {
    const RatingSide estimate{.state = RatingSideState::Estimated, .mmr = 1209};
    const std::array members{
        Game(1, "first", 1, Observed(1200, 50), estimate),
        Game(2, "first", 2, estimate, Observed(1220, 52)),
        Game(3, "reset", 1, Observed(900, 0), Observed(891, 1)),
        Member{4, "Steam|A", "pending", "2v2"},
    };
    const auto complete = Fold(std::span{members}.first(3), "Steam|A", true);
    EXPECT_EQ(complete.ranked, (Change{Status::Complete, 11, 3, 3}));
    EXPECT_EQ(Fold(members, "Steam|A", false).ranked, (Change{Status::Partial, 11, 3, 4}));
    EXPECT_EQ(Fold(members, "Steam|A", true).ranked, (Change{Status::Unknown, std::nullopt, 3, 4}));
    EXPECT_EQ(Fold(members, "Steam|B", true).ranked, Change{});
}

TEST(SessionRatingFold, MissingSlotAndConflictingProviderPreventAnExactTotal) {
    auto before = Game(1, "segment", 1, Observed(1200, 50), Observed(1209, 51));
    auto after = Game(3, "segment", 3, {}, Observed(1227, 53));
    auto otherScope = Game(4, "other", 1, Observed(900, 1), Observed(909, 2));
    otherScope.attribution->post.evidence->source = "ServerA";
    const std::array members{std::move(before), Member{2, "Steam|A", "missing", "2v2"},
                             std::move(after), std::move(otherScope)};
    EXPECT_EQ(Fold(members, "Steam|A", false).ranked, (Change{Status::Partial, 9, 1, 4}));
    EXPECT_EQ(Fold(std::span{members}.last(3), "Steam|A", true).ranked,
              (Change{Status::Unknown, std::nullopt, 0, 3}));
}
