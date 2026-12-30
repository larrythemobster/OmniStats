#include <gtest/gtest.h>

#include "database/repository/MatchRepository.hpp"
#include "database/repository/Migrations.hpp"
#include "database/repository/RankHistoryRecovery.hpp"
#include "database/sqlite/Statement.hpp"

namespace {
    using namespace database::repository;
    using TrackedAccounts::RankObservation;
    constexpr auto kId = "Epic|0123456789abcdef0123456789abcdef";
    constexpr auto kOwner = "Epic|0123456789ABCDEF0123456789ABCDEF|0";
    constexpr auto kOther = "Steam|76561198000000001";
    constexpr int64_t kStart = 1'700'000'000;

    constexpr int64_t End(int order) {
        return (kStart + 400 * order) * 1000 + 250;
    }

    RankObservation Point(int seconds = 430, int mmr = 1160) {
        return {.primaryId = kId, .playlistKey = "2v2", .mmr = mmr, .source = "OmniStats history", .observedAtUnix = kStart + seconds};
    }

    RatingSide Exact(int mmr, int count, int64_t effective, int64_t received) {
        return {RatingSideState::Observed, mmr, RatingEvidence{.source = "ServerA", .receivedAtMs = received, .count = count, .scope = "11", .effectiveFromMs = effective, .effectiveToMs = effective}};
    }

    class RankHistoryRecovery : public testing::Test {
      protected:
        database::sqlite::Connection db = database::sqlite::Connection::OpenInMemory();

        void SetUp() override {
            std::string error;
            ASSERT_TRUE(Migrations::Migrate(db, 0, error)) << error;
        }

        void Save(int order, RatingSide pre, RatingSide post, int roster = 0, const std::string& owner = kOwner) {
            MatchSaveSnapshot match;
            match.arenaName = "DFH Stadium";
            match.playlistId = 11;
            match.myTeam = 0;
            match.winnerTeam = 1;
            match.score[1] = 1;
            match.validResult = true;
            match.matchGuid = "game-" + std::to_string(order);
            match.myPrimaryId = owner;
            match.endedAtUnixMs = End(order);
            match.durationSeconds = 300;
            match.ratingCapture = MatchRatingCapture{"generation", order};
            match.localRating = MatchRatingAttribution{.ratingKey = "2v2", .segment = "generation:1", .ordinal = order, .coverage = RatingCoverage::Covered, .pre = pre, .post = post};
            auto& local = match.roster[owner];
            local.primaryId = owner;
            local.name = "shared name";
            local.team = 0;
            if (roster) {
                local.playlists["2v2"] = roster;
                local.rankVerificationSource = "ServerA";
                local.rankReceivedAtMs = End(order) - 280'000;
            }
            match.roster[kOther] = PlayerData{.primaryId = kOther, .name = local.name, .team = 1};
            ASSERT_EQ(MatchRepository::SaveMatch(db, match), MatchRepository::SaveOutcome::Inserted);
        }

        const RatingSide first = Exact(1169, 107, End(0), End(0));
        const RatingSide estimate{RatingSideState::Estimated, 1159};
        const RatingSide last = Exact(1150, 109, End(2), End(2) + 2000);

        void Pair(int roster = 0, const std::string& owner = kOwner) {
            Save(1, first, estimate, 0, owner);
            Save(2, estimate, last, roster, owner);
        }

        std::vector<MatchRatingWrite> Recover(const std::vector<RankObservation>& points = {Point()}) {
            return RecoverRankHistory(db, kId, {{"2v2", points}});
        }
    };

