#pragma once

#include "core/effects/SideEffects.hpp"
#include "network/mmr/MmrServiceDetail.hpp"
#include "core/state/SessionGraph.hpp"
#include <deque>
#include <functional>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <vector>

struct PendingPostMatchRecord {
    std::string matchGuid;
    std::string primaryId;
    std::string playlist;
    int preMatchMmr = 0;
    int preMatchMatchesPlayed = -1;
    bool preMatchMmrIsPlaylistSpecific = false;
    bool won = false;
    bool resultKnown = true;
    bool destroyedMatch = false;
    bool localPlayerDisappeared = false;
    bool finishedBeforeExit = false;
    bool explicitLocalForfeit = false;
    int localTeam = -1;
    std::array<int, 2> score{};
    int64_t destroyedAtUnixMs = 0;
    bool validCompetitiveMatch = false;
    bool databaseMatchFinalized = false;
    uint64_t sessionGeneration = 0;
    // preMatchMmr may predate an unresolved ended-session match.
    bool followsPreviousSessionMatch = false;
    RankCounterScope counterScope;
    int64_t preReceivedAtMs = 0;
    int64_t endedAtUnixMs = 0;
    // First observation that raised the count without moving the rating
    int levelCount = -1;
    int64_t levelSinceMs = 0;
    std::optional<MatchRatingCapture> capture;
    database::repository::MatchRatingAttribution attribution;

    bool HasCounterOrigin() const {
        return counterScope && preMatchMatchesPlayed >= 0 && preReceivedAtMs > 0 && preReceivedAtMs <= endedAtUnixMs;
    }
};

class MmrReconciler {
  public:
    using RawRatingLookup = std::function<std::optional<GraphRating>(std::string_view)>;

    struct CoveredUpdate {
        std::string matchGuid;
        uint64_t sessionGeneration;
        int openingMmr;
        database::repository::MatchRatingAttribution attribution;
    };

    struct ReconcileResult {
        bool applied = false;
        std::vector<CoveredUpdate> updates;
        int currentSessionSeedMmr = 0;
        bool shouldUpdatePreMatchSnapshot = false;
        std::vector<MatchRatingWrite> span;
        std::vector<DestroyedMatchConfirmed> confirmations;
        bool allPendingCovered = false;
        bool requestConfirmed = false;
    };

    struct ProvisionalResult {
        bool applied = false;
        int openingMmr = 0;
        int capturedCount = -1;
        std::optional<int> unresolvedMmr;
        std::optional<database::repository::MatchRatingAttribution> attribution;
        std::optional<MatchRatingWrite> pendingWrite;
    };

    MmrReconciler() = default;
    ~MmrReconciler() = default;

    MmrReconciler(const MmrReconciler&) = delete;
    MmrReconciler& operator=(const MmrReconciler&) = delete;

    void Clear() {
        m_postMatchRecordsByGuid.clear();
        m_pendingPostMatchesByPlaylist.clear();
        m_completedPostMatchGuids.clear();
        m_trackerPublicationBaselineByPlaylist.clear();
        m_publishedPostCounts.clear();
        m_latestServerObservations.clear();
    }

    void EnqueuePostMatch(const std::string& primaryId,
                          const std::string& matchGuid,
                          const std::string& playlist,
                          int previousMmr,
                          int previousMatches,
                          bool previousMmrIsPlaylistSpecific,
                          bool won,
                          uint64_t sessionGeneration,
                          RankCounterScope scope = {"Tracker", 11},
                          int64_t preReceivedAtMs = 1,
                          int64_t endedAtUnixMs = 1);

    void EnqueuePendingDestroyedMatch(const PendingDestroyedMatchMmrRefresh& pending,
                                      uint64_t sessionGeneration);

    void SetCapture(const std::string& guid, const std::optional<MatchRatingCapture>& capture);
    const PendingPostMatchRecord& Restore(RestorableRatingMatch match);
    void ResolvePendingDestroyedMatch(const std::string& matchGuid, bool won);
    void VoidPendingDestroyedMatch(const std::string& matchGuid);

