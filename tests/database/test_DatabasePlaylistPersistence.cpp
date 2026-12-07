#include <gtest/gtest.h>
#include "HistoryTestQueries.hpp"
#include "ui/UiState.hpp"
#include "core/reducer/TelemetryReducer.hpp"
#include "database/repository/MatchRatingAttributions.hpp"
#include "database/sqlite/Connection.hpp"
#include "../TestWait.hpp"
#include <chrono>
#include <filesystem>
#include <memory>

namespace {
    MatchSaveSnapshot MakeSnapshot(const std::string& guid,
                                   const std::string& primaryId,
                                   int playlistId) {
        MatchSaveSnapshot snap;
        snap.arenaName = "DFH Stadium";
        snap.matchGuid = guid;
        snap.playlistId = playlistId;
        snap.gamemode = "intentionally-wrong-derived-value";
        snap.myTeam = 0;
        snap.winnerTeam = 0;
        snap.validResult = true;
        snap.score[0] = 3;
        snap.score[1] = 1;
        snap.myPrimaryId = primaryId;
        return snap;
    }

    void AddPlayer(MatchSaveSnapshot& snap,
                   const std::string& id,
                   int team,
                   int bestMmr,
                   std::map<std::string, int> playlists = {}) {
        snap.roster[id] = PlayerData{
            .primaryId = id,
            .name = id,
            .team = team,
            .mmr = bestMmr,
            .playlists = std::move(playlists)};
    }

    std::string ScalarText(sqlite3* db, const char* sql) {
        sqlite3_stmt* stmt = nullptr;
        if (sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr) != SQLITE_OK) return {};
        std::string value;
        if (sqlite3_step(stmt) == SQLITE_ROW) {
            const unsigned char* text = sqlite3_column_text(stmt, 0);
            if (text) value = reinterpret_cast<const char*>(text);
        }
        sqlite3_finalize(stmt);
        return value;
    }

    int ScalarInt(sqlite3* db, const char* sql) {
        sqlite3_stmt* stmt = nullptr;
        if (sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr) != SQLITE_OK) return -999999;
        int value = -999999;
        if (sqlite3_step(stmt) == SQLITE_ROW) value = sqlite3_column_int(stmt, 0);
        sqlite3_finalize(stmt);
        return value;
    }
} // namespace

class DatabasePlaylistPersistenceTest : public ::testing::Test {
  protected:
    void SetUp() override {
        db = std::make_shared<DatabaseManager>();
        ASSERT_TRUE(db->Initialize(":memory:"));
    }

    std::shared_ptr<DatabaseManager> db;
};

