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
