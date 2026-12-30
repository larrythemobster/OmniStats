#include "../TestWait.hpp"
#include "TempDirectory.hpp"
#include "core/effects/EffectRouter.hpp"
#include "database/DatabaseManager.hpp"
#include "database/sqlite/Statement.hpp"
#include <gtest/gtest.h>
#include <atomic>
#include <chrono>
#include <future>

namespace {
    using namespace std::chrono_literals;
    using namespace database::repository;
    using database::sqlite::Connection;
    using database::sqlite::Statement;
    using Milestone = TelemetryManager::Milestone;
    constexpr auto kOwner = "Steam|owner";
    constexpr auto kBlockInsert = "CREATE TRIGGER block_save BEFORE INSERT ON Matches BEGIN SELECT RAISE(ABORT, 'full'); END;";
    constexpr auto kBlockResult = "CREATE TRIGGER block_result BEFORE UPDATE OF win ON Matches BEGIN SELECT RAISE(ABORT, 'full'); END;";

    MatchSaveSnapshot Pending(std::string guid = "pending") {
        MatchSaveSnapshot match;
        match.matchGuid = std::move(guid);
        match.arenaName = "DFH Stadium";
        match.playlistId = 11;
        match.myPrimaryId = kOwner;
        match.myTeam = 0;
        match.winnerTeam = 1;
        match.validResult = true;
        match.resultPending = true;
        match.endedAtUnixMs = 1'700'000'000'125;
        match.score[0] = 1;
        match.score[1] = 2;
        match.roster[kOwner] = PlayerData{.primaryId = kOwner, .name = "Owner", .team = 0, .goals = 1, .score = 340};
        match.localStats.boostPickedUpSelf = 130;
        match.ratingCapture = MatchRatingCapture{"generation", 1};
        match.localRating = MatchRatingAttribution{.ratingKey = "2v2", .segment = "generation:1", .ordinal = 1, .coverage = RatingCoverage::Open, .pendingOutcomeJson = R"({"v":1,"disappeared":false})"};
        return match;
    }

    MatchRatingWrite ConfirmLoss(const MatchSaveSnapshot& match) {
        auto facts = *match.localRating;
        facts.coverage = RatingCoverage::Covered;
        facts.pendingOutcomeJson.reset();
        const auto observed = [](int mmr, int count) {
            return RatingSide{RatingSideState::Observed, mmr, RatingEvidence{.source = "Tracker", .receivedAtMs = count, .count = count, .scope = "11", .effectiveFromMs = count, .effectiveToMs = count}};
        };
        facts.pre = observed(1200, 50);
        facts.post = observed(1191, 51);
        return {*match.ratingCapture, match.matchGuid, kOwner, std::move(facts), false, false, match.endedAtUnixMs, false};
    }

    void RouteConfirmation(const std::shared_ptr<DatabaseManager>& db) {
        SideEffects effects;
        effects.provisionalSaveSnapshot = Pending();
        effects.saveMatch = true;
        effects.saveSnapshot = *effects.provisionalSaveSnapshot;
        effects.saveSnapshot.resultPending = false;
        effects.ratingSpans.push_back({ConfirmLoss(effects.saveSnapshot)});
        EffectRouter::Route(std::move(effects), db, nullptr, nullptr);
    }

    bool WriterBarrier(DatabaseManager& db) {
        auto done = std::make_shared<std::promise<void>>();
        auto ready = done->get_future();
        db.AsyncAfterQueuedSaves([done] { done->set_value(); });
        return ready.wait_for(3s) == std::future_status::ready;
    }

    void CheckLoss(DatabaseManager& db) {
        Statement saved(db.GetRawDb(), R"(
            SELECT m.id, m.result_pending, m.win, r.post_mmr, p.score, s.boost_collected
            FROM Matches m JOIN MatchPlayers owner ON owner.match_id = m.id AND owner.primary_id = m.rating_owner
            JOIN MatchRatingAttributions r ON r.player_row_id = owner.id
            JOIN MatchPlayerStats p ON p.match_id = m.id AND p.primary_id = owner.primary_id
            JOIN MatchLocalStats s ON s.match_id = m.id;
        )");
        ASSERT_TRUE(saved.Step());
        EXPECT_EQ(saved.Get<int64_t>(0), db.FirstRecordedMatchId());
        EXPECT_FALSE(saved.Get<bool>(1));
        EXPECT_EQ(saved.Get<std::optional<bool>>(2), false);
        EXPECT_EQ(saved.Get<int>(3), 1191);
        EXPECT_EQ(saved.Get<int>(4), 340);
        EXPECT_EQ(saved.Get<int>(5), 130);
        EXPECT_FALSE(saved.Step());
        EXPECT_TRUE(db.LoadOpenRatingWork().empty());
    }
}

