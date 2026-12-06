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

#include <iostream>
#include <numeric>
#include <algorithm>
#include <chrono>
#include <unordered_set>

using namespace MmrServiceDetail;
MmrService::MmrService(std::shared_ptr<const LiveMatchStore> live,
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
      m_queue(timings) {
    if (!m_customProvider && m_accountClient) {
        m_customProvider = std::make_shared<OmniNetRankProvider>(m_accountClient, [this]() { return !m_isRunning.load(); }, m_timings);
    }
    if (!m_trackerProvider) {
        auto curlClient = std::make_shared<Http::CurlImpersonateHttpClient>(m_curlImpersonate);
        m_trackerProvider = std::make_shared<TrnRankProvider>(std::move(curlClient), [this]() { return !m_isRunning.load(); }, m_timings);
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

RankProvider MmrService::CurrentRankProvider() const {
    const ConfigData conf = Config::Read();
    const bool signedIn = m_accountClient ? m_accountClient->IsSignedIn(conf) : !conf.account_refresh_token.empty();
    return SelectActiveRankProvider(conf, signedIn);
}

void MmrService::Start() {
    if (m_isRunning) return;

    m_isRunning = true;
    m_workerThread = std::jthread(&MmrService::WorkerLoop, this);
    std::cout << "[MmrService] Background worker started.\n";
}
std::shared_ptr<CurlImpersonate> MmrService::GetCurlImpersonate() const {
    return m_curlImpersonate;
}

void MmrService::Stop() {
    m_isRunning = false;
    m_cv.notify_all();
    if (m_workerThread.joinable()) {
        m_workerThread.join();
    }
}

void MmrService::PublishRosterFailure(const MMRRequest& req) {
    if (const auto mailbox = m_mailbox.lock()) {
        mailbox->Post(RosterFetchFailed{req.primaryId, req.dispatchSessionGeneration, req.matchGeneration, req.localAccount});
    }
}

void MmrService::Enqueue(const std::string& primaryId, const std::string& name) {
    if (CurrentRankProvider() == RankProvider::Unavailable || primaryId.empty() || primaryId.starts_with("Unknown|")) return;
    CustomApiPlayerTarget target;
    if (!TryParseCustomApiTarget(primaryId, target)) {
        MMRRequest req{.primaryId = primaryId};
        StampDispatch(req);
        PublishRosterFailure(req);
        return;
    }
    if (m_queue.EnqueueRoster(primaryId, name, 0)) m_cv.notify_one();
}

void MmrService::EnqueuePostMatch(MMRRequest req) {
    req.notBefore = std::chrono::steady_clock::now() + m_timings.postMatchInitialDelay;
    if (m_queue.EnqueuePostMatch(std::move(req))) m_cv.notify_one();
}

void MmrService::RetryPostMatch(MMRRequest req, std::chrono::milliseconds delay) {
    --req.retriesRemaining;
    req.notBefore = std::chrono::steady_clock::now() + delay;
    if (m_queue.EnqueuePostMatch(std::move(req))) m_cv.notify_one();
}

TrackedEnqueueResult MmrService::EnqueueTrackedAccount(const std::string& primaryId, const std::string& name) {
    if (CurrentRankProvider() == RankProvider::Unavailable) return TrackedEnqueueResult::ProviderUnavailable;
    auto res = m_queue.EnqueueTrackedAccount(primaryId, name);
    if (res == TrackedEnqueueResult::Queued) {
        m_cv.notify_one();
    }
    return res;
}

void MmrService::CancelTrackedAccount(const std::string& primaryId) {
    m_queue.CancelTrackedAccount(primaryId);
}

void MmrService::SetTrackedAccountSink(TrackedAccountSink sink) {
    std::lock_guard<std::mutex> lock(m_sinkMutex);
    m_trackedSink = std::move(sink);
}

void MmrService::NotifyTracked(const MMRRequest& req, TrackedAccountFetchEvent event) {
    if (!m_queue.IsCurrent(req)) return;
    event.trackedGeneration = req.trackedGeneration;
    TrackedAccountSink sink;
    {
        std::lock_guard<std::mutex> lock(m_sinkMutex);
        sink = m_trackedSink;
    }
    if (sink) sink(event);
}

void MmrService::StampDispatch(MMRRequest& req) const {
    if (req.reason == MMRRequestReason::TrackedAccount || !m_live) return;
    const auto snapshot = m_live->GetSnapshot();
    req.dispatchSessionGeneration = snapshot->sessionGeneration;
    if (req.reason != MMRRequestReason::Roster) return;
    req.sessionGeneration = snapshot->sessionGeneration;
    req.matchGeneration = snapshot->activeMatchGeneration;
    req.localAccount = snapshot->myPrimaryId;
}

void MmrService::PublishProfileResult(const MMRRequest& req, NormalizedProfileResult profile) {
    if (req.reason == MMRRequestReason::TrackedAccount) {
        const bool hasPlaylist = std::any_of(profile.playlistMMRs.begin(), profile.playlistMMRs.end(),
                                             [](const auto& entry) { return entry.first != "best" && entry.second > 0; });
        TrackedAccountFetchEvent event;
        event.primaryId = req.primaryId;
        event.status = hasPlaylist || profile.seasonRewards ? TrackedAccountFetchStatus::Success : TrackedAccountFetchStatus::NoRankedData;
        event.profile = std::move(profile);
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

CustomApiFetchResult MmrService::FetchProfileFromCustomApi(const MMRRequest& req) {
    CustomApiPlayerTarget target;
    if (!TryParseCustomApiTarget(req.primaryId, target)) return CustomApiFetchResult::UnusableData;
    if (!m_customProvider) return CustomApiFetchResult::DisabledOrNotReady;
    MmrServiceDetail::AssembledBatch batch;
    batch.playlist = req.playlist;
    batch.playlistId = PlaylistMetadata::ApiPlaylistId(req.playlist);
    batch.requests.push_back(req);
    auto res = m_customProvider->FetchBatch(batch);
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

void MmrService::ProcessCustomApiBatch(MmrServiceDetail::AssembledBatch batch) {
    std::erase_if(batch.requests, [this](const MMRRequest& req) { return !m_queue.IsCurrent(req); });
    if (batch.requests.empty()) return;
    if (!m_customProvider) {
        for (const auto& req : batch.requests) {
            m_queue.Finish(req);
        }
        return;
    }

    auto res = m_customProvider->FetchBatch(batch);
    const auto now = std::chrono::steady_clock::now();
    if (res.httpResult == CustomApiFetchResult::TransientError && res.httpCode == 429) {
        m_queue.SetRateLimitedUntil(now + (res.rateLimitLockout > std::chrono::steady_clock::duration::zero()
                                               ? res.rateLimitLockout
                                               : m_timings.rateLimitLockoutMinimum));
    }
    std::erase_if(batch.requests, [this](const MMRRequest& req) { return !m_queue.IsCurrent(req); });
    if (batch.requests.empty()) return;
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
    // Only a batch-wide failure gives up post-match reconciliation when the Tracker fallback also fails.
    auto fallbackOrFinish = [&](const MMRRequest& req, TrackedAccountFetchStatus status, const std::string& detail,
                                bool batchFailed) {
        if (config.enable_mmr_tracking && !m_queue.IsRateLimited(now)) {
            if (FetchProfileTracker(req)) return;
            if (batchFailed) {
                FinishRequest(req);
                return;
            }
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
            fallbackOrFinish(req, status, detail, true);
        return;
    }

    if (res.httpResult == CustomApiFetchResult::TransientError) {
        const auto delay = (res.httpCode == 429 && res.rateLimitLockout > std::chrono::steady_clock::duration::zero())
                               ? std::chrono::duration_cast<std::chrono::milliseconds>(res.rateLimitLockout)
                               : m_timings.transientRetryDelay;
        const char* reason = (res.httpCode == 429) ? "custom API rate limited" : "transient custom API failure";
        for (const auto& req : batch.requests) {
            if (!m_queue.ScheduleRetry(req, delay, reason)) {
                reportFailure(req,
                              res.httpCode == 429 ? TrackedAccountFetchStatus::RateLimited : TrackedAccountFetchStatus::Failed,
                              res.httpCode == 429 ? "The rank API is rate limiting requests." : "The rank API is temporarily unavailable.");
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
                fallbackOrFinish(*reqIt, status, msg, false);
            }
        }
    }
    return;
}

bool MmrService::FetchProfile(MMRRequest req) {
    if (!m_queue.IsCurrent(req)) return false;

    const ConfigData config = Config::Read();
    const bool signedIn = m_accountClient ? m_accountClient->IsSignedIn(config) : !config.account_refresh_token.empty();
    const bool signedInPrimary = config.custom_api_enabled && signedIn;

    if (signedInPrimary) {
        const auto customResult = FetchProfileFromCustomApi(req);
        if (!m_queue.IsCurrent(req)) return false;
        if (customResult == CustomApiFetchResult::SuccessFinished) return true;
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
                if (m_queue.ScheduleRetry(req, m_timings.transientRetryDelay, "transient custom API failure")) {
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
                    m_queue.ScheduleRetry(req, m_timings.transientRetryDelay, "transient custom API failure")) {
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

bool MmrService::FetchProfileTracker(MMRRequest req) {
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
            m_cv.notify_one();
            return true;
        }
        if (result.statusCode == 429) {
            const auto retryDuration = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::seconds(result.retryAfterSeconds));
            const auto lockout = (std::max)(retryDuration, m_timings.rateLimitLockoutMinimum);
            m_queue.SetRateLimitedUntil(std::chrono::steady_clock::now() + lockout);
            std::cout << "[MmrService] Rate limited by Tracker.gg (HTTP 429). Pausing requests for "
                      << std::chrono::duration_cast<std::chrono::seconds>(lockout).count() << " seconds.\n";
            if (m_queue.ScheduleRetry(req, lockout, "rate limited")) return true;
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

void MmrService::FetchTrackedAccount(const std::string& primaryId, const std::string& name) {
    uint64_t generation = 0;
    if (m_queue.EnqueueTrackedAccount(primaryId, name, &generation) != TrackedEnqueueResult::Queued) return;
    auto req = m_queue.TakeTrackedAccount(primaryId, generation);
    if (!req) return;
    if (!FetchProfile(*req)) FinishRequest(*req);
}

bool MmrService::IsCustomApiActiveSource() const {
    const RankProvider p = CurrentRankProvider();
    return p == RankProvider::OmniStatsApi || p == RankProvider::OmniStatsApiWithTrackerFallback;
}

bool MmrService::IsRateLimited() const {
    return m_queue.IsRateLimited(std::chrono::steady_clock::now());
}

MmrServiceDetail::AssembledBatch MmrService::TakeNextCustomApiBatch() {
    const auto now = std::chrono::steady_clock::now();
    const auto reason = m_queue.NextBatchReason(now);
    if (!reason) return {};
    auto batch = m_queue.DrainBatchForReason(*reason, now, 0, 8);
    for (auto& req : batch.requests)
        StampDispatch(req);
    return batch;
}

std::optional<MMRRequest> MmrService::TakeNextTrackerRequest() {
    auto req = m_queue.PopNext(std::chrono::steady_clock::now());
    if (req) StampDispatch(*req);
    return req;
}

void MmrService::FinishRequest(const MMRRequest& req) {
    m_queue.Finish(req);
    if (req.reason == MMRRequestReason::PostMatch) {
        if (const auto mailbox = m_mailbox.lock()) mailbox->Post(PostMatchResult{req});
    }
}

void MmrService::WorkerLoop() {
    while (m_isRunning) {
        const RankProvider provider = CurrentRankProvider();
        if (provider == RankProvider::Unavailable) {
            std::unique_lock<std::mutex> lock(m_cvMutex);
            m_cv.wait_for(lock, std::chrono::milliseconds(500), [this]() {
                return !m_isRunning || CurrentRankProvider() != RankProvider::Unavailable;
            });
            continue;
        }

        const auto now = std::chrono::steady_clock::now();
        if (m_queue.IsRateLimited(now)) {
            std::unique_lock<std::mutex> lock(m_cvMutex);
            m_cv.wait_until(lock, now + std::chrono::milliseconds(500));
            continue;
        }
        if (m_queue.HasReady(MMRRequestReason::PostMatch, now)) {
            DispatchSingle(provider);
            continue;
        }

        if (provider == RankProvider::OmniStatsApi || provider == RankProvider::OmniStatsApiWithTrackerFallback) {
            DispatchBatch(provider);
        } else {
            DispatchSingle(provider);
        }
    }
}

void MmrService::DispatchBatch(RankProvider provider) {
    const auto now = std::chrono::steady_clock::now();
    const auto reason = m_queue.NextBatchReason(now);
    if (!reason) {
        DispatchSingle(provider);
        return;
    }
    const auto playlist = m_queue.FirstReadyPlaylist(*reason, now);
    if (!playlist) return;

    const auto higherPriorityReady = [&] {
        const auto current = std::chrono::steady_clock::now();
        return m_queue.HasReady(MMRRequestReason::PostMatch, current) ||
               (*reason == MMRRequestReason::TrackedAccount &&
                m_queue.HasReady(MMRRequestReason::Roster, current));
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

void MmrService::DispatchSingle(RankProvider /*provider*/) {
    const auto now = std::chrono::steady_clock::now();
    auto nextReq = m_queue.PopNextPostMatch(now);
    if (!nextReq) {
        nextReq = m_queue.PopNext(now);
    }
    if (!nextReq) {
        std::unique_lock<std::mutex> lock(m_cvMutex);
        m_cv.wait_for(lock, std::chrono::milliseconds(50));
        return;
    }

    MMRRequest req = std::move(*nextReq);
    StampDispatch(req);
    if (req.reason == MMRRequestReason::TrackedAccount) {
        TrackedAccountFetchEvent event;
        event.primaryId = req.primaryId;
        event.status = TrackedAccountFetchStatus::Fetching;
        NotifyTracked(req, std::move(event));
    }
    if (!FetchProfile(req)) FinishRequest(req);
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
