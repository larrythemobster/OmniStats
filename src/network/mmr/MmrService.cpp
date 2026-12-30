#include "network/mmr/MmrService.hpp"
#include "network/mmr/OmniNetRankProvider.hpp"
#include "network/mmr/TrnRankProvider.hpp"
#include "network/http/CurlImpersonate.hpp"
#include "network/http/CurlImpersonateHttpClient.hpp"
#include "network/api/AccountClient.hpp"
#include "core/session/SessionCore.hpp"
#include "core/config/Config.hpp"
#include "core/state/LiveMatchStore.hpp"
#include "core/game/PlaylistMetadata.hpp"
#include "utils/PrivacyLog.hpp"
#include "utils/ShutdownJoin.hpp"

#include <iostream>
#include <numeric>
#include <algorithm>
#include <chrono>
#include <unordered_set>

using namespace MmrServiceDetail;

namespace {
    int64_t UnixNowMs() {
        return std::chrono::duration_cast<std::chrono::milliseconds>(
                   std::chrono::system_clock::now().time_since_epoch())
            .count();
    }
}

struct MmrService::WorkerState : std::enable_shared_from_this<WorkerState> {
    WorkerState(std::shared_ptr<const LiveMatchStore> live,
                std::shared_ptr<AccountClient> accountClient,
                std::shared_ptr<IBatchRankProvider> customProvider,
                std::shared_ptr<ITrackerRankProvider> trackerProvider,
                MmrTimings timings,
                std::shared_ptr<CurlImpersonate> curl);
    void InitializeProviders();
    RankProvider CurrentRankProvider(bool* awaitingApproval = nullptr) const;
    void Enqueue(const std::string& primaryId, const std::string& name, int64_t previousServerObservationMs);
    void EnqueuePostMatch(MMRRequest req);
    void RetryPostMatch(MMRRequest req, std::chrono::milliseconds delay);
    TrackedEnqueueResult EnqueueTrackedAccount(const std::string& primaryId, const std::string& name);
    void CancelTrackedAccount(const std::string& primaryId);
    void SetTrackedAccountSink(TrackedAccountSink sink);
    void PublishProfileResult(const MMRRequest& req, NormalizedProfileResult profile);
    bool FetchProfile(MMRRequest req);
    void FetchTrackedAccount(const std::string& primaryId, const std::string& name);
    CustomApiBatchResult FetchCustomBatch(const AssembledBatch& batch);
    CustomApiFetchResult FetchProfileFromCustomApi(const MMRRequest& req, CustomApiBatchResult& result);
    bool HandleApiPause(const MMRRequest& req, const CustomApiBatchResult& result);
    void ProcessCustomApiBatch(MmrServiceDetail::AssembledBatch batch);
    bool IsCustomApiActiveSource() const;
    bool IsRateLimited() const;
    MmrServiceDetail::AssembledBatch TakeNextCustomApiBatch();
    std::optional<MMRRequest> TakeNextTrackerRequest();
    void FinishRequest(const MMRRequest& req);
    void WorkerLoop();
    void WakeWorker();
    void DispatchBatch();
    void DispatchSingle(bool useApi);
    void PublishRosterFailure(const MMRRequest& request);
    void NotifyTracked(const MMRRequest& req, TrackedAccountFetchEvent event);
    bool FetchProfileTracker(MMRRequest req);
    void StampDispatch(MMRRequest& request) const;

    std::shared_ptr<const LiveMatchStore> m_live;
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
    uint64_t m_wakeGeneration = 0;
    std::atomic<bool> m_isRunning{false};
    std::atomic<ShutdownJoin::Clock::time_point> m_deadline{ShutdownJoin::Clock::time_point::max()};
    std::function<void()> m_workerTickForTests;

    bool ShutdownDeadlineReached() const {
        return ShutdownJoin::Clock::now() >= m_deadline.load();
    }
};
MmrService::MmrService(std::shared_ptr<const LiveMatchStore> live,
                       std::shared_ptr<AccountClient> accountClient,
                       std::shared_ptr<IBatchRankProvider> customProvider,
                       std::shared_ptr<ITrackerRankProvider> trackerProvider,
                       MmrTimings timings,
                       std::shared_ptr<CurlImpersonate> curl)
    : m_state(std::make_shared<WorkerState>(std::move(live), std::move(accountClient), std::move(customProvider),
                                            std::move(trackerProvider), timings, std::move(curl))) {
    m_state->InitializeProviders();
}

void MmrService::SetMailbox(const std::shared_ptr<SessionMailbox>& mailbox) {
    m_state->m_mailbox = mailbox;
}

void MmrService::PublishRecoveredRatings(std::vector<MatchRatingWrite> writes) {
    if (const auto mailbox = m_state->m_mailbox.lock()) mailbox->Post(RecoveredMatchRatings{std::move(writes)});
}

const MmrTimings& MmrService::Timings() const {
    return m_state->m_timings;
}
std::shared_ptr<IBatchRankProvider> MmrService::CustomProvider() const {
    return m_state->m_customProvider;
}
std::shared_ptr<ITrackerRankProvider> MmrService::TrackerProvider() const {
    return m_state->m_trackerProvider;
}
MmrRequestQueue& MmrService::Queue() {
    return m_state->m_queue;
}
size_t MmrService::PendingRequestCount() const {
    return m_state->m_queue.PendingCount();
}

