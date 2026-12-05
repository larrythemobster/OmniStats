#pragma once
#include <string>
#include <unordered_map>
#include <array>
#include <cstdint>
#include "core/state/MatchTypes.hpp"
#include "core/state/MatchEvent.hpp"
#include "core/game/MatchAnalytics.hpp"
#include <optional>
#include <vector>

struct MatchRatingCapture {
    std::string generation;
    int64_t order = 0;
};

struct MatchSaveData {
    std::string arenaName;
    std::string matchGuid;
    int playlistId = -1;
    int myTeam = -1;
    std::string myPrimaryId;
    int64_t endedAtUnixMs = 0;
    float durationSeconds = 0.0f;
    float overtimeSeconds = 0.0f;
    std::vector<MatchJournalEvent> events;
    std::optional<MatchAnalytics> analytics;
    std::optional<MatchRatingCapture> ratingCapture;
};

struct MatchSaveSnapshot : MatchSaveData {
    std::string gamemode;
    int winnerTeam = -1;
    bool validResult = false;
    std::string voidReason;
    int score[2] = {0, 0};
    std::unordered_map<std::string, PlayerData> roster;
    // The local player's saved MMR is a pre-match placeholder until the
    // post-match Tracker reconciliation owns this row.
    bool localMmrNeedsReconciliation = false;
    bool resultPending = false;
    MatchStats localStats;
};
