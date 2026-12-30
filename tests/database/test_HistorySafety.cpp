#include "../TestWait.hpp"
#include "TempDirectory.hpp"
#include "database/AutoBackup.hpp"
#include "database/DatabaseManager.hpp"
#include "database/repository/Migrations.hpp"
#include "database/repository/TransferService.hpp"
#include "database/sqlite/Connection.hpp"
#include "database/sqlite/Statement.hpp"

#include <gtest/gtest.h>
#include <algorithm>
#include <filesystem>
#include <fstream>
#include <windows.h>

namespace AutoBackup = database::AutoBackup;
namespace fs = std::filesystem;

namespace {
    constexpr const char* kSelf = "Steam|self";

    std::string WeeklyName(int day) {
        return "omnistats-2024-01-0" + std::to_string(day) + "-120000.db";
    }

    void SeedLegacyHistory(const fs::path& file, bool orphan = false) {
        auto seed = database::sqlite::Connection::Open(file.string());
        seed.Execute(R"(
            PRAGMA foreign_keys = OFF;
            CREATE TABLE Matches (
                id INTEGER PRIMARY KEY AUTOINCREMENT, timestamp DATETIME DEFAULT CURRENT_TIMESTAMP,
                arena TEXT, our_score INTEGER, their_score INTEGER, win BOOLEAN, match_guid TEXT,
                gamemode TEXT, player_count INTEGER
            );
            CREATE TABLE MatchPlayers (
                id INTEGER PRIMARY KEY AUTOINCREMENT, match_id INTEGER REFERENCES Matches(id),
                primary_id TEXT, name TEXT, team INTEGER, mmr INTEGER, is_opponent BOOLEAN DEFAULT 0
            );
            INSERT INTO Matches(id, timestamp, match_guid, gamemode, win) VALUES (1, '2024-01-01 12:00:00', 'legacy', '2v2', 1);
            INSERT INTO MatchPlayers(match_id, primary_id, name, team, mmr) VALUES (1, 'Steam|self', 'Self', 0, 1200);
        )");
        if (orphan) seed.Execute("INSERT INTO MatchPlayers(match_id, primary_id) VALUES (999, 'Epic|orphan');");
    }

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
    std::ofstream(temp.path / "backups" / WeeklyName(1)) << "not a database";
    EXPECT_FALSE(AutoBackup::Restore(path, WeeklyName(1)).ok);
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
    const auto bad = temp.path / "backups" / WeeklyName(1);
    std::ofstream(bad) << "not a database";
    std::filesystem::last_write_time(bad, std::filesystem::file_time_type::clock::now() + std::chrono::hours(1));
    ASSERT_EQ(AutoBackup::List(path).front().name, WeeklyName(1));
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
        const auto file = temp.path / "backups" / WeeklyName(i);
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
    EXPECT_EQ(kept.front().name, WeeklyName(1));
}

