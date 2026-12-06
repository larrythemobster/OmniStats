#include <gtest/gtest.h>

#include "core/session/SessionCore.hpp"
#include "core/state/LiveMatchStore.hpp"
#include "core/state/SessionState.hpp"
#include "database/DatabaseManager.hpp"
#include "database/repository/MatchRatingAttributions.hpp"
#include "database/repository/MatchRepository.hpp"
#include "database/repository/SessionRepository.hpp"
#include "core/effects/EffectRouter.hpp"
#include "TempDirectory.hpp"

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
                          .result = {.bestMmr = 1200, .playlistMMRs = {{"1v1", 1200}}, .playlistMatches = {{"1v1", 50}}, .counterBuckets = {{"1v1", 10}}}},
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

TEST(MatchRepositoryRating, SpanRollsBackOutcomeAndSharedSidesAndKeepsFirstObservation) {
    DatabaseManager manager;
    ASSERT_TRUE(manager.Initialize(":memory:"));
    Connection db(manager.GetRawDb(), false);
    auto first = Snapshot("first");
    first.resultPending = true;
    ASSERT_EQ(MatchRepository::SaveMatch(db, first, true), MatchRepository::SaveOutcome::Inserted);
    auto second = Snapshot("second");
    second.ratingCapture->order = 4;
    ASSERT_EQ(MatchRepository::SaveMatch(db, second, true), MatchRepository::SaveOutcome::Inserted);

    const auto side = [](int mmr, int count) {
        return RatingSide{.state = RatingSideState::Observed, .mmr = mmr, .evidence = RatingEvidence{.source = "Tracker", .receivedAtMs = count + 5, .count = count, .scope = "1v1", .effectiveFromMs = count, .effectiveToMs = count}};
    };
    std::array writes{
        MatchRatingWrite{*first.ratingCapture, first.matchGuid, kLocal, {.ratingKey = "1v1", .segment = "generation:3", .ordinal = 1, .coverage = RatingCoverage::Covered, .pre = side(1200, 50), .post = side(1211, 51)}, true},
        MatchRatingWrite{*second.ratingCapture, second.matchGuid, kLocal, {.ratingKey = "1v1", .segment = "generation:3", .ordinal = 2, .coverage = RatingCoverage::Covered, .pre = side(1211, 51), .post = side(1220, 52)}, {}},
    };
    db.Execute(R"(
        CREATE TRIGGER reject_second_side BEFORE UPDATE ON MatchRatingAttributions
        WHEN NEW.ordinal = 2 BEGIN SELECT RAISE(ABORT, 'second side failed'); END;
    )");
    EXPECT_FALSE(MatchRepository::ApplyRatingSpan(db, writes));
    EXPECT_TRUE(Statement(db, "SELECT 1 FROM Matches WHERE match_guid = 'first' AND result_pending = 1 AND win IS NULL;").Step());
    EXPECT_FALSE(Statement(db, "SELECT 1 FROM MatchRatingAttributions WHERE post_state = 2;").Step());

    db.Execute("DROP TRIGGER reject_second_side;");
    EXPECT_TRUE(MatchRepository::ApplyRatingSpan(db, writes));
    EXPECT_FALSE(MatchRepository::ApplyRatingSpan(db, writes));
    writes[0].attribution.post = side(1189, 51);
    writes[1].attribution.pre = side(1189, 51);
    EXPECT_FALSE(MatchRepository::ApplyRatingSpan(db, writes));

    Statement saved(db, R"(
        SELECT m.win, m.result_pending, p.mmr, r.pre_mmr, r.post_mmr
        FROM Matches m JOIN MatchPlayers p ON p.match_id = m.id AND p.primary_id = m.rating_owner
        JOIN MatchRatingAttributions r ON r.player_row_id = p.id ORDER BY m.rating_order;
    )");
    ASSERT_TRUE(saved.Step());
    EXPECT_EQ(saved.Get<int>(0), 1);
    EXPECT_EQ(saved.Get<int>(1), 0);
    EXPECT_EQ(saved.Get<int>(2), 1200);
    EXPECT_EQ(saved.Get<int>(4), 1211);
    ASSERT_TRUE(saved.Step());
    EXPECT_EQ(saved.Get<int>(3), 1211);
    EXPECT_EQ(saved.Get<int>(4), 1220);
    EXPECT_FALSE(saved.Step());
}