    ReconcileResult ReconcileTrackerResponse(const MMRRequest& req,
                                             int fetchedMmr,
                                             int fetchedMatches,
                                             std::span<const float> visibleTail,
                                             uint64_t currentSessionGeneration,
                                             const std::string& myPrimaryId,
                                             bool inMatch,
                                             bool matchFinalized,
                                             const RawRatingLookup& rawRating = {},
                                             const RankCounterScope& replyScope = {"Tracker", 11},
                                             int64_t receivedAtMs = 1,
                                             bool resolveDestroyedMatches = true,
                                             bool splitGaps = true,
                                             int64_t minLevelSettleMs = 0);

    ProvisionalResult EnsureProvisionalPoint(const MMRRequest& req,
                                             int baselineMmr,
                                             int fetchedMmr,
                                             std::span<const float> visibleTail,
                                             int sessionInitialMmr);

    template <typename Visit>
    void ForEachPendingPlaylist(Visit&& visit) const {
        for (const auto& [key, guids] : m_pendingPostMatchesByPlaylist)
            visit(m_postMatchRecordsByGuid.at(guids.front()), guids);
    }

    template <typename Visit>
    void ForEachResolvablePendingOutcome(Visit&& visit) const {
        for (const auto& [key, guids] : m_pendingPostMatchesByPlaylist) {
            const RankCounterScope* origin = nullptr;
            for (const auto& guid : guids) {
                const auto& record = m_postMatchRecordsByGuid.at(guid);
                if (record.HasCounterOrigin()) origin = &record.counterScope;
                if (origin && !record.resultKnown && (!record.counterScope || *origin == record.counterScope))
                    visit(record, *origin);
            }
        }
    }

    bool HasPendingDestroyedMatch(const std::string& matchGuid) const;
    size_t PendingPlaylistCount(const std::string& primaryId, const std::string& playlist) const;
    const PendingPostMatchRecord* GetRecord(const std::string& matchGuid) const;
    std::vector<MMRRequest> PendingRequestsForPlayer(const std::string& primaryId, uint64_t sessionGeneration) const;
    std::vector<std::string> PendingGuidsForPlayer(const std::string& primaryId) const;
    bool IsCompletedPostMatch(const std::string& matchGuid) const {
        return m_completedPostMatchGuids.count(matchGuid) > 0;
    }

    static int ResolvePostMatchBaseline(int requestedPreviousMmr, bool previousMmrIsPlaylistSpecific, std::span<const float> recentHistory);
    static int EstimatePostMatchMmr(int previousMmr, bool won, std::span<const float> recentHistory,
                                    bool establishedRanked = false);

  private:
    static std::string PendingPostMatchKey(const std::string& primaryId, const std::string& playlist) {
        return primaryId + "|" + playlist;
    }

    void ResetPublicationBaselineForCounterRollback(const std::string& primaryId,
                                                    const std::string& playlist,
                                                    int previousMatches, const RankCounterScope& scope,
                                                    int64_t preReceivedAtMs, int64_t endedAtMs);
    std::unordered_map<std::string, PendingPostMatchRecord> m_postMatchRecordsByGuid;
    std::unordered_map<std::string, std::deque<std::string>> m_pendingPostMatchesByPlaylist;
    std::unordered_set<std::string> m_completedPostMatchGuids;
    struct PublicationBoundary {
        int count;
        int mmr;
        RankCounterScope scope;
        database::repository::RatingSide side;
        std::string segment;
        int64_t ordinal = 0;
    };
    static void SetOpening(PendingPostMatchRecord& record, const PublicationBoundary& boundary);
    std::unordered_map<std::string, PublicationBoundary> m_trackerPublicationBaselineByPlaylist;
    using CounterStream = std::tuple<std::string, std::string, int>;
    std::map<CounterStream, std::map<int, int64_t>, std::less<>> m_publishedPostCounts;
    std::map<CounterStream, int64_t, std::less<>> m_latestServerObservations;
};
