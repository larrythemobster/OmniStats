#include <gtest/gtest.h>
#include "../TestWait.hpp"
#include "HistoryTestQueries.hpp"
#include "RatingSchemaFixture.hpp"
#include "TempDirectory.hpp"
#include "database/DatabaseManager.hpp"
#include "database/repository/HistoryRepository.hpp"
#include "database/repository/MatchRepository.hpp"
#include "database/repository/Migrations.hpp"
#include "database/repository/SessionRepository.hpp"
#include "database/repository/TransferService.hpp"
#include "database/sqlite/Statement.hpp"
#include "core/game/MatchAnalytics.hpp"
#include <memory>
#include <filesystem>
#include <chrono>
#include <thread>
#include <fstream>
#include <future>
#include <nlohmann/json.hpp>
#include "utils/Storage.hpp"
#include "utils/Env.hpp"

class DatabaseManagerTest : public ::testing::Test {
  protected:
    void SetUp() override {
        dbManager = std::make_shared<DatabaseManager>();
        // Initialize in-memory database to avoid disk I/O
        ASSERT_TRUE(dbManager->Initialize(":memory:"));
    }

    std::shared_ptr<const InsightsHistory> LoadInsights(std::string_view account) {
        auto& model = dbManager->InsightsModel();
        model.Use(account);
        if (!WaitForTestCondition([&] { return model.Read().state == database::ReadState::Ready; })) return {};
        return model.Read().value;
    }

    TempDirectory tempDir;
    std::shared_ptr<DatabaseManager> dbManager;
};

TEST_F(DatabaseManagerTest, TournamentBracketUsesOfficialMatchesInWindowAndWaitsForResults) {
    using Tournaments::BracketResult;
    const char* seed = R"(
        INSERT INTO Matches (id, timestamp, win, match_guid, playlist_id, result_pending) VALUES
            (1, datetime( 999, 'unixepoch'), 1, 'previous-win', 34, 0),
            (2, datetime(1100, 'unixepoch'), 1, 'custom-win', 22, 0),
            (3, datetime(1120, 'unixepoch'), 0, 'first-loss', 34, 0),
            (4, datetime(1140, 'unixepoch'), 0, 'pending', 34, 1),
            (5, datetime(1150, 'unixepoch'), 1, 'advanced', 34, 0),
            (6, datetime(1160, 'unixepoch'), 0, 'later-loss', 34, 0),
            (7, datetime(1900, 'unixepoch'), 1, 'second-chance-win', 34, 0);
        INSERT INTO MatchPlayers (match_id, primary_id, is_opponent) VALUES
            (1, 'Steam|lost', 0), (2, 'Steam|lost', 0), (3, 'Steam|lost', 0),
            (4, 'Steam|pending', 0), (5, 'Steam|advanced', 0), (6, 'Steam|advanced', 0),
            (7, 'Steam|lost', 0), (5, 'Steam|skipped', 1);
    )";
    database::sqlite::Connection connection(dbManager->GetRawDb(), false);
    connection.Execute(seed);
    auto result = [&](const std::string& player, std::string_view observed = {}) {
        return database::repository::HistoryRepository::GetTournamentBracketResult(connection, player, 1000, 1900, observed);
    };
    EXPECT_EQ(result("Steam|lost", "first-loss"), BracketResult::Lost);
    EXPECT_EQ(result("Steam|lost", "not-yet-saved"), BracketResult::Unknown);
    EXPECT_EQ(result("Steam|pending", "pending"), BracketResult::Unknown);
    EXPECT_EQ(result("Steam|advanced", "later-loss"), BracketResult::Advanced);
    EXPECT_EQ(result("Steam|skipped"), BracketResult::NoMatch);
}

TEST_F(DatabaseManagerTest, PendingResultsDoNotAffectFullHistoryRecordsOrInsights) {
    const char* seed = R"(
        WITH RECURSIVE ids(id) AS (
            SELECT 1 UNION ALL SELECT id + 1 FROM ids WHERE id < 602
        )
        INSERT INTO Matches
            (id, timestamp, arena, win, match_guid, playlist_id, gamemode, player_count, result_pending)
        SELECT id, datetime('2026-01-01', '+' || id || ' minutes'), 'DFH Stadium',
               CASE WHEN id <= 550 OR id = 602 THEN 1 ELSE 0 END,
               'pending-record-' || id, 11, '2v2', 4, CASE WHEN id = 602 THEN 1 ELSE 0 END
        FROM ids;
        INSERT INTO MatchPlayers (match_id, primary_id, name, team, mmr)
        SELECT id, 'Steam|records', 'Player', 0, 1200 FROM Matches;
    )";
    ASSERT_EQ(sqlite3_exec(dbManager->GetRawDb(), seed, nullptr, nullptr, nullptr), SQLITE_OK);
    int wins, losses, played;
    dbManager->GetGamemodeStats("Steam|records", "2v2", wins, losses, played);
    EXPECT_EQ(wins, 550);
    EXPECT_EQ(losses, 51);
    EXPECT_EQ(played, 601);
    int currentWins, currentLosses, longestWins, longestLosses;
    dbManager->GetStreakStats(
        "Steam|records", currentWins, currentLosses, longestWins, longestLosses);
    EXPECT_EQ(currentWins, 0);
    EXPECT_EQ(currentLosses, 51);
    EXPECT_EQ(longestWins, 550);
    EXPECT_EQ(longestLosses, 51);
    const auto insights = LoadInsights("Steam|records");
    ASSERT_TRUE(insights);
    const auto& outcomes = insights->outcomes;
    ASSERT_EQ(outcomes.size(), 601u);
    EXPECT_TRUE(outcomes.front().win);
    EXPECT_FALSE(outcomes.back().win);
    const auto& context = insights->mmrContext;
    ASSERT_EQ(context.size(), 601u);
    EXPECT_TRUE(context.front().win);
    EXPECT_FALSE(context.back().win);
}

TEST_F(DatabaseManagerTest, MatchRepositoryReportsCommittedPersistenceOutcome) {
    using Repository = database::repository::MatchRepository;
    using Outcome = Repository::SaveOutcome;
    database::sqlite::Connection connection(dbManager->GetRawDb(), false);

    MatchSaveSnapshot match;
    match.arenaName = "DFH Stadium";
    match.matchGuid = "outcome-confirm";
    match.playlistId = 11;
    match.myTeam = 0;
    match.winnerTeam = 0;
    match.validResult = true;
    match.resultPending = true;
    match.myPrimaryId = "Steam|outcome";
    match.roster[match.myPrimaryId] = PlayerData{
        .primaryId = match.myPrimaryId, .name = "Player", .team = 0};
    EXPECT_EQ(Repository::SaveMatch(connection, match), Outcome::Inserted);
    EXPECT_EQ(Repository::SaveMatch(connection, match), Outcome::Skipped);
    match.resultPending = false;
    EXPECT_EQ(Repository::SaveMatch(connection, match), Outcome::Confirmed);
    EXPECT_EQ(Repository::SaveMatch(connection, match), Outcome::Skipped);

    match.matchGuid = "outcome-void";
    match.resultPending = true;
    EXPECT_EQ(Repository::SaveMatch(connection, match), Outcome::Inserted);
    match.resultPending = false;
    match.validResult = false;
    EXPECT_EQ(Repository::SaveMatch(connection, match), Outcome::Removed);
    EXPECT_EQ(Repository::SaveMatch(connection, match), Outcome::Skipped);

    match.validResult = true;
    match.matchGuid = "outcome-failed";
    ASSERT_EQ(sqlite3_exec(connection.Handle(),
                           "CREATE TRIGGER reject_outcome BEFORE INSERT ON Matches BEGIN SELECT RAISE(ABORT, 'test'); END;",
                           nullptr, nullptr, nullptr),
              SQLITE_OK);
    EXPECT_EQ(Repository::SaveMatch(connection, match), Outcome::Failed);
    ASSERT_EQ(sqlite3_exec(connection.Handle(), "DROP TRIGGER reject_outcome;", nullptr, nullptr, nullptr), SQLITE_OK);
    EXPECT_EQ(Repository::SaveMatch(connection, match), Outcome::Inserted);
}

TEST_F(DatabaseManagerTest, QueuedSelectionReselectionPublishesLatestHistoryAndInsights) {
    const char* seed = R"(
        INSERT INTO Matches (id, timestamp, win, match_guid, gamemode, result_pending) VALUES
            (1, '2026-01-01 12:00:00', 1, 'selection-a', '2v2', 0),
            (2, '2026-01-01 12:05:00', 0, 'selection-b', '1v1', 0);
        INSERT INTO MatchPlayers (match_id, primary_id, name, team, mmr, is_opponent) VALUES
            (1, 'Steam|A', 'A', 0, 1200, 0),
            (2, 'Steam|B', 'B', 0, 900, 0);
    )";
    ASSERT_EQ(sqlite3_exec(dbManager->GetRawDb(), seed, nullptr, nullptr, nullptr), SQLITE_OK);
    struct Gate {
        std::promise<void> entered;
        TestReleaseGate release;
    } gate;
    auto entered = gate.entered.get_future();
    ASSERT_EQ(sqlite3_create_function_v2(dbManager->GetRawDb(), "block_selection", 0, SQLITE_UTF8, &gate, [](sqlite3_context* context, int, sqlite3_value**) {
            auto& gate = *static_cast<Gate*>(sqlite3_user_data(context));
            gate.entered.set_value();
            gate.release.Wait();
            sqlite3_result_int(context, 1); }, nullptr, nullptr, nullptr), SQLITE_OK);
    ASSERT_EQ(sqlite3_exec(dbManager->GetRawDb(),
                           "CREATE TEMP TRIGGER block_selection_trigger BEFORE INSERT ON Settings "
                           "WHEN NEW.key = 'selection_gate' BEGIN SELECT block_selection(); END;",
                           nullptr, nullptr, nullptr),
              SQLITE_OK);

    dbManager->AsyncSetSetting("selection_gate", "ready");
    const bool blocked = entered.wait_for(std::chrono::seconds(3)) == std::future_status::ready;
    if (blocked) {
        auto& lifetime = dbManager->LifetimeMmrModel();
        auto& recent = dbManager->RecentMatchesModel();
        lifetime.Use(LifetimeMmrKey::View{"Steam|A", "2v2"});
        lifetime.Use(LifetimeMmrKey::View{"Steam|B", "1v1"});
        lifetime.Use(LifetimeMmrKey::View{"Steam|A", "2v2"});
        recent.Use(RecentMatchesKey::View{"Steam|A", 20});
        recent.Use(RecentMatchesKey::View{"Steam|B", 10});
        recent.Use(RecentMatchesKey::View{"Steam|A", 20});
        dbManager->AccountStatsModel().Use("Steam|A");
        dbManager->AccountStatsModel().Use("Steam|B");
        dbManager->AccountStatsModel().Use("Steam|A");
        dbManager->InsightsModel().Use("Steam|A");
        dbManager->InsightsModel().Use("Steam|B");
        dbManager->InsightsModel().Use("Steam|A");
    }
    EXPECT_TRUE(gate.release.Release()) << "Selection writer gate timed out after 10 seconds";
    const bool accountReady = blocked && WaitForTestCondition([&] {
                                  return dbManager->AccountStatsModel().Read().state == database::ReadState::Ready;
                              });
    const auto account = dbManager->AccountStatsModel().Read().value;
    const auto insights = blocked ? LoadInsights("Steam|A") : nullptr;
    ASSERT_TRUE(blocked);
    ASSERT_TRUE(WaitForTestCondition([&] {
        return dbManager->LifetimeMmrModel().Read().state == database::ReadState::Ready &&
               dbManager->RecentMatchesModel().Read().state == database::ReadState::Ready;
    }));
    EXPECT_EQ(dbManager->LifetimeMmrModel().Read().value->ratings, std::vector<float>{1200.0f});
    const auto history = dbManager->RecentMatchesModel().Read().value;
    ASSERT_EQ(history->size(), 1u);
    EXPECT_EQ(history->front().matchGuid, "selection-a");
    ASSERT_TRUE(accountReady && account);
    EXPECT_EQ(account->currentWins, 1);
    EXPECT_EQ(account->currentLosses, 0);
    ASSERT_TRUE(insights);
    ASSERT_EQ(insights->outcomes.size(), 1u);
    EXPECT_TRUE(insights->outcomes.front().win);
}

TEST_F(DatabaseManagerTest, WidgetRefreshAdmissionReportsOverloadAndAcceptsRetry) {
    struct Gate {
        std::promise<void> entered;
        TestReleaseGate release;
    } gate;
    auto entered = gate.entered.get_future();
    ASSERT_EQ(sqlite3_create_function_v2(dbManager->GetRawDb(), "block_overload", 0, SQLITE_UTF8, &gate, [](sqlite3_context* context, int, sqlite3_value**) {
            auto& gate = *static_cast<Gate*>(sqlite3_user_data(context));
            gate.entered.set_value();
            gate.release.Wait();
            sqlite3_result_int(context, 1); }, nullptr, nullptr, nullptr), SQLITE_OK);
    ASSERT_EQ(sqlite3_exec(dbManager->GetRawDb(),
                           "CREATE TEMP TRIGGER block_overload_trigger BEFORE INSERT ON Settings "
                           "WHEN NEW.key = 'overload_gate' BEGIN SELECT block_overload(); END;",
                           nullptr, nullptr, nullptr),
              SQLITE_OK);
    dbManager->AsyncSetSetting("overload_gate", "ready");
    const bool blocked = entered.wait_for(std::chrono::seconds(3)) == std::future_status::ready;
    if (blocked) {
        for (int i = 0; i < 101; ++i)
            dbManager->AsyncSetSetting("overload-fill", std::to_string(i));
        EXPECT_EQ(dbManager->LifetimeMmrModel().Use(LifetimeMmrKey::View{"Steam|A", "2v2"}).state, database::ReadState::Failed);
        EXPECT_EQ(dbManager->RecentMatchesModel().Use(RecentMatchesKey::View{"Steam|A", 20}).state, database::ReadState::Failed);
        EXPECT_EQ(dbManager->AccountStatsModel().Use("Steam|A").state, database::ReadState::Failed);
        EXPECT_EQ(dbManager->DetailedStatsSummaryModel().Use({}).state, database::ReadState::Failed);
        EXPECT_EQ(dbManager->SeasonSummariesModel().Use("Steam|A").state, database::ReadState::Failed);
        EXPECT_EQ(dbManager->InsightsModel().Use("Steam|A").state, database::ReadState::Failed);
        EXPECT_EQ(dbManager->MatchPageModel().Use({MatchQuery{.account = "Steam|A"}}).state, database::ReadState::Failed);
        EXPECT_EQ(dbManager->MatchDetailModel().Use({1, "Steam|A"}).state, database::ReadState::Failed);
        dbManager->AsyncSetSetting("overload-barrier", "done");
    }
    EXPECT_TRUE(gate.release.Release()) << "Overload writer gate timed out after 10 seconds";
    ASSERT_TRUE(blocked);
    ASSERT_TRUE(WaitForTestCondition([&] { return dbManager->GetSetting("overload-barrier") == "done"; }));
    ASSERT_TRUE(WaitForTestCondition([&] {
        return dbManager->LifetimeMmrModel().Use(LifetimeMmrKey::View{"Steam|A", "2v2"}).state == database::ReadState::Ready &&
               dbManager->RecentMatchesModel().Use(RecentMatchesKey::View{"Steam|A", 20}).state == database::ReadState::Ready;
    }));
    EXPECT_TRUE(dbManager->LifetimeMmrModel().Read().value->ratings.empty());
    EXPECT_TRUE(dbManager->RecentMatchesModel().Read().value->empty());

    ASSERT_TRUE(WaitForTestCondition([&] {
        return dbManager->AccountStatsModel().Use("Steam|A").state == database::ReadState::Ready;
    }));
    ASSERT_TRUE(WaitForTestCondition([&] {
        return dbManager->DetailedStatsSummaryModel().Use({}).state == database::ReadState::Ready;
    }));
    ASSERT_TRUE(WaitForTestCondition([&] {
        return dbManager->SeasonSummariesModel().Use("Steam|A").state == database::ReadState::Ready;
    }));
    ASSERT_TRUE(WaitForTestCondition([&] {
        return dbManager->InsightsModel().Use("Steam|A").state == database::ReadState::Ready;
    }));
    ASSERT_TRUE(WaitForTestCondition([&] {
        return dbManager->MatchPageModel().Use({MatchQuery{.account = "Steam|A"}}).state == database::ReadState::Ready &&
               dbManager->MatchDetailModel().Use({1, "Steam|A"}).state == database::ReadState::Ready;
    }));
    EXPECT_TRUE(dbManager->MatchPageModel().Read().value->rows.empty());
    EXPECT_FALSE(dbManager->MatchDetailModel().Read().value->found);
}

TEST_F(DatabaseManagerTest, StartupBackfillsUnlinkedMatchesBeforeInsightsLoads) {
    const std::string account = "Steam|insights-snapshot";
    const char* seed = R"(
        INSERT INTO Matches (id, timestamp, win, match_guid, gamemode, result_pending) VALUES
            (1, '2026-01-01 12:00:00', 1, 'insights-1', '2v2', 0),
            (2, '2026-01-01 12:05:00', 0, 'insights-2', '2v2', 0);
        INSERT INTO MatchPlayers (match_id, primary_id, name, team, mmr, is_opponent) VALUES
            (1, 'Steam|insights-snapshot', 'Player', 0, 1200, 0),
            (1, 'Steam|insights-opponent', 'Opponent', 1, 1200, 1),
            (2, 'Steam|insights-snapshot', 'Player', 0, 1190, 0),
            (2, 'Steam|insights-opponent', 'Opponent', 1, 1200, 1);
    )";
    const auto path = (tempDir.path / "unlinked.sqlite").string();
    {
        DatabaseManager oldDatabase;
        ASSERT_TRUE(oldDatabase.Initialize(path));
        ASSERT_EQ(sqlite3_exec(oldDatabase.GetRawDb(), seed, nullptr, nullptr, nullptr), SQLITE_OK);
    }
    dbManager = std::make_shared<DatabaseManager>();
    ASSERT_TRUE(dbManager->Initialize(path));
    const auto snapshot = LoadInsights(account);
    ASSERT_TRUE(snapshot);
    ASSERT_EQ(snapshot->outcomes.size(), 2u);
    EXPECT_TRUE(snapshot->outcomes.front().win);
    EXPECT_FALSE(snapshot->outcomes.back().win);
    EXPECT_EQ(snapshot->mmrContext.size(), 2u);
    ASSERT_EQ(snapshot->people.size(), 1u);
    EXPECT_EQ(snapshot->people.front().winsAgainst, 1);
    EXPECT_EQ(snapshot->people.front().lossesAgainst, 1);
    ASSERT_EQ(snapshot->sessions.size(), 1u);
    EXPECT_EQ(snapshot->sessions.front().Games(), 2);
}

TEST_F(DatabaseManagerTest, SessionReadsAndInsightsDoNotWaitForFileBackedWriter) {
    dbManager = std::make_shared<DatabaseManager>();
    ASSERT_TRUE(dbManager->Initialize((tempDir.path / "reader-lock.sqlite").string()));
    const std::string account = "Steam|reader";
    SessionRecap recap;
    recap.valid = true;
    recap.account = account;
    recap.totals.wins = 1;
    const auto id = dbManager->SaveSession(recap);
    ASSERT_GT(id, 0);
    ASSERT_EQ(sqlite3_exec(dbManager->GetRawDb(), R"(
        INSERT INTO Matches (id, win, match_guid) VALUES (1, 1, 'unlinked-reader');
        INSERT INTO MatchPlayers (match_id, primary_id, is_opponent) VALUES (1, 'Steam|reader', 0);
        CREATE TEMP TRIGGER gate_writer BEFORE INSERT ON Settings
        WHEN NEW.key = 'writer-gate' BEGIN SELECT hold_writer(); END;
    )",
                           nullptr, nullptr, nullptr),
              SQLITE_OK);

    struct Gate {
        std::promise<void> entered;
        TestReleaseGate release;
    } gate;
    auto entered = gate.entered.get_future();
    ASSERT_EQ(sqlite3_create_function_v2(dbManager->GetRawDb(), "hold_writer", 0, SQLITE_UTF8, &gate, [](sqlite3_context* context, int, sqlite3_value**) {
                                                auto& gate = *static_cast<Gate*>(sqlite3_user_data(context));
                                                gate.entered.set_value();
                                                gate.release.Wait(); }, nullptr, nullptr, nullptr), SQLITE_OK);
    // The shared queue would serialize a queued writer and the Insights job.
    auto writer = std::async(std::launch::async, [&] { return dbManager->SetSetting("writer-gate", "done"); });
    const bool held = entered.wait_for(std::chrono::seconds(3)) == std::future_status::ready;
    auto reads = std::async(std::launch::async, [&] {
        const auto sessions = dbManager->ListSessions(account);
        const auto loaded = dbManager->GetSession(id);
        const auto insights = LoadInsights(account);
        return sessions.size() == 1 && loaded.id == id && insights && insights->sessions.size() == 1 &&
               insights->outcomes.size() == 1;
    });
    const bool readWhileHeld = held && reads.wait_for(std::chrono::seconds(3)) == std::future_status::ready;
    EXPECT_TRUE(gate.release.Release()) << "File-backed writer gate timed out after 10 seconds";
    EXPECT_TRUE(writer.get());
    EXPECT_TRUE(readWhileHeld);
    EXPECT_TRUE(reads.get());
}

TEST_F(DatabaseManagerTest, InsightsSqlFailuresDoNotPublishPartialOrEmptyHistory) {
    const std::string account = "Steam|insights-failure";
    auto& slot = dbManager->InsightsModel();
    const auto ready = LoadInsights(account);
    ASSERT_TRUE(ready);
    EXPECT_TRUE(ready->outcomes.empty());
    EXPECT_TRUE(ready->sessions.empty());

    const std::pair<const char*, const char*> columns[] = {
        {"ImportedEncounters", "wins_with"}, {"Matches", "gamemode"}, {"MatchPlayers", "mmr_estimated"}, {"Sessions", "totals_json"}, {"MatchAnalytics", "data"}};
    for (const auto& [table, column] : columns) {
        SCOPED_TRACE(table);
        const std::string rename = std::string("ALTER TABLE ") + table + " RENAME COLUMN ";
        ASSERT_EQ(sqlite3_exec(dbManager->GetRawDb(), (rename + column + " TO insights_broken;").c_str(),
                               nullptr, nullptr, nullptr),
                  SQLITE_OK);
        const auto lastReady = slot.Read().value;
        slot.Invalidate(account);
        ASSERT_TRUE(WaitForTestCondition([&] { return slot.Read().state == database::ReadState::Failed; }));
        EXPECT_EQ(slot.Read().value, lastReady);
        ASSERT_EQ(sqlite3_exec(dbManager->GetRawDb(), (rename + "insights_broken TO " + column + ";").c_str(),
                               nullptr, nullptr, nullptr),
                  SQLITE_OK);
        ASSERT_TRUE(WaitForTestCondition([&] { return slot.Use(account).state == database::ReadState::Ready; }));
        ASSERT_TRUE(slot.Read().value);
        EXPECT_TRUE(slot.Read().value->outcomes.empty());
    }
}

TEST_F(DatabaseManagerTest, DejaVuImportRefreshesAlreadyLoadedInsights) {
    const std::string account = "Steam|76561198000000001|0";
    const auto before = LoadInsights(account);
    ASSERT_TRUE(before);
    ASSERT_TRUE(before->people.empty());

    const auto path = tempDir.path / "player_counter.json";
    std::ofstream(path) << R"({"players": {
        "76561198000000002": {"name": "Rival", "playlistData": {"13": {"records": {"against": {"wins": 3}}}}}
    }})";
    const auto result = dbManager->ImportDejaVuHistory(path, account);
    ASSERT_TRUE(result.imported) << result.error;
    const auto after = LoadInsights(account);
    ASSERT_TRUE(after);
    ASSERT_EQ(after->people.size(), 1u);
    EXPECT_EQ(after->people.front().primaryId, "Steam|76561198000000002|0");
    EXPECT_EQ(after->people.front().winsAgainst, 3);
}

TEST_F(DatabaseManagerTest, AccountStatsRefreshMatchesIndividualQueries) {
    const char* seed = R"(
        INSERT INTO Matches (id, timestamp, win, match_guid, gamemode, result_pending) VALUES
            (1, '2026-01-01 00:00:01', 1, 'summary-1', '2v2', 0),
            (2, '2026-01-01 00:00:02', 0, 'summary-2', '2v2', 0),
            (3, '2026-01-01 00:00:03', 1, 'summary-3', 'hoops', 0),
            (4, '2026-01-01 00:00:04', 0, 'summary-4', 'casual', 1),
            (5, '2026-01-01 00:00:05', 1, 'summary-5', 't', 0),
            (6, '2026-01-01 00:00:06', 0, 'summary-6', '3v3', 0),
            (7, '2026-01-01 00:00:07', 1, 'summary-7', 'custom', 0);
        INSERT INTO MatchPlayers (match_id, primary_id, is_opponent) VALUES
            (1, 'Steam|summary', 0), (2, 'Steam|summary', 0),
            (3, 'Steam|summary', 0), (4, 'Steam|summary', 0),
            (5, 'Steam|summary', 0), (6, 'Steam|other', 0),
            (7, 'Steam|summary', 0);
    )";
    ASSERT_EQ(sqlite3_exec(dbManager->GetRawDb(), seed, nullptr, nullptr, nullptr), SQLITE_OK);
    auto& model = dbManager->AccountStatsModel();
    model.Use("Steam|summary");
    ASSERT_TRUE(WaitForTestCondition([&] { return model.Read().state == database::ReadState::Ready; }));
    const auto stats = model.Read().value;
    ASSERT_TRUE(stats);
    EXPECT_EQ(stats->gamemodes.at("2v2").wins, 1);
    EXPECT_EQ(stats->gamemodes.at("2v2").losses, 1);
    EXPECT_EQ(stats->gamemodes.at("hoops").total, 1);
    EXPECT_FALSE(stats->gamemodes.contains("casual"));
    EXPECT_FALSE(stats->gamemodes.contains("3v3"));
    EXPECT_EQ(stats->gamemodes.at("t").total, 1);
    EXPECT_EQ(stats->currentWins, 3);
    EXPECT_EQ(stats->longestWins, 3);
    EXPECT_EQ(stats->longestLosses, 1);
    for (const auto& mode : {"1v1", "2v2", "3v3", "hoops", "rumble", "dropshot", "snowday", "heatseeker", "casual", "t"}) {
        int wins, losses, total;
        dbManager->GetGamemodeStats("Steam|summary", mode, wins, losses, total);
        const auto found = stats->gamemodes.find(mode);
        const auto record = found == stats->gamemodes.end() ? GamemodeStat{} : found->second;
        EXPECT_EQ(record.wins, wins) << mode;
        EXPECT_EQ(record.losses, losses) << mode;
        EXPECT_EQ(record.total, total) << mode;
    }

    const auto switched = model.Use("Steam|missing");
    EXPECT_EQ(switched.state, database::ReadState::Loading);
    EXPECT_FALSE(switched.value);
    ASSERT_TRUE(WaitForTestCondition([&] { return model.Read().state == database::ReadState::Ready; }));
    const auto empty = model.Read().value;
    ASSERT_TRUE(empty);
    EXPECT_EQ(empty->currentWins, 0);
    EXPECT_EQ(empty->currentLosses, 0);
    EXPECT_TRUE(empty->gamemodes.empty());
}

TEST_F(DatabaseManagerTest, StatsReadModelsDistinguishSqlFailuresFromEmptyResultsAndRetry) {
    using database::ReadState;
    auto& account = dbManager->AccountStatsModel();
    auto& summary = dbManager->DetailedStatsSummaryModel();
    const char* seed = R"(
        INSERT INTO Matches (id, timestamp, win, gamemode, result_pending)
            VALUES (1, '2026-01-01', 1, '2v2', 0);
        INSERT INTO MatchPlayers (match_id, primary_id) VALUES (1, 'Steam|A');
        INSERT INTO MatchLocalStats (match_id, stats_version) VALUES (1, 1);
    )";
    auto* raw = dbManager->GetRawDb();
    ASSERT_EQ(sqlite3_exec(raw, seed, nullptr, nullptr, nullptr), SQLITE_OK);
    ASSERT_EQ(sqlite3_exec(raw, "ALTER TABLE Matches RENAME COLUMN win TO hidden_win", nullptr, nullptr, nullptr), SQLITE_OK);
    account.Use("Steam|A");
    summary.Use({});
    ASSERT_TRUE(WaitForTestCondition([&] { return account.Read().state == ReadState::Failed; }));
    EXPECT_FALSE(account.Read().value);
    ASSERT_TRUE(WaitForTestCondition([&] { return summary.Read().state == ReadState::Ready; }));
    ASSERT_TRUE(summary.Read().value);
    EXPECT_EQ(summary.Read().value->matchCount, 1);

    ASSERT_EQ(sqlite3_exec(raw, "ALTER TABLE Matches RENAME COLUMN hidden_win TO win; "
                                "ALTER TABLE Matches RENAME COLUMN gamemode TO hidden_gamemode;",
                           nullptr, nullptr, nullptr),
              SQLITE_OK);
    account.InvalidateAll();
    ASSERT_TRUE(WaitForTestCondition([&] { return account.Read().state == ReadState::Failed; }));
    EXPECT_FALSE(account.Read().value);

    ASSERT_EQ(sqlite3_exec(raw, "ALTER TABLE Matches RENAME COLUMN hidden_gamemode TO gamemode; "
                                "ALTER TABLE MatchLocalStats RENAME COLUMN match_id TO hidden_match_id;",
                           nullptr, nullptr, nullptr),
              SQLITE_OK);
    const auto oldSummary = summary.Read();
    summary.InvalidateAll();
    ASSERT_TRUE(WaitForTestCondition([&] { return summary.Read().state == ReadState::Failed; }));
    EXPECT_EQ(summary.Read().value, oldSummary.value);
    EXPECT_EQ(summary.Read().revision, oldSummary.revision + 2);
    ASSERT_TRUE(WaitForTestCondition([&] { return account.Use("Steam|A").state == ReadState::Ready; }));
    const auto restoredAccount = account.Read().value;
    ASSERT_TRUE(restoredAccount);
    EXPECT_EQ(restoredAccount->currentWins, 1);
    EXPECT_EQ(restoredAccount->gamemodes.at("2v2").total, 1);

    ASSERT_EQ(sqlite3_exec(raw, "ALTER TABLE MatchLocalStats RENAME COLUMN hidden_match_id TO match_id", nullptr, nullptr, nullptr), SQLITE_OK);
    ASSERT_TRUE(WaitForTestCondition([&] { return summary.Use({}).state == ReadState::Ready; }));
    const auto restoredSummary = summary.Read();
    ASSERT_TRUE(restoredSummary.value);
    EXPECT_EQ(restoredSummary.value->matchCount, 1);
    EXPECT_EQ(restoredSummary.value->sinceDate, "2026-01-01");
    EXPECT_EQ(restoredSummary.revision, oldSummary.revision + 4);

    ASSERT_EQ(sqlite3_exec(raw, "DELETE FROM MatchLocalStats; DELETE FROM MatchPlayerStats;", nullptr, nullptr, nullptr), SQLITE_OK);
    summary.InvalidateAll();
    ASSERT_TRUE(WaitForTestCondition([&] { return summary.Read().state == ReadState::Ready; }));
    const auto emptySummary = summary.Read().value;
    ASSERT_TRUE(emptySummary);
    EXPECT_EQ(emptySummary->matchCount, 0);
    EXPECT_TRUE(emptySummary->sinceDate.empty());
}