    TEST_F(RankHistoryRecovery, RestoresOneObservedBoundaryAndPreservesBothAnchorsAndRoster) {
        Pair(1160);
        const auto changes = db.TotalChanges();
        EXPECT_TRUE(HasRankHistoryEstimates(db, kId));
        EXPECT_FALSE(HasRankHistoryEstimates(db, kOther));
        const auto writes = Recover({Point(), Point(), Point(440)});
        ASSERT_EQ(writes.size(), 2u);
        EXPECT_EQ(db.TotalChanges(), changes);
        EXPECT_EQ(writes[0].account, kOwner);
        EXPECT_EQ(writes[0].attribution.pre, first);
        EXPECT_EQ(writes[1].attribution.post, last);
        const auto shared = Exact(1160, 108, End(1), (kStart + 430) * 1000);
        EXPECT_EQ(writes[0].attribution.post, shared);
        ASSERT_TRUE(MatchRepository::ApplyRatingSpan(db, writes));
        EXPECT_FALSE(MatchRepository::ApplyRatingSpan(db, writes));
        EXPECT_FALSE(HasRankHistoryEstimates(db, kId));
        EXPECT_TRUE(Recover().empty());

        database::sqlite::Statement players(db, "SELECT p.id, p.primary_id, m.rating_order FROM MatchPlayers p "
                                                "JOIN Matches m ON m.id = p.match_id;");
        while (players.Step()) {
            const auto saved = MatchRatingAttributions::Read(db, players.Get<int64_t>(0));
            ASSERT_TRUE(saved);
            if (players.Get<std::string>(1) == kOther) {
                EXPECT_EQ(saved->pre.state, RatingSideState::Pending);
                EXPECT_EQ(saved->post.state, RatingSideState::Pending);
                continue;
            }
            const bool opening = players.Get<int>(2) == 1;
            EXPECT_EQ(*saved, writes[opening ? 0 : 1].attribution);
            const auto delta = MatchRatingDelta(*saved);
            ASSERT_TRUE(delta);
            EXPECT_FALSE(delta->estimated);
            EXPECT_EQ(delta->value, opening ? -9 : -10);
            if (!opening) {
                ASSERT_TRUE(saved->pre.evidence);
                EXPECT_EQ(saved->pre.evidence->rosterMmr, 1160);
                EXPECT_EQ(saved->pre.evidence->rosterReceivedAtMs, End(2) - 280'000);
            }
        }
    }

    TEST_F(RankHistoryRecovery, AdjacentReadingsShareOneWriteAndIncompleteHistoryMakesNoExtraReading) {
        Save(1, first, estimate);
        Save(2, estimate, {RatingSideState::Estimated, 1149});
        Save(3, {}, Exact(1141, 110, End(3), End(3) + 1000));
        const auto partial = Recover();
        ASSERT_EQ(partial.size(), 2u);
        EXPECT_EQ(partial.back().attribution.post.state, RatingSideState::Estimated);
        const auto complete = Recover({Point(), Point(830, 1150)});
        ASSERT_EQ(complete.size(), 3u);
        EXPECT_EQ(complete[1].attribution.pre, complete[0].attribution.post);
        EXPECT_EQ(complete[1].attribution.post, complete[2].attribution.pre);
        ASSERT_TRUE(MatchRepository::ApplyRatingSpan(db, complete));
        EXPECT_TRUE(Recover({Point(), Point(830, 1150)}).empty());
    }

    TEST_F(RankHistoryRecovery, UsesMeasuredNeighborsInsteadOfAConflictingEstimate) {
        const RatingSide low{RatingSideState::Estimated, 1149};
        Save(1, first, low);
        Save(2, low, estimate);
        Save(3, estimate, Exact(1141, 110, End(3), End(3) + 1000));
        const auto writes = Recover({Point(830, 1150)});
        ASSERT_EQ(writes.size(), 2u);
        EXPECT_EQ(writes[0].matchGuid, "game-2");
        EXPECT_EQ(writes[0].attribution.pre, low);
        EXPECT_EQ(writes[0].attribution.post, Exact(1150, 109, End(2), (kStart + 830) * 1000));
        ASSERT_TRUE(MatchRepository::ApplyRatingSpan(db, writes));
        EXPECT_TRUE(Recover({Point(830, 1150)}).empty());
    }

    TEST_F(RankHistoryRecovery, RejectsWrongSourceAccountPlaylistTimeDirectionAndCompetingValues) {
        Pair();
        auto point = Point();
        point.source = "Tracker";
        EXPECT_TRUE(Recover({point}).empty());
        point = Point();
        point.primaryId = kOther;
        EXPECT_TRUE(Recover({point}).empty());
        point.primaryId = std::string(kId) + "|1";
        EXPECT_TRUE(Recover({point}).empty());
        point = Point();
        point.playlistKey = "1v1";
        EXPECT_TRUE(Recover({point}).empty());
        EXPECT_TRUE(Recover({Point(400)}).empty());
        EXPECT_TRUE(Recover({Point(500)}).empty());
        EXPECT_TRUE(Recover({Point(800)}).empty());
        EXPECT_TRUE(Recover({Point(430, 1169)}).empty());
        EXPECT_TRUE(Recover({Point(430, 1149)}).empty());
        EXPECT_TRUE(Recover({Point(), Point(431, 1161)}).empty());
        EXPECT_TRUE(Recover({Point(), Point(430, 1161)}).empty());
        ASSERT_EQ(Recover().size(), 2u);
        db.Execute("UPDATE MatchLocalStats SET duration_seconds = NULL;");
        EXPECT_TRUE(Recover().empty());
    }

    TEST_F(RankHistoryRecovery, RequiresIndependentMatchingRosterForReadingsDuringPlay) {
        Pair(1160);
        EXPECT_TRUE(Recover({}).empty());
        EXPECT_TRUE(Recover({Point(430, 1159)}).empty());
        EXPECT_EQ(Recover({Point(530)}).size(), 2u);
        db.Execute("UPDATE MatchLocalStats SET duration_seconds = NULL;");
        EXPECT_EQ(Recover({Point(530)}).size(), 2u);
        db.Execute("UPDATE MatchRatingAttributions SET pre_evidence_json = json_set(pre_evidence_json, '$.count', 107) WHERE ordinal = 2;");
        EXPECT_TRUE(Recover().empty());
    }

    TEST_F(RankHistoryRecovery, LegacyOwnerRosterSupportsOnlyAnActualMatchingServerReading) {
        Pair();
        db.Execute("UPDATE MatchPlayers SET mmr = 1160 WHERE team = 1;");
        EXPECT_TRUE(Recover({Point(530)}).empty());
        db.Execute("UPDATE MatchPlayers SET mmr = 1160 WHERE team = 0 AND match_id = 2;");
        EXPECT_TRUE(Recover({}).empty());
        EXPECT_TRUE(Recover({Point(430, 1159)}).empty());
        EXPECT_TRUE(Recover({Point(530, 1159)}).empty());
        EXPECT_TRUE(Recover({Point(530), Point(540, 1161)}).empty());
        db.Execute("UPDATE MatchLocalStats SET duration_seconds = NULL;");
        const auto writes = Recover({Point(530)});
        ASSERT_EQ(writes.size(), 2u);
        EXPECT_EQ(writes[1].attribution.pre, Exact(1160, 108, End(1), (kStart + 530) * 1000));
        ASSERT_TRUE(MatchRepository::ApplyRatingSpan(db, writes));
        EXPECT_TRUE(Recover({Point(530)}).empty());
    }

    TEST_F(RankHistoryRecovery, NeverBridgesPlayersOrSplitScreenSlots) {
        Pair(0, std::string(kId) + "|1");
        EXPECT_FALSE(HasRankHistoryEstimates(db, kId));
        EXPECT_TRUE(Recover().empty());
        db.Execute("UPDATE Matches SET rating_owner = 'Epic|0123456789abcdef0123456789abcdef' || "
                   "CASE WHEN rating_order = 1 THEN '' ELSE '|0' END;"
                   "UPDATE MatchPlayers SET primary_id = (SELECT rating_owner FROM Matches WHERE id = match_id) WHERE team = 0;");
        EXPECT_TRUE(Recover().empty());
    }

    TEST_F(RankHistoryRecovery, AcceptsCanonicalSteamOwnerButNotAnAmbiguousBucket) {
        constexpr auto steam = "Steam|76561198000000002";
        Pair(0, steam);
        auto point = Point();
        point.primaryId = steam;
        EXPECT_TRUE(HasRankHistoryEstimates(db, steam));
        EXPECT_EQ(RecoverRankHistory(db, steam, {{"2v2", {point}}}).size(), 2u);
        db.Execute(R"(
            UPDATE Matches SET playlist_id = 63;
            UPDATE MatchRatingAttributions SET rating_key = 'heatseeker',
                pre_evidence_json = json_set(pre_evidence_json, '$.scope', '63'),
                post_evidence_json = json_set(post_evidence_json, '$.scope', '63');
        )");
        point.playlistKey = "heatseeker";
        EXPECT_FALSE(HasRankHistoryEstimates(db, steam));
        EXPECT_TRUE(RecoverRankHistory(db, steam, {{"heatseeker", {point}}}).empty());
    }

    TEST_F(RankHistoryRecovery, RejectsInvalidCounterAndBrokenContinuity) {
        Pair();
        for (const auto* change : {
                 "UPDATE MatchRatingAttributions SET post_evidence_json = json_set(post_evidence_json, '$.count', 110) WHERE ordinal = 2;",
                 "UPDATE MatchRatingAttributions SET post_evidence_json = json_remove(post_evidence_json, '$.count') WHERE ordinal = 2;",
                 "UPDATE MatchRatingAttributions SET pre_evidence_json = json_set(pre_evidence_json, '$.scope', '10') WHERE ordinal = 1;",
                 "UPDATE MatchRatingAttributions SET post_evidence_json = json_set(post_evidence_json, '$.source', 'Tracker') WHERE ordinal = 2;",
                 "UPDATE MatchRatingAttributions SET coverage = 0 WHERE ordinal = 1;",
                 "UPDATE MatchRatingAttributions SET coverage = 2 WHERE ordinal = 2;",
                 "UPDATE MatchRatingAttributions SET segment = 'other' WHERE ordinal = 2;",
                 "UPDATE MatchRatingAttributions SET ordinal = 3 WHERE ordinal = 2;",
                 "UPDATE Matches SET result_pending = 1 WHERE rating_order = 1;",
                 "UPDATE Matches SET win = NULL WHERE rating_order = 2;",
                 "UPDATE Matches SET playlist_id = 10;",
                 "UPDATE Matches SET rating_order = 3 WHERE rating_order = 2;",
                 "INSERT INTO Matches(timestamp, playlist_id) VALUES(datetime(1700000460, 'unixepoch'), 10);"}) {
            SCOPED_TRACE(change);
            db.Execute("SAVEPOINT scenario;");
            db.Execute(change);
            EXPECT_TRUE(Recover().empty());
            db.Execute("ROLLBACK TO scenario; RELEASE scenario;");
        }
    }
}
