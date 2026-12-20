#include <gtest/gtest.h>

#include "database/DatabaseManager.hpp"
#include "database/repository/Migrations.hpp"
#include "database/repository/MatchRatingAttributions.hpp"
#include "RatingSchemaFixture.hpp"
#include "TempDirectory.hpp"

namespace {
    using database::sqlite::Connection;
    using database::sqlite::Statement;
    using namespace database::repository;

    void SeedDelayedRatings(Connection& db) {
        db.Execute(R"(
            INSERT INTO Sessions(id, account, started_at, ended_at, wins, losses, source, rating_generation)
            VALUES (1, 'Steam|owner', 1764583200, 1764583500, 1, 3, 'live', 'generation');
            WITH captures(n) AS (VALUES (1), (2), (3), (4))
            INSERT INTO Matches(id, timestamp, arena, our_score, their_score, win, match_guid, playlist_id, gamemode,
                                rating_generation, rating_owner, rating_order, session_id)
            SELECT n, '2025-12-01 10:0' || n || ':00', 'DFH Stadium', n = 1, n <> 1, n = 1, 'game-' || n, 11, '2v2',
                   'generation', 'Steam|owner', n, 1 FROM captures;
            INSERT INTO MatchPlayers(id, match_id, primary_id, name, team, mmr, mmr_estimated)
            SELECT id, id, rating_owner, 'Owner', 0, CASE id WHEN 1 THEN 1213 WHEN 4 THEN 1203 ELSE 1222 END, 1 FROM Matches;
        )");
        const auto observed = [](int mmr, int count) {
            return RatingSide{RatingSideState::Observed, mmr, RatingEvidence{"ServerA", count, count, "11", count, count}};
        };
        MatchRatingAttributions rows(db);
        const auto add = [&](int id, RatingSide pre, RatingSide post) {
            rows.Insert(id, {.ratingKey = "2v2", .segment = "generation:1", .ordinal = id, .coverage = RatingCoverage::Covered, .pre = pre, .post = post});
        };
        add(1, observed(1213, 70), observed(1222, 71));
        add(2, observed(1222, 71), {RatingSideState::Estimated, 1213});
        add(3, {RatingSideState::Estimated, 1222, RatingEvidence{"ServerA", 71, 71}}, observed(1203, 73));
        add(4, observed(1203, 73), observed(1194, 74));
    }
}

