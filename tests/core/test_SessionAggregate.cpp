#include <gtest/gtest.h>
#include <type_traits>
#include "core/state/SessionAggregate.hpp"

TEST(SessionAggregateTest, AllFieldKindsAndUnknownAreIndependent) {
    OrdinaryMatchInput first;
    OrdinaryMatchInput second;
    ForEachOrdinaryField([&](const char*, auto member, auto, OrdinaryFoldKind) {
        using Value = std::remove_cvref_t<decltype(*(first.*member))>;
        first.*member = static_cast<Value>(2);
        second.*member = static_cast<Value>(3);
    });
    SessionAggregate aggregate;
    aggregate.Add(first);
    aggregate.Add(second);
    EXPECT_TRUE(aggregate.unknownFields.empty());
    ForEachOrdinaryField([&](const char* name, auto, auto output, OrdinaryFoldKind kind) {
        SCOPED_TRACE(name);
        const int expected = kind == OrdinaryFoldKind::Sum ? 5 : kind == OrdinaryFoldKind::Maximum ? 3
                                                                                                   : 2;
        EXPECT_EQ(aggregate.totals.*output, expected);
    });

    first.goals.reset();
    first.maxBallSpeedSelf.reset();
    first.fastestGoalTimeSelf.reset();
    aggregate.Add(first);
    aggregate.Add(second);
    EXPECT_EQ(aggregate.unknownFields.size(), 3u);
    EXPECT_TRUE(aggregate.unknownFields.contains("goals"));
    EXPECT_TRUE(aggregate.unknownFields.contains("maxBallSpeedSelf"));
    EXPECT_TRUE(aggregate.unknownFields.contains("fastestGoalTimeSelf"));
    EXPECT_EQ(aggregate.totals.goals, 0);
    EXPECT_EQ(aggregate.totals.maxBallSpeedSelf, 0);
    EXPECT_EQ(aggregate.totals.fastestGoalTimeSelf, 0);
    EXPECT_EQ(aggregate.totals.saves, 10);
}

TEST(SessionAggregateTest, NoObservationIsKnownAndMinimumIgnoresZero) {
    OrdinaryMatchInput first;
    first.maxGoalSpeedSelf = first.fastestGoalTimeSelf = 0.0f;
    OrdinaryMatchInput second = first;
    second.fastestGoalTimeSelf = 4.0f;
    SessionAggregate aggregate;
    aggregate.Add(first);
    EXPECT_FALSE(aggregate.unknownFields.contains("fastestGoalTimeSelf"));
    EXPECT_EQ(aggregate.totals.fastestGoalTimeSelf, 0);
    aggregate.Add(second);
    aggregate.Add(first);
    EXPECT_EQ(aggregate.totals.fastestGoalTimeSelf, 4);
    EXPECT_FALSE(aggregate.unknownFields.contains("maxGoalSpeedSelf"));
    EXPECT_EQ(aggregate.totals.maxGoalSpeedSelf, 0);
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
    SessionAggregate aggregate;
    aggregate.Add(first);
    aggregate.Add(second);
    aggregate.Add(duel);
    EXPECT_EQ(aggregate.totals.teamGoals, 6);
    EXPECT_EQ(aggregate.totals.goalParticipations, 2);
    EXPECT_FALSE(aggregate.unknownFields.contains("goalParticipations"));
    EXPECT_TRUE(aggregate.unknownFields.contains("goals"));
}