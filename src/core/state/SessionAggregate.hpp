#pragma once

#include "core/state/SessionTypes.hpp"
#include <algorithm>

struct OrdinaryMatchInput {
    std::optional<int> wins;
    std::optional<int> losses;
    std::optional<int> goals;
    std::optional<int> saves;
    std::optional<int> savesTotal;
    std::optional<int> shots;
    std::optional<int> shotsTotal;
    std::optional<int> demos;
    std::optional<int> demosTotal;
    std::optional<int> demoed;
    std::optional<int> assists;
    std::optional<int> assistsTotal;
    std::optional<int> crossbars;
    std::optional<int> crossbarsTotal;
    std::optional<float> maxGoalSpeed;
    std::optional<float> maxGoalSpeedSelf;
    std::optional<float> maxBallSpeed;
    std::optional<float> maxBallSpeedSelf;
    std::optional<float> maxImpactForce;
    std::optional<float> maxImpactForceSelf;
    std::optional<float> fastestGoalTime;
    std::optional<float> fastestGoalTimeSelf;
    std::optional<int> ownGoals;
    std::optional<int> ownGoalsSelf;
    std::optional<int> boostPickedUp;
    std::optional<int> teamGoals;
    std::optional<int> goalParticipations;

    void SetParticipation(const std::string& mode, std::optional<int> teamScore) {
        if (mode == "1v1") {
            teamGoals = goalParticipations = 0;
        } else if (teamScore) {
            teamGoals = (std::max)(0, *teamScore);
            if (*teamGoals == 0)
                goalParticipations = 0;
            else if (goals && assists)
                goalParticipations = std::clamp(*goals + *assists, 0, *teamGoals);
        }
    }
};

enum class OrdinaryFoldKind { Sum,
                              Maximum,
                              MinimumPositive };

template <typename Fn>
void ForEachOrdinaryField(Fn&& fn) {
    fn("wins", &OrdinaryMatchInput::wins, &SessionTotals::wins, OrdinaryFoldKind::Sum);
    fn("losses", &OrdinaryMatchInput::losses, &SessionTotals::losses, OrdinaryFoldKind::Sum);
    fn("goals", &OrdinaryMatchInput::goals, &SessionTotals::goals, OrdinaryFoldKind::Sum);
    fn("saves", &OrdinaryMatchInput::saves, &SessionTotals::saves, OrdinaryFoldKind::Sum);
    fn("savesTotal", &OrdinaryMatchInput::savesTotal, &SessionTotals::savesTotal, OrdinaryFoldKind::Sum);
    fn("shots", &OrdinaryMatchInput::shots, &SessionTotals::shots, OrdinaryFoldKind::Sum);
    fn("shotsTotal", &OrdinaryMatchInput::shotsTotal, &SessionTotals::shotsTotal, OrdinaryFoldKind::Sum);
    fn("demos", &OrdinaryMatchInput::demos, &SessionTotals::demos, OrdinaryFoldKind::Sum);
    fn("demosTotal", &OrdinaryMatchInput::demosTotal, &SessionTotals::demosTotal, OrdinaryFoldKind::Sum);
    fn("demoed", &OrdinaryMatchInput::demoed, &SessionTotals::demoed, OrdinaryFoldKind::Sum);
    fn("assists", &OrdinaryMatchInput::assists, &SessionTotals::assists, OrdinaryFoldKind::Sum);
    fn("assistsTotal", &OrdinaryMatchInput::assistsTotal, &SessionTotals::assistsTotal, OrdinaryFoldKind::Sum);
    fn("crossbars", &OrdinaryMatchInput::crossbars, &SessionTotals::crossbars, OrdinaryFoldKind::Sum);
    fn("crossbarsTotal", &OrdinaryMatchInput::crossbarsTotal, &SessionTotals::crossbarsTotal, OrdinaryFoldKind::Sum);
    fn("maxGoalSpeed", &OrdinaryMatchInput::maxGoalSpeed, &SessionTotals::maxGoalSpeed, OrdinaryFoldKind::Maximum);
    fn("maxGoalSpeedSelf", &OrdinaryMatchInput::maxGoalSpeedSelf, &SessionTotals::maxGoalSpeedSelf, OrdinaryFoldKind::Maximum);
    fn("maxBallSpeed", &OrdinaryMatchInput::maxBallSpeed, &SessionTotals::maxBallSpeed, OrdinaryFoldKind::Maximum);
    fn("maxBallSpeedSelf", &OrdinaryMatchInput::maxBallSpeedSelf, &SessionTotals::maxBallSpeedSelf, OrdinaryFoldKind::Maximum);
    fn("maxImpactForce", &OrdinaryMatchInput::maxImpactForce, &SessionTotals::maxImpactForce, OrdinaryFoldKind::Maximum);
    fn("maxImpactForceSelf", &OrdinaryMatchInput::maxImpactForceSelf, &SessionTotals::maxImpactForceSelf, OrdinaryFoldKind::Maximum);
    fn("fastestGoalTime", &OrdinaryMatchInput::fastestGoalTime, &SessionTotals::fastestGoalTime, OrdinaryFoldKind::MinimumPositive);
    fn("fastestGoalTimeSelf", &OrdinaryMatchInput::fastestGoalTimeSelf, &SessionTotals::fastestGoalTimeSelf, OrdinaryFoldKind::MinimumPositive);
    fn("ownGoals", &OrdinaryMatchInput::ownGoals, &SessionTotals::ownGoals, OrdinaryFoldKind::Sum);
    fn("ownGoalsSelf", &OrdinaryMatchInput::ownGoalsSelf, &SessionTotals::ownGoalsSelf, OrdinaryFoldKind::Sum);
    fn("boostPickedUp", &OrdinaryMatchInput::boostPickedUp, &SessionTotals::boostPickedUp, OrdinaryFoldKind::Sum);
    fn("teamGoals", &OrdinaryMatchInput::teamGoals, &SessionTotals::teamGoals, OrdinaryFoldKind::Sum);
    fn("goalParticipations", &OrdinaryMatchInput::goalParticipations, &SessionTotals::goalParticipations, OrdinaryFoldKind::Sum);
}

struct SessionAggregate {
    static void Add(const OrdinaryMatchInput& input,
                    SessionTotals& totals,
                    std::set<std::string, std::less<>>& unknownFields) {
        ForEachOrdinaryField([&](const char* name, auto member, auto output, OrdinaryFoldKind kind) {
            auto& total = totals.*output;
            const auto& value = input.*member;
            if (unknownFields.contains(name)) return;
            if (!value) {
                unknownFields.insert(name);
                total = 0;
            } else if (kind == OrdinaryFoldKind::Maximum) {
                total = (std::max)(total, *value);
            } else if (kind == OrdinaryFoldKind::MinimumPositive) {
                if (*value > 0 && (total == 0 || *value < total)) total = *value;
            } else {
                total += *value;
            }
        });
    }
};
