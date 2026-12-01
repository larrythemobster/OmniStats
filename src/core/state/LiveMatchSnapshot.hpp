#pragma once

#include "core/state/MatchTypes.hpp"

#include <array>
#include <cstdint>
#include <map>
#include <string>
#include <unordered_map>
#include <vector>

struct ActiveMatchState {
    bool inMatch = false;
    bool inReplay = false;
    int myTeam = -1;
    std::string arenaName;
    std::string arenaAsset;
    int playlistId = -1;
    std::array<int, 2> score{};
    int legacyMaxPlayersSeen = 0;
    bool roundEverStarted = false;
    bool localPlayerWasActive = false;
    bool localPlayerWasSpectator = false;
    bool localPlayerPresenceObserved = false;
    bool localPlayerPresentInLatestUpdate = false;
    bool explicitLocalForfeit = false;
    bool excludedEarlyExitContext = false;
    std::string earlyExitExclusionReason;
    bool fallbackCasualContext = false;
    bool fallbackNonRecordableContext = false;
    std::string fallbackNonRecordableReason;
    bool legacyLobbyWasEverFull = false;
    std::array<int, 2> legacyCurrentTeamPlayersSeen{0, 0};
    std::array<int, 2> legacyMaxTeamPlayersSeen{0, 0};

    float timeSeconds = 0.0f;
    bool bOvertime = false;
    MatchStats currentMatch;
    std::unordered_map<std::string, PlayerData> roster;
    std::unordered_map<std::string, LocalPreMatchMmrSnapshot> preMatchMmrByGuid;
    bool matchFinalized = false;
};

struct MatchSessionState {
    SessionTotals sessionTotals;
    float lastGoalSpeed = 0.0f;
    float lastGoalSpeedSelf = 0.0f;
    std::map<std::string, GamemodeStat> sessionGamemodes;
    int64_t sessionStartedAtUnix = 0;
    int64_t lastMatchEndedAtUnix = 0;
    std::vector<std::string> sessionMatchGuids;
};

struct MatchTimeline {
    int64_t lastMatchStartMs = 0;
    int64_t firstCountdownOfMatchMs = 0;
    int64_t lastCountdownMs = 0;
    int64_t lastGoalMs = 0;
    int64_t lastMatchEndMs = 0;
    int64_t lastPodiumMs = 0;
    bool inGoalReplay = false;
    bool showMatchSummary = false;
    int64_t matchSummaryStartMs = 0;
};

struct MatchSnapshotData : ActiveMatchState, MatchSessionState, MatchTimeline {
    uint64_t version = 1;
    uint64_t rosterMetadataVersion = 1;
    std::string myPrimaryId;
    std::string matchGuid;
    uint64_t activeMatchGeneration = 0;
    bool lastMatchWasVoid = false;
    std::string lastMatchVoidReason;
    std::array<int, 2> matchSummaryScore{};
    int matchSummaryMyTeam = -1;
    int matchSummaryWinnerTeam = -1;
    float matchSummaryOvertimeSeconds = 0.0f;
    SessionRecap lastSessionRecap;
    uint64_t sessionGeneration = 0;
};

struct LiveMatchSnapshot : MatchSnapshotData {
    LiveMatchSnapshot() = default;
    explicit LiveMatchSnapshot(const MatchSnapshotData& state) : MatchSnapshotData(state) {}
};
