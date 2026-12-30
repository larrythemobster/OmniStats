#pragma once

#include <array>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <unordered_map>
#include <span>
#include <unordered_set>
#include <vector>

#include "core/state/LiveMatchSnapshot.hpp"
#include "core/game/MatchAnalytics.hpp"
#include "core/game/MatchAnalyticsTracker.hpp"
#include "core/state/MatchSaveSnapshot.hpp"
#include "network/telemetry/TelemetryEvents.hpp"

struct CapturedMatch : MatchSaveData {
    uint64_t matchGeneration = 0;
    uint64_t sessionGeneration = 0;
    std::array<int, 2> score{};
    bool roundEverStarted = false;
    bool localPlayerWasActive = false;
    bool localPlayerWasSpectator = false;
    bool localPlayerDisappeared = false;
    // The clock had run out, or overtime had started, with the score not level.
    bool finishedBeforeExit = false;
    bool explicitLocalForfeit = false;
    bool nonLiveReplay = false;
    MatchStats stats;
    std::unordered_map<std::string, PlayerData> roster;
    std::string mode;
    LocalPreMatchMmrSnapshot preMatchMmr;
    bool hasPreMatchMmr = false;
};

struct MatchLedger {
    struct CrossbarContact {
        std::string toucherId;
        int64_t atMs = 0;
    };
    std::vector<MatchJournalEvent> matchEvents;
    std::unordered_set<std::string> eventNativeKeys;
    MatchAnalyticsTracker analytics;
    std::optional<CrossbarContact> lastCrossbar;
    std::unordered_map<std::string, int64_t> lastShotMs;
};

struct MatchRuntime : MatchLedger {
    // Players pruned from the live roster remain available for match persistence.
    std::unordered_map<std::string, PlayerData> departedRoster;
    std::unordered_map<std::string, int64_t> lastPlayerSeenMs;
    bool roundActive = true;
    std::string uiMatchGuid;
    bool countdownSeenThisRound = false;
    bool hasObservedMatchClock = false;
    int64_t lastMatchClockSampleAtMs = 0;
    std::optional<float> regulationClockStart;
    float regulationClockLatest = 0.0f;
    std::optional<int64_t> overtimeStartedAtMs;
    std::optional<int64_t> currentPauseStartMs;
    struct PauseInterval {
        int64_t startMs = 0;
        int64_t endMs = 0;
    };
    std::vector<PauseInterval> pauseIntervals;
};

struct InterruptedMatch {
    ActiveMatchState active;
    MatchTimeline timeline;
    MatchRuntime runtime;
    std::string matchGuid;
    int64_t lastEventMs = 0;
};

struct MatchState : MatchSnapshotData, MatchRuntime {
    int64_t currentReducerNowUnixMs = 0;
    int64_t currentReducerNowMs = 0;
    std::unordered_map<std::string, int> lastPlayerBoost;
    std::unordered_set<std::string> boostRespawnPending;
    std::unordered_map<std::string, CapturedMatch> pendingDestroyedMatches;
    std::unordered_set<std::string> finalizedMatchGuids;
    std::string ratingRun;
    uint64_t nextMatchGeneration = 0;
    bool missingGuidAssociationBlockedByReconnect = false;
    std::unordered_set<std::string> identityCandidates;
    int missedMyIdCount = 0;
    std::string lastKnownMyId;
    std::string lastConfirmedLocalAccount;
    std::string mmrOwnerPrimaryId;
    std::vector<SessionRating::Member> ratingMembers;

    static constexpr size_t GraphTailCapacity = 13;
    void EnsureGraphKey(const std::string& account, const std::string& playlist);
    void SeedGraphOpening(const std::string& account, const std::string& playlist, GraphOpening opening);
    struct GraphProvisional {
        int capturedCount;
        std::optional<int> unresolvedMmr;
    };
    void RecordGraphSlot(const std::string& account, const std::string& playlist, const std::string& guid,
                         int openingMmr, std::optional<GraphProvisional> provisional = {});
    bool HasGraphSlot(const std::string& account, const std::string& playlist, std::string_view guid) const;
    int GraphOpeningMmr(const std::string& account, const std::string& playlist) const;
    std::span<const float> VisibleGraphTail(const std::string& account, const std::string& playlist,
                                            std::span<float, GraphTailCapacity> buffer) const;
    std::optional<GraphRating> PublishedGraphRating(const std::string& account, const std::string& playlist,
                                                    std::string_view guid) const;
    void ProjectSessionGraph();
    void RecordKickoffTouch(const KickoffRecord& kickoff);
    void SelectLocalIdentity(const std::string& primaryId);
    void ClearLocalHistory();
    MatchSessionState& SessionFor(const std::string& account);
    SessionRecap* PreviousSessionFor(const std::string& account);
    std::string RatingGeneration(const std::string& account) const;
    void RefreshInactiveMatchGuids();
    void SyncSessionMmrChange();

    void ResetMatch(const std::string& newArena, const std::string& newArenaAsset = "");
    void ClearActiveMatchOnDisconnect(InterruptedMatch* interrupted = nullptr);
    void RestoreInterruptedMatch(InterruptedMatch&& interrupted);
    // Only the selected account's recap can trigger the automatic popup.
    bool StartNewSession(int64_t endedAtUnix, std::vector<SessionRecap>* otherRecaps = nullptr);
    bool CloseIdleSession(int64_t nowUnix, std::vector<SessionRecap>* otherRecaps = nullptr);
    void ResetTiming();
    float PausedSecondsWithin(int64_t windowStartMs, int64_t windowEndMs) const;

  private:
    struct AccountSession {
        MatchSessionState live;
        SessionRecap previous;
    };
    std::unordered_map<std::string, AccountSession> m_inactiveSessions;

    struct GraphSlot {
        std::string guid;
        std::optional<GraphProvisional> provisional;
    };
    struct GraphInput {
        std::optional<GraphOpening> opening;
        std::vector<GraphSlot> slots;
        bool dirty = true;
    };
    using RatingAttribution = database::repository::MatchRatingAttribution;
    const RatingAttribution* FindGraphAttribution(const std::string& account, const std::string& playlist,
                                                  std::string_view guid) const;
    const GraphInput* FindGraphInput(const std::string& account, const std::string& playlist) const;
    const GraphSlot* FindGraphSlot(const std::string& account, const std::string& playlist,
                                   std::string_view guid) const;
    GraphInput& GraphInputFor(const std::string& account, const std::string& playlist);
    static GraphRating ResolveGraphSlot(const GraphSlot& slot, const RatingAttribution* attribution);
    std::map<std::string, std::map<std::string, GraphInput>> m_graphInputs;
    bool m_graphDirty = false;
};