RankProvider MmrService::CurrentRankProvider() const {
    return m_state->CurrentRankProvider();
}

void MmrService::Enqueue(const std::string& primaryId, const std::string& name, int64_t previousServerObservationMs) {
    m_state->Enqueue(primaryId, name, previousServerObservationMs);
}

void MmrService::RetryRoster(MMRRequest req) {
    if (m_state->m_queue.RetryRoster(std::move(req))) m_state->WakeWorker();
}

void MmrService::EnqueuePostMatch(MMRRequest req) {
    m_state->EnqueuePostMatch(std::move(req));
}

void MmrService::RetryPostMatch(MMRRequest req, std::chrono::milliseconds delay) {
    m_state->RetryPostMatch(std::move(req), delay);
}

TrackedEnqueueResult MmrService::EnqueueTrackedAccount(const std::string& primaryId, const std::string& name) {
    return m_state->EnqueueTrackedAccount(primaryId, name);
}

void MmrService::CancelTrackedAccount(const std::string& primaryId) {
    m_state->CancelTrackedAccount(primaryId);
}

void MmrService::SetTrackedAccountSink(TrackedAccountSink sink) {
    m_state->SetTrackedAccountSink(std::move(sink));
}

void MmrService::PublishProfileResult(const MMRRequest& req, NormalizedProfileResult profile) {
    m_state->PublishProfileResult(req, std::move(profile));
}

bool MmrService::FetchProfile(MMRRequest req) {
    return m_state->FetchProfile(std::move(req));
}

void MmrService::FetchTrackedAccount(const std::string& primaryId, const std::string& name) {
    m_state->FetchTrackedAccount(primaryId, name);
}

CustomApiFetchResult MmrService::FetchProfileFromCustomApi(const MMRRequest& req) {
    CustomApiBatchResult result;
    return m_state->FetchProfileFromCustomApi(req, result);
}

void MmrService::ProcessCustomApiBatch(MmrServiceDetail::AssembledBatch batch) {
    m_state->ProcessCustomApiBatch(std::move(batch));
}

bool MmrService::IsCustomApiActiveSource() const {
    return m_state->IsCustomApiActiveSource();
}

bool MmrService::IsRateLimited() const {
    return m_state->IsRateLimited();
}

MmrServiceDetail::AssembledBatch MmrService::TakeNextCustomApiBatch() {
    return m_state->TakeNextCustomApiBatch();
}

std::optional<MMRRequest> MmrService::TakeNextTrackerRequest() {
    return m_state->TakeNextTrackerRequest();
}

void MmrService::FinishRequest(const MMRRequest& req) {
    m_state->FinishRequest(req);
}

MmrService::WorkerState::WorkerState(std::shared_ptr<const LiveMatchStore> live,
                                     std::shared_ptr<AccountClient> accountClient,
                                     std::shared_ptr<IBatchRankProvider> customProvider,
                                     std::shared_ptr<ITrackerRankProvider> trackerProvider,
                                     MmrTimings timings,
                                     std::shared_ptr<CurlImpersonate> curl)
    : m_live(std::move(live)),
      m_accountClient(std::move(accountClient)),
      m_customProvider(std::move(customProvider)),
      m_trackerProvider(std::move(trackerProvider)),
      m_curlImpersonate(curl ? std::move(curl) : std::make_shared<CurlImpersonate>()),
      m_timings(timings),
      m_queue(timings) {}

void MmrService::WorkerState::InitializeProviders() {
    const auto shouldAbort = [weak = weak_from_this()] {
        const auto state = weak.lock();
        return !state || !state->m_isRunning.load();
    };
    if (!m_customProvider && m_accountClient) {
        m_customProvider = std::make_shared<OmniNetRankProvider>(m_accountClient, shouldAbort, m_timings);
    }
    if (!m_trackerProvider) {
        auto curlClient = std::make_shared<Http::CurlImpersonateHttpClient>(m_curlImpersonate);
        m_trackerProvider = std::make_shared<TrnRankProvider>(std::move(curlClient), shouldAbort, m_timings);
    }
    m_queue.SetRunningCheck([this]() { return m_isRunning.load(); });
    m_queue.SetTrackedRetryCallback([this](const MMRRequest& req, std::chrono::milliseconds delay, bool rateLimited) {
        TrackedAccountFetchEvent event;
        event.primaryId = req.primaryId;
        event.status = rateLimited ? TrackedAccountFetchStatus::RateLimited : TrackedAccountFetchStatus::Retrying;
        event.retryAt = std::chrono::system_clock::now() +
                        std::chrono::duration_cast<std::chrono::system_clock::duration>(delay);
        NotifyTracked(req, std::move(event));
    });
}

MmrService::~MmrService() {
    Stop();
}

RankProvider MmrService::ActiveRankProvider() {
    const ConfigData conf = Config::Read();
    return SelectActiveRankProvider(conf, !conf.account_refresh_token.empty());
}

