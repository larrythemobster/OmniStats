#include <gtest/gtest.h>

#include "core/session/SessionCore.hpp"
#include "core/state/SessionState.hpp"
#include "database/DatabaseManager.hpp"
#include "database/repository/MatchRatingAttributions.hpp"
#include "database/repository/MatchRepository.hpp"

namespace {
    using namespace std::chrono_literals;
    using database::sqlite::Connection;
    using database::sqlite::Statement;
    using namespace database::repository;
    constexpr auto kLocal = "Steam|123";
    constexpr auto kOpponent = "Epic|456";
    constexpr int64_t kReceiptTime = 1'700'000'000'125;
    constexpr SessionTimestamp kStamp{std::chrono::steady_clock::time_point{1s},
                                      std::chrono::system_clock::time_point{std::chrono::milliseconds{kReceiptTime}}};

    SideEffects PlayMatch(SessionCore& core, const std::string& guid) {
        const auto update = TelemetryEvents::ParseWireLine(R"({"Event":"UpdateState","Data":{
            "Game":{"Arena":"stadium_p","PlaylistId":10,"Teams":[{"TeamNum":0,"Score":2},{"TeamNum":1,"Score":1}]},
            "Players":[{"PrimaryId":"Steam|123","Name":"Local","TeamNum":0},
                       {"PrimaryId":"Epic|456","Name":"Opponent","TeamNum":1}]}})");
        if (!update) return {};
        core.Process({TelemetryEvents::MatchCreatedEvent{guid}, kStamp});
        core.Process({*update, kStamp});
        core.Process({TelemetryEvents::RoundStartedEvent{guid}, kStamp});
        core.Process({ProfileResult{
                          .request = {.primaryId = kOpponent, .reason = MMRRequestReason::Roster},
                          .result = {.bestMmr = 1550, .playlistMMRs = {{"1v1", 1180}, {"2v2", 1550}}, .playlistMatches = {{"1v1", 21}, {"2v2", 65}}, .rankVerificationSource = "ServerA"}},
                      kStamp});
        core.Process({ProfileResult{
                          .request = {.primaryId = kLocal, .reason = MMRRequestReason::Roster},
                          .result = {.bestMmr = 1200, .playlistMMRs = {{"1v1", 1200}}, .playlistMatches = {{"1v1", 50}}}},
                      kStamp});
        const SessionTimestamp ended{kStamp.steady + 2s, kStamp.wall + 2s};
        return core.Process({TelemetryEvents::MatchEndedEvent{.matchGuid = guid, .winnerTeam = 0}, ended});
    }

    MatchSaveSnapshot Snapshot(std::string guid) {
        MatchSaveSnapshot snap;
        snap.arenaName = "DFH Stadium";
        snap.matchGuid = std::move(guid);
        snap.playlistId = 10;
        snap.myPrimaryId = kLocal;
        snap.myTeam = 0;
        snap.winnerTeam = 0;
        snap.validResult = true;
        snap.score[0] = 2;
        snap.score[1] = 1;
        snap.ratingCapture = MatchRatingCapture{"generation", 3};
        snap.roster[kLocal] = PlayerData{.primaryId = kLocal, .team = 0, .mmr = 1200};
        snap.roster[kOpponent] = PlayerData{.primaryId = kOpponent, .team = 1, .mmr = 1195};
        return snap;
    }
}