TEST(RatingMigration, FreshAndV13ReopenWithoutChangingLegacyFacts) {
    TempDirectory files;
    const auto path = (files.path / "legacy-v13.db").string();
    {
        DatabaseManager fresh;
        ASSERT_TRUE(fresh.Initialize(path)) << fresh.InitializationError();
        EXPECT_EQ(fresh.GetSchemaVersion(), database::repository::Migrations::LatestVersion());
        Connection db(fresh.GetRawDb(), false);
        EXPECT_TRUE(db.TableExists("MatchRatingAttributions"));
        EXPECT_FALSE(std::filesystem::exists(path + ".bak-v0"));
        ASSERT_EQ(RemoveRatingSchemaForLegacyFixture(db.Handle()), SQLITE_OK);
        db.Execute(R"(
            INSERT INTO Sessions(id, account, mmr_change_json, totals_json) VALUES (3, 'Steam|owner', '{"2v2":9}', '{"old":true}');
            INSERT INTO Matches(id, arena, match_guid, result_pending, session_id) VALUES (5, 'DFH Stadium', 'legacy', 1, 3);
            INSERT INTO MatchPlayers(id, match_id, primary_id, mmr, mmr_estimated) VALUES (7, 5, 'Steam|owner', 1200, 1);
            INSERT INTO MatchPlayerStats(match_id, primary_id, goals) VALUES (5, 'Steam|owner', 2);
        )");
    }

    for (int reopen = 0; reopen < 2; ++reopen) {
        DatabaseManager upgraded;
        ASSERT_TRUE(upgraded.Initialize(path)) << upgraded.InitializationError();
        EXPECT_EQ(upgraded.GetSchemaVersion(), database::repository::Migrations::LatestVersion());
        EXPECT_FALSE(std::filesystem::exists(path + ".bak-v14"));
        Connection db(upgraded.GetRawDb(), false);
        Statement facts(db, R"(
            SELECT m.result_pending, m.rating_generation, m.rating_owner, m.rating_order, p.mmr, p.mmr_estimated,
                   ps.goals, s.mmr_change_json, s.totals_json, s.rating_generation
            FROM Matches m JOIN MatchPlayers p ON p.match_id = m.id
            JOIN MatchPlayerStats ps ON ps.match_id = m.id AND ps.primary_id = p.primary_id
            JOIN Sessions s ON s.id = m.session_id
            WHERE m.id = 5 AND p.id = 7 AND s.id = 3;
        )");
        ASSERT_TRUE(facts.Step());
        EXPECT_EQ(facts.Get<int>(0), 1);
        EXPECT_TRUE(facts.IsNull(1));
        EXPECT_TRUE(facts.IsNull(2));
        EXPECT_TRUE(facts.IsNull(3));
        EXPECT_EQ(facts.Get<int>(4), 1200);
        EXPECT_EQ(facts.Get<int>(5), 1);
        EXPECT_EQ(facts.Get<int>(6), 2);
        EXPECT_EQ(facts.Get<std::string>(7), R"({"2v2":9})");
        EXPECT_EQ(facts.Get<std::string>(8), R"({"old":true})");
        EXPECT_TRUE(facts.IsNull(9));
        EXPECT_FALSE(MatchRatingAttributions::Read(db, 7));
        Statement integrity(db, "PRAGMA integrity_check;");
        ASSERT_TRUE(integrity.Step());
        EXPECT_EQ(integrity.Get<std::string>(0), "ok");
        EXPECT_FALSE(Statement(db, "PRAGMA foreign_key_check;").Step());
    }
    auto backup = Connection::OpenReadOnly(path + ".bak-v13");
    EXPECT_EQ(backup.UserVersion(), 13);
    EXPECT_FALSE(backup.TableExists("MatchRatingAttributions"));
    Statement legacyRating(backup, "SELECT mmr FROM MatchPlayers WHERE id = 7;");
    ASSERT_TRUE(legacyRating.Step());
    EXPECT_EQ(legacyRating.Get<int>(0), 1200);
}

TEST(RatingMigration, V14DdlFailureRollsBackAndStartupCanRetry) {
    TempDirectory files;
    const auto path = (files.path / "v14-conflict.db").string();
    {
        DatabaseManager seed;
        ASSERT_TRUE(seed.Initialize(path));
        ASSERT_EQ(RemoveRatingSchemaForLegacyFixture(seed.GetRawDb()), SQLITE_OK);
        Connection db(seed.GetRawDb(), false);
        db.Execute("CREATE VIEW MatchRatingAttributions AS SELECT 1;");
    }
    DatabaseManager failed;
    ASSERT_FALSE(failed.Initialize(path));
    EXPECT_EQ(failed.GetRawDb(), nullptr);
    EXPECT_NE(failed.InitializationError().find("schema version 14"), std::string::npos);
    EXPECT_NE(failed.InitializationError().find("restart OmniStats"), std::string::npos);
    {
        auto db = Connection::Open(path);
        EXPECT_EQ(db.UserVersion(), 13);
        EXPECT_FALSE(db.TableHasColumn("Matches", "rating_generation"));
        EXPECT_FALSE(db.TableHasColumn("Sessions", "rating_generation"));
        EXPECT_FALSE(Statement(db, "SELECT 1 FROM sqlite_master WHERE name = 'idx_matches_rating_generation';").Step());
        db.Execute("DROP VIEW MatchRatingAttributions;");
    }
    DatabaseManager retried;
    ASSERT_TRUE(retried.Initialize(path)) << retried.InitializationError();
    EXPECT_EQ(retried.GetSchemaVersion(), database::repository::Migrations::LatestVersion());
}