TEST_F(DatabaseManagerTest, SeasonReadModelKeepsSameAccountValueAndClearsItOnAccountSwitch) {
    using database::ReadState;
    ASSERT_TRUE(dbManager->UpsertSeasons({{19, 100, 200, "official"}}));
    ASSERT_EQ(sqlite3_exec(dbManager->GetRawDb(), R"(
        INSERT INTO Matches(id, timestamp, playlist_id, win) VALUES(1, datetime(150, 'unixepoch'), 11, 1);
        INSERT INTO MatchPlayers(match_id, primary_id, mmr) VALUES(1, 'Steam|A', 1000);
    )",
                           nullptr, nullptr, nullptr),
              SQLITE_OK);
    auto& model = dbManager->SeasonSummariesModel();
    model.Use("Steam|A");
    ASSERT_TRUE(WaitForTestCondition([&] { return model.Read().state == ReadState::Ready; }));
    const auto ready = model.Read();
    ASSERT_TRUE(ready.value);
    ASSERT_EQ(ready.value->size(), 1u);
    ASSERT_EQ(ready.value->front().wins, 1);

    struct Gate {
        std::promise<void> entered;
        TestReleaseGate release;
    };
    std::promise<void> entry;
    auto entered = entry.get_future();
    auto* gate = new Gate{std::move(entry)};
    ASSERT_EQ(sqlite3_create_function_v2(dbManager->GetRawDb(), "block_seasons", 0, SQLITE_UTF8, gate, [](sqlite3_context* context, int, sqlite3_value**) {
            auto& gate = *static_cast<Gate*>(sqlite3_user_data(context));
            gate.entered.set_value();
            gate.release.Wait();
            sqlite3_result_int(context, 1); }, nullptr, nullptr, [](void* gate) { delete static_cast<Gate*>(gate); }), SQLITE_OK);
    ASSERT_EQ(sqlite3_exec(dbManager->GetRawDb(),
                           "CREATE TEMP TRIGGER block_season_refresh BEFORE INSERT ON Settings "
                           "WHEN NEW.key = 'season-gate' BEGIN SELECT block_seasons(); END;",
                           nullptr, nullptr, nullptr),
              SQLITE_OK);
    dbManager->AsyncSetSetting("season-gate", "entered");
    const bool blocked = entered.wait_for(std::chrono::seconds(3)) == std::future_status::ready;
    if (blocked) {
        model.Invalidate("Steam|A");
        const auto refreshing = model.Read();
        EXPECT_EQ(refreshing.state, ReadState::Loading);
        EXPECT_EQ(refreshing.value, ready.value);
        const auto switched = model.Use("Steam|B");
        EXPECT_EQ(switched.state, ReadState::Loading);
        EXPECT_FALSE(switched.value);
    }
    EXPECT_TRUE(gate->release.Release()) << "Season writer gate timed out after 10 seconds";
    ASSERT_TRUE(blocked);
    ASSERT_TRUE(WaitForTestCondition([&] { return model.Read().state == ReadState::Ready; }));
    ASSERT_TRUE(model.Read().value);
    ASSERT_EQ(model.Read().value->size(), 1u);
    EXPECT_EQ(model.Read().value->front().season.season, 19);
    EXPECT_EQ(model.Read().value->front().wins, 0);
}