RankProvider MmrService::WorkerState::CurrentRankProvider(bool* awaitingApproval) const {
    const ConfigData conf = Config::Read();
    const bool signedIn = m_accountClient ? m_accountClient->IsSignedIn(conf) : !conf.account_refresh_token.empty();
    if (awaitingApproval) *awaitingApproval = !signedIn && !conf.account_refresh_token.empty();
    return SelectActiveRankProvider(conf, signedIn);
}

void MmrService::Start() {
    if (m_detached || m_state->m_isRunning.exchange(true)) return;
    m_state->m_deadline.store(ShutdownJoin::Clock::time_point::max());
    m_workerThread = std::jthread([state = m_state] { state->WorkerLoop(); });
    std::cout << "[MmrService] Background worker started.\n";
}
std::shared_ptr<CurlImpersonate> MmrService::GetCurlImpersonate() const {
    return m_state->m_curlImpersonate;
}

void MmrService::SetWorkerTickForTests(std::function<void()> tick) {
    m_state->m_workerTickForTests = std::move(tick);
}

void MmrService::Stop() {
    if (!m_workerThread.joinable()) return;
    const auto deadline = ShutdownJoin::Deadline();
    {
        std::lock_guard lock(m_state->m_cvMutex);
        m_state->m_deadline.store(deadline);
        m_state->m_isRunning.store(false);
    }
    m_state->m_cv.notify_all();
    m_detached = !ShutdownJoin::JoinUntil(m_workerThread, deadline, "MmrService");
    if (!m_detached) m_state->m_deadline.store(ShutdownJoin::Clock::time_point::max());
}

void MmrService::WorkerState::WakeWorker() {
    std::lock_guard lock(m_cvMutex);
    ++m_wakeGeneration;
    m_cv.notify_one();
}

void MmrService::WorkerState::PublishRosterFailure(const MMRRequest& req) {
    if (const auto mailbox = m_mailbox.lock()) {
        mailbox->Post(RosterFetchFailed{req.primaryId, req.matchGeneration, req.localAccount});
    }
}

void MmrService::WorkerState::Enqueue(const std::string& primaryId, const std::string& name, int64_t previousServerObservationMs) {
    const auto provider = CurrentRankProvider();
    if (provider == RankProvider::Unavailable || primaryId.empty() || primaryId.starts_with("Unknown|")) return;
    CustomApiPlayerTarget target;
    if (!TryParseCustomApiTarget(primaryId, target)) {
        MMRRequest req{.primaryId = primaryId};
        StampDispatch(req);
        PublishRosterFailure(req);
        return;
    }
    const auto delay = previousServerObservationMs > 0 && provider != RankProvider::Tracker
                           ? m_timings.ApiCacheRemaining(previousServerObservationMs, UnixNowMs())
                           : std::chrono::milliseconds::zero();
    if (m_queue.EnqueueRoster(primaryId, name, 0, delay)) WakeWorker();
}

void MmrService::WorkerState::EnqueuePostMatch(MMRRequest req) {
    auto delay = m_timings.postMatchInitialDelay;
    if (req.previousServerObservationMs && IsCustomApiActiveSource())
        delay = (std::max)(delay, m_timings.ApiCacheRemaining(*req.previousServerObservationMs, UnixNowMs()));
    req.notBefore = std::chrono::steady_clock::now() + delay;
    if (m_queue.EnqueuePostMatch(std::move(req))) WakeWorker();
}

void MmrService::WorkerState::RetryPostMatch(MMRRequest req, std::chrono::milliseconds delay) {
    --req.retriesRemaining;
    req.notBefore = std::chrono::steady_clock::now() + delay;
    if (m_queue.EnqueuePostMatch(std::move(req))) WakeWorker();
}

TrackedEnqueueResult MmrService::WorkerState::EnqueueTrackedAccount(const std::string& primaryId, const std::string& name) {
    if (CurrentRankProvider() == RankProvider::Unavailable) return TrackedEnqueueResult::ProviderUnavailable;
    auto res = m_queue.EnqueueTrackedAccount(primaryId, name);
    if (res == TrackedEnqueueResult::Queued) {
        WakeWorker();
    }
    return res;
}

void MmrService::WorkerState::CancelTrackedAccount(const std::string& primaryId) {
    m_queue.CancelTrackedAccount(primaryId);
    WakeWorker();
}

void MmrService::WorkerState::SetTrackedAccountSink(TrackedAccountSink sink) {
    std::lock_guard<std::mutex> lock(m_sinkMutex);
    m_trackedSink = std::move(sink);
}

void MmrService::WorkerState::NotifyTracked(const MMRRequest& req, TrackedAccountFetchEvent event) {
    if (!m_queue.IsCurrent(req)) return;
    event.trackedGeneration = req.trackedGeneration;
    TrackedAccountSink sink;
    {
        std::lock_guard<std::mutex> lock(m_sinkMutex);
        sink = m_trackedSink;
    }
    if (sink) sink(event);
    if (event.status == TrackedAccountFetchStatus::Success && !event.profile.playlistMatches.empty() &&
        m_queue.IsCurrent(req)) {
        if (const auto mailbox = m_mailbox.lock()) mailbox->Post(ProfileResult{req, std::move(event.profile)});
    }
}

