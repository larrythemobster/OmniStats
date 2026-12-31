#pragma once

#include "core/state/SessionTypes.hpp"

#include <map>
#include <optional>
#include <string>

// Data for individual players in the current lobby
struct PlayerData {
    std::string primaryId;
    std::string name;
    int team = -1;
    int mmr = 0;
    std::string rankTier = "Unranked";
    int lifetimeWinsWith = 0;      // Matches won with this player as teammate all-time
    int lifetimeLossesWith = 0;    // Matches lost with this player as teammate all-time
    int lifetimeWinsAgainst = 0;   // Matches won against this player as opponent all-time
    int lifetimeLossesAgainst = 0; // Matches lost against this player as opponent all-time
    int lifetimeUndecided = 0;     // Shared matches without a confirmed result
    bool hasLifetimeData = false;
    bool fetched = false;
    bool fetchFailed = false;
    bool enqueued = false;

    std::string rankVerificationSource = "";
    int64_t rankReceivedAtMs = 0;
    bool rankUsesReceiptTime = false;
    std::map<std::string, int> playlists;             // MMR for each playlist: "1v1", "2v2", "3v3", extra modes, "best"
    std::map<std::string, std::string> playlistTiers; // Rank text for each playlist
    std::map<std::string, int> playlistMatches;
    std::map<std::string, int> playlistStreaks; // Positive for wins, negative for losses. No "best" entry.
    std::map<std::string, int> rankCounterBuckets;

    // Per-match stats for this player (reset when roster is cleared on match start)
    int goals = 0;
    int saves = 0;
    int shots = 0;
    int demos = 0;
    int assists = 0;
    int totalWins = -1;
    // Per-player goal metrics
    float maxGoalSpeed = 0.0f;
    float fastestGoalTime = 0.0f;
    int score = -1; // Scoreboard points from UpdateState; -1 until observed.
    std::optional<int> touches;
    std::optional<int> carTouches;

    int StreakFor(const std::string& key) const {
        const auto it = playlistStreaks.find(key);
        return it == playlistStreaks.end() ? 0 : it->second;
    }
};

// Real-time telemetry for the active match
struct MatchStats {
    int goals = 0;
    int goalsSelf = 0;
    int saves = 0;
    int savesSelf = 0;
    int shots = 0;
    int shotsSelf = 0;
    int demos = 0;
    int demosSelf = 0;
    int assists = 0;
    int assistsSelf = 0;
    int demoedSelf = 0;
    int crossbars = 0;
    int crossbarsSelf = 0;

    float maxGoalSpeed = 0.0f;
    float maxGoalSpeedSelf = 0.0f;
    float maxBallSpeed = 0.0f;
    float maxBallSpeedSelf = 0.0f;
    float maxImpactForce = 0.0f;
    float maxImpactForceSelf = 0.0f;

    float fastestGoalTime = 0.0f;
    float fastestGoalTimeSelf = 0.0f;
    std::optional<float> kickoffFirstTouchSecondsSelf;
    std::optional<float> kickoffFirstTouchSecondsOthers;
    int ownGoals = 0;
    int ownGoalsSelf = 0;
    int boostPickedUp = 0;
    int boostPickedUpSelf = 0;

    bool operator==(const MatchStats&) const = default;
};

struct DemolitionCounts {
    int demos = 0;
    int demoed = 0;
};

inline DemolitionCounts CalculateSessionDemolitionCounts(
    const SessionTotals& sessionTotals,
    const MatchStats& currentMatch,
    bool matchFinalized) {
    const int liveDemos = matchFinalized ? 0 : currentMatch.demosSelf;
    const int liveDemoed = matchFinalized ? 0 : currentMatch.demoedSelf;
    return {
        sessionTotals.demos + liveDemos,
        sessionTotals.demoed + liveDemoed};
}

inline int CalculateSessionBoostPickedUp(
    const SessionTotals& sessionTotals,
    const MatchStats& currentMatch,
    bool matchFinalized) {
    return sessionTotals.boostPickedUp +
           (matchFinalized ? 0 : currentMatch.boostPickedUpSelf);
}
