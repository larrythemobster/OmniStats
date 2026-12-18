#include <gtest/gtest.h>

#include "database/DatabaseManager.hpp"
#include "pro/ProInputs.hpp"

#include <algorithm>

namespace {
    constexpr const char* account = "Steam|hero";

    class ProInputsTest : public ::testing::Test {
      protected:
        DatabaseManager db;

        void SetUp() override {
            ASSERT_TRUE(db.Initialize(":memory:"));
            database::sqlite::Connection connection(db.GetRawDb(), false);
            connection.Execute(R"(
                INSERT INTO Seasons(season,starts_at,ends_at,source) VALUES
                    (23,1696000000,1699999999,'official'),(24,1700000000,1701000000,'official');
                INSERT INTO Sessions(id,account,started_at,ended_at) VALUES (7,'Steam|hero',1700000000,1700000900);
                INSERT INTO Matches(id,timestamp,match_guid,win,playlist_id,our_score,their_score,session_id,result_pending) VALUES
                    (1,datetime(1697407999,'unixepoch'),'too-old',0,11,0,3,NULL,0),
                    (2,datetime(1697408000,'unixepoch'),'baseline',1,11,2,1,NULL,0),
                    (3,datetime(1699999999,'unixepoch'),'other-playlist',0,10,1,2,NULL,0),
                    (4,datetime(1700000300,'unixepoch'),'first',0,11,2,3,7,0),
                    (5,datetime(1700000600,'unixepoch'),'second',1,11,5,4,7,0),
                    (6,datetime(1700000600,'unixepoch'),'trio',1,13,3,1,7,0),
                    (7,datetime(1700000900,'unixepoch'),'pending',0,11,1,2,7,1),
                    (8,datetime(1700001000,'unixepoch'),'unresolved',NULL,11,1,1,NULL,0),
                    (9,datetime(1700001200,'unixepoch'),'another-account',1,11,2,1,NULL,0);
                INSERT INTO MatchPlayers(match_id,primary_id,name,team,mmr,is_opponent)
                    SELECT id,'Steam|hero','Hero',id=4,1100+id,id=4 FROM Matches WHERE id<9;
                INSERT INTO MatchPlayers(match_id,primary_id,name,team,mmr,is_opponent) VALUES
                    (4,'Steam|mate','Sam',1,1200,1),(4,'Steam|enemy','Fox',0,1300,0),
                    (5,'Steam|mate','Sam',0,1150,0),(5,'Steam|mate','Duplicate',0,1150,0),
                    (6,'Steam|mate','Sam',0,1160,0),(6,'Steam|third','Pine',0,1000,0),
                    (9,'Steam|other','Other',0,1000,0);
                INSERT INTO MatchPlayerStats(match_id,primary_id,goals) VALUES (5,'Steam|hero',2),(5,'Steam|mate',3);
                INSERT INTO MatchAnalytics(match_id,format_version,data) VALUES
                    (5,1,'{"v":1,"playSeconds":300,"players":[{"id":"Steam|hero","hits":31,"aerialHits":6}],"endedInOvertime":true}');
            )");
        }
    };

    TEST_F(ProInputsTest, SessionAndBaselineUseConfirmedSamePlaylistMatchesInOrder) {
        const SessionRecap recap{.id = 7, .account = account, .startedAtUnix = 1700000000};
        const auto coach = ProInputs::Coach(ProInputs::Trends(db, account), recap, 11);
        ASSERT_EQ(coach.baseline.size(), 1u);
        EXPECT_EQ(coach.baseline[0].row.matchId, 2);
        ASSERT_EQ(coach.session.size(), 2u);
        const auto& first = coach.session.front();
        EXPECT_EQ(first.row.matchId, 4);
        EXPECT_TRUE(first.row.win);
        EXPECT_EQ(first.row.ourScore, 3);
        EXPECT_EQ(first.row.theirScore, 2);
        EXPECT_EQ(first.mmr.myMmr, 1104);
        EXPECT_DOUBLE_EQ(first.mmr.teamAvg, 1152.0);
        EXPECT_DOUBLE_EQ(first.mmr.oppAvg, 1300.0);
        EXPECT_FALSE(first.row.analytics);
        const auto& second = coach.session.back();
        EXPECT_EQ(second.row.goals, 2);
        ASSERT_TRUE(second.row.analytics);
        EXPECT_TRUE(second.row.analytics->endedInOvertime);
        const auto* player = second.row.analytics->FindPlayer(account);
        ASSERT_NE(player, nullptr);
        EXPECT_EQ(player->aerialHits, 6);
        EXPECT_TRUE(ProInputs::Coach(ProInputs::Trends(db, "Steam|mate"), recap, 11).session.empty());
    }