TEST(DurableMatchSaves, HiddenWriterRetriesCaptureThenCorrectionWithoutAnInterfaceTick) {
    auto db = std::make_shared<DatabaseManager>();
    ASSERT_TRUE(db->Initialize(":memory:"));
    auto telemetry = std::make_shared<TelemetryManager>();
    db->SetTelemetryManager(telemetry);
    Connection raw(db->GetRawDb(), false);
    raw.Execute(kBlockInsert);
    raw.Execute(kBlockResult);
    RouteConfirmation(db);
    ASSERT_TRUE(WriterBarrier(*db));
    EXPECT_FALSE(db->HasRecordedMatch());
    EXPECT_FALSE(telemetry->HasMilestone(Milestone::FirstMatchTracked));
    EXPECT_GT(db->UnsavedMatchCount(), 0);

    raw.Execute("DROP TRIGGER block_save;");
    db->AsyncRetryUnsavedMatches();
    ASSERT_TRUE(WriterBarrier(*db));
    EXPECT_TRUE(Statement(raw, "SELECT 1 FROM Matches WHERE result_pending = 1 AND win IS NULL;").Step());
    EXPECT_GT(db->UnsavedMatchCount(), 0);
    EXPECT_TRUE(telemetry->HasMilestone(Milestone::FirstMatchTracked));
    EXPECT_FALSE(telemetry->HasMilestone(Milestone::FirstMatchConfirmed));
    EXPECT_FALSE(db->HasRecordedMatch());

    raw.Execute("DROP TRIGGER block_result;");
    ASSERT_TRUE(WaitForTestCondition([&] { return db->UnsavedMatchCount() == 0; }));
    EXPECT_TRUE(telemetry->HasMilestone(Milestone::FirstMatchConfirmed));
    db->AsyncApplyRatingSpan({ConfirmLoss(Pending())});
    db->StopAndDrain();
    EXPECT_EQ(db->UnsavedMatchCount(), 0);
    CheckLoss(*db);
}

TEST(DurableMatchSaves, ReopensBlockedCaptureAndRatingOfflineWithoutReplayingThemTwice) {
    TempDirectory temp;
    const auto path = (temp.path / "matches.db").string();
    {
        auto db = std::make_shared<DatabaseManager>();
        ASSERT_TRUE(db->Initialize(path));
        Connection(db->GetRawDb(), false).Execute(kBlockInsert);
        RouteConfirmation(db);
        db->AsyncRetryUnsavedMatches();
        db->StopAndDrain();
        ASSERT_GT(db->UnsavedMatchCount(), 0);
        EXPECT_FALSE(db->HasRecordedMatch());
    }
    Connection::Open(path).Execute("DROP TRIGGER block_save;");
    {
        DatabaseManager db;
        ASSERT_TRUE(db.Initialize(path)) << db.InitializationError();
        auto telemetry = std::make_shared<TelemetryManager>();
        db.SetTelemetryManager(telemetry);
        db.StopAndDrain();
        EXPECT_EQ(db.UnsavedMatchCount(), 0);
        EXPECT_TRUE(telemetry->HasMilestone(Milestone::FirstMatchTracked));
        EXPECT_TRUE(telemetry->HasMilestone(Milestone::FirstMatchConfirmed));
        CheckLoss(db);
    }
    DatabaseManager reopened;
    ASSERT_TRUE(reopened.Initialize(path));
    auto nextLaunch = std::make_shared<TelemetryManager>();
    reopened.SetTelemetryManager(nextLaunch);
    reopened.StopAndDrain();
    EXPECT_FALSE(nextLaunch->HasMilestone(Milestone::FirstMatchTracked));
    EXPECT_FALSE(nextLaunch->HasMilestone(Milestone::FirstMatchConfirmed));
    CheckLoss(reopened);
}

