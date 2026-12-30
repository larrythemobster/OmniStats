#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include "core/game/ReplayBoost.hpp"
#include "utils/Env.hpp"

#include <algorithm>
#include <fstream>
#include <numeric>
#include <iterator>
#include <vector>

namespace {
    PlayerAnalytics Player(std::string id, std::string name, int team, bool car) {
        PlayerAnalytics p;
        p.primaryId = std::move(id);
        p.name = std::move(name);
        p.team = team;
        if (car) {
            p.car.emplace();
            p.car->bigPads = 9;
            p.car->smallPads = 40;
        }
        return p;
    }

    ReplayBoostReport Report() {
        std::string error;
        auto report = ParseReplayBoostJson(R"({"match_guid":"ABC","players":[
            {"name":"Me","team":0,"platform":"Epic","id":"me1","big":4,"small":11,"stolen_big":1,"stolen_small":3},
            {"name":"Mate","team":0,"platform":"","id":"","big":6,"small":8,"stolen_big":2,"stolen_small":0},
            {"name":"Twin","team":1,"platform":"Steam","id":"765","big":1,"small":2,"stolen_big":0,"stolen_small":0}]})",
                                           error);
        EXPECT_TRUE(report) << error;
        return *report;
    }
}

TEST(ReplayBoost, ReplacesEstimatesOnlyForPlayersWithCarTelemetry) {
    MatchAnalytics a;
    a.players = {Player("Epic|me1|0", "Renamed", 0, true), Player("Steam|2|0", "Mate", 0, true), Player("Steam|765|0", "Twin", 1, false)};
    EXPECT_EQ(ApplyReplayBoost(a, Report()), 3);
    const auto& me = *a.players[0].car;
    EXPECT_TRUE(me.padsFromPickupEvents);
    EXPECT_EQ(me.bigPads, 4);
    EXPECT_EQ(me.smallPads, 11);
    EXPECT_EQ(me.stolenBigPads, 1);
    EXPECT_EQ(me.stolenSmallPads, 3);
    EXPECT_EQ(a.players[1].car->bigPads, 6);
    EXPECT_FALSE(a.players[2].car);
    EXPECT_EQ(a.players[2].replayPickups, 3);
    EXPECT_FALSE(a.players[2].inferredPickups.has_value());
}

TEST(ReplayBoost, LeavesAmbiguousOrUnknownPlayersEstimated) {
    auto report = Report();
    report.players.push_back(report.players[1]);
    MatchAnalytics a;
    a.players = {Player("Steam|2|0", "Mate", 0, true), Player("Epic|other|0", "Me", 1, true)};
    EXPECT_EQ(ApplyReplayBoost(a, report), 0);
    EXPECT_FALSE(a.players[0].car->padsFromPickupEvents);
    EXPECT_EQ(a.players[0].car->bigPads, 9);
}

TEST(ReplayBoost, NeverSharesAReplayRowBetweenSameNameTeammates) {
    MatchAnalytics a;
    a.players = {Player("Epic|left|0", "Mate", 0, true), Player("Steam|2|0", "Mate", 0, true)};
    auto report = Report();
    report.players[1].plays.emplace().whiffs = 2;
    EXPECT_EQ(ApplyReplayBoost(a, report), 0);
    for (const auto& player : a.players) {
        EXPECT_EQ(player.car->bigPads, 9);
        EXPECT_FALSE(player.replayPickups);
        EXPECT_FALSE(player.plays);
    }
}

TEST(ReplayBoost, ReservesAccountsBeforeMatchingRemainingNamesRegardlessOfOrder) {
    auto report = Report();
    report.players[0].name = "Mate";
    for (int order = 0; order < 2; ++order) {
        MatchAnalytics a;
        a.players = {Player("Epic|me10|0", "Mate", 0, true), Player("Epic|me1|0", "Mate", 0, true)};
        if (order) {
            std::reverse(a.players.begin(), a.players.end());
            std::reverse(report.players.begin(), report.players.end());
        }
        EXPECT_EQ(ApplyReplayBoost(a, report), 2);
        EXPECT_EQ(a.FindPlayer("Epic|me1|0")->car->bigPads, 4);
        EXPECT_EQ(a.FindPlayer("Epic|me10|0")->car->bigPads, 6);
    }
}

TEST(ReplayBoost, AmbiguousAccountIdsCannotFallBackToNames) {
    MatchAnalytics a;
    a.players = {Player("Epic|me1|0", "Me", 0, true), Player("Epic|me1|1", "Mate", 0, true)};
    auto report = Report();
    EXPECT_EQ(ApplyReplayBoost(a, report), 0);
    a.players.pop_back();
    report.players.push_back(report.players.front());
    report.players.back().name = "Renamed";
    EXPECT_EQ(ApplyReplayBoost(a, report), 0);
    EXPECT_FALSE(a.players.front().car->padsFromPickupEvents);
}

