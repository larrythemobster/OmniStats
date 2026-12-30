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
#include "../TestWait.hpp"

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
                          .result = {.bestMmr = 1550, .playlistMMRs = {{"1v1", 1180}, {"2v2", 1550}}, .playlistMatches = {{"1v1", 21}, {"2v2", 65}}, .rankVerificationSource = "ServerA", .observedAtUnixMs = kReceiptTime - 800}},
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
    EXPECT_EQ(opponent->pre.evidence->receivedAtMs, kReceiptTime - 800);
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
    EXPECT_EQ(MatchRepository::SaveMatch(db, snap), MatchRepository::SaveOutcome::Failed);
    for (const char* sql : {"SELECT 1 FROM Matches;", "SELECT 1 FROM MatchPlayers;", "SELECT 1 FROM MatchRatingAttributions;",
                            "SELECT 1 FROM MatchPlayerStats;", "SELECT 1 FROM MatchLocalStats;"}) {
        EXPECT_FALSE(Statement(db, sql).Step()) << sql;
    }
    db.Execute("DROP TRIGGER reject_stats;");
    EXPECT_EQ(MatchRepository::SaveMatch(db, snap), MatchRepository::SaveOutcome::Inserted);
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
    ASSERT_EQ(MatchRepository::SaveMatch(db, snap), MatchRepository::SaveOutcome::Inserted);
    db.Execute(R"(
        UPDATE MatchRatingAttributions SET post_state = 2, post_mmr = 1210, coverage = 1,
            post_evidence_json = '{"v":1,"source":"Tracker","receivedAtMs":30,"count":51,"scope":"duel","effectiveFromMs":10,"effectiveToMs":20}'
        WHERE segment IS NOT NULL;
    )");
    snap.ratingCapture = MatchRatingCapture{"must-not-overwrite", 10};
    EXPECT_EQ(MatchRepository::SaveMatch(db, snap), MatchRepository::SaveOutcome::Skipped);
    snap.resultPending = false;
    EXPECT_EQ(MatchRepository::SaveMatch(db, snap), MatchRepository::SaveOutcome::Confirmed);
    EXPECT_EQ(MatchRepository::SaveMatch(db, snap), MatchRepository::SaveOutcome::Skipped);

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
    ASSERT_EQ(MatchRepository::SaveMatch(db, snap), MatchRepository::SaveOutcome::Inserted);
    EXPECT_TRUE(Statement(db, "SELECT 1 FROM Matches WHERE rating_generation = 'generation' AND rating_order = 3;").Step());
    EXPECT_FALSE(Statement(db, "SELECT 1 FROM MatchRatingAttributions;").Step());
}

