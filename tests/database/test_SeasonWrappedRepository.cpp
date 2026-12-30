#include <gtest/gtest.h>

#include "core/game/MatchAnalytics.hpp"
#include "core/game/SeasonWrapped.hpp"
#include "core/state/MatchCardUrl.hpp"
#include "database/DatabaseManager.hpp"
#include "database/repository/SeasonRepository.hpp"
#include "database/sqlite/Statement.hpp"

namespace {
    using database::repository::SeasonRepository;
    constexpr const char* kAccount = "Steam|tracked";

    TEST(SeasonWrappedRepositoryTest, UsesSeasonAndAccountBoundariesAndBreaksTeammateTies) {
        DatabaseManager db;
        ASSERT_TRUE(db.Initialize(":memory:"));
        database::sqlite::Connection conn(db.GetRawDb(), false);
        conn.Execute(R"(
            INSERT INTO Seasons(season, starts_at, ends_at, source)
            VALUES (24,1700000000,1700399999,'official'),(25,1700400000,1700800000,'official');
            WITH RECURSIVE games(i) AS (SELECT 1 UNION ALL SELECT i+1 FROM games WHERE i<12)
            INSERT INTO Matches(id,timestamp,win,playlist_id,gamemode,match_guid)
            SELECT i, datetime(1700000000+(i-1)*300, 'unixepoch'), i IN (1,2,6,7,9,10,12),
                   CASE WHEN i=12 THEN 10 WHEN i=11 THEN 2 ELSE 11 END, '2v2', 'wrapped-'||i FROM games;
            INSERT INTO Matches(id,timestamp,win,playlist_id,match_guid,result_pending) VALUES
              (13, datetime(1700400000,'unixepoch'), 1, 11, 'next-season', 0),
              (14, datetime(1700040000,'unixepoch'), 1, 11, 'pending', 1),
              (15, datetime(1699999999,'unixepoch'), 1, 11, 'before-season', 0),
              (16, datetime(1700040001,'unixepoch'), NULL, 11, 'unresolved', 0);
            INSERT INTO MatchPlayers(match_id,primary_id,name,team,mmr,is_opponent)
            SELECT id, 'Steam|tracked', CASE WHEN id=12 THEN 'Player' ELSE 'Old name' END,
                   id=4, CASE WHEN id=12 THEN 1104 WHEN id<=10 THEN 1410+id ELSE 9300 END, id=4 FROM Matches;
            INSERT INTO MatchPlayers(match_id,primary_id,name,team)
            SELECT id, 'Steam|a','Fewer games', id=4 FROM Matches WHERE id<=10;
            INSERT INTO MatchPlayers(match_id,primary_id,name,team) VALUES(1,'Steam|a','Duplicate',0);
            INSERT INTO MatchPlayers(match_id,primary_id,name,team)
            SELECT id, 'Steam|b', CASE WHEN id=11 THEN 'Winner' ELSE 'Earlier teammate name' END, id=4 FROM Matches WHERE id<=11;
            INSERT INTO MatchPlayers(match_id,primary_id,name,team)
            SELECT id, 'Steam|c', 'Same record', id=4 FROM Matches WHERE id<=11;
            INSERT INTO MatchPlayers(match_id,primary_id,name,team)
            SELECT id, 'Steam|d', 'Only nine games', id=4 FROM Matches WHERE id IN (1,2,3,4,6,7,9,10,12);
            INSERT INTO MatchPlayers(match_id,primary_id,name,team)
            SELECT id, 'Steam|enemy', 'Enemy', id!=4 FROM Matches WHERE id<=12;
            INSERT INTO MatchPlayerStats(match_id,primary_id,goals,saves) VALUES
              (1,'Steam|tracked',2,3),(4,'Steam|tracked',1,4),(13,'Steam|tracked',31,41),
              (14,'Steam|tracked',13,14),(1,'Steam|a',9,9);
            INSERT INTO MatchLocalStats(match_id,duration_seconds) VALUES(1,720),(12,1080),(14,3600);
        )");
        {
            MatchAnalytics analytics;
            analytics.players.push_back({.primaryId = kAccount, .statEvents = {{"EpicSave", 2}}});
            analytics.goals = {{.scorerId = kAccount, .goalSpeed = 112.0f}, {.scorerId = "Steam|enemy", .goalSpeed = 212.0f}};
            database::sqlite::Statement insert(conn, "INSERT INTO MatchAnalytics(match_id,format_version,data) VALUES (12,1,?1);");
            insert.Bind(1, MatchAnalyticsToJson(analytics).dump());
            insert.Execute();
        }
        const auto seasons = SeasonRepository::GetSeasonSummaries(conn, kAccount);
        ASSERT_EQ(seasons.size(), 2u);
        const auto& prior = seasons.back();
        const auto payload = SeasonRepository::GetWrappedPayload(conn, kAccount, prior);
        ASSERT_TRUE(payload);
        const auto url = OmniStats::SeasonWrapped::BuildUrl(*payload, /*hideNames=*/false);
        ASSERT_TRUE(url.starts_with(OmniStats::SeasonWrapped::kWrappedUrl));
        const auto json = nlohmann::json::parse(OmniStats::MatchCard::Base64UrlDecode(
            std::string_view(url).substr(OmniStats::SeasonWrapped::kWrappedUrl.size())));
        EXPECT_EQ(json["s"], 24);
        EXPECT_EQ(json["n"], "Player");
        EXPECT_EQ(json["m"], 12);
        EXPECT_EQ(json["w"], 8);
        EXPECT_EQ(json["l"], 4);
        EXPECT_EQ(json["ws"], 2);
        EXPECT_EQ(json["h"], 0.5);
        EXPECT_EQ(json["g"], 4);
        EXPECT_EQ(json["sv"], 9);
        EXPECT_EQ(json["ps"], "all_rounder");
        EXPECT_EQ(json["fg"], 112.0);
        ASSERT_EQ(json["p"].size(), 2u);
        EXPECT_EQ(json["p"][0]["pl"], "2v2");
        EXPECT_EQ(json["p"][0]["pk"], 1420);
        EXPECT_EQ(json["p"][1]["pl"], "1v1");
        EXPECT_EQ(json["p"][1]["pk"], 1104);
        EXPECT_EQ(json["bt"], nlohmann::json({{"n", "Winner"}, {"w", 7}, {"g", 11}}));
        EXPECT_FALSE(SeasonRepository::GetWrappedPayload(conn, "Steam|absent", prior));
    }

    TEST(SeasonWrappedRepositoryTest, LeavesUnplayedSeasonsUnshareable) {
        DatabaseManager db;
        ASSERT_TRUE(db.Initialize(":memory:"));
        database::sqlite::Connection conn(db.GetRawDb(), false);
        ASSERT_TRUE(SeasonRepository::UpsertSeasons(conn, {{24, 1700000000, 1700399999, "official"}}));
        const auto seasons = SeasonRepository::GetSeasonSummaries(conn, kAccount);
        ASSERT_EQ(seasons.size(), 1u);
        EXPECT_FALSE(SeasonRepository::GetWrappedPayload(conn, kAccount, seasons.front()));
    }
}
