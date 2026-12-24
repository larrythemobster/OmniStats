#pragma once
#include <string>
#include <unordered_map>
#include <array>
#include <cstdint>
#include "core/state/MatchTypes.hpp"
#include "core/state/MatchEvent.hpp"
#include "core/game/MatchAnalytics.hpp"
#include "database/repository/MatchRatingAttributions.hpp"
#include <optional>
#include <vector>

struct MatchRatingCapture {
    std::string generation;
    int64_t order = 0;
};

struct MatchRatingWrite {
    MatchRatingCapture capture;
    std::string matchGuid;
    std::string account;
    database::repository::MatchRatingAttribution attribution;
    std::optional<bool> confirmedWin;
    bool restored = false;
    int64_t endedAtUnixMs = 0;
    std::optional<bool> outcome;
};

struct RestorableRatingMatch {
    MatchRatingWrite match;
    std::string name;
    int64_t endedAtMs = 0;
    std::optional<bool> win;
    int localTeam = -1;
    std::array<int, 2> score{};
    bool disappeared = false;
    bool finishedBeforeExit = false;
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
    std::optional<database::repository::MatchRatingAttribution> localRating;
    MatchStats localStats;
};
