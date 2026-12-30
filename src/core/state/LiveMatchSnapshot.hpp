#pragma once

#include "core/state/MatchTypes.hpp"
#include "core/state/SessionGraph.hpp"

#include <array>
#include <cstdint>
#include <optional>
#include <map>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

struct ActiveMatchState {
    bool inMatch = false;
    bool inReplay = false;
    bool spectating = false;
    int myTeam = -1;
    std::string arenaName;
    std::string arenaAsset;
    int playlistId = -1;
    std::array<int, 2> score{};
    bool roundEverStarted = false;
    bool localPlayerWasActive = false;
    bool localPlayerWasSpectator = false;
    bool localPlayerPresenceObserved = false;
    bool localPlayerPresentInLatestUpdate = false;
    bool explicitLocalForfeit = false;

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
    std::shared_ptr<const std::vector<SessionMatchSummary>> finalizedSessionMatches;
};

struct MatchTimeline {
    int64_t lastMatchStartMs = 0;
    int64_t firstCountdownOfMatchMs = 0;
    int64_t lastCountdownMs = 0;
    int64_t lastGoalMs = 0;
    int64_t lastMatchEndMs = 0;
    int64_t lastPodiumMs = 0;
    bool inGoalReplay = false;
    std::optional<uint64_t> summaryMatchGeneration;
    int64_t matchSummaryStartMs = 0;
};

enum class PendingRankCheck { Checking,
                              Waiting,
                              Unavailable };

struct PendingRankStatusEntry {
    std::string account;
    std::string matchGuid;
    PendingRankCheck status;
    bool operator==(const PendingRankStatusEntry&) const = default;
};

struct MatchSnapshotData : ActiveMatchState, MatchSessionState, MatchTimeline {
    uint64_t version = 1;
    uint64_t rosterMetadataVersion = 1;
    std::string myPrimaryId;
    std::string matchGuid;
    uint64_t activeMatchGeneration = 0;
    bool nonLiveReplayActive = false;
    bool lastMatchWasVoid = false;
    std::string lastMatchVoidReason;
    std::array<int, 2> matchSummaryScore{};
    int matchSummaryMyTeam = -1;
    int matchSummaryWinnerTeam = -1;
    float matchSummaryOvertimeSeconds = 0.0f;
    SessionRecap lastSessionRecap;
    std::shared_ptr<const std::vector<std::string>> inactiveSessionMatchGuids;
    uint64_t sessionGeneration = 0;
    uint64_t recapSequence = 0;
    uint64_t summarySequence = 0;
    uint64_t hideOverlaySequence = 0;
    std::shared_ptr<const SessionGraph> sessionGraph = EmptySessionGraph();
    std::shared_ptr<const std::vector<PendingRankStatusEntry>> pendingRankChecks;

    PendingRankCheck PendingRankStatus(std::string_view account, std::string_view guid) const {
        if (pendingRankChecks) {
            for (const auto& entry : *pendingRankChecks)
                if (entry.matchGuid == guid && entry.account == account) return entry.status;
        }
        return PendingRankCheck::Unavailable;
    }
};

struct LiveMatchSnapshot : MatchSnapshotData {
    LiveMatchSnapshot() = default;
    explicit LiveMatchSnapshot(const MatchSnapshotData& state) : MatchSnapshotData(state) {}
};