TEST_F(DatabasePlaylistPersistenceTest, SavedPlaylistAndRatingIgnoreMidMatchDisplayOverrides) {
    const std::string primaryId = "Steam|local";
    for (bool overrideDisplay : {false, true}) {
        for (int playlistId : {10, 6}) {
            const auto guid = std::to_string(playlistId) + (overrideDisplay ? "-manual" : "-follow");
            ConfigData config;
            config.show_extra_playlists = true;
            UiPresentation ui;
            TelemetryReducer reducer;
            reducer.State().myPrimaryId = primaryId;
            auto reduce = [&](const TelemetryEvents::TelemetryEvent& event) {
                return reducer.Reduce(event, MakeReducerContext(ReducerSettings(config)));
            };
            reduce(TelemetryEvents::MatchCreatedEvent{.matchGuid = guid});
            TelemetryEvents::UpdateStateEvent update{
                .arena = "hoops_dunkhouse_p", .matchGuid = guid, .playlistId = playlistId, .players = {{.primaryId = primaryId, .name = "Local", .team = 0}, {.primaryId = "Steam|opponent", .name = "Opponent", .team = 1}}};
            reduce(update);
            reduce(TelemetryEvents::RoundStartedEvent{.matchGuid = guid});
            auto& self = reducer.State().roster.at(primaryId);
            self.mmr = 1800;
            self.playlists = {{"1v1", 1250}, {"hoops", 1100}, {"casual", 800}};
            ui.UpdateRankCategories(config, LiveMatchSnapshot(reducer.State()));
            if (overrideDisplay) {
                ui.SelectRosterCategory(MmrCategory::Hoops, reducer.State().activeMatchGeneration);
                ui.SelectGraphCategory(MmrCategory::Casual, reducer.State().activeMatchGeneration);
                config.rank_progress_mmr_category = "3v3";
                config.rank_progress_follow_current_playlist = false;
                ui.UpdateRankCategories(config, LiveMatchSnapshot(reducer.State()));
                EXPECT_EQ(ui.rosterMmrCategory, MmrCategory::Hoops);
                EXPECT_EQ(ui.graphMmrCategory, MmrCategory::Casual);
                EXPECT_EQ(ui.rankProgressMmrCategory, MmrCategory::ThreeVThree);
                reduce(update);
            }

            const auto effects = reduce(TelemetryEvents::MatchEndedEvent{.matchGuid = guid, .winnerTeam = 0});
            if (playlistId == 6) {
                EXPECT_FALSE(effects.saveMatch);
                EXPECT_EQ(reducer.State().lastMatchVoidReason, "private_match_playlist");
                continue;
            }
            ASSERT_TRUE(effects.saveMatch);
            ASSERT_TRUE(effects.postMatchMmrRefresh);
            EXPECT_EQ(effects.postMatchMmrRefresh->playlist, "1v1");
            db->SaveMatch(effects.saveSnapshot);
        }
    }
    EXPECT_EQ(ScalarInt(db->GetRawDb(), "SELECT COUNT(*) FROM Matches;"), 2);
    EXPECT_EQ(ScalarInt(db->GetRawDb(), "SELECT COUNT(*) FROM Matches WHERE playlist_id = 10 AND gamemode = '1v1';"), 2);
    EXPECT_EQ(ScalarInt(db->GetRawDb(), "SELECT COUNT(*) FROM MatchPlayers WHERE primary_id = 'Steam|local' AND mmr = 1250;"), 2);
}

TEST_F(DatabasePlaylistPersistenceTest, CasualExtraModePersistsPlaylistTruthAndCasualMmr) {
    const std::string primaryId = "Steam|casual-hoops";
    auto snap = MakeSnapshot("casual-hoops-guid", primaryId, 17);
    AddPlayer(snap, primaryId, 0, 1500, {{"casual", 812}, {"hoops", 1337}});
    AddPlayer(snap, "Steam|opponent", 1, 1000);

    db->SaveMatch(snap);

    EXPECT_EQ(ScalarInt(db->GetRawDb(), "SELECT playlist_id FROM Matches LIMIT 1;"), 17);
    EXPECT_EQ(ScalarText(db->GetRawDb(), "SELECT gamemode FROM Matches LIMIT 1;"), "casual");

    const auto matches = ReadStoredRecentMatches(*db, primaryId, 10);
    ASSERT_EQ(matches.size(), 1u);
    EXPECT_FALSE(matches[0].ranked);
    EXPECT_EQ(matches[0].mode, "Casual");
    EXPECT_EQ(matches[0].mmr, 812);
}

TEST_F(DatabasePlaylistPersistenceTest, RankedExtraModeUsesItsOwnMmrBucket) {
    const std::string primaryId = "Steam|ranked-hoops";
    auto snap = MakeSnapshot("ranked-hoops-guid", primaryId, 27);
    AddPlayer(snap, primaryId, 0, 1500, {{"casual", 812}, {"hoops", 1337}});
    AddPlayer(snap, "Steam|mate", 0, 1000);
    AddPlayer(snap, "Steam|opponent1", 1, 1000);
    AddPlayer(snap, "Steam|opponent2", 1, 1000);

    db->SaveMatch(snap);

    const auto matches = ReadStoredRecentMatches(*db, primaryId, 10);
    ASSERT_EQ(matches.size(), 1u);
    EXPECT_TRUE(matches[0].ranked);
    EXPECT_EQ(matches[0].mode, "Hoops");
    EXPECT_EQ(matches[0].mmr, 1337);
}