TEST(DurableMatchSaves, RecapWritesCannotOvertakeAnUncommittedResultAcrossRestart) {
    TempDirectory temp;
    const auto path = (temp.path / "recap.db").string();
    {
        DatabaseManager db;
        ASSERT_TRUE(db.Initialize(path));
        Connection raw(db.GetRawDb(), false);
        raw.Execute(kBlockInsert);
        const auto match = Pending();
        SessionRecap recap;
        recap.valid = true;
        recap.account = kOwner;
        recap.endedAtUnix = match.endedAtUnixMs / 1000;
        recap.ratingGeneration = match.ratingCapture->generation;
        recap.ratingMembers.push_back({1, kOwner, match.matchGuid, "2v2", true});
        db.AsyncSaveMatch(match, std::nullopt);
        db.AsyncSaveSession(recap, {});
        db.AsyncApplyRatingSpan({ConfirmLoss(match)});
        recap.ratingMembers.front().outcomePending = false;
        recap.totals.losses = 1;
        recap.totals.goals = 1;
        recap.totals.savesTotal = 6;
        db.AsyncUpdateSession(recap, {});
        db.StopAndDrain();
        EXPECT_FALSE(Statement(raw, "SELECT 1 FROM Sessions;").Step());
    }
    Connection::Open(path).Execute("DROP TRIGGER block_save;");
    DatabaseManager db;
    ASSERT_TRUE(db.Initialize(path)) << db.InitializationError();
    db.StopAndDrain();
    CheckLoss(db);
    auto sessions = db.ListSessions(kOwner);
    ASSERT_EQ(sessions.size(), 1u);
    EXPECT_EQ(sessions.front().totals.losses, 1);
    EXPECT_EQ(sessions.front().totals.goals, 1);
    EXPECT_EQ(sessions.front().totals.savesTotal, 6);
    EXPECT_EQ(sessions.front().NetMmrChange(), -9);
}

TEST(DurableMatchSaves, ConfirmingAnAlreadyCountedLiveMemberDoesNotDoubleItsStats) {
    DatabaseManager db;
    ASSERT_TRUE(db.Initialize(":memory:"));
    const auto match = Pending();
    ASSERT_TRUE(db.SaveMatch(match, std::nullopt));
    SessionRecap recap;
    recap.valid = true;
    recap.account = kOwner;
    recap.endedAtUnix = match.endedAtUnixMs / 1000;
    recap.ratingGeneration = match.ratingCapture->generation;
    recap.ratingMembers.push_back({1, kOwner, match.matchGuid, "2v2", false});
    recap.totals.losses = 1;
    recap.totals.goals = 1;
    const auto id = db.SaveSession(recap);
    ASSERT_GT(id, 0);
    db.AsyncApplyRatingSpan({ConfirmLoss(match)});
    db.StopAndDrain();
    const auto saved = db.GetSession(id);
    EXPECT_EQ(saved.totals.losses, 1);
    EXPECT_EQ(saved.totals.goals, 1);
    EXPECT_EQ(saved.NetMmrChange(), -9);
}

TEST(DurableMatchSaves, ManualDecisionNotifiesOnlyAfterCommitAndOnlyForTheRecorder) {
    std::atomic<int> committed{0};
    DatabaseManager db;
    ASSERT_TRUE(db.Initialize(":memory:"));
    auto telemetry = std::make_shared<TelemetryManager>();
    db.SetTelemetryManager(telemetry);
    auto match = Pending();
    match.roster["Epic|teammate"] = PlayerData{.primaryId = "Epic|teammate", .name = "Teammate", .team = 0};
    ASSERT_TRUE(db.SaveMatch(match));
    Connection raw(db.GetRawDb(), false);
    Statement saved(raw, "SELECT id FROM Matches;");
    ASSERT_TRUE(saved.Step());
    const auto id = saved.Get<int64_t>(0);
    saved.Reset();
    std::string error;
    EXPECT_FALSE(db.SetMatchResult(id, "Epic|teammate", true, error));
    EXPECT_EQ(db.UnsavedMatchCount(), 0);
    raw.Execute(kBlockResult);
    EXPECT_FALSE(db.SetMatchResult(id, kOwner, true, error, [&] { ++committed; }));
    db.AsyncRetryUnsavedMatches();
    ASSERT_TRUE(WriterBarrier(db));
    EXPECT_GT(db.UnsavedMatchCount(), 0);
    EXPECT_EQ(committed.load(), 0);
    EXPECT_FALSE(telemetry->HasMilestone(Milestone::FirstMatchConfirmed));
    EXPECT_FALSE(db.SetMatchResult(id, kOwner, false, error, [&] { committed += 100; }));
    raw.Execute("DROP TRIGGER block_result;");
    db.StopAndDrain();
    EXPECT_EQ(committed.load(), 1);
    EXPECT_TRUE(telemetry->HasMilestone(Milestone::FirstMatchConfirmed));
    EXPECT_EQ(db.FirstRecordedMatchId(), id);
    EXPECT_EQ(db.UnsavedMatchCount(), 0);
    EXPECT_TRUE(Statement(raw, "SELECT 1 FROM Matches WHERE win = 1 AND result_pending = 0;").Step());
}

