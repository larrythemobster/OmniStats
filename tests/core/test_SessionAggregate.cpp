#include <gtest/gtest.h>
#include <type_traits>
#include "core/reducer/TelemetryReducerDetail.hpp"
#include "core/state/SessionAggregate.hpp"

TEST(SessionAggregateTest, AllFieldKindsAndUnknownAreIndependent) {
    OrdinaryMatchInput first;
    OrdinaryMatchInput second;
    ForEachOrdinaryField([&](const char*, auto member, auto, OrdinaryFoldKind) {
        using Value = std::remove_cvref_t<decltype(*(first.*member))>;
        first.*member = static_cast<Value>(2);
        second.*member = static_cast<Value>(3);
    });
    SessionTotals totals;
    std::set<std::string, std::less<>> unknownFields;
    SessionAggregate::Add(first, totals, unknownFields);
    SessionAggregate::Add(second, totals, unknownFields);
    EXPECT_TRUE(unknownFields.empty());
    ForEachOrdinaryField([&](const char* name, auto, auto output, OrdinaryFoldKind kind) {
        SCOPED_TRACE(name);
        const int expected = kind == OrdinaryFoldKind::Sum ? 5 : kind == OrdinaryFoldKind::Maximum ? 3
                                                                                                   : 2;
        EXPECT_EQ(totals.*output, expected);
    });

    first.goals.reset();
    first.maxBallSpeedSelf.reset();
    first.fastestGoalTimeSelf.reset();
    SessionAggregate::Add(first, totals, unknownFields);
    SessionAggregate::Add(second, totals, unknownFields);
    EXPECT_EQ(unknownFields.size(), 3u);
    EXPECT_TRUE(unknownFields.contains("goals"));
    EXPECT_TRUE(unknownFields.contains("maxBallSpeedSelf"));
    EXPECT_TRUE(unknownFields.contains("fastestGoalTimeSelf"));
    EXPECT_EQ(totals.goals, 0);
    EXPECT_EQ(totals.maxBallSpeedSelf, 0);
    EXPECT_EQ(totals.fastestGoalTimeSelf, 0);
    EXPECT_EQ(totals.saves, 10);
}

TEST(SessionAggregateTest, NoObservationIsKnownAndMinimumIgnoresZero) {
    OrdinaryMatchInput first;
    first.maxGoalSpeedSelf = first.fastestGoalTimeSelf = 0.0f;
    OrdinaryMatchInput second = first;
    second.fastestGoalTimeSelf = 4.0f;
    SessionTotals totals;
    std::set<std::string, std::less<>> unknownFields;
    SessionAggregate::Add(first, totals, unknownFields);
    EXPECT_FALSE(unknownFields.contains("fastestGoalTimeSelf"));
    EXPECT_EQ(totals.fastestGoalTimeSelf, 0);
    SessionAggregate::Add(second, totals, unknownFields);
    SessionAggregate::Add(first, totals, unknownFields);
    EXPECT_EQ(totals.fastestGoalTimeSelf, 4);
    EXPECT_FALSE(unknownFields.contains("maxGoalSpeedSelf"));
    EXPECT_EQ(totals.maxGoalSpeedSelf, 0);
}

TEST(SessionAggregateTest, ParticipationIsClampedPerMatchAndDuelIsExcluded) {
    OrdinaryMatchInput first;
    first.goals = 5;
    first.assists = 0;
    first.SetParticipation("2v2", 2);
    OrdinaryMatchInput second;
    second.goals = second.assists = 0;
    second.SetParticipation("casual", 4);
    OrdinaryMatchInput duel;
    duel.SetParticipation("1v1", std::nullopt);
    SessionTotals totals;
    std::set<std::string, std::less<>> unknownFields;
    SessionAggregate::Add(first, totals, unknownFields);
    SessionAggregate::Add(second, totals, unknownFields);
    SessionAggregate::Add(duel, totals, unknownFields);
    EXPECT_EQ(totals.teamGoals, 6);
    EXPECT_EQ(totals.goalParticipations, 2);
    EXPECT_FALSE(unknownFields.contains("goalParticipations"));
    EXPECT_TRUE(unknownFields.contains("goals"));
}