TEST(ReplayBoost, ReanalysisDropsUnverifiableReplayStatsWithoutErasingLiveTelemetry) {
    MatchAnalytics a;
    a.players = {Player("Steam|2|0", "Mate", 0, true)};
    auto report = Report();
    report.players[1].plays.emplace().whiffs = 5;
    report.players[1].positioning.emplace().trackedSeconds = 140;
    a.players[0].car->sampledSeconds = 120;
    ASSERT_EQ(ApplyReplayBoost(a, report), 1);
    a.players.push_back(Player("Epic|other|0", "Mate", 0, true));
    EXPECT_EQ(ApplyReplayBoost(a, report), 1);
    const auto restored = MatchAnalyticsFromJson(MatchAnalyticsToJson(a));
    ASSERT_TRUE(restored);
    const auto& player = restored->players.front();
    EXPECT_FALSE(player.plays);
    EXPECT_FALSE(player.positioning);
    EXPECT_FALSE(player.replayPickups);
    ASSERT_TRUE(player.car);
    EXPECT_FALSE(player.car->padsFromPickupEvents);
    EXPECT_TRUE(player.car->padsUnavailable);
    EXPECT_FLOAT_EQ(player.car->sampledSeconds, 120);
    EXPECT_FALSE(restored->players.back().car->padsUnavailable);
}

TEST(ReplayBoost, KeepsInferredCountsAndUnmappedPickupsWithoutLiveCarData) {
    std::string error;
    auto report = ParseReplayBoostJson(R"({"pads":[[0,1024,0]],"players":[
        {"name":"Me","team":0,"big":1,"small":2,"inferred":1,"pad_taken":[2]},
        {"name":"Mate","team":0,"big":0,"small":1,"inferred":0,"pad_taken":[0]}]})",
                                       error);
    ASSERT_TRUE(report) << error;
    MatchAnalytics a;
    a.players = {Player("Epic|me|0", "Me", 0, false), Player("Steam|2|0", "Mate", 0, true)};
    ASSERT_EQ(ApplyReplayBoost(a, *report), 2);
    const auto restored = MatchAnalyticsFromJson(MatchAnalyticsToJson(a));
    ASSERT_TRUE(restored);
    EXPECT_EQ(restored->players[0].replayPickups, 3);
    EXPECT_EQ(restored->players[0].inferredPickups, 1);
    EXPECT_EQ(restored->players[0].padsTaken, std::vector<int>{2});
    EXPECT_FALSE(restored->players[0].car);
    EXPECT_EQ(restored->players[1].replayPickups, 1);
    EXPECT_EQ(restored->players[1].inferredPickups, 0);
    EXPECT_EQ(restored->players[1].padsTaken, std::vector<int>{0});
}

TEST(ReplayBoost, StoresPadMapForEveryMatchedPlayer) {
    std::string error;
    const auto report = ParseReplayBoostJson(R"({"match_guid":"ABC","pads":[[-3072,-4096,1],[0,1024,0]],"players":[
        {"name":"Me","team":0,"platform":"Epic","id":"me1","big":1,"small":1,"stolen_big":0,"stolen_small":1,"pad_taken":[1,1]},
        {"name":"Opp","team":1,"platform":"Steam","id":"9","big":2,"small":0,"stolen_big":0,"stolen_small":0,"pad_taken":[2,0]},
        {"name":"Odd","team":1,"platform":"","id":"","big":0,"small":0,"stolen_big":0,"stolen_small":0,"pad_taken":[1,2,3]}]})",
                                             error);
    ASSERT_TRUE(report) << error;
    ASSERT_EQ(report->pads.size(), 2u);
    EXPECT_TRUE(report->pads[0].big);
    EXPECT_FLOAT_EQ(report->pads[1].y, 1024.0f);
    EXPECT_TRUE(report->players[2].padsTaken.empty());

    MatchAnalytics a;
    a.players = {Player("Epic|me1|0", "Me", 0, true), Player("Steam|9|0", "Opp", 1, false), Player("Epic|odd|0", "Odd", 1, false)};
    EXPECT_EQ(ApplyReplayBoost(a, *report), 2);
    ASSERT_EQ(a.boostPads.size(), 2u);
    EXPECT_EQ(a.players[0].padsTaken, (std::vector<int>{1, 1}));
    EXPECT_EQ(a.players[1].padsTaken, (std::vector<int>{2, 0}));
    EXPECT_FALSE(a.players[1].car);
    EXPECT_TRUE(a.players[2].padsTaken.empty());

    const auto restored = MatchAnalyticsFromJson(MatchAnalyticsToJson(a));
    ASSERT_TRUE(restored);
    ASSERT_EQ(restored->boostPads.size(), 2u);
    EXPECT_TRUE(restored->boostPads[0].big);
    EXPECT_EQ(restored->players[0].padsTaken, (std::vector<int>{1, 1}));
    EXPECT_EQ(restored->players[1].padsTaken, (std::vector<int>{2, 0}));
}