TEST(DurableMatchSaves, OfflineRestartSettlesAManualDecisionWithoutRepeatingActivity) {
    TempDirectory temp;
    const auto path = (temp.path / "manual.db").string();
    {
        DatabaseManager db;
        ASSERT_TRUE(db.Initialize(path));
        ASSERT_TRUE(db.SaveMatch(Pending()));
        Connection raw(db.GetRawDb(), false);
        raw.Execute(kBlockResult);
        Statement row(raw, "SELECT id FROM Matches;");
        ASSERT_TRUE(row.Step());
        const auto id = row.Get<int64_t>(0);
        row.Reset();
        std::string error;
        EXPECT_FALSE(db.SetMatchResult(id, kOwner, false, error));
        db.StopAndDrain();
        ASSERT_GT(db.UnsavedMatchCount(), 0);
    }
    Connection::Open(path).Execute("DROP TRIGGER block_result;");
    DatabaseManager db;
    ASSERT_TRUE(db.Initialize(path)) << db.InitializationError();
    auto telemetry = std::make_shared<TelemetryManager>();
    db.SetTelemetryManager(telemetry);
    db.StopAndDrain();
    EXPECT_TRUE(telemetry->HasMilestone(Milestone::FirstMatchConfirmed));
    EXPECT_FALSE(telemetry->HasMilestone(Milestone::FirstMatchTracked));
    EXPECT_TRUE(Statement(db.GetRawDb(), "SELECT 1 FROM Matches WHERE result_pending = 0 AND win = 0;").Step());
}

TEST(DurableMatchSaves, SnapshotConfirmationAndItsMarkerCommitTogether) {
    DatabaseManager db;
    ASSERT_TRUE(db.Initialize(":memory:"));
    auto telemetry = std::make_shared<TelemetryManager>();
    db.SetTelemetryManager(telemetry);
    auto match = Pending();
    ASSERT_TRUE(db.SaveMatch(match));
    Connection raw(db.GetRawDb(), false);
    raw.Execute(R"(
        CREATE TRIGGER block_marker BEFORE INSERT ON Settings WHEN NEW.key = 'local_match_recorded'
        BEGIN SELECT RAISE(ABORT, 'full'); END;
    )");
    match.resultPending = false;
    db.AsyncSaveMatch(match, std::nullopt);
    ASSERT_TRUE(WriterBarrier(db));
    EXPECT_FALSE(db.HasRecordedMatch());
    EXPECT_FALSE(telemetry->HasMilestone(Milestone::FirstMatchConfirmed));
    EXPECT_TRUE(Statement(raw, "SELECT 1 FROM Matches WHERE result_pending = 1;").Step());
    raw.Execute("DROP TRIGGER block_marker;");
    db.StopAndDrain();
    EXPECT_TRUE(telemetry->HasMilestone(Milestone::FirstMatchConfirmed));
    EXPECT_TRUE(Statement(raw, "SELECT 1 FROM Matches WHERE win = 0 AND result_pending = 0;").Step());
}

TEST(DurableMatchSaves, FailedJournalAcknowledgementCannotDuplicateAGuidlessMatch) {
    TempDirectory temp;
    const auto path = (temp.path / "matches.db").string();
    {
        DatabaseManager db;
        ASSERT_TRUE(db.Initialize(path));
        Connection raw(db.GetRawDb(), false);
        raw.Execute(kBlockInsert);
        raw.Execute(R"(
            CREATE TRIGGER block_ack BEFORE DELETE ON Settings WHEN OLD.key = 'unsaved_match_writes_v1'
            BEGIN SELECT RAISE(ABORT, 'full'); END;
        )");
        auto match = Pending("");
        match.resultPending = false;
        db.AsyncSaveMatch(std::move(match), std::nullopt);
        ASSERT_TRUE(WriterBarrier(db));
        raw.Execute("DROP TRIGGER block_save;");
        db.StopAndDrain();
        EXPECT_FALSE(Statement(raw, "SELECT 1 FROM Matches;").Step());
        EXPECT_FALSE(db.HasRecordedMatch());
    }
    Connection::Open(path).Execute("DROP TRIGGER block_ack;");
    for (int i = 0; i < 2; ++i) {
        DatabaseManager db;
        ASSERT_TRUE(db.Initialize(path));
        db.StopAndDrain();
        EXPECT_TRUE(db.HasRecordedMatch());
        Statement matches(db.GetRawDb(), "SELECT id FROM Matches;");
        ASSERT_TRUE(matches.Step());
        EXPECT_EQ(matches.Get<int64_t>(0), db.FirstRecordedMatchId());
        EXPECT_FALSE(matches.Step());
    }
}

