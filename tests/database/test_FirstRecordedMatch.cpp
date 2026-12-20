#include "TempDirectory.hpp"
#include "database/DatabaseManager.hpp"

#include <array>
#include <gtest/gtest.h>

namespace {
    MatchSaveSnapshot LocalMatch() {
        MatchSaveSnapshot match;
        match.arenaName = "DFH Stadium";
        match.matchGuid = "first-result";
        match.playlistId = 11;
        match.myTeam = 0;
        match.winnerTeam = 1;
        match.validResult = true;
        match.myPrimaryId = "Steam|local";
        match.roster[match.myPrimaryId] = PlayerData{.primaryId = match.myPrimaryId, .name = "Player", .team = 0};
        return match;
    }
}

TEST(FirstRecordedMatch, WaitsForCommitAndSurvivesRestartAndHistoryDeletion) {
    TempDirectory temp;
    const auto path = (temp.path / "history.db").string();
    auto match = LocalMatch();
    {
        DatabaseManager db;
        ASSERT_TRUE(db.Initialize(path));
        ASSERT_EQ(sqlite3_exec(db.GetRawDb(), "CREATE TRIGGER reject BEFORE INSERT ON Matches BEGIN SELECT RAISE(ABORT, 'test'); END;",
                               nullptr, nullptr, nullptr),
                  SQLITE_OK);
        db.SaveMatch(match);
        EXPECT_FALSE(db.HasRecordedMatch());
        ASSERT_EQ(sqlite3_exec(db.GetRawDb(), "DROP TRIGGER reject;", nullptr, nullptr, nullptr), SQLITE_OK);
        match.resultPending = true;
        db.SaveMatch(match);
        EXPECT_FALSE(db.HasRecordedMatch());
        match.resultPending = false;
        match.validResult = false;
        db.SaveMatch(match);
        EXPECT_FALSE(db.HasRecordedMatch());
        match.matchGuid = "second-result";
        match.validResult = true;
        match.resultPending = true;
        db.SaveMatch(match);
    }
    {
        DatabaseManager db;
        ASSERT_TRUE(db.Initialize(path));
        EXPECT_FALSE(db.HasRecordedMatch());
        match.resultPending = false;
        db.SaveMatch(match);
        ASSERT_TRUE(db.HasRecordedMatch());
        std::string error;
        ASSERT_TRUE(db.DeleteLocalMatchHistory(error)) << error;
    }
    DatabaseManager reopened;
    ASSERT_TRUE(reopened.Initialize(path));
    EXPECT_TRUE(reopened.HasRecordedMatch());
}

TEST(FirstRecordedMatch, ImportAndDuplicateDoNotCountAsNewLocalResults) {
    TempDirectory temp;
    const auto source = (temp.path / "source.db").string();
    const auto target = (temp.path / "target.db").string();
    auto match = LocalMatch();
    {
        DatabaseManager original;
        ASSERT_TRUE(original.Initialize(source));
        original.SaveMatch(match);
        ASSERT_TRUE(original.HasRecordedMatch());
    }
    {
        DatabaseManager db;
        ASSERT_TRUE(db.Initialize(target));
        ASSERT_EQ(db.MergeDatabase(source).matchesImported, 1);
        db.SaveMatch(match);
        EXPECT_FALSE(db.HasRecordedMatch());
    }
    DatabaseManager reopened;
    ASSERT_TRUE(reopened.Initialize(target));
    EXPECT_FALSE(reopened.HasRecordedMatch());
    match.matchGuid = "new-result";
    reopened.SaveMatch(match);
    EXPECT_TRUE(reopened.HasRecordedMatch());
}

TEST(FirstRecordedMatch, CountsAProvisionalLossOnlyOnceRatingConfirmationCommits) {
    using namespace database::repository;
    DatabaseManager db;
    ASSERT_TRUE(db.Initialize(":memory:"));
    auto match = LocalMatch();
    match.resultPending = true;
    match.ratingCapture = MatchRatingCapture{"rating", 1};
    match.localRating = MatchRatingAttribution{.ratingKey = "2v2", .segment = "rating:1", .ordinal = 1, .coverage = RatingCoverage::Open};
    db.SaveMatch(match);
    EXPECT_FALSE(db.HasRecordedMatch());
    std::array span{MatchRatingWrite{*match.ratingCapture, "other", match.myPrimaryId, *match.localRating, false}};
    ASSERT_FALSE(db.ApplyRatingSpan(span));
    EXPECT_FALSE(db.HasRecordedMatch());
    span.front().matchGuid = match.matchGuid;
    ASSERT_TRUE(db.ApplyRatingSpan(span));
    EXPECT_TRUE(db.HasRecordedMatch());
}
