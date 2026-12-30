#include <gtest/gtest.h>

#include "database/DatabaseManager.hpp"
#include "database/repository/MatchRatingAttributions.hpp"
#include "database/repository/ProProgressRepository.hpp"
#include "pro/ProInputs.hpp"

#include "core/game/MatchAnalytics.hpp"
#include "database/sqlite/Statement.hpp"

#include <algorithm>
#include <ctime>
#include <filesystem>
#include <format>
#include <fstream>

#include <nlohmann/json.hpp>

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

    TEST_F(ProInputsTest, FieldMapsLoadLocationsOnlyForTheSelectedAccountPlaylistAndWindow) {
        database::sqlite::Connection(db.GetRawDb(), false).Execute(R"(
            UPDATE Matches SET timestamp=datetime('now','-1 day');
            UPDATE Matches SET timestamp=datetime('now','-45 days') WHERE id IN (1,2);
            UPDATE MatchAnalytics SET data='{"v":1,"hitPlayers":["Steam|hero"],"hits":[[12,0,0,-3000,4100,50,75]],
                "boostPads":[[0,-4240,0]],"players":[{"id":"Steam|hero","padsTaken":[4]}]}' WHERE match_id=5;
        )");
        const auto maps = ProInputs::FieldMaps(db, account, 11, 30);
        ASSERT_EQ(maps.matches.size(), 2u);
        EXPECT_EQ(maps.matches[0].matchId, 4);
        EXPECT_TRUE(maps.matches[0].win);
        ASSERT_TRUE(maps.matches[1].analytics);
        const auto& analytics = *maps.matches[1].analytics;
        ASSERT_EQ(analytics.hits.size(), 1u);
        EXPECT_EQ(analytics.hits.front().playerId, account);
        EXPECT_EQ(analytics.hits.front().location.x, -3000);
        ASSERT_NE(analytics.FindPlayer(account), nullptr);
        EXPECT_EQ(analytics.FindPlayer(account)->padsTaken, std::vector<int>{4});
        EXPECT_EQ(ProInputs::FieldMaps(db, account, 11, 90).matches.size(), 4u);
    }

    TEST_F(ProInputsTest, FieldMapsListOnlyReplaysStillOnThisPc) {
        const auto kept = std::filesystem::temp_directory_path() / "omnistats-kept.replay";
        std::ofstream(kept) << "replay";
        database::sqlite::Connection raw(db.GetRawDb(), false);
        raw.Execute("UPDATE Matches SET timestamp=datetime('now','-1 day');");
        for (const auto& [guid, path] : {std::pair<const char*, std::string>{"FIRST", kept.string()}, {"second", kept.string() + ".gone.replay"}, {"baseline", "\\\\server\\share\\a.replay"}, {"other-playlist", kept.parent_path().string() + "\\.\\" + kept.filename().string()}}) {
            database::sqlite::Statement add(raw, "INSERT INTO ReplayUploads(file_path,file_name,match_guid,created_at,updated_at) VALUES (?1,'r',?2,0,0);");
            add.Bind(1, path);
            add.Bind(2, std::string(guid));
            add.Execute();
        }
        EXPECT_EQ(ProInputs::FieldMaps(db, account, 11, 30).replays, (std::unordered_map<int64_t, std::string>{{4, "first"}}));
        EXPECT_EQ(ProInputs::LocalReplay(db, "first"), kept.wstring());
        std::filesystem::remove(kept);
        EXPECT_TRUE(ProInputs::FieldMaps(db, account, 11, 30).replays.empty());
    }

    class FreeCoachTest : public ProInputsTest {
      protected:
        static constexpr int64_t now = 1800000000;
        static constexpr int64_t day = 86400;
        const EntitlementSnapshot free{.state = EntitlementSnapshot::State::Inactive, .offerEnabled = true};
        int nextId = 500;

        void Games(int count, int64_t from, int zeroBoost, int session = 0, int playlist = 11) {
            database::sqlite::Connection raw(db.GetRawDb(), false);
            if (session) raw.Execute(std::format("INSERT OR IGNORE INTO Sessions(id,account,started_at,ended_at) VALUES ({0},'Steam|hero',{1},{1}+7200);", session, from));
            for (int i = 0; i < count; ++i, ++nextId) {
                raw.Execute(std::format(R"(
                    INSERT INTO Matches(id,timestamp,match_guid,win,playlist_id,gamemode,our_score,their_score,session_id,result_pending)
                        VALUES ({0},datetime({1},'unixepoch'),'free-{0}',{0}%2,{4},'{5}',{0}%2*2,1,{2},0);
                    INSERT INTO MatchPlayers(match_id,primary_id,name,team) VALUES ({0},'Steam|hero','Hero',0);
                    INSERT INTO MatchAnalytics(match_id,format_version,data) VALUES ({0},1,'{{"v":1,"playSeconds":300,"players":[{{"id":"Steam|hero","team":0,"car":{{"sampledSeconds":300,"zeroBoostSeconds":{3}}}}}]}}');
                )",
                                        nextId, from + i * 600, session ? std::to_string(session) : "NULL", zeroBoost + i % 3,
                                        playlist, playlist == 11 ? "2v2" : "3v3"));
            }
        }
    };

    TEST_F(FreeCoachTest, KeepsOneReportForAWeekThenMovesToANewSession) {
        if (!ProEngine::Available()) GTEST_SKIP() << "Built without the Pro engine.";
        Games(20, now - 10 * day, 30);
        Games(5, now - day, 90, 50);
        const auto first = ProInputs::FreeCoach(db, free, account, now);
        ASSERT_FALSE(first.report.findings.empty());
        EXPECT_EQ(first.report.findings.front().id, "zero_boost");
        EXPECT_EQ(first.report.sessionMatches, 5);
        EXPECT_EQ(first.nextAtUnix, now + 7 * day);
        EXPECT_TRUE(first.report.recurring.empty());
        EXPECT_TRUE(first.report.practice.empty());

        Games(6, now + 2 * day, 150, 51);
        const auto same = ProInputs::FreeCoach(db, free, account, now + 7 * day - 1);
        EXPECT_EQ(same.report.sessionMatches, 5);
        EXPECT_EQ(same.sessionAtUnix, first.sessionAtUnix);
        const auto next = ProInputs::FreeCoach(db, free, account, now + 7 * day);
        ASSERT_FALSE(next.report.findings.empty());
        EXPECT_EQ(next.report.sessionMatches, 6);

        const auto idle = ProInputs::FreeCoach(db, free, account, now + 15 * day);
        EXPECT_TRUE(idle.report.findings.empty());
        EXPECT_FALSE(idle.hasSession);
    }

    TEST_F(FreeCoachTest, ChecksEveryPlaylistBeforeOlderSessionsAndKeepsTheIssuedPlaylist) {
        if (!ProEngine::Available()) GTEST_SKIP() << "Built without the Pro engine.";
        Games(20, now - 10 * day, 30);
        Games(5, now - 3 * day, 90, 49);
        Games(6, now - day, 90, 50, 13);
        Games(5, now - day + 3600, 150, 50);
        const auto first = ProInputs::FreeCoach(db, free, account, now);
        ASSERT_FALSE(first.report.findings.empty());
        EXPECT_EQ(first.sessionAtUnix, now - day + 6000);
        EXPECT_EQ(first.sessionId, 50);
        EXPECT_EQ(first.playlistId, 11);
        EXPECT_EQ(first.report.sessionMatches, 5);
        EXPECT_EQ(first.report.baselineMatches, 25);
        Games(20, now - 9 * day, 30, 0, 13);
        const auto reopened = ProInputs::FreeCoach(db, free, account, now + day);
        ASSERT_FALSE(reopened.report.findings.empty());
        EXPECT_EQ(reopened.report.sessionMatches, 5);
        EXPECT_EQ(reopened.sessionId, 50);
        EXPECT_EQ(reopened.playlistId, 11);
        EXPECT_EQ(reopened.report.baselineMatches, 25);
        EXPECT_EQ(reopened.nextAtUnix, now + 7 * day);
    }

    TEST_F(FreeCoachTest, MissingIssuedPlaylistDoesNotSubstituteAnotherReportMidweek) {
        if (!ProEngine::Available()) GTEST_SKIP() << "Built without the Pro engine.";
        Games(20, now - 10 * day, 30);
        Games(5, now - day, 90, 50);
        ASSERT_FALSE(ProInputs::FreeCoach(db, free, account, now).report.findings.empty());
        database::sqlite::Connection(db.GetRawDb(), false).Execute("UPDATE Matches SET result_pending=1 WHERE session_id=50;");
        Games(20, now - 9 * day, 30, 0, 13);
        Games(6, now - day + 3000, 90, 50, 13);
        Games(6, now + day, 150, 51);
        const auto missing = ProInputs::FreeCoach(db, free, account, now + 2 * day);
        EXPECT_TRUE(missing.report.findings.empty());
        EXPECT_EQ(missing.nextAtUnix, now + 7 * day);
        EXPECT_EQ(ProInputs::FreeCoach(db, free, account, now + 7 * day).sessionAtUnix, now + day + 3000);
    }

    TEST_F(FreeCoachTest, ShowsProgressForTheClosestPlaylistInTheLatestSession) {
        if (!ProEngine::Available()) GTEST_SKIP() << "Built without the Pro engine.";
        Games(20, now - 10 * day, 30);
        Games(6, now - day, 90, 50, 13);
        Games(4, now - day + 3600, 90, 50);
        const auto report = ProInputs::FreeCoach(db, free, account, now);
        EXPECT_TRUE(report.report.findings.empty());
        EXPECT_TRUE(report.hasSession);
        EXPECT_EQ(report.sessionId, 50);
        EXPECT_EQ(report.playlistId, 11);
        EXPECT_EQ(report.sessionMatches, 4);
        EXPECT_EQ(report.baselineMatches, 20);
    }

    TEST_F(FreeCoachTest, DoesNotIssueForAnotherAccountsSessionOnTheSamePc) {
        if (!ProEngine::Available()) GTEST_SKIP() << "Built without the Pro engine.";
        Games(20, now - 10 * day, 30);
        Games(5, now - day, 90, 50);
        database::sqlite::Connection(db.GetRawDb(), false).Execute("UPDATE Sessions SET account='Steam|other' WHERE id=50;");
        const auto report = ProInputs::FreeCoach(db, free, account, now);
        EXPECT_FALSE(report.hasSession);
        EXPECT_TRUE(report.report.findings.empty());
        EXPECT_EQ(report.nextAtUnix, 0);
    }

    TEST_F(FreeCoachTest, DoesNotSpendTheWeekWithoutFindings) {
        if (!ProEngine::Available()) GTEST_SKIP() << "Built without the Pro engine.";
        Games(20, now - 10 * day, 30);
        Games(4, now - 2 * day, 90, 50);
        const auto small = ProInputs::FreeCoach(db, free, account, now);
        EXPECT_TRUE(small.report.findings.empty());
        EXPECT_TRUE(small.hasSession);
        EXPECT_EQ(small.sessionMatches, 4);
        EXPECT_EQ(small.baselineMatches, 20);
        Games(5, now - day, 90, 51);
        EXPECT_FALSE(ProInputs::FreeCoach(db, free, account, now).report.findings.empty());
    }

    TEST_F(FreeCoachTest, NeedsTheOfferAndSurvivesAClockSetBack) {
        if (!ProEngine::Available()) GTEST_SKIP() << "Built without the Pro engine.";
        Games(20, now - 10 * day, 30);
        Games(5, now - 2 * day, 90, 50);
        for (const EntitlementSnapshot blocked : {EntitlementSnapshot{.state = EntitlementSnapshot::State::Inactive},
                                                  EntitlementSnapshot{.state = EntitlementSnapshot::State::Active, .offerEnabled = true}})
            EXPECT_TRUE(ProInputs::FreeCoach(db, blocked, account, now).report.findings.empty());
        EXPECT_EQ(ProInputs::FreeCoach(db, free, account, now).nextAtUnix, now + 7 * day);
        EXPECT_EQ(ProInputs::FreeCoach(db, free, account, now - day).nextAtUnix, now + 6 * day);
    }

    TEST_F(ProInputsTest, ReplayCoverageCountsRecentRankedGamesOnTheAccount) {
        database::sqlite::Connection(db.GetRawDb(), false).Execute(R"(
            UPDATE Matches SET timestamp=datetime('now','-1 day');
            UPDATE Matches SET timestamp=datetime('now','-31 days') WHERE id=1;
            UPDATE Matches SET playlist_id=2 WHERE id=2;
        )");
        EXPECT_EQ(ProInputs::Replays(db, account), (ReplayCoverage{4, 0}));
        MatchAnalytics analytics;
        analytics.players.push_back({.primaryId = account, .plays = ReplayPlays{.whiffs = 0}});
        database::sqlite::Connection connection(db.GetRawDb(), false);
        database::sqlite::Statement update(connection, "UPDATE MatchAnalytics SET data=?1 WHERE match_id=5;");
        update.Bind(1, MatchAnalyticsToJson(analytics).dump());
        update.Execute();
        EXPECT_EQ(ProInputs::Replays(db, account), (ReplayCoverage{4, 1}));
    }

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

        EXPECT_FALSE(ProInputs::CoachingRecord(input, {.locked = true, .sessionMatches = 2}));
        EXPECT_FALSE(ProInputs::CoachingRecord(input, {.locked = false, .sessionMatches = 2, .progress = "Needs more games"}));
        auto record = ProInputs::CoachingRecord(input, report);
        ASSERT_TRUE(record);
        ProInputs::LoadCoachingHistory(db, input);
        EXPECT_TRUE(input.saved.empty());

        ASSERT_TRUE(ProInputs::SaveShownCoaching(db, std::move(*record), 1700003000));
        ProInputs::LoadCoachingHistory(db, input);
        ASSERT_EQ(input.saved.size(), 1u);
        EXPECT_EQ(input.saved[0].firstMatchId, 4);
        EXPECT_EQ(input.saved[0].lastMatchAtUnix, 1700000600);
        EXPECT_EQ(input.saved[0].goalShownAtUnix, 1700003000);
        ASSERT_EQ(input.saved[0].findings.size(), 1u);
        EXPECT_EQ(input.saved[0].findings[0].practice, "Drill");

        database::sqlite::Connection(db.GetRawDb(), false).Execute(R"(
            INSERT INTO Matches(id,timestamp,match_guid,win,playlist_id,our_score,their_score,result_pending) VALUES
                (10,datetime(1700090000,'unixepoch'),'next-session',1,11,2,1,0);
            INSERT INTO MatchPlayers(match_id,primary_id,name,team) VALUES (10,'Steam|hero','Hero',0);
        )");
        report.findings.front().practice = "Changed";
        record = ProInputs::CoachingRecord(input, report);
        ASSERT_TRUE(record);
        EXPECT_FALSE(ProInputs::SaveShownCoaching(db, std::move(*record), 1700090100));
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
    }

    TEST_F(ProInputsTest, AnonymousOrUnresolvedTeammatesLeaveTheLineupUnknown) {
        database::sqlite::Connection(db.GetRawDb(), false).Execute(R"(
            INSERT INTO MatchPlayers(match_id,primary_id,name,team,is_opponent) VALUES
                (4,'Unknown|0','Unknown',1,1),(5,'Steam|unplaced','No team',NULL,NULL),
                (6,'Unknown|1','Opponent',1,1);
        )");
        const auto input = ProInputs::Duo(db, account);
        ASSERT_EQ(input.matches.size(), 6u);
        EXPECT_TRUE(input.matches[3].unknownLineup);
        EXPECT_TRUE(input.matches[4].unknownLineup);
        EXPECT_FALSE(input.matches[5].unknownLineup);
        ASSERT_EQ(input.matches[3].teammates.size(), 1u);
        EXPECT_EQ(input.matches[3].teammates.front().primaryId, "Steam|mate");
        ASSERT_EQ(input.matches[4].teammates.size(), 1u);
        EXPECT_EQ(input.matches[4].teammates.front().primaryId, "Steam|mate");
    }

    TEST(ProReportReuse, AccountHistoryEntitlementAndTimeWindowsInvalidateTheMatchList) {
        ProReportScope scope;
        constexpr int64_t hour = 500000 * 3600LL;
        ASSERT_TRUE(scope.Changed(account, 1, hour, hour));
        EXPECT_FALSE(scope.Changed(account, 1, hour, hour + 1));
        EXPECT_TRUE(scope.Changed("Steam|other", 1, hour, hour + 1));
        EXPECT_TRUE(scope.Changed(account, 1, hour, hour + 1));
        EXPECT_TRUE(scope.Changed(account, 2, hour, hour + 2));
        EXPECT_TRUE(scope.Changed(account, 2, hour + 3, hour + 3));
        EXPECT_FALSE(scope.Changed(account, 2, hour + 3, hour + 3599));
        EXPECT_TRUE(scope.Changed(account, 2, hour + 3, hour + 3600));
    }

    TEST(ProReportReuse, SortingTeammatesAndChangingPlaylistLeaveOtherReportsAlone) {
        ProReports displayed{.coach = ProReports::Session{7, 1700000000, 1700000600, 2, 11},
                             .duo = ProReports::Party{"games", "", 30},
                             .roadmap = 11,
                             .wrapped = 24,
                             .challenges = true,
                             .trends = true};
        auto requested = displayed;
        requested.duo->sort = "recent";
        EXPECT_EQ(requested.Missing(displayed), (ProReports{.duo = requested.duo}));
        requested = displayed;
        requested.coach->playlist = 13;
        EXPECT_EQ(requested.Missing(displayed), (ProReports{.coach = requested.coach}));
        requested = {.duo = displayed.duo};
        EXPECT_EQ(requested.Missing(displayed), ProReports{});
        requested.duo->days = 90;
        EXPECT_EQ(requested.Missing(displayed), requested);
    }

    TEST_F(ProInputsTest, UsesOnlyCoveredObservedChangesForTheAccountAndPlaylist) {
        using namespace database::repository;
        database::sqlite::Connection connection(db.GetRawDb(), false);
        connection.Execute(R"(
            UPDATE Matches SET rating_generation='test',rating_owner='Steam|hero',rating_order=id WHERE id IN (4,5);
            UPDATE MatchPlayers SET mmr_estimated=1 WHERE match_id=2;
        )");
        MatchRatingAttributions ratings(connection);
        MatchRatingAttribution measured{
            .ratingKey = "2v2", .segment = "test", .ordinal = 1, .coverage = RatingCoverage::Covered, .pre = {RatingSideState::Observed, 1240, RatingEvidence{"Tracker", 140000, 20, "2v2", 140000, 140000}}, .post = {RatingSideState::Observed, 1250, RatingEvidence{"Tracker", 155000, 21, "2v2", 150000, 150000}}};
        ratings.Insert(4, measured);
        measured.ordinal = 2;
        measured.pre = {RatingSideState::Estimated, 1260};
        measured.post = {RatingSideState::Estimated, 1270};
        ratings.Insert(5, measured);
        const auto history = ProInputs::Duo(db, account);
        ASSERT_EQ(history.matches.size(), 6u);
        EXPECT_FALSE(history.matches[0].mmr.measuredChange);
        EXPECT_TRUE(history.matches[1].mmr.mmrEstimated);
        EXPECT_EQ(history.matches[3].mmr.myMmr, 1250);
        EXPECT_EQ(history.matches[3].mmr.measuredChange, 10);
        EXPECT_FALSE(history.matches[4].mmr.measuredChange);
        EXPECT_EQ(history.matches[4].mmr.myMmr, 0);
    }

    TEST_F(ProInputsTest, SharedHistoryRequiresEveryTeammateOnTheAccountsTeam) {
        std::vector<MatchRow> rows;
        int total = 0;
        MatchQuery query{.account = account, .teammateIds = {"Steam|mate"}, .lineupPlaylistId = 11};
        db.QueryMatches(query, rows, total);
        ASSERT_EQ(total, 2);
        EXPECT_EQ(rows.back().matchId, 4);
        query.teammateIds.push_back("Steam|enemy");
        db.QueryMatches(query, rows, total);
        EXPECT_EQ(total, 0);
        query.lineupPlaylistId = 13;
        query.teammateIds.back() = "Steam|third";
        db.QueryMatches(query, rows, total);
        ASSERT_EQ(total, 1);
        EXPECT_EQ(rows.front().matchId, 6);
    }

    TEST_F(ProInputsTest, TrendsRetainPriorSeasonsAndWrappedUsesOnlyRequestedSeason) {
        const auto trends = ProInputs::Trends(db, account);
        ASSERT_EQ(trends.matches.size(), 6u);
        EXPECT_EQ(trends.matches[2].season, 23);
        EXPECT_EQ(trends.matches[3].season, 24);
        EXPECT_EQ(trends.matches[4].mmr.myMmr, 1105);
        EXPECT_EQ(trends.matches[5].mmr.myMmr, 1106);
        const auto history = ProInputs::Duo(db, account);
        const auto wrapped = ProInputs::Wrapped(db, history, 24);
        EXPECT_EQ(wrapped.summary.season.season, 24);
        ASSERT_EQ(wrapped.matches.size(), 3u);
        EXPECT_EQ(wrapped.matches.front().row.matchId, 4);
        EXPECT_EQ(wrapped.matches.back().row.matchId, 6);
        EXPECT_TRUE(ProInputs::Wrapped(db, history, 22).matches.empty());
        EXPECT_EQ(ProInputs::Wrapped(db, history, 23).matches.size(), 3u);
    }

    class ProChallengeInputsTest : public ProInputsTest {
      protected:
        void SetUp() override {
            if (!ProEngine::Available()) GTEST_SKIP() << "Built without the Pro engine.";
            ProInputsTest::SetUp();
        }

        void AddMatch(int id, int64_t at, int playlist, bool pending, const char* possession) {
            database::sqlite::Connection connection(db.GetRawDb(), false);
            database::sqlite::Statement match(connection, R"(
                INSERT INTO Matches(id,timestamp,match_guid,win,playlist_id,our_score,their_score,result_pending)
                VALUES (?1,datetime(?2,'unixepoch'),'g'||?1,1,?3,2,1,?4);
            )");
            match.Bind(1, id);
            match.Bind(2, at);
            match.Bind(3, playlist);
            match.Bind(4, pending ? 1 : 0);
            match.Step();
            database::sqlite::Statement player(connection, "INSERT INTO MatchPlayers(match_id,primary_id,name,team) VALUES (?1,'Steam|hero','Hero',0);");
            player.Bind(1, id);
            player.Step();
            if (!possession) return;
            database::sqlite::Statement analytics(connection, "INSERT INTO MatchAnalytics(match_id,format_version,data) VALUES (?1,1,?2);");
            analytics.Bind(1, id);
            analytics.Bind(2, std::string(R"({"v":1,"playSeconds":300,"possession":)") + possession + "}");
            analytics.Step();
        }
    };

    TEST_F(ProChallengeInputsTest, RecordsFirstMeasuredGamesThenFinishes) {
        database::sqlite::Connection connection(db.GetRawDb(), false);
        const auto id = database::repository::ProProgressRepository::StartChallenge(
            connection, {.account = account, .playlistId = 11, .metric = "possession", .target = 55, .baseline = 48, .baselineMatches = 30, .higherIsBetter = true, .games = 5, .sourceFinding = "possession", .startedAtUnix = 1700001000});
        ASSERT_TRUE(id);

        AddMatch(20, 1700001100, 11, false, "[180,120]");
        AddMatch(21, 1700001150, 11, false, nullptr);
        auto state = ProInputs::SyncChallenge(db, account);
        ASSERT_TRUE(state);
        EXPECT_EQ(state->progress.status, ProProgress::ChallengeStatus::Active);
        EXPECT_EQ(state->progress.played, 1);
        EXPECT_EQ(state->progress.remaining, 4);
        EXPECT_EQ(state->recorded, 1);
        EXPECT_TRUE(ProInputs::SyncChallenge(db, "Steam|mate") == std::nullopt);

        AddMatch(22, 1700001200, 11, true, "[300,0]");
        AddMatch(23, 1700001250, 13, false, "[300,0]");
        AddMatch(24, 1700001300, 11, false, "[120,180]");
        for (int i = 25; i < 28; ++i)
            AddMatch(i, 1700001300 + (i - 24) * 100, 11, false, "[120,180]");
        AddMatch(28, 1700001800, 11, false, "[300,0]");
        state = ProInputs::SyncChallenge(db, account);
        ASSERT_TRUE(state);
        ASSERT_EQ(state->matches.size(), 5u);
        EXPECT_EQ(state->matches[0].matchId, 20);
        EXPECT_TRUE(state->matches[0].met);
        EXPECT_EQ(state->matches[1].matchId, 24);
        EXPECT_FALSE(state->matches[1].met);
        EXPECT_EQ(state->matches[4].matchId, 27);
        EXPECT_EQ(state->recorded, 4);
        EXPECT_EQ(state->progress.status, ProProgress::ChallengeStatus::Failed);
        EXPECT_EQ(state->challenge.status, ProProgress::ChallengeStatus::Failed);
        EXPECT_TRUE(state->challenge.endedAtUnix);
        EXPECT_FALSE(ProInputs::SyncChallenge(db, account));
        EXPECT_FALSE(database::repository::ProProgressRepository::GetActiveChallenge(connection, account));
    }

    TEST_F(ProInputsTest, RankGoalIsSavedPerPlaylistAndClears) {
        EXPECT_FALSE(ProInputs::Roadmap(db, account, 11, {}).targetTier);
        ASSERT_TRUE(ProInputs::SetRankGoal(db, account, 11, 19));
        const auto matches = ProInputs::Trends(db, account).matches;
        const auto input = ProInputs::Roadmap(db, account, 11, matches);
        EXPECT_EQ(input.targetTier, 19);
        EXPECT_FALSE(ProInputs::Roadmap(db, account, 13, matches).targetTier);
        EXPECT_FALSE(ProInputs::Roadmap(db, "Steam|mate", 11, matches).targetTier);
        ASSERT_FALSE(input.matches.empty());
        EXPECT_TRUE(std::all_of(input.matches.begin(), input.matches.end(), [](const auto& m) { return m.row.playlistId == 11; }));
        ASSERT_TRUE(ProInputs::SetRankGoal(db, account, 11, 0));
        EXPECT_FALSE(ProInputs::Roadmap(db, account, 11, matches).targetTier);
    }

    TEST(ProInputsRoadmap, DefaultsToTheMostPlayedRecentRankedPlaylist) {
        const int64_t now = std::time(nullptr);
        std::vector<ProEngine::Match> matches(6);
        for (size_t i = 0; i < matches.size(); ++i) {
            matches[i].row.timestampUnix = now - 3600;
            matches[i].row.playlistId = i < 2 ? 11 : i < 5 ? 13
                                                           : 6;
        }
        EXPECT_EQ(ProInputs::DefaultRoadmapPlaylist(matches), 13);
        for (auto& m : matches)
            m.row.timestampUnix = now - 100 * 86400;
        EXPECT_EQ(ProInputs::DefaultRoadmapPlaylist(matches), 11);
    }

    TEST_F(ProChallengeInputsTest, StartNeedsNoActiveChallengeAndEnoughHistory) {
        const EntitlementSnapshot pro{.state = EntitlementSnapshot::State::Active, .checkedAtUnix = static_cast<int64_t>(std::time(nullptr))};
        database::sqlite::Connection connection(db.GetRawDb(), false);
        ASSERT_TRUE(database::repository::ProProgressRepository::StartChallenge(
            connection, {.account = account, .playlistId = 11, .metric = "zero_boost", .target = 8, .baseline = 10, .games = 5, .startedAtUnix = 1700001000}));

        auto plan = ProInputs::StartChallenge(db, pro, account, "zero_boost", 11, 5);
        EXPECT_FALSE(plan.challenge);
        EXPECT_EQ(plan.unavailableReason, "Finish or cancel your current challenge first.");

        EXPECT_TRUE(ProInputs::CancelChallenge(db, account));
        EXPECT_FALSE(ProInputs::CancelChallenge(db, account));
        plan = ProInputs::StartChallenge(db, pro, account, "zero_boost", 11, 5);
        EXPECT_FALSE(plan.challenge);
        EXPECT_NE(plan.unavailableReason.find("You have 0"), std::string::npos) << plan.unavailableReason;
        const auto history = database::repository::ProProgressRepository::ListChallenges(connection, account, 10);
        ASSERT_EQ(history.size(), 1u);
        EXPECT_EQ(history[0].status, ProProgress::ChallengeStatus::Cancelled);
    }
}