TEST(ReplayBoost, MatchesPositioningWithoutCarTelemetryAndPreservesMissingMeasurements) {
    std::string error;
    const auto report = ParseReplayBoostJson(R"({"players":[
        {"name":"Mate","team":0,"positioning":{
            "trackedSeconds":60.25,"avgTeammateDistance":2400,"avgBallDistance":1500,
            "mostBackSeconds":10,"mostForwardSeconds":20,"midRoleSeconds":30.25,
            "thirdSeconds":[16,24.25,20],"behindBallSeconds":25,"levelWithBallSeconds":5,
            "inFrontOfBallSeconds":30.25,"shadowDefenseSeconds":9,"closestToBallTeamSeconds":19,
            "rotationSeconds":55,"firstManSeconds":18,"secondManSeconds":21,
            "thirdManSeconds":14,"ambiguousRoleSeconds":2,"becameFirstManCount":7}},
        {"name":"Opp","team":1,"platform":"Steam","id":"9","positioning":{"trackedSeconds":40,"avgBallDistance":1100}},
        {"name":"Old","team":1},{"name":"Idle","team":1,"positioning":{"trackedSeconds":0}}]})",
                                             error);
    ASSERT_TRUE(report) << error;
    ASSERT_EQ(report->players.size(), 4u);
    EXPECT_FALSE(report->players[2].positioning);
    EXPECT_FALSE(report->players[3].positioning);

    MatchAnalytics a;
    a.players = {Player("Steam|9|0", "Renamed", 1, false), Player("Epic|2|0", "Mate", 0, false),
                 Player("Epic|3|0", "Mate", 1, false)};
    EXPECT_EQ(ApplyReplayBoost(a, *report), 2);
    const auto doc = MatchAnalyticsToJson(a);
    EXPECT_FALSE(doc["players"][0]["positioning"].contains("avgTeammateDistance"));
    EXPECT_FALSE(doc["players"][0]["positioning"].contains("rotationSeconds"));
    EXPECT_FALSE(doc["players"][2].contains("positioning"));
    const auto restored = MatchAnalyticsFromJson(doc);
    ASSERT_TRUE(restored);
    ASSERT_EQ(restored->players.size(), 3u);
    EXPECT_FALSE(restored->players[2].positioning);
    ASSERT_TRUE(restored->players[0].positioning);
    EXPECT_FALSE(restored->players[0].positioning->avgTeammateDistance);
    EXPECT_FLOAT_EQ(restored->players[0].positioning->avgBallDistance, 1100);
    ASSERT_TRUE(restored->players[1].positioning);
    const auto& p = *restored->players[1].positioning;
    EXPECT_FLOAT_EQ(p.trackedSeconds, 60.25f);
    EXPECT_EQ(p.avgTeammateDistance, 2400.0f);
    EXPECT_FLOAT_EQ(p.avgBallDistance, 1500);
    EXPECT_FLOAT_EQ(p.mostBackSeconds, 10);
    EXPECT_FLOAT_EQ(p.mostForwardSeconds, 20);
    EXPECT_FLOAT_EQ(p.midRoleSeconds, 30.25f);
    EXPECT_EQ(p.thirdSeconds, (std::array<float, 3>{16, 24.25f, 20}));
    EXPECT_FLOAT_EQ(p.behindBallSeconds, 25);
    EXPECT_FLOAT_EQ(p.levelWithBallSeconds, 5);
    EXPECT_FLOAT_EQ(p.inFrontOfBallSeconds, 30.25f);
    EXPECT_FLOAT_EQ(p.shadowDefenseSeconds, 9);
    EXPECT_FLOAT_EQ(p.closestToBallTeamSeconds, 19);
    EXPECT_FLOAT_EQ(p.rotationSeconds, 55);
    EXPECT_FLOAT_EQ(p.firstManSeconds, 18);
    EXPECT_FLOAT_EQ(p.secondManSeconds, 21);
    EXPECT_FLOAT_EQ(p.thirdManSeconds, 14);
    EXPECT_FLOAT_EQ(p.ambiguousRoleSeconds, 2);
    EXPECT_EQ(p.becameFirstManCount, 7);
}