TEST(MatchRatingPersistence, MixedBackfillsRetainTheirExistingRatingKind) {
    DatabaseManager manager;
    ASSERT_TRUE(manager.Initialize(":memory:"));
    Connection db(manager.GetRawDb(), false);
    auto native = Snapshot("native-in-native");
    native.localRating = MatchRatingAttribution{
        .ratingKey = "1v1", .segment = "generation:3", .ordinal = 1, .coverage = RatingCoverage::Covered, .pre = {RatingSideState::Observed, 1200, RatingEvidence{.source = "Tracker", .receivedAtMs = 50, .count = 50, .scope = "10", .effectiveFromMs = 50, .effectiveToMs = 50}}, .post = {RatingSideState::Observed, 1211, RatingEvidence{.source = "Tracker", .receivedAtMs = 51, .count = 51, .scope = "10", .effectiveFromMs = 51, .effectiveToMs = 51}}};
    native.endedAtUnixMs = kReceiptTime + 2'000;
    ASSERT_EQ(MatchRepository::SaveMatch(db, native, true), MatchRepository::SaveOutcome::Inserted);
    native.matchGuid = "native-in-legacy";
    native.ratingCapture = MatchRatingCapture{"other-generation", 1};
    native.localRating->segment = "other-generation:1";
    ASSERT_EQ(MatchRepository::SaveMatch(db, native, true), MatchRepository::SaveOutcome::Inserted);

    auto legacy = Snapshot("legacy-a");
    legacy.ratingCapture.reset();
    legacy.endedAtUnixMs = kReceiptTime;
    legacy.roster.at(kLocal).mmr = 1000;
    ASSERT_EQ(MatchRepository::SaveMatch(db, legacy, true), MatchRepository::SaveOutcome::Inserted);
    legacy.matchGuid = "legacy-b";
    legacy.endedAtUnixMs += 1'000;
    legacy.roster.at(kLocal).mmr = 980;
    ASSERT_EQ(MatchRepository::SaveMatch(db, legacy, true), MatchRepository::SaveOutcome::Inserted);
    legacy.matchGuid = "legacy-c";
    ASSERT_EQ(MatchRepository::SaveMatch(db, legacy, true), MatchRepository::SaveOutcome::Inserted);

    db.Execute(R"(
        INSERT INTO Sessions (id, account, started_at, ended_at, wins, losses, mmr_change_json,
                              totals_json, source, rating_generation)
        VALUES (1, 'Steam|123', 0, 0, 0, 0, '{}', '{}', 'backfill', 'generation'),
               (2, 'Steam|123', 0, 0, 0, 0, '{"1v1":-7}', '{}', 'backfill', NULL);
        UPDATE Matches SET session_id = 1 WHERE match_guid IN ('native-in-native', 'legacy-a', 'legacy-b');
        UPDATE Matches SET session_id = 2 WHERE match_guid IN ('native-in-legacy', 'legacy-c');
    )");
    ASSERT_TRUE(SessionRepository::RecomputeBackfillSession(db, 1, kLocal));
    ASSERT_TRUE(SessionRepository::RecomputeBackfillSession(db, 2, kLocal));
    const auto nativeRecap = SessionRepository::GetSession(db, 1);
    ASSERT_TRUE(nativeRecap.totals.rating);
    EXPECT_EQ(nativeRecap.totals.rating->ranked, (SessionRating::Change{SessionRating::Status::Complete, 11, 1, 1}));
    const auto legacyRecap = SessionRepository::GetSession(db, 2);
    EXPECT_FALSE(legacyRecap.totals.rating);
    EXPECT_EQ(legacyRecap.NetMmrChange(), -7);
}

class RestartRatingPersistence : public testing::TestWithParam<bool> {};

