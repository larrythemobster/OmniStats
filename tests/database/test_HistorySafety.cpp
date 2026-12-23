#include "../TestWait.hpp"
#include "database/DatabaseManager.hpp"
#include "database/sqlite/Connection.hpp"
#include "database/sqlite/Statement.hpp"

#include <gtest/gtest.h>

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