TEST(ReplayBoost, StoresPlaysAndKeepsMissingCountsDistinctFromZero) {
    std::string error;
    const auto report = ParseReplayBoostJson(R"({"players":[
        {"name":"Me","team":1,"plays":{"whiffs":0,"beatenToBall":3,"fiftyWins":4,"fiftyLosses":2,
            "kickoffs":[{"spawn":"diagonal","approach":"speed_flip","outcome":"win"}],
            "goalsAgainst":[{"t":61.24,"x":-812,"y":4100,"ballX":300,"ballY":2900,"lastBack":true,"aheadOfBall":false,"teamAhead":false,"boost":12,"f":1500,"c":239},
                            {"t":90,"x":1,"y":2,"ballX":3,"ballY":4,"lastBack":false,"aheadOfBall":true,"teamAhead":true}],
            "moments":[{"k":"whiff","f":2806,"c":220},{"k":"commit_missed","f":9000,"c":14,"ot":true},{"k":"no clock"}]}},
        {"name":"Old","team":0}]})",
                                             error);
    ASSERT_TRUE(report) << error;
    MatchAnalytics a;
    a.players = {Player("Epic|1|0", "Me", 1, false), Player("Epic|2|0", "Old", 0, false)};
    EXPECT_EQ(ApplyReplayBoost(a, *report), 1);
    const auto restored = MatchAnalyticsFromJson(MatchAnalyticsToJson(a));
    ASSERT_TRUE(restored);
    EXPECT_FALSE(restored->players[1].plays);
    ASSERT_TRUE(restored->players[0].plays);
    const auto& plays = *restored->players[0].plays;
    EXPECT_EQ(plays.whiffs, 0);
    EXPECT_EQ(plays.beatenToBall, 3);
    EXPECT_EQ(plays.fiftyWins, 4);
    EXPECT_FALSE(plays.doubleCommits);
    EXPECT_FALSE(plays.flicks);
    ASSERT_TRUE(plays.kickoffs);
    ASSERT_EQ(plays.kickoffs->size(), 1u);
    EXPECT_EQ(plays.kickoffs->front().approach, "speed_flip");
    ASSERT_TRUE(plays.goalsAgainst);
    ASSERT_EQ(plays.goalsAgainst->size(), 2u);
    const auto& goal = plays.goalsAgainst->front();
    EXPECT_FLOAT_EQ(goal.seconds, 61.2f);
    EXPECT_FLOAT_EQ(goal.y, 4100);
    EXPECT_EQ(goal.lastBack, true);
    EXPECT_EQ(goal.teamAhead, false);
    EXPECT_FALSE(goal.atGoal.has_value());
    EXPECT_EQ(goal.boost, 12.0f);
    EXPECT_FALSE(plays.goalsAgainst->back().boost);
    EXPECT_EQ(plays.goalsAgainst->back().teamAhead, true);
    EXPECT_EQ(goal.at, (ReplayClock{1500, 239}));
    EXPECT_FALSE(plays.goalsAgainst->back().at);
    ASSERT_EQ(plays.moments.size(), 2u);
    EXPECT_EQ(plays.moments[0].kind, "whiff");
    EXPECT_EQ(plays.moments[1].at, (ReplayClock{9000, 14, true}));
}

TEST(ReplayBoost, PreservesUnknownTeamDepthSnapshotSourceAndWhiffTags) {
    std::string error;
    const auto report = ParseReplayBoostJson(R"({"players":[{"name":"Me","team":0,"plays":{
        "goalsAgainst":[{"t":10,"x":1,"y":2,"ballX":3,"ballY":4,"aheadOfBall":true,"atGoal":true},
                        {"t":22,"x":3,"y":2,"ballX":1,"ballY":4,"lastBack":false,"teamAhead":false,"atGoal":false}],
        "moments":[{"k":"commit_missed","whiff":true,"f":55,"c":290}]}}]})",
                                             error);
    ASSERT_TRUE(report) << error;
    MatchAnalytics a;
    a.players = {Player("Epic|me|0", "Me", 0, false)};
    ASSERT_EQ(ApplyReplayBoost(a, *report), 1);
    const auto restored = MatchAnalyticsFromJson(MatchAnalyticsToJson(a));
    ASSERT_TRUE(restored && restored->players.front().plays);
    const auto& plays = *restored->players.front().plays;
    ASSERT_TRUE(plays.goalsAgainst);
    ASSERT_EQ(plays.goalsAgainst->size(), 2u);
    const auto& goal = plays.goalsAgainst->front();
    EXPECT_EQ(goal.atGoal, true);
    EXPECT_FALSE(goal.teamAhead.has_value());
    EXPECT_FALSE(goal.lastBack.has_value());
    EXPECT_TRUE(goal.aheadOfBall);
    const auto& shot = plays.goalsAgainst->back();
    EXPECT_EQ(shot.atGoal, false);
    EXPECT_EQ(shot.teamAhead, false);
    EXPECT_EQ(shot.lastBack, false);
    ASSERT_EQ(plays.moments.size(), 1u);
    EXPECT_EQ(plays.moments.front().kind, "commit_missed");
    EXPECT_TRUE(plays.moments.front().whiff);
}

