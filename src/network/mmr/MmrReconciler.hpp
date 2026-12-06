#pragma once

#include "core/effects/SideEffects.hpp"
#include "network/mmr/MmrServiceDetail.hpp"
#include "network/mmr/MmrStatePublisher.hpp"
#include <deque>
#include <map>
#include <optional>
#include <string>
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
    bool explicitLocalForfeit = false;
    int localTeam = -1;
    std::array<int, 2> score{};
    int64_t destroyedAtUnixMs = 0;
    bool validCompetitiveMatch = false;
    bool databaseMatchFinalized = false;
    bool graphPointAppended = false;
    uint64_t sessionGeneration = 0;
    // preMatchMmr may predate an unresolved ended-session match.
    bool followsPreviousSessionMatch = false;
    RankCounterScope counterScope;
    int64_t preReceivedAtMs = 0;
    int64_t endedAtUnixMs = 0;
    std::optional<MatchRatingCapture> capture;
    database::repository::MatchRatingAttribution attribution;
};

class MmrReconciler {
  public:
    struct ReconcileResult {
        bool applied = false;
        MmrPublisher::ReconcilePublication publication;
        std::vector<MatchRatingWrite> span;
        std::vector<DestroyedMatchConfirmed> confirmations;
        bool allPendingCovered = false;
        bool requestConfirmed = false;
    };

    struct ProvisionalResult {
        bool applied = false;
        MmrPublisher::ProvisionalPublication publication;
        std::optional<MatchRatingWrite> pendingWrite;
    };

    MmrReconciler() = default;
    ~MmrReconciler() = default;

    MmrReconciler(const MmrReconciler&) = delete;
    MmrReconciler& operator=(const MmrReconciler&) = delete;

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
    void Restore(RestorableRatingMatch match);
    void ResolvePendingDestroyedMatch(const std::string& matchGuid, bool won);
    void VoidPendingDestroyedMatch(const std::string& matchGuid);

    ReconcileResult ReconcileTrackerResponse(const MMRRequest& req,
                                             int fetchedMmr,
                                             int fetchedMatches,
                                             const std::vector<float>& historyY,
                                             uint64_t currentSessionGeneration,
                                             const std::string& myPrimaryId,
                                             bool inMatch,
                                             bool matchFinalized,
                                             const std::vector<SessionMmrPoint>* points = nullptr,
                                             const RankCounterScope& replyScope = {"Tracker", 11},
                                             int64_t receivedAtMs = 1,
                                             bool resolveDestroyedMatches = true);

    ProvisionalResult EnsureProvisionalPoint(const MMRRequest& req,
                                             int baselineMmr,
                                             int fetchedMmr,
                                             int fetchedMatches,
                                             const std::vector<float>& historyY,
                                             int sessionInitialMmr);

    bool HasPendingDestroyedMatch(const std::string& matchGuid) const;
    size_t PendingPlaylistCount(const std::string& primaryId, const std::string& playlist) const;
    const PendingPostMatchRecord* GetRecord(const std::string& matchGuid) const;
    std::vector<MMRRequest> PendingRequestsForPlayer(const std::string& primaryId, uint64_t sessionGeneration) const;
    std::vector<std::string> PendingGuidsForPlayer(const std::string& primaryId) const;
    bool IsCompletedPostMatch(const std::string& matchGuid) const {
        return m_completedPostMatchGuids.count(matchGuid) > 0;
    }

    static bool IsPostMatchMmrStale(int previousMmr, int fetchedMmr, int previousMatches = -1, int fetchedMatches = -1);
    static size_t CoveredPendingMatchCount(int oldestPreviousMatches, int fetchedMatches, size_t pendingCount);
    static int ResolvePostMatchBaseline(int requestedPreviousMmr, bool previousMmrIsPlaylistSpecific, const std::vector<float>& recentHistory);
    static int EstimatePostMatchMmr(int previousMmr, bool won, const std::vector<float>& recentHistory);

  private:
    static std::string PendingPostMatchKey(const std::string& primaryId, const std::string& playlist) {
        return primaryId + "|" + playlist;
    }

    void ResetPublicationBaselineForCounterRollback(const std::string& primaryId,
                                                    const std::string& playlist,
                                                    int previousMatches);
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
    std::unordered_map<std::string, PublicationBoundary> m_trackerPublicationBaselineByPlaylist;
};
