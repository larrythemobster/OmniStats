#pragma once

#include "core/game/MatchAnalytics.hpp"

#include <cstdint>
#include <optional>
#include <string>

struct MatchLocalStatsRow {
    int boostCollected = 0;
    int demoed = 0;
    int crossbars = 0;
    std::optional<float> hardestCrossbar;
    std::optional<float> maxBallSpeed;
    int ownGoals = 0;
};

struct AnalyticsMatchRow {
    int64_t matchId = 0;
    int64_t timestampUnix = 0;
    std::string playlist;
    int playlistId = -1;
    bool ranked = true;
    bool win = false;
    int ourScore = 0;
    int theirScore = 0;
    int myTeam = -1;
    std::string arena;
    std::optional<float> durationSeconds;
    std::optional<float> overtimeSeconds;
    std::optional<int> score;
    std::optional<int> goals;
    std::optional<int> assists;
    std::optional<int> saves;
    std::optional<int> shots;
    std::optional<int> demos;
    std::optional<int> touches;
    std::optional<MatchLocalStatsRow> localStats;
    std::optional<MatchAnalytics> analytics;
};