TEST(ReplayBoost, LoadsPrePositioningAnalytics) {
    const auto restored = MatchAnalyticsFromJson(nlohmann::json::parse(R"({"v":1,"players":[{"id":"old","hits":4}]})"));
    ASSERT_TRUE(restored);
    ASSERT_EQ(restored->players.size(), 1u);
    EXPECT_EQ(restored->players.front().hits, 4);
    EXPECT_FALSE(restored->players.front().positioning);
}

TEST(ReplayBoost, ReportsParserErrorsAndRejectsGarbage) {
    std::string error;
    EXPECT_FALSE(ParseReplayBoostJson(R"({"error":"parse: bad crc"})", error));
    EXPECT_EQ(error, "parse: bad crc");
    EXPECT_FALSE(ParseReplayBoostJson(R"({"match_guid":"incomplete","players":[]})", error));
    EXPECT_NE(error.find("player"), std::string::npos);
    const unsigned char junk[] = {1, 2, 3, 4};
    EXPECT_FALSE(AnalyzeReplayBoost(junk, error));
    EXPECT_FALSE(error.empty());
    error.clear();
    EXPECT_FALSE(ReadReplayMatchGuid(junk, error));
    EXPECT_FALSE(error.empty());
}

TEST(ReplayBoost, ReadsARealReplayWhenProvided) {
    const auto path = Env::Get("OMNISTATS_TEST_REPLAY");
    if (!path || path->empty()) GTEST_SKIP() << "Set OMNISTATS_TEST_REPLAY to a .replay file.";
    std::ifstream in(*path, std::ios::binary);
    const std::vector<unsigned char> bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    std::string error;
    const auto report = AnalyzeReplayBoost(bytes, error);
    ASSERT_TRUE(report) << error;
    EXPECT_EQ(report->matchGuid.size(), 32u);
    ASSERT_GE(report->players.size(), 2u);
    EXPECT_EQ(ReadReplayMatchGuid(bytes, error), report->matchGuid);
    ASSERT_EQ(report->pads.size(), 34u);
    EXPECT_EQ(std::count_if(report->pads.begin(), report->pads.end(), [](const BoostPad& p) { return p.big; }), 6);
    int pads = 0;
    int tracked = 0;
    for (const auto& p : report->players) {
        pads += p.bigPads + p.smallPads;
        ASSERT_EQ(p.padsTaken.size(), 34u);
        const int mapped = std::accumulate(p.padsTaken.begin(), p.padsTaken.end(), 0);
        EXPECT_LE(mapped, p.bigPads + p.smallPads);
        ASSERT_TRUE(p.inferredPickups);
        EXPECT_LE(*p.inferredPickups, mapped);
        if (!p.positioning) continue;
        const auto& pos = *p.positioning;
        const auto thirds = std::accumulate(pos.thirdSeconds.begin(), pos.thirdSeconds.end(), 0.0f);
        const auto roles = pos.firstManSeconds + pos.secondManSeconds + pos.thirdManSeconds;
        EXPECT_GT(pos.trackedSeconds, 0);
        if (report->players.size() == 2 && report->players.front().team != report->players.back().team) {
            EXPECT_FALSE(pos.avgTeammateDistance);
            EXPECT_FLOAT_EQ(pos.rotationSeconds, 0);
        }
        EXPECT_NEAR(thirds, pos.trackedSeconds, 0.1f);
        EXPECT_NEAR(roles + pos.ambiguousRoleSeconds, pos.rotationSeconds, 0.1f);
        const auto key = "player" + std::to_string(++tracked);
        RecordProperty(key + "Thirds", std::to_string(thirds) + "/" + std::to_string(pos.trackedSeconds));
        RecordProperty(key + "Roles", std::to_string(roles) + "+" + std::to_string(pos.ambiguousRoleSeconds) + "/" + std::to_string(pos.rotationSeconds));
    }
    EXPECT_GT(pads, 0);
    EXPECT_GT(tracked, 0);
}