TEST_F(DatabasePlaylistPersistenceTest, AuthoritativeCasualPlaylistDoesNotPersistObservedPlayerCountAsTruth) {
    const std::string primaryId = "Steam|casual-standard";
    // Even if only two players were observed, playlist 3 is authoritative.
    // The legacy player_count column must not become match truth for new rows.
    auto snap = MakeSnapshot("casual-standard-guid", primaryId, 3);
    AddPlayer(snap, primaryId, 0, 900, {{"casual", 900}});
    AddPlayer(snap, "Steam|opponent", 1, 900);

    db->SaveMatch(snap);

    const auto matches = ReadStoredRecentMatches(*db, primaryId, 10);
    ASSERT_EQ(matches.size(), 1u);
    EXPECT_FALSE(matches[0].ranked);
    EXPECT_EQ(matches[0].mode, "Casual");
    EXPECT_EQ(ScalarInt(db->GetRawDb(), "SELECT player_count FROM Matches LIMIT 1;"), 0);
}

TEST_F(DatabasePlaylistPersistenceTest, UnknownAuthoritativePlaylistIsNotReinferred) {
    const std::string primaryId = "Steam|unknown-playlist";
    auto snap = MakeSnapshot("unknown-playlist-guid", primaryId, 999);
    AddPlayer(snap, primaryId, 0, 1000);
    AddPlayer(snap, "Steam|mate", 0, 1000);
    AddPlayer(snap, "Steam|opponent1", 1, 1000);
    AddPlayer(snap, "Steam|opponent2", 1, 1000);

    db->SaveMatch(snap);

    EXPECT_EQ(ScalarText(db->GetRawDb(), "SELECT gamemode FROM Matches LIMIT 1;"), "unknown");
    const auto matches = ReadStoredRecentMatches(*db, primaryId, 10);
    ASSERT_EQ(matches.size(), 1u);
    EXPECT_FALSE(matches[0].ranked);
    EXPECT_EQ(matches[0].mode, "Unknown Playlist (999)");
}

TEST_F(DatabasePlaylistPersistenceTest, HonorDuelKeepsNoLocalRatingFromAnotherPlaylist) {
    const std::string primaryId = "Steam|honor-duel";
    auto snap = MakeSnapshot("honor-duel-guid", primaryId, 53);
    AddPlayer(snap, primaryId, 0, 1059, {{"casual", 1059}});
    AddPlayer(snap, "Steam|opponent", 1, 658);

    db->SaveMatch(snap);

    EXPECT_EQ(ScalarText(db->GetRawDb(), "SELECT gamemode FROM Matches LIMIT 1;"), "casual");
    EXPECT_EQ(ScalarInt(db->GetRawDb(), "SELECT mmr FROM MatchPlayers WHERE primary_id = 'Steam|honor-duel';"), 0);
    EXPECT_EQ(ScalarInt(db->GetRawDb(), "SELECT mmr FROM MatchPlayers WHERE primary_id = 'Steam|opponent';"), 658);
    const auto matches = ReadStoredRecentMatches(*db, primaryId, 10);
    ASSERT_EQ(matches.size(), 1u);
    EXPECT_FALSE(matches[0].ranked);
    EXPECT_EQ(matches[0].mmr, 0);
    EXPECT_FALSE(matches[0].mmrDelta);
}