TEST(MatchRatingPersistence, CoreCapturesOwnerOrderAndRosterEvidenceOnWriterQueue) {
    DatabaseManager manager;
    ASSERT_TRUE(manager.Initialize(":memory:"));
    SessionState first(kLocal), second(kLocal);
    SessionCore core(first), restarted(second);
    auto a = PlayMatch(core, "before-restart-a");
    auto b = PlayMatch(core, "before-restart-b");
    auto c = PlayMatch(restarted, "after-restart");
    ASSERT_TRUE(a.saveMatch && b.saveMatch && c.saveMatch);
    manager.AsyncSaveMatch(std::move(a.saveSnapshot));
    manager.AsyncSaveMatch(std::move(b.saveSnapshot));
    manager.AsyncSaveMatch(std::move(c.saveSnapshot));
    manager.StopAndDrain();

    Connection db(manager.GetRawDb(), false);
    Statement matches(db, "SELECT rating_generation, rating_owner, rating_order, playlist_id FROM Matches ORDER BY id;");
    ASSERT_TRUE(matches.Step());
    const auto generation = matches.Get<std::string>(0);
    const auto order = matches.Get<int64_t>(2);
    EXPECT_FALSE(generation.empty());
    EXPECT_EQ(matches.Get<std::string>(1), kLocal);
    EXPECT_GT(order, 0);
    EXPECT_EQ(matches.Get<int>(3), 10);
    ASSERT_TRUE(matches.Step());
    EXPECT_EQ(matches.Get<std::string>(0), generation);
    EXPECT_GT(matches.Get<int64_t>(2), order);
    ASSERT_TRUE(matches.Step());
    EXPECT_NE(matches.Get<std::string>(0), generation);
    EXPECT_EQ(matches.Get<int64_t>(2), order);
    EXPECT_FALSE(matches.Step());

    Statement players(db, "SELECT p.id, p.primary_id, p.mmr FROM MatchPlayers p JOIN Matches m ON m.id = p.match_id "
                          "WHERE m.match_guid = 'before-restart-a' ORDER BY p.id;");
    ASSERT_TRUE(players.Step());
    EXPECT_EQ(players.Get<std::string>(1), kLocal);
    EXPECT_EQ(players.Get<int>(2), 1200);
    const auto local = MatchRatingAttributions::Read(db, players.Get<int64_t>(0));
    ASSERT_TRUE(local);
    EXPECT_EQ(local->ratingKey, "1v1");
    EXPECT_EQ(local->coverage, RatingCoverage::Open);
    EXPECT_EQ(local->pre.state, RatingSideState::Estimated);
    EXPECT_EQ(local->pre.mmr, 1200);
    ASSERT_TRUE(local->pre.evidence);
    EXPECT_EQ(local->pre.evidence->count, 50);
    EXPECT_EQ(local->post.state, RatingSideState::Pending);
    EXPECT_FALSE(local->post.mmr);
    ASSERT_TRUE(players.Step());
    EXPECT_EQ(players.Get<std::string>(1), kOpponent);
    EXPECT_EQ(players.Get<int>(2), 1180);
    const auto opponent = MatchRatingAttributions::Read(db, players.Get<int64_t>(0));
    ASSERT_TRUE(opponent && opponent->pre.evidence);
    EXPECT_EQ(opponent->ratingKey, "1v1");
    EXPECT_FALSE(opponent->segment);
    EXPECT_EQ(opponent->pre.state, RatingSideState::Estimated);
    EXPECT_EQ(opponent->pre.mmr, 1180);
    EXPECT_EQ(opponent->pre.evidence->source, "ServerA");
    EXPECT_EQ(opponent->pre.evidence->count, 21);
    EXPECT_EQ(opponent->pre.evidence->receivedAtMs, kReceiptTime);
    EXPECT_FALSE(opponent->post.mmr);
}

TEST(MatchRepositoryRating, FailureRollsBackMatchRosterStatsAndSidesTogether) {
    DatabaseManager manager;
    ASSERT_TRUE(manager.Initialize(":memory:"));
    Connection db(manager.GetRawDb(), false);
    auto snap = Snapshot("atomic-rating");
    db.Execute(R"(
        CREATE TRIGGER reject_stats BEFORE INSERT ON MatchLocalStats
        BEGIN SELECT RAISE(ABORT, 'forced stats failure'); END;
    )");
    EXPECT_EQ(MatchRepository::SaveMatch(db, snap, true), MatchRepository::SaveOutcome::Failed);
    for (const char* sql : {"SELECT 1 FROM Matches;", "SELECT 1 FROM MatchPlayers;", "SELECT 1 FROM MatchRatingAttributions;",
                            "SELECT 1 FROM MatchPlayerStats;", "SELECT 1 FROM MatchLocalStats;"}) {
        EXPECT_FALSE(Statement(db, sql).Step()) << sql;
    }
    db.Execute("DROP TRIGGER reject_stats;");
    EXPECT_EQ(MatchRepository::SaveMatch(db, snap, true), MatchRepository::SaveOutcome::Inserted);
    EXPECT_TRUE(Statement(db, "SELECT 1 FROM Matches WHERE rating_generation = 'generation';").Step());
    EXPECT_TRUE(Statement(db, "SELECT 1 FROM MatchRatingAttributions WHERE post_state = 0 AND post_mmr IS NULL;").Step());
    EXPECT_TRUE(Statement(db, "SELECT 1 FROM MatchLocalStats;").Step());
}