TEST_F(DatabaseManagerTest, SeasonReadModelTracksCommittedMatchesForEveryParticipant) {
    using database::ReadState;
    ASSERT_TRUE(dbManager->UpsertSeasons({{19, 100, 300, "official"}}));
    using namespace database::repository;
    MatchSaveSnapshot match;
    match.arenaName = "DFH Stadium";
    match.endedAtUnixMs = 150'000;
    match.matchGuid = "season-match";
    match.playlistId = 11;
    match.myPrimaryId = "Steam|B";
    match.myTeam = 1;
    match.ratingCapture = MatchRatingCapture{"season-rating", 1};
    match.localRating = MatchRatingAttribution{.ratingKey = "2v2", .segment = "season-rating:1", .ordinal = 1, .coverage = RatingCoverage::Open, .pre = {RatingSideState::Observed, 1000, RatingEvidence{.source = "Tracker", .receivedAtMs = 149'000, .count = 50, .scope = "11", .effectiveFromMs = 149'000, .effectiveToMs = 149'000}}};
    match.winnerTeam = 0;
    match.validResult = true;
    match.roster["Steam|A"] = PlayerData{.primaryId = "Steam|A", .team = 0, .mmr = 900};
    match.roster["Steam|B"] = PlayerData{.primaryId = "Steam|B", .team = 1, .mmr = 1000};

    auto& model = dbManager->SeasonSummariesModel();
    const auto reached = [&](auto predicate) {
        return WaitForTestCondition([&] {
            const auto result = model.Read();
            return result.state == ReadState::Ready && result.value && result.value->size() == 1 &&
                   predicate(result.value->front());
        });
    };
    model.Use("Steam|B");
    ASSERT_TRUE(reached([](const auto& season) { return season.losses == 0; }));
    const auto revision = model.Read().revision;
    match.resultPending = true;
    dbManager->SaveMatch(match);
    EXPECT_EQ(model.Read().revision, revision);

    match.resultPending = false;
    match.roster.erase("Steam|B");
    dbManager->SaveMatch(match);
    ASSERT_TRUE(reached([](const auto& season) { return season.losses == 1 && season.peakMmr == 1000; }));
    auto accepted = *match.localRating;
    accepted.coverage = RatingCoverage::Covered;
    accepted.post = {RatingSideState::Observed, 1200,
                     RatingEvidence{.source = "Tracker", .receivedAtMs = 151'000, .count = 51, .scope = "11", .effectiveFromMs = 150'000, .effectiveToMs = 150'000}};
    dbManager->AsyncApplyRatingSpan({MatchRatingWrite{*match.ratingCapture, match.matchGuid, "Steam|B", std::move(accepted)}});
    ASSERT_TRUE(reached([](const auto& season) { return season.peakMmr == 1200; }));

    match.matchGuid = "season-second";
    match.ratingCapture.reset();
    match.localRating.reset();
    match.roster["Steam|B"] = PlayerData{.primaryId = "Steam|B", .team = 1, .mmr = 1100};
    dbManager->SaveMatch(match);
    ASSERT_TRUE(reached([](const auto& season) { return season.losses == 2; }));

    const auto sourcePath = (tempDir.path / "season-merge.db").string();
    {
        DatabaseManager source;
        ASSERT_TRUE(source.Initialize(sourcePath));
        match.endedAtUnixMs = 151'000;
        match.matchGuid = "season-imported";
        source.SaveMatch(match);
    }
    const auto merged = dbManager->MergeDatabase(sourcePath);
    ASSERT_TRUE(merged.success) << merged.error;
    ASSERT_EQ(merged.matchesImported, 1);
    ASSERT_TRUE(reached([](const auto& season) { return season.losses == 3; }));

    std::string error;
    ASSERT_TRUE(dbManager->DeleteLocalMatchHistory(error)) << error;
    EXPECT_TRUE(reached([](const auto& season) { return season.losses == 0 && season.peakMmr == 0; }));
}

TEST_F(DatabaseManagerTest, MergeKeepsProvisionalResultHiddenUntilConfirmation) {
    const auto directory = std::filesystem::temp_directory_path() /
                           ("omnistats_pending_merge_" + std::to_string(
                                                             std::chrono::steady_clock::now().time_since_epoch().count()));
    std::filesystem::create_directory(directory);
    const auto path = directory / "source.db";
    MatchSaveSnapshot match;
    match.arenaName = "DFH Stadium";
    match.matchGuid = "merged-pending";
    match.playlistId = 11;
    match.myTeam = 0;
    match.winnerTeam = 0;
    match.validResult = true;
    match.resultPending = true;
    match.myPrimaryId = "Steam|merged";
    match.roster[match.myPrimaryId] = PlayerData{
        .primaryId = match.myPrimaryId, .name = "Player", .team = 0};
    {
        DatabaseManager source;
        ASSERT_TRUE(source.Initialize(path.string()));
        source.SaveMatch(match);
    }
    const auto result = dbManager->MergeDatabase(path.string());
    std::filesystem::remove_all(directory);
    ASSERT_TRUE(result.success) << result.error;
    int wins, losses, played;
    dbManager->GetGamemodeStats(match.myPrimaryId, "2v2", wins, losses, played);
    EXPECT_EQ(played, 0);
    const auto pending = LoadInsights(match.myPrimaryId);
    ASSERT_TRUE(pending);
    EXPECT_TRUE(pending->outcomes.empty());
    match.resultPending = false;
    dbManager->SaveMatch(match);
    dbManager->GetGamemodeStats(match.myPrimaryId, "2v2", wins, losses, played);
    EXPECT_EQ(played, 1);
    EXPECT_EQ(wins, 1);
    EXPECT_EQ(losses, 0);
    ASSERT_TRUE(WaitForTestCondition([&] {
        const auto snapshot = dbManager->InsightsModel().Read();
        return snapshot.state == database::ReadState::Ready && !snapshot.value->sessions.empty();
    }));
    const auto confirmed = dbManager->InsightsModel().Read().value;
    ASSERT_TRUE(confirmed);
    ASSERT_EQ(confirmed->sessions.size(), 1u);
    EXPECT_EQ(confirmed->sessions.front().Games(), 1);
    ASSERT_EQ(confirmed->outcomes.size(), 1u);
    EXPECT_TRUE(confirmed->outcomes.front().win);
}

TEST_F(DatabaseManagerTest, CsvExportTreatsPlayerFormulasAsTextWithoutChangingJson) {
    Storage::InitializeEnvironment();
    const std::string name = "=HYPERLINK(\"https://audit.invalid\",\"click\")";
    MatchSaveSnapshot snap;
    snap.playlistId = 10;
    snap.arenaName = "DFH Stadium";
    snap.matchGuid = "csv-formula";
    snap.myPrimaryId = "Steam|csv";
    snap.myTeam = 0;
    snap.winnerTeam = 0;
    snap.validResult = true;
    snap.roster[snap.myPrimaryId] = PlayerData{
        .primaryId = snap.myPrimaryId, .name = name, .team = 0};
    dbManager->SaveMatch(snap);
    std::string exportPath;
    std::string error;
    ASSERT_TRUE(dbManager->ExportLocalData(LocalDataExport::Matches, exportPath, error)) << error;
    {
        std::ifstream csv(exportPath + "match_players.csv", std::ios::binary);
        const std::string content{
            std::istreambuf_iterator<char>(csv), std::istreambuf_iterator<char>()};
        EXPECT_NE(content.find(
                      "\"'=HYPERLINK(\"\"https://audit.invalid\"\",\"\"click\"\")\""),
                  std::string::npos);
        std::ifstream input(exportPath + "matches.json");
        const auto matches = nlohmann::json::parse(input).at("matches");
        ASSERT_EQ(matches.size(), 1u);
        EXPECT_EQ(matches[0]["players"][0]["name"], name);
    }
    std::error_code cleanupError;
    std::filesystem::remove_all(exportPath, cleanupError);
}

TEST_F(DatabaseManagerTest, InitializeCreatesTables) {
    // Already initialized in SetUp. We can verify it by writing a setting.
    EXPECT_TRUE(dbManager->SetSetting("test_key", "test_value"));
    EXPECT_EQ(dbManager->GetSetting("test_key", "default"), "test_value");
    EXPECT_EQ(dbManager->GetSetting("missing_key", "default"), "default");
}

TEST_F(DatabaseManagerTest, SaveMatchDoesNotCrash) {
    MatchSaveSnapshot snap;
    snap.arenaName = "test_arena";
    EXPECT_NO_THROW(dbManager->SaveMatch(snap));
}

TEST_F(DatabaseManagerTest, QueueShutdownAndSnapshotCorrectness) {
    std::string testDbPath = (tempDir.path / "test_queue_shutdown.db").string();
    if (std::filesystem::exists(testDbPath)) {
        std::filesystem::remove(testDbPath);
    }

    {
        auto fileDb = std::make_shared<DatabaseManager>();
        ASSERT_TRUE(fileDb->Initialize(testDbPath));

        MatchSaveSnapshot snap;
        snap.playlistId = 10;
        snap.arenaName = "DFH Stadium";
        snap.matchGuid = "guid_123";
        snap.myTeam = 0;
        snap.winnerTeam = 0;
        snap.validResult = true;
        snap.score[0] = 3;
        snap.score[1] = 1;
        snap.myPrimaryId = "Steam|123456";
        snap.roster["Steam|123456"] = PlayerData{.primaryId = "Steam|123456", .name = "Player1", .team = 0, .mmr = 1000};
        snap.roster["Steam|654321"] = PlayerData{.primaryId = "Steam|654321", .name = "Player2", .team = 1, .mmr = 950};

        fileDb->AsyncSaveMatch(snap);
        // fileDb destructor will join worker and ensure queue drains
    }

    // Now verify the data was saved correctly
    {
        auto fileDb = std::make_shared<DatabaseManager>();
        ASSERT_TRUE(fileDb->Initialize(testDbPath));

        int wins = 0, losses = 0, games = 0;
        fileDb->GetGamemodeStats("Steam|123456", "1v1", wins, losses, games);
        EXPECT_EQ(wins, 1);
        EXPECT_EQ(games, 1);
    }

    if (std::filesystem::exists(testDbPath)) {
        std::filesystem::remove(testDbPath);
    }
}

TEST_F(DatabaseManagerTest, GetStreakStatsCalculatesLongestLossStreak) {
    std::string pid = "Steam|123456";

    auto saveMatch = [&](const std::string& guid, bool win) {
        MatchSaveSnapshot snap;
        snap.playlistId = 10;
        snap.arenaName = "DFH Stadium";
        snap.matchGuid = guid;
        snap.myTeam = 0;
        snap.winnerTeam = win ? 0 : 1;
        snap.validResult = true;
        snap.score[0] = win ? 3 : 1;
        snap.score[1] = win ? 1 : 3;
        snap.myPrimaryId = pid;
        snap.roster[pid] = PlayerData{.primaryId = pid, .name = "Player1", .team = 0, .mmr = 1000};
        dbManager->SaveMatch(snap);
    };

    saveMatch("guid_1", true);
    saveMatch("guid_2", false);
    saveMatch("guid_3", false);
    saveMatch("guid_4", true);
    saveMatch("guid_5", false);

    sqlite3_exec(dbManager->GetRawDb(), "UPDATE Matches SET timestamp = datetime('now', '-4 minutes') WHERE id = 1;", nullptr, nullptr, nullptr);
    sqlite3_exec(dbManager->GetRawDb(), "UPDATE Matches SET timestamp = datetime('now', '-3 minutes') WHERE id = 2;", nullptr, nullptr, nullptr);
    sqlite3_exec(dbManager->GetRawDb(), "UPDATE Matches SET timestamp = datetime('now', '-2 minutes') WHERE id = 3;", nullptr, nullptr, nullptr);
    sqlite3_exec(dbManager->GetRawDb(), "UPDATE Matches SET timestamp = datetime('now', '-1 minutes') WHERE id = 4;", nullptr, nullptr, nullptr);
    sqlite3_exec(dbManager->GetRawDb(), "UPDATE Matches SET timestamp = datetime('now') WHERE id = 5;", nullptr, nullptr, nullptr);

    int curWin = 0, curLoss = 0, longestWin = 0, longestLoss = 0;
    dbManager->GetStreakStats(pid, curWin, curLoss, longestWin, longestLoss);

    EXPECT_EQ(curWin, 0);
    EXPECT_EQ(curLoss, 1);
    EXPECT_EQ(longestWin, 1);
    EXPECT_EQ(longestLoss, 2);
}

TEST_F(DatabaseManagerTest, GetRecentMatchHistoryReturnsNewestSavedMatches) {
    std::string pid = "Steam|123456";

    auto saveMatch = [&](const std::string& guid, bool win, int ourScore, int theirScore, int playlistId) {
        MatchSaveSnapshot snap;
        snap.arenaName = "DFH Stadium";
        snap.matchGuid = guid;
        snap.myTeam = 0;
        snap.winnerTeam = win ? 0 : 1;
        snap.validResult = true;
        snap.score[0] = ourScore;
        snap.score[1] = theirScore;
        snap.myPrimaryId = pid;
        snap.playlistId = playlistId;
        snap.roster[pid] = PlayerData{.primaryId = pid, .name = "Player1", .team = 0, .mmr = 1000};
        snap.roster["Steam|teammate"] = PlayerData{.primaryId = "Steam|teammate", .name = "Player2", .team = 0, .mmr = 1000};
        snap.roster["Steam|opponent1"] = PlayerData{.primaryId = "Steam|opponent1", .name = "Player3", .team = 1, .mmr = 1000};
        snap.roster["Steam|opponent2"] = PlayerData{.primaryId = "Steam|opponent2", .name = "Player4", .team = 1, .mmr = 1000};
        dbManager->SaveMatch(snap);
    };

    saveMatch("guid_1", true, 3, 1, 11);
    saveMatch("guid_2", false, 2, 4, 11);
    saveMatch("guid_3", true, 5, 0, 2);

    const auto matches = ReadStoredRecentMatches(*dbManager, pid, 10);

    ASSERT_EQ(matches.size(), 3u);
    EXPECT_FALSE(matches[0].ranked);
    EXPECT_EQ(matches[0].matchGuid, "guid_3");
    EXPECT_EQ(matches[0].mode, "Casual");
    EXPECT_EQ(matches[0].ourScore, 5);
    EXPECT_EQ(matches[0].theirScore, 0);
    EXPECT_EQ(matches[0].mmr, 1000);
    EXPECT_TRUE(matches[0].win);

    EXPECT_TRUE(matches[1].ranked);
    EXPECT_EQ(matches[1].matchGuid, "guid_2");
    EXPECT_EQ(matches[1].mode, "Doubles");
    EXPECT_EQ(matches[1].ourScore, 2);
    EXPECT_EQ(matches[1].theirScore, 4);
    EXPECT_EQ(matches[1].mmr, 1000);
    EXPECT_FALSE(matches[1].win);
}

TEST_F(DatabaseManagerTest, UpdatesSavedLocalPlayerMmrByMatchGuid) {
    const std::string pid = "Steam|123456";

    MatchSaveSnapshot snap;
    snap.arenaName = "DFH Stadium";
    snap.matchGuid = "post-match-mmr-guid";
    snap.myTeam = 0;
    snap.winnerTeam = 0;
    snap.validResult = true;
    snap.score[0] = 3;
    snap.score[1] = 1;
    snap.playlistId = 10;
    snap.myPrimaryId = pid;
    snap.ratingCapture = MatchRatingCapture{"gap-rating", 1};
    snap.endedAtUnixMs = 2'000;
    snap.roster[pid] = PlayerData{.primaryId = pid, .name = "Player1", .team = 0, .mmr = 1200, .rankVerificationSource = "Tracker", .rankReceivedAtMs = 1'000, .playlists = {{"1v1", 1200}}};
    snap.roster["Steam|opponent"] = PlayerData{.primaryId = "Steam|opponent", .name = "Player2", .team = 1, .mmr = 1180, .rankVerificationSource = "Tracker", .rankReceivedAtMs = 1'000, .playlists = {{"1v1", 1180}}};
    const auto before = LoadInsights("Steam|opponent");
    ASSERT_TRUE(before);
    ASSERT_TRUE(before->mmrContext.empty());
    dbManager->SaveMatch(snap, std::nullopt);
    const auto inserted = LoadInsights("Steam|opponent");
    ASSERT_TRUE(inserted);
    EXPECT_TRUE(inserted->sessions.empty());
    ASSERT_EQ(inserted->mmrContext.size(), 1u);
    EXPECT_EQ(inserted->mmrContext.front().teamAvg, 1180.0);
    EXPECT_EQ(inserted->mmrContext.front().oppAvg, 1200.0);

    using namespace database::repository;
    const auto observed = [](int mmr, int count, int time) {
        return RatingSide{RatingSideState::Observed, mmr, RatingEvidence{.source = "Tracker", .receivedAtMs = time, .count = count, .scope = "10", .effectiveFromMs = time, .effectiveToMs = time}};
    };
    const std::array span{MatchRatingWrite{*snap.ratingCapture, snap.matchGuid, pid, {.ratingKey = "1v1", .segment = "gap-rating:1", .ordinal = 1, .coverage = RatingCoverage::Covered, .pre = observed(1200, 50, 1'000), .post = observed(1211, 51, 2'000)}}};
    ASSERT_TRUE(dbManager->ApplyRatingSpan(span));
    const auto corrected = LoadInsights("Steam|opponent");
    ASSERT_TRUE(corrected);
    ASSERT_EQ(corrected->mmrContext.size(), 1u);
    EXPECT_EQ(corrected->mmrContext.front().teamAvg, 1180.0);
    EXPECT_EQ(corrected->mmrContext.front().oppAvg, 1200.0);

    const auto matches = ReadStoredRecentMatches(*dbManager, pid, 10);
    ASSERT_EQ(matches.size(), 1u);
    EXPECT_EQ(matches[0].mmr, 1211);
}

TEST_F(DatabaseManagerTest, AsyncSaveInvalidatesObservedLifetimeGraphForRosterAccount) {
    const std::string pid = "Steam|lifetime-history";
    auto& lifetime = dbManager->LifetimeMmrModel();
    auto& recent = dbManager->RecentMatchesModel();
    lifetime.Use(LifetimeMmrKey::View{pid, "1v1"});
    recent.Use(RecentMatchesKey::View{pid, 10});
    ASSERT_TRUE(WaitForTestCondition([&] {
        return lifetime.Read().state == database::ReadState::Ready && recent.Read().state == database::ReadState::Ready;
    }));
    ASSERT_TRUE(lifetime.Read().value->ratings.empty());

    MatchSaveSnapshot snap;
    snap.arenaName = "DFH Stadium";
    snap.matchGuid = "lifetime-doubles";
    snap.playlistId = 11;
    snap.myTeam = 0;
    snap.winnerTeam = 0;
    snap.validResult = true;
    snap.myPrimaryId = "Steam|recording-account";
    snap.roster[pid] = PlayerData{
        .primaryId = pid, .name = "Player", .team = 0, .mmr = 1400};
    dbManager->SaveMatch(snap);

    snap.matchGuid = "lifetime-duel";
    snap.playlistId = 10;
    snap.roster[pid].mmr = 1200;
    dbManager->AsyncSaveMatch(snap);
    ASSERT_TRUE(WaitForTestCondition([&] {
        const auto result = lifetime.Read();
        const auto rows = recent.Read();
        return result.state == database::ReadState::Ready && result.value->ratings == std::vector<float>{1200.0f} &&
               rows.state == database::ReadState::Ready && rows.value->size() == 2;
    }));
    EXPECT_EQ(recent.Read().value->front().matchGuid, "lifetime-duel");
    const auto result = lifetime.Read().value;
    ASSERT_EQ(result->timestamps.size(), 1u);
    EXPECT_GT(result->timestamps[0], 0);
}

TEST_F(DatabaseManagerTest, PostMatchMmrCorrectionInvalidatesBothHistorySlots) {
    const std::string pid = "Steam|pending-history";
    MatchSaveSnapshot snap;
    snap.arenaName = "DFH Stadium";
    snap.matchGuid = "pending-history-db-guid";
    snap.myTeam = 0;
    snap.winnerTeam = 0;
    snap.validResult = true;
    snap.score[0] = 4;
    snap.score[1] = 2;
    snap.playlistId = 10;
    snap.myPrimaryId = pid;
    snap.ratingCapture = MatchRatingCapture{"history-rating", 1};
    snap.endedAtUnixMs = 2'000;
    using namespace database::repository;
    snap.localRating = MatchRatingAttribution{.ratingKey = "1v1", .segment = "history-rating:1", .ordinal = 1, .coverage = RatingCoverage::Open, .post = RatingSide{RatingSideState::Estimated, 1200}};
    snap.roster[pid] = PlayerData{
        .primaryId = pid,
        .name = "Player",
        .team = 0,
        .mmr = 1200};
    snap.roster["Steam|opponent"] = PlayerData{
        .primaryId = "Steam|opponent",
        .name = "Opponent",
        .team = 1,
        .mmr = 1190};

    auto& recent = dbManager->RecentMatchesModel();
    auto& page = dbManager->MatchPageModel();
    auto& detail = dbManager->MatchDetailModel();
    auto& lifetime = dbManager->LifetimeMmrModel();
    dbManager->SaveMatch(snap);
    recent.Use(RecentMatchesKey::View{pid, 10});
    lifetime.Use(LifetimeMmrKey::View{pid, "1v1"});
    page.Use({MatchQuery{.account = pid}});
    detail.Use({1, pid});
    ASSERT_TRUE(WaitForTestCondition([&] {
        return recent.Read().state == database::ReadState::Ready && lifetime.Read().state == database::ReadState::Ready &&
               page.Read().state == database::ReadState::Ready && detail.Read().state == database::ReadState::Ready;
    }));
    const auto original = lifetime.Read().value;
    EXPECT_EQ(original->ratings, std::vector<float>{1200.0f});
    ASSERT_EQ(page.Read().value->rows.size(), 1u);
    EXPECT_FALSE(page.Read().value->rows.front().mmrDelta);
    EXPECT_FALSE(detail.Read().value->mmrDelta);

    const auto side = [](int mmr, int count) {
        const int at = count == 50 ? 1'000 : 2'000;
        return RatingSide{RatingSideState::Observed, mmr, RatingEvidence{.source = "Tracker", .receivedAtMs = at, .count = count, .scope = "10", .effectiveFromMs = at, .effectiveToMs = at}};
    };
    auto accepted = *snap.localRating;
    accepted.coverage = RatingCoverage::Covered;
    accepted.pre = side(1200, 50);
    accepted.post = side(1211, 51);
    dbManager->AsyncApplyRatingSpan({MatchRatingWrite{*snap.ratingCapture, snap.matchGuid, pid, std::move(accepted)}});
    ASSERT_TRUE(WaitForTestCondition([&] {
        const auto rows = recent.Read();
        const auto series = lifetime.Read();
        const auto pageView = page.Read();
        const auto detailView = detail.Read();
        return rows.state == database::ReadState::Ready && !rows.value->empty() && rows.value->front().mmr == 1211 &&
               series.state == database::ReadState::Ready && series.value->ratings == std::vector<float>{1211.0f} &&
               pageView.state == database::ReadState::Ready && !pageView.value->rows.empty() &&
               pageView.value->rows.front().mmrDelta == 11 &&
               detailView.state == database::ReadState::Ready && detailView.value->mmrDelta == 11;
    }));
    const auto rows = recent.Read().value;
    ASSERT_EQ(rows->size(), 1u);
    EXPECT_EQ(rows->front().matchGuid, snap.matchGuid);
    EXPECT_FALSE(rows->front().mmrEstimated);
    EXPECT_EQ(original->ratings, std::vector<float>{1200.0f});
}

TEST_F(DatabaseManagerTest, AsyncSavePublishesOrderedStreakForObservedParticipant) {
    const std::string pid = "Steam|streak-player";
    auto makeMatch = [&](const std::string& guid, bool win) {
        MatchSaveSnapshot snap;
        snap.arenaName = "DFH Stadium";
        snap.matchGuid = guid;
        snap.myTeam = 0;
        snap.winnerTeam = win ? 0 : 1;
        snap.validResult = true;
        snap.score[0] = win ? 2 : 1;
        snap.score[1] = win ? 1 : 2;
        snap.playlistId = 10;
        snap.myPrimaryId = pid;
        snap.roster[pid] =
            PlayerData{.primaryId = pid, .name = "Player", .team = 0, .mmr = 1200};
        snap.roster["Steam|opponent"] =
            PlayerData{.primaryId = "Steam|opponent", .name = "Opponent", .team = 1, .mmr = 1200};
        return snap;
    };

    auto& model = dbManager->AccountStatsModel();
    model.Use("Steam|opponent");
    ASSERT_TRUE(WaitForTestCondition([&] { return model.Read().state == database::ReadState::Ready; }));
    dbManager->AsyncSaveMatch(makeMatch("streak-win-1", true));
    dbManager->AsyncSaveMatch(makeMatch("streak-win-2", true));
    dbManager->AsyncSaveMatch(makeMatch("streak-win-3", true));
    dbManager->AsyncSaveMatch(makeMatch("streak-loss-1", false));
    ASSERT_TRUE(WaitForTestCondition([&] {
        const auto stats = model.Read();
        return stats.state == database::ReadState::Ready && stats.value &&
               stats.value->currentWins == 1 && stats.value->longestLosses == 3;
    }));
    const auto stats = model.Read().value;
    EXPECT_EQ(stats->currentLosses, 0);
    EXPECT_EQ(stats->longestWins, 1);
}

TEST_F(DatabaseManagerTest, OpponentSeesOwnResultScoreboardAndFilters) {
    using History = database::repository::HistoryRepository;
    database::sqlite::Connection db(dbManager->GetRawDb(), false);
    db.Execute(R"(
        INSERT INTO Matches(id, timestamp, win, match_guid, gamemode, playlist_id, our_score, their_score)
        VALUES (1, datetime(1700000000,'unixepoch'), 1, 'other-side', '2v2', 11, 3, 1);
        INSERT INTO MatchPlayers(match_id, primary_id, name, team, mmr, is_opponent) VALUES
            (1, 'Steam|recording', 'Recorder', 1, 1100, 0),
            (1, 'Steam|other', 'Other', 1, 1300, 0),
            (1, 'Steam|selected', 'Selected', 0, 900, 1),
            (1, 'Steam|mate', 'Mate', 0, 1100, 1);
        INSERT INTO MatchPlayerStats(match_id, primary_id, goals, score) VALUES (1, 'Steam|selected', 1, 700);
        INSERT INTO MatchLocalStats(match_id, boost_collected, duration_seconds) VALUES (1, 250, 320);
    )");
    const std::string account = "Steam|selected";
    const auto expectLoss = [](const auto& match) {
        EXPECT_FALSE(match.win);
        EXPECT_EQ(match.ourScore, 1);
        EXPECT_EQ(match.theirScore, 3);
    };
    const auto stats = History::LoadAccountStats(db, account);
    EXPECT_EQ(stats.currentLosses, 1);
    EXPECT_EQ(stats.longestWins, 0);
    EXPECT_EQ(stats.gamemodes.at("2v2").losses, 1);
    EXPECT_EQ(stats.gamemodes.at("2v2").wins, 0);
    const auto recent = History::GetRecentMatchHistory(db, account, 10);
    ASSERT_EQ(recent.size(), 1u);
    expectLoss(recent.front());
    const auto series = History::GetPlayerStatSeries(db, account);
    ASSERT_EQ(series.size(), 1u);
    expectLoss(series.front());
    EXPECT_EQ(series.front().goals, 1);
    EXPECT_FALSE(series.front().hasLocalStats);
    EXPECT_EQ(series.front().boostCollected, 0);
    EXPECT_EQ(series.front().durationSeconds, 320);
    const auto analytics = History::GetAnalyticsMatches(db, account);
    ASSERT_EQ(analytics.size(), 1u);
    expectLoss(analytics.front());
    EXPECT_FALSE(analytics.front().localStats);
    EXPECT_EQ(analytics.front().durationSeconds, 320);
    const auto analysis = History::GetAnalysisHistory(db, account, {});
    ASSERT_EQ(analysis.size(), 1u);
    expectLoss(analysis.front());

    std::vector<MatchOutcome> outcomes;
    History::GetMatchOutcomes(db, account, outcomes);
    ASSERT_EQ(outcomes.size(), 1u);
    EXPECT_FALSE(outcomes.front().win);
    std::vector<MatchMmrContext> context;
    History::GetMatchMmrContext(db, account, context);
    ASSERT_EQ(context.size(), 1u);
    EXPECT_FALSE(context.front().win);
    EXPECT_EQ(context.front().teamAvg, 1000);
    EXPECT_EQ(context.front().oppAvg, 1200);

    MatchQuery query;
    query.account = account;
    query.win = false;
    query.withPlayer = "Mate";
    query.againstPlayer = "Steam|recording";
    int total = 0;
    std::vector<MatchRow> rows;
    History::QueryMatches(db, query, rows, total);
    ASSERT_EQ(rows.size(), 1u);
    EXPECT_EQ(total, 1);
    expectLoss(rows.front());
    EXPECT_FALSE(rows.front().mvp);
    EXPECT_EQ(rows.front().teammates, std::vector<std::string>{"Mate"});
    query.offset = 1;
    History::QueryMatches(db, query, rows, total);
    EXPECT_TRUE(rows.empty());
    EXPECT_EQ(total, 1);
    query.offset = 0;
    query.win = true;
    History::QueryMatches(db, query, rows, total);
    EXPECT_EQ(total, 0);

    MatchDetail detail;
    ASSERT_TRUE(History::GetMatchDetail(db, 1, detail, account));
    expectLoss(detail);
    EXPECT_FALSE(detail.hasLocalStats);
    ASSERT_EQ(detail.ourTeam.size(), 2u);
    EXPECT_TRUE(detail.ourTeam.front().isMe);
    EXPECT_FALSE(detail.ourTeam.front().isOpponent);
    ASSERT_EQ(detail.theirTeam.size(), 2u);
    EXPECT_EQ(detail.theirTeam.front().primaryId, "Steam|recording");
    EXPECT_TRUE(detail.theirTeam.front().isOpponent);
    ASSERT_TRUE(History::GetMatchDetail(db, 1, detail, "Steam|recording"));
    EXPECT_TRUE(detail.win);
    EXPECT_EQ(detail.ourScore, 3);
    EXPECT_TRUE(detail.hasLocalStats);

    db.Execute("UPDATE Matches SET result_pending = 1, win = NULL WHERE id = 1;");
    ASSERT_TRUE(History::GetMatchDetail(db, 1, detail, "Steam|recording"));
    EXPECT_TRUE(detail.canSetResult);
    ASSERT_TRUE(History::GetMatchDetail(db, 1, detail, "Steam|other"));
    EXPECT_FALSE(detail.canSetResult);
    History::QueryMatches(db, {.account = "Steam|other", .pending = true}, rows, total);
    EXPECT_EQ(total, 0);
    const auto pending = History::GetRecentMatchHistory(db, account, 1);
    ASSERT_EQ(pending.size(), 1u);
    EXPECT_TRUE(pending.front().pendingTrackerConfirmation);
    EXPECT_TRUE(pending.front().hasScore);
}

TEST_F(DatabaseManagerTest, EarlyLossPersistsOnceBeforeFollowingWin) {
    const std::string pid = "Steam|ordered-streak-player";
    const int64_t baseTimeMs = 1'800'000'000'000;
    auto makeMatch = [&](const std::string& guid,
                         bool win,
                         int64_t endedAtUnixMs) {
        MatchSaveSnapshot snap;
        snap.arenaName = "DFH Stadium";
        snap.matchGuid = guid;
        snap.myTeam = 0;
        snap.winnerTeam = win ? 0 : 1;
        snap.validResult = true;
        snap.score[0] = win ? 2 : 1;
        snap.score[1] = win ? 1 : 2;
        snap.playlistId = 10;
        snap.myPrimaryId = pid;
        snap.endedAtUnixMs = endedAtUnixMs;
        snap.roster[pid] =
            PlayerData{
                .primaryId = pid,
                .name = "Player",
                .team = 0,
                .mmr = 1200};
        snap.roster["Steam|opponent"] =
            PlayerData{
                .primaryId = "Steam|opponent",
                .name = "Opponent",
                .team = 1,
                .mmr = 1200};
        return snap;
    };

    dbManager->SaveMatch(
        makeMatch("ordered-win-1", true, baseTimeMs + 1000));
    dbManager->SaveMatch(
        makeMatch("ordered-win-2", true, baseTimeMs + 2000));
    dbManager->SaveMatch(
        makeMatch("ordered-win-3", true, baseTimeMs + 3000));
    const MatchSaveSnapshot earlyLoss =
        makeMatch(
            "ordered-early-loss",
            false,
            baseTimeMs + 4000);
    dbManager->SaveMatch(earlyLoss);
    dbManager->SaveMatch(earlyLoss);
    dbManager->SaveMatch(
        makeMatch(
            "ordered-following-win",
            true,
            baseTimeMs + 5000));

    int wins = 0;
    int losses = 0;
    int games = 0;
    dbManager->GetGamemodeStats(
        pid, "1v1", wins, losses, games);
    EXPECT_EQ(wins, 4);
    EXPECT_EQ(losses, 1);
    EXPECT_EQ(games, 5);

    int currentWins = 0;
    int currentLosses = 0;
    int longestWins = 0;
    int longestLosses = 0;
    dbManager->GetStreakStats(
        pid,
        currentWins,
        currentLosses,
        longestWins,
        longestLosses);
    EXPECT_EQ(currentWins, 1);
    EXPECT_EQ(currentLosses, 0);
    EXPECT_EQ(longestWins, 3);
    EXPECT_EQ(longestLosses, 1);

    const auto matches = ReadStoredRecentMatches(*dbManager, pid, 10);
    ASSERT_EQ(matches.size(), 5u);
    EXPECT_TRUE(matches[0].win);
    EXPECT_FALSE(matches[1].win);
    EXPECT_TRUE(matches[2].win);
}

TEST_F(DatabaseManagerTest, PendingDestroyedMatchIsExcludedFromStreakUntilConfirmation) {
    const std::string pid = "Steam|pending-streak-player";
    const int64_t baseTimeMs = 1'800'000'000'000;
    auto makeMatch = [&](const std::string& guid, bool win, int64_t endedAtUnixMs) {
        MatchSaveSnapshot snap;
        snap.arenaName = "DFH Stadium";
        snap.matchGuid = guid;
        snap.playlistId = 11;
        snap.myTeam = 1;
        snap.winnerTeam = win ? 1 : 0;
        snap.validResult = true;
        snap.score[0] = win ? 0 : 4;
        snap.score[1] = win ? 4 : 0;
        snap.myPrimaryId = pid;
        snap.endedAtUnixMs = endedAtUnixMs;
        snap.roster[pid] = PlayerData{.primaryId = pid, .name = "Player", .team = 1, .mmr = 1015};
        return snap;
    };
    auto& account = dbManager->AccountStatsModel();
    auto& summary = dbManager->DetailedStatsSummaryModel();
    auto& recent = dbManager->RecentMatchesModel();
    auto& lifetime = dbManager->LifetimeMmrModel();
    recent.Use(RecentMatchesKey::View{pid, 10});
    lifetime.Use(LifetimeMmrKey::View{pid, "2v2"});
    account.Use(pid);
    summary.Use({});
    ASSERT_TRUE(WaitForTestCondition([&] {
        return account.Read().state == database::ReadState::Ready && summary.Read().state == database::ReadState::Ready;
    }));

    dbManager->SaveMatch(makeMatch("pending-win", true, baseTimeMs + 1000));
    dbManager->SaveMatch(makeMatch("pending-loss-1", false, baseTimeMs + 2000));
    ASSERT_TRUE(WaitForTestCondition([&] {
        return account.Read().state == database::ReadState::Ready && summary.Read().state == database::ReadState::Ready;
    }));
    const auto beforePending = account.Read();
    ASSERT_TRUE(beforePending.value);
    EXPECT_EQ(beforePending.value->currentLosses, 1);
    MatchSaveSnapshot provisional = makeMatch("pending-destroyed", false, baseTimeMs + 3000);
    provisional.resultPending = true;
    provisional.ratingCapture = MatchRatingCapture{"pending-streak", 1};
    dbManager->SaveMatch(provisional);
    EXPECT_EQ(account.Read().revision, beforePending.revision);
    ASSERT_TRUE(WaitForTestCondition([&] { return summary.Read().state == database::ReadState::Ready; }));
    const auto afterPending = summary.Read();
    ASSERT_TRUE(WaitForTestCondition([&] {
        return recent.Read().state == database::ReadState::Ready && lifetime.Read().state == database::ReadState::Ready;
    }));
    const auto pendingRecent = recent.Read();
    const auto pendingLifetime = lifetime.Read();
    ASSERT_EQ(pendingRecent.value->size(), 3u);
    EXPECT_FALSE(pendingRecent.value->front().win);
    EXPECT_TRUE(pendingRecent.value->front().pendingTrackerConfirmation);
    EXPECT_EQ(pendingRecent.value->front().mmr, 0);
    EXPECT_FALSE(pendingRecent.value->front().mmrDelta);
    ASSERT_TRUE(afterPending.value);
    EXPECT_EQ(afterPending.value->matchCount, 3);

    dbManager->SaveMatch(provisional);
    EXPECT_EQ(summary.Read().revision, afterPending.revision);
    EXPECT_EQ(recent.Read().revision, pendingRecent.revision);
    EXPECT_EQ(lifetime.Read().revision, pendingLifetime.revision);
    ASSERT_EQ(sqlite3_exec(dbManager->GetRawDb(),
                           "CREATE TEMP TRIGGER reject_stats BEFORE INSERT ON MatchLocalStats "
                           "BEGIN SELECT RAISE(ABORT, 'test rollback'); END;",
                           nullptr, nullptr, nullptr),
              SQLITE_OK);
    dbManager->SaveMatch(makeMatch("rolled-back", true, baseTimeMs + 4000));
    EXPECT_EQ(account.Read().revision, beforePending.revision);
    EXPECT_EQ(summary.Read().revision, afterPending.revision);
    ASSERT_EQ(sqlite3_exec(dbManager->GetRawDb(), "DROP TRIGGER reject_stats;", nullptr, nullptr, nullptr), SQLITE_OK);
    EXPECT_EQ(recent.Read().revision, pendingRecent.revision);
    EXPECT_EQ(lifetime.Read().revision, pendingLifetime.revision);

    dbManager->SaveMatch(makeMatch("pending-destroyed", true, baseTimeMs + 3000));
    ASSERT_TRUE(WaitForTestCondition([&] { return account.Read().state == database::ReadState::Ready; }));
    const auto confirmed = account.Read();
    ASSERT_TRUE(confirmed.value);
    EXPECT_EQ(confirmed.value->currentWins, 1);
    ASSERT_TRUE(WaitForTestCondition([&] {
        return recent.Read().state == database::ReadState::Ready && lifetime.Read().state == database::ReadState::Ready;
    }));
    const auto matches = recent.Read().value;
    ASSERT_EQ(matches->size(), 3u);
    EXPECT_EQ(matches->front().matchGuid, "pending-destroyed");
    EXPECT_TRUE(matches->front().win);
    EXPECT_FALSE(matches->front().pendingTrackerConfirmation);
    EXPECT_EQ(matches->front().ourScore, 4);
    EXPECT_GT(lifetime.Read().revision, pendingLifetime.revision);

    dbManager->SaveMatch(makeMatch("pending-destroyed", false, baseTimeMs + 3000));
    EXPECT_EQ(account.Read().revision, confirmed.revision);
}

TEST_F(DatabaseManagerTest, VoidConfirmationRemovesPendingDestroyedMatch) {
    const std::string pid = "Steam|pending-void-player";
    MatchSaveSnapshot snap;
    snap.arenaName = "DFH Stadium";
    snap.matchGuid = "pending-void";
    snap.playlistId = 11;
    snap.myTeam = 0;
    snap.winnerTeam = 0;
    snap.validResult = true;
    snap.resultPending = true;
    snap.ratingCapture = MatchRatingCapture{"pending-void", 1};
    snap.score[0] = 3;
    snap.myPrimaryId = pid;
    snap.roster[pid] = PlayerData{.primaryId = pid, .name = "Player", .team = 0, .mmr = 1000};
    auto& recent = dbManager->RecentMatchesModel();
    auto& lifetime = dbManager->LifetimeMmrModel();
    recent.Use(RecentMatchesKey::View{pid, 10});
    lifetime.Use(LifetimeMmrKey::View{pid, "2v2"});
    auto& summary = dbManager->DetailedStatsSummaryModel();
    summary.Use({});
    ASSERT_TRUE(WaitForTestCondition([&] { return summary.Read().state == database::ReadState::Ready; }));
    dbManager->SaveMatch(snap);
    ASSERT_TRUE(WaitForTestCondition([&] { return summary.Read().state == database::ReadState::Ready; }));
    ASSERT_TRUE(summary.Read().value);
    EXPECT_EQ(summary.Read().value->matchCount, 1);
    ASSERT_TRUE(WaitForTestCondition([&] {
        return recent.Read().state == database::ReadState::Ready && lifetime.Read().state == database::ReadState::Ready;
    }));
    ASSERT_EQ(recent.Read().value->size(), 1u);
    EXPECT_TRUE(lifetime.Read().value->ratings.empty());

    snap.resultPending = false;
    snap.validResult = false;
    snap.voidReason = "non_live_replay";
    dbManager->SaveMatch(snap);
    ASSERT_TRUE(WaitForTestCondition([&] { return summary.Read().state == database::ReadState::Ready; }));
    ASSERT_TRUE(summary.Read().value);
    EXPECT_EQ(summary.Read().value->matchCount, 0);

    ASSERT_TRUE(WaitForTestCondition([&] {
        return recent.Read().state == database::ReadState::Ready && lifetime.Read().state == database::ReadState::Ready;
    }));
    EXPECT_TRUE(recent.Read().value->empty());
    EXPECT_TRUE(lifetime.Read().value->ratings.empty());
}

static void RemoveTestDbFiles(const std::string& base) {
    std::error_code ec;
    std::filesystem::remove(base, ec);
    std::filesystem::remove(base + "-wal", ec);
    std::filesystem::remove(base + "-shm", ec);
}

TEST_F(DatabaseManagerTest, MergeDatabaseRejectsInvalidOrMissingFile) {
    auto resultEmpty = dbManager->MergeDatabase("");
    EXPECT_FALSE(resultEmpty.success);
    EXPECT_EQ(resultEmpty.error, "No database file selected.");

    auto resultMissing = dbManager->MergeDatabase((tempDir.path / "missing.db").string());
    EXPECT_FALSE(resultMissing.success);
    EXPECT_NE(resultMissing.error.find("does not exist"), std::string::npos);

    const auto otherPath = (tempDir.path / "other.db").string();
    auto other = database::sqlite::Connection::Open(otherPath);
    other.Execute("CREATE TABLE unrelated (id INTEGER PRIMARY KEY);");
    const auto resultOther = dbManager->MergeDatabase(otherPath);
    EXPECT_FALSE(resultOther.success);
    EXPECT_NE(resultOther.error.find("not an OmniStats database"), std::string::npos);
    EXPECT_EQ(other.UserVersion(), 0);
}

TEST_F(DatabaseManagerTest, MergeDatabaseRejectsSelfMerge) {
    std::string testPath = (tempDir.path / "test_self_merge.db").string();
    RemoveTestDbFiles(testPath);

    {
        auto fileDb = std::make_shared<DatabaseManager>();
        ASSERT_TRUE(fileDb->Initialize(testPath));
        auto result = fileDb->MergeDatabase(testPath);
        EXPECT_FALSE(result.success);
        EXPECT_EQ(result.error, "Cannot merge the active database into itself.");
    }

    RemoveTestDbFiles(testPath);
}

TEST_F(DatabaseManagerTest, MergeDatabaseImportsMatchesAndPlayers) {
    std::string sourcePath = (tempDir.path / "test_source_merge.db").string();
    RemoveTestDbFiles(sourcePath);

    const std::string pid = "Steam|merge_user";
    {
        auto sourceDb = std::make_shared<DatabaseManager>();
        ASSERT_TRUE(sourceDb->Initialize(sourcePath));

        MatchSaveSnapshot match1;
        match1.arenaName = "DFH Stadium";
        match1.matchGuid = "merge_guid_1";
        match1.myTeam = 0;
        match1.winnerTeam = 0;
        match1.validResult = true;
        match1.score[0] = 4;
        match1.score[1] = 2;
        match1.myPrimaryId = pid;
        match1.playlistId = 10;
        match1.gamemode = "1v1";
        match1.roster[pid] = PlayerData{.primaryId = pid, .name = "Player1", .team = 0, .mmr = 1100};
        match1.roster["Steam|opp1"] = PlayerData{.primaryId = "Steam|opp1", .name = "Opp1", .team = 1, .mmr = 1080};
        sourceDb->SaveMatch(match1);

        MatchSaveSnapshot match2;
        match2.arenaName = "Mannfield";
        match2.matchGuid = "merge_guid_2";
        match2.myTeam = 0;
        match2.winnerTeam = 1;
        match2.validResult = true;
        match2.score[0] = 1;
        match2.score[1] = 3;
        match2.myPrimaryId = pid;
        match2.playlistId = 10;
        match2.gamemode = "1v1";
        match2.roster[pid] = PlayerData{.primaryId = pid, .name = "Player1", .team = 0, .mmr = 1090};
        match2.roster["Steam|opp2"] = PlayerData{.primaryId = "Steam|opp2", .name = "Opp2", .team = 1, .mmr = 1110};
        sourceDb->SaveMatch(match2);
    }

    int wins = 0, losses = 0, games = 0;
    dbManager->GetGamemodeStats(pid, "1v1", wins, losses, games);
    EXPECT_EQ(games, 0);
    auto& recent = dbManager->RecentMatchesModel();
    auto& lifetime = dbManager->LifetimeMmrModel();
    recent.Use(RecentMatchesKey::View{pid, 10});
    lifetime.Use(LifetimeMmrKey::View{pid, "1v1"});
    const auto historyReady = [&] {
        return recent.Read().state == database::ReadState::Ready && lifetime.Read().state == database::ReadState::Ready;
    };
    ASSERT_TRUE(WaitForTestCondition(historyReady));
    EXPECT_TRUE(recent.Read().value->empty());
    EXPECT_TRUE(lifetime.Read().value->ratings.empty());

    auto mergeResult = dbManager->MergeDatabase(sourcePath);
    EXPECT_TRUE(mergeResult.success);
    EXPECT_EQ(mergeResult.matchesImported, 2);
    EXPECT_EQ(mergeResult.matchesSkipped, 0);
    EXPECT_EQ(mergeResult.playersImported, 4);

    dbManager->GetGamemodeStats(pid, "1v1", wins, losses, games);
    EXPECT_EQ(games, 2);
    EXPECT_EQ(wins, 1);
    EXPECT_EQ(losses, 1);

    ASSERT_TRUE(WaitForTestCondition(historyReady));
    EXPECT_EQ(recent.Read().value->size(), 2u);
    EXPECT_EQ(lifetime.Read().value->ratings, (std::vector<float>{1100.0f, 1090.0f}));
    std::string error;
    ASSERT_TRUE(dbManager->DeleteLocalMatchHistory(error)) << error;
    ASSERT_TRUE(WaitForTestCondition(historyReady));
    EXPECT_TRUE(recent.Read().value->empty());
    EXPECT_TRUE(lifetime.Read().value->ratings.empty());
    RemoveTestDbFiles(sourcePath);
}

TEST_F(DatabaseManagerTest, MergeDatabaseDeduplicatesMatches) {
    std::string sourcePath = (tempDir.path / "test_source_dedup.db").string();
    RemoveTestDbFiles(sourcePath);
    const std::string pid = "Steam|dedup_user";
    MatchSaveSnapshot match1;
    match1.arenaName = "DFH Stadium";
    match1.matchGuid = "shared_guid_1";
    match1.myTeam = 0;
    match1.winnerTeam = 0;
    match1.validResult = true;
    match1.score[0] = 3;
    match1.score[1] = 0;
    match1.myPrimaryId = pid;
    match1.playlistId = 10;
    match1.roster[pid] = PlayerData{.primaryId = pid, .name = "Player1", .team = 0, .mmr = 1000};

    MatchSaveSnapshot match2;
    match2.arenaName = "Utopia Coliseum";
    match2.matchGuid = "new_guid_2";
    match2.myTeam = 0;
    match2.winnerTeam = 1;
    match2.validResult = true;
    match2.score[0] = 2;
    match2.score[1] = 4;
    match2.myPrimaryId = pid;
    match2.playlistId = 10;
    match2.roster[pid] = PlayerData{.primaryId = pid, .name = "Player1", .team = 0, .mmr = 990};

    // Target already has match1
    dbManager->SaveMatch(match1);

    // Source has match1 AND match2
    {
        auto sourceDb = std::make_shared<DatabaseManager>();
        ASSERT_TRUE(sourceDb->Initialize(sourcePath));
        sourceDb->SaveMatch(match1);
        sourceDb->SaveMatch(match2);
    }

    auto firstMerge = dbManager->MergeDatabase(sourcePath);
    EXPECT_TRUE(firstMerge.success);
    EXPECT_EQ(firstMerge.matchesImported, 1);
    EXPECT_EQ(firstMerge.matchesSkipped, 1);

    // Merge again: both should be skipped as duplicates
    auto secondMerge = dbManager->MergeDatabase(sourcePath);
    EXPECT_TRUE(secondMerge.success);
    EXPECT_EQ(secondMerge.matchesImported, 0);
    EXPECT_EQ(secondMerge.matchesSkipped, 2);

    RemoveTestDbFiles(sourcePath);
}

TEST_F(DatabaseManagerTest, MergeDatabaseCopiesOnlyFinishedReplayUploadsWithLinks) {
    const auto sourcePath = (tempDir.path / "replay_uploads.db").string();
    {
        DatabaseManager sourceDb;
        ASSERT_TRUE(sourceDb.Initialize(sourcePath));
        database::sqlite::Connection connection(sourceDb.GetRawDb(), false);
        connection.Execute(R"(
            INSERT INTO ReplayUploads (file_path, file_name, match_guid, state, ballchasing_url, created_at, updated_at)
            VALUES ('X:/done.replay', 'done.replay', 'match-done', 'done', 'https://ballchasing.com/replay/done', 1, 1),
                   ('X:/duplicate.replay', 'duplicate.replay', 'match-duplicate', 'duplicate', 'https://ballchasing.com/replay/duplicate', 1, 1),
                   ('X:/pending.replay', 'pending.replay', NULL, 'pending', 'https://ballchasing.com/replay/pending', 1, 1),
                   ('X:/uploading.replay', 'uploading.replay', NULL, 'uploading', 'https://ballchasing.com/replay/uploading', 1, 1),
                   ('X:/failed.replay', 'failed.replay', NULL, 'failed', 'https://ballchasing.com/replay/failed', 1, 1),
                   ('X:/review.replay', 'review.replay', NULL, 'review', 'https://ballchasing.com/replay/review', 1, 1),
                   ('X:/skipped.replay', 'skipped.replay', NULL, 'skipped', 'https://ballchasing.com/replay/skipped', 1, 1),
                   ('X:/no-link.replay', 'no-link.replay', NULL, 'done', NULL, 1, 1),
                   ('X:/empty-link.replay', 'empty-link.replay', NULL, 'duplicate', '', 1, 1);
            UPDATE ReplayUploads SET lifetime_attempts = 7, visibility = 'private', destination_fingerprint = 'source-only' WHERE state = 'done';
        )");
    }

    const auto result = dbManager->MergeDatabase(sourcePath);
    ASSERT_TRUE(result.success) << result.error;
    const auto done = dbManager->GetReplayUploadByPath("X:/done.replay");
    ASSERT_TRUE(done);
    EXPECT_EQ(done->state, "done");
    EXPECT_EQ(done->matchGuid, "match-done");
    EXPECT_EQ(done->ballchasingUrl, "https://ballchasing.com/replay/done");
    EXPECT_EQ(done->lifetimeAttempts, 7);
    EXPECT_EQ(done->visibility, "private");
    EXPECT_TRUE(done->destinationFingerprint.empty());
    const auto duplicate = dbManager->GetReplayUploadByPath("X:/duplicate.replay");
    ASSERT_TRUE(duplicate);
    EXPECT_EQ(duplicate->state, "duplicate");
    EXPECT_EQ(duplicate->ballchasingUrl, "https://ballchasing.com/replay/duplicate");
    EXPECT_EQ(dbManager->GetReplayUploadStatus().total, 2);
}

TEST_F(DatabaseManagerTest, MergeDatabaseRollsBackWhenReplayCopyFails) {
    const std::string sourcePath = (tempDir.path / "test_source_bad_replays.db").string();
    RemoveTestDbFiles(sourcePath);
    const std::string pid = "Steam|rollback_user";
    {
        auto sourceDb = std::make_shared<DatabaseManager>();
        ASSERT_TRUE(sourceDb->Initialize(sourcePath));
        MatchSaveSnapshot match;
        match.arenaName = "DFH Stadium";
        match.matchGuid = "rollback_guid";
        match.myTeam = 0;
        match.winnerTeam = 0;
        match.validResult = true;
        match.myPrimaryId = pid;
        match.playlistId = 10;
        match.roster[pid] = PlayerData{.primaryId = pid, .name = "Player1", .team = 0, .mmr = 1000};
        sourceDb->SaveMatch(match);
        ASSERT_EQ(sqlite3_exec(sourceDb->GetRawDb(),
                               "DROP TABLE ReplayUploads; CREATE TABLE ReplayUploads (id INTEGER PRIMARY KEY);",
                               nullptr, nullptr, nullptr),
                  SQLITE_OK);
    }

    const auto result = dbManager->MergeDatabase(sourcePath);
    EXPECT_FALSE(result.success);
    int wins = 0, losses = 0, games = 0;
    dbManager->GetGamemodeStats(pid, "1v1", wins, losses, games);
    EXPECT_EQ(games, 0);
    RemoveTestDbFiles(sourcePath);
}

TEST_F(DatabaseManagerTest, MergeDatabaseHandlesLegacySchema) {
    std::string legacyPath = (tempDir.path / "test_legacy_schema.db").string();
    RemoveTestDbFiles(legacyPath);

    // Create legacy sqlite database without playlist_id and mmr_estimated columns
    sqlite3* rawDb = nullptr;
    ASSERT_EQ(sqlite3_open(legacyPath.c_str(), &rawDb), SQLITE_OK);

    const char* schema = R"(
        CREATE TABLE Matches (
            id INTEGER PRIMARY KEY AUTOINCREMENT,
            timestamp DATETIME DEFAULT CURRENT_TIMESTAMP,
            arena TEXT,
            our_score INTEGER,
            their_score INTEGER,
            win BOOLEAN,
            match_guid TEXT,
            gamemode TEXT,
            player_count INTEGER
        );
        CREATE TABLE MatchPlayers (
            id INTEGER PRIMARY KEY AUTOINCREMENT,
            match_id INTEGER,
            primary_id TEXT,
            name TEXT,
            team INTEGER,
            mmr INTEGER,
            is_opponent BOOLEAN DEFAULT 0
        );
        INSERT INTO Matches (timestamp, arena, our_score, their_score, win, match_guid, gamemode, player_count)
        VALUES ('2024-01-01 12:00:00', 'DFH Stadium', 5, 2, 1, 'legacy_guid_1', '1v1', 2);
        INSERT INTO MatchPlayers (match_id, primary_id, name, team, mmr, is_opponent)
        VALUES (1, 'Steam|legacy_user', 'LegacyPlayer', 0, 1200, 0);
    )";

    char* errMsg = nullptr;
    ASSERT_EQ(sqlite3_exec(rawDb, schema, nullptr, nullptr, &errMsg), SQLITE_OK);
    sqlite3_close(rawDb);

    auto result = dbManager->MergeDatabase(legacyPath);
    EXPECT_TRUE(result.success);
    EXPECT_EQ(result.matchesImported, 1);
    EXPECT_EQ(result.playersImported, 1);

    int wins = 0, losses = 0, games = 0;
    dbManager->GetGamemodeStats("Steam|legacy_user", "1v1", wins, losses, games);
    EXPECT_EQ(games, 1);
    EXPECT_EQ(wins, 1);

    RemoveTestDbFiles(legacyPath);
}

TEST_F(DatabaseManagerTest, PeopleRecordsCountOnlySharedMatchesAndUseLatestName) {
    const std::string me = "Steam|me";
    auto saveMatch = [&](const std::string& guid, bool win, const std::string& owner, const std::string& mateName) {
        MatchSaveSnapshot snap;
        snap.playlistId = 11;
        snap.arenaName = "DFH Stadium";
        snap.matchGuid = guid;
        snap.myTeam = 0;
        snap.winnerTeam = win ? 0 : 1;
        snap.validResult = true;
        snap.myPrimaryId = owner;
        snap.roster[owner] = PlayerData{.primaryId = owner, .name = "Owner", .team = 0, .mmr = 1000};
        snap.roster["Steam|mate"] = PlayerData{.primaryId = "Steam|mate", .name = mateName, .team = 0, .mmr = 1000};
        snap.roster["Steam|rival"] = PlayerData{.primaryId = "Steam|rival", .name = "Rival", .team = 1, .mmr = 1000};
        snap.roster["Unknown|bot"] = PlayerData{.primaryId = "Unknown|bot", .name = "Bot", .team = 1, .mmr = 0};
        dbManager->SaveMatch(snap);
    };
    saveMatch("people-1", true, me, "OldName");
    saveMatch("people-2", false, me, "NewName");
    saveMatch("people-3", true, "Steam|someone-else", "Elsewhere");
    sqlite3_exec(dbManager->GetRawDb(), "UPDATE Matches SET timestamp = datetime('now', '-2 hours') WHERE match_guid = 'people-1';", nullptr, nullptr, nullptr);

    std::vector<PersonRecord> people;
    dbManager->GetPeopleRecords(me, people);

    ASSERT_EQ(people.size(), 2u);
    const auto find = [&](const std::string& id) {
        return *std::find_if(people.begin(), people.end(), [&](const PersonRecord& p) { return p.primaryId == id; });
    };
    const PersonRecord mate = find("Steam|mate");
    EXPECT_EQ(mate.name, "NewName");
    EXPECT_EQ(mate.winsWith, 1);
    EXPECT_EQ(mate.lossesWith, 1);
    EXPECT_EQ(mate.GamesAgainst(), 0);
    const PersonRecord rival = find("Steam|rival");
    EXPECT_EQ(rival.winsAgainst, 1);
    EXPECT_EQ(rival.lossesAgainst, 1);
    EXPECT_EQ(rival.GamesWith(), 0);
}

static int QueryIntScalar(sqlite3* db, const char* sql) {
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr) != SQLITE_OK) return -1;
    int val = -1;
    if (sqlite3_step(stmt) == SQLITE_ROW) {
        val = sqlite3_column_int(stmt, 0);
    }
    sqlite3_finalize(stmt);
    return val;
}

TEST_F(DatabaseManagerTest, MergeDatabaseUpgradesOnlyTheCopyAndIncludesCommittedWalRows) {
    using database::repository::Migrations;
    using database::repository::TransferService;
    using database::sqlite::Connection;
    const auto path = (tempDir.path / "v13.db").string();
    TempDirectory workspace;
    auto source = Connection::Open(path);
    std::string error;
    ASSERT_TRUE(Migrations::Migrate(source, 0, error)) << error;
    ASSERT_EQ(RemoveRatingSchemaForLegacyFixture(source.Handle()), SQLITE_OK);
    source.Execute(R"(
        PRAGMA journal_mode = WAL;
        PRAGMA wal_autocheckpoint = 0;
    )");
    auto reader = Connection::OpenReadOnly(path);
    reader.Execute("BEGIN;");
    ASSERT_EQ(QueryIntScalar(reader.Handle(), "SELECT COUNT(*) FROM Matches;"), 0);
    source.Execute(R"(
        BEGIN;
        INSERT INTO Matches (id, timestamp, arena, our_score, their_score, win, match_guid, playlist_id, gamemode)
        VALUES (1, '2025-05-01 10:00:00', 'DFH Stadium', 2, 1, 1, 'v13-wal-match', 11, '2v2');
        INSERT INTO MatchPlayers (match_id, primary_id, team, mmr, mmr_estimated, is_opponent)
        VALUES (1, 'Steam|v13', 0, 1130, 1, 0);
        COMMIT;
    )");

    Connection target(dbManager->GetRawDb(), false);
    const auto result = TransferService::MergeDatabase(target, path, ":memory:", workspace.path);
    ASSERT_TRUE(result.success) << result.error;
    EXPECT_EQ(result.matchesImported, 1);
    EXPECT_EQ(result.playersImported, 1);
    EXPECT_EQ(QueryIntScalar(target.Handle(), R"(
        SELECT p.mmr FROM Matches m JOIN MatchPlayers p ON p.match_id = m.id
        WHERE m.match_guid = 'v13-wal-match' AND p.primary_id = 'Steam|v13' AND p.mmr_estimated = 1;
    )"),
              1130);
    EXPECT_EQ(source.UserVersion(), 13);
    EXPECT_FALSE(source.TableExists("MatchRatingAttributions"));
    EXPECT_TRUE(std::filesystem::is_empty(workspace.path));
}

TEST_F(DatabaseManagerTest, MergeDatabaseDefaultsOpponentFlagForLegacySourceWithoutColumn) {
    using database::repository::Migrations;
    using database::sqlite::Connection;
    const auto path = (tempDir.path / "legacy-opponent.db").string();
    auto source = Connection::Open(path);
    std::string error;
    ASSERT_TRUE(Migrations::Migrate(source, 0, error)) << error;
    ASSERT_EQ(RemoveRatingSchemaForLegacyFixture(source.Handle()), SQLITE_OK);
    source.Execute(R"(
        ALTER TABLE MatchPlayers DROP COLUMN is_opponent;
        INSERT INTO Matches (id, arena, match_guid) VALUES (1, 'DFH Stadium', 'legacy-opponent');
        INSERT INTO MatchPlayers (match_id, primary_id, team, mmr)
        VALUES (1, 'Steam|legacy-player', 1, 1234);
    )");

    const auto result = dbManager->MergeDatabase(path);
    ASSERT_TRUE(result.success) << result.error;
    EXPECT_EQ(result.playersImported, 1);
    EXPECT_EQ(QueryIntScalar(dbManager->GetRawDb(), R"(
        SELECT p.is_opponent FROM MatchPlayers p JOIN Matches m ON m.id = p.match_id
        WHERE p.primary_id = 'Steam|legacy-player' AND m.match_guid = 'legacy-opponent';
    )"),
              0);
    EXPECT_EQ(source.UserVersion(), 13);
    EXPECT_FALSE(source.TableHasColumn("MatchPlayers", "is_opponent"));
}

TEST_F(DatabaseManagerTest, MergeDatabaseRefusesFutureSchemaWithoutChangingTarget) {
    using database::repository::Migrations;
    using database::sqlite::Connection;
    const auto path = (tempDir.path / "future-merge.db").string();
    auto source = Connection::Open(path);
    std::string error;
    ASSERT_TRUE(Migrations::Migrate(source, 0, error)) << error;
    source.Execute("INSERT INTO Matches (arena, match_guid, our_score) VALUES ('DFH Stadium', 'future-source', 4);");
    const int futureVersion = Migrations::LatestVersion() + 1;
    source.SetUserVersion(futureVersion);

    Connection target(dbManager->GetRawDb(), false);
    target.Execute("INSERT INTO Matches (arena, match_guid, our_score) VALUES ('Mannfield', 'resident', 2);");
    const auto result = dbManager->MergeDatabase(path);
    EXPECT_FALSE(result.success);
    EXPECT_FALSE(result.matchesCommitted);
    EXPECT_EQ(result.matchesImported, 0);
    EXPECT_NE(result.error.find("newer than this version of OmniStats supports"), std::string::npos) << result.error;
    EXPECT_EQ(QueryIntScalar(target.Handle(), "SELECT COUNT(*) FROM Matches;"), 1);
    EXPECT_EQ(QueryIntScalar(target.Handle(), "SELECT our_score FROM Matches WHERE match_guid = 'resident';"), 2);
    EXPECT_EQ(source.UserVersion(), futureVersion);
}

TEST_F(DatabaseManagerTest, MergeDatabaseCleansUpSnapshotWhenMigrationFails) {
    using database::repository::Migrations;
    using database::repository::TransferService;
    using database::sqlite::Connection;
    const auto path = (tempDir.path / "failed-upgrade.db").string();
    TempDirectory workspace;
    auto source = Connection::Open(path);
    std::string error;
    ASSERT_TRUE(Migrations::Migrate(source, 0, error)) << error;
    source.Execute(R"(
        INSERT INTO Matches (arena, match_guid) VALUES ('DFH Stadium', 'broken-source');
        PRAGMA user_version = 13;
    )");

    Connection target(dbManager->GetRawDb(), false);
    const auto result = TransferService::MergeDatabase(target, path, ":memory:", workspace.path);
    EXPECT_FALSE(result.success);
    EXPECT_FALSE(result.matchesCommitted);
    EXPECT_EQ(result.matchesImported, 0);
    EXPECT_NE(result.error.find("upgrade stopped at schema version 14"), std::string::npos) << result.error;
    EXPECT_EQ(QueryIntScalar(target.Handle(), "SELECT COUNT(*) FROM Matches;"), 0);
    EXPECT_EQ(source.UserVersion(), 13);
    EXPECT_TRUE(std::filesystem::is_empty(workspace.path));
}

TEST_F(DatabaseManagerTest, DeletingMatchesCascadesStatsAndRejectsOrphanStats) {
    MatchSaveSnapshot match;
    match.playlistId = 10;
    match.arenaName = "DFH Stadium";
    match.matchGuid = "foreign-key-stats";
    match.myPrimaryId = "Steam|cascade";
    match.myTeam = 0;
    match.winnerTeam = 0;
    match.validResult = true;
    match.roster[match.myPrimaryId] = PlayerData{
        .primaryId = match.myPrimaryId, .name = "Player", .team = 0, .goals = 2};
    dbManager->SaveMatch(match);
    auto* db = dbManager->GetRawDb();
    ASSERT_EQ(QueryIntScalar(db, "SELECT goals FROM MatchPlayerStats;"), 2);
    ASSERT_EQ(sqlite3_exec(db, "DELETE FROM MatchPlayers; DELETE FROM Matches;",
                           nullptr, nullptr, nullptr),
              SQLITE_OK);
    EXPECT_EQ(QueryIntScalar(db, "SELECT COUNT(*) FROM MatchPlayerStats;"), 0);
    EXPECT_EQ(QueryIntScalar(db, "SELECT COUNT(*) FROM MatchLocalStats;"), 0);
    EXPECT_EQ(sqlite3_exec(db, "INSERT INTO MatchLocalStats(match_id) VALUES(999);",
                           nullptr, nullptr, nullptr),
              SQLITE_CONSTRAINT);
}

TEST_F(DatabaseManagerTest, MigratesAllHistoricalSchemasToV2WithBackupsAndIdempotency) {
    struct HistoricalSchemaCase {
        const char* label;
        const char* ddlAndSeed;
        int initialUserVersion;
    };

    const HistoricalSchemaCase cases[] = {
        {"no_playlist_id",
         R"(
            CREATE TABLE Matches (
                id INTEGER PRIMARY KEY AUTOINCREMENT,
                timestamp DATETIME DEFAULT CURRENT_TIMESTAMP,
                arena TEXT,
                our_score INTEGER,
                their_score INTEGER,
                win BOOLEAN,
                match_guid TEXT,
                gamemode TEXT,
                player_count INTEGER
            );
            CREATE TABLE MatchPlayers (
                id INTEGER PRIMARY KEY AUTOINCREMENT,
                match_id INTEGER,
                primary_id TEXT,
                name TEXT,
                team INTEGER,
                mmr INTEGER,
                is_opponent BOOLEAN DEFAULT 0
            );
            INSERT INTO Matches (timestamp, arena, our_score, their_score, win, match_guid, gamemode, player_count)
            VALUES ('2025-01-10 12:00:00', 'DFH Stadium', 3, 1, 1, 'hist-guid-1', '2v2', 4),
                   ('2025-01-10 12:10:00', 'Mannfield', 1, 2, 0, 'hist-guid-2', '2v2', 4);
            INSERT INTO MatchPlayers (match_id, primary_id, name, team, mmr, is_opponent)
            VALUES (1, 'Steam|hist', 'Hero', 0, 1100, 0),
                   (1, 'Steam|opp', 'Opp', 1, 1090, 1),
                   (2, 'Steam|hist', 'Hero', 0, 1091, 0);
         )",
         0},
        {"no_result_pending",
         R"(
            CREATE TABLE Matches (
                id INTEGER PRIMARY KEY AUTOINCREMENT,
                timestamp DATETIME DEFAULT CURRENT_TIMESTAMP,
                arena TEXT,
                our_score INTEGER,
                their_score INTEGER,
                win BOOLEAN,
                match_guid TEXT,
                playlist_id INTEGER,
                gamemode TEXT,
                player_count INTEGER
            );
            CREATE TABLE MatchPlayers (
                id INTEGER PRIMARY KEY AUTOINCREMENT,
                match_id INTEGER,
                primary_id TEXT,
                name TEXT,
                team INTEGER,
                mmr INTEGER,
                mmr_estimated BOOLEAN DEFAULT 0,
                is_opponent BOOLEAN DEFAULT 0
            );
            CREATE TABLE Settings (key TEXT PRIMARY KEY, value TEXT);
            INSERT INTO Matches (timestamp, arena, our_score, their_score, win, match_guid, playlist_id, gamemode, player_count)
            VALUES ('2025-02-10 12:00:00', 'DFH Stadium', 4, 2, 1, 'hist-guid-1', 11, '2v2', 0),
                   ('2025-02-10 12:10:00', 'Mannfield', 0, 3, 0, 'hist-guid-2', 11, '2v2', 0);
            INSERT INTO MatchPlayers (match_id, primary_id, name, team, mmr, mmr_estimated, is_opponent)
            VALUES (1, 'Steam|hist', 'Hero', 0, 1150, 0, 0),
                   (1, 'Steam|opp', 'Opp', 1, 1140, 0, 1),
                   (2, 'Steam|hist', 'Hero', 0, 1139, 0, 0);
         )",
         0},
        {"current_v1",
         R"(
            CREATE TABLE Matches (
                id INTEGER PRIMARY KEY AUTOINCREMENT,
                timestamp DATETIME DEFAULT CURRENT_TIMESTAMP,
                arena TEXT,
                our_score INTEGER,
                their_score INTEGER,
                win BOOLEAN,
                match_guid TEXT,
                playlist_id INTEGER,
                gamemode TEXT,
                player_count INTEGER,
                result_pending BOOLEAN DEFAULT 0
            );
            CREATE TABLE MatchPlayers (
                id INTEGER PRIMARY KEY AUTOINCREMENT,
                match_id INTEGER,
                primary_id TEXT,
                name TEXT,
                team INTEGER,
                mmr INTEGER,
                mmr_estimated BOOLEAN DEFAULT 0,
                is_opponent BOOLEAN DEFAULT 0
            );
            CREATE TABLE Settings (key TEXT PRIMARY KEY, value TEXT);
            PRAGMA user_version = 1;
            INSERT INTO Matches (timestamp, arena, our_score, their_score, win, match_guid, playlist_id, gamemode, player_count, result_pending)
            VALUES ('2025-03-10 12:00:00', 'DFH Stadium', 2, 1, 1, 'hist-guid-1', 11, '2v2', 0, 0),
                   ('2025-03-10 12:10:00', 'Mannfield', 2, 3, 0, 'hist-guid-2', 11, '2v2', 0, 0);
            INSERT INTO MatchPlayers (match_id, primary_id, name, team, mmr, mmr_estimated, is_opponent)
            VALUES (1, 'Steam|hist', 'Hero', 0, 1200, 0, 0),
                   (1, 'Steam|opp', 'Opp', 1, 1190, 0, 1),
                   (2, 'Steam|hist', 'Hero', 0, 1189, 0, 0);
         )",
         1},
    };

    for (const auto& tc : cases) {
        const std::string path = (tempDir.path / (std::string("test_mig_") + tc.label + ".db")).string();
        const std::string backupPath = path + ".bak-v" + std::to_string(tc.initialUserVersion);
        RemoveTestDbFiles(path);
        std::filesystem::remove(backupPath);

        sqlite3* raw = nullptr;
        ASSERT_EQ(sqlite3_open(path.c_str(), &raw), SQLITE_OK);
        ASSERT_EQ(sqlite3_exec(raw, tc.ddlAndSeed, nullptr, nullptr, nullptr), SQLITE_OK);
        sqlite3_close(raw);

        {
            auto db = std::make_shared<DatabaseManager>();
            ASSERT_TRUE(db->Initialize(path)) << tc.label;
            EXPECT_EQ(db->GetSchemaVersion(), database::repository::Migrations::LatestVersion()) << tc.label;
            EXPECT_EQ(QueryIntScalar(db->GetRawDb(), "SELECT COUNT(*) FROM sqlite_master WHERE type='index' AND name='idx_matches_match_guid';"), 1)
                << tc.label;
            EXPECT_EQ(QueryIntScalar(db->GetRawDb(), "SELECT COUNT(*) FROM Matches;"), 2) << tc.label;
            EXPECT_EQ(QueryIntScalar(db->GetRawDb(), "SELECT COUNT(*) FROM MatchPlayers;"), 3) << tc.label;
            EXPECT_EQ(QueryIntScalar(db->GetRawDb(),
                                     "SELECT COUNT(*) FROM sqlite_master WHERE type='table' AND name IN ('MatchPlayerStats','MatchLocalStats');"),
                      2)
                << tc.label;
            EXPECT_EQ(QueryIntScalar(db->GetRawDb(),
                                     "SELECT COUNT(*) FROM sqlite_master WHERE type='index' AND name='idx_mp_primary_match';"),
                      1)
                << tc.label;
            EXPECT_TRUE(std::filesystem::exists(backupPath)) << tc.label;
        }

        // Reopening the upgraded database preserves the historical rows.
        {
            auto db = std::make_shared<DatabaseManager>();
            ASSERT_TRUE(db->Initialize(path)) << tc.label;
            EXPECT_EQ(db->GetSchemaVersion(), database::repository::Migrations::LatestVersion()) << tc.label;
            EXPECT_EQ(QueryIntScalar(db->GetRawDb(), "SELECT COUNT(*) FROM Matches;"), 2) << tc.label;
            EXPECT_EQ(QueryIntScalar(db->GetRawDb(), "SELECT COUNT(*) FROM MatchPlayers;"), 3) << tc.label;
        }

        RemoveTestDbFiles(path);
        std::filesystem::remove(backupPath);
    }
}

TEST_F(DatabaseManagerTest, MigrationBackupIncludesCommittedWalRows) {
    using database::sqlite::Connection;
    const std::string path = (tempDir.path / "wal-upgrade.db").string();
    auto source = Connection::Open(path);
    source.Execute(R"(
        CREATE TABLE Settings (key TEXT PRIMARY KEY, value TEXT);
        PRAGMA journal_mode=WAL;
        PRAGMA wal_autocheckpoint=0;
    )");
    auto reader = Connection::OpenReadOnly(path);
    reader.Execute("BEGIN;");
    EXPECT_EQ(QueryIntScalar(reader.Handle(), "SELECT COUNT(*) FROM Settings;"), 0);
    source.Execute("INSERT INTO Settings VALUES ('wal-only', 'committed');");

    DatabaseManager upgraded;
    ASSERT_TRUE(upgraded.Initialize(path)) << upgraded.InitializationError();
    auto backup = Connection::OpenReadOnly(path + ".bak-v0");
    EXPECT_EQ(backup.UserVersion(), 0);
    EXPECT_EQ(QueryIntScalar(backup.Handle(), "SELECT COUNT(*) FROM Settings WHERE key='wal-only';"), 1);
    EXPECT_EQ(QueryIntScalar(reader.Handle(), "SELECT COUNT(*) FROM Settings;"), 0);
}

TEST_F(DatabaseManagerTest, MigrationStopsBeforeChangingDataWhenBackupCannotBePublished) {
    using database::sqlite::Connection;
    const std::string path = (tempDir.path / "blocked-backup.db").string();
    {
        auto source = Connection::Open(path);
        source.Execute("CREATE TABLE Settings (key TEXT PRIMARY KEY, value TEXT);");
        auto earlier = Connection::Open(path + ".bak-v1");
        earlier.Execute("CREATE TABLE EarlierBackup (id INTEGER PRIMARY KEY);");
    }
    ASSERT_TRUE(std::filesystem::create_directory(path + ".bak-v0"));

    DatabaseManager upgraded;
    ASSERT_FALSE(upgraded.Initialize(path));
    EXPECT_NE(upgraded.InitializationError().find("back up"), std::string::npos);
    auto original = Connection::OpenReadOnly(path);
    EXPECT_EQ(original.UserVersion(), 0);
    EXPECT_FALSE(original.TableExists("Matches"));
    auto earlier = Connection::OpenReadOnly(path + ".bak-v1");
    EXPECT_TRUE(earlier.TableExists("EarlierBackup"));
    for (const auto& entry : std::filesystem::directory_iterator(tempDir.path)) {
        EXPECT_EQ(entry.path().filename().string().find(".tmp-"), std::string::npos);
    }
}

TEST_F(DatabaseManagerTest, MigrationFromV14PreservesMatchesOnFailureRetryAndRestore) {
    using database::sqlite::Connection;
    const auto path = (tempDir.path / "upgrade.db").string();
    if (const auto fixture = Env::Get("OMNISTATS_TEST_UPGRADE_DB"); fixture && !fixture->empty()) {
        std::filesystem::copy_file(*fixture, path);
    } else {
        auto seed = Connection::Open(path);
        std::string error;
        ASSERT_TRUE(database::repository::Migrations::Migrate(seed, 0, error)) << error;
        seed.Execute(R"(
            DROP TABLE ProChallengeMatches;
            DROP TABLE ProChallenges;
            DROP TABLE ProCoachingFindings;
            DROP TABLE ProCoachingReports;
            DROP TABLE ProRankGoals;
            ALTER TABLE ReplayUploads DROP COLUMN analysis_version;
            PRAGMA user_version = 14;
            INSERT INTO Matches(match_guid, arena, win) VALUES ('upgrade', 'Mannfield', 1);
        )");
    }
    int count;
    {
        auto db = Connection::Open(path);
        ASSERT_EQ(db.UserVersion(), 14);
        ASSERT_FALSE(db.TableHasColumn("ReplayUploads", "analysis_version"));
        count = QueryIntScalar(db.Handle(), "SELECT COUNT(*) FROM Matches;");
        ASSERT_GT(count, 0);
        db.Execute("CREATE VIEW ProChallenges AS SELECT 1;");
    }
    DatabaseManager failed;
    ASSERT_FALSE(failed.Initialize(path));
    EXPECT_NE(failed.InitializationError().find("schema version 16"), std::string::npos);
    {
        auto db = Connection::Open(path);
        EXPECT_EQ(db.UserVersion(), 14);
        EXPECT_FALSE(db.TableHasColumn("ReplayUploads", "analysis_version"));
        EXPECT_FALSE(db.TableExists("ProCoachingReports"));
        EXPECT_EQ(QueryIntScalar(db.Handle(), "SELECT COUNT(*) FROM Matches;"), count);
        db.Execute("DROP VIEW ProChallenges;");
    }
    {
        DatabaseManager upgraded;
        ASSERT_TRUE(upgraded.Initialize(path)) << upgraded.InitializationError();
        EXPECT_EQ(upgraded.GetSchemaVersion(), database::repository::Migrations::LatestVersion());
        EXPECT_EQ(QueryIntScalar(upgraded.GetRawDb(), "SELECT COUNT(*) FROM Matches;"), count);
        EXPECT_EQ(QueryIntScalar(upgraded.GetRawDb(), "SELECT COUNT(*) FROM pragma_foreign_key_check;"), 0);
    }
    const auto restored = (tempDir.path / "restored.db").string();
    std::filesystem::copy_file(path + ".bak-v14", restored);
    auto db = Connection::Open(restored);
    EXPECT_EQ(db.UserVersion(), 14);
    EXPECT_FALSE(db.TableHasColumn("ReplayUploads", "analysis_version"));
    EXPECT_FALSE(db.TableExists("ProChallenges"));
    EXPECT_EQ(QueryIntScalar(db.Handle(), "SELECT COUNT(*) FROM Matches;"), count);
    EXPECT_EQ(QueryIntScalar(db.Handle(), "SELECT COUNT(*) FROM pragma_integrity_check WHERE integrity_check <> 'ok';"), 0);
}

TEST_F(DatabaseManagerTest, SuccessfulMigrationBackupReplacesEarlierBackups) {
    using database::sqlite::Connection;
    const std::string path = (tempDir.path / "replace-backup.db").string();
    {
        auto source = Connection::Open(path);
        source.Execute("CREATE TABLE Settings (key TEXT PRIMARY KEY, value TEXT);");
        auto earlier = Connection::Open(path + ".bak-v7");
        earlier.Execute("CREATE TABLE EarlierBackup (id INTEGER PRIMARY KEY);");
        std::ofstream(path + ".bak-v7-export") << "chosen export";
        std::ofstream(path + ".bak-v") << "unrelated";
        ASSERT_TRUE(std::filesystem::create_directory(path + ".bak-v3"));
    }

    DatabaseManager upgraded;
    ASSERT_TRUE(upgraded.Initialize(path)) << upgraded.InitializationError();
    EXPECT_TRUE(std::filesystem::exists(path + ".bak-v0"));
    EXPECT_FALSE(std::filesystem::exists(path + ".bak-v7"));
    EXPECT_TRUE(std::filesystem::exists(path + ".bak-v7-export"));
    EXPECT_TRUE(std::filesystem::exists(path + ".bak-v"));
    EXPECT_TRUE(std::filesystem::is_directory(path + ".bak-v3"));
}

TEST_F(DatabaseManagerTest, LegacyArenaNamesAreRepairedOnceWithoutCascading) {
    const std::string path = (tempDir.path / "test_arena_names.db").string();
    RemoveTestDbFiles(path);
    {
        auto db = std::make_shared<DatabaseManager>();
        ASSERT_TRUE(db->Initialize(path));
        ASSERT_EQ(sqlite3_exec(db->GetRawDb(),
                               "INSERT INTO Matches (arena, our_score, their_score, win, match_guid) VALUES "
                               "('Champions Field (Stormy)', 1, 0, 1, 'a'), ('cs_p', 1, 0, 1, 'b'), ('UF_Day_P', 1, 0, 1, 'c'), "
                               "('Farmstead (Grs)', 1, 0, 1, 'd'), ('Neo Tokyo', 1, 0, 1, 'e'), ('Champions Field', 1, 0, 1, 'f');"
                               "DELETE FROM Settings WHERE key = 'arena_names_repaired_v1';",
                               nullptr, nullptr, nullptr),
                  SQLITE_OK);
    }
    const auto arenaFor = [](sqlite3* raw, const char* guid) {
        sqlite3_stmt* stmt = nullptr;
        std::string arena;
        if (sqlite3_prepare_v2(raw, "SELECT arena FROM Matches WHERE match_guid = ?1;", -1, &stmt, nullptr) == SQLITE_OK) {
            sqlite3_bind_text(stmt, 1, guid, -1, SQLITE_STATIC);
            if (sqlite3_step(stmt) == SQLITE_ROW) arena = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 0));
        }
        sqlite3_finalize(stmt);
        return arena;
    };
    for (int open = 0; open < 2; ++open) {
        auto db = std::make_shared<DatabaseManager>();
        ASSERT_TRUE(db->Initialize(path));
        auto* raw = db->GetRawDb();
        EXPECT_EQ(arenaFor(raw, "a"), "Mannfield (Stormy)") << open;
        EXPECT_EQ(arenaFor(raw, "b"), "Champions Field") << "a corrected cs_p row must not be renamed again, open " << open;
        EXPECT_EQ(arenaFor(raw, "c"), "Futura Garden") << open;
        EXPECT_EQ(arenaFor(raw, "d"), "Farmstead (Pitched)") << open;
        EXPECT_EQ(arenaFor(raw, "e"), "Neo Tokyo") << "ambiguous legacy names stay untouched, open " << open;
        EXPECT_EQ(arenaFor(raw, "f"), "Mannfield") << open;
    }
    RemoveTestDbFiles(path);
}

