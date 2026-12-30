#include <gtest/gtest.h>

#include "database/DatabaseManager.hpp"
#include "database/repository/ProProgressRepository.hpp"

#include <memory>

namespace {
    using database::repository::ProProgressRepository;
    using ProProgress::ChallengeStatus;

    constexpr const char* kAccount = "Steam|hero";

    class ProProgressRepositoryTest : public ::testing::Test {
      protected:
        DatabaseManager db;
        std::unique_ptr<database::sqlite::Connection> conn;

        void SetUp() override {
            ASSERT_TRUE(db.Initialize(":memory:"));
            conn = std::make_unique<database::sqlite::Connection>(db.GetRawDb(), false);
            conn->Execute(R"(
                INSERT INTO Matches(id,timestamp,match_guid,win,playlist_id,our_score,their_score,result_pending) VALUES
                    (1,datetime(1700000000,'unixepoch'),'a',1,11,3,1,0),
                    (2,datetime(1700000600,'unixepoch'),'b',0,11,1,2,0),
                    (3,datetime(1700001200,'unixepoch'),'c',1,11,2,0,0);
            )");
        }

        ProProgress::CoachingReport Report(int64_t firstMatch, int64_t lastAt, std::vector<ProProgress::CoachingFinding> findings) {
            return {kAccount, 11, firstMatch, lastAt, 6, 40, lastAt + 60, std::move(findings)};
        }

        ProProgress::Challenge Challenge(int games = 5) {
            return {.account = kAccount, .playlistId = 11, .metric = "zero_boost", .target = 0.12f, .baseline = 0.15f, .baselineMatches = 40, .games = games, .sourceFinding = "zero_boost", .startedAtUnix = 1700000000};
        }

        int Count(const char* sql) {
            database::sqlite::Statement stmt(*conn, sql);
            return stmt.Step() ? stmt.Get<int>(0) : -1;
        }
    };

    TEST_F(ProProgressRepositoryTest, CoachingReportsReplaceTheSameSessionAndListNewestFirst) {
        ASSERT_TRUE(ProProgressRepository::SaveCoachingReport(*conn, Report(1, 1700000600, {{"zero_boost", 1, 3, 30, 14, 6, 40, "Drill"}})));
        ASSERT_TRUE(ProProgressRepository::SaveCoachingReport(*conn, Report(1, 1700000900, {{"slow", 1, 2, 40, 30, 7, 40, ""}})));
        ASSERT_TRUE(ProProgressRepository::SaveCoachingReport(*conn, Report(3, 1700001200, {})));

        const auto reports = ProProgressRepository::ListCoachingReports(*conn, kAccount, 11, 10);
        ASSERT_EQ(reports.size(), 2u);
        EXPECT_EQ(reports[0].firstMatchId, 3);
        EXPECT_TRUE(reports[0].findings.empty());
        EXPECT_EQ(reports[1].firstMatchId, 1);
        EXPECT_EQ(reports[1].lastMatchAtUnix, 1700000900);
        ASSERT_EQ(reports[1].findings.size(), 1u);
        EXPECT_EQ(reports[1].findings[0].id, "slow");
        EXPECT_FLOAT_EQ(reports[1].findings[0].value, 40);
        EXPECT_TRUE(ProProgressRepository::ListCoachingReports(*conn, kAccount, 13, 10).empty());
        EXPECT_TRUE(ProProgressRepository::ListCoachingReports(*conn, "Steam|mate", 11, 10).empty());
        EXPECT_EQ(ProProgressRepository::ListCoachingReports(*conn, kAccount, 11, 1).size(), 1u);
    }

    TEST_F(ProProgressRepositoryTest, PracticeStartsAtFirstDisplayOfTheCurrentDrillOnly) {
        auto report = Report(1, 1700000600, {{"zero_boost", 1, 3, 30, 14, 6, 40, "Drill"}});
        const auto save = [&](int64_t shown, int64_t expected) {
            report.goalShownAtUnix = shown;
            ASSERT_TRUE(ProProgressRepository::SaveCoachingReport(*conn, report));
            const auto saved = ProProgressRepository::ListCoachingReports(*conn, kAccount, 11, 1);
            ASSERT_EQ(saved.size(), 1u);
            EXPECT_EQ(saved.front().goalShownAtUnix, expected);
        };
        save(0, 0);
        save(1700000900, 1700000900);
        report.lastMatchAtUnix = 1700001200;
        save(1700001300, 1700000900);
        report.findings.front().practice = "Other drill";
        save(1700001400, 1700001400);
        report.findings.front().id = "slow";
        save(1700001500, 1700001500);
        report.findings.clear();
        save(1700001600, 0);
    }