TEST(HistorySafety, ReviewedDeletionRejectsNewMatchesAndUnlistedLegacyFiles) {
    TempDirectory temp;
    const auto path = (temp.path / "omnistats.db").string();
    DatabaseManager db;
    ASSERT_TRUE(db.Initialize(path));
    std::ofstream(temp.path / "matches.jsonl") << "old";
    std::ofstream(temp.path / "matches.jsonl-export") << "mine";
    std::string error;
    auto review = db.ReviewLocalMatchHistory(error);
    ASSERT_TRUE(review) << error;
    EXPECT_EQ(review->copies, std::vector<std::string>{"matches.jsonl"});

    ASSERT_TRUE(db.SaveMatch(Match("one", true, 1'700'000'000)));
    EXPECT_FALSE(db.DeleteLocalMatchHistory(error, review.get()));
    EXPECT_TRUE(fs::exists(temp.path / "matches.jsonl"));
    review = db.ReviewLocalMatchHistory(error);
    ASSERT_TRUE(review) << error;
    EXPECT_EQ(review->records.matches, 1);
    std::ofstream(temp.path / "mmr_history.jsonl") << "later";
    EXPECT_FALSE(db.DeleteLocalMatchHistory(error, review.get()));
    EXPECT_EQ(Count(db, "SELECT COUNT(*) FROM Matches;"), 1);
    EXPECT_TRUE(fs::exists(temp.path / "matches.jsonl"));
    EXPECT_TRUE(fs::exists(temp.path / "mmr_history.jsonl"));

    review = db.ReviewLocalMatchHistory(error);
    ASSERT_TRUE(review) << error;
    EXPECT_EQ(review->copies, (std::vector<std::string>{"matches.jsonl", "mmr_history.jsonl"}));
    ASSERT_TRUE(db.DeleteLocalMatchHistory(error, review.get())) << error;
    EXPECT_FALSE(fs::exists(temp.path / "matches.jsonl"));
    EXPECT_FALSE(fs::exists(temp.path / "mmr_history.jsonl"));
    EXPECT_TRUE(fs::exists(temp.path / "matches.jsonl-export"));
    EXPECT_TRUE(db.HasRecordedMatch());
    EXPECT_EQ(db.FirstRecordedMatchId(), 0);
}

TEST(HistorySafety, ReviewedDeletionRollsBackTheRetryJournalUntilCleanupSucceeds) {
    TempDirectory temp;
    const auto path = (temp.path / "omnistats.db").string();
    {
        DatabaseManager db;
        ASSERT_TRUE(db.Initialize(path));
        database::sqlite::Connection(db.GetRawDb(), false).Execute("CREATE TRIGGER full BEFORE INSERT ON Matches BEGIN SELECT RAISE(ABORT, 'disk full'); END;");
        db.AsyncSaveMatch(Match("blocked", true, 1'700'000'000));
        ASSERT_TRUE(WaitForTestCondition([&] { return !db.GetSetting("unsaved_match_writes_v1").empty(); }));
        std::string error;
        auto review = db.ReviewLocalMatchHistory(error);
        ASSERT_TRUE(review) << error;
        EXPECT_EQ(review->unsavedMatches, 1);
        std::ofstream(path + ".bak-v3") << "upgrade";
        EXPECT_FALSE(db.DeleteLocalMatchHistory(error, review.get()));
        EXPECT_EQ(db.UnsavedMatchCount(), 1);
        EXPECT_FALSE(db.GetSetting("unsaved_match_writes_v1").empty());
        review = db.ReviewLocalMatchHistory(error);
        ASSERT_TRUE(review) << error;
        ASSERT_TRUE(db.DeleteLocalMatchHistory(error, review.get())) << error;
        EXPECT_EQ(db.UnsavedMatchCount(), 0);
        EXPECT_TRUE(db.GetSetting("unsaved_match_writes_v1").empty());
    }
    database::sqlite::Connection::Open(path).Execute("DROP TRIGGER full;");
    DatabaseManager reopened;
    ASSERT_TRUE(reopened.Initialize(path));
    EXPECT_EQ(Count(reopened, "SELECT COUNT(*) FROM Matches;"), 0);
}

TEST(HistorySafety, OldBackupsArePrunedAndDeletingHistoryRemovesThemAll) {
    TempDirectory temp;
    const auto path = (temp.path / "omnistats.db").string();
    DatabaseManager db;
    ASSERT_TRUE(db.Initialize(path));
    db.SaveMatch(Match("one", true, 1'700'000'000));
    std::filesystem::create_directory(temp.path / "backups");
    for (int i = 1; i <= 6; ++i) {
        const auto file = temp.path / "backups" / WeeklyName(i);
        std::ofstream(file) << "old";
        std::filesystem::last_write_time(file, std::filesystem::file_time_type::clock::now() - std::chrono::hours(24 * 8 * i));
    }
    ASSERT_TRUE(AutoBackup::RunIfDue(path));
    const auto kept = AutoBackup::List(path);
    ASSERT_EQ(kept.size(), 4u);
    EXPECT_EQ(kept.back().name, WeeklyName(3));
    std::string error;
    ASSERT_TRUE(db.DeleteLocalMatchHistory(error)) << error;
    EXPECT_TRUE(AutoBackup::List(path).empty());
}

TEST(HistorySafety, DeletionReviewCountsRemovedAndKeptRecords) {
    using database::repository::TransferService;
    DatabaseManager db;
    ASSERT_TRUE(db.Initialize(":memory:"));
    database::sqlite::Connection connection(db.GetRawDb(), false);
    connection.Execute(R"(
        INSERT INTO Matches(id, match_guid) VALUES (1, 'one'), (2, 'two');
        INSERT INTO Sessions(account) VALUES ('Steam|self');
        INSERT INTO ImportedEncounters(account, primary_id, playlist_id, name) VALUES ('Steam|self', 'Epic|foe', '11', 'Foe');
        INSERT INTO ProCoachingReports(account, playlist_id, first_match_id, last_match_at, session_matches, baseline_matches, saved_at)
        VALUES ('Steam|self', 11, 1, 10, 2, 0, 10);
        INSERT INTO ProChallenges(account, playlist_id, metric, target, baseline, baseline_matches, higher_is_better, game_count, started_at)
            VALUES ('Steam|self', 11, 'shots', 3, 2, 2, 1, 5, 10);
        INSERT INTO PlayerNotes(platform, account_id, note, created_at, updated_at) VALUES ('Epic', 'foe', 'Fast', 1, 1);
        INSERT INTO PlayerTags(platform, account_id, tag, created_at) VALUES ('Epic', 'foe', 'fast', 1), ('Epic', 'foe', 'friend', 1);
        INSERT INTO ProRankGoals VALUES ('Steam|self', 11, 20, NULL, 1);
        INSERT INTO ReplayUploads(file_path, file_name, match_guid, created_at, updated_at) VALUES ('old', 'old', 'one', 1, 1);
        INSERT INTO TrackedAccounts(primary_id, platform, platform_account_id, created_at) VALUES ('Steam|self', 'Steam', 'self', 1);
    )");
    const auto before = TransferService::ReviewLocalMatchHistory(connection);
    EXPECT_EQ(before.matches, 2);
    EXPECT_EQ(before.sessions, 1);
    EXPECT_EQ(before.encounters, 1);
    EXPECT_EQ(before.reports, 1);
    EXPECT_EQ(before.challenges, 1);
    EXPECT_EQ(before.notes, 1);
    EXPECT_EQ(before.tags, 2);
    EXPECT_EQ(before.rankGoals, 1);
    EXPECT_EQ(before.uploads, 1);
    EXPECT_EQ(before.trackedAccounts, 1);

    std::string error;
    ASSERT_TRUE(db.DeleteLocalMatchHistory(error)) << error;
    const auto after = TransferService::ReviewLocalMatchHistory(connection);
    EXPECT_EQ(after.matches + after.sessions + after.encounters + after.reports + after.challenges, 0);
    EXPECT_EQ(after.notes, before.notes);
    EXPECT_EQ(after.tags, before.tags);
    EXPECT_EQ(after.rankGoals, before.rankGoals);
    EXPECT_EQ(after.uploads, before.uploads);
    EXPECT_EQ(after.trackedAccounts, before.trackedAccounts);
    EXPECT_EQ(Count(db, "SELECT COUNT(*) FROM ReplayUploads WHERE match_guid IS NOT NULL;"), 0);
}

TEST(HistorySafety, DeletionListsUpgradeAndRepairCopiesNamesLocksAndKeepsExports) {
    TempDirectory temp;
    const auto active = temp.path / "omnistats.db";
    const auto path = active.string();
    SeedLegacyHistory(active, true);
    DatabaseManager db;
    ASSERT_TRUE(db.Initialize(path)) << db.InitializationError();
    ASSERT_TRUE(AutoBackup::RunIfDue(path));
    const auto weekly = AutoBackup::List(path).front().name;
    const auto folder = temp.path / "backups";
    fs::copy_file(folder / weekly, folder / "before-restore-2024-01-02-120000.db");
    fs::create_directories(temp.path / "exports" / "omnistats_export_20240101_120000");
    const fs::path kept[] = {
        temp.path / "exports" / "omnistats_export_20240101_120000" / "omnistats.db",
        folder / "omnistats-my-export.db",
        folder / "before-restore-family.db",
        temp.path / "omnistats.db.bak-v3-export",
        temp.path / "omnistats.db.bak-fk-personal",
        temp.path / "other.db.bak-v2",
    };
    for (const auto& file : kept)
        fs::copy_file(folder / weekly, file);
    std::string error;
    const auto review = AutoBackup::ManagedCopies(path, error);
    ASSERT_TRUE(error.empty()) << error;
    ASSERT_EQ(review.size(), 4u);
    EXPECT_NE(std::ranges::find(review, "omnistats.db.bak-v0"), review.end());
    EXPECT_TRUE(std::ranges::any_of(review, [](const auto& name) { return name.starts_with("omnistats.db.bak-fk-"); }));
    EXPECT_NE(std::ranges::find(review, "backups/before-restore-2024-01-02-120000.db"), review.end());
    EXPECT_NE(std::ranges::find(review, "backups/" + weekly), review.end());

    HANDLE locked = CreateFileW((folder / weekly).c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
    ASSERT_NE(locked, INVALID_HANDLE_VALUE);
    const bool deleted = db.DeleteLocalMatchHistory(error);
    CloseHandle(locked);
    EXPECT_FALSE(deleted);
    EXPECT_NE(error.find(weekly), std::string::npos) << error;
    EXPECT_EQ(Count(db, "SELECT COUNT(*) FROM Matches;"), 1);
    EXPECT_EQ(AutoBackup::ManagedCopies(path, error), std::vector<std::string>{"backups/" + weekly});

    ASSERT_TRUE(db.DeleteLocalMatchHistory(error)) << error;
    EXPECT_EQ(Count(db, "SELECT COUNT(*) FROM Matches;"), 0);
    EXPECT_TRUE(AutoBackup::ManagedCopies(path, error).empty());
    EXPECT_TRUE(error.empty()) << error;
    for (const auto& file : kept)
        EXPECT_TRUE(fs::exists(file)) << file;
}

TEST(HistorySafety, ChangedBackupNamesRequireAnotherReviewBeforeAnyFileIsRemoved) {
    TempDirectory temp;
    const auto path = (temp.path / "omnistats.db").string();
    const auto folder = temp.path / "backups";
    fs::create_directory(folder);
    std::ofstream(folder / WeeklyName(1)) << "first";
    std::ofstream(path + ".bak-v10") << "upgrade";
    ASSERT_TRUE(AutoBackup::RequestRestore(path, WeeklyName(1)));
    std::string error;
    const auto review = AutoBackup::ManagedCopies(path, error);
    ASSERT_TRUE(error.empty()) << error;
    fs::rename(path + ".bak-v10", path + ".bak-v11");

    EXPECT_FALSE(AutoBackup::DeleteAll(path, &review).empty());
    EXPECT_TRUE(fs::exists(path + ".bak-v11"));
    EXPECT_TRUE(fs::exists(folder / WeeklyName(1)));
    EXPECT_TRUE(fs::exists(folder / "restore.txt"));

    const auto updated = AutoBackup::ManagedCopies(path, error);
    ASSERT_TRUE(error.empty()) << error;
    EXPECT_TRUE(AutoBackup::DeleteAll(path, &updated).empty());
    EXPECT_FALSE(fs::exists(path + ".bak-v11"));
    EXPECT_FALSE(fs::exists(folder / WeeklyName(1)));
    EXPECT_FALSE(fs::exists(folder / "restore.txt"));
}

TEST(HistorySafety, CleanupRecognizesInterruptedCopiesWithoutMatchingOtherDatabasesOrExports) {
    TempDirectory temp;
    const auto path = (temp.path / "omnistats.db").string();
    fs::create_directory(temp.path / "backups");
    const std::vector<std::string> copies = {
        "backups/" + WeeklyName(2) + ".tmp-347-journal",
        "omnistats.db.bak-fk-1234567890-wal",
        "omnistats.db.bak-v12.tmp-234",
        "omnistats.db.restore",
        "omnistats.db.restore-123-shm",
    };
    for (const auto& copy : copies)
        std::ofstream(temp.path / copy) << "interrupted";
    std::ofstream(path + "-wal") << "active";
    std::ofstream(path + ".bak-v12.tmp-personal") << "export";
    std::string error;
    EXPECT_EQ(AutoBackup::ManagedCopies(path, error), copies) << error;
    EXPECT_TRUE(AutoBackup::DeleteAll(path).empty());
    for (const auto& copy : copies)
        EXPECT_FALSE(fs::exists(temp.path / copy));
    EXPECT_TRUE(fs::exists(path + "-wal"));
    EXPECT_TRUE(fs::exists(path + ".bak-v12.tmp-personal"));
}

TEST(HistorySafety, RestoreRejectsIncompleteCurrentSchemaAndFutureVersionsBeforeReplacingHistory) {
    using database::repository::Migrations;
    using database::sqlite::Connection;
    TempDirectory temp;
    const auto path = (temp.path / "omnistats.db").string();
    {
        DatabaseManager db;
        ASSERT_TRUE(db.Initialize(path));
        db.SaveMatch(Match("one", true, 1'700'000'000));
        ASSERT_TRUE(AutoBackup::RunIfDue(path));
        db.SaveMatch(Match("two", true, 1'700'000'600));
    }
    const auto folder = temp.path / "backups";
    const auto good = AutoBackup::List(path).front().name;
    fs::copy_file(folder / good, folder / WeeklyName(1));
    {
        auto bad = Connection::Open((folder / WeeklyName(1)).string());
        bad.Execute("DROP TABLE MatchEvents;");
    }
    fs::last_write_time(folder / WeeklyName(1), fs::file_time_type::clock::now() + std::chrono::hours(1));
    const auto candidate = AutoBackup::NewestUsable(path);
    ASSERT_TRUE(candidate);
    EXPECT_EQ(candidate->name, good);
    ASSERT_TRUE(AutoBackup::RequestRestore(path, WeeklyName(1)));
    const auto rejected = AutoBackup::ApplyRequestedRestore(path);
    ASSERT_TRUE(rejected);
    EXPECT_FALSE(rejected->ok);
    EXPECT_FALSE(rejected->needsNewer);
    EXPECT_NE(rejected->error.find("MatchEvents"), std::string::npos) << rejected->error;
    EXPECT_FALSE(AutoBackup::ApplyRequestedRestore(path));
    EXPECT_EQ(Matches(path), 2);

    {
        auto future = Connection::Open((folder / WeeklyName(1)).string());
        future.SetUserVersion(Migrations::LatestVersion() + 1);
    }
    const auto refused = AutoBackup::Restore(path, WeeklyName(1));
    EXPECT_FALSE(refused.ok);
    EXPECT_TRUE(refused.needsNewer);
    EXPECT_NE(refused.error.find("Needs newer OmniStats"), std::string::npos);
    EXPECT_EQ(Matches(path), 2);

    Connection::Open(path).SetUserVersion(Migrations::LatestVersion() + 1);
    const auto downgrade = AutoBackup::Restore(path, good);
    EXPECT_FALSE(downgrade.ok);
    EXPECT_TRUE(downgrade.needsNewer);
    EXPECT_EQ(Connection::OpenReadOnly(path).UserVersion(), Migrations::LatestVersion() + 1);
    std::string error;
    EXPECT_EQ(AutoBackup::ManagedCopies(path, error).size(), 2u) << error;
}

TEST(HistorySafety, LockedRequestCannotRestoreUntilClaimedAndNewGamesSurviveTwoRestarts) {
    using database::sqlite::Connection;
    TempDirectory temp;
    const auto path = (temp.path / "omnistats.db").string();
    const auto folder = temp.path / "backups";
    fs::create_directory(folder);
    SeedLegacyHistory(folder / WeeklyName(1));
    {
        DatabaseManager db;
        ASSERT_TRUE(db.Initialize(path));
        db.SaveMatch(Match("working", true, 1'700'000'000));
    }
    ASSERT_TRUE(AutoBackup::RequestRestore(path, WeeklyName(1)));
    HANDLE locked = CreateFileW((folder / "restore.txt").c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                nullptr, OPEN_EXISTING, 0, nullptr);
    ASSERT_NE(locked, INVALID_HANDLE_VALUE);
    const auto blocked = AutoBackup::ApplyRequestedRestore(path);
    CloseHandle(locked);
    ASSERT_TRUE(blocked);
    EXPECT_FALSE(blocked->ok);
    EXPECT_TRUE(blocked->pending);
    EXPECT_NE(blocked->error.find("restore.txt"), std::string::npos);
    {
        DatabaseManager db;
        ASSERT_TRUE(db.Initialize(path));
        EXPECT_EQ(Count(db, "SELECT count(*) FROM Matches WHERE match_guid='working';"), 1);
    }

    const auto restored = AutoBackup::ApplyRequestedRestore(path);
    ASSERT_TRUE(restored);
    ASSERT_TRUE(restored->ok) << restored->error;
    EXPECT_EQ(Connection::OpenReadOnly(path).UserVersion(), database::repository::Migrations::LatestVersion());
    EXPECT_EQ(Connection::OpenReadOnly((folder / WeeklyName(1)).string()).UserVersion(), 0);
    {
        DatabaseManager db;
        ASSERT_TRUE(db.Initialize(path)) << db.InitializationError();
        EXPECT_EQ(Count(db, "SELECT count(*) FROM Matches WHERE match_guid='legacy';"), 1);
        db.SaveMatch(Match("after", true, 1'700'000'600));
    }
    for (int restart = 0; restart < 2; ++restart) {
        EXPECT_FALSE(AutoBackup::ApplyRequestedRestore(path));
        DatabaseManager db;
        ASSERT_TRUE(db.Initialize(path));
        EXPECT_EQ(Count(db, "SELECT count(*) FROM Matches WHERE match_guid IN ('legacy','after');"), 2);
    }
}

TEST(HistorySafety, FailedRestoreCannotUnlinkLiveWalOrConsumeAnExport) {
    using database::sqlite::Connection;
    TempDirectory temp;
    const auto path = (temp.path / "omnistats.db").string();
    {
        DatabaseManager db;
        ASSERT_TRUE(db.Initialize(path));
        db.SaveMatch(Match("one", true, 1'700'000'000));
        ASSERT_TRUE(AutoBackup::RunIfDue(path));
    }
    const auto good = AutoBackup::List(path).front().name;
    const auto folder = temp.path / "backups";
    fs::copy_file(folder / good, folder / "omnistats-export.db");
    EXPECT_FALSE(AutoBackup::RequestRestore(path, "omnistats-export.db"));
    std::ofstream(folder / "restore.txt") << "../backups/" + good;
    const auto invalid = AutoBackup::ApplyRequestedRestore(path);
    ASSERT_TRUE(invalid);
    EXPECT_FALSE(invalid->ok);
    EXPECT_FALSE(AutoBackup::ApplyRequestedRestore(path));
    {
        auto writer = Connection::Open(path);
        writer.Execute("PRAGMA journal_mode=WAL; PRAGMA wal_autocheckpoint=0;");
        auto reader = Connection::OpenReadOnly(path);
        reader.Execute("BEGIN; SELECT COUNT(*) FROM Matches;");
        writer.Execute("INSERT INTO Matches(match_guid) VALUES ('in-wal');");
        EXPECT_FALSE(AutoBackup::Restore(path, good).ok);
        EXPECT_TRUE(fs::exists(path + "-wal"));
    }
    EXPECT_EQ(Matches(path), 2);
    EXPECT_TRUE(fs::exists(folder / "omnistats-export.db"));
}