TEST(DurableMatchSaves, FirstConfirmedLinkSkipsPendingRowsAndDoesNotFollowADeletedId) {
    TempDirectory temp;
    const auto path = (temp.path / "matches.db").string();
    int64_t firstId;
    {
        DatabaseManager db;
        ASSERT_TRUE(db.Initialize(path));
        auto telemetry = std::make_shared<TelemetryManager>();
        db.SetTelemetryManager(telemetry);
        ASSERT_TRUE(db.SaveMatch(Pending()));
        EXPECT_EQ(db.FirstRecordedMatchId(), 0);
        auto confirmed = Pending("confirmed");
        confirmed.ratingCapture.reset();
        confirmed.localRating.reset();
        confirmed.resultPending = false;
        ASSERT_TRUE(db.SaveMatch(confirmed, std::nullopt));
        EXPECT_TRUE(telemetry->HasMilestone(Milestone::FirstMatchConfirmed));
        firstId = db.FirstRecordedMatchId();
        Statement saved(db.GetRawDb(), "SELECT id FROM Matches WHERE match_guid = 'confirmed';");
        ASSERT_TRUE(saved.Step());
        EXPECT_EQ(firstId, saved.Get<int64_t>(0));
    }
    {
        DatabaseManager db;
        ASSERT_TRUE(db.Initialize(path));
        EXPECT_EQ(db.FirstRecordedMatchId(), firstId);
        std::string error;
        ASSERT_TRUE(db.DeleteMatch(firstId, kOwner, error)) << error;
        EXPECT_TRUE(db.HasRecordedMatch());
        EXPECT_EQ(db.FirstRecordedMatchId(), 0);
    }
    DatabaseManager db;
    ASSERT_TRUE(db.Initialize(path));
    EXPECT_TRUE(db.HasRecordedMatch());
    EXPECT_EQ(db.FirstRecordedMatchId(), 0);
}

TEST(DurableMatchSaves, RetriedVoidAndHistoryDeletionDoNotResurrectMatches) {
    TempDirectory temp;
    const auto path = (temp.path / "matches.db").string();
    {
        DatabaseManager db;
        ASSERT_TRUE(db.Initialize(path));
        Connection raw(db.GetRawDb(), false);
        raw.Execute(kBlockInsert);
        auto match = Pending();
        db.AsyncSaveMatch(match);
        match.resultPending = false;
        match.validResult = false;
        db.AsyncSaveMatch(match);
        ASSERT_TRUE(WriterBarrier(db));
        raw.Execute("DROP TRIGGER block_save;");
        db.AsyncRetryUnsavedMatches();
        ASSERT_TRUE(WriterBarrier(db));
        EXPECT_EQ(db.UnsavedMatchCount(), 0);
        EXPECT_FALSE(Statement(raw, "SELECT 1 FROM Matches;").Step());
        raw.Execute(kBlockInsert);
        db.AsyncSaveMatch(Pending("will-delete"));
        ASSERT_TRUE(WriterBarrier(db));
        ASSERT_GT(db.UnsavedMatchCount(), 0);
        std::string error;
        ASSERT_TRUE(db.DeleteLocalMatchHistory(error)) << error;
        raw.Execute("DROP TRIGGER block_save;");
        db.StopAndDrain();
        EXPECT_EQ(db.UnsavedMatchCount(), 0);
    }
    DatabaseManager reopened;
    ASSERT_TRUE(reopened.Initialize(path));
    reopened.StopAndDrain();
    EXPECT_FALSE(reopened.HasRecordedMatch());
    EXPECT_FALSE(Statement(reopened.GetRawDb(), "SELECT 1 FROM Matches;").Step());
}

TEST(DurableMatchSaves, DrainMakesOneFinalAttemptAfterQueuedWritesWithoutWaitingForBackoff) {
    database::DatabaseJobQueue queue;
    std::vector<int> order;
    queue.ScheduleRetry(1h, [&] {
        order.push_back(2);
        queue.ScheduleRetry(1h, [&] { order.push_back(3); });
    });
    ASSERT_TRUE(queue.Enqueue([&] { order.push_back(1); }, database::DatabaseJobQueue::Priority::Critical));
    queue.StopAndDrain();
    EXPECT_EQ(order, (std::vector<int>{1, 2}));
}