void MmrService::WorkerState::StampDispatch(MMRRequest& req) const {
    if (req.reason == MMRRequestReason::TrackedAccount || !m_live) return;
    const auto snapshot = m_live->GetSnapshot();
    req.dispatchSessionGeneration = snapshot->sessionGeneration;
    if (req.reason != MMRRequestReason::Roster) return;
    req.sessionGeneration = snapshot->sessionGeneration;
    req.matchGeneration = snapshot->activeMatchGeneration;
    req.localAccount = snapshot->myPrimaryId;
}

void MmrService::WorkerState::PublishProfileResult(const MMRRequest& req, NormalizedProfileResult profile) {
    if (!m_queue.IsCurrent(req)) return;
    if (profile.rankVerificationSource == "ServerA") {
        const auto remaining = m_timings.ApiCacheRemaining(profile.observedAtUnixMs, UnixNowMs());
        if (remaining.count() > 0)
            m_queue.DeferPlayerChecks(req.primaryId, std::chrono::steady_clock::now() + remaining);
    }
    if (req.reason == MMRRequestReason::TrackedAccount) {
        const bool hasPlaylist = std::any_of(profile.playlistMMRs.begin(), profile.playlistMMRs.end(),
                                             [](const auto& entry) { return entry.first != "best" && entry.second > 0; });
        TrackedAccountFetchEvent event;
        event.primaryId = req.primaryId;
        profile.receivedAtMs = UnixNowMs();
        if (profile.rankVerificationSource == "ServerA" &&
            (profile.observedAtUnixMs < 0 || profile.observedAtUnixMs > profile.receivedAtMs)) {
            event.status = TrackedAccountFetchStatus::Failed;
            event.detail = "The rank service returned an invalid update time.";
        } else {
            event.status = hasPlaylist || profile.seasonRewards ? TrackedAccountFetchStatus::Success : TrackedAccountFetchStatus::NoRankedData;
            event.profile = std::move(profile);
        }
        NotifyTracked(req, std::move(event));
        m_queue.Finish(req);
        return;
    }
    m_queue.Finish(req);
    if (const auto mailbox = m_mailbox.lock()) {
        if (req.reason == MMRRequestReason::PostMatch) {
            const auto rating = profile.playlistMMRs.find(req.playlist);
            const auto count = profile.playlistMatches.find(req.playlist);
            auto scope = profile.CounterScope(req.playlist);
            mailbox->Post(PostMatchResult{req, rating == profile.playlistMMRs.end() ? 0 : rating->second,
                                          count == profile.playlistMatches.end() ? -1 : count->second,
                                          std::move(profile), std::move(scope)});
        } else {
            mailbox->Post(ProfileResult{req, std::move(profile)});
        }
    }
}

CustomApiBatchResult MmrService::WorkerState::FetchCustomBatch(const AssembledBatch& batch) {
    const auto reason = batch.requests.front().reason;
    if (auto pause = m_queue.ApiPause(reason)) return std::move(*pause);
    auto result = m_customProvider->FetchBatch(batch);
    if (result.httpResult == CustomApiFetchResult::Maintenance || result.httpResult == CustomApiFetchResult::RateLimited) {
        m_queue.PauseApi(reason, result);
        WakeWorker();
    }
    return result;
}

bool MmrService::WorkerState::HandleApiPause(const MMRRequest& req, const CustomApiBatchResult& result) {
    if (!m_queue.IsCurrent(req)) return false;
    const bool limited = result.httpResult == CustomApiFetchResult::RateLimited;
    if (limited && m_queue.ScheduleRetry(req, result.retryAfter, "custom API rate limited", true)) return true;

    const bool trackerEnabled = Config::ReadFlag(&ConfigData::enable_mmr_tracking);
    const bool fallback = !limited && trackerEnabled && !m_queue.IsRateLimited(std::chrono::steady_clock::now());
    if (req.reason == MMRRequestReason::TrackedAccount) {
        TrackedAccountFetchEvent event;
        event.primaryId = req.primaryId;
        if (limited) {
            event.status = TrackedAccountFetchStatus::RateLimited;
            event.detail = "The rank API is rate limiting requests.";
        } else {
            event.detail = result.maintenanceMessage;
            if (fallback) {
                event.status = TrackedAccountFetchStatus::Retrying;
                event.retryAt = std::chrono::system_clock::now();
                event.detail += " Checking Tracker instead.";
            } else {
                event.status = TrackedAccountFetchStatus::ProviderUnavailable;
                event.detail += trackerEnabled ? " Tracker is also rate limited." : " Tracker is off in Settings.";
            }
        }
        NotifyTracked(req, std::move(event));
    }
    if (fallback) return FetchProfileTracker(req);
    if (req.reason == MMRRequestReason::Roster) PublishRosterFailure(req);
    return false;
}

