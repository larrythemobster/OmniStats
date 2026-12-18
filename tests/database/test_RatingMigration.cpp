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