    TEST_F(ProProgressRepositoryTest, CoachingReportsGoWithTheirFirstMatch) {
        ASSERT_TRUE(ProProgressRepository::SaveCoachingReport(*conn, Report(1, 1700000600, {{"zero_boost", 1, 3, 30, 14, 6, 40, "Drill"}})));
        conn->Execute("DELETE FROM Matches WHERE id=1;");
        EXPECT_EQ(Count("SELECT COUNT(*) FROM ProCoachingReports;"), 0);
        EXPECT_EQ(Count("SELECT COUNT(*) FROM ProCoachingFindings;"), 0);
        EXPECT_FALSE(ProProgressRepository::SaveCoachingReport(*conn, Report(99, 1700000600, {})));
    }

    TEST_F(ProProgressRepositoryTest, OneActiveChallengePerAccount) {
        const auto first = ProProgressRepository::StartChallenge(*conn, Challenge());
        ASSERT_TRUE(first);
        EXPECT_FALSE(ProProgressRepository::StartChallenge(*conn, Challenge()));
        auto other = Challenge();
        other.account = "Steam|mate";
        EXPECT_TRUE(ProProgressRepository::StartChallenge(*conn, other));

        const auto active = ProProgressRepository::GetActiveChallenge(*conn, kAccount);
        ASSERT_TRUE(active);
        EXPECT_EQ(active->id, *first);
        EXPECT_EQ(active->metric, "zero_boost");
        EXPECT_FALSE(active->endedAtUnix);

        EXPECT_FALSE(ProProgressRepository::FinishChallenge(*conn, *first, ChallengeStatus::Active, 1700002000));
        EXPECT_TRUE(ProProgressRepository::FinishChallenge(*conn, *first, ChallengeStatus::Cancelled, 1700002000));
        EXPECT_FALSE(ProProgressRepository::FinishChallenge(*conn, *first, ChallengeStatus::Completed, 1700003000));
        EXPECT_FALSE(ProProgressRepository::GetActiveChallenge(*conn, kAccount));
        EXPECT_TRUE(ProProgressRepository::StartChallenge(*conn, Challenge(10)));

        const auto history = ProProgressRepository::ListChallenges(*conn, kAccount, 10);
        ASSERT_EQ(history.size(), 2u);
        EXPECT_EQ(history[1].status, ChallengeStatus::Cancelled);
        EXPECT_EQ(history[1].endedAtUnix, 1700002000);
        auto invalid = Challenge();
        invalid.account = "Steam|x";
        invalid.games = 7;
        EXPECT_FALSE(ProProgressRepository::StartChallenge(*conn, invalid));
    }