CustomApiFetchResult MmrService::WorkerState::FetchProfileFromCustomApi(const MMRRequest& req, CustomApiBatchResult& res) {
    CustomApiPlayerTarget target;
    if (!TryParseCustomApiTarget(req.primaryId, target)) return CustomApiFetchResult::UnusableData;
    if (!m_customProvider) return CustomApiFetchResult::DisabledOrNotReady;
    MmrServiceDetail::AssembledBatch batch;
    batch.playlist = req.playlist;
    batch.playlistId = PlaylistMetadata::ApiPlaylistId(req.playlist);
    batch.requests.push_back(req);
    res = FetchCustomBatch(batch);
    if (ShutdownDeadlineReached()) return CustomApiFetchResult::TransientError;
    if (res.httpResult == CustomApiFetchResult::SuccessFinished) {
        for (auto& pr : res.playerResults) {
            if (pr.request.primaryId == req.primaryId &&
                (req.reason != MMRRequestReason::TrackedAccount || pr.request.trackedGeneration == req.trackedGeneration)) {
                if (pr.status == BatchPlayerStatus::Success) {
                    PublishProfileResult(req, std::move(pr.profile));
                    return CustomApiFetchResult::SuccessFinished;
                }
                return CustomApiFetchResult::UnusableData;
            }
        }
        return CustomApiFetchResult::UnusableData;
    }
    return res.httpResult;
}

void MmrService::WorkerState::ProcessCustomApiBatch(MmrServiceDetail::AssembledBatch batch) {
    std::erase_if(batch.requests, [this](const MMRRequest& req) { return !m_queue.IsCurrent(req); });
    if (batch.requests.empty()) return;
    if (!m_customProvider) {
        for (const auto& req : batch.requests) {
            m_queue.Finish(req);
        }
        return;
    }

    auto res = FetchCustomBatch(batch);
    if (ShutdownDeadlineReached()) {
        for (const auto& req : batch.requests)
            m_queue.Finish(req);
        return;
    }
    std::erase_if(batch.requests, [this](const MMRRequest& req) { return !m_queue.IsCurrent(req); });
    if (batch.requests.empty()) return;
    if (res.httpResult == CustomApiFetchResult::Maintenance || res.httpResult == CustomApiFetchResult::RateLimited) {
        for (const auto& req : batch.requests)
            if (!HandleApiPause(req, res)) FinishRequest(req);
        return;
    }
    const auto config = Config::Read();

    auto reportFailure = [this](const MMRRequest& req, TrackedAccountFetchStatus status, const std::string& detail) {
        if (req.reason == MMRRequestReason::Roster) {
            PublishRosterFailure(req);
        }
        if (req.reason == MMRRequestReason::TrackedAccount) {
            TrackedAccountFetchEvent event;
            event.primaryId = req.primaryId;
            event.status = status;
            event.detail = detail;
            NotifyTracked(req, std::move(event));
        }
    };
    auto fallbackOrFinish = [&](const MMRRequest& req, TrackedAccountFetchStatus status, const std::string& detail) {
        if (config.enable_mmr_tracking && !m_queue.IsRateLimited(std::chrono::steady_clock::now())) {
            if (FetchProfileTracker(req)) return;
        } else {
            reportFailure(req, status, detail);
        }
        FinishRequest(req);
    };

    if (res.updateRequired || res.httpResult == CustomApiFetchResult::AuthFailure ||
        res.httpResult == CustomApiFetchResult::UnusableData ||
        res.httpResult == CustomApiFetchResult::DisabledOrNotReady) {
        TrackedAccountFetchStatus status = TrackedAccountFetchStatus::Failed;
        std::string detail;
        if (res.updateRequired) {
            status = TrackedAccountFetchStatus::ProviderUnavailable;
            detail = "Update OmniStats to keep live ranks.";
        } else if (res.httpResult == CustomApiFetchResult::AuthFailure) {
            status = TrackedAccountFetchStatus::AuthRequired;
            detail = "The rank API rejected the request. Sign in again in Settings > Accounts.";
        } else if (res.httpCode == 404) {
            status = TrackedAccountFetchStatus::NotFound;
        } else if (res.httpResult == CustomApiFetchResult::DisabledOrNotReady) {
            status = TrackedAccountFetchStatus::ProviderUnavailable;
        }
        for (const auto& req : batch.requests)
            fallbackOrFinish(req, status, detail);
        return;
    }

    if (res.httpResult == CustomApiFetchResult::TransientError) {
        const auto delay = (std::max)(res.retryAfter, m_timings.transientRetryDelay);
        for (const auto& req : batch.requests) {
            if (!m_queue.ScheduleRetry(req, delay, "transient custom API failure")) {
                reportFailure(req, TrackedAccountFetchStatus::Failed, "The rank API is temporarily unavailable.");
                FinishRequest(req);
            }
        }
        return;
    }

    for (auto& pRes : res.playerResults) {
        auto reqIt = std::find_if(batch.requests.begin(), batch.requests.end(), [&](const MMRRequest& r) {
            return r.primaryId == pRes.request.primaryId &&
                   (r.reason != MMRRequestReason::TrackedAccount || r.trackedGeneration == pRes.request.trackedGeneration);
        });
        if (reqIt != batch.requests.end()) {
            if (!m_queue.IsCurrent(*reqIt)) continue;
            if (pRes.status == BatchPlayerStatus::Success) {
                PublishProfileResult(*reqIt, std::move(pRes.profile));
            } else {
                TrackedAccountFetchStatus status = TrackedAccountFetchStatus::Failed;
                if (pRes.errorCode == "update_required") {
                    status = TrackedAccountFetchStatus::ProviderUnavailable;
                } else if (pRes.status == BatchPlayerStatus::NotFound) {
                    status = TrackedAccountFetchStatus::NotFound;
                } else if (pRes.errorCode == "no_ranked_skills") {
                    status = TrackedAccountFetchStatus::NoRankedData;
                }
                const std::string msg = (pRes.errorCode == "update_required" && pRes.errorMessage.empty())
                                            ? "Update OmniStats to keep live ranks."
                                            : pRes.errorMessage;
                fallbackOrFinish(*reqIt, status, msg);
            }
        }
    }
    return;
}

