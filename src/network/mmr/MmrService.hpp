#pragma once

#include "network/mmr/MmrRequestQueue.hpp"
#include "network/mmr/IRankProvider.hpp"
#include "core/game/RankProgress.hpp"
#include "core/state/SessionState.hpp"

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
class SessionMailbox;
class AccountClient;
class CurlImpersonate;
class MmrService {
  public:
    using TrackedAccountSink = std::function<void(const TrackedAccountFetchEvent&)>;

    explicit MmrService(std::shared_ptr<SessionState> state,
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
    void SetMailbox(const std::shared_ptr<SessionMailbox>& mailbox) {
        m_mailbox = mailbox;
    }
    const MmrTimings& Timings() const {
        return m_timings;
    }

    void Enqueue(const std::string& primaryId, const std::string& name);

    void EnqueuePostMatch(MMRRequest request);
    void RetryPostMatch(MMRRequest request, std::chrono::milliseconds delay);

    TrackedEnqueueResult EnqueueTrackedAccount(const std::string& primaryId, const std::string& name);
    void CancelTrackedAccount(const std::string& primaryId);
    void SetTrackedAccountSink(TrackedAccountSink sink);

    static RankProvider ActiveRankProvider();
    RankProvider CurrentRankProvider() const;

    static MMRProfileTotals ExtractProfileTotals(const nlohmann::json& jsonResp);

    void PublishProfileResult(const MMRRequest& req, NormalizedProfileResult profile);

    bool FetchProfile(MMRRequest req);
    void FetchTrackedAccount(const std::string& primaryId, const std::string& name);
    CustomApiFetchResult FetchProfileFromCustomApi(const MMRRequest& req);
    void ProcessCustomApiBatch(MmrServiceDetail::AssembledBatch batch);

    bool IsCustomApiActiveSource() const;
    bool IsRateLimited() const;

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
    size_t PendingRequestCount() const {
        return m_queue.PendingCount();
    }

  private:
    void WorkerLoop();
    void DispatchBatch(RankProvider provider);
    void DispatchSingle(RankProvider provider);
    void PublishRosterFailure(const MMRRequest& request);
    void NotifyTracked(const MMRRequest& req, TrackedAccountFetchEvent event);
    bool FetchProfileTracker(MMRRequest req);
    void StampDispatch(MMRRequest& request) const;

    std::shared_ptr<SessionState> m_state;
    std::weak_ptr<SessionMailbox> m_mailbox;
    std::shared_ptr<AccountClient> m_accountClient;
    std::shared_ptr<IBatchRankProvider> m_customProvider;
    std::shared_ptr<ITrackerRankProvider> m_trackerProvider;
    std::shared_ptr<CurlImpersonate> m_curlImpersonate;
    MmrTimings m_timings;
    MmrRequestQueue m_queue;
    mutable std::mutex m_sinkMutex;
    TrackedAccountSink m_trackedSink;

    std::mutex m_cvMutex;
    std::condition_variable m_cv;
    std::jthread m_workerThread;
    std::atomic<bool> m_isRunning{false};
};