TEST(MatchRepositoryRating, ObservedPreRetainsSeparateRosterContext) {
    DatabaseManager manager;
    ASSERT_TRUE(manager.Initialize(":memory:"));
    Connection db(manager.GetRawDb(), false);
    ASSERT_EQ(MatchRepository::SaveMatch(db, Snapshot("roster-context")), MatchRepository::SaveOutcome::Inserted);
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

TEST(MatchRatingPersistence, ClosingBeforeTheFirstRankReplyKeepsAnEstimateThatCanBeReplaced) {
    DatabaseManager manager;
    ASSERT_TRUE(manager.Initialize(":memory:"));
    Connection db(manager.GetRawDb(), false);
    SessionState state(kLocal);
    SessionCore core(state);
    SideEffects terminal;
    terminal.saveMatch = true;
    auto& snap = terminal.saveSnapshot;
    snap = Snapshot("exit-before-reply");
    snap.localMmrNeedsReconciliation = true;
    snap.winnerTeam = 1;
    snap.score[0] = 0;
    snap.score[1] = 1;
    snap.endedAtUnixMs = kReceiptTime + 1000;
    terminal.postMatchMmrRefresh = PostMatchMmrRefresh{
        .primaryId = kLocal, .matchGuid = snap.matchGuid, .playlist = "1v1", .previousMmr = 1200, .previousMatches = 106, .previousMmrIsPlaylistSpecific = true, .won = false, .counterScope = {"Tracker", 10}, .previousRankAtMs = kReceiptTime, .endedAtUnixMs = snap.endedAtUnixMs};
    const auto effects = core.PrepareEffects(std::move(terminal));
    ASSERT_EQ(MatchRepository::SaveMatch(db, effects.saveSnapshot), MatchRepository::SaveOutcome::Inserted);
    auto open = MatchRepository::LoadOpenRatingWork(db);
    ASSERT_EQ(open.size(), 1u);
    const auto delta = MatchRatingDelta(open.front().match.attribution);
    ASSERT_TRUE(delta);
    EXPECT_TRUE(delta->estimated);
    EXPECT_EQ(delta->value, -9);

    SessionState restarted(kLocal);
    SessionCore resumed(restarted);
    resumed.ResumeRatingWork(std::move(open));
    const auto fresh = resumed.Process({ProfileResult{
                                            {.primaryId = kLocal},
                                            {.playlistMMRs = {{"1v1", 1189}}, .playlistMatches = {{"1v1", 107}}, .counterBuckets = {{"1v1", 10}}}},
                                        {kStamp.steady + 3s, kStamp.wall + 3s}});
    ASSERT_EQ(fresh.ratingSpans.size(), 1u);
    ASSERT_TRUE(MatchRepository::ApplyRatingSpan(db, fresh.ratingSpans.front()));
    EXPECT_TRUE(MatchRepository::LoadOpenRatingWork(db).empty());
    EXPECT_TRUE(Statement(db, "SELECT 1 FROM MatchRatingAttributions WHERE post_state=2 AND post_mmr=1189 AND coverage=1;").Step());
}

TEST(MatchRatingPersistence, StartupUsesTheTrackedCounterToCloseSixUnverifiedGamesWithoutANetworkRequest) {
    const std::string id = "Epic|0123456789abcdef0123456789abcdef";
    const auto owner = id + "|0";
    auto db = std::make_shared<DatabaseManager>();
    ASSERT_TRUE(db->Initialize(":memory:"));
    const auto account = TrackedAccounts::FromPrimaryId(id);
    ASSERT_TRUE(account);
    ASSERT_EQ(db->RegisterTrackedAccount(TrackedAccounts::MakeRecord(*account, {}, {}, TrackedAccounts::DiscoverySource::Auto)),
              TrackedAccountInsertResult::Inserted);
    constexpr std::array ratings{1150, 1159, 1169, 1160, 1170, 1179, 1170};
    for (int i = 1; i <= 6; ++i) {
        auto match = Snapshot("restore-" + std::to_string(i));
        match.myPrimaryId = owner;
        match.roster.erase(kLocal);
        match.roster[owner] = PlayerData{.primaryId = owner, .team = 0, .playlists = {{"2v2", ratings[i - 1]}}};
        match.playlistId = 11;
        match.winnerTeam = ratings[i] > ratings[i - 1] ? 0 : 1;
        match.score[0] = match.winnerTeam == 0 ? 2 : 0;
        match.endedAtUnixMs = kReceiptTime + i * 300'000;
        match.ratingCapture->order = i;
        match.localRating = MatchRatingAttribution{
            .ratingKey = "2v2", .segment = "generation:" + std::to_string(i), .ordinal = 1, .coverage = RatingCoverage::Open, .pre = {RatingSideState::Estimated, ratings[i - 1]}, .post = {RatingSideState::Estimated, ratings[i]}};
        if (i == 1) {
            match.localRating->pre = {RatingSideState::Observed, ratings[0],
                                      RatingEvidence{.source = "ServerA", .receivedAtMs = kReceiptTime, .count = 109, .scope = "11", .effectiveFromMs = kReceiptTime, .effectiveToMs = kReceiptTime}};
        }
        ASSERT_TRUE(db->SaveMatch(match, std::nullopt));
    }
    ASSERT_EQ(db->BackfillSessions({.preferredAccount = owner}), 1);
    const auto sessions = db->ListSessions(owner, 0, 10);
    ASSERT_EQ(sessions.size(), 1u);
    EXPECT_FALSE(sessions.front().HasKnownMmrChange());
    ASSERT_TRUE(db->SaveTrackedAccountRanks(id, {{"2v2", 1170, {}, 115, "OmniStats API"}}, kReceiptTime / 1000 + 1900));
    auto state = std::make_shared<SessionState>(owner);
    SessionCoreThread thread(state, db);
    thread.Start();
    EXPECT_TRUE(WaitForTestCondition([&] { return db->LoadOpenRatingWork().empty(); }));
    thread.Stop();
    db->StopAndDrain();
    const auto updated = db->GetSession(sessions.front().id);
    ASSERT_TRUE(updated.HasKnownMmrChange());
    EXPECT_EQ(updated.NetMmrChange(), 20);
    EXPECT_EQ(updated.totals.wins, 4);
    EXPECT_EQ(updated.totals.losses, 2);
    ASSERT_EQ(updated.ratingMembers.size(), 6u);
    for (size_t i = 0; i < updated.ratingMembers.size(); ++i) {
        const auto& facts = updated.ratingMembers[i].attribution;
        ASSERT_TRUE(facts);
        EXPECT_EQ(facts->pre.mmr, ratings[i]);
        EXPECT_EQ(facts->post.mmr, ratings[i + 1]);
        EXPECT_EQ(facts->post.state, i == 5 ? RatingSideState::Observed : RatingSideState::Estimated);
    }
    EXPECT_EQ(updated.ratingMembers.back().attribution->post.evidence->count, 115);
    EXPECT_EQ(state->liveMatch->GetSnapshot()->sessionTotals.wins, 0);
}

TEST(MatchRepositoryRating, DelayedCounterKeepsEachLossOnItsOwnBoundary) {
    DatabaseManager manager;
    ASSERT_TRUE(manager.Initialize(":memory:"));
    Connection db(manager.GetRawDb(), false);
    SessionState state(kLocal);
    SessionCore core(state);
    const auto save = [&](int order, int mmr, int count, bool won) {
        SideEffects terminal;
        terminal.saveMatch = true;
        auto& snap = terminal.saveSnapshot;
        snap = Snapshot("game-" + std::to_string(order));
        snap.playlistId = 11;
        snap.ratingCapture->order = order;
        snap.endedAtUnixMs = kReceiptTime + order * 1000;
        snap.winnerTeam = won ? 0 : 1;
        snap.score[0] = won ? 2 : 0;
        auto& local = snap.roster.at(kLocal);
        local.playlists["2v2"] = mmr;
        local.playlistMatches["2v2"] = count;
        local.rankVerificationSource = "ServerA";
        local.rankReceivedAtMs = snap.endedAtUnixMs - 500;
        terminal.postMatchMmrRefresh = PostMatchMmrRefresh{
            .primaryId = kLocal, .matchGuid = snap.matchGuid, .playlist = "2v2", .previousMmr = mmr, .previousMatches = count, .previousMmrIsPlaylistSpecific = true, .won = won, .provisionalImmediately = order == 2, .counterScope = {"ServerA", 11}, .previousRankAtMs = local.rankReceivedAtMs, .endedAtUnixMs = snap.endedAtUnixMs};
        const auto effects = core.PrepareEffects(std::move(terminal));
        ASSERT_EQ(MatchRepository::SaveMatch(db, effects.saveSnapshot), MatchRepository::SaveOutcome::Inserted);
    };
    const auto publish = [&](int mmr, int count, int order) {
        const auto elapsed = std::chrono::milliseconds{order * 1000 + 100};
        const auto reply = core.Process({ProfileResult{
                                             {.primaryId = kLocal, .reason = MMRRequestReason::Roster},
                                             {.playlistMMRs = {{"2v2", mmr}}, .playlistMatches = {{"2v2", count}}, .rankVerificationSource = "ServerA", .counterBuckets = {{"2v2", 11}}, .observedAtUnixMs = kReceiptTime + elapsed.count()}},
                                         {kStamp.steady + elapsed, kStamp.wall + elapsed}});
        ASSERT_EQ(reply.ratingSpans.size(), 1u);
        const auto& span = reply.ratingSpans.front();
        ASSERT_TRUE(MatchRepository::ApplyRatingSpan(db, span));
        EXPECT_FALSE(MatchRepository::ApplyRatingSpan(db, span));
    };

    save(1, 1213, 70, true);
    publish(1222, 71, 1);
    save(2, 1222, 71, false);
    save(3, 1222, 71, false);
    publish(1203, 73, 3);
    save(4, 1203, 73, false);
    publish(1194, 74, 4);

    const auto graph = state.liveMatch->GetSnapshot()->sessionGraph;
    const auto* series = graph->FindPlaylist("2v2");
    ASSERT_NE(series, nullptr);
    ASSERT_EQ(series->raw.size(), 4u);
    Statement players(db, R"(
        SELECT p.id, p.mmr FROM Matches m JOIN MatchPlayers p ON p.match_id = m.id AND p.primary_id = m.rating_owner
        ORDER BY m.rating_order;
    )");
    constexpr std::array path{1213, 1222, 1213, 1203, 1194};
    for (int i = 0; i < 4; ++i) {
        SCOPED_TRACE(i);
        ASSERT_TRUE(players.Step());
        const auto row = MatchRatingAttributions::Read(db, players.Get<int64_t>(0));
        ASSERT_TRUE(row);
        EXPECT_EQ(row->segment, "generation:1");
        EXPECT_EQ(row->ordinal, i + 1);
        EXPECT_EQ(row->coverage, RatingCoverage::Covered);
        EXPECT_EQ(row->pre.mmr, path[i]);
        EXPECT_EQ(row->post.mmr, path[i + 1]);
        EXPECT_EQ(row->pre.state, i == 2 ? RatingSideState::Estimated : RatingSideState::Observed);
        EXPECT_EQ(row->post.state, i == 1 ? RatingSideState::Estimated : RatingSideState::Observed);
        const auto delta = MatchRatingDelta(*row);
        ASSERT_TRUE(delta);
        EXPECT_EQ(delta->value, path[i + 1] - path[i]);
        EXPECT_EQ(delta->estimated, i == 1 || i == 2);
        EXPECT_EQ(series->raw[i].matchDelta, delta->value);
        EXPECT_EQ(series->raw[i].deltaEstimated, delta->estimated);
        if (i == 2) {
            EXPECT_EQ(players.Get<int>(1), 1222);
            ASSERT_TRUE(row->pre.evidence);
            const auto& sample = *row->pre.evidence;
            EXPECT_EQ(sample.source, "ServerA");
            EXPECT_EQ(sample.count, 71);
            EXPECT_TRUE(sample.scope.empty());
            EXPECT_EQ(sample.receivedAtMs, kReceiptTime + 2500);
            EXPECT_EQ(sample.rosterMmr, 1222);
            EXPECT_EQ(sample.rosterReceivedAtMs, sample.receivedAtMs);
        }
    }
}

TEST(MatchRepositoryRating, AStaleRosterCannotFillAnUnexplainedGapInTheRecordedPath) {
    DatabaseManager manager;
    ASSERT_TRUE(manager.Initialize(":memory:"));
    Connection db(manager.GetRawDb(), false);
    MmrReconciler reconciler;
    for (int i = 0; i < 2; ++i) {
        auto snap = Snapshot(i == 0 ? "win" : "loss");
        snap.ratingCapture->order = i + 1;
        snap.winnerTeam = i;
        snap.endedAtUnixMs = kReceiptTime + 1000 * (i + 1);
        auto& player = snap.roster.at(kLocal);
        player.playlists["1v1"] = 1200;
        player.playlistMatches["1v1"] = 50;
        player.rankVerificationSource = "Tracker";
        player.rankReceivedAtMs = kReceiptTime;
        reconciler.EnqueuePostMatch(kLocal, snap.matchGuid, "1v1", 1200, 50, true, i == 0, 1,
                                    {"Tracker", 10}, kReceiptTime, snap.endedAtUnixMs);
        reconciler.SetCapture(snap.matchGuid, snap.ratingCapture);
        snap.localRating = reconciler.GetRecord(snap.matchGuid)->attribution;
        ASSERT_EQ(MatchRepository::SaveMatch(db, snap), MatchRepository::SaveOutcome::Inserted);
    }
    const auto reply = reconciler.ReconcileTrackerResponse(
        {.primaryId = kLocal, .matchGuid = "loss", .playlist = "1v1"}, 1215, 52, {}, 1, kLocal, false, true,
        {}, {"Tracker", 10}, kReceiptTime + 3000);
    ASSERT_EQ(reply.span.size(), 2u);
    ASSERT_TRUE(MatchRepository::ApplyRatingSpan(db, reply.span));
    Statement player(db, "SELECT p.id, p.mmr FROM MatchPlayers p JOIN Matches m ON m.id=p.match_id "
                         "WHERE m.match_guid='loss' AND p.primary_id=m.rating_owner;");
    ASSERT_TRUE(player.Step());
    EXPECT_EQ(player.Get<int>(1), 1200);
    const auto stored = MatchRatingAttributions::Read(db, player.Get<int64_t>(0));
    ASSERT_TRUE(stored);
    EXPECT_EQ(stored->post.mmr, 1215);
    EXPECT_EQ(stored->post.state, RatingSideState::Observed);
    EXPECT_FALSE(MatchRatingDelta(*stored));
}

TEST(MatchRepositoryRating, SpanRollsBackOutcomeAndSharedSidesAndKeepsFirstObservation) {
    DatabaseManager manager;
    ASSERT_TRUE(manager.Initialize(":memory:"));
    Connection db(manager.GetRawDb(), false);
    auto first = Snapshot("first");
    first.resultPending = true;
    ASSERT_EQ(MatchRepository::SaveMatch(db, first), MatchRepository::SaveOutcome::Inserted);
    auto second = Snapshot("second");
    second.ratingCapture->order = 4;
    ASSERT_EQ(MatchRepository::SaveMatch(db, second), MatchRepository::SaveOutcome::Inserted);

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

namespace {
    void SaveMixedLegacy(Connection& db, const std::string& guid, int mmr, int64_t offset) {
        auto snap = Snapshot(guid);
        snap.ratingCapture.reset();
        snap.endedAtUnixMs = kReceiptTime + offset;
        snap.roster.at(kLocal).mmr = mmr;
        ASSERT_EQ(MatchRepository::SaveMatch(db, snap), MatchRepository::SaveOutcome::Inserted);
    }

    void SaveMixedNative(Connection& db, const std::string& guid, int before, int after, int order,
                         RatingSideState state = RatingSideState::Observed) {
        auto snap = Snapshot(guid);
        snap.endedAtUnixMs = kReceiptTime + 1000 * order;
        snap.ratingCapture = MatchRatingCapture{"generation", order};
        snap.roster.at(kLocal).mmr = 1800;
        auto evidence = [](int count) {
            return RatingEvidence{.source = "Tracker", .receivedAtMs = count, .count = count, .scope = "10", .effectiveFromMs = count, .effectiveToMs = count};
        };
        snap.localRating = MatchRatingAttribution{
            .ratingKey = "1v1", .segment = "generation:1", .ordinal = order, .coverage = state == RatingSideState::Observed ? RatingCoverage::Covered : RatingCoverage::Open, .pre = {RatingSideState::Observed, before, evidence(50 + order)}, .post = state == RatingSideState::Observed ? RatingSide{state, after, evidence(51 + order)} : RatingSide{state, state == RatingSideState::Estimated ? std::optional<int>(after) : std::nullopt, {}}};
        ASSERT_EQ(MatchRepository::SaveMatch(db, snap), MatchRepository::SaveOutcome::Inserted);
    }
}

TEST(MatchRatingPersistence, MixedBackfillUsesLegacyAndObservedNativePosts) {
    DatabaseManager manager;
    ASSERT_TRUE(manager.Initialize(":memory:"));
    Connection db(manager.GetRawDb(), false);
    SaveMixedLegacy(db, "legacy-a", 1200, 0);
    SaveMixedLegacy(db, "legacy-b", 1211, 1000);
    SaveMixedLegacy(db, "legacy-c", 1225, 2000);
    SaveMixedNative(db, "native-a", 1225, 1230, 3);
    SaveMixedNative(db, "native-b", 1230, 1234, 4);
    SaveMixedNative(db, "estimate", 1234, 1500, 5, RatingSideState::Estimated);
    SaveMixedNative(db, "unknown", 1234, 1500, 6, RatingSideState::Pending);
    db.Execute(R"(
        INSERT INTO Sessions (id, account, started_at, ended_at, wins, losses, mmr_change_json,
                              totals_json, source, rating_generation)
        VALUES (1, 'Steam|123', 0, 0, 0, 0, '{}', '{}', 'backfill', 'generation');
        UPDATE Matches SET session_id = 1;
    )");
    ASSERT_TRUE(SessionRepository::RecomputeBackfillSession(db, 1, kLocal));
    const auto recap = SessionRepository::GetSession(db, 1);
    EXPECT_TRUE(recap.ratingIncludesLegacy);
    EXPECT_FALSE(recap.totals.rating);
    EXPECT_TRUE(recap.HasKnownMmrChange());
    EXPECT_EQ(recap.NetMmrChange(), 34);
    EXPECT_EQ(recap.totals.mmrChangeByPlaylist.at("1v1"), 34);
    Statement stored(db, R"(SELECT json_extract(mmr_change_json, '$."1v1"'),
                                    json_extract(totals_json, '$.ratingIncludesLegacy')
                             FROM Sessions WHERE id = 1;)");
    ASSERT_TRUE(stored.Step());
    EXPECT_EQ(stored.Get<int>(0), 34);
    EXPECT_TRUE(stored.Get<bool>(1));
}

TEST(MatchRatingPersistence, OldSavedSessionIncludesNativeMatchLinkedLater) {
    DatabaseManager manager;
    ASSERT_TRUE(manager.Initialize(":memory:"));
    Connection db(manager.GetRawDb(), false);
    SaveMixedLegacy(db, "legacy-a", 1200, 0);
    SaveMixedLegacy(db, "legacy-b", 1225, 1000);
    db.Execute(R"(
        INSERT INTO Sessions (id, account, started_at, ended_at, wins, losses, mmr_change_json,
                              totals_json, source)
        VALUES (1, 'Steam|123', 0, 0, 2, 0, '{"1v1":25}', '{}', 'live');
        UPDATE Matches SET session_id = 1;
    )");
    EXPECT_EQ(SessionRepository::GetSession(db, 1).NetMmrChange(), 25);
    EXPECT_TRUE(SessionRepository::GetSession(db, 1).ratingIncludesLegacy);
    SaveMixedNative(db, "native-a", 1225, 1234, 3);
    int64_t earliest = 0, latest = 0;
    SessionRepository::LinkSessionMatches(db, 1, kLocal, 0, 0, {"native-a"}, 3, earliest, latest);
    {
        Statement stored(db, R"(SELECT json_extract(mmr_change_json, '$."1v1"'),
                                        json_extract(totals_json, '$.ratingIncludesLegacy')
                                 FROM Sessions WHERE id = 1;)");
        ASSERT_TRUE(stored.Step());
        EXPECT_EQ(stored.Get<int>(0), 34);
        EXPECT_TRUE(stored.Get<bool>(1));
    }
    EXPECT_EQ(SessionRepository::GetSession(db, 1).NetMmrChange(), 34);
    SaveMixedNative(db, "native-b", 1234, 1243, 4, RatingSideState::Pending);
    SessionRepository::LinkSessionMatches(db, 1, kLocal, 0, 0, {"native-b"}, 4, earliest, latest);
    EXPECT_EQ(SessionRepository::GetSession(db, 1).NetMmrChange(), 34);
    Statement row(db, R"(SELECT p.id FROM MatchPlayers p JOIN Matches m ON m.id = p.match_id
                          WHERE m.match_guid = 'native-b' AND p.primary_id = 'Steam|123';)");
    ASSERT_TRUE(row.Step());
    auto accepted = MatchRatingAttributions::Read(db, row.Get<int64_t>(0));
    ASSERT_TRUE(accepted);
    row.Reset();
    accepted->coverage = RatingCoverage::Covered;
    accepted->post = {RatingSideState::Observed, 1243,
                      RatingEvidence{.source = "Tracker", .receivedAtMs = 55, .count = 55, .scope = "10", .effectiveFromMs = 55, .effectiveToMs = 55}};
    const std::array span{MatchRatingWrite{MatchRatingCapture{"generation", 4}, "native-b", kLocal, *accepted}};
    ASSERT_TRUE(MatchRepository::ApplyRatingSpan(db, span));
    int matchReads = 0;
    sqlite3_trace_v2(db.Handle(), SQLITE_TRACE_STMT, [](unsigned, void* count, void*, void* sql) -> int {
        if (std::string_view(static_cast<const char*>(sql)).find("FROM Matches") != std::string_view::npos)
            ++*static_cast<int*>(count);
        return 0; }, &matchReads);
    const auto sessions = SessionRepository::ListSessions(db, kLocal);
    sqlite3_trace_v2(db.Handle(), 0, nullptr, nullptr);
    ASSERT_EQ(sessions.size(), 1u);
    EXPECT_EQ(matchReads, 0);
    EXPECT_EQ(sessions.front().NetMmrChange(), 43);
    const auto recap = SessionRepository::GetSession(db, 1);
    EXPECT_TRUE(recap.ratingIncludesLegacy);
    EXPECT_FALSE(recap.totals.rating);
    EXPECT_TRUE(recap.HasKnownMmrChange());
    EXPECT_EQ(recap.NetMmrChange(), 43);
    EXPECT_EQ(recap.totals.mmrChangeByPlaylist.at("1v1"), 43);
    Statement stored(db, R"(SELECT json_extract(mmr_change_json, '$."1v1"'),
                                    json_extract(totals_json, '$.ratingIncludesLegacy')
                             FROM Sessions WHERE id = 1;)");
    ASSERT_TRUE(stored.Step());
    EXPECT_EQ(stored.Get<int>(0), 43);
    EXPECT_TRUE(stored.Get<bool>(1));
}

class RestartRatingPersistence : public testing::TestWithParam<bool> {};

TEST_P(RestartRatingPersistence, ResumesDestroyedTieAndRepairsOnlyItsGeneration) {
    TempDirectory directory;
    const auto path = (directory.path / "rating-restart.db").string();
    auto capture = Snapshot("frozen-tie");
    capture.endedAtUnixMs = kReceiptTime + 2'000;
    capture.score[0] = capture.score[1] = 2;
    capture.roster.at(kLocal).goals = 2;
    capture.roster.at(kLocal).saves = 3;
    capture.roster.at(kLocal).maxGoalSpeed = 84;
    capture.roster.at(kLocal).fastestGoalTime = 8;
    capture.localStats.boostPickedUpSelf = 120;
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
            .primaryId = kLocal, .name = "Local", .matchGuid = capture.matchGuid, .playlist = "1v1", .localTeam = 0, .score = {2, 2}, .previousMmr = 1200, .previousMatches = 50, .previousMmrIsPlaylistSpecific = true, .destroyedAtUnixMs = capture.endedAtUnixMs, .validCompetitiveMatch = true, .counterScope = {"Tracker", 10}, .previousRankAtMs = kReceiptTime};
        EffectRouter::Route(core.PrepareEffects(std::move(terminal)), db, nullptr, nullptr, nullptr, state);
        db->StopAndDrain();
        if (GetParam()) {
            SessionRecap recap;
            recap.valid = true;
            recap.account = kLocal;
            recap.endedAtUnix = capture.endedAtUnixMs / 1000;
            recap.ratingGeneration = capture.ratingCapture->generation;
            recap.totals.savesTotal = 12;
            recap.totals.maxGoalSpeed = 105;
            recap.totals.maxGoalSpeedSelf = 90;
            recap.totals.fastestGoalTimeSelf = 14;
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
    const auto duplicate = reply.ratingSpans.front();
    EffectRouter::Route(std::move(reply), db, nullptr, nullptr, nullptr, state);
    EXPECT_TRUE(poll(1189, 51, "Tracker", kLocal, "1v1").ratingSpans.empty());
    db->StopAndDrain();
    EXPECT_TRUE(db->LoadOpenRatingWork().empty());
    Connection raw(db->GetRawDb(), false);
    EXPECT_FALSE(MatchRepository::ApplyRatingSpan(raw, duplicate));
    const auto sessions = db->ListSessions(kLocal, 0, 10);
    ASSERT_EQ(sessions.size(), GetParam() ? 2u : 1u);
    const auto& repaired = sessions.back();
    EXPECT_EQ(repaired.ratingGeneration, capture.ratingCapture->generation);
    EXPECT_EQ(repaired.totals.wins, 1);
    EXPECT_EQ(repaired.totals.goals, 2);
    EXPECT_EQ(repaired.totals.saves, 3);
    EXPECT_EQ(repaired.totals.boostPickedUp, 120);
    EXPECT_EQ(repaired.totals.fastestGoalTimeSelf, 8);
    EXPECT_EQ(repaired.totals.maxGoalSpeedSelf, GetParam() ? 90 : 84);
    EXPECT_EQ(repaired.gamemodes.at("1v1").total, 1);
    EXPECT_EQ(repaired.NetMmrChange(), 9);
    if (GetParam()) {
        EXPECT_EQ(repaired.totals.savesTotal, 12);
        EXPECT_EQ(repaired.totals.maxGoalSpeed, 105);
        EXPECT_EQ(sessions.front().totals.goals, 0);
        EXPECT_EQ(repaired.id, exact);
        EXPECT_EQ(sessions.front().id, unrelated);
        EXPECT_EQ(sessions.front().totals.wins, 3);
        EXPECT_FALSE(sessions.front().HasKnownMmrChange());
    }
    EXPECT_EQ(state->liveMatch->GetSnapshot()->sessionTotals.wins, 0);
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