TEST_F(DatabaseManagerTest, MigrationV2FailureRollsBackAndPreventsStartup) {
    const std::string path = (tempDir.path / "test_mig_v2_fail.db").string();

    sqlite3* raw = nullptr;
    ASSERT_EQ(sqlite3_open(path.c_str(), &raw), SQLITE_OK);
    // Create a view named MatchLocalStats so migration v2 fails mid-transaction after creating MatchPlayerStats.
    ASSERT_EQ(sqlite3_exec(raw, R"(
        CREATE TABLE Matches (
            id INTEGER PRIMARY KEY AUTOINCREMENT,
            timestamp DATETIME DEFAULT CURRENT_TIMESTAMP,
            arena TEXT,
            our_score INTEGER,
            their_score INTEGER,
            win BOOLEAN,
            match_guid TEXT,
            gamemode TEXT,
            player_count INTEGER
        );
        CREATE TABLE MatchPlayers (
            id INTEGER PRIMARY KEY AUTOINCREMENT,
            match_id INTEGER,
            primary_id TEXT,
            name TEXT,
            team INTEGER,
            mmr INTEGER,
            is_opponent BOOLEAN DEFAULT 0
        );
        CREATE VIEW MatchLocalStats AS SELECT 1 AS dummy;
    )",
                           nullptr, nullptr, nullptr),
              SQLITE_OK);
    sqlite3_close(raw);

    DatabaseManager db;
    ASSERT_FALSE(db.Initialize(path));
    EXPECT_EQ(db.GetRawDb(), nullptr);
    EXPECT_NE(db.InitializationError().find("schema version 2"), std::string::npos);

    auto persisted = database::sqlite::Connection::OpenReadOnly(path);
    EXPECT_EQ(persisted.UserVersion(), 0);
    EXPECT_FALSE(persisted.TableHasColumn("Matches", "playlist_id"));
    EXPECT_FALSE(persisted.TableExists("MatchPlayerStats"));
    EXPECT_FALSE(persisted.TableExists("MatchAnalytics"));
}