bool MmrService::WorkerState::FetchProfile(MMRRequest req) {
    if (!m_queue.IsCurrent(req)) return false;

    const ConfigData config = Config::Read();
    const bool signedIn = m_accountClient ? m_accountClient->IsSignedIn(config) : !config.account_refresh_token.empty();
    const bool signedInPrimary = config.custom_api_enabled && signedIn;

    if (signedInPrimary) {
        CustomApiBatchResult response;
        const auto customResult = FetchProfileFromCustomApi(req, response);
        if (ShutdownDeadlineReached()) return false;
        if (!m_queue.IsCurrent(req)) return false;
        if (customResult == CustomApiFetchResult::SuccessFinished) return true;
        if (customResult == CustomApiFetchResult::RateLimited || customResult == CustomApiFetchResult::Maintenance)
            return HandleApiPause(req, response);
        const auto retryDelay = (std::max)(response.retryAfter, m_timings.transientRetryDelay);
        if (customResult == CustomApiFetchResult::AuthFailure) {
            if (req.reason == MMRRequestReason::TrackedAccount && !config.enable_mmr_tracking) {
                TrackedAccountFetchEvent event;
                event.primaryId = req.primaryId;
                event.status = TrackedAccountFetchStatus::AuthRequired;
                event.detail = "The rank API rejected the request. Sign in again in Settings > Accounts.";
                NotifyTracked(req, std::move(event));
                return false;
            }
        } else if (!config.enable_mmr_tracking) {
            if (customResult == CustomApiFetchResult::TransientError) {
                if (m_queue.ScheduleRetry(req, retryDelay, "transient custom API failure")) {
                    return true;
                }
                if (req.reason == MMRRequestReason::TrackedAccount) {
                    TrackedAccountFetchEvent event;
                    event.primaryId = req.primaryId;
                    event.status = TrackedAccountFetchStatus::Failed;
                    event.detail = "The rank API is temporarily unavailable.";
                    NotifyTracked(req, std::move(event));
                } else if (req.reason == MMRRequestReason::Roster) {
                    PublishRosterFailure(req);
                }
                return false;
            } else if (customResult == CustomApiFetchResult::UnusableData) {
                const auto now = std::chrono::steady_clock::now();
                if (m_queue.IsRateLimited(now)) {
                    if (req.reason == MMRRequestReason::TrackedAccount) {
                        TrackedAccountFetchEvent event;
                        event.primaryId = req.primaryId;
                        event.status = TrackedAccountFetchStatus::Failed;
                        event.detail = "The rank API returned no usable data.";
                        NotifyTracked(req, std::move(event));
                    } else if (req.reason == MMRRequestReason::Roster) {
                        PublishRosterFailure(req);
                    }
                    return false;
                }
            }
        } else {
            const auto now = std::chrono::steady_clock::now();
            if (m_queue.IsRateLimited(now)) {
                if (customResult == CustomApiFetchResult::TransientError &&
                    m_queue.ScheduleRetry(req, retryDelay, "transient custom API failure")) {
                    return true;
                }
                if (req.reason == MMRRequestReason::TrackedAccount) {
                    TrackedAccountFetchEvent event;
                    event.primaryId = req.primaryId;
                    event.status = TrackedAccountFetchStatus::RateLimited;
                    event.detail = "Rank lookups are paused by a rate limit.";
                    NotifyTracked(req, std::move(event));
                } else if (req.reason == MMRRequestReason::Roster) {
                    PublishRosterFailure(req);
                }
                return false;
            }
        }
    }
    return FetchProfileTracker(std::move(req));
}