TEST_F(DatabasePlaylistPersistenceTest, HeatseekerLifetimeHistoryFiltersInsteadOfMixingModes) {
    const std::string primaryId = "Steam|heatseeker-history";

    auto doubles = MakeSnapshot("doubles-history-guid", primaryId, 11);
    AddPlayer(doubles, primaryId, 0, 1000, {{"2v2", 1000}});
    AddPlayer(doubles, "Steam|doubles-other", 1, 1000);
    db->SaveMatch(doubles);

    auto heatseeker = MakeSnapshot("heatseeker-history-guid", primaryId, 43);
    AddPlayer(heatseeker, primaryId, 0, 1200, {{"heatseeker", 1200}});
    AddPlayer(heatseeker, "Steam|heat-other", 1, 1000);
    db->SaveMatch(heatseeker);

    const auto series = ReadStoredLifetimeMmr(*db, primaryId, "heatseeker");
    EXPECT_EQ(series.ratings, std::vector<float>{1200.0f});
}

TEST_F(DatabasePlaylistPersistenceTest, LifetimeHistoryKeepsExactMatchTimes) {
    const std::string primaryId = "Steam|lifetime-times";
    for (int i = 0; i < 2; ++i) {
        auto snap = MakeSnapshot("lifetime-time-guid-" + std::to_string(i), primaryId, 11);
        snap.endedAtUnixMs = 1'800'000'000'000LL + i * 30'000LL;
        AddPlayer(snap, primaryId, 0, 1000 + i, {{"2v2", 1000 + i}});
        AddPlayer(snap, "Steam|lifetime-other", 1, 1000);
        db->SaveMatch(snap);
    }

    const auto series = ReadStoredLifetimeMmr(*db, primaryId, "2v2");
    EXPECT_EQ(series.timestamps, (std::vector<int64_t>{1'800'000'000LL, 1'800'000'030LL}));
}

TEST(DatabasePlaylistMigrationTest, AddsPlaylistIdWithoutBreakingLegacyRows) {
    namespace fs = std::filesystem;
    const auto unique = std::to_string(
        std::chrono::steady_clock::now().time_since_epoch().count());
    const fs::path path = fs::temp_directory_path() /
                          ("omnistats_playlist_migration_" + unique + ".db");

    sqlite3* raw = nullptr;
    ASSERT_EQ(sqlite3_open(path.string().c_str(), &raw), SQLITE_OK);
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
        INSERT INTO Matches
            (arena, our_score, their_score, win, match_guid, gamemode, player_count)
        VALUES ('DFH Stadium', 2, 1, 1, 'legacy-guid', 'casual', 4);
        INSERT INTO MatchPlayers
            (match_id, primary_id, name, team, mmr, is_opponent)
        VALUES (1, 'Steam|legacy', 'Legacy', 0, 777, 0);
    )",
                           nullptr, nullptr, nullptr),
              SQLITE_OK);
    sqlite3_close(raw);

    {
        auto db = std::make_shared<DatabaseManager>();
        ASSERT_TRUE(db->Initialize(path.string()));

        bool foundPlaylistColumn = false;
        bool foundMmrEstimatedColumn = false;
        sqlite3_stmt* pragma = nullptr;
        ASSERT_EQ(sqlite3_prepare_v2(db->GetRawDb(), "PRAGMA table_info(Matches);", -1, &pragma, nullptr), SQLITE_OK);
        while (sqlite3_step(pragma) == SQLITE_ROW) {
            const unsigned char* name = sqlite3_column_text(pragma, 1);
            if (name && std::string(reinterpret_cast<const char*>(name)) == "playlist_id") {
                foundPlaylistColumn = true;
                break;
            }
        }
        sqlite3_finalize(pragma);
        ASSERT_EQ(sqlite3_prepare_v2(db->GetRawDb(), "PRAGMA table_info(MatchPlayers);", -1, &pragma, nullptr), SQLITE_OK);
        while (sqlite3_step(pragma) == SQLITE_ROW) {
            const unsigned char* name = sqlite3_column_text(pragma, 1);
            if (name && std::string(reinterpret_cast<const char*>(name)) == "mmr_estimated") {
                foundMmrEstimatedColumn = true;
                break;
            }
        }
        sqlite3_finalize(pragma);
        EXPECT_TRUE(foundPlaylistColumn);
        EXPECT_TRUE(foundMmrEstimatedColumn);
        EXPECT_EQ(ScalarInt(db->GetRawDb(), "SELECT playlist_id IS NULL FROM Matches WHERE match_guid='legacy-guid';"), 1);
        EXPECT_EQ(ScalarInt(db->GetRawDb(), "SELECT mmr_estimated FROM MatchPlayers WHERE primary_id='Steam|legacy';"), 0);

        const auto matches = ReadStoredRecentMatches(*db, "Steam|legacy", 10);
        ASSERT_EQ(matches.size(), 1u);
        EXPECT_FALSE(matches[0].ranked);
        EXPECT_EQ(matches[0].mode, "Doubles");
        EXPECT_EQ(matches[0].mmr, 777);
    }

    std::error_code ec;
    fs::remove(path, ec);
}