TEST(RatingMigration, RepairsCoveredEstimateOnImportAndReopenWithoutLosingTheSample) {
    TempDirectory files;
    const auto path = (files.path / "delayed.db").string();
    {
        DatabaseManager source;
        ASSERT_TRUE(source.Initialize(path));
        Connection db(source.GetRawDb(), false);
        SeedDelayedRatings(db);
    }
    {
        DatabaseManager target;
        ASSERT_TRUE(target.Initialize(":memory:"));
        const auto merged = target.MergeDatabase(path);
        ASSERT_TRUE(merged.success) << merged.error;
        ASSERT_EQ(merged.matchesImported, 4);
        MatchDetail detail;
        ASSERT_TRUE(target.GetMatchDetailByGuid("game-3", detail, "Steam|owner"));
        EXPECT_EQ(detail.mmrBefore, 1213);
        EXPECT_EQ(detail.mmrAfter, 1203);
        EXPECT_EQ(detail.mmrDelta, -10);
        EXPECT_EQ(detail.mmrDeltaStatus, HistoryRatingStatus::Estimated);
    }
    {
        auto source = Connection::OpenReadOnly(path);
        const auto stale = MatchRatingAttributions::Read(source, 3);
        ASSERT_TRUE(stale);
        EXPECT_EQ(stale->pre.mmr, 1222);
    }
    DatabaseManager manager;
    ASSERT_TRUE(manager.Initialize(path)) << manager.InitializationError();
    Connection db(manager.GetRawDb(), false);
    const auto repaired = MatchRatingAttributions::Read(db, 3);
    ASSERT_TRUE(repaired && repaired->pre.evidence);
    EXPECT_EQ(repaired->pre.state, RatingSideState::Estimated);
    EXPECT_EQ(repaired->pre.mmr, 1213);
    const RatingEvidence sample{.source = "ServerA", .receivedAtMs = 71, .count = 71, .rosterMmr = 1222, .rosterReceivedAtMs = 71};
    EXPECT_EQ(*repaired->pre.evidence, sample);
    EXPECT_EQ(repaired->post.state, RatingSideState::Observed);
    EXPECT_EQ(repaired->post.mmr, 1203);
    Statement history(db, R"(
        SELECT r.pre_mmr, r.post_mmr, p.mmr FROM MatchRatingAttributions r
        JOIN MatchPlayers p ON p.id = r.player_row_id ORDER BY r.ordinal;
    )");
    int previous = 1213;
    for (const int after : {1222, 1213, 1203, 1194}) {
        ASSERT_TRUE(history.Step());
        EXPECT_EQ(history.Get<int>(0), previous);
        EXPECT_EQ(history.Get<int>(1), after);
        if (after == 1203) EXPECT_EQ(history.Get<int>(2), 1222);
        previous = after;
    }
    EXPECT_FALSE(history.Step());

    std::string error;
    const auto changes = sqlite3_total_changes(db.Handle());
    ASSERT_TRUE(Migrations::Migrate(db, db.UserVersion(), error)) << error;
    EXPECT_EQ(sqlite3_total_changes(db.Handle()), changes);
}

TEST(RatingMigration, LeavesIndependentEstimatesAndUnrelatedBoundariesAlone) {
    auto db = Connection::Open(":memory:");
    std::string error;
    ASSERT_TRUE(Migrations::Migrate(db, 0, error)) << error;
    for (const char* change : {
             "UPDATE MatchRatingAttributions SET pre_mmr = 1213 WHERE ordinal = 3;",
             "UPDATE MatchRatingAttributions SET pre_evidence_json = NULL WHERE ordinal = 3;",
             "UPDATE MatchRatingAttributions SET pre_evidence_json = 'bad' WHERE ordinal = 3;",
             "UPDATE MatchRatingAttributions SET pre_evidence_json = json_insert(pre_evidence_json, "
             "'$.rosterMmr', 1190, '$.rosterReceivedAtMs', 70) WHERE ordinal = 3;",
             "UPDATE MatchRatingAttributions SET pre_state = 2, pre_evidence_json = json_set(post_evidence_json, "
             "'$.count', 72) WHERE ordinal = 3;",
             "UPDATE MatchRatingAttributions SET coverage = 2 WHERE ordinal = 2;",
             "UPDATE MatchRatingAttributions SET coverage = 0 WHERE ordinal = 3;",
             "UPDATE MatchRatingAttributions SET ordinal = 5 WHERE ordinal = 2;",
             "UPDATE MatchRatingAttributions SET segment = 'other' WHERE ordinal = 3;",
             "UPDATE MatchRatingAttributions SET rating_key = '3v3' WHERE ordinal = 2;",
             "UPDATE Matches SET result_pending = 1 WHERE id = 3;",
             "UPDATE Matches SET win = NULL WHERE id = 2;",
             "UPDATE Matches SET playlist_id = 6, gamemode = 'private' WHERE id = 3;",
             "UPDATE Matches SET rating_owner = 'Steam|other' WHERE id = 2; "
             "UPDATE MatchPlayers SET primary_id = 'Steam|other' WHERE match_id = 2;",
             "UPDATE Matches SET rating_owner = 'Steam|other' WHERE id = 3;"}) {
        SCOPED_TRACE(change);
        SeedDelayedRatings(db);
        db.Execute(change);
        const auto changes = sqlite3_total_changes(db.Handle());
        ASSERT_TRUE(Migrations::Migrate(db, db.UserVersion(), error)) << error;
        EXPECT_EQ(sqlite3_total_changes(db.Handle()), changes);
        db.Execute("DELETE FROM MatchRatingAttributions; DELETE FROM MatchPlayers; DELETE FROM Matches; DELETE FROM Sessions;");
    }
}

