#pragma once

#include "network/mmr/MmrRequestQueue.hpp"
#include "network/mmr/MmrReconciler.hpp"
#include "network/mmr/IRankProvider.hpp"
#include "network/mmr/MmrStatePublisher.hpp"
#include "core/state/SessionState.hpp"
#include "core/game/RankProgress.hpp"

#include <atomic>
#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <vector>
class DatabaseManager;
class AccountClient;
class CurlImpersonate;
class MmrService {
  public:
    using DestroyedMatchConfirmationCallback = std::function<void(DestroyedMatchConfirmed)>;
    using TrackedAccountSink = std::function<void(const TrackedAccountFetchEvent&)>;

    explicit MmrService(std::shared_ptr<SessionState> state,
                        std::shared_ptr<DatabaseManager> dbManager = nullptr,
                        std::shared_ptr<AccountClient> accountClient = nullptr,
                        std::shared_ptr<IBatchRankProvider> customProvider = nullptr,
                        std::shared_ptr<ITrackerRankProvider> trackerProvider = nullptr,
                        MmrTimings timings = {},
                        std::shared_ptr<CurlImpersonate> curl = nullptr);
    virtual ~MmrService();

    MmrService(const MmrService&) = delete;
    MmrService& operator=(const MmrService&) = delete;

    std::shared_ptr<CurlImpersonate> GetCurlImpersonate() const;
    void Start();
    void Stop();
    void StopSessionPublication();

    void Enqueue(const std::string& primaryId, const std::string& name);

    void EnqueuePostMatch(const std::string& primaryId,
                          const std::string& name,
                          const std::string& matchGuid,
                          const std::string& playlist,
                          int previousMmr,
                          int previousMatches,
                          bool previousMmrIsPlaylistSpecific,
                          bool won,
                          bool provisionalImmediately = false);

    void EnqueuePendingDestroyedMatch(const PendingDestroyedMatchMmrRefresh& pending);
    void ResolvePendingDestroyedMatch(const std::string& matchGuid, bool won);
    void SetDestroyedMatchConfirmationCallback(DestroyedMatchConfirmationCallback callback);

    TrackedEnqueueResult EnqueueTrackedAccount(const std::string& primaryId, const std::string& name);
    void CancelTrackedAccount(const std::string& primaryId);
    void SetTrackedAccountSink(TrackedAccountSink sink);

    static RankProvider ActiveRankProvider();
    RankProvider CurrentRankProvider() const;

    static MMRProfileTotals ExtractProfileTotals(const nlohmann::json& jsonResp);

    bool ProcessPostMatchResponse(const std::string& matchGuid, int fetchedMmr, int fetchedMatches,
                                  bool allowProvisional = true);
    bool PublishProfileResult(const MMRRequest& req, const NormalizedProfileResult& profile);

    bool FetchProfile(MMRRequest req);
    void FetchRosterProfile(const std::string& primaryId, const std::string& name);
    void FetchTrackedAccount(const std::string& primaryId, const std::string& name);
    CustomApiFetchResult FetchProfileFromCustomApi(const MMRRequest& req);
    void ProcessCustomApiBatch(MmrServiceDetail::AssembledBatch batch);

    bool IsCustomApiActiveSource() const;
    bool IsRateLimited() const;
    bool HasPendingDestroyedMatch(const std::string& matchGuid) const;
    std::vector<SessionMmrPoint> PlaylistMatchPoints(const std::string& playlist) const;

    MmrServiceDetail::AssembledBatch TakeNextCustomApiBatch();
    std::optional<MMRRequest> TakeNextTrackerRequest();
    void FinishRequest(const MMRRequest& req);

    std::shared_ptr<IBatchRankProvider> CustomProvider() const {
        return m_customProvider;
    }
    std::shared_ptr<ITrackerRankProvider> TrackerProvider() const {
        return m_trackerProvider;
    }
    MmrRequestQueue& Queue() {
        return m_queue;
    }
    MmrReconciler& Reconciler() {
        return m_reconciler;
    }
    size_t PendingRequestCount() const {
        return m_queue.PendingCount();
    }

  private:
    friend class SessionCoreReconciliationTest;

    struct CachedLocalProfile {
        bool valid = false;
        std::string primaryId;
        int bestMmr = 0;
        std::string bestTier;
        std::map<std::string, int> playlists;
        std::map<std::string, std::string> playlistTiers;
        std::map<std::string, int> playlistMatches;
        int totalWins = -1;
        uint64_t sessionGeneration = 0;
    };

    void ApplyProvisionalMatch(const MMRRequest& req);
    void WorkerLoop();
    void DispatchBatch(RankProvider provider);
    void DispatchSingle(RankProvider provider);
    void PublishRosterFailure(const std::string& primaryId);
    void NotifyTracked(const MMRRequest& req, TrackedAccountFetchEvent event);
    bool FetchProfileTracker(MMRRequest req);
    bool TrySatisfyLocalRosterRequest(const std::string& primaryId);
    void StoreLocalProfileCache(const MMRRequest& req,
                                int bestMmr,
                                const std::string& bestTier,
                                const std::map<std::string, int>& playlists,
                                const std::map<std::string, std::string>& playlistTiers,
                                const std::map<std::string, int>& playlistMatches,
                                int totalWins,
                                bool postMatchConfirmed);

    std::shared_ptr<SessionState> m_state;
    std::weak_ptr<DatabaseManager> m_dbManager;
    std::shared_ptr<AccountClient> m_accountClient;
    std::shared_ptr<IBatchRankProvider> m_customProvider;
    std::shared_ptr<ITrackerRankProvider> m_trackerProvider;
    std::shared_ptr<CurlImpersonate> m_curlImpersonate;
    MmrTimings m_timings;
    MmrRequestQueue m_queue;
    MmrReconciler m_reconciler;
    mutable std::mutex m_reconciliationMutex;
    bool m_sessionPublicationStopped = false;
    std::function<void()> m_reconciliationEntered;

    mutable std::mutex m_cacheMutex;
    CachedLocalProfile m_localProfileCache;

    mutable std::mutex m_sinkMutex;
    TrackedAccountSink m_trackedSink;
    DestroyedMatchConfirmationCallback m_destroyedMatchSink;

    std::mutex m_cvMutex;
    std::condition_variable m_cv;
    std::jthread m_workerThread;
    std::atomic<bool> m_isRunning{false};
};
