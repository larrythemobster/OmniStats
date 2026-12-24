#include "../TestWait.hpp"
#include "TempDirectory.hpp"
#include "database/AutoBackup.hpp"
#include "database/DatabaseManager.hpp"
#include "database/sqlite/Connection.hpp"
#include "database/sqlite/Statement.hpp"

#include <gtest/gtest.h>
#include <algorithm>
#include <fstream>

namespace AutoBackup = database::AutoBackup;

namespace {
    constexpr const char* kSelf = "Steam|self";

    MatchSaveSnapshot Match(const std::string& guid, bool win, int64_t endedAtUnix, int goals = 1) {
        MatchSaveSnapshot match;
        match.arenaName = "DFH Stadium";
        match.playlistId = 11;
        match.matchGuid = guid;
        match.endedAtUnixMs = endedAtUnix * 1000;
        match.myPrimaryId = kSelf;
        match.myTeam = 0;
        match.winnerTeam = win ? 0 : 1;
        match.validResult = true;
        match.score[0] = win ? 3 : 1;
        match.score[1] = win ? 1 : 3;
        match.roster[kSelf] = PlayerData{.primaryId = kSelf, .name = "Self", .team = 0, .mmr = 1200, .goals = goals};
        match.roster["Epic|foe"] = PlayerData{.primaryId = "Epic|foe", .name = "Foe", .team = 1, .mmr = 1200};
        return match;
    }

    int Count(DatabaseManager& db, const std::string& sql) {
        database::sqlite::Connection connection(db.GetRawDb(), false);
        database::sqlite::Statement query(connection, sql);
        return query.Step() ? query.Get<int>(0) : -1;
    }

    int Matches(const std::string& path) {
        DatabaseManager db;
        EXPECT_TRUE(db.Initialize(path)) << db.InitializationError();
        return Count(db, "SELECT COUNT(*) FROM Matches;");
    }
}