TEST_P(RestartRatingPersistence, ResumesDestroyedTieAndRepairsOnlyItsGeneration) {
    TempDirectory directory;
    const auto path = (directory.path / "rating-restart.db").string();
    auto capture = Snapshot("frozen-tie");
    capture.endedAtUnixMs = kReceiptTime + 2'000;
    capture.score[0] = capture.score[1] = 1;
    capture.resultPending = true;
    int64_t exact = 0;
    int64_t unrelated = 0;
    {
        auto db = std::make_shared<DatabaseManager>();
        ASSERT_TRUE(db->Initialize(path));
        auto state = std::make_shared<SessionState>(kLocal);
        SessionCore core(*state);
        SideEffects terminal;
        terminal.provisionalSaveSnapshot = capture;
        terminal.pendingDestroyedMatch = PendingDestroyedMatchMmrRefresh{
            .primaryId = kLocal, .name = "Local", .matchGuid = capture.matchGuid, .playlist = "1v1", .localTeam = 0, .score = {1, 1}, .previousMmr = 1200, .previousMatches = 50, .previousMmrIsPlaylistSpecific = true, .destroyedAtUnixMs = capture.endedAtUnixMs, .validCompetitiveMatch = true, .counterScope = {"Tracker", 10}, .previousRankAtMs = kReceiptTime};
        EffectRouter::Route(core.PrepareEffects(std::move(terminal)), db, nullptr, nullptr, nullptr, state);
        db->StopAndDrain();
        if (GetParam()) {
            SessionRecap recap;
            recap.valid = true;
            recap.account = kLocal;
            recap.endedAtUnix = capture.endedAtUnixMs / 1000;
            recap.ratingGeneration = capture.ratingCapture->generation;
            recap.ratingMembers.push_back({capture.ratingCapture->order, kLocal, capture.matchGuid, "1v1", true});
            exact = db->SaveSession(recap);
            ASSERT_GT(exact, 0);
            recap.ratingGeneration = "unrelated-generation";
            recap.ratingMembers.clear();
            recap.endedAtUnix += 60;
            recap.totals.wins = 3;
            unrelated = db->SaveSession(recap);
            ASSERT_GT(unrelated, exact);
        }
        const auto open = db->LoadOpenRatingWork();
        ASSERT_EQ(open.size(), 1u);
        EXPECT_FALSE(open.front().win);
        EXPECT_EQ(open.front().match.matchGuid, capture.matchGuid);
    }
    auto db = std::make_shared<DatabaseManager>();
    ASSERT_TRUE(db->Initialize(path));
    auto state = std::make_shared<SessionState>(kLocal);
    SessionCore core(*state);
    core.ResumeRatingWork(db->LoadOpenRatingWork());
    const auto poll = [&](int mmr, int count, const std::string& source, const std::string& account, const std::string& key) {
        return core.Process({ProfileResult{
                                 {.primaryId = account, .reason = MMRRequestReason::Roster},
                                 {.playlistMMRs = {{key, mmr}}, .playlistMatches = {{key, count}}, .rankVerificationSource = source, .counterBuckets = {{key, key == "1v1" ? 10 : 11}}}},
                             {kStamp.steady + 3s, kStamp.wall + 3s}});
    };
    EXPECT_TRUE(poll(1200, 51, "Tracker", kLocal, "1v1").ratingSpans.empty());
    EXPECT_TRUE(poll(1209, 51, "ServerA", kLocal, "1v1").ratingSpans.empty());
    EXPECT_TRUE(poll(1209, 51, "Tracker", kOpponent, "1v1").ratingSpans.empty());
    EXPECT_TRUE(poll(1209, 51, "Tracker", kLocal, "2v2").ratingSpans.empty());
    auto reply = poll(1209, 51, "Tracker", kLocal, "1v1");
    ASSERT_EQ(reply.ratingSpans.size(), 1u);
    EffectRouter::Route(std::move(reply), db, nullptr, nullptr, nullptr, state);
    EXPECT_TRUE(poll(1189, 51, "Tracker", kLocal, "1v1").ratingSpans.empty());
    db->StopAndDrain();
    EXPECT_TRUE(db->LoadOpenRatingWork().empty());
    const auto sessions = db->ListSessions(kLocal, 0, 10);
    ASSERT_EQ(sessions.size(), GetParam() ? 2u : 1u);
    const auto& repaired = sessions.back();
    EXPECT_EQ(repaired.ratingGeneration, capture.ratingCapture->generation);
    EXPECT_EQ(repaired.totals.wins, 1);
    EXPECT_EQ(repaired.NetMmrChange(), 9);
    if (GetParam()) {
        EXPECT_EQ(repaired.id, exact);
        EXPECT_EQ(sessions.front().id, unrelated);
        EXPECT_EQ(sessions.front().totals.wins, 3);
        EXPECT_FALSE(sessions.front().HasKnownMmrChange());
    }
    EXPECT_EQ(state->liveMatch->GetSnapshot()->sessionTotals.wins, 0);
    Connection raw(db->GetRawDb(), false);
    Statement row(raw, R"(
        SELECT m.win, m.result_pending, m.session_id, p.mmr, r.post_mmr
        FROM Matches m JOIN MatchPlayers p ON p.match_id = m.id AND p.primary_id = m.rating_owner
        JOIN MatchRatingAttributions r ON r.player_row_id = p.id WHERE m.match_guid = 'frozen-tie';
    )");
    ASSERT_TRUE(row.Step());
    EXPECT_EQ(row.Get<int>(0), 1);
    EXPECT_FALSE(row.Get<bool>(1));
    EXPECT_EQ(row.Get<int64_t>(2), repaired.id);
    EXPECT_EQ(row.Get<int>(3), 1200);
    EXPECT_EQ(row.Get<int>(4), 1209);
    EXPECT_FALSE(row.Step());
}

INSTANTIATE_TEST_SUITE_P(MatchRatingPersistence, RestartRatingPersistence, testing::Bool());
