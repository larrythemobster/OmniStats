#include <gtest/gtest.h>

#include "core/game/ReplayBoost.hpp"
#include "utils/Env.hpp"

#include <fstream>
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
    EXPECT_EQ(ApplyReplayBoost(a, Report()), 2);
    const auto& me = *a.players[0].car;
    EXPECT_TRUE(me.padsFromPickupEvents);
    EXPECT_EQ(me.bigPads, 4);
    EXPECT_EQ(me.smallPads, 11);
    EXPECT_EQ(me.stolenBigPads, 1);
    EXPECT_EQ(me.stolenSmallPads, 3);
    EXPECT_EQ(a.players[1].car->bigPads, 6);
    EXPECT_FALSE(a.players[2].car);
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

TEST(ReplayBoost, ReportsParserErrorsAndRejectsGarbage) {
    std::string error;
    EXPECT_FALSE(ParseReplayBoostJson(R"({"error":"parse: bad crc"})", error));
    EXPECT_EQ(error, "parse: bad crc");
    const unsigned char junk[] = {1, 2, 3, 4};
    EXPECT_FALSE(AnalyzeReplayBoost(junk, error));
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
    int pads = 0;
    for (const auto& p : report->players)
        pads += p.bigPads + p.smallPads;
    EXPECT_GT(pads, 0);
}