TEST_F(DatabaseManagerTest, ExistingForeignKeyViolationsAreRepairedAfterBackup) {
    const std::string path = (tempDir.path / "test_fk_violation.db").string();
    RemoveTestDbFiles(path);
    const auto removeBackups = [&]() {
        for (const auto& entry : std::filesystem::directory_iterator(tempDir.path)) {
            if (entry.path().filename().string().rfind("test_fk_violation.db.bak-fk-", 0) == 0) std::filesystem::remove(entry.path());
        }
    };
    removeBackups();

    {
        auto db = std::make_shared<DatabaseManager>();
        ASSERT_TRUE(db->Initialize(path));
        MatchSaveSnapshot snap;
        snap.arenaName = "DFH Stadium";
        snap.matchGuid = "fk-kept-match";
        snap.playlistId = 11;
        snap.myTeam = 0;
        snap.winnerTeam = 0;
        snap.validResult = true;
        snap.score[0] = 3;
        snap.score[1] = 1;
        snap.myPrimaryId = "Steam|fk-user";
        snap.roster["Steam|fk-user"] = PlayerData{.primaryId = "Steam|fk-user", .name = "Player", .team = 0, .mmr = 1000, .goals = 2};
        db->SaveMatch(snap);
    }

    auto source = database::sqlite::Connection::Open(path);
    auto reader = database::sqlite::Connection::OpenReadOnly(path);
    reader.Execute("BEGIN;");
    ASSERT_EQ(QueryIntScalar(reader.Handle(), "SELECT COUNT(*) FROM MatchPlayerStats WHERE match_id = 999;"), 0);
    source.Execute(R"(
        PRAGMA wal_autocheckpoint = 0;
        PRAGMA foreign_keys = OFF;
        INSERT INTO MatchPlayerStats (match_id, primary_id) VALUES (999, 'Steam|orphan');
        UPDATE Matches SET session_id = 4242 WHERE match_guid = 'fk-kept-match';
    )");

    {
        auto db = std::make_shared<DatabaseManager>();
        ASSERT_TRUE(db->Initialize(path)) << db->InitializationError();
        sqlite3* repaired = db->GetRawDb();
        EXPECT_EQ(QueryIntScalar(repaired, "SELECT COUNT(*) FROM MatchPlayerStats WHERE match_id = 999;"), 0);
        EXPECT_EQ(QueryIntScalar(repaired, "SELECT COUNT(*) FROM MatchPlayerStats WHERE primary_id = 'Steam|fk-user';"), 1);
        EXPECT_EQ(QueryIntScalar(repaired, "SELECT COUNT(*) FROM Matches WHERE match_guid = 'fk-kept-match';"), 1);
        EXPECT_EQ(QueryIntScalar(repaired, "SELECT COUNT(*) FROM Matches WHERE session_id = 4242;"), 0);
        EXPECT_EQ(QueryIntScalar(repaired, "PRAGMA foreign_keys;"), 1);
    }

    std::string backup;
    for (const auto& entry : std::filesystem::directory_iterator(tempDir.path)) {
        if (entry.path().filename().string().rfind("test_fk_violation.db.bak-fk-", 0) == 0) backup = entry.path().string();
    }
    ASSERT_FALSE(backup.empty());
    auto unrepaired = database::sqlite::Connection::OpenReadOnly(backup);
    EXPECT_EQ(QueryIntScalar(unrepaired.Handle(), "SELECT COUNT(*) FROM MatchPlayerStats WHERE match_id = 999;"), 1);
    EXPECT_EQ(QueryIntScalar(unrepaired.Handle(), "SELECT COUNT(*) FROM Matches WHERE session_id = 4242;"), 1);
}

TEST_F(DatabaseManagerTest, GetRecentMatchHistoryExcludesMatchesAccountDidNotPlay) {
    const std::string accountA = "Steam|account-a";
    const std::string accountB = "Steam|account-b";

    auto saveForAccount = [&](const std::string& guid, const std::string& accountId) {
        MatchSaveSnapshot snap;
        snap.arenaName = "DFH Stadium";
        snap.matchGuid = guid;
        snap.playlistId = 10;
        snap.myTeam = 0;
        snap.winnerTeam = 0;
        snap.validResult = true;
        snap.score[0] = 3;
        snap.score[1] = 1;
        snap.myPrimaryId = accountId;
        snap.roster[accountId] = PlayerData{.primaryId = accountId, .name = "Player", .team = 0, .mmr = 1050};
        snap.roster["Steam|opp"] = PlayerData{.primaryId = "Steam|opp", .name = "Opp", .team = 1, .mmr = 1040};
        dbManager->SaveMatch(snap);
    };

    saveForAccount("match-a-1", accountA);
    saveForAccount("match-b-1", accountB);
    saveForAccount("match-a-2", accountA);

    const auto matchesA = ReadStoredRecentMatches(*dbManager, accountA, 10);
    ASSERT_EQ(matchesA.size(), 2u);
    EXPECT_EQ(matchesA[0].matchGuid, "match-a-2");
    EXPECT_EQ(matchesA[1].matchGuid, "match-a-1");

    const auto matchesB = ReadStoredRecentMatches(*dbManager, accountB, 10);
    ASSERT_EQ(matchesB.size(), 1u);
    EXPECT_EQ(matchesB[0].matchGuid, "match-b-1");
}

TEST_F(DatabaseManagerTest, SaveMatchAndGetPlayerStatSeriesPersistStatsAndNullUnobservedFields) {
    const std::string pid = "Steam|stats-player";

    MatchSaveSnapshot snap1;
    snap1.arenaName = "DFH Stadium";
    snap1.matchGuid = "stats-series-1";
    snap1.playlistId = 11; // Ranked Doubles (2v2)
    snap1.myTeam = 0;
    snap1.winnerTeam = 0;
    snap1.validResult = true;
    snap1.score[0] = 3;
    snap1.score[1] = 1;
    snap1.myPrimaryId = pid;
    snap1.endedAtUnixMs = 1'800'000'001'000;
    snap1.localStats.boostPickedUpSelf = 320;
    snap1.localStats.demoedSelf = 1;
    snap1.localStats.crossbarsSelf = 2;
    snap1.localStats.maxImpactForceSelf = 1450.0f;
    snap1.localStats.maxBallSpeedSelf = 112.5f;
    snap1.localStats.ownGoalsSelf = 0;
    snap1.roster[pid] = PlayerData{
        .primaryId = pid,
        .name = "Hero",
        .team = 0,
        .mmr = 1210,
        .goals = 2,
        .saves = 3,
        .shots = 5,
        .demos = 1,
        .assists = 1,
        .maxGoalSpeed = 108.0f,
        .fastestGoalTime = 14.5f,
    };
    snap1.roster["Steam|opp"] = PlayerData{
        .primaryId = "Steam|opp",
        .name = "Opponent",
        .team = 1,
        .mmr = 1200,
        .goals = 1,
        .saves = 1,
        .shots = 2,
        .demos = 1,
        .assists = 0,
    };
    dbManager->SaveMatch(snap1);

    MatchSaveSnapshot snap2 = snap1;
    snap2.matchGuid = "stats-series-2";
    snap2.playlistId = 10; // Ranked Duel (1v1)
    snap2.endedAtUnixMs = 1'800'000'002'000;
    snap2.localStats = {};
    snap2.roster[pid].goals = 0;
    snap2.roster[pid].maxGoalSpeed = 0.0f;
    snap2.roster[pid].fastestGoalTime = 0.0f;
    dbManager->SaveMatch(snap2);

    const auto allSeries = dbManager->GetPlayerStatSeries(pid, "", 10);
    ASSERT_EQ(allSeries.size(), 2u);
    EXPECT_EQ(allSeries[0].matchGuid, "stats-series-2");
    EXPECT_FALSE(allSeries[0].score.has_value());
    EXPECT_FALSE(allSeries[0].touches.has_value());
    EXPECT_FALSE(allSeries[0].carTouches.has_value());
    EXPECT_FALSE(allSeries[0].maxGoalSpeed.has_value());
    EXPECT_FALSE(allSeries[0].fastestGoalTime.has_value());
    EXPECT_FALSE(allSeries[0].hardestCrossbar.has_value());
    EXPECT_FALSE(allSeries[0].maxBallSpeed.has_value());
    EXPECT_FALSE(allSeries[0].durationSeconds.has_value());
    EXPECT_FALSE(allSeries[0].overtimeSeconds.has_value());

    const auto doublesSeries = dbManager->GetPlayerStatSeries(pid, "2v2", 10);
    ASSERT_EQ(doublesSeries.size(), 1u);
    const auto& r = doublesSeries[0];
    EXPECT_EQ(r.matchGuid, "stats-series-1");
    EXPECT_EQ(r.goals, 2);
    EXPECT_EQ(r.assists, 1);
    EXPECT_EQ(r.saves, 3);
    EXPECT_EQ(r.shots, 5);
    EXPECT_EQ(r.demos, 1);
    EXPECT_FALSE(r.score.has_value());
    EXPECT_FALSE(r.touches.has_value());
    EXPECT_FALSE(r.carTouches.has_value());
    ASSERT_TRUE(r.maxGoalSpeed.has_value());
    EXPECT_FLOAT_EQ(*r.maxGoalSpeed, 108.0f);
    ASSERT_TRUE(r.fastestGoalTime.has_value());
    EXPECT_FLOAT_EQ(*r.fastestGoalTime, 14.5f);
    EXPECT_TRUE(r.hasLocalStats);
    EXPECT_EQ(r.boostCollected, 320);
    EXPECT_EQ(r.demoed, 1);
    EXPECT_EQ(r.crossbars, 2);
    ASSERT_TRUE(r.hardestCrossbar.has_value());
    EXPECT_FLOAT_EQ(*r.hardestCrossbar, 1450.0f);
    ASSERT_TRUE(r.maxBallSpeed.has_value());
    EXPECT_FLOAT_EQ(*r.maxBallSpeed, 112.5f);
    EXPECT_EQ(r.ownGoals, 0);
    EXPECT_EQ(r.statsVersion, 1);

    const auto summary = dbManager->GetDetailedStatsSummary();
    EXPECT_EQ(summary.matchCount, 2);
    EXPECT_FALSE(summary.sinceDate.empty());
}

TEST_F(DatabaseManagerTest, PendingDestroyedMatchConfirmationUpsertsExactlyOneStatsRow) {
    const std::string pid = "Steam|pending-stats-player";

    MatchSaveSnapshot provisional;
    provisional.arenaName = "DFH Stadium";
    provisional.matchGuid = "pending-stats-guid";
    provisional.playlistId = 11;
    provisional.myTeam = 0;
    provisional.winnerTeam = 1;
    provisional.validResult = true;
    provisional.resultPending = true;
    provisional.score[0] = 1;
    provisional.score[1] = 2;
    provisional.myPrimaryId = pid;
    provisional.localStats.boostPickedUpSelf = 150;
    provisional.roster[pid] = PlayerData{.primaryId = pid, .name = "Hero", .team = 0, .mmr = 1100, .goals = 1, .saves = 2};
    provisional.roster["Steam|opp"] = PlayerData{.primaryId = "Steam|opp", .name = "Opp", .team = 1, .mmr = 1100, .goals = 2};
    dbManager->SaveMatch(provisional);
    SessionRecap recap;
    recap.valid = true;
    recap.account = pid;
    recap.matchGuids.push_back(provisional.matchGuid);
    recap.totals.goals = 5;
    recap.totals.assistsTotal = 9;
    const auto sessionId = dbManager->SaveSession(recap);
    ASSERT_GT(sessionId, 0);
    std::string error;
    EXPECT_FALSE(dbManager->SetMatchResult(1, "Steam|opp", false, error));

    MatchSaveSnapshot confirmed = provisional;
    confirmed.resultPending = false;
    confirmed.winnerTeam = 0;
    confirmed.score[0] = 3;
    confirmed.score[1] = 2;
    confirmed.localStats.boostPickedUpSelf = 210;
    confirmed.roster[pid].goals = 2;
    confirmed.roster[pid].assists = 1;
    confirmed.roster[pid].saves = 4;
    dbManager->SaveMatch(confirmed);
    dbManager->SaveMatch(confirmed);
    const auto saved = dbManager->GetSession(sessionId);
    EXPECT_EQ(saved.totals.wins, 1);
    EXPECT_EQ(saved.totals.goals, 7);
    EXPECT_EQ(saved.totals.assists, 1);
    EXPECT_EQ(saved.totals.saves, 4);
    EXPECT_EQ(saved.totals.boostPickedUp, 210);
    EXPECT_EQ(saved.totals.assistsTotal, 9);
    EXPECT_EQ(saved.totals.teamGoals, 3);
    EXPECT_EQ(saved.totals.goalParticipations, 3);

    EXPECT_EQ(QueryIntScalar(dbManager->GetRawDb(), "SELECT COUNT(*) FROM MatchLocalStats;"), 1);
    EXPECT_EQ(QueryIntScalar(dbManager->GetRawDb(), "SELECT COUNT(*) FROM MatchPlayerStats;"), 2);

    const auto series = dbManager->GetPlayerStatSeries(pid, "", 10);
    ASSERT_EQ(series.size(), 1u);
    EXPECT_TRUE(series[0].win);
    EXPECT_EQ(series[0].goals, 2);
    EXPECT_EQ(series[0].assists, 1);
    EXPECT_EQ(series[0].saves, 4);
    EXPECT_EQ(series[0].boostCollected, 210);
}

TEST_F(DatabaseManagerTest, MergeDatabaseV1ToV2AndV2ToV2WithoutDuplicatesAndExportDeleteParity) {
    const std::string v1SourcePath = (tempDir.path / "test_merge_v1_source.db").string();
    const std::string v2SourcePath = (tempDir.path / "test_merge_v2_source.db").string();
    RemoveTestDbFiles(v1SourcePath);
    RemoveTestDbFiles(v2SourcePath);

    const std::string pid = "Steam|parity-user";

    // 1. Create a v1 source DB (no MatchPlayerStats / MatchLocalStats tables)
    {
        sqlite3* raw = nullptr;
        ASSERT_EQ(sqlite3_open(v1SourcePath.c_str(), &raw), SQLITE_OK);
        ASSERT_EQ(sqlite3_exec(raw, R"(
            CREATE TABLE Matches (
                id INTEGER PRIMARY KEY AUTOINCREMENT,
                timestamp DATETIME DEFAULT CURRENT_TIMESTAMP,
                arena TEXT,
                our_score INTEGER,
                their_score INTEGER,
                win BOOLEAN,
                match_guid TEXT,
                playlist_id INTEGER,
                gamemode TEXT,
                player_count INTEGER,
                result_pending BOOLEAN DEFAULT 0
            );
            CREATE TABLE MatchPlayers (
                id INTEGER PRIMARY KEY AUTOINCREMENT,
                match_id INTEGER,
                primary_id TEXT,
                name TEXT,
                team INTEGER,
                mmr INTEGER,
                mmr_estimated BOOLEAN DEFAULT 0,
                is_opponent BOOLEAN DEFAULT 0,
                FOREIGN KEY(match_id) REFERENCES Matches(id)
            );
            CREATE TABLE Settings (key TEXT PRIMARY KEY, value TEXT);
            PRAGMA user_version = 1;
            INSERT INTO Matches (timestamp, arena, our_score, their_score, win, match_guid, playlist_id, gamemode, player_count)
            VALUES ('2025-05-01 10:00:00', 'DFH Stadium', 2, 1, 1, 'v1-only-guid', 11, '2v2', 0);
            INSERT INTO MatchPlayers (match_id, primary_id, name, team, mmr, mmr_estimated, is_opponent)
            VALUES (1, 'Steam|parity-user', 'Hero', 0, 1100, 0, 0);
        )",
                               nullptr, nullptr, nullptr),
                  SQLITE_OK);
        sqlite3_close(raw);
    }

    // 2. Create a v2 source DB with detailed stats
    {
        auto v2Source = std::make_shared<DatabaseManager>();
        ASSERT_TRUE(v2Source->Initialize(v2SourcePath));
        MatchSaveSnapshot snap;
        snap.arenaName = "Mannfield";
        snap.matchGuid = "v2-stats-guid";
        snap.playlistId = 11;
        snap.myTeam = 0;
        snap.winnerTeam = 0;
        snap.validResult = true;
        snap.score[0] = 4;
        snap.score[1] = 1;
        snap.myPrimaryId = pid;
        snap.localStats.boostPickedUpSelf = 280;
        snap.localStats.crossbarsSelf = 1;
        snap.localStats.maxImpactForceSelf = 900.0f;
        snap.roster[pid] = PlayerData{
            .primaryId = pid, .name = "Hero", .team = 0, .mmr = 1120, .goals = 3, .saves = 2, .shots = 6, .demos = 1, .assists = 1};
        v2Source->SaveMatch(snap);
    }

    auto& account = dbManager->AccountStatsModel();
    auto& summary = dbManager->DetailedStatsSummaryModel();
    account.Use(pid);
    summary.Use({});
    const auto bothReady = [&] {
        return account.Read().state == database::ReadState::Ready && summary.Read().state == database::ReadState::Ready;
    };
    ASSERT_TRUE(WaitForTestCondition(bothReady));
    const auto before = LoadInsights(pid);
    ASSERT_TRUE(before);
    EXPECT_TRUE(before->outcomes.empty());

    // Merge v1 -> v2
    const auto mergeV1 = dbManager->MergeDatabase(v1SourcePath);
    EXPECT_TRUE(mergeV1.success) << mergeV1.error;
    EXPECT_EQ(mergeV1.matchesImported, 1);

    // Merge v2 -> v2 (twice to verify deduplication by match_guid)
    const auto mergeV2First = dbManager->MergeDatabase(v2SourcePath);
    EXPECT_TRUE(mergeV2First.success) << mergeV2First.error;
    EXPECT_EQ(mergeV2First.matchesImported, 1);
    ASSERT_TRUE(WaitForTestCondition(bothReady));
    const auto mergedAccount = account.Read();
    const auto mergedSummary = summary.Read();
    ASSERT_TRUE(mergedAccount.value && mergedSummary.value);
    EXPECT_EQ(mergedAccount.value->gamemodes.at("2v2").total, 2);
    EXPECT_EQ(mergedSummary.value->matchCount, 1);
    const auto mergedInsights = LoadInsights(pid);
    ASSERT_TRUE(mergedInsights);
    EXPECT_EQ(mergedInsights->outcomes.size(), 2u);
    ASSERT_EQ(mergedInsights->sessions.size(), 2u);

    const auto mergeV2Second = dbManager->MergeDatabase(v2SourcePath);
    EXPECT_TRUE(mergeV2Second.success) << mergeV2Second.error;
    EXPECT_EQ(mergeV2Second.matchesImported, 0);
    EXPECT_EQ(mergeV2Second.matchesSkipped, 1);
    EXPECT_EQ(account.Read().revision, mergedAccount.revision);
    EXPECT_EQ(summary.Read().revision, mergedSummary.revision);

    EXPECT_EQ(QueryIntScalar(dbManager->GetRawDb(), "SELECT COUNT(*) FROM Matches;"), 2);
    EXPECT_EQ(QueryIntScalar(dbManager->GetRawDb(), "SELECT COUNT(*) FROM MatchPlayerStats;"), 1);
    EXPECT_EQ(QueryIntScalar(dbManager->GetRawDb(), "SELECT COUNT(*) FROM MatchLocalStats;"), 1);

    const auto series = dbManager->GetPlayerStatSeries(pid, "2v2", 10);
    ASSERT_EQ(series.size(), 1u);
    EXPECT_EQ(series[0].matchGuid, "v2-stats-guid");
    EXPECT_EQ(series[0].goals, 3);
    EXPECT_EQ(series[0].saves, 2);
    EXPECT_EQ(series[0].boostCollected, 280);

    // ExportLocalData includes stats per player and local_stats per match
    Storage::InitializeEnvironment();
    std::string exportPath;
    std::string exportError;
    ASSERT_TRUE(dbManager->ExportLocalData(LocalDataExport::Full, exportPath, exportError)) << exportError;
    {
        std::ifstream jsonIn(exportPath + "matches.json");
        ASSERT_TRUE(jsonIn.is_open());
        const auto exported = nlohmann::json::parse(jsonIn).at("matches");
        ASSERT_EQ(exported.size(), 2u);
        const auto v1MatchIt = std::find_if(exported.begin(), exported.end(), [](const auto& m) {
            return m["match_guid"] == "v1-only-guid";
        });
        const auto v2MatchIt = std::find_if(exported.begin(), exported.end(), [](const auto& m) {
            return m["match_guid"] == "v2-stats-guid";
        });
        ASSERT_NE(v1MatchIt, exported.end());
        ASSERT_NE(v2MatchIt, exported.end());
        EXPECT_TRUE((*v1MatchIt)["local_stats"].is_null());
        EXPECT_TRUE((*v1MatchIt)["players"][0]["stats"].is_null());

        ASSERT_TRUE((*v2MatchIt)["local_stats"].is_object());
        EXPECT_EQ((*v2MatchIt)["local_stats"]["boost_collected"], 280);
        EXPECT_EQ((*v2MatchIt)["local_stats"]["crossbars"], 1);
        ASSERT_TRUE((*v2MatchIt)["players"][0]["stats"].is_object());
        EXPECT_EQ((*v2MatchIt)["players"][0]["stats"]["goals"], 3);
        EXPECT_EQ((*v2MatchIt)["players"][0]["stats"]["saves"], 2);
        EXPECT_TRUE((*v2MatchIt)["players"][0]["stats"]["score"].is_null());
        EXPECT_TRUE((*v2MatchIt)["players"][0]["stats"]["touches"].is_null());
    }
    std::error_code ec;
    std::filesystem::remove_all(exportPath, ec);

    // DeleteLocalMatchHistory clears v2 tables as well
    std::string deleteError;
    ASSERT_TRUE(dbManager->DeleteLocalMatchHistory(deleteError)) << deleteError;
    ASSERT_TRUE(WaitForTestCondition(bothReady));
    ASSERT_TRUE(account.Read().value && summary.Read().value);
    EXPECT_TRUE(account.Read().value->gamemodes.empty());
    EXPECT_EQ(summary.Read().value->matchCount, 0);
    const auto clearedInsights = LoadInsights(pid);
    ASSERT_TRUE(clearedInsights);
    EXPECT_TRUE(clearedInsights->outcomes.empty());
    EXPECT_TRUE(clearedInsights->sessions.empty());
    EXPECT_EQ(QueryIntScalar(dbManager->GetRawDb(), "SELECT COUNT(*) FROM Matches;"), 0);
    EXPECT_EQ(QueryIntScalar(dbManager->GetRawDb(), "SELECT COUNT(*) FROM MatchPlayers;"), 0);
    EXPECT_EQ(QueryIntScalar(dbManager->GetRawDb(), "SELECT COUNT(*) FROM MatchPlayerStats;"), 0);
    EXPECT_EQ(QueryIntScalar(dbManager->GetRawDb(), "SELECT COUNT(*) FROM MatchLocalStats;"), 0);

    RemoveTestDbFiles(v1SourcePath);
    RemoveTestDbFiles(v2SourcePath);
}

TEST_F(DatabaseManagerTest, GetMatchMmrContextAggregatesLobbiesAndExcludesOtherAccounts) {
    const std::string me = "Steam|me";

    // Match 1: complete 2v2 lobby, me=1020, mate=980 (teamAvg=1000), opp1=1040, opp2=1060 (oppAvg=1050)
    {
        MatchSaveSnapshot snap;
        snap.arenaName = "DFH Stadium";
        snap.matchGuid = "mmr-ctx-1";
        snap.myTeam = 0;
        snap.winnerTeam = 0;
        snap.validResult = true;
        snap.playlistId = 11;
        snap.gamemode = "2v2";
        snap.endedAtUnixMs = 1'700'000'000'000LL;
        snap.myPrimaryId = me;
        snap.roster[me] = PlayerData{.primaryId = me, .name = "Me", .team = 0, .mmr = 1020};
        snap.roster["Steam|mate"] = PlayerData{.primaryId = "Steam|mate", .name = "Mate", .team = 0, .mmr = 980};
        snap.roster["Steam|opp1"] = PlayerData{.primaryId = "Steam|opp1", .name = "Opp1", .team = 1, .mmr = 1040};
        snap.roster["Steam|opp2"] = PlayerData{.primaryId = "Steam|opp2", .name = "Opp2", .team = 1, .mmr = 1060};
        dbManager->SaveMatch(snap);
    }

    // Match 2: incomplete 2v2 lobby (opp2 has mmr=0) and local player's MMR is estimated
    {
        MatchSaveSnapshot snap;
        snap.arenaName = "Mannfield";
        snap.matchGuid = "mmr-ctx-2";
        snap.myTeam = 0;
        snap.winnerTeam = 1;
        snap.validResult = true;
        snap.playlistId = 11;
        snap.gamemode = "2v2";
        snap.endedAtUnixMs = 1'700'000'600'000LL;
        snap.myPrimaryId = me;
        snap.localMmrNeedsReconciliation = true;
        snap.roster[me] = PlayerData{.primaryId = me, .name = "Me", .team = 0, .mmr = 1030};
        snap.roster["Steam|mate"] = PlayerData{.primaryId = "Steam|mate", .name = "Mate", .team = 0, .mmr = 990};
        snap.roster["Steam|opp1"] = PlayerData{.primaryId = "Steam|opp1", .name = "Opp1", .team = 1, .mmr = 1050};
        snap.roster["Steam|opp2"] = PlayerData{.primaryId = "Steam|opp2", .name = "Opp2", .team = 1, .mmr = 0};
        dbManager->SaveMatch(snap);
    }

    // Match 3: complete 1v1 lobby
    {
        MatchSaveSnapshot snap;
        snap.arenaName = "Champions Field";
        snap.matchGuid = "mmr-ctx-3";
        snap.myTeam = 0;
        snap.winnerTeam = 0;
        snap.validResult = true;
        snap.playlistId = 10;
        snap.gamemode = "1v1";
        snap.endedAtUnixMs = 1'700'001'200'000LL;
        snap.myPrimaryId = me;
        snap.roster[me] = PlayerData{.primaryId = me, .name = "Me", .team = 0, .mmr = 900};
        snap.roster["Steam|duel_opp"] = PlayerData{.primaryId = "Steam|duel_opp", .name = "DuelOpp", .team = 1, .mmr = 940};
        dbManager->SaveMatch(snap);
    }

    // Match 4: played by another account, must be excluded for `me`
    {
        MatchSaveSnapshot snap;
        snap.arenaName = "Utopia Coliseum";
        snap.matchGuid = "mmr-ctx-other";
        snap.myTeam = 0;
        snap.winnerTeam = 0;
        snap.validResult = true;
        snap.playlistId = 10;
        snap.gamemode = "1v1";
        snap.endedAtUnixMs = 1'700'001'800'000LL;
        snap.myPrimaryId = "Steam|someone-else";
        snap.roster["Steam|someone-else"] = PlayerData{.primaryId = "Steam|someone-else", .name = "Other", .team = 0, .mmr = 1100};
        snap.roster["Steam|other-opp"] = PlayerData{.primaryId = "Steam|other-opp", .name = "OtherOpp", .team = 1, .mmr = 1120};
        dbManager->SaveMatch(snap);
    }

    const auto insights = LoadInsights(me);
    ASSERT_TRUE(insights);
    const auto& rows = insights->mmrContext;

    ASSERT_EQ(rows.size(), 3u);
    EXPECT_EQ(rows[0].playlist, "Doubles");
    EXPECT_TRUE(rows[0].win);
    EXPECT_EQ(rows[0].myMmr, 1020);
    EXPECT_FALSE(rows[0].mmrEstimated);
    EXPECT_DOUBLE_EQ(rows[0].teamAvg, 1000.0);
    EXPECT_DOUBLE_EQ(rows[0].oppAvg, 1050.0);
    EXPECT_EQ(rows[0].teamCount, 2);
    EXPECT_EQ(rows[0].oppCount, 2);

    EXPECT_EQ(rows[1].playlist, "Doubles");
    EXPECT_FALSE(rows[1].win);
    EXPECT_EQ(rows[1].myMmr, 1030);
    EXPECT_TRUE(rows[1].mmrEstimated);
    EXPECT_DOUBLE_EQ(rows[1].teamAvg, 1010.0);
    EXPECT_DOUBLE_EQ(rows[1].oppAvg, 1050.0);
    EXPECT_EQ(rows[1].teamCount, 2);
    EXPECT_EQ(rows[1].oppCount, 1);

    EXPECT_EQ(rows[2].playlist, "Duel");
    EXPECT_TRUE(rows[2].win);
    EXPECT_EQ(rows[2].myMmr, 900);
    EXPECT_FALSE(rows[2].mmrEstimated);
    EXPECT_DOUBLE_EQ(rows[2].teamAvg, 900.0);
    EXPECT_DOUBLE_EQ(rows[2].oppAvg, 940.0);
    EXPECT_EQ(rows[2].teamCount, 1);
    EXPECT_EQ(rows[2].oppCount, 1);

    const GapReport report = Insights::ComputeGapTrends(rows, "All");
    EXPECT_EQ(report.games, 2);
    EXPECT_EQ(report.wins, 2);
}