TEST(SessionAggregateTest, LiveParticipationPreservesTeamScoreEdgeCases) {
    struct Case {
        const char* mode;
        int myTeam;
        std::array<int, 2> score;
        int rosterGoals;
        int selfGoals;
        int selfAssists;
        int expectedTeamGoals;
        int expectedParticipation;
    };
    const Case cases[] = {
        {"2v2", 0, {-2, 9}, 5, 4, 1, 3, 3},
        {"2v2", 1, {9, -6}, 5, 4, 1, 0, 0},
        {"2v2", -1, {8, 9}, 4, 2, 1, 4, 3},
        {"2v2", 2, {8, 9}, 0, 2, 1, 0, 0},
        {"1v1", 0, {7, 9}, 5, 4, 1, 0, 0},
        {"2v2", 1, {9, 0}, 5, 2, 1, 5, 3},
        {"2v2", 0, {2, 9}, 5, 4, 1, 2, 2},
        {"casual", 0, {3, 9}, 5, -2, 1, 3, 0},
    };
    for (const auto& c : cases) {
        SCOPED_TRACE(::testing::Message() << c.mode << " team=" << c.myTeam
                                          << " score=" << c.score[0] << "," << c.score[1]);
        CapturedMatch match;
        match.mode = c.mode;
        match.myTeam = c.myTeam;
        match.score = c.score;
        match.stats.goalsSelf = c.selfGoals;
        match.stats.assistsSelf = c.selfAssists;
        match.roster["same"].team = c.myTeam;
        match.roster["same"].goals = c.rosterGoals;
        match.roster["other"].team = c.myTeam == 0 ? 1 : 0;
        match.roster["other"].goals = 99;

        SessionTotals totals;
        totals.teamGoals = 10;
        totals.goalParticipations = 2;
        std::map<std::string, GamemodeStat> gamemodes;
        TelemetryReducerDetail::AddMatchToSessionTotals(match, true, totals, gamemodes);
        EXPECT_EQ(totals.teamGoals, 10 + c.expectedTeamGoals);
        EXPECT_EQ(totals.goalParticipations, 2 + c.expectedParticipation);
    }
}

TEST(SessionAggregateTest, LiveCaptureMapsEveryOrdinaryCounter) {
    CapturedMatch match;
    match.mode = "1v1";
    match.stats.goalsSelf = 2;
    match.stats.savesSelf = 3;
    match.stats.saves = 4;
    match.stats.shotsSelf = 5;
    match.stats.shots = 6;
    match.stats.demosSelf = 7;
    match.stats.demos = 8;
    match.stats.demoedSelf = 9;
    match.stats.assistsSelf = 10;
    match.stats.assists = 11;
    match.stats.crossbarsSelf = 12;
    match.stats.crossbars = 13;
    match.stats.maxGoalSpeed = 14.5f;
    match.stats.maxGoalSpeedSelf = 15.5f;
    match.stats.maxBallSpeed = 16.5f;
    match.stats.maxBallSpeedSelf = 17.5f;
    match.stats.maxImpactForce = 18.5f;
    match.stats.maxImpactForceSelf = 19.5f;
    match.stats.fastestGoalTime = 20.5f;
    match.stats.fastestGoalTimeSelf = 21.5f;
    match.stats.ownGoals = 22;
    match.stats.ownGoalsSelf = 23;
    match.stats.boostPickedUpSelf = 24;
    match.stats.goals = 25;
    match.stats.boostPickedUp = 26;

    for (const bool won : {true, false}) {
        SCOPED_TRACE(won);
        SessionTotals totals;
        std::map<std::string, GamemodeStat> gamemodes;
        TelemetryReducerDetail::AddMatchToSessionTotals(match, won, totals, gamemodes);

        EXPECT_EQ(totals.wins, won ? 1 : 0);
        EXPECT_EQ(totals.losses, won ? 0 : 1);
        EXPECT_EQ(totals.goals, 2);
        EXPECT_EQ(totals.saves, 3);
        EXPECT_EQ(totals.savesTotal, 4);
        EXPECT_EQ(totals.shots, 5);
        EXPECT_EQ(totals.shotsTotal, 6);
        EXPECT_EQ(totals.demos, 7);
        EXPECT_EQ(totals.demosTotal, 8);
        EXPECT_EQ(totals.demoed, 9);
        EXPECT_EQ(totals.assists, 10);
        EXPECT_EQ(totals.assistsTotal, 11);
        EXPECT_EQ(totals.crossbars, 12);
        EXPECT_EQ(totals.crossbarsTotal, 13);
        EXPECT_FLOAT_EQ(totals.maxGoalSpeed, 14.5f);
        EXPECT_FLOAT_EQ(totals.maxGoalSpeedSelf, 15.5f);
        EXPECT_FLOAT_EQ(totals.maxBallSpeed, 16.5f);
        EXPECT_FLOAT_EQ(totals.maxBallSpeedSelf, 17.5f);
        EXPECT_FLOAT_EQ(totals.maxImpactForce, 18.5f);
        EXPECT_FLOAT_EQ(totals.maxImpactForceSelf, 19.5f);
        EXPECT_FLOAT_EQ(totals.fastestGoalTime, 20.5f);
        EXPECT_FLOAT_EQ(totals.fastestGoalTimeSelf, 21.5f);
        EXPECT_EQ(totals.ownGoals, 22);
        EXPECT_EQ(totals.ownGoalsSelf, 23);
        EXPECT_EQ(totals.boostPickedUp, 24);
    }
}