TEST_F(DatabasePlaylistPersistenceTest, EstimatedPostMatchMmrIsLabeledInRecentMatchesAndLifetimeGraph) {
    const std::string primaryId = "Steam|estimated-history";
    auto snap = MakeSnapshot("estimated-history-guid", primaryId, 11);
    snap.localMmrNeedsReconciliation = true;
    AddPlayer(snap, primaryId, 0, 1200, {{"2v2", 1209}});
    AddPlayer(snap, "Steam|opponent", 1, 1200);
    db->SaveMatch(snap);

    EXPECT_EQ(ScalarInt(db->GetRawDb(),
                        "SELECT mmr_estimated FROM MatchPlayers WHERE primary_id='Steam|estimated-history';"),
              1);

    auto recent = ReadStoredRecentMatches(*db, primaryId, 10);
    ASSERT_EQ(recent.size(), 1u);
    EXPECT_EQ(recent[0].mmr, 1209);
    EXPECT_TRUE(recent[0].mmrEstimated);

    auto series = ReadStoredLifetimeMmr(*db, primaryId, "2v2");
    EXPECT_EQ(series.ratings, std::vector<float>{1209.0f});
    EXPECT_EQ(series.estimated, std::vector<bool>{true});

    ASSERT_EQ(ScalarInt(db->GetRawDb(), "SELECT rating_generation IS NULL FROM Matches;"), 1);
    ASSERT_EQ(ScalarInt(db->GetRawDb(), "SELECT COUNT(*) FROM MatchRatingAttributions;"), 0);
    ASSERT_EQ(sqlite3_exec(db->GetRawDb(),
                           "UPDATE MatchPlayers SET mmr=1211, mmr_estimated=0 WHERE primary_id='Steam|estimated-history';",
                           nullptr, nullptr, nullptr),
              SQLITE_OK);
    recent = ReadStoredRecentMatches(*db, primaryId, 10);
    ASSERT_EQ(recent.size(), 1u);
    EXPECT_EQ(recent[0].mmr, 1211);
    EXPECT_FALSE(recent[0].mmrEstimated);

    series = ReadStoredLifetimeMmr(*db, primaryId, "2v2");
    EXPECT_EQ(series.ratings, std::vector<float>{1211.0f});
    EXPECT_EQ(series.estimated, std::vector<bool>{false});
}

TEST_F(DatabasePlaylistPersistenceTest, LifetimeGraphKeepsEstimatedChangesAndCollapsesFlatRatings) {
    const std::string primaryId = "Steam|graph-history";
    for (int i = 0; i < 5; ++i) {
        auto snap = MakeSnapshot("graph-history-" + std::to_string(i), primaryId, 11);
        const int ratings[] = {1236, 1236, 1227, 1236, 1244};
        snap.localMmrNeedsReconciliation = i == 2;
        AddPlayer(snap, primaryId, 0, 1200, {{"2v2", ratings[i]}});
        AddPlayer(snap, "Steam|opponent", 1, 1200);
        db->SaveMatch(snap);
    }
    const auto series = ReadStoredLifetimeMmr(*db, primaryId, "2v2");
    EXPECT_EQ(series.ratings, (std::vector<float>{1236, 1227, 1236, 1244}));
    EXPECT_EQ(series.estimated, (std::vector<bool>{false, true, false, false}));
    EXPECT_EQ(series.timestamps.size(), series.ratings.size());
    EXPECT_EQ(ScalarInt(db->GetRawDb(), "SELECT count(*) FROM Matches;"), 5);
}