bool MmrService::WorkerState::FetchProfileTracker(MMRRequest req) {
    if (!m_queue.IsCurrent(req)) return false;
    const ConfigData config = Config::Read();

    if (!config.enable_mmr_tracking) {
        if (req.reason == MMRRequestReason::TrackedAccount) {
            TrackedAccountFetchEvent event;
            event.primaryId = req.primaryId;
            event.status = TrackedAccountFetchStatus::ProviderUnavailable;
            event.detail = "Rank lookups are disabled.";
            NotifyTracked(req, std::move(event));
        } else if (req.reason == MMRRequestReason::Roster) {
            PublishRosterFailure(req);
        }
        return false;
    }

    TrackerFetchResult result;
    if (m_trackerProvider) {
        result = m_trackerProvider->FetchProfile(req);
    } else {
        result.failure = TrackerFetchFailure::Unavailable;
        result.detail = "The rank lookup component is not available.";
    }
    if (ShutdownDeadlineReached()) return false;
    if ((result.success || (result.transportError == 0 && result.statusCode == 200)) &&
        m_queue.ResetForbidden()) {
        std::cout << "[MmrService] Tracker.gg requests recovered; circuit breaker reset.\n";
    }

    if (result.success) {
        PublishProfileResult(req, std::move(result.profile));
        return true;
    }
    auto& detail = result.detail;

    if (result.failure == TrackerFetchFailure::Http) {
        if (result.statusCode == 403) {
            const auto breaker = m_queue.RequeueForbidden(req);
            if (!breaker) return false;
            std::cout << "[MmrService] Tracker.gg blocked requests (HTTP 403). Circuit breaker strike "
                      << breaker->first << "; pausing all Tracker requests for "
                      << std::chrono::duration_cast<std::chrono::seconds>(breaker->second).count()
                      << " seconds.\n";
            WakeWorker();
            return true;
        }
        if (result.statusCode == 429) {
            const auto retryDuration = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::seconds(result.retryAfterSeconds));
            const auto lockout = (std::max)(retryDuration, m_timings.rateLimitLockoutMinimum);
            m_queue.SetRateLimitedUntil(std::chrono::steady_clock::now() + lockout);
            WakeWorker();
            std::cout << "[MmrService] Rate limited by Tracker.gg (HTTP 429). Pausing requests for "
                      << std::chrono::duration_cast<std::chrono::seconds>(lockout).count() << " seconds.\n";
            if (m_queue.ScheduleRetry(req, lockout, "rate limited", true)) return true;
        } else if (result.transportError != 0 || result.statusCode == 408 ||
                   (result.statusCode >= 500 && result.statusCode <= 599)) {
            if (m_queue.ScheduleRetry(req, m_timings.transientRetryDelay, "transient Tracker failure")) return true;
        }
        detail = "Tracker returned HTTP " + std::to_string(result.statusCode) + ".";
    } else if (result.failure == TrackerFetchFailure::Incomplete) {
        if (m_queue.ScheduleRetry(req, m_timings.transientRetryDelay, "incomplete Tracker response")) return true;
        detail = "Tracker returned an incomplete response.";
    } else if (result.failure == TrackerFetchFailure::Invalid) {
        if (m_queue.ScheduleRetry(req, m_timings.transientRetryDelay, "invalid Tracker response")) return true;
        detail = "Tracker returned an invalid response.";
    }

    {
        if (req.reason == MMRRequestReason::TrackedAccount) {
            TrackedAccountFetchEvent event;
            event.primaryId = req.primaryId;
            if (result.failure == TrackerFetchFailure::Unsupported) {
                event.status = TrackedAccountFetchStatus::Unsupported;
            } else if (result.failure == TrackerFetchFailure::Unavailable) {
                event.status = TrackedAccountFetchStatus::ProviderUnavailable;
            } else if (result.failure == TrackerFetchFailure::Http && result.statusCode == 404) {
                event.status = TrackedAccountFetchStatus::NotFound;
            } else if (result.failure == TrackerFetchFailure::Http && result.statusCode == 429) {
                event.status = TrackedAccountFetchStatus::RateLimited;
            } else {
                event.status = TrackedAccountFetchStatus::Failed;
            }
            event.detail = detail;
            NotifyTracked(req, std::move(event));
        } else if (req.reason == MMRRequestReason::Roster) {
            PublishRosterFailure(req);
        }
        return false;
    }
}

void MmrService::WorkerState::FetchTrackedAccount(const std::string& primaryId, const std::string& name) {
    uint64_t generation = 0;
    if (m_queue.EnqueueTrackedAccount(primaryId, name, &generation) != TrackedEnqueueResult::Queued) return;
    auto req = m_queue.TakeTrackedAccount(primaryId, generation);
    if (!req) return;
    if (!FetchProfile(*req)) FinishRequest(*req);
}

bool MmrService::WorkerState::IsCustomApiActiveSource() const {
    const RankProvider p = CurrentRankProvider();
    return p == RankProvider::OmniStatsApi || p == RankProvider::OmniStatsApiWithTrackerFallback;
}

bool MmrService::WorkerState::IsRateLimited() const {
    const auto now = std::chrono::steady_clock::now();
    return IsCustomApiActiveSource() ? m_queue.IsApiRateLimited(now) : m_queue.IsRateLimited(now);
}

MmrServiceDetail::AssembledBatch MmrService::WorkerState::TakeNextCustomApiBatch() {
    const auto now = std::chrono::steady_clock::now();
    const auto reason = m_queue.NextBatchReason(now);
    if (!reason) return {};
    auto batch = m_queue.DrainBatchForReason(*reason, now, 0, 8);
    for (auto& req : batch.requests)
        StampDispatch(req);
    return batch;
}

std::optional<MMRRequest> MmrService::WorkerState::TakeNextTrackerRequest() {
    auto req = m_queue.PopNext(std::chrono::steady_clock::now(), IsCustomApiActiveSource());
    if (req) StampDispatch(*req);
    return req;
}

void MmrService::WorkerState::FinishRequest(const MMRRequest& req) {
    m_queue.Finish(req);
    if (req.reason == MMRRequestReason::PostMatch) {
        if (const auto mailbox = m_mailbox.lock()) mailbox->Post(PostMatchResult{req});
    }
}