TEST_F(DatabaseManagerTest, MigrationV2ToV3CreatesSessionsTableAndMatchSessionIndex) {
    const std::string path = (tempDir.path / "test_mig_v2_to_v3.db").string();
    const std::string backupPath = path + ".bak-v2";
    RemoveTestDbFiles(path);
    std::filesystem::remove(backupPath);

    sqlite3* raw = nullptr;
    ASSERT_EQ(sqlite3_open(path.c_str(), &raw), SQLITE_OK);
    ASSERT_EQ(sqlite3_exec(raw, R"(
        CREATE TABLE Matches (
            id INTEGER PRIMARY KEY AUTOINCREMENT,
            timestamp DATETIME DEFAULT CURRENT_TIMESTAMP,
            arena TEXT,
            our_score INTEGER,
            their_score INTEGER,
            win BOOLEAN,
            match_guid TEXT,
            playlist_id INTEGER,
            gamemode TEXT,
            player_count INTEGER,
            result_pending BOOLEAN DEFAULT 0
        );
        CREATE TABLE MatchPlayers (
            id INTEGER PRIMARY KEY AUTOINCREMENT,
            match_id INTEGER,
            primary_id TEXT,
            name TEXT,
            team INTEGER,
            mmr INTEGER,
            mmr_estimated BOOLEAN DEFAULT 0,
            is_opponent BOOLEAN DEFAULT 0
        );
        CREATE TABLE Settings (key TEXT PRIMARY KEY, value TEXT);
        CREATE TABLE MatchPlayerStats (
            match_id INTEGER NOT NULL REFERENCES Matches(id) ON DELETE CASCADE,
            primary_id TEXT NOT NULL,
            score INTEGER, goals INTEGER, assists INTEGER, saves INTEGER, shots INTEGER, demos INTEGER,
            touches INTEGER, car_touches INTEGER, max_goal_speed REAL, fastest_goal_time REAL,
            PRIMARY KEY (match_id, primary_id)
        );
        CREATE TABLE MatchLocalStats (
            match_id INTEGER PRIMARY KEY REFERENCES Matches(id) ON DELETE CASCADE,
            boost_collected INTEGER, demoed INTEGER, crossbars INTEGER, hardest_crossbar REAL,
            max_ball_speed REAL, own_goals INTEGER, duration_seconds REAL, overtime_seconds REAL,
            stats_version INTEGER NOT NULL DEFAULT 1
        );
        PRAGMA user_version = 2;
        INSERT INTO Matches (timestamp, arena, our_score, their_score, win, match_guid, playlist_id, gamemode, player_count, result_pending)
        VALUES ('2026-01-10 18:00:00', 'DFH Stadium', 3, 1, 1, 'v2-m1', 11, '2v2', 0, 0),
               ('2026-01-10 18:10:00', 'Mannfield', 1, 2, 0, 'v2-m2', 11, '2v2', 0, 0);
        INSERT INTO MatchPlayers (match_id, primary_id, name, team, mmr, mmr_estimated, is_opponent)
        VALUES (1, 'Steam|v2mate', 'Mate', 0, 1100, 0, 0),
               (2, 'Steam|v2mate', 'Mate', 0, 1091, 0, 0),
               (1, 'Steam|v2user', 'Hero', 0, 1100, 0, 0),
               (2, 'Steam|v2user', 'Hero', 0, 1091, 0, 0);
    )",
                           nullptr, nullptr, nullptr),
              SQLITE_OK);
    sqlite3_close(raw);

    {
        auto db = std::make_shared<DatabaseManager>();
        ASSERT_TRUE(db->Initialize(path, "Steam|v2user"));
        EXPECT_EQ(db->GetSchemaVersion(), database::repository::Migrations::LatestVersion());
        EXPECT_TRUE(std::filesystem::exists(backupPath));
        EXPECT_EQ(QueryIntScalar(db->GetRawDb(), "SELECT COUNT(*) FROM sqlite_master WHERE type='table' AND name='Sessions';"), 1);
        EXPECT_EQ(QueryIntScalar(db->GetRawDb(), "SELECT COUNT(*) FROM sqlite_master WHERE type='index' AND name='idx_matches_session';"), 1);

        db->InsightsModel().Use("Steam|v2user");
        ASSERT_TRUE(WaitForTestCondition([&] { return db->InsightsModel().Read().state == database::ReadState::Ready; }));
        const auto sessions = db->ListSessions("Steam|v2user", 0, 10);
        ASSERT_EQ(sessions.size(), 1u);
        EXPECT_EQ(sessions[0].source, "backfill");
        EXPECT_EQ(sessions[0].totals.wins, 1);
        EXPECT_EQ(sessions[0].totals.losses, 1);
        ASSERT_TRUE(sessions[0].totals.mmrChangeByPlaylist.count("2v2"));
        EXPECT_EQ(sessions[0].totals.mmrChangeByPlaylist.at("2v2"), -9);
        EXPECT_TRUE(sessions[0].HasKnownMmrChange());
        EXPECT_EQ(sessions[0].totals.totalMmrChange, -9.0f);
        EXPECT_FALSE(sessions[0].totals.rating);
        EXPECT_EQ(QueryIntScalar(db->GetRawDb(), R"(
            SELECT COUNT(*) FROM Sessions WHERE rating_generation IS NULL
              AND json_type(totals_json, '$.ratingLedgerVersion') IS NULL
              AND json_extract(mmr_change_json, '$."2v2"') = -9;
        )"),
                  1);
        EXPECT_EQ(QueryIntScalar(db->GetRawDb(), "SELECT COUNT(*) FROM Matches WHERE session_id IS NOT NULL;"), 2);
    }

    RemoveTestDbFiles(path);
    std::filesystem::remove(backupPath);
}