TEST_F(DatabasePlaylistPersistenceTest, NativeGapAndCarryUseTheLookupNotTheLocalBoundaryOrPost) {
    using namespace database::repository;
    ASSERT_EQ(sqlite3_exec(db->GetRawDb(), R"(
        INSERT INTO Matches(id, timestamp, playlist_id, gamemode, win, rating_generation, rating_owner, rating_order)
        VALUES (1, datetime(150,'unixepoch'), 11, '2v2', 1, 'gen', 'Steam|A', 1),
               (2, datetime(160,'unixepoch'), 11, '2v2', 0, 'gen', 'Steam|A', 2);
        INSERT INTO MatchPlayers(id, match_id, primary_id, mmr, is_opponent)
        VALUES (1, 1, 'Steam|A', 2000, 0), (2, 1, 'Steam|B', 2000, 0),
               (3, 1, 'Steam|C', 2000, 1), (4, 1, 'Steam|D', 2000, 1),
               (5, 2, 'Steam|A', 2000, 0), (6, 2, 'Steam|B', 2000, 0),
               (7, 2, 'Steam|C', 2000, 1), (8, 2, 'Steam|D', 2000, 1);
    )",
                           nullptr, nullptr, nullptr),
              SQLITE_OK);
    database::sqlite::Connection connection(db->GetRawDb(), false);
    MatchRatingAttributions ratings(connection);
    ratings.Insert(1, {.ratingKey = "2v2", .segment = "local", .ordinal = 1, .coverage = RatingCoverage::Covered, .pre = {RatingSideState::Observed, 1400, RatingEvidence{.source = "Tracker", .receivedAtMs = 140000, .count = 20, .scope = "2v2", .effectiveFromMs = 140000, .effectiveToMs = 140000, .rosterMmr = 1200, .rosterReceivedAtMs = 145000}}, .post = {RatingSideState::Observed, 1410, RatingEvidence{"Tracker", 155000, 21, "2v2", 150000, 150000}}});
    ratings.Insert(5, {.ratingKey = "2v2", .segment = "next", .ordinal = 1, .coverage = RatingCoverage::Open, .pre = {RatingSideState::Estimated, 1500, RatingEvidence{.source = "Tracker", .receivedAtMs = 146000, .rosterMmr = 1200, .rosterReceivedAtMs = 145000}}});
    for (const auto [id, mmr] : {std::pair{2, 1250}, {3, 1300}, {4, 1350}, {6, 1250}, {7, 1300}, {8, 1350}}) {
        ratings.Insert(id, {.ratingKey = "2v2",
                            .pre = {RatingSideState::Estimated, mmr,
                                    RatingEvidence{.source = "Tracker", .receivedAtMs = id == 8 ? 161000 : 145000}}});
    }
    auto& model = db->InsightsModel();
    model.Use("Steam|A");
    ASSERT_TRUE(WaitForTestCondition([&] { return model.Read().state == database::ReadState::Ready; }));
    const auto& context = model.Read().value->mmrContext;
    ASSERT_EQ(context.size(), 2u);
    EXPECT_EQ(context[0].myMmr, 1200);
    EXPECT_DOUBLE_EQ(context[0].teamAvg, 1225);
    EXPECT_DOUBLE_EQ(context[0].oppAvg, 1325);
    EXPECT_EQ(context[1].myMmr, 1200);
    EXPECT_EQ(context[1].oppCount, 1);
    const auto gap = Insights::ComputeGapTrends(context, "2v2");
    EXPECT_EQ(gap.games, 1);
    EXPECT_EQ(gap.carryHigher.games, 0);
}