TEST(HistorySafety, FailedMatchSaveIsKeptAndRetried) {
    DatabaseManager db;
    ASSERT_TRUE(db.Initialize(":memory:"));
    database::sqlite::Connection connection(db.GetRawDb(), false);
    connection.Execute("CREATE TRIGGER full BEFORE INSERT ON Matches BEGIN SELECT RAISE(ABORT, 'disk full'); END;");
    db.AsyncSaveMatch(Match("one", true, 1'700'000'000));
    db.AsyncSaveMatch(Match("two", false, 1'700'000'600));
    ASSERT_TRUE(WaitForTestCondition([&] { return db.UnsavedMatchCount() == 2; }));
    db.AsyncRetryUnsavedMatches();
    db.AsyncAfterQueuedSaves([&] { connection.Execute("DROP TRIGGER full;"); });
    db.AsyncAfterQueuedSaves([&] { db.AsyncRetryUnsavedMatches(); });
    ASSERT_TRUE(WaitForTestCondition([&] { return db.UnsavedMatchCount() == 0; }));
    EXPECT_EQ(Count(db, "SELECT COUNT(*) FROM Matches;"), 2);
}

TEST(HistorySafety, DeletingAMatchCorrectsItsSession) {
    DatabaseManager db;
    ASSERT_TRUE(db.Initialize(":memory:"));
    for (int i = 0; i < 3; ++i)
        db.SaveMatch(Match("m" + std::to_string(i), i != 1, 1'700'000'000 + i * 600, i + 1));
    db.SaveMatch(Match("later", true, 1'700'500'000));
    while (db.BackfillSessions({.preferredAccount = kSelf}) > 0) {
    }
    ASSERT_EQ(Count(db, "SELECT COUNT(*) FROM Sessions;"), 2);

    std::string error;
    ASSERT_TRUE(db.DeleteMatch(Count(db, "SELECT id FROM Matches WHERE match_guid = 'm0';"), kSelf, error)) << error;
    EXPECT_EQ(Count(db, "SELECT wins FROM Sessions WHERE started_at < 1700400000;"), 1);
    EXPECT_EQ(Count(db, "SELECT losses FROM Sessions WHERE started_at < 1700400000;"), 1);
    EXPECT_EQ(Count(db, "SELECT json_extract(totals_json, '$.goals') FROM Sessions WHERE started_at < 1700400000;"), 5);
    for (const char* table : {"MatchPlayers", "MatchPlayerStats"})
        EXPECT_EQ(Count(db, std::string("SELECT COUNT(*) FROM ") + table + " WHERE match_id NOT IN (SELECT id FROM Matches);"), 0);

    ASSERT_TRUE(db.DeleteMatch(Count(db, "SELECT id FROM Matches WHERE match_guid = 'later';"), kSelf, error)) << error;
    EXPECT_EQ(Count(db, "SELECT COUNT(*) FROM Sessions;"), 1) << "a session with no matches left goes too";
    EXPECT_FALSE(db.DeleteMatch(99999, kSelf, error));
    EXPECT_FALSE(error.empty());
}

TEST(HistorySafety, DeletingAMatchKeepsWinsThatWereNeverSaved) {
    DatabaseManager db;
    ASSERT_TRUE(db.Initialize(":memory:"));
    db.SaveMatch(Match("saved", true, 1'700'000'000));
    while (db.BackfillSessions({.preferredAccount = kSelf}) > 0) {
    }
    database::sqlite::Connection connection(db.GetRawDb(), false);
    connection.Execute("UPDATE Sessions SET wins = 4, losses = 2, source = 'live';");
    std::string error;
    ASSERT_TRUE(db.DeleteMatch(Count(db, "SELECT id FROM Matches;"), kSelf, error)) << error;
    EXPECT_EQ(Count(db, "SELECT wins FROM Sessions;"), 3);
    EXPECT_EQ(Count(db, "SELECT losses FROM Sessions;"), 2);
}

TEST(HistorySafety, SettingAPendingMatchCountsItInHistoryAndItsSession) {
    DatabaseManager db;
    ASSERT_TRUE(db.Initialize(":memory:"));
    db.SaveMatch(Match("before", true, 1'700'000'000));
    auto pending = Match("left", true, 1'700'000'600);
    pending.resultPending = true;
    pending.ratingCapture = MatchRatingCapture{"generation", 1};
    pending.localRating = database::repository::MatchRatingAttribution{
        .ratingKey = "2v2", .segment = "generation:1", .ordinal = 1, .coverage = database::repository::RatingCoverage::ClosedGap, .pendingOutcomeJson = R"({"v":1,"disappeared":false})"};
    db.SaveMatch(pending);
    while (db.BackfillSessions({.preferredAccount = kSelf}) > 0) {
    }

    const MatchQuery query{.account = kSelf, .pending = true};
    std::vector<MatchRow> rows;
    int total = 0;
    db.QueryMatches(query, rows, total);
    ASSERT_EQ(rows.size(), 1u);
    EXPECT_TRUE(rows.front().pending);
    const auto id = rows.front().matchId;
    db.QueryMatches({.account = "Epic|foe", .pending = true}, rows, total);
    EXPECT_TRUE(rows.empty()) << "the other side would answer the wrong way round";
    MatchDetail detail;
    ASSERT_TRUE(db.GetMatchDetail(id, detail, kSelf));
    EXPECT_TRUE(detail.pending);
    EXPECT_TRUE(detail.ratingTracked);

    std::string error;
    ASSERT_TRUE(db.SetMatchResult(id, kSelf, false, error)) << error;
    EXPECT_FALSE(db.SetMatchResult(id, kSelf, true, error)) << "a settled match can't be changed";
    EXPECT_FALSE(error.empty());
    db.QueryMatches(query, rows, total);
    EXPECT_TRUE(rows.empty());
    db.QueryMatches({.account = kSelf, .win = false}, rows, total);
    ASSERT_EQ(rows.size(), 1u);
    EXPECT_EQ(rows.front().matchId, id);
    EXPECT_FALSE(rows.front().pending);
    EXPECT_EQ(Count(db, "SELECT COUNT(*) FROM MatchRatingAttributions WHERE pending_outcome_json IS NOT NULL;"), 0);
    while (db.BackfillSessions({.preferredAccount = kSelf}) > 0) {
    }
    EXPECT_EQ(Count(db, "SELECT SUM(wins) FROM Sessions;"), 1);
    EXPECT_EQ(Count(db, "SELECT SUM(losses) FROM Sessions;"), 1);
}

TEST(HistorySafety, SettingAnOldPendingMatchKeepsAnEstimateOnlyWhenItAgrees) {
    for (const bool won : {false, true}) {
        SCOPED_TRACE(won);
        DatabaseManager db;
        ASSERT_TRUE(db.Initialize(":memory:"));
        database::sqlite::Connection connection(db.GetRawDb(), false);
        connection.Execute(R"(
            INSERT INTO Sessions(id, account, started_at, ended_at, wins, losses, mmr_change_json, totals_json, source)
            VALUES (1, 'Steam|self', 1767225600, 1767484800, 1, 2, '{}', '{}', 'live');
            INSERT INTO Matches(id, timestamp, match_guid, gamemode, win, result_pending, session_id)
            VALUES (1, '2026-01-01 00:00:00', 'a', '2v2', 1, 0, 1), (2, '2026-01-02 00:00:00', 'b', '2v2', 0, 0, 1),
                   (3, '2026-01-03 00:00:00', 'stuck', '2v2', 0, 1, 1), (4, '2026-01-04 00:00:00', 'c', '2v2', 0, 0, 1);
            INSERT INTO MatchPlayers(match_id, primary_id, name, team, mmr, mmr_estimated)
            VALUES (1, 'Steam|self', 'Self', 0, 1200, 0), (2, 'Steam|self', 'Self', 0, 1190, 0),
                   (3, 'Steam|self', 'Self', 0, 1190, 1), (4, 'Steam|self', 'Self', 0, 1170, 0);
        )");
        std::string error;
        ASSERT_TRUE(db.SetMatchResult(3, kSelf, won, error)) << error;
        EXPECT_EQ(Count(db, "SELECT win FROM Matches WHERE id = 3 AND result_pending = 0;"), won ? 1 : 0);
        EXPECT_EQ(Count(db, "SELECT COALESCE(mmr, -5) FROM MatchPlayers WHERE match_id = 3;"), won ? -5 : 1180);
        EXPECT_EQ(Count(db, "SELECT wins FROM Sessions;"), won ? 2 : 1);
        EXPECT_EQ(Count(db, "SELECT losses FROM Sessions;"), won ? 2 : 3);
        EXPECT_EQ(Count(db, "SELECT json_extract(totals_json, '$.gamemodes.2v2.total') FROM Sessions;"), 1);
    }
}

TEST(HistorySafety, WeeklyBackupRunsOnceAndRestoreCanBeUndone) {
    TempDirectory temp;
    const auto path = (temp.path / "omnistats.db").string();
    {
        DatabaseManager db;
        ASSERT_TRUE(db.Initialize(path));
        EXPECT_FALSE(AutoBackup::RunIfDue(path)) << "nothing to back up yet";
        db.SaveMatch(Match("one", true, 1'700'000'000));
        ASSERT_TRUE(AutoBackup::RunIfDue(path));
        EXPECT_FALSE(AutoBackup::RunIfDue(path)) << "the last one is less than a week old";
        db.SaveMatch(Match("two", true, 1'700'000'600));
    }
    auto backups = AutoBackup::List(path);
    ASSERT_EQ(backups.size(), 1u);
    ASSERT_TRUE(AutoBackup::RequestRestore(path, backups.front().name));
    auto restored = AutoBackup::ApplyRequestedRestore(path);
    ASSERT_TRUE(restored);
    ASSERT_TRUE(restored->ok) << restored->error;
    EXPECT_FALSE(AutoBackup::ApplyRequestedRestore(path)) << "a restore runs once";
    EXPECT_EQ(Matches(path), 1);

    backups = AutoBackup::List(path);
    const auto replaced = std::ranges::find(backups, true, &AutoBackup::Entry::replaced);
    ASSERT_NE(replaced, backups.end());
    const auto back = AutoBackup::Restore(path, replaced->name);
    ASSERT_TRUE(back.ok) << back.error;
    EXPECT_EQ(Matches(path), 2);
}

TEST(HistorySafety, BackupReplacesADamagedDatabaseButABadBackupDoesNot) {
    TempDirectory temp;
    const auto path = (temp.path / "omnistats.db").string();
    {
        DatabaseManager db;
        ASSERT_TRUE(db.Initialize(path));
        db.SaveMatch(Match("one", true, 1'700'000'000));
        ASSERT_TRUE(AutoBackup::RunIfDue(path));
    }
    const auto good = AutoBackup::List(path).front().name;
    std::ofstream(temp.path / "backups" / "omnistats-bad.db") << "not a database";
    EXPECT_FALSE(AutoBackup::Restore(path, "omnistats-bad.db").ok);
    EXPECT_EQ(Matches(path), 1);

    std::ofstream(path, std::ios::trunc) << "not a database either, but long enough to be read as a header";
    {
        DatabaseManager db;
        ASSERT_FALSE(db.Initialize(path));
    }
    const auto restored = AutoBackup::Restore(path, good);
    ASSERT_TRUE(restored.ok) << restored.error;
    EXPECT_EQ(Matches(path), 1);
}

TEST(HistorySafety, RecoverySkipsADamagedNewestBackup) {
    TempDirectory temp;
    const auto path = (temp.path / "omnistats.db").string();
    EXPECT_FALSE(AutoBackup::NewestUsable(path));
    {
        DatabaseManager db;
        ASSERT_TRUE(db.Initialize(path));
        db.SaveMatch(Match("one", true, 1'700'000'000));
        ASSERT_TRUE(AutoBackup::RunIfDue(path));
    }
    const auto good = AutoBackup::List(path).front().name;
    const auto bad = temp.path / "backups" / "omnistats-bad.db";
    std::ofstream(bad) << "not a database";
    std::filesystem::last_write_time(bad, std::filesystem::file_time_type::clock::now() + std::chrono::hours(1));
    ASSERT_EQ(AutoBackup::List(path).front().name, "omnistats-bad.db");
    const auto usable = AutoBackup::NewestUsable(path);
    ASSERT_TRUE(usable);
    EXPECT_EQ(usable->name, good);
}

TEST(HistorySafety, ADamagedDatabaseDoesNotPushOutGoodBackups) {
    TempDirectory temp;
    const auto path = (temp.path / "omnistats.db").string();
    int64_t pageSize = 0, damagedPage = 0;
    {
        DatabaseManager db;
        ASSERT_TRUE(db.Initialize(path));
        db.SaveMatch(Match("one", true, 1'700'000'000));
        pageSize = Count(db, "PRAGMA page_size;");
        damagedPage = Count(db, "SELECT rootpage FROM sqlite_master WHERE name = 'MatchPlayers';");
    }
    std::filesystem::create_directory(temp.path / "backups");
    for (int i = 1; i <= 4; ++i) {
        const auto file = temp.path / "backups" / ("omnistats-old" + std::to_string(i) + ".db");
        std::ofstream(file) << "old";
        std::filesystem::last_write_time(file, std::filesystem::file_time_type::clock::now() - std::chrono::hours(24 * 8 * i));
    }
    {
        std::fstream file(path, std::ios::in | std::ios::out | std::ios::binary);
        file.seekp((damagedPage - 1) * pageSize);
        file << std::string(static_cast<size_t>(pageSize), '\x7f');
    }
    EXPECT_THROW(AutoBackup::RunIfDue(path), std::exception);
    const auto kept = AutoBackup::List(path);
    ASSERT_EQ(kept.size(), 4u);
    EXPECT_EQ(kept.front().name, "omnistats-old1.db");
}

TEST(HistorySafety, OldBackupsArePrunedAndDeletingHistoryRemovesThemAll) {
    TempDirectory temp;
    const auto path = (temp.path / "omnistats.db").string();
    DatabaseManager db;
    ASSERT_TRUE(db.Initialize(path));
    db.SaveMatch(Match("one", true, 1'700'000'000));
    std::filesystem::create_directory(temp.path / "backups");
    for (int i = 1; i <= 6; ++i) {
        const auto file = temp.path / "backups" / ("omnistats-old" + std::to_string(i) + ".db");
        std::ofstream(file) << "old";
        std::filesystem::last_write_time(file, std::filesystem::file_time_type::clock::now() - std::chrono::hours(24 * 8 * i));
    }
    ASSERT_TRUE(AutoBackup::RunIfDue(path));
    const auto kept = AutoBackup::List(path);
    ASSERT_EQ(kept.size(), 4u);
    EXPECT_EQ(kept.back().name, "omnistats-old3.db");
    std::string error;
    ASSERT_TRUE(db.DeleteLocalMatchHistory(error)) << error;
    EXPECT_TRUE(AutoBackup::List(path).empty());
}