void MmrService::WorkerState::WorkerLoop() {
    using Clock = std::chrono::steady_clock;
    const auto subscription = Config::SubscribeToRevision([weak = weak_from_this()] {
        if (const auto state = weak.lock()) state->WakeWorker();
    });
    while (m_isRunning) {
        if (m_workerTickForTests) m_workerTickForTests();
        const auto revision = Config::Revision();
        bool awaitingApproval = false;
        const RankProvider provider = CurrentRankProvider(&awaitingApproval);
        const bool useApi = provider == RankProvider::OmniStatsApi || provider == RankProvider::OmniStatsApiWithTrackerFallback;
        const auto now = Clock::now();
        {
            std::unique_lock lock(m_cvMutex);
            if (!m_isRunning) return;
            const auto next = provider == RankProvider::Unavailable ? std::nullopt : m_queue.NextDispatchTime(useApi);
            if (!next || *next > now) {
                auto deadline = next.value_or(Clock::time_point::max());
                if (awaitingApproval) deadline = (std::min)(deadline, now + std::chrono::seconds(30));
                const auto wake = [&, generation = m_wakeGeneration] {
                    return !m_isRunning || m_wakeGeneration != generation || Config::Revision() != revision;
                };
                if (deadline == Clock::time_point::max())
                    m_cv.wait(lock, wake);
                else
                    m_cv.wait_until(lock, deadline, wake);
                continue;
            }
        }
        if (useApi && !m_queue.HasReady(MMRRequestReason::PostMatch, now, true))
            DispatchBatch();
        else
            DispatchSingle(useApi);
    }
}

void MmrService::WorkerState::DispatchBatch() {
    const auto now = std::chrono::steady_clock::now();
    const auto reason = m_queue.NextBatchReason(now);
    if (!reason) return;
    const auto playlist = m_queue.FirstReadyPlaylist(*reason, now);
    if (!playlist) return;

    const auto higherPriorityReady = [&] {
        const auto current = std::chrono::steady_clock::now();
        return m_queue.HasReady(MMRRequestReason::PostMatch, current, true) ||
               (*reason == MMRRequestReason::TrackedAccount &&
                m_queue.HasReady(MMRRequestReason::Roster, current, true));
    };
    const auto deadline = now + m_timings.batchCoalesceWindow;
    while (m_isRunning && std::chrono::steady_clock::now() < deadline &&
           m_queue.ReadyCount(*reason, *playlist, std::chrono::steady_clock::now()) < kMaxCustomApiBatchSize) {
        if (higherPriorityReady()) return;
        std::unique_lock<std::mutex> lock(m_cvMutex);
        m_cv.wait_until(lock, (std::min)(deadline, std::chrono::steady_clock::now() + std::chrono::milliseconds(10)));
    }
    if (!m_isRunning || higherPriorityReady()) return;
    auto batch = m_queue.DrainBatch(*reason, *playlist, std::chrono::steady_clock::now(), 0, kMaxCustomApiBatchSize);
    for (auto& req : batch.requests) {
        StampDispatch(req);
        if (req.reason != MMRRequestReason::TrackedAccount) continue;
        TrackedAccountFetchEvent event;
        event.primaryId = req.primaryId;
        event.status = TrackedAccountFetchStatus::Fetching;
        NotifyTracked(req, std::move(event));
    }
    if (!batch.requests.empty()) ProcessCustomApiBatch(std::move(batch));
}

void MmrService::WorkerState::DispatchSingle(bool useApi) {
    const auto now = std::chrono::steady_clock::now();
    auto nextReq = m_queue.PopNextPostMatch(now, useApi);
    if (!nextReq) {
        nextReq = m_queue.PopNext(now, useApi);
    }
    if (!nextReq) return;

    MMRRequest req = std::move(*nextReq);
    StampDispatch(req);
    if (req.reason == MMRRequestReason::TrackedAccount) {
        TrackedAccountFetchEvent event;
        event.primaryId = req.primaryId;
        event.status = TrackedAccountFetchStatus::Fetching;
        NotifyTracked(req, std::move(event));
    }
    if (!FetchProfile(req)) {
        if (ShutdownDeadlineReached())
            m_queue.Finish(req);
        else
            FinishRequest(req);
    }
    std::unique_lock<std::mutex> lock(m_cvMutex);
    m_cv.wait_for(lock, m_timings.queueSpacing, [this] { return !m_isRunning; });
}

MMRProfileTotals MmrService::ExtractProfileTotals(const nlohmann::json& jsonResp) {
    MMRProfileTotals totals;
    if (!jsonResp.contains("data") || !jsonResp["data"].is_object() ||
        !jsonResp["data"].contains("segments") || !jsonResp["data"]["segments"].is_array()) {
        return totals;
    }
    for (const auto& seg : jsonResp["data"]["segments"]) {
        if (!seg.is_object()) continue;
        if (seg.contains("type") && seg["type"].is_string() && seg["type"] == "playlist") continue;
        if (!seg.contains("stats") || !seg["stats"].is_object()) continue;

        const auto& stats = seg["stats"];
        if (totals.totalWins < 0) {
            (void)TryReadStatValue(stats, {"wins", "Wins"}, totals.totalWins);
        }
    }
    return totals;
}
