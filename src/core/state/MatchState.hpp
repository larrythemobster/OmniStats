#pragma once

#include <array>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "core/state/LiveMatchSnapshot.hpp"
#include "core/game/GamemodeUtils.hpp"
#include "core/game/MatchAnalytics.hpp"
#include "core/game/MatchAnalyticsTracker.hpp"
#include "core/game/PlaylistMetadata.hpp"
#include "core/state/MatchSaveSnapshot.hpp"
#include "network/telemetry/TelemetryEvents.hpp"

namespace stores {
    struct HistoryData;
}

struct CapturedMatch : MatchSaveData {
    uint64_t matchGeneration = 0;
    uint64_t sessionGeneration = 0;
    std::array<int, 2> score{};
    int legacyMaxPlayersSeen = 0;
    std::array<int, 2> legacyMaxTeamPlayersSeen{};
    bool roundEverStarted = false;
    bool localPlayerWasActive = false;
    bool localPlayerWasSpectator = false;
    bool legacyLobbyWasEverFull = false;
    bool localPlayerDisappeared = false;
    bool explicitLocalForfeit = false;
    bool fallbackCasualContext = false;
    bool fallbackNonRecordableContext = false;
    std::string fallbackNonRecordableReason;
    bool nonLiveReplay = false;
    MatchStats stats;
    std::unordered_map<std::string, PlayerData> roster;
    std::string mode;
    LocalPreMatchMmrSnapshot preMatchMmr;
    bool hasPreMatchMmr = false;
};

struct MatchLedger {
    std::vector<MatchJournalEvent> matchEvents;
    std::unordered_set<std::string> eventNativeKeys;
    std::string lastEventSignature;
    MatchAnalyticsTracker analytics;
};

struct MatchState : MatchSnapshotData, MatchLedger {
    // Players pruned from the live roster remain available for match persistence.
    std::unordered_map<std::string, PlayerData> departedRoster;
    int64_t currentReducerNowUnixMs = 0;

    std::string lastSavedMatchGuid;
    bool hasObservedMatchClock = false;
    int64_t lastMatchClockSampleAtMs = 0;
    int64_t lastEventAtMs = 0;
    std::unordered_map<std::string, int> lastPlayerBoost;
    std::unordered_set<std::string> boostRespawnPending;
    std::unordered_map<std::string, CapturedMatch> pendingDestroyedMatches;
    std::unordered_set<std::string> finalizedMatchGuids;
    uint64_t nextMatchGeneration = 0;
    bool missingGuidAssociationBlockedByReconnect = false;
    bool nonLiveReplayActive = false;
    std::unordered_map<std::string, int64_t> lastPlayerSeenMs;

    bool roundActive = true;
    std::string uiMatchGuid;
    bool countdownSeenThisRound = false;
    std::unordered_set<std::string> identityCandidates;
    int missedMyIdCount = 0;
    std::string lastKnownMyId;
    std::string lastConfirmedLocalAccount;
    MmrCategory autoSwitchedPlaylistCategory = MmrCategory::Best;
    MmrCategory followedGraphPlaylistCategory = MmrCategory::Best;
    std::optional<float> regulationClockStart;
    float regulationClockLatest = 0.0f;
    std::optional<int64_t> overtimeStartedAtMs;
    std::optional<int64_t> currentPauseStartMs;
    int64_t currentReducerNowMs = 0;
    struct PauseInterval {
        int64_t startMs = 0;
        int64_t endMs = 0;
    };
    std::vector<PauseInterval> pauseIntervals;

    // Set by ResetMatch; the next published UI update hides the held overlay once.
    bool hideOverlayRequested = false;

    void ResetMatch(const std::string& newArena, const std::string& newArenaAsset = "");
    void ClearActiveMatchOnDisconnect();
    // Returns whether a recap was captured.
    bool StartNewSession(int64_t endedAtUnix, stores::HistoryData* history);
    void ResetTiming();
    float PausedSecondsWithin(int64_t windowStartMs, int64_t windowEndMs) const;
};