TEST(MatchRepositoryRating, ProvisionalConfirmationAndDuplicatesKeepAcceptedSidesAndIdentity) {
    DatabaseManager manager;
    ASSERT_TRUE(manager.Initialize(":memory:"));
    Connection db(manager.GetRawDb(), false);
    auto snap = Snapshot("provisional-rating");
    snap.resultPending = true;
    ASSERT_EQ(MatchRepository::SaveMatch(db, snap, true), MatchRepository::SaveOutcome::Inserted);
    db.Execute(R"(
        UPDATE MatchRatingAttributions SET post_state = 2, post_mmr = 1210, coverage = 1,
            post_evidence_json = '{"v":1,"source":"Tracker","receivedAtMs":30,"count":51,"scope":"duel","effectiveFromMs":10,"effectiveToMs":20}'
        WHERE segment IS NOT NULL;
    )");
    snap.ratingCapture = MatchRatingCapture{"must-not-overwrite", 10};
    EXPECT_EQ(MatchRepository::SaveMatch(db, snap, true), MatchRepository::SaveOutcome::Skipped);
    snap.resultPending = false;
    EXPECT_EQ(MatchRepository::SaveMatch(db, snap, true), MatchRepository::SaveOutcome::Confirmed);
    EXPECT_EQ(MatchRepository::SaveMatch(db, snap, true), MatchRepository::SaveOutcome::Skipped);

    Statement match(db, "SELECT rating_generation, rating_owner, rating_order, result_pending FROM Matches;");
    ASSERT_TRUE(match.Step());
    EXPECT_EQ(match.Get<std::string>(0), "generation");
    EXPECT_EQ(match.Get<std::string>(1), kLocal);
    EXPECT_EQ(match.Get<int>(2), 3);
    EXPECT_EQ(match.Get<int>(3), 0);
    EXPECT_FALSE(match.Step());
    Statement local(db, "SELECT p.id, p.mmr FROM MatchPlayers p WHERE p.primary_id = 'Steam|123';");
    ASSERT_TRUE(local.Step());
    const auto side = MatchRatingAttributions::Read(db, local.Get<int64_t>(0));
    ASSERT_TRUE(side);
    EXPECT_EQ(side->post.state, RatingSideState::Observed);
    EXPECT_EQ(side->post.mmr, 1210);
    EXPECT_EQ(local.Get<int>(1), 1200);
    EXPECT_FALSE(local.Step());
}

TEST(MatchRepositoryRating, GuidlessCaptureKeepsMembershipButHasNoAttributions) {
    DatabaseManager manager;
    ASSERT_TRUE(manager.Initialize(":memory:"));
    Connection db(manager.GetRawDb(), false);
    const auto snap = Snapshot("");
    ASSERT_EQ(MatchRepository::SaveMatch(db, snap, true), MatchRepository::SaveOutcome::Inserted);
    EXPECT_TRUE(Statement(db, "SELECT 1 FROM Matches WHERE rating_generation = 'generation' AND rating_order = 3;").Step());
    EXPECT_FALSE(Statement(db, "SELECT 1 FROM MatchRatingAttributions;").Step());
}

TEST(MatchRepositoryRating, ObservedPreRetainsSeparateRosterContext) {
    DatabaseManager manager;
    ASSERT_TRUE(manager.Initialize(":memory:"));
    Connection db(manager.GetRawDb(), false);
    ASSERT_EQ(MatchRepository::SaveMatch(db, Snapshot("roster-context"), true), MatchRepository::SaveOutcome::Inserted);
    Statement player(db, "SELECT id FROM MatchPlayers WHERE primary_id = 'Steam|123';");
    ASSERT_TRUE(player.Step());
    const auto id = player.Get<int64_t>(0);
    db.Execute("DELETE FROM MatchRatingAttributions WHERE segment IS NOT NULL;");

    MatchRatingAttribution row{.ratingKey = "1v1", .segment = "generation:3", .ordinal = 1, .coverage = RatingCoverage::Open, .pre = {.state = RatingSideState::Observed, .mmr = 1209, .evidence = RatingEvidence{.source = "Tracker", .receivedAtMs = 40, .count = 51, .scope = "1v1", .effectiveFromMs = 20, .effectiveToMs = 30, .rosterMmr = 1200, .rosterReceivedAtMs = 25}}};
    MatchRatingAttributions(db).Insert(id, row);
    const auto read = MatchRatingAttributions::Read(db, id);
    ASSERT_TRUE(read && read->pre.evidence);
    EXPECT_EQ(read->pre.mmr, 1209);
    EXPECT_EQ(read->pre.evidence->rosterMmr, 1200);
    EXPECT_EQ(read->pre.evidence->rosterReceivedAtMs, 25);
}