    TEST_F(ProProgressRepositoryTest, ChallengeMatchesCountOnceUpToTheGameCountAndOnlyWhileActive) {
        auto c = Challenge();
        c.games = 5;
        const auto id = *ProProgressRepository::StartChallenge(*conn, c);
        EXPECT_TRUE(ProProgressRepository::RecordChallengeMatch(*conn, {id, 1, 0.1f, true, 1700000100}));
        EXPECT_FALSE(ProProgressRepository::RecordChallengeMatch(*conn, {id, 1, 0.1f, true, 1700000100}));
        EXPECT_TRUE(ProProgressRepository::RecordChallengeMatch(*conn, {id, 2, 0.2f, false, 1700000700}));
        EXPECT_FALSE(ProProgressRepository::RecordChallengeMatch(*conn, {id, 42, 0.2f, false, 1700000700}));
        conn->Execute("DELETE FROM Matches WHERE id=2;");
        auto matches = ProProgressRepository::ListChallengeMatches(*conn, id);
        ASSERT_EQ(matches.size(), 1u);
        EXPECT_EQ(matches[0].matchId, 1);
        EXPECT_TRUE(matches[0].met);

        conn->Execute(R"(INSERT INTO Matches(id,timestamp,win,playlist_id) VALUES
            (10,datetime(1700002000,'unixepoch'),1,11),(11,datetime(1700002600,'unixepoch'),1,11),
            (12,datetime(1700003200,'unixepoch'),1,11),(13,datetime(1700003800,'unixepoch'),1,11),
            (14,datetime(1700004400,'unixepoch'),1,11);)");
        for (int64_t m = 10; m <= 13; ++m)
            EXPECT_TRUE(ProProgressRepository::RecordChallengeMatch(*conn, {id, m, 0.1f, true, 1700005000}));
        EXPECT_FALSE(ProProgressRepository::RecordChallengeMatch(*conn, {id, 14, 0.1f, true, 1700005000}));
        EXPECT_EQ(ProProgressRepository::ListChallengeMatches(*conn, id).size(), 5u);

        ASSERT_TRUE(ProProgressRepository::FinishChallenge(*conn, id, ChallengeStatus::Completed, 1700006000));
        conn->Execute("DELETE FROM ProChallengeMatches WHERE match_id=13;");
        EXPECT_FALSE(ProProgressRepository::RecordChallengeMatch(*conn, {id, 14, 0.1f, true, 1700006000}));
    }

    TEST_F(ProProgressRepositoryTest, RankGoalsArePerAccountAndPlaylist) {
        EXPECT_FALSE(ProProgressRepository::GetRankGoal(*conn, kAccount, 11));
        ASSERT_TRUE(ProProgressRepository::SetRankGoal(*conn, {kAccount, 11, 19, std::nullopt, 1700000000}));
        ASSERT_TRUE(ProProgressRepository::SetRankGoal(*conn, {kAccount, 11, 20, 1500, 1700000100}));
        ASSERT_TRUE(ProProgressRepository::SetRankGoal(*conn, {kAccount, 13, 16, std::nullopt, 1700000100}));
        EXPECT_FALSE(ProProgressRepository::SetRankGoal(*conn, {kAccount, 10, 0, std::nullopt, 1700000100}));

        const auto doubles = ProProgressRepository::GetRankGoal(*conn, kAccount, 11);
        ASSERT_TRUE(doubles);
        EXPECT_EQ(doubles->targetTier, 20);
        EXPECT_EQ(doubles->targetMmr, 1500);
        EXPECT_EQ(ProProgressRepository::GetRankGoal(*conn, kAccount, 13)->targetTier, 16);
        EXPECT_FALSE(ProProgressRepository::GetRankGoal(*conn, "Steam|mate", 11));
        ASSERT_TRUE(ProProgressRepository::ClearRankGoal(*conn, kAccount, 11));
        EXPECT_FALSE(ProProgressRepository::GetRankGoal(*conn, kAccount, 11));
    }

    TEST_F(ProProgressRepositoryTest, DeletingMatchHistoryClearsProgressButKeepsRankGoals) {
        ASSERT_TRUE(ProProgressRepository::SaveCoachingReport(*conn, Report(1, 1700000600, {{"zero_boost", 1, 3, 30, 14, 6, 40, "Drill"}})));
        const auto id = *ProProgressRepository::StartChallenge(*conn, Challenge());
        ASSERT_TRUE(ProProgressRepository::RecordChallengeMatch(*conn, {id, 3, 0.1f, true, 1700001300}));
        ASSERT_TRUE(ProProgressRepository::SetRankGoal(*conn, {kAccount, 11, 19, std::nullopt, 1700000000}));
        std::string error;
        ASSERT_TRUE(db.DeleteLocalMatchHistory(error)) << error;
        EXPECT_EQ(Count("SELECT COUNT(*) FROM ProCoachingReports;"), 0);
        EXPECT_EQ(Count("SELECT COUNT(*) FROM ProChallenges;"), 0);
        EXPECT_EQ(Count("SELECT COUNT(*) FROM ProChallengeMatches;"), 0);
        EXPECT_TRUE(ProProgressRepository::GetRankGoal(*conn, kAccount, 11));
    }
}