    TEST_F(ProInputsTest, SavesOnlyTheLatestComparedSessionAndLoadsItBack) {
        const SessionRecap recap{.id = 7, .account = account, .startedAtUnix = 1700000000};
        auto input = ProInputs::Coach(ProInputs::Trends(db, account), recap, 11);
        ProEngine::CoachReport report{.locked = false, .sessionMatches = 2, .baselineMatches = 1};
        report.findings.push_back({.id = "zero_boost", .severity = 3, .practice = "Drill", .value = 30, .baseline = 14});

        ProInputs::SaveCoaching(db, input, {.locked = true, .sessionMatches = 2});
        ProInputs::SaveCoaching(db, input, {.locked = false, .sessionMatches = 2, .progress = "Needs more games"});
        ProInputs::LoadCoachingHistory(db, input);
        EXPECT_TRUE(input.saved.empty());

        ProInputs::SaveCoaching(db, input, report);
        ProInputs::LoadCoachingHistory(db, input);
        ASSERT_EQ(input.saved.size(), 1u);
        EXPECT_EQ(input.saved[0].firstMatchId, 4);
        EXPECT_EQ(input.saved[0].lastMatchAtUnix, 1700000600);
        ASSERT_EQ(input.saved[0].findings.size(), 1u);
        EXPECT_EQ(input.saved[0].findings[0].practice, "Drill");

        database::sqlite::Connection(db.GetRawDb(), false).Execute(R"(
            INSERT INTO Matches(id,timestamp,match_guid,win,playlist_id,our_score,their_score,result_pending) VALUES
                (10,datetime(1700090000,'unixepoch'),'next-session',1,11,2,1,0);
            INSERT INTO MatchPlayers(match_id,primary_id,name,team) VALUES (10,'Steam|hero','Hero',0);
        )");
        report.findings.front().practice = "Changed";
        ProInputs::SaveCoaching(db, input, report);
        ProInputs::LoadCoachingHistory(db, input);
        ASSERT_EQ(input.saved.size(), 1u);
        EXPECT_EQ(input.saved[0].findings[0].practice, "Drill");
    }

    TEST_F(ProInputsTest, LiveCoachUsesRecapMembershipBeforeItHasASessionId) {
        const SessionRecap live{.account = account, .startedAtUnix = 1700000000, .matchGuids = {"second", "trio", "pending"}};
        const auto coach = ProInputs::Coach(ProInputs::Trends(db, account), live, 11);
        ASSERT_EQ(coach.session.size(), 1u);
        EXPECT_EQ(coach.session.front().row.matchId, 5);
        ASSERT_EQ(coach.baseline.size(), 1u);
        EXPECT_EQ(coach.baseline.front().row.matchId, 2);
        EXPECT_EQ(coach.playlists, (std::vector<int>{11, 13}));
        const auto other = ProInputs::Coach(ProInputs::Trends(db, account), live, 13);
        ASSERT_EQ(other.session.size(), 1u);
        EXPECT_EQ(other.session.front().row.matchId, 6);
    }

    TEST_F(ProInputsTest, TeammatesExcludeOpponentsAndDuplicateRosterEntries) {
        const auto duo = ProInputs::Duo(db, account);
        ASSERT_EQ(duo.matches.size(), 6u);
        for (size_t i : {3u, 4u}) {
            ASSERT_EQ(duo.matches[i].teammates.size(), 1u);
            EXPECT_EQ(duo.matches[i].teammates.front().primaryId, "Steam|mate");
        }
        ASSERT_EQ(duo.matches[5].teammates.size(), 2u);
        EXPECT_EQ(duo.matches[5].teammates[1].name, "Pine");
        const auto mate = std::find_if(duo.people.begin(), duo.people.end(), [](const auto& person) {
            return person.primaryId == "Steam|mate";
        });
        ASSERT_NE(mate, duo.people.end());
        EXPECT_EQ(mate->GamesWith(), 3);
    }

    TEST_F(ProInputsTest, TrendsRetainPriorSeasonsAndWrappedUsesOnlyRequestedSeason) {
        const auto trends = ProInputs::Trends(db, account);
        ASSERT_EQ(trends.matches.size(), 6u);
        EXPECT_EQ(trends.matches[2].season, 23);
        EXPECT_EQ(trends.matches[3].season, 24);
        EXPECT_EQ(trends.matches[4].mmr.myMmr, 1105);
        EXPECT_EQ(trends.matches[5].mmr.myMmr, 1106);
        const auto wrapped = ProInputs::Wrapped(db, account, 24);
        EXPECT_EQ(wrapped.summary.season.season, 24);
        ASSERT_EQ(wrapped.matches.size(), 3u);
        EXPECT_EQ(wrapped.matches.front().row.matchId, 4);
        EXPECT_EQ(wrapped.matches.back().row.matchId, 6);
        EXPECT_TRUE(ProInputs::Wrapped(db, account, 22).matches.empty());
    }
}