TEST_F(DatabaseManagerTest, BackfillStopsWhenLinkingFailsAndLeavesNoOrphanSessions) {
    const std::string pid = "Steam|backfill-blocked";
    database::sqlite::Connection connection(dbManager->GetRawDb(), false);
    for (int i = 0; i < 3; ++i) {
        MatchSaveSnapshot snap;
        snap.arenaName = "DFH Stadium";
        snap.matchGuid = "bf-blocked-" + std::to_string(i);
        snap.playlistId = 11;
        snap.myTeam = 0;
        snap.winnerTeam = 0;
        snap.validResult = true;
        snap.score[0] = 2;
        snap.score[1] = 1;
        snap.myPrimaryId = pid;
        snap.endedAtUnixMs = (1'750'000'000LL + i * 600) * 1000;
        snap.roster[pid] = PlayerData{.primaryId = pid, .name = "Hero", .team = 0};
        snap.roster["Steam|opp"] = PlayerData{.primaryId = "Steam|opp", .name = "Opp", .team = 1};
        ASSERT_EQ(database::repository::MatchRepository::SaveMatch(connection, snap),
                  database::repository::MatchRepository::SaveOutcome::Inserted);
    }
    sqlite3* db = dbManager->GetRawDb();
    ASSERT_EQ(sqlite3_exec(db,
                           "CREATE TEMP TRIGGER block_session_link BEFORE UPDATE OF session_id ON Matches "
                           "BEGIN SELECT RAISE(ABORT, 'blocked'); END;",
                           nullptr, nullptr, nullptr),
              SQLITE_OK);

    EXPECT_EQ(dbManager->BackfillSessions({.preferredAccount = pid}, 2), 0);
    EXPECT_EQ(QueryIntScalar(db, "SELECT COUNT(*) FROM Sessions;"), 0);
    EXPECT_EQ(QueryIntScalar(db, "SELECT COUNT(*) FROM Matches WHERE session_id IS NULL;"), 3);

    ASSERT_EQ(sqlite3_exec(db, "DROP TRIGGER block_session_link;", nullptr, nullptr, nullptr), SQLITE_OK);
    EXPECT_EQ(dbManager->BackfillSessions({.preferredAccount = pid}, 2), 1);
    EXPECT_EQ(QueryIntScalar(db, "SELECT COUNT(*) FROM Matches WHERE session_id IS NULL;"), 0);
}

TEST_F(DatabaseManagerTest, BackfillOrdinaryTotalsExcludeLinkedPendingResults) {
    database::sqlite::Connection db(dbManager->GetRawDb(), false);
    db.Execute(R"(
        INSERT INTO Sessions (id, account, source) VALUES (1, 'Steam|hero', 'backfill');
        INSERT INTO Matches (id, session_id, timestamp, win, our_score, gamemode, playlist_id, result_pending)
        VALUES (1, 1, datetime(1000, 'unixepoch'), 1, 2, '2v2', 11, 0),
               (2, 1, datetime(1100, 'unixepoch'), 0, 5, '2v2', 11, 1);
        INSERT INTO MatchPlayers (match_id, primary_id, team) VALUES (1, 'Steam|hero', 0), (2, 'Steam|hero', 0);
        INSERT INTO MatchPlayerStats (match_id, primary_id, goals, assists, saves, shots, demos)
        VALUES (1, 'Steam|hero', 1, 0, 2, 3, 0), (2, 'Steam|hero', 5, 0, 8, 9, 0);
        INSERT INTO MatchLocalStats (match_id, boost_collected, demoed, crossbars, own_goals)
        VALUES (1, 20, 1, 0, 0), (2, 100, 2, 0, 0);
    )");
    ASSERT_TRUE(database::repository::SessionRepository::RecomputeBackfillSession(db, 1, "Steam|hero"));
    auto recap = dbManager->GetSession(1);
    EXPECT_EQ(recap.totals.wins, 1);
    EXPECT_EQ(recap.totals.losses, 0);
    EXPECT_EQ(recap.totals.goals, 1);
    EXPECT_EQ(recap.totals.saves, 2);
    EXPECT_EQ(recap.totals.boostPickedUp, 20);
    EXPECT_EQ(recap.totals.teamGoals, 2);
    EXPECT_EQ(recap.gamemodes.at("2v2").total, 1);
    db.Execute("UPDATE Matches SET result_pending = 0 WHERE id = 2;");
    ASSERT_TRUE(database::repository::SessionRepository::RecomputeBackfillSession(db, 1, "Steam|hero"));
    recap = dbManager->GetSession(1);
    EXPECT_EQ(recap.totals.losses, 1);
    EXPECT_EQ(recap.totals.goals, 6);
    EXPECT_EQ(recap.gamemodes.at("2v2").total, 2);
}

TEST_F(DatabaseManagerTest, BackfillTeamGoalsUsesRosterOnlyForNonpositiveScore) {
    database::sqlite::Connection db(dbManager->GetRawDb(), false);
    db.Execute(R"(
        INSERT INTO Sessions (id, account, source) VALUES (1, 'Steam|hero', 'backfill');
        INSERT INTO Matches (id, session_id, timestamp, win, our_score, gamemode, playlist_id)
        VALUES (1, 1, datetime(1000, 'unixepoch'), 0, 0, '2v2', 11),
               (2, 1, datetime(1100, 'unixepoch'), 1, 5, '2v2', 11),
               (3, 1, datetime(1200, 'unixepoch'), 0, 0, '1v1', 10);
        INSERT INTO MatchPlayers (match_id, primary_id, team) VALUES
               (1, 'Steam|hero', 0), (1, 'Steam|teammate', 0), (1, 'Steam|opponent', 1),
               (2, 'Steam|hero', 0), (2, 'Steam|teammate', 0), (3, 'Steam|hero', 0);
        INSERT INTO MatchPlayerStats (match_id, primary_id, goals, assists)
        VALUES (1, 'Steam|hero', 2, 1), (1, 'Steam|teammate', 1, 0), (1, 'Steam|opponent', 7, 0),
               (2, 'Steam|hero', 1, 0), (2, 'Steam|teammate', 9, 0);
    )");
    using Repo = database::repository::SessionRepository;
    ASSERT_TRUE(Repo::RecomputeBackfillSession(db, 1, "Steam|hero"));
    auto recap = Repo::GetSession(db, 1);
    EXPECT_TRUE(recap.HasKnownOrdinary("teamGoals"));
    EXPECT_TRUE(recap.HasKnownOrdinary("goalParticipations"));
    EXPECT_EQ(recap.totals.teamGoals, 8);
    EXPECT_EQ(recap.totals.goalParticipations, 4);
    db.Execute("UPDATE MatchPlayerStats SET goals = NULL WHERE match_id = 1 AND primary_id = 'Steam|teammate';");
    ASSERT_TRUE(Repo::RecomputeBackfillSession(db, 1, "Steam|hero"));
    recap = Repo::GetSession(db, 1);
    EXPECT_FALSE(recap.HasKnownOrdinary("teamGoals"));
    EXPECT_FALSE(recap.HasKnownOrdinary("goalParticipations"));
}

TEST_F(DatabaseManagerTest, BackfillOrdinaryCompletenessWithMissingStatsRows) {
    database::sqlite::Connection db(dbManager->GetRawDb(), false);
    db.Execute(R"(
        INSERT INTO Sessions (id, account, source) VALUES (1, 'Steam|hero', 'backfill');
        INSERT INTO Matches (id, session_id, timestamp, win, our_score, gamemode, playlist_id)
        VALUES (1, 1, datetime(1000, 'unixepoch'), 1, 2, '2v2', 11),
               (2, 1, datetime(1100, 'unixepoch'), NULL, 1, '2v2', 11);
        INSERT INTO MatchPlayers (match_id, primary_id, team) VALUES (1, 'Steam|hero', 0), (2, 'Steam|hero', 0);
        INSERT INTO MatchPlayerStats (match_id, primary_id, goals, assists, saves, shots, demos, max_goal_speed, fastest_goal_time)
        VALUES (1, 'Steam|hero', 1, 0, 0, 1, 0, 88, 5), (2, 'Steam|hero', NULL, 0, 0, 2, 1, NULL, NULL);
        INSERT INTO MatchLocalStats (match_id, boost_collected, demoed, crossbars, hardest_crossbar, max_ball_speed, own_goals)
        VALUES (1, 20, 1, 0, NULL, 50, 0), (2, 100, 2, 0, NULL, NULL, 1);
    )");
    using Repo = database::repository::SessionRepository;
    ASSERT_TRUE(Repo::RecomputeBackfillSession(db, 1, "Steam|hero"));
    auto recap = Repo::GetSession(db, 1);
    EXPECT_FALSE(recap.HasKnownOrdinary("goals"));
    EXPECT_FALSE(recap.HasKnownOrdinary("goalParticipations"));
    EXPECT_TRUE(recap.HasKnownOrdinary("saves"));
    EXPECT_EQ(recap.totals.saves, 0);
    EXPECT_EQ(recap.totals.shots, 3);
    EXPECT_TRUE(recap.HasKnownOrdinary("wins"));
    EXPECT_TRUE(recap.HasKnownOrdinary("losses"));
    EXPECT_EQ(recap.totals.wins, 1);
    EXPECT_EQ(recap.totals.losses, 1);
    EXPECT_EQ(recap.gamemodes.at("2v2").wins, 1);
    EXPECT_EQ(recap.gamemodes.at("2v2").losses, 1);
    EXPECT_EQ(recap.gamemodes.at("2v2").total, 2);
    EXPECT_EQ(recap.totals.maxGoalSpeedSelf, 88);
    EXPECT_EQ(recap.totals.fastestGoalTimeSelf, 5);
    EXPECT_TRUE(recap.HasKnownOrdinary("maxImpactForceSelf"));
    EXPECT_EQ(recap.totals.maxImpactForceSelf, 0);
    EXPECT_EQ(recap.totals.boostPickedUp, 120);
    for (const char* field : {"savesTotal", "shotsTotal", "demosTotal", "assistsTotal", "crossbarsTotal", "ownGoals", "maxGoalSpeed", "maxBallSpeed", "maxImpactForce", "fastestGoalTime"}) {
        EXPECT_FALSE(recap.HasKnownOrdinary(field)) << field;
    }

    db.Execute("DELETE FROM MatchPlayerStats;");
    ASSERT_TRUE(Repo::RecomputeBackfillSession(db, 1, "Steam|hero"));
    recap = Repo::GetSession(db, 1);
    EXPECT_FALSE(recap.HasKnownOrdinary("shots"));
    EXPECT_TRUE(recap.HasKnownOrdinary("boostPickedUp"));
    EXPECT_EQ(recap.totals.boostPickedUp, 120);
    EXPECT_TRUE(recap.HasKnownOrdinary("teamGoals"));
    EXPECT_EQ(recap.totals.teamGoals, 3);
    db.Execute("DELETE FROM MatchPlayers WHERE match_id = 2;");
    ASSERT_TRUE(Repo::RecomputeBackfillSession(db, 1, "Steam|hero"));
    recap = Repo::GetSession(db, 1);
    EXPECT_TRUE(recap.HasKnownOrdinary("boostPickedUp"));
    EXPECT_EQ(recap.totals.boostPickedUp, 120);
    EXPECT_TRUE(recap.HasKnownOrdinary("demoed"));
    EXPECT_EQ(recap.totals.demoed, 3);
    db.Execute("DELETE FROM MatchLocalStats WHERE match_id = 2;");
    ASSERT_TRUE(Repo::RecomputeBackfillSession(db, 1, "Steam|hero"));
    EXPECT_FALSE(Repo::GetSession(db, 1).HasKnownOrdinary("boostPickedUp"));
}

TEST_F(DatabaseManagerTest, BackfillUpgradesUnversionedOnlyAndPreservesMmrAndLiveJson) {
    database::sqlite::Connection db(dbManager->GetRawDb(), false);
    db.Execute(R"(
        INSERT INTO Sessions (id, account, started_at, ended_at, wins, losses, totals_json, mmr_change_json, source)
        VALUES (1, 'Steam|hero', 100, 200, 9, 8, '{"goals":999,"totalMmrChange":42,"sessionGeneration":2}', '{"2v2":42}', 'backfill'),
               (2, 'Steam|hero', 300, 400, 1, 0, '{"goals":7,"totalMmrChange":3}', '{"2v2":3}', 'live'),
               (3, 'Steam|hero', 500, 600, 1, 0, 'malformed', '{"2v2":9}', 'backfill'),
               (4, 'Steam|hero', 700, 800, 1, 0, '{"ordinaryAggregateVersion":1,"ordinaryUnknownFields":7,"goals":42}', '{}', 'backfill'),
               (5, 'Steam|hero', 900, 1000, 0, 0, '{}', '{}', 'backfill');
        INSERT INTO Matches (id, session_id, timestamp, win, our_score, gamemode, playlist_id)
        VALUES (1, 1, datetime(150, 'unixepoch'), 1, 3, '2v2', 11),
               (3, 3, datetime(550, 'unixepoch'), 1, 1, '2v2', 11);
        INSERT INTO MatchPlayers (match_id, primary_id, team) VALUES (1, 'Steam|hero', 0), (3, 'Steam|hero', 0);
        INSERT INTO MatchPlayerStats (match_id, primary_id, goals, assists, saves, shots, demos)
        VALUES (1, 'Steam|hero', 2, 0, 1, 3, 0), (3, 'Steam|hero', 1, 0, 0, 1, 0);
    )");
    using Repo = database::repository::SessionRepository;
    EXPECT_TRUE(Repo::HasUnversionedBackfills(db));
    EXPECT_FALSE(Repo::GetSession(db, 1).HasKnownOrdinary("goals"));
    EXPECT_FALSE(Repo::GetSession(db, 3).HasKnownOrdinary("goals"));
    EXPECT_FALSE(Repo::GetSession(db, 4).HasKnownOrdinary("goals"));
    const auto copyPath = (tempDir.path / "ordinary-backfill-copy.db").string();
    {
        auto destination = database::sqlite::Connection::Open(copyPath);
        auto* backup = sqlite3_backup_init(destination.Handle(), "main", db.Handle(), "main");
        ASSERT_NE(backup, nullptr);
        const int step = sqlite3_backup_step(backup, -1);
        const int finish = sqlite3_backup_finish(backup);
        ASSERT_EQ(step, SQLITE_DONE);
        ASSERT_EQ(finish, SQLITE_OK);
    }
    DatabaseManager upgraded;
    ASSERT_TRUE(upgraded.Initialize(copyPath));
    upgraded.StopAndDrain();
    database::sqlite::Connection copy(upgraded.GetRawDb(), false);
    EXPECT_TRUE(Repo::HasUnversionedBackfills(db));
    auto recap = Repo::GetSession(copy, 1);
    EXPECT_TRUE(recap.HasKnownOrdinary("goals"));
    EXPECT_EQ(recap.totals.goals, 2);
    EXPECT_EQ(recap.totals.wins, 1);
    EXPECT_EQ(recap.totals.losses, 0);
    EXPECT_EQ(recap.startedAtUnix, 100);
    EXPECT_EQ(recap.endedAtUnix, 200);
    EXPECT_EQ(recap.NetMmrChange(), 42);
    EXPECT_EQ(Repo::GetSession(copy, 3).totals.goals, 1);
    EXPECT_EQ(Repo::GetSession(copy, 3).NetMmrChange(), 9);
    EXPECT_EQ(Repo::GetSession(copy, 2).totals.goals, 7);
    const auto empty = Repo::GetSession(copy, 5);
    EXPECT_TRUE(empty.HasKnownOrdinary("wins"));
    EXPECT_TRUE(empty.HasKnownOrdinary("losses"));
    EXPECT_TRUE(empty.HasKnownOrdinary("goals"));
    EXPECT_TRUE(empty.HasKnownOrdinary("boostPickedUp"));
    EXPECT_EQ(empty.Games(), 0);
    EXPECT_EQ(empty.totals.goals, 0);
    EXPECT_EQ(empty.totals.boostPickedUp, 0);
    EXPECT_FALSE(Repo::HasUnversionedBackfills(copy));
    EXPECT_EQ(Repo::UpgradeUnversionedBackfills(copy), 0);
    database::sqlite::Statement rows(copy, "SELECT totals_json, mmr_change_json FROM Sessions WHERE id IN (1,2) ORDER BY id;");
    ASSERT_TRUE(rows.Step());
    auto json = nlohmann::json::parse(rows.Get<std::string>(0));
    EXPECT_EQ(json["ordinaryAggregateVersion"], 1);
    EXPECT_EQ(json["totalMmrChange"], 42);
    EXPECT_EQ(rows.Get<std::string>(1), R"({"2v2":42})");
    ASSERT_TRUE(rows.Step());
    EXPECT_EQ(rows.Get<std::string>(0), R"({"goals":7,"totalMmrChange":3})");
    EXPECT_EQ(rows.Get<std::string>(1), R"({"2v2":3})");
    database::sqlite::Statement integrity(copy, "PRAGMA integrity_check;");
    ASSERT_TRUE(integrity.Step());
    EXPECT_EQ(integrity.Get<std::string>(0), "ok");
}

TEST_F(DatabaseManagerTest, BackfillMatchesComputeTrendsSittingCountAndIsIdempotent) {
    const std::string pid = "Steam|backfill-user";
    const int64_t t0 = 1'750'000'000;
    const int64_t gap = Insights::kSessionGapSeconds;
    database::sqlite::Connection connection(dbManager->GetRawDb(), false);

    // 3 sittings: [t0, t0+600, t0+1200], break >2h, [t1, t1+500], break >2h, [t2]
    const int64_t t1 = t0 + 1200 + gap + 10;
    const int64_t t2 = t1 + 500 + gap + 60;
    const std::vector<std::pair<int64_t, bool>> schedule = {
        {t0, true},
        {t0 + 600, true},
        {t0 + 1200, false},
        {t1, false},
        {t1 + 500, true},
        {t2, true},
    };

    for (size_t i = 0; i < schedule.size(); ++i) {
        MatchSaveSnapshot snap;
        snap.arenaName = "DFH Stadium";
        snap.matchGuid = "bf-guid-" + std::to_string(i);
        snap.playlistId = 11;
        snap.gamemode = "2v2";
        snap.myTeam = 0;
        snap.winnerTeam = schedule[i].second ? 0 : 1;
        snap.validResult = true;
        snap.score[0] = schedule[i].second ? 3 : 1;
        snap.score[1] = schedule[i].second ? 1 : 3;
        snap.myPrimaryId = pid;
        snap.endedAtUnixMs = schedule[i].first * 1000;
        snap.roster[pid] = PlayerData{.primaryId = pid, .name = "Hero", .team = 0, .mmr = 0, .goals = 1, .saves = 2};
        snap.roster["Steam|opp"] = PlayerData{.primaryId = "Steam|opp", .name = "Opp", .team = 1, .mmr = 0};
        ASSERT_EQ(database::repository::MatchRepository::SaveMatch(connection, snap),
                  database::repository::MatchRepository::SaveOutcome::Inserted);
    }

    const auto insights = LoadInsights(pid);
    ASSERT_TRUE(insights);
    const TrendsReport trends = Insights::ComputeTrends(insights->outcomes);
    ASSERT_EQ(trends.sessions, 3);

    const SessionBackfillContext active{.preferredAccount = pid, .activeMatchGuids = {"bf-guid-5"}};
    EXPECT_EQ(dbManager->BackfillSessions(active, 2), trends.sessions - 1);
    EXPECT_EQ(QueryIntScalar(dbManager->GetRawDb(), "SELECT COUNT(*) FROM Matches WHERE session_id IS NULL AND match_guid = 'bf-guid-5';"), 1);
    EXPECT_EQ(dbManager->BackfillSessions({.preferredAccount = pid}, 2), 1);
    EXPECT_EQ(dbManager->BackfillSessions({.preferredAccount = pid}, 2), 0);

    const auto sessions = dbManager->ListSessions(pid, 0, 20);
    ASSERT_EQ(static_cast<int>(sessions.size()), trends.sessions);
    EXPECT_EQ(sessions[0].totals.wins, 1);
    EXPECT_EQ(sessions[0].totals.losses, 0);
    EXPECT_FALSE(sessions[0].HasKnownMmrChange());

    EXPECT_EQ(sessions[1].totals.wins, 1);
    EXPECT_EQ(sessions[1].totals.losses, 1);

    EXPECT_EQ(sessions[2].totals.wins, 2);
    EXPECT_EQ(sessions[2].totals.losses, 1);
    EXPECT_EQ(sessions[2].totals.goals, 3);
    EXPECT_EQ(sessions[2].totals.saves, 6);
}

TEST_F(DatabaseManagerTest, LateConfirmationUpdatesStoredSessionTotals) {
    const std::string pid = "Steam|late-confirm";
    SessionRecap recap;
    recap.valid = true;
    recap.account = pid;
    recap.startedAtUnix = 1'760'000'000;
    recap.endedAtUnix = 1'760'001'200;
    recap.sessionGeneration = 4;
    recap.totals.wins = 2;
    recap.totals.losses = 0;
    recap.totals.goals = 4;
    recap.gamemodes["2v2"] = {2, 0, 2};

    auto& model = dbManager->InsightsModel();
    const auto empty = LoadInsights(pid);
    ASSERT_TRUE(empty);
    ASSERT_TRUE(empty->sessions.empty());

    struct Gate {
        std::promise<void> entered;
        TestReleaseGate release;
    } gate;
    auto entered = gate.entered.get_future();
    ASSERT_EQ(sqlite3_trace_v2(dbManager->GetRawDb(), SQLITE_TRACE_STMT, [](unsigned, void* arg, void* stmt, void*) -> int {
                                  if (std::string_view(sqlite3_sql(static_cast<sqlite3_stmt*>(stmt))).find("SELECT pid, name, SUM(ww)") != std::string_view::npos) {
                                      auto& gate = *static_cast<Gate*>(arg);
                                      gate.entered.set_value();
                                      gate.release.Wait();
                                  }
                                  return 0; }, &gate), SQLITE_OK);
    const int64_t sid = dbManager->SaveSession(recap);
    const bool loading = entered.wait_for(std::chrono::seconds(3)) == std::future_status::ready;
    const auto reloading = model.Read();
    EXPECT_TRUE(gate.release.Release()) << "Session Insights read gate timed out after 10 seconds";
    EXPECT_EQ(sqlite3_trace_v2(dbManager->GetRawDb(), 0, nullptr, nullptr), SQLITE_OK);
    ASSERT_TRUE(loading);
    EXPECT_EQ(reloading.state, database::ReadState::Loading);
    EXPECT_EQ(reloading.value, empty);
    ASSERT_GT(sid, 0);
    const auto saved = LoadInsights(pid);
    ASSERT_TRUE(saved);
    ASSERT_EQ(saved->sessions.size(), 1u);
    EXPECT_EQ(saved->sessions.front().totals.wins, 2);

    // Destroyed match from generation 4 confirms later as a loss with 1 goal.
    recap.totals.losses = 1;
    recap.totals.goals = 5;
    recap.totals.mmrChangeByPlaylist["2v2"] = 11;
    recap.gamemodes["2v2"] = {2, 1, 3};
    recap.mmrOwnerPrimaryId = recap.account;
    recap.account.clear();
    ASSERT_TRUE(dbManager->UpdateSession(recap));

    const auto updated = LoadInsights(pid);
    ASSERT_TRUE(updated);
    const auto& all = updated->sessions;
    ASSERT_EQ(all.size(), 1u);
    EXPECT_EQ(all[0].id, sid);
    EXPECT_EQ(all[0].totals.wins, 2);
    EXPECT_EQ(all[0].totals.losses, 1);
    EXPECT_EQ(all[0].totals.goals, 5);
    EXPECT_EQ(all[0].NetMmrChange(), 11);

    const auto switched = model.Use("Steam|different-session-account");
    EXPECT_EQ(switched.state, database::ReadState::Loading);
    EXPECT_FALSE(switched.value);
    const auto other = LoadInsights("Steam|different-session-account");
    ASSERT_TRUE(other);
    EXPECT_TRUE(other->sessions.empty());
}

TEST_F(DatabaseManagerTest, QueryMatchesFiltersSortsAndPagesOnSeededMultiAccountDb) {
    sqlite3* db = dbManager->GetRawDb();
    ASSERT_NE(db, nullptr);

    const std::string accA = "Steam|accA";
    const std::string accB = "Epic|accB";
    const std::string accC = "PS4|accC";

    struct SeedAccount {
        std::string id;
        std::string name;
        int count;
    };
    const std::vector<SeedAccount> accounts = {
        {accA, "AlphaUser", 320},
        {accB, "BravoUser", 120},
        {accC, "CharlieUser", 60},
    };

    const char* arenas[4] = {"DFH Stadium", "Mannfield", "Champions Field", "Utopia Coliseum"};
    struct ModeSpec {
        int playlistId;
        const char* gamemode;
        int teamSize;
    };
    const ModeSpec modes[5] = {
        {11, "2v2", 2},
        {13, "3v3", 3},
        {10, "1v1", 1},
        {27, "hoops", 2},
        {2, "casual", 2},
    };

    ASSERT_EQ(sqlite3_exec(db, "BEGIN TRANSACTION;", nullptr, nullptr, nullptr), SQLITE_OK);
    sqlite3_stmt* matchStmt = nullptr;
    sqlite3_stmt* playerStmt = nullptr;
    ASSERT_EQ(sqlite3_prepare_v2(
                  db,
                  "INSERT INTO Matches (id, timestamp, arena, our_score, their_score, win, match_guid, playlist_id, gamemode, player_count, result_pending) "
                  "VALUES (?, datetime(?, 'unixepoch'), ?, ?, ?, ?, ?, ?, ?, 0, 0);",
                  -1, &matchStmt, nullptr),
              SQLITE_OK);
    ASSERT_EQ(sqlite3_prepare_v2(
                  db,
                  "INSERT INTO MatchPlayers (match_id, primary_id, name, team, mmr, mmr_estimated, is_opponent) "
                  "VALUES (?, ?, ?, ?, ?, 0, ?);",
                  -1, &playerStmt, nullptr),
              SQLITE_OK);

    int nextMatchId = 1;
    const int64_t baseUnix = 1'700'000'000LL;
    std::map<std::string, int> lastMmrByModeA;
    std::map<int64_t, std::optional<int>> expectedDeltaByMatchA;

    for (const auto& acc : accounts) {
        for (int i = 0; i < acc.count; ++i) {
            const int matchId = nextMatchId++;
            const ModeSpec& mode = modes[i % 5];
            const char* arena = arenas[i % 4];
            const bool win = (i % 3 != 0);
            const int ourScore = win ? (2 + (i % 5)) : (i % 2);
            const int theirScore = win ? (i % 2) : (2 + (i % 4));
            // Give pair of matches identical timestamps periodically to exercise stable id tiebreak
            const int64_t ts = baseUnix + static_cast<int64_t>((i / 2) * 600 + (acc.id == accA ? 0 : 50));
            const std::string guid = "seed-" + acc.id + "-" + std::to_string(i);

            sqlite3_bind_int(matchStmt, 1, matchId);
            sqlite3_bind_int64(matchStmt, 2, ts);
            sqlite3_bind_text(matchStmt, 3, arena, -1, SQLITE_STATIC);
            sqlite3_bind_int(matchStmt, 4, ourScore);
            sqlite3_bind_int(matchStmt, 5, theirScore);
            sqlite3_bind_int(matchStmt, 6, win ? 1 : 0);
            sqlite3_bind_text(matchStmt, 7, guid.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_int(matchStmt, 8, mode.playlistId);
            sqlite3_bind_text(matchStmt, 9, mode.gamemode, -1, SQLITE_STATIC);
            ASSERT_EQ(sqlite3_step(matchStmt), SQLITE_DONE);
            sqlite3_reset(matchStmt);
            sqlite3_clear_bindings(matchStmt);

            const int stepDelta = win ? (7 + (i % 9)) : -(6 + (i % 8));
            int myMmr = 1100 + i * 2;
            if (acc.id == accA) {
                auto it = lastMmrByModeA.find(mode.gamemode);
                if (it == lastMmrByModeA.end()) {
                    myMmr = 1200;
                    expectedDeltaByMatchA[matchId] = std::nullopt;
                } else {
                    myMmr = it->second + stepDelta;
                    expectedDeltaByMatchA[matchId] = stepDelta;
                }
                lastMmrByModeA[mode.gamemode] = myMmr;
            }

            auto insertPlayer = [&](const std::string& pid, const std::string& name, int team, int mmr, bool opp) {
                sqlite3_bind_int(playerStmt, 1, matchId);
                sqlite3_bind_text(playerStmt, 2, pid.c_str(), -1, SQLITE_TRANSIENT);
                sqlite3_bind_text(playerStmt, 3, name.c_str(), -1, SQLITE_TRANSIENT);
                sqlite3_bind_int(playerStmt, 4, team);
                sqlite3_bind_int(playerStmt, 5, mmr);
                sqlite3_bind_int(playerStmt, 6, opp ? 1 : 0);
                ASSERT_EQ(sqlite3_step(playerStmt), SQLITE_DONE);
                sqlite3_reset(playerStmt);
                sqlite3_clear_bindings(playerStmt);
            };

            insertPlayer(acc.id, acc.name, 0, myMmr, false);
            if (mode.teamSize >= 2) {
                const bool withZylo = (i % 2 == 0);
                insertPlayer(withZylo ? "Steam|zylo" : "Steam|kronovi",
                             withZylo ? "Zylo" : "Kronovi",
                             0, myMmr - 10, false);
            }
            if (mode.teamSize >= 3) {
                insertPlayer("Steam|third", "ThirdMate", 0, myMmr - 5, false);
            }
            for (int oppIdx = 0; oppIdx < mode.teamSize; ++oppIdx) {
                const bool vsGarrett = (oppIdx == 0 && (i % 4 == 0));
                insertPlayer(vsGarrett ? "Steam|garrett" : ("Steam|opp_" + std::to_string(oppIdx)),
                             vsGarrett ? "GarrettG" : ("Opponent" + std::to_string(oppIdx)),
                             1, myMmr + 5, true);
            }
        }
    }
    sqlite3_finalize(matchStmt);
    sqlite3_finalize(playerStmt);
    ASSERT_EQ(sqlite3_exec(db, "COMMIT TRANSACTION;", nullptr, nullptr, nullptr), SQLITE_OK);

    // 1. Participation filter per account
    {
        std::vector<MatchRow> rows;
        int total = 0;
        MatchQuery q;
        q.account = accA;
        dbManager->QueryMatches(q, rows, total);
        EXPECT_EQ(total, 320);
        EXPECT_EQ(rows.size(), 100u);

        q.account = accB;
        dbManager->QueryMatches(q, rows, total);
        EXPECT_EQ(total, 120);
        EXPECT_EQ(rows.size(), 100u);

        q.account = accC;
        dbManager->QueryMatches(q, rows, total);
        EXPECT_EQ(total, 60);
        EXPECT_EQ(rows.size(), 60u);

        q.account = "Steam|nonexistent";
        dbManager->QueryMatches(q, rows, total);
        EXPECT_EQ(total, 0);
        EXPECT_TRUE(rows.empty());
    }

    // 2. Paging without duplicates or gaps + MMR delta verification
    {
        std::vector<MatchRow> allPaged;
        std::set<int64_t> seenIds;
        int total = 0;
        for (int offset = 0; offset < 350; offset += 45) {
            MatchQuery q;
            q.account = accA;
            q.offset = offset;
            q.limit = 45;
            q.sort = MatchQuery::Sort::Newest;
            std::vector<MatchRow> page;
            dbManager->QueryMatches(q, page, total);
            EXPECT_EQ(total, 320);
            for (const auto& r : page) {
                EXPECT_TRUE(seenIds.insert(r.matchId).second) << "Duplicate matchId " << r.matchId;
                allPaged.push_back(r);
            }
        }
        ASSERT_EQ(allPaged.size(), 320u);
        for (size_t i = 1; i < allPaged.size(); ++i) {
            EXPECT_TRUE(allPaged[i - 1].timestampUnix > allPaged[i].timestampUnix ||
                        (allPaged[i - 1].timestampUnix == allPaged[i].timestampUnix &&
                         allPaged[i - 1].matchId > allPaged[i].matchId));
        }
        for (const auto& r : allPaged) {
            ASSERT_TRUE(expectedDeltaByMatchA.count(r.matchId));
            EXPECT_EQ(r.mmrDelta, expectedDeltaByMatchA[r.matchId]) << "matchId=" << r.matchId;
            if (r.gamemode == "1v1") {
                EXPECT_TRUE(r.teammates.empty());
            } else if (r.gamemode == "3v3") {
                EXPECT_EQ(r.teammates.size(), 2u);
            } else {
                EXPECT_EQ(r.teammates.size(), 1u);
            }
        }
    }

    // 3. Individual filters and combined filters
    {
        std::vector<MatchRow> rows;
        int total = 0;

        MatchQuery q;
        q.account = accA;
        q.playlistLabel = "2v2";
        dbManager->QueryMatches(q, rows, total);
        EXPECT_EQ(total, 64);
        for (const auto& r : rows)
            EXPECT_EQ(r.gamemode, "2v2");

        q.playlistLabel = "Extra";
        dbManager->QueryMatches(q, rows, total);
        EXPECT_EQ(total, 64);
        for (const auto& r : rows)
            EXPECT_EQ(r.gamemode, "hoops");

        q.playlistLabel = "Casual";
        dbManager->QueryMatches(q, rows, total);
        EXPECT_EQ(total, 64);
        for (const auto& r : rows)
            EXPECT_FALSE(r.ranked);

        q.playlistLabel = std::nullopt;
        q.ranked = true;
        dbManager->QueryMatches(q, rows, total);
        EXPECT_EQ(total, 256);

        q.ranked = std::nullopt;
        q.win = false;
        dbManager->QueryMatches(q, rows, total);
        EXPECT_EQ(total, 107);
        for (const auto& r : rows)
            EXPECT_FALSE(r.win);

        q.win = std::nullopt;
        q.arena = "Mannfield";
        dbManager->QueryMatches(q, rows, total);
        EXPECT_EQ(total, 80);
        for (const auto& r : rows)
            EXPECT_EQ(r.arena, "Mannfield");

        q.arena.clear();
        q.withPlayer = "Zylo";
        dbManager->QueryMatches(q, rows, total);
        // Zylo is on even i (160 matches), minus 1v1 matches where i % 5 == 2 (32 matches) = 128
        EXPECT_EQ(total, 128);

        // Searching own name in withPlayer must not match solo/other matches
        q.withPlayer = "AlphaUser";
        dbManager->QueryMatches(q, rows, total);
        EXPECT_EQ(total, 0);

        q.withPlayer.clear();
        q.againstPlayer = "GarrettG";
        dbManager->QueryMatches(q, rows, total);
        EXPECT_EQ(total, 80);

        // Combined filter: 2v2 + Loss + with Zylo + date range
        q = {};
        q.account = accA;
        q.playlistLabel = "2v2";
        q.win = false;
        q.withPlayer = "Zylo";
        q.fromUnix = baseUnix + 10 * 600;
        q.toUnix = baseUnix + 120 * 600;
        dbManager->QueryMatches(q, rows, total);
        EXPECT_GT(total, 0);
        for (const auto& r : rows) {
            EXPECT_EQ(r.gamemode, "2v2");
            EXPECT_FALSE(r.win);
            ASSERT_FALSE(r.teammates.empty());
            EXPECT_EQ(r.teammates.front(), "Zylo");
            EXPECT_GE(r.timestampUnix, q.fromUnix);
            EXPECT_LE(r.timestampUnix, q.toUnix);
        }
    }

    // 4. Sort orders: Oldest, BiggestWin, BiggestLoss, ScoreMargin
    {
        std::vector<MatchRow> rows;
        int total = 0;
        MatchQuery q;
        q.account = accA;
        q.limit = 50;

        q.sort = MatchQuery::Sort::Oldest;
        dbManager->QueryMatches(q, rows, total);
        ASSERT_EQ(rows.size(), 50u);
        for (size_t i = 1; i < rows.size(); ++i) {
            EXPECT_TRUE(rows[i - 1].timestampUnix < rows[i].timestampUnix ||
                        (rows[i - 1].timestampUnix == rows[i].timestampUnix &&
                         rows[i - 1].matchId < rows[i].matchId));
        }

        q.sort = MatchQuery::Sort::BiggestWin;
        dbManager->QueryMatches(q, rows, total);
        ASSERT_EQ(rows.size(), 50u);
        ASSERT_TRUE(rows.front().mmrDelta.has_value());
        for (size_t i = 1; i < rows.size(); ++i) {
            ASSERT_TRUE(rows[i].mmrDelta.has_value());
            EXPECT_GE(*rows[i - 1].mmrDelta, *rows[i].mmrDelta);
        }

        q.sort = MatchQuery::Sort::BiggestLoss;
        dbManager->QueryMatches(q, rows, total);
        ASSERT_EQ(rows.size(), 50u);
        ASSERT_TRUE(rows.front().mmrDelta.has_value());
        for (size_t i = 1; i < rows.size(); ++i) {
            ASSERT_TRUE(rows[i].mmrDelta.has_value());
            EXPECT_LE(*rows[i - 1].mmrDelta, *rows[i].mmrDelta);
        }

        q.sort = MatchQuery::Sort::ScoreMargin;
        dbManager->QueryMatches(q, rows, total);
        ASSERT_EQ(rows.size(), 50u);
        for (size_t i = 1; i < rows.size(); ++i) {
            const int marginPrev = rows[i - 1].ourScore - rows[i - 1].theirScore;
            const int marginCur = rows[i].ourScore - rows[i].theirScore;
            EXPECT_GE(marginPrev, marginCur);
        }
    }
}

TEST_F(DatabaseManagerTest, QueryMatchesEscapesWildcardAndInjectionCharactersInNames) {
    const std::string me = "Steam|me";
    auto saveWithNames = [&](const std::string& guid, const std::string& tmName, const std::string& oppName) {
        MatchSaveSnapshot snap;
        snap.arenaName = "DFH Stadium";
        snap.matchGuid = guid;
        snap.playlistId = 11;
        snap.myTeam = 0;
        snap.winnerTeam = 0;
        snap.validResult = true;
        snap.score[0] = 3;
        snap.score[1] = 1;
        snap.myPrimaryId = me;
        snap.roster[me] = PlayerData{.primaryId = me, .name = "NormalMe", .team = 0, .mmr = 1200};
        snap.roster["Steam|tm_" + guid] = PlayerData{.primaryId = "Steam|tm_" + guid, .name = tmName, .team = 0, .mmr = 1200};
        snap.roster["Steam|opp_" + guid] = PlayerData{.primaryId = "Steam|opp_" + guid, .name = oppName, .team = 1, .mmr = 1200};
        dbManager->SaveMatch(snap);
    };

    saveWithNames("inj-1", "100%_legit'--;\\player", "NormalOpp");
    saveWithNames("inj-2", "100Xalegitplayer", " Bob'; DROP TABLE Matches; -- ");
    saveWithNames("inj-3", " PlainTeammate ", " slash\\under_pct%quote'dash-- ");

    std::vector<MatchRow> rows;
    int total = 0;

    // % and _ must match literal characters, not wildcards
    MatchQuery q;
    q.account = me;
    q.nameSearch = "100%_legit";
    dbManager->QueryMatches(q, rows, total);
    ASSERT_EQ(total, 1);
    EXPECT_EQ(rows[0].matchGuid, "inj-1");

    // Backslash and SQL comment sequence in withPlayer
    q = {};
    q.account = me;
    q.withPlayer = "'--;\\";
    dbManager->QueryMatches(q, rows, total);
    ASSERT_EQ(total, 1);
    EXPECT_EQ(rows[0].matchGuid, "inj-1");

    // Injection string in againstPlayer
    q = {};
    q.account = me;
    q.againstPlayer = "DROP TABLE Matches; --";
    dbManager->QueryMatches(q, rows, total);
    ASSERT_EQ(total, 1);
    EXPECT_EQ(rows[0].matchGuid, "inj-2");

    // Literal backslash + underscore + percent in againstPlayer
    q = {};
    q.account = me;
    q.againstPlayer = "slash\\under_pct%";
    dbManager->QueryMatches(q, rows, total);
    ASSERT_EQ(total, 1);
    EXPECT_EQ(rows[0].matchGuid, "inj-3");
}

TEST_F(DatabaseManagerTest, GetMatchDetailReturnsFullScoreboardForV2AndReducedForV1WithEncounterRecords) {
    const std::string me = "Steam|me";
    const std::string mate = "Epic|zylo";
    const std::string opp1 = "PS4|rival1";
    const std::string opp2 = "XboxOne|rival2";

    // Match 1 (v2): previous 2v2 match with mate and opp1
    {
        MatchSaveSnapshot snap;
        snap.arenaName = "DFH Stadium";
        snap.matchGuid = "detail-m1";
        snap.playlistId = 11;
        snap.myTeam = 0;
        snap.winnerTeam = 0;
        snap.validResult = true;
        snap.score[0] = 2;
        snap.score[1] = 1;
        snap.endedAtUnixMs = 1'700'010'000'000LL;
        snap.myPrimaryId = me;
        snap.roster[me] = PlayerData{.primaryId = me, .name = "MePlayer", .team = 0, .mmr = 1200, .goals = 1};
        snap.roster[mate] = PlayerData{.primaryId = mate, .name = "Zylo", .team = 0, .mmr = 1190, .goals = 1};
        snap.roster[opp1] = PlayerData{.primaryId = opp1, .name = "RivalOne", .team = 1, .mmr = 1210, .goals = 1};
        snap.roster["Switch|other"] = PlayerData{.primaryId = "Switch|other", .name = "OtherOpp", .team = 1, .mmr = 1180};
        dbManager->SaveMatch(snap);
    }

    // Match 2 (v2): target 2v2 match with full stats, duration, and overtime
    {
        MatchSaveSnapshot snap;
        snap.arenaName = "Mannfield";
        snap.matchGuid = "detail-m2";
        snap.playlistId = 11;
        snap.myTeam = 0;
        snap.winnerTeam = 0;
        snap.validResult = true;
        snap.score[0] = 4;
        snap.score[1] = 3;
        snap.endedAtUnixMs = 1'700'010'600'000LL;
        snap.durationSeconds = 342.0f;
        snap.overtimeSeconds = 42.0f;
        snap.myPrimaryId = me;
        snap.roster[me] = PlayerData{
            .primaryId = me, .name = "MePlayer", .team = 0, .mmr = 1209, .goals = 2, .saves = 3, .shots = 5, .demos = 1, .assists = 1};
        snap.roster[mate] = PlayerData{
            .primaryId = mate, .name = "Zylo", .team = 0, .mmr = 1199, .goals = 2, .saves = 1, .shots = 4, .demos = 0, .assists = 2};
        snap.roster[opp1] = PlayerData{
            .primaryId = opp1, .name = "RivalOne", .team = 1, .mmr = 1201, .goals = 2, .saves = 2, .shots = 6, .demos = 2, .assists = 0};
        snap.roster[opp2] = PlayerData{
            .primaryId = opp2, .name = "RivalTwo", .team = 1, .mmr = 1205, .goals = 1, .saves = 0, .shots = 3, .demos = 0, .assists = 1};
        dbManager->SaveMatch(snap);
    }

    // Match 3 (v1): legacy match with no MatchPlayerStats or MatchLocalStats rows
    {
        MatchSaveSnapshot snap;
        snap.arenaName = "Champions Field";
        snap.matchGuid = "detail-m3-v1";
        snap.playlistId = 11;
        snap.myTeam = 0;
        snap.winnerTeam = 1;
        snap.validResult = true;
        snap.score[0] = 1;
        snap.score[1] = 2;
        snap.endedAtUnixMs = 1'700'011'200'000LL;
        snap.myPrimaryId = me;
        snap.roster[me] = PlayerData{.primaryId = me, .name = "MePlayer", .team = 0, .mmr = 1198};
        snap.roster[mate] = PlayerData{.primaryId = mate, .name = "Zylo", .team = 0, .mmr = 1190};
        snap.roster[opp1] = PlayerData{.primaryId = opp1, .name = "RivalOne", .team = 1, .mmr = 1210};
        snap.roster[opp2] = PlayerData{.primaryId = opp2, .name = "RivalTwo", .team = 1, .mmr = 1215};
        dbManager->SaveMatch(snap);
        sqlite3_exec(dbManager->GetRawDb(),
                     "DELETE FROM MatchPlayerStats WHERE match_id = 3; DELETE FROM MatchLocalStats WHERE match_id = 3;",
                     nullptr, nullptr, nullptr);
    }

    // Verify Match 2 (v2) detail
    MatchDetail d2;
    ASSERT_TRUE(dbManager->GetMatchDetail(2, d2, me));
    EXPECT_TRUE(d2.found);
    EXPECT_EQ(d2.arena, "Mannfield");
    EXPECT_EQ(d2.playlist, "Doubles");
    EXPECT_TRUE(d2.ranked);
    EXPECT_TRUE(d2.win);
    EXPECT_EQ(d2.ourScore, 4);
    EXPECT_EQ(d2.theirScore, 3);
    EXPECT_EQ(d2.mmrBefore, std::optional<int>(1200));
    EXPECT_EQ(d2.mmrAfter, std::optional<int>(1209));
    EXPECT_EQ(d2.mmrDelta, std::optional<int>(9));
    EXPECT_TRUE(d2.hasPlayerStats);
    EXPECT_TRUE(d2.hasLocalStats);
    ASSERT_TRUE(d2.durationSeconds.has_value());
    EXPECT_FLOAT_EQ(*d2.durationSeconds, 342.0f);
    ASSERT_TRUE(d2.overtimeSeconds.has_value());
    EXPECT_FLOAT_EQ(*d2.overtimeSeconds, 42.0f);

    ASSERT_EQ(d2.ourTeam.size(), 2u);
    ASSERT_EQ(d2.theirTeam.size(), 2u);
    EXPECT_EQ(d2.ourTeam[0].name, "MePlayer");
    EXPECT_EQ(d2.ourTeam[0].platform, "Steam");
    EXPECT_TRUE(d2.ourTeam[0].isMe);
    EXPECT_EQ(d2.ourTeam[0].goals, std::optional<int>(2));
    EXPECT_EQ(d2.ourTeam[0].assists, std::optional<int>(1));
    EXPECT_EQ(d2.ourTeam[0].saves, std::optional<int>(3));
    EXPECT_EQ(d2.ourTeam[0].shots, std::optional<int>(5));
    EXPECT_EQ(d2.ourTeam[0].demos, std::optional<int>(1));
    EXPECT_NE(d2.ourTeam[0].tier, "Unranked");

    EXPECT_EQ(d2.ourTeam[1].name, "Zylo");
    EXPECT_EQ(d2.ourTeam[1].platform, "Epic");
    // Other matches with `me`: Zylo was a teammate in a win (m1) and a loss (m3).
    ASSERT_TRUE(d2.ourTeam[1].encounter.has_value());
    EXPECT_EQ(d2.ourTeam[1].encounter->winsWith, 1);
    EXPECT_EQ(d2.ourTeam[1].encounter->lossesWith, 1);
    EXPECT_EQ(d2.ourTeam[1].encounter->GamesAgainst(), 0);

    EXPECT_EQ(d2.theirTeam[0].name, "RivalOne");
    EXPECT_EQ(d2.theirTeam[0].platform, "PlayStation");
    ASSERT_TRUE(d2.theirTeam[0].encounter.has_value());
    EXPECT_EQ(d2.theirTeam[0].encounter->winsAgainst, 1);
    EXPECT_EQ(d2.theirTeam[0].encounter->lossesAgainst, 1);
    EXPECT_EQ(d2.theirTeam[0].encounter->GamesWith(), 0);

    EXPECT_EQ(d2.theirTeam[1].name, "RivalTwo");
    EXPECT_EQ(d2.theirTeam[1].platform, "Xbox");
    // RivalTwo's only other match with `me` is the m3 loss.
    ASSERT_TRUE(d2.theirTeam[1].encounter.has_value());
    EXPECT_EQ(d2.theirTeam[1].encounter->winsAgainst, 0);
    EXPECT_EQ(d2.theirTeam[1].encounter->lossesAgainst, 1);
    EXPECT_FALSE(d2.ourTeam[0].encounter.has_value());

    // Verify Match 3 (v1) detail
    MatchDetail d3;
    ASSERT_TRUE(dbManager->GetMatchDetail(3, d3, ""));
    EXPECT_TRUE(d3.found);
    EXPECT_FALSE(d3.hasPlayerStats);
    EXPECT_FALSE(d3.hasLocalStats);
    EXPECT_FALSE(d3.durationSeconds.has_value());
    EXPECT_FALSE(d3.overtimeSeconds.has_value());
    EXPECT_EQ(d3.mmrBefore, std::optional<int>(1209));
    EXPECT_EQ(d3.mmrAfter, std::optional<int>(1198));
    EXPECT_EQ(d3.mmrDelta, std::optional<int>(-11));
    ASSERT_EQ(d3.ourTeam.size(), 2u);
    EXPECT_FALSE(d3.ourTeam[0].hasStats);
    EXPECT_FALSE(d3.ourTeam[0].goals.has_value());
    EXPECT_FALSE(d3.ourTeam[0].saves.has_value());
}

TEST_F(DatabaseManagerTest, MigrationV3ToV4CreatesReplayUploadsTable) {
    const std::string path = (tempDir.path / "test_mig_v3_to_v4.db").string();
    const std::string backupPath = path + ".bak-v3";
    RemoveTestDbFiles(path);
    std::filesystem::remove(backupPath);

    sqlite3* raw = nullptr;
    ASSERT_EQ(sqlite3_open(path.c_str(), &raw), SQLITE_OK);
    ASSERT_EQ(sqlite3_exec(raw, R"(
        CREATE TABLE Matches (
            id INTEGER PRIMARY KEY AUTOINCREMENT,
            timestamp DATETIME DEFAULT CURRENT_TIMESTAMP,
            arena TEXT,
            our_score INTEGER,
            their_score INTEGER,
            win BOOLEAN,
            match_guid TEXT,
            playlist_id INTEGER,
            gamemode TEXT,
            player_count INTEGER,
            result_pending BOOLEAN DEFAULT 0,
            session_id INTEGER
        );
        CREATE TABLE MatchPlayers (
            id INTEGER PRIMARY KEY AUTOINCREMENT,
            match_id INTEGER,
            primary_id TEXT,
            name TEXT,
            team INTEGER,
            mmr INTEGER,
            mmr_estimated BOOLEAN DEFAULT 0,
            is_opponent BOOLEAN DEFAULT 0
        );
        CREATE TABLE Settings (key TEXT PRIMARY KEY, value TEXT);
        CREATE TABLE MatchPlayerStats (
            match_id INTEGER NOT NULL REFERENCES Matches(id) ON DELETE CASCADE,
            primary_id TEXT NOT NULL,
            score INTEGER, goals INTEGER, assists INTEGER, saves INTEGER, shots INTEGER, demos INTEGER,
            touches INTEGER, car_touches INTEGER, max_goal_speed REAL, fastest_goal_time REAL,
            PRIMARY KEY (match_id, primary_id)
        );
        CREATE TABLE MatchLocalStats (
            match_id INTEGER PRIMARY KEY REFERENCES Matches(id) ON DELETE CASCADE,
            boost_collected INTEGER, demoed INTEGER, crossbars INTEGER, hardest_crossbar REAL,
            max_ball_speed REAL, own_goals INTEGER, duration_seconds REAL, overtime_seconds REAL,
            stats_version INTEGER NOT NULL DEFAULT 1
        );
        CREATE TABLE Sessions (
            id INTEGER PRIMARY KEY AUTOINCREMENT,
            account TEXT NOT NULL,
            started_at INTEGER,
            ended_at INTEGER,
            wins INTEGER,
            losses INTEGER,
            mmr_change_json TEXT,
            totals_json TEXT,
            source TEXT NOT NULL DEFAULT 'live'
        );
        PRAGMA user_version = 3;
        INSERT INTO Matches (timestamp, arena, our_score, their_score, win, match_guid, playlist_id, gamemode, player_count, result_pending)
        VALUES ('2026-01-10 18:00:00', 'DFH Stadium', 3, 1, 1, 'v3-m1', 11, '2v2', 0, 0);
        INSERT INTO MatchPlayers (match_id, primary_id, name, team, mmr, mmr_estimated, is_opponent)
        VALUES (1, 'Steam|v3user', 'Hero', 0, 1100, 0, 0);
    )",
                           nullptr, nullptr, nullptr),
              SQLITE_OK);
    sqlite3_close(raw);

    {
        auto db = std::make_shared<DatabaseManager>();
        ASSERT_TRUE(db->Initialize(path));
        EXPECT_EQ(db->GetSchemaVersion(), database::repository::Migrations::LatestVersion());
        EXPECT_TRUE(std::filesystem::exists(backupPath));
        EXPECT_EQ(QueryIntScalar(db->GetRawDb(), "SELECT COUNT(*) FROM sqlite_master WHERE type='table' AND name='ReplayUploads';"), 1);
        EXPECT_EQ(QueryIntScalar(db->GetRawDb(), "SELECT COUNT(*) FROM sqlite_master WHERE type='index' AND name='idx_replay_uploads_match_guid';"), 1);
        EXPECT_EQ(QueryIntScalar(db->GetRawDb(), "SELECT COUNT(*) FROM sqlite_master WHERE type='index' AND name='idx_replay_uploads_state';"), 1);

        EXPECT_EQ(QueryIntScalar(db->GetRawDb(), "SELECT COUNT(*) FROM Matches WHERE match_guid = 'v3-m1';"), 1);
        EXPECT_EQ(QueryIntScalar(db->GetRawDb(), "SELECT COUNT(*) FROM MatchPlayers WHERE primary_id = 'Steam|v3user';"), 1);
    }

    RemoveTestDbFiles(path);
    std::filesystem::remove(backupPath);
}

TEST_F(DatabaseManagerTest, MigrationFromV16PausesUnknownReplayDestinationsAndPreservesLifetimeAttempts) {
    auto db = database::sqlite::Connection::OpenInMemory();
    std::string error;
    ASSERT_TRUE(database::repository::Migrations::Migrate(db, 0, error)) << error;
    db.Execute(R"(
        DROP TABLE ReplayUploadCooldowns;
        ALTER TABLE ReplayUploads DROP COLUMN destination_fingerprint;
        ALTER TABLE ReplayUploads DROP COLUMN visibility;
        ALTER TABLE ReplayUploads DROP COLUMN keep_private;
        ALTER TABLE ReplayUploads DROP COLUMN lifetime_attempts;
        ALTER TABLE ProCoachingReports DROP COLUMN goal_shown_at;
        INSERT INTO ReplayUploads(file_path, file_name, state, attempts, created_at, updated_at)
        VALUES ('a', 'a', 'pending', 1, 1, 1), ('b', 'b', 'uploading', 3, 1, 1), ('c', 'c', 'failed', 5, 1, 1),
               ('d', 'd', 'done', 1, 1, 1), ('e', 'e', 'skipped', 0, 1, 1);
        PRAGMA user_version = 16;
    )");
    ASSERT_TRUE(database::repository::Migrations::Migrate(db, db.UserVersion(), error)) << error;
    EXPECT_EQ(QueryIntScalar(db.Handle(), "SELECT COUNT(*) FROM ReplayUploads WHERE state = 'review' AND destination_fingerprint = '';"), 3);
    EXPECT_EQ(QueryIntScalar(db.Handle(), "SELECT COUNT(*) FROM ReplayUploads WHERE state IN ('done', 'skipped');"), 2);
    EXPECT_EQ(QueryIntScalar(db.Handle(), "SELECT lifetime_attempts FROM ReplayUploads WHERE file_path = 'c';"), 5);
    EXPECT_TRUE(db.TableHasColumn("ProCoachingReports", "goal_shown_at"));
}

TEST_F(DatabaseManagerTest, RecoverStuckUploadingReplaysRestoresPending) {
    ASSERT_TRUE(dbManager->RecordDiscoveredReplay("path/to/demo1.replay", "demo1.replay", "guid-1", "pending", "", std::string(64, 'a'), "private"));
    ASSERT_TRUE(dbManager->RecordDiscoveredReplay("path/to/demo2.replay", "demo2.replay", "guid-2", "pending", "", std::string(64, 'a'), "private"));

    auto rec1 = dbManager->GetReplayUploadByPath("path/to/demo1.replay");
    ASSERT_TRUE(rec1.has_value());
    EXPECT_TRUE(dbManager->SetReplayUploading(*rec1));

    auto rec1After = dbManager->GetReplayUploadByPath("path/to/demo1.replay");
    ASSERT_TRUE(rec1After.has_value());
    EXPECT_EQ(rec1After->state, "uploading");

    EXPECT_TRUE(dbManager->RecoverStuckUploadingReplays());

    auto rec1Recovered = dbManager->GetReplayUploadByPath("path/to/demo1.replay");
    ASSERT_TRUE(rec1Recovered.has_value());
    EXPECT_EQ(rec1Recovered->state, "pending");
}

TEST_F(DatabaseManagerTest, MatchDetailAndQueryMatchesReturnBallchasingInfoWhenJoinedByGuid) {
    const std::string pid = "Steam|bc_user";
    const std::string guid = "bc-guid-123";

    MatchSaveSnapshot snap;
    snap.arenaName = "Champions Field";
    snap.matchGuid = guid;
    snap.playlistId = 11;
    snap.myTeam = 0;
    snap.winnerTeam = 0;
    snap.validResult = true;
    snap.score[0] = 4;
    snap.score[1] = 2;
    snap.endedAtUnixMs = 1'700'020'000'000LL;
    snap.myPrimaryId = pid;
    snap.roster[pid] = PlayerData{.primaryId = pid, .name = "Hero", .team = 0, .mmr = 1100};
    dbManager->SaveMatch(snap);

    ASSERT_TRUE(dbManager->RecordDiscoveredReplay("C:\\Demos\\bc123.replay", "bc123.replay", "BC-GUID-123", "pending", "", std::string(64, 'a'), "private"));
    auto rec = dbManager->GetReplayUploadByPath("C:\\Demos\\bc123.replay");
    ASSERT_TRUE(rec.has_value());
    EXPECT_TRUE(dbManager->UpdateReplayUploadState(rec->id, "done", 1, 0, 201, "", "bc-upload-id-999", "https://ballchasing.com/replay/bc-upload-id-999"));

    MatchDetail detail;
    EXPECT_TRUE(dbManager->GetMatchDetailByGuid(guid, detail, pid));
    EXPECT_TRUE(detail.found);
    EXPECT_EQ(detail.ballchasingId, "bc-upload-id-999");
    EXPECT_EQ(detail.ballchasingUrl, "https://ballchasing.com/replay/bc-upload-id-999");

    MatchQuery query;
    query.account = pid;
    std::vector<MatchRow> rows;
    int total = 0;
    dbManager->QueryMatches(query, rows, total);
    ASSERT_EQ(rows.size(), 1u);
    EXPECT_TRUE(rows[0].hasBallchasing);
    EXPECT_EQ(rows[0].ballchasingUrl, "https://ballchasing.com/replay/bc-upload-id-999");
}

TEST_F(DatabaseManagerTest, MatchAnalyticsRoundTripSaveAndDetail) {
    const std::string pid = "Steam|analytics_user";
    const std::string guid = "analytics-guid-roundtrip";

    MatchSaveSnapshot snap;
    snap.arenaName = "Champions Field";
    snap.matchGuid = guid;
    snap.playlistId = 11;
    snap.myTeam = 0;
    snap.winnerTeam = 0;
    snap.validResult = true;
    snap.score[0] = 3;
    snap.score[1] = 1;
    snap.endedAtUnixMs = 1'700'000'000'000LL;
    snap.myPrimaryId = pid;
    snap.roster[pid] = PlayerData{.primaryId = pid, .name = "Hero", .team = 0, .mmr = 1100};

    snap.localStats.boostPickedUpSelf = 42;
    snap.localStats.demoedSelf = 2;
    snap.localStats.crossbarsSelf = 1;
    snap.localStats.maxImpactForceSelf = 85.0f;
    snap.localStats.maxBallSpeedSelf = 110.5f;
    snap.localStats.ownGoalsSelf = 0;
    snap.durationSeconds = 300.0f;
    snap.overtimeSeconds = 0.0f;

    MatchAnalytics ma;
    ma.playSeconds = 295.5f;
    ma.possessionSeconds = {130.0f, 165.5f};
    ma.ballSpeedIntegral = 4200.0f;
    ma.maxBallSpeed = 128.4f;
    ma.pauses = 1;
    ma.pausedSeconds = 3.5f;
    ma.endedInOvertime = false;

    PlayerAnalytics pa;
    pa.primaryId = pid;
    pa.team = 0;
    pa.hits = 15;
    pa.demosInflicted = 2;
    ma.players.push_back(pa);

    GoalRecord gr;
    gr.scorerId = pid;
    gr.team = 0;
    gr.playSeconds = 110.0f;
    gr.goalSpeed = 95.0f;
    ma.goals.push_back(gr);

    snap.analytics = ma;

    dbManager->SaveMatch(snap);

    int matchId = QueryIntScalar(dbManager->GetRawDb(), ("SELECT id FROM Matches WHERE match_guid = '" + guid + "';").c_str());
    ASSERT_GT(matchId, 0);

    MatchDetail detail;
    EXPECT_TRUE(dbManager->GetMatchDetail(matchId, detail, pid));
    EXPECT_TRUE(detail.found);

    ASSERT_TRUE(detail.localStats.has_value());
    EXPECT_EQ(detail.localStats->boostCollected, 42);
    EXPECT_EQ(detail.localStats->demoed, 2);
    EXPECT_EQ(detail.localStats->crossbars, 1);
    ASSERT_TRUE(detail.localStats->maxBallSpeed.has_value());
    EXPECT_FLOAT_EQ(*detail.localStats->maxBallSpeed, 110.5f);

    ASSERT_TRUE(detail.analytics.has_value());
    EXPECT_FLOAT_EQ(detail.analytics->playSeconds, 295.5f);
    EXPECT_FLOAT_EQ(detail.analytics->maxBallSpeed, 128.4f);
    EXPECT_EQ(detail.analytics->pauses, 1);
    ASSERT_EQ(detail.analytics->players.size(), 1u);
    EXPECT_EQ(detail.analytics->players[0].primaryId, pid);
    EXPECT_EQ(detail.analytics->players[0].hits, 15);
    ASSERT_EQ(detail.analytics->goals.size(), 1u);
    EXPECT_EQ(detail.analytics->goals[0].scorerId, pid);
}

TEST_F(DatabaseManagerTest, ReplayBoostReplacesEstimatedPadsInSavedMatch) {
    const std::string pid = "Epic|replay_user|0";
    MatchSaveSnapshot snap;
    snap.arenaName = "Mannfield";
    snap.matchGuid = "ABCDEF0123456789ABCDEF0123456789";
    snap.playlistId = 11;
    snap.myTeam = 0;
    snap.winnerTeam = 0;
    snap.validResult = true;
    snap.myPrimaryId = pid;
    snap.roster[pid] = PlayerData{.primaryId = pid, .name = "Hero", .team = 0, .mmr = 1000};
    MatchAnalytics ma;
    ma.playSeconds = 300.0f;
    PlayerAnalytics pa;
    pa.primaryId = pid;
    pa.name = "Hero";
    pa.team = 0;
    pa.car.emplace();
    pa.car->sampledSeconds = 290.0f;
    pa.car->bigPads = 12;
    pa.car->smallPads = 30;
    ma.players.push_back(pa);
    snap.analytics = ma;
    dbManager->SaveMatch(snap);

    ReplayBoostReport report{.matchGuid = "abcdef0123456789abcdef0123456789",
                             .pads = {{-3072.0f, -4096.0f, true}, {0.0f, 1024.0f, false}},
                             .players = {{.name = "Hero", .team = 0, .platform = "Epic", .accountId = "replay_user", .bigPads = 7, .smallPads = 25, .stolenBigPads = 2, .stolenSmallPads = 9, .padsTaken = {7, 25}}}};
    EXPECT_TRUE(dbManager->HasMatchAnalytics(report.matchGuid));
    EXPECT_FALSE(dbManager->HasMatchAnalytics("unknown"));
    EXPECT_EQ(dbManager->ApplyReplayBoost(report), 1);
    EXPECT_EQ(dbManager->ApplyReplayBoost({.matchGuid = "unknown", .players = report.players}), 0);

    const int matchId = QueryIntScalar(dbManager->GetRawDb(), "SELECT id FROM Matches WHERE match_guid = 'ABCDEF0123456789ABCDEF0123456789';");
    MatchDetail detail;
    ASSERT_TRUE(dbManager->GetMatchDetail(matchId, detail, pid));
    ASSERT_TRUE(detail.analytics && detail.analytics->players.size() == 1u && detail.analytics->players[0].car);
    const auto& car = *detail.analytics->players[0].car;
    EXPECT_TRUE(car.padsFromPickupEvents);
    EXPECT_EQ(car.bigPads, 7);
    EXPECT_EQ(car.smallPads, 25);
    EXPECT_EQ(car.stolenBigPads, 2);
    EXPECT_EQ(car.stolenSmallPads, 9);
    EXPECT_FLOAT_EQ(car.sampledSeconds, 290.0f);
    ASSERT_EQ(detail.analytics->boostPads.size(), 2u);
    EXPECT_EQ(detail.analytics->players[0].padsTaken, (std::vector<int>{7, 25}));
}

TEST_F(DatabaseManagerTest, ReplayAnalysisQueueListsNewestFirstUntilMarked) {
    ASSERT_TRUE(dbManager->RecordDiscoveredReplay("C:/r/old.replay", "old.replay", "", "skipped", "Existing file at startup"));
    ASSERT_TRUE(dbManager->RecordDiscoveredReplay("C:/r/new.replay", "new.replay"));
    auto queue = dbManager->ListReplaysNeedingAnalysis(1, 10);
    ASSERT_EQ(queue.size(), 2u);
    EXPECT_EQ(queue[0].filePath, "C:/r/new.replay");
    EXPECT_TRUE(dbManager->MarkReplayAnalyzed(queue[0].id, 1, "header-guid"));
    const auto linked = dbManager->GetReplayUploadByPath(queue[0].filePath);
    ASSERT_TRUE(linked);
    EXPECT_EQ(linked->matchGuid, "header-guid");
    queue = dbManager->ListReplaysNeedingAnalysis(1, 10);
    ASSERT_EQ(queue.size(), 1u);
    EXPECT_EQ(queue[0].filePath, "C:/r/old.replay");
    const auto backfill = dbManager->ListReplaysNeedingAnalysis(2, 10);
    ASSERT_EQ(backfill.size(), 2u) << "a newer analysis version revisits analyzed replays";
    EXPECT_EQ(backfill[0].version, 1);
    EXPECT_EQ(backfill[1].version, 0);
}

TEST_F(DatabaseManagerTest, VoidedPendingMatchRemovesAnalytics) {
    const std::string pid = "Steam|void_user";
    const std::string guid = "pending-guid-void-analytics";

    MatchSaveSnapshot snap;
    snap.arenaName = "Mannfield";
    snap.matchGuid = guid;
    snap.playlistId = 11;
    snap.myTeam = 0;
    snap.winnerTeam = 0;
    snap.validResult = true;
    snap.resultPending = true;
    snap.myPrimaryId = pid;
    snap.roster[pid] = PlayerData{.primaryId = pid, .name = "Player", .team = 0, .mmr = 1000};

    MatchAnalytics ma;
    ma.playSeconds = 120.0f;
    snap.analytics = ma;

    dbManager->SaveMatch(snap);

    int matchId = QueryIntScalar(dbManager->GetRawDb(), ("SELECT id FROM Matches WHERE match_guid = '" + guid + "';").c_str());
    ASSERT_GT(matchId, 0);
    EXPECT_EQ(QueryIntScalar(dbManager->GetRawDb(), ("SELECT COUNT(*) FROM MatchAnalytics WHERE match_id = " + std::to_string(matchId) + ";").c_str()), 1);

    // Resolve as voided (validResult = false)
    MatchSaveSnapshot snapVoid = snap;
    snapVoid.validResult = false;
    snapVoid.resultPending = false;
    snapVoid.voidReason = "forfeit_early";
    dbManager->SaveMatch(snapVoid);

    EXPECT_EQ(QueryIntScalar(dbManager->GetRawDb(), ("SELECT COUNT(*) FROM Matches WHERE id = " + std::to_string(matchId) + ";").c_str()), 0);
    EXPECT_EQ(QueryIntScalar(dbManager->GetRawDb(), ("SELECT COUNT(*) FROM MatchAnalytics WHERE match_id = " + std::to_string(matchId) + ";").c_str()), 0);
}

TEST_F(DatabaseManagerTest, GetAnalyticsMatchesNewestFirstAndNullopt) {
    const std::string pid = "Steam|analytics_series_user";

    // First match: saved without analytics, earlier timestamp
    MatchSaveSnapshot snap1;
    snap1.arenaName = "DFH Stadium";
    snap1.matchGuid = "guid-analytics-1";
    snap1.playlistId = 11;
    snap1.gamemode = "2v2";
    snap1.myTeam = 0;
    snap1.winnerTeam = 0;
    snap1.validResult = true;
    snap1.score[0] = 2;
    snap1.score[1] = 0;
    snap1.endedAtUnixMs = 1'700'000'000'000LL;
    snap1.myPrimaryId = pid;
    PlayerData p1;
    p1.primaryId = pid;
    p1.name = "Player";
    p1.team = 0;
    p1.mmr = 1000;
    p1.score = 300;
    p1.goals = 2;
    snap1.roster[pid] = p1;
    dbManager->SaveMatch(snap1);

    int m1Id = QueryIntScalar(dbManager->GetRawDb(), "SELECT id FROM Matches WHERE match_guid = 'guid-analytics-1';");
    ASSERT_EQ(sqlite3_exec(dbManager->GetRawDb(), ("UPDATE Matches SET timestamp = '2026-01-01 12:00:00' WHERE id = " + std::to_string(m1Id) + ";").c_str(), nullptr, nullptr, nullptr), SQLITE_OK);

    // Second match: saved with analytics, later timestamp
    MatchSaveSnapshot snap2;
    snap2.arenaName = "Utopia Coliseum";
    snap2.matchGuid = "guid-analytics-2";
    snap2.playlistId = 11;
    snap2.gamemode = "2v2";
    snap2.myTeam = 0;
    snap2.winnerTeam = 1;
    snap2.validResult = true;
    snap2.score[0] = 1;
    snap2.score[1] = 3;
    snap2.endedAtUnixMs = 1'700'001'000'000LL;
    snap2.myPrimaryId = pid;
    PlayerData p2;
    p2.primaryId = pid;
    p2.name = "Player";
    p2.team = 0;
    p2.mmr = 990;
    p2.score = 250;
    p2.goals = 1;
    snap2.roster[pid] = p2;
    snap2.localStats.boostPickedUpSelf = 35;
    snap2.durationSeconds = 300.0f;

    MatchAnalytics ma;
    ma.playSeconds = 300.0f;
    ma.maxBallSpeed = 115.0f;
    snap2.analytics = ma;
    dbManager->SaveMatch(snap2);

    int m2Id = QueryIntScalar(dbManager->GetRawDb(), "SELECT id FROM Matches WHERE match_guid = 'guid-analytics-2';");
    ASSERT_EQ(sqlite3_exec(dbManager->GetRawDb(), ("UPDATE Matches SET timestamp = '2026-01-02 12:00:00' WHERE id = " + std::to_string(m2Id) + ";").c_str(), nullptr, nullptr, nullptr), SQLITE_OK);

    const auto insights = LoadInsights(pid);
    ASSERT_TRUE(insights);
    const auto& rows = insights->analyticsMatches;
    ASSERT_EQ(rows.size(), 2u);

    // Newest first: match 2 should be first
    EXPECT_EQ(rows[0].matchId, m2Id);
    EXPECT_TRUE(rows[0].analytics.has_value());
    EXPECT_FLOAT_EQ(rows[0].analytics->maxBallSpeed, 115.0f);
    ASSERT_TRUE(rows[0].localStats.has_value());
    EXPECT_EQ(rows[0].localStats->boostCollected, 35);
    EXPECT_EQ(rows[0].playlist, "Doubles");
    EXPECT_TRUE(rows[0].ranked);
    EXPECT_FALSE(rows[0].win);

    // Match 1 should be second, analytics nullopt
    EXPECT_EQ(rows[1].matchId, m1Id);
    EXPECT_FALSE(rows[1].analytics.has_value());
    EXPECT_TRUE(rows[1].win);
    EXPECT_EQ(rows[1].goals.value_or(0), 2);
}

TEST_F(DatabaseManagerTest, MatchRowMvpAndOvertime) {
    const std::string pid = "Steam|mvp_user";
    const std::string opponentId = "Steam|opp_user";
    const std::string teammateId = "Steam|tm_user";

    // Match 1: Player won, highest score in lobby (400 vs 200 and 150), overtime_seconds > 0
    MatchSaveSnapshot snap1;
    snap1.arenaName = "DFH Stadium";
    snap1.matchGuid = "guid-mvp-ot";
    snap1.playlistId = 11;
    snap1.gamemode = "2v2";
    snap1.myTeam = 0;
    snap1.winnerTeam = 0;
    snap1.validResult = true;
    snap1.score[0] = 3;
    snap1.score[1] = 2;
    snap1.endedAtUnixMs = 1'700'000'000'000LL;
    snap1.myPrimaryId = pid;
    PlayerData p1a;
    p1a.primaryId = pid;
    p1a.name = "Player";
    p1a.team = 0;
    p1a.mmr = 1000;
    p1a.score = 400;
    p1a.goals = 2;
    snap1.roster[pid] = p1a;
    PlayerData p1b;
    p1b.primaryId = teammateId;
    p1b.name = "Teammate";
    p1b.team = 0;
    p1b.mmr = 1000;
    p1b.score = 200;
    p1b.goals = 1;
    snap1.roster[teammateId] = p1b;
    PlayerData p1c;
    p1c.primaryId = opponentId;
    p1c.name = "Opponent";
    p1c.team = 1;
    p1c.mmr = 1000;
    p1c.score = 150;
    p1c.goals = 2;
    snap1.roster[opponentId] = p1c;
    snap1.durationSeconds = 345.0f;
    snap1.overtimeSeconds = 45.0f;

    MatchAnalytics ma1;
    ma1.playSeconds = 345.0f;
    ma1.endedInOvertime = true;
    snap1.analytics = ma1;
    dbManager->SaveMatch(snap1);

    // Match 2: Player lost, lower score than opponent
    MatchSaveSnapshot snap2;
    snap2.arenaName = "Mannfield";
    snap2.matchGuid = "guid-no-mvp";
    snap2.playlistId = 11;
    snap2.gamemode = "2v2";
    snap2.myTeam = 0;
    snap2.winnerTeam = 1;
    snap2.validResult = true;
    snap2.score[0] = 1;
    snap2.score[1] = 4;
    snap2.endedAtUnixMs = 1'700'001'000'000LL;
    snap2.myPrimaryId = pid;
    PlayerData p2a;
    p2a.primaryId = pid;
    p2a.name = "Player";
    p2a.team = 0;
    p2a.mmr = 990;
    p2a.score = 150;
    p2a.goals = 1;
    snap2.roster[pid] = p2a;
    PlayerData p2b;
    p2b.primaryId = opponentId;
    p2b.name = "Opponent";
    p2b.team = 1;
    p2b.mmr = 1010;
    p2b.score = 500;
    p2b.goals = 3;
    snap2.roster[opponentId] = p2b;
    snap2.durationSeconds = 300.0f;
    snap2.overtimeSeconds = 0.0f;
    dbManager->SaveMatch(snap2);

    MatchQuery query;
    query.account = pid;
    std::vector<MatchRow> rows;
    int total = 0;
    dbManager->QueryMatches(query, rows, total);
    ASSERT_EQ(rows.size(), 2u);

    auto it1 = std::find_if(rows.begin(), rows.end(), [](const MatchRow& r) { return r.matchGuid == "guid-mvp-ot"; });
    ASSERT_NE(it1, rows.end());
    EXPECT_TRUE(it1->mvp);
    EXPECT_TRUE(it1->overtime);
    EXPECT_EQ(it1->myScore.value_or(0), 400);
    EXPECT_EQ(it1->myGoals.value_or(0), 2);

    auto it2 = std::find_if(rows.begin(), rows.end(), [](const MatchRow& r) { return r.matchGuid == "guid-no-mvp"; });
    ASSERT_NE(it2, rows.end());
    EXPECT_FALSE(it2->mvp);
    EXPECT_FALSE(it2->overtime);
}

TEST_F(DatabaseManagerTest, FutureSchemaIsRefusedBeforeAnyDatabaseChanges) {
    using database::sqlite::Connection;
    const auto path = (tempDir.path / "future.db").string();
    {
        auto source = Connection::Open(path);
        source.Execute(R"(
            CREATE TABLE Matches (id INTEGER PRIMARY KEY);
            CREATE TABLE MatchPlayers (id INTEGER PRIMARY KEY, match_id INTEGER REFERENCES Matches(id));
            CREATE TABLE Settings (key TEXT PRIMARY KEY, value TEXT);
            INSERT INTO MatchPlayers VALUES (1, 4242);
            PRAGMA user_version = 99;
        )");
    }
    DatabaseManager db;
    ASSERT_FALSE(db.Initialize(path));
    EXPECT_EQ(db.GetRawDb(), nullptr);
    EXPECT_NE(db.InitializationError().find("Update OmniStats"), std::string::npos);
    EXPECT_TRUE(db.RequiresNewerVersion());

    auto source = Connection::OpenReadOnly(path);
    EXPECT_EQ(source.UserVersion(), 99);
    EXPECT_FALSE(source.TableExists("MatchAnalytics"));
    EXPECT_EQ(QueryIntScalar(source.Handle(), "SELECT match_id FROM MatchPlayers WHERE id = 1;"), 4242);
    database::sqlite::Statement journal(source, "PRAGMA journal_mode;");
    ASSERT_TRUE(journal.Step());
    EXPECT_EQ(journal.Get<std::string>(0), "delete");
    EXPECT_FALSE(std::filesystem::exists(path + ".bak-v99"));
    for (const auto& entry : std::filesystem::directory_iterator(tempDir.path)) {
        EXPECT_EQ(entry.path(), std::filesystem::path(path));
    }
}

TEST_F(DatabaseManagerTest, LatestSchemaWithoutRequiredTableOrColumnIsRefused) {
    using database::repository::Migrations;
    using database::sqlite::Connection;
    struct TestCase {
        const char* file;
        const char* change;
        const char* problem;
    };
    const TestCase cases[] = {
        {"missing-table.db", "DROP TABLE MatchEvents;", "missing table MatchEvents"},
        {"missing-column.db", "ALTER TABLE Matches RENAME COLUMN session_id TO old_session_id;", "missing column Matches.session_id"},
        {"incomplete-analytics.db", "ALTER TABLE MatchAnalytics RENAME COLUMN data TO old_data;", "missing column MatchAnalytics.data"},
        {"analytics-view.db", "DROP TABLE MatchAnalytics; CREATE VIEW MatchAnalytics AS SELECT 0 AS match_id, 1 AS format_version, '' AS data;",
         "MatchAnalytics"},
    };
    for (const auto& test : cases) {
        SCOPED_TRACE(test.file);
        const auto path = (tempDir.path / test.file).string();
        {
            auto source = Connection::Open(path);
            std::string error;
            ASSERT_TRUE(Migrations::Migrate(source, 0, error)) << error;
            source.Execute(test.change);
            ASSERT_EQ(source.UserVersion(), Migrations::LatestVersion());
        }

        DatabaseManager db;
        ASSERT_FALSE(db.Initialize(path));
        EXPECT_EQ(db.GetRawDb(), nullptr);
        const auto error = db.InitializationError();
        EXPECT_NE(error.find("schema is incomplete"), std::string::npos) << error;
        EXPECT_NE(error.find(test.problem), std::string::npos) << error;
    }
}

TEST_F(DatabaseManagerTest, CompleteLatestSchemaReopens) {
    using database::repository::Migrations;
    const auto path = (tempDir.path / "complete-latest.db").string();
    {
        DatabaseManager db;
        ASSERT_TRUE(db.Initialize(path)) << db.InitializationError();
        ASSERT_EQ(db.GetSchemaVersion(), database::repository::Migrations::LatestVersion());
    }

    DatabaseManager db;
    ASSERT_TRUE(db.Initialize(path)) << db.InitializationError();
    EXPECT_EQ(db.GetSchemaVersion(), database::repository::Migrations::LatestVersion());
}

TEST_F(DatabaseManagerTest, StreamingHistoryHasIndependentConfirmedMatchCache) {
    const std::string account = "Steam|streaming-history";
    for (int i = 0; i < 25; ++i) {
        MatchSaveSnapshot snap;
        snap.arenaName = "DFH Stadium";
        snap.matchGuid = "streaming-history-" + std::to_string(i);
        snap.myTeam = 0;
        snap.winnerTeam = 0;
        snap.validResult = true;
        snap.playlistId = 11;
        snap.myPrimaryId = account;
        snap.resultPending = i == 24;
        snap.score[0] = 3;
        snap.score[1] = 1;
        snap.roster[account] = PlayerData{.primaryId = account, .name = "Self", .team = 0};
        snap.roster["Steam|opponent"] = PlayerData{.primaryId = "Steam|opponent", .name = "Opponent", .team = 1};
        dbManager->SaveMatch(snap);
    }
    auto& ui = dbManager->RecentMatchesModel();
    auto& streaming = dbManager->StreamingRecentMatchesModel();
    ui.Use(RecentMatchesKey::View{account, 10});
    streaming.Use(RecentMatchesKey::View{account, 20});
    ASSERT_TRUE(WaitForTestCondition([&] {
        return ui.Read().state == database::ReadState::Ready && streaming.Read().state == database::ReadState::Ready;
    }));
    ASSERT_EQ(ui.Read().value->size(), 10u);
    ASSERT_EQ(streaming.Read().value->size(), 20u);
    EXPECT_EQ(ui.Read().value->front().matchGuid, "streaming-history-24");
    EXPECT_EQ(streaming.Read().value->front().matchGuid, "streaming-history-23");
    streaming.Clear();
    EXPECT_FALSE(streaming.ObservedKey());
    EXPECT_EQ(ui.Read().value->size(), 10u);
}