TEST(MatchRatingRepositoryTest, RejectsInconsistentAndUnsupportedStoredSides) {
    DatabaseManager manager;
    ASSERT_TRUE(manager.Initialize(":memory:"));
    Connection db(manager.GetRawDb(), false);
    db.Execute(R"(
        INSERT INTO Matches(id, rating_generation) VALUES (1, 'generation');
        INSERT INTO MatchPlayers(id, match_id) VALUES (1, 1);
    )");
    MatchRatingAttributions repo(db);
    repo.Insert(1, {.ratingKey = "2v2", .segment = "segment", .ordinal = 1, .coverage = RatingCoverage::Open, .pre = {.state = RatingSideState::Observed, .mmr = 1200, .evidence = RatingEvidence{.source = "Tracker", .receivedAtMs = 30, .count = 20, .scope = "ranked-doubles", .effectiveFromMs = 10, .effectiveToMs = 20}}});
    const auto read = MatchRatingAttributions::Read(db, 1);
    ASSERT_TRUE(read && read->pre.evidence);
    EXPECT_EQ(read->pre.mmr, 1200);
    EXPECT_EQ(read->pre.evidence->count, 20);
    EXPECT_EQ(read->pre.evidence->scope, "ranked-doubles");
    EXPECT_FALSE(read->post.mmr);

    EXPECT_THROW(db.Execute("UPDATE MatchRatingAttributions SET post_mmr = 1200;"), database::sqlite::SqliteError);
    EXPECT_THROW(db.Execute("UPDATE MatchRatingAttributions SET pre_state = 1, pre_mmr = NULL;"), database::sqlite::SqliteError);
    EXPECT_THROW(db.Execute("UPDATE MatchRatingAttributions SET post_state = 1, post_mmr = 1210, post_evidence_json = pre_evidence_json;"),
                 database::sqlite::SqliteError);
    for (const char* invalid : {
             R"({"v":2,"source":"Tracker","scope":"ranked-doubles","receivedAtMs":30,"effectiveFromMs":10,"effectiveToMs":20})",
             R"({"v":1,"source":"Tracker","scope":"ranked-doubles","receivedAtMs":30,"effectiveFromMs":20,"effectiveToMs":10})",
             R"({"v":1,"source":"Tracker","scope":"ranked-doubles","receivedAtMs":30,"count":-1,"effectiveFromMs":10,"effectiveToMs":20})",
             R"({"v":1,"source":"Tracker","receivedAtMs":30,"count":20})",
             "invalid-json"}) {
        Statement change(db, "UPDATE MatchRatingAttributions SET pre_evidence_json = ?;");
        change.Bind(1, invalid);
        change.Execute();
        EXPECT_FALSE(MatchRatingAttributions::Read(db, 1)) << invalid;
    }
    db.Execute("DELETE FROM MatchPlayers WHERE id = 1;");
    EXPECT_FALSE(Statement(db, "SELECT 1 FROM MatchRatingAttributions;").Step());
}
