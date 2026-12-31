#include "../SessionTestState.hpp"
#include "../LiveMatchStoreTestAccess.hpp"
#include "../TestWait.hpp"
#include <gtest/gtest.h>
#include "core/game/PlaylistMetadata.hpp"
#include "core/game/RankTiers.hpp"
#include "network/omninet/OmniNet.hpp"
#include "network/mmr/MmrService.hpp"
#include "ScriptedRanks.hpp"
#include "MmrTestTimings.hpp"
#include "network/http/CurlImpersonate.hpp"
#include "network/api/AccountClient.hpp"
#include "network/mmr/MmrServiceDetail.hpp"
#include "core/state/SessionState.hpp"
#include "core/state/LiveMatchStore.hpp"
#include "core/config/Config.hpp"
#include "database/DatabaseManager.hpp"
#include "database/sqlite/Connection.hpp"

using namespace MmrServiceDetail;
#include <chrono>
#include <thread>
#include <cstdarg>
#include <atomic>
#include <future>
#include <latch>
#include <condition_variable>

class MmrServiceTestAccess {
  public:
    static void SetWorkerTick(MmrService& service, std::function<void()> tick) {
        service.SetWorkerTickForTests(std::move(tick));
    }
};

TEST(MmrTimingsTest, DefaultsUseProductionDurations) {
    const MmrTimings timings;
    EXPECT_EQ(timings.postMatchInitialDelay, std::chrono::milliseconds(2500));
    EXPECT_EQ(timings.stalePostMatchRetryDelay, std::chrono::seconds(3));
    EXPECT_EQ(timings.leftMatchPollDelay, std::chrono::minutes(1));
    EXPECT_EQ(timings.transientRetryDelay, std::chrono::seconds(3));
    EXPECT_EQ(timings.queueSpacing, std::chrono::milliseconds(1500));
    EXPECT_EQ(timings.rateLimitLockoutMinimum, std::chrono::seconds(120));
    EXPECT_EQ(timings.forbiddenLockoutFirst, std::chrono::minutes(5));
    EXPECT_EQ(timings.forbiddenLockoutSecond, std::chrono::minutes(15));
    EXPECT_EQ(timings.forbiddenLockoutMaximum, std::chrono::minutes(30));
    EXPECT_EQ(timings.forbiddenAttemptDelay, std::chrono::milliseconds(500));
    EXPECT_EQ(timings.batchCoalesceWindow, std::chrono::milliseconds(300));
}

TEST(MmrTimingsTest, QueueUsesInjectedForbiddenLockouts) {
    MmrRequestQueue queue(FastMmrTimings());
    MMRRequest request;
    const auto first = queue.RequeueForbidden(request);
    const auto second = queue.RequeueForbidden(request);
    const auto third = queue.RequeueForbidden(request);
    ASSERT_TRUE(first);
    ASSERT_TRUE(second);
    ASSERT_TRUE(third);
    EXPECT_EQ(first->second, std::chrono::milliseconds(50));
    EXPECT_EQ(second->second, std::chrono::milliseconds(100));
    EXPECT_EQ(third->second, std::chrono::milliseconds(150));
}

TEST(MmrRequestQueueTest, PostMatchWaitsForRateLimitExpiration) {
    MmrRequestQueue queue;
    const auto now = std::chrono::steady_clock::now();
    MMRRequest request;
    request.matchGuid = "match";
    request.notBefore = now;
    ASSERT_TRUE(queue.EnqueuePostMatch(request));
    queue.SetRateLimitedUntil(now + std::chrono::seconds(10));
    EXPECT_FALSE(queue.PopNextPostMatch(now));
    EXPECT_EQ(queue.PendingCount(), 1u);
    auto ready = queue.PopNextPostMatch(now + std::chrono::seconds(10));
    ASSERT_TRUE(ready);
    EXPECT_EQ(ready->matchGuid, "match");
}

TEST(MmrRequestQueueTest, AccountApiLimitLeavesPostMatchAndTrackerReady) {
    using namespace std::chrono_literals;
    MmrRequestQueue queue;
    ASSERT_EQ(queue.EnqueueTrackedAccount("Steam|1", ""), TrackedEnqueueResult::Queued);
    queue.PauseApi(MMRRequestReason::TrackedAccount, {.httpResult = CustomApiFetchResult::RateLimited, .retryAfter = 30s});
    ASSERT_TRUE(queue.EnqueuePostMatch({.primaryId = "Steam|2", .matchGuid = "post"}));
    const auto now = std::chrono::steady_clock::now();
    ASSERT_TRUE(queue.NextDispatchTime(true));
    EXPECT_LE(*queue.NextDispatchTime(true), now);
    EXPECT_TRUE(queue.PopNextPostMatch(now, true));
    EXPECT_FALSE(queue.NextBatchReason(now));
    EXPECT_TRUE(queue.NextBatchReason(now + 30s));
    EXPECT_TRUE(queue.PopNext(now, false));
}

TEST(MmrRequestQueueTest, FreshServerProfileDefersOnlyChecksForTheSamePlayer) {
    using namespace std::chrono_literals;
    MmrRequestQueue queue;
    ASSERT_TRUE(queue.EnqueuePostMatch({.primaryId = "Steam|1", .matchGuid = "early"}));
    ASSERT_TRUE(queue.EnqueuePostMatch({.primaryId = "Steam|2", .matchGuid = "unrelated"}));
    ASSERT_TRUE(queue.EnqueueRoster("Steam|1", "", 1));
    const auto now = std::chrono::steady_clock::now();
    queue.DeferPlayerChecks("Steam|1", now + 17s);
    const auto first = queue.PopNextPostMatch(now);
    ASSERT_TRUE(first);
    EXPECT_EQ(first->matchGuid, "unrelated");
    EXPECT_FALSE(queue.PopNextPostMatch(now + 16s));
    EXPECT_FALSE(queue.PopNext(now + 16s));
    EXPECT_TRUE(queue.PopNextPostMatch(now + 17s));
    EXPECT_TRUE(queue.PopNext(now + 17s));
}

TEST(MmrRequestQueueTest, CancelledCompletionAndRetriesCannotAffectReplacement) {
    MmrRequestQueue queue(FastMmrTimings());
    int retryNotices = 0;
    queue.SetTrackedRetryCallback([&](const MMRRequest&, std::chrono::milliseconds, bool) { ++retryNotices; });
    ASSERT_EQ(queue.EnqueueTrackedAccount("Steam|1", "old"), TrackedEnqueueResult::Queued);
    auto old = queue.PopNext(std::chrono::steady_clock::now());
    ASSERT_TRUE(old);
    queue.CancelTrackedAccount("Steam|1");
    ASSERT_EQ(queue.EnqueueTrackedAccount("Steam|1", "new"), TrackedEnqueueResult::Queued);
    queue.Finish(*old);
    EXPECT_EQ(queue.EnqueueTrackedAccount("Steam|1", "duplicate"), TrackedEnqueueResult::AlreadyQueued);
    EXPECT_FALSE(queue.ScheduleRetry(*old, std::chrono::milliseconds(0), "stale"));
    EXPECT_FALSE(queue.RequeueForbidden(*old));
    EXPECT_EQ(retryNotices, 0);
    EXPECT_EQ(queue.PendingCount(), 1u);
    EXPECT_TRUE(queue.IsRateLimited(std::chrono::steady_clock::now()));
    EXPECT_TRUE(queue.ResetForbidden());
    queue.SetRateLimitedUntil({});
    auto replacement = queue.PopNext(std::chrono::steady_clock::now());
    ASSERT_TRUE(replacement);
    EXPECT_NE(old->trackedGeneration, replacement->trackedGeneration);
    EXPECT_EQ(replacement->name, "new");
    ASSERT_TRUE(queue.ScheduleRetry(*replacement, std::chrono::milliseconds(0), "current"));
    EXPECT_EQ(retryNotices, 1);
    auto retry = queue.PopNext(std::chrono::steady_clock::now());
    ASSERT_TRUE(retry);
    EXPECT_EQ(retry->trackedGeneration, replacement->trackedGeneration);
    queue.Finish(*retry);
    EXPECT_EQ(queue.EnqueueTrackedAccount("Steam|1", "next"), TrackedEnqueueResult::Queued);
}

TEST(MmrRequestQueueTest, DeletingHistoryRetiresOnlyMatchWorkAndProtectsNewRequests) {
    MmrRequestQueue queue;
    ASSERT_TRUE(queue.EnqueueRoster("Steam|1", "old", 0));
    const auto old = queue.PopNext(std::chrono::steady_clock::now());
    ASSERT_TRUE(old);
    ASSERT_TRUE(queue.EnqueueRoster("Steam|2", "teammate", 0));
    ASSERT_TRUE(queue.EnqueuePostMatch({.primaryId = "Steam|1", .matchGuid = "old-match"}));
    ASSERT_EQ(queue.EnqueueTrackedAccount("Steam|1", "tracked"), TrackedEnqueueResult::Queued);

    queue.CancelMatchRequests();
    EXPECT_FALSE(queue.IsCurrent(*old));
    EXPECT_FALSE(queue.ScheduleRetry(*old, std::chrono::milliseconds(0), "stale"));
    EXPECT_FALSE(queue.HasPendingPostMatch("old-match"));
    auto tracked = queue.PopNext(std::chrono::steady_clock::now());
    ASSERT_TRUE(tracked);
    EXPECT_EQ(tracked->reason, MMRRequestReason::TrackedAccount);
    EXPECT_TRUE(queue.IsCurrent(*tracked));
    EXPECT_TRUE(queue.Empty());

    EXPECT_TRUE(queue.EnqueueRoster("Steam|1", "new", 1));
    queue.Finish(*old);
    EXPECT_FALSE(queue.EnqueueRoster("Steam|1", "duplicate", 1));
    const auto fresh = queue.PopNext(std::chrono::steady_clock::now());
    ASSERT_TRUE(fresh);
    EXPECT_TRUE(queue.IsCurrent(*fresh));
    EXPECT_EQ(fresh->name, "new");
}

TEST(MmrRequestQueueTest, CancellationDuringRetryCallbackDoesNotRequeueOldRequest) {
    MmrRequestQueue queue(FastMmrTimings());
    ASSERT_EQ(queue.EnqueueTrackedAccount("Steam|1", "old"), TrackedEnqueueResult::Queued);
    auto old = queue.PopNext(std::chrono::steady_clock::now());
    ASSERT_TRUE(old);
    queue.SetTrackedRetryCallback([&](const MMRRequest&, std::chrono::milliseconds, bool) {
        queue.CancelTrackedAccount("Steam|1");
        EXPECT_EQ(queue.EnqueueTrackedAccount("Steam|1", "new"), TrackedEnqueueResult::Queued);
    });
    EXPECT_FALSE(queue.ScheduleRetry(*old, std::chrono::milliseconds(0), "stale"));
    ASSERT_EQ(queue.PendingCount(), 1u);
    auto replacement = queue.PopNext(std::chrono::steady_clock::now());
    ASSERT_TRUE(replacement);
    EXPECT_EQ(replacement->name, "new");
    queue.Finish(*old);
    EXPECT_EQ(queue.EnqueueTrackedAccount("Steam|1", "duplicate"), TrackedEnqueueResult::AlreadyQueued);
}

typedef size_t (*WriteCallbackType)(void*, size_t, size_t, void*);
typedef size_t (*HeaderCallbackType)(char*, size_t, size_t, void*);
static WriteCallbackType g_write_callback = nullptr;
static void* g_write_data = nullptr;
static HeaderCallbackType g_header_callback = nullptr;
static void* g_header_data = nullptr;
static std::string g_mock_response = "";
static std::string g_mock_headers = "";
static long g_mock_response_code = 200;
static std::string g_mock_url = "";
static std::string g_mock_post_fields = "";
static long g_mock_custom_api_response_code = 0;
static std::string g_mock_custom_api_response = "";
static int g_mock_perform_res = 0;
static int g_mock_custom_api_perform_res = 0;
static std::atomic<int> g_mock_perform_count{0};
static std::string g_mock_impersonation_profile;
static std::string g_mock_user_agent_header;
static std::vector<std::string> g_mock_request_headers;
static std::vector<long> g_mock_custom_api_status_sequence;
static std::function<OmniNet::Response(const OmniNet::Request&)> g_mock_refresh_fn;
static CURLcode mock_easy_setopt(CURL*, CURLoption option, ...) {
    va_list args;
    va_start(args, option);
    if (option == CURLOPT_URL) {
        const char* u = va_arg(args, const char*);
        if (u) g_mock_url = u;
    } else if (option == CURLOPT_POSTFIELDS) {
        const char* p = va_arg(args, const char*);
        if (p) g_mock_post_fields = p;
    } else if (option == CURLOPT_WRITEFUNCTION) {
        g_write_callback = va_arg(args, WriteCallbackType);
    } else if (option == CURLOPT_WRITEDATA) {
        g_write_data = va_arg(args, void*);
    } else if (option == CURLOPT_HEADERFUNCTION) {
        g_header_callback = va_arg(args, HeaderCallbackType);
    } else if (option == CURLOPT_HEADERDATA) {
        g_header_data = va_arg(args, void*);
    }
    va_end(args);
    return CURLE_OK;
}

static CURLcode mock_easy_perform(CURL*) {
    g_mock_perform_count.fetch_add(1);
    long code = g_mock_response_code;
    const std::string* body = &g_mock_response;
    int res = g_mock_perform_res;
    if (g_mock_custom_api_response_code > 0 && (g_mock_url.find("/v1/ranks") != std::string::npos || g_mock_url.find("/v1/pro/ranks") != std::string::npos)) {
        code = g_mock_custom_api_status_sequence.empty()
                   ? g_mock_custom_api_response_code
                   : g_mock_custom_api_status_sequence.front();
        body = &g_mock_custom_api_response;
        if (g_mock_custom_api_perform_res != 0) {
            res = g_mock_custom_api_perform_res;
        }
    }
    if (g_header_callback && g_header_data && !g_mock_headers.empty()) {
        g_header_callback((char*)g_mock_headers.data(), 1, g_mock_headers.size(), g_header_data);
    }
    if (g_write_callback && g_write_data && !body->empty()) {
        g_write_callback((void*)body->data(), 1, body->size(), g_write_data);
    }
    return static_cast<CURLcode>(res);
}

static CURLcode mock_easy_getinfo(CURL*, CURLINFO info, ...) {
    va_list args;
    va_start(args, info);
    if (info == CURLINFO_RESPONSE_CODE) {
        long* code = va_arg(args, long*);
        if (g_mock_custom_api_response_code > 0 && (g_mock_url.find("/v1/ranks") != std::string::npos || g_mock_url.find("/v1/pro/ranks") != std::string::npos)) {
            if (!g_mock_custom_api_status_sequence.empty() &&
                (g_mock_url.find("/v1/ranks") != std::string::npos || g_mock_url.find("/v1/pro/ranks") != std::string::npos)) {
                *code = g_mock_custom_api_status_sequence.front();
                g_mock_custom_api_status_sequence.erase(g_mock_custom_api_status_sequence.begin());
                va_end(args);
                return CURLE_OK;
            }
            *code = g_mock_custom_api_response_code;
        } else {
            *code = g_mock_response_code;
        }
    }
    va_end(args);
    return CURLE_OK;
}

static void mock_easy_cleanup(CURL*) {}
static void mock_slist_free_all(struct curl_slist*) {}
static struct curl_slist* mock_slist_append(struct curl_slist*, const char* str) {
    const std::string header = str ? str : "";
    g_mock_request_headers.push_back(header);
    if (header.rfind("User-Agent: ", 0) == 0) {
        g_mock_user_agent_header = header;
    }
    return reinterpret_cast<struct curl_slist*>(1);
}
static CURL* mock_easy_init() {
    return reinterpret_cast<CURL*>(1);
}
static std::string g_mock_escaped_value;
static char* mock_easy_escape(CURL*, const char* value, int length) {
    g_mock_escaped_value.assign(value, static_cast<size_t>(length));
    return g_mock_escaped_value.data();
}
static void mock_curl_free(void*) {}
static int mock_easy_impersonate(CURL*, const char* profile, int) {
    g_mock_impersonation_profile = profile ? profile : "";
    return 0;
}

class MmrServiceTest : public ::testing::Test {
  protected:
    void SetUp() override {
        originalConfig = Config::Read();
        Config::Update([](ConfigData& config) { config.enable_mmr_tracking = true; }, false);
        g_mock_perform_count.store(0);
        g_mock_response_code = 200;
        g_mock_headers.clear();
        g_mock_response.clear();
        g_mock_post_fields.clear();
        g_mock_impersonation_profile.clear();
        g_mock_user_agent_header.clear();
        g_mock_request_headers.clear();
        g_mock_custom_api_status_sequence.clear();
        accountClient = std::make_shared<AccountClient>();
        accountClient->ResetForTests();
        g_mock_perform_res = 0;
        g_mock_custom_api_perform_res = 0;
        sessionState = std::make_shared<SessionState>();
        LiveMatchStoreTestAccess::SetLocalPrimaryId(*sessionState->liveMatch, "Steam|123");
        fetcher = std::make_shared<MmrService>(sessionState->liveMatch, accountClient, nullptr, nullptr, FastMmrTimings());
        core.emplace(*sessionState);
        ranks.emplace(*core, *sessionState);
        ResetMailbox();
        OmniNet::SetTransportForTesting([](const OmniNet::Request& req) {
            OmniNet::Response res;
            if (req.op == OmniNet::Op::Ranks) {
                g_mock_perform_count.fetch_add(1);
                g_mock_post_fields = req.payload;
                if (g_mock_custom_api_perform_res != 0) {
                    res.transportError = g_mock_custom_api_perform_res;
                    return res;
                }
                long code = g_mock_custom_api_response_code > 0 ? g_mock_custom_api_response_code : 200;
                if (!g_mock_custom_api_status_sequence.empty()) {
                    code = g_mock_custom_api_status_sequence.front();
                    g_mock_custom_api_status_sequence.erase(g_mock_custom_api_status_sequence.begin());
                }
                res.status = code;
                res.body = g_mock_custom_api_response;
                return res;
            }
            if (req.op == OmniNet::Op::AuthRefresh) {
                if (g_mock_refresh_fn) return g_mock_refresh_fn(req);
            }
            return res;
        });

        auto curl = fetcher->GetCurlImpersonate();
        ASSERT_NE(curl, nullptr);
        curl->easy_perform = mock_easy_perform;
        curl->easy_getinfo = mock_easy_getinfo;
        curl->easy_setopt = mock_easy_setopt;
        curl->easy_cleanup = mock_easy_cleanup;
        curl->slist_free_all = mock_slist_free_all;
        curl->slist_append = mock_slist_append;
        curl->easy_init = mock_easy_init;
        curl->easy_escape = mock_easy_escape;
        curl->free_ptr = mock_curl_free;
        curl->easy_impersonate = mock_easy_impersonate;
        curl->SetReadyForTests(true);
    }

    void TearDown() override {
        g_mock_url.clear();
        g_mock_post_fields.clear();
        g_mock_custom_api_response_code = 0;
        g_mock_custom_api_response.clear();
        g_mock_request_headers.clear();
        g_mock_custom_api_status_sequence.clear();
        accountClient->ResetForTests();
        Config::Update([this](ConfigData& config) { config = originalConfig; }, false);
        g_mock_perform_res = 0;
        g_mock_custom_api_perform_res = 0;
        fetcher.reset();
        accountClient.reset();
    }

    void SetUpSignedInDeviceAuth(bool enableMmrTracking = false) {
        auto& account = *accountClient;
        AccountClient::DeviceKeyPair keyPair;
        account.EnsureDeviceKey(&keyPair);
        Config::Update([&](ConfigData& c) {
            c.enable_mmr_tracking = enableMmrTracking;
            c.custom_api_enabled = true;
            c.account_refresh_token = "valid_refresh_token";
            c.account_signed_in_name = "SignedInPlayer";
            c.account_device_public_id = keyPair.publicId;
        },
                       false);
        account.SyncFromConfig();
        account.SetClockForTests([]() { return 1700000000; });
        account.SetCachedAccessTokenForTests("bearer_token_abc", 1700000900);
    }

    void EnqueuePostMatch(const std::string& guid,
                          bool won,
                          int previousMmr = 1200,
                          int previousMatches = 50,
                          const std::string& playlist = "2v2",
                          bool previousMmrIsPlaylistSpecific = true) {
        SideEffects effects;
        effects.postMatchMmrRefresh = PostMatchMmrRefresh{"Steam|123", "Player", guid, playlist, previousMmr,
                                                          previousMatches, previousMmrIsPlaylistSpecific, won};
        SeedTrackerBoundary(*effects.postMatchMmrRefresh);
        auto ready = ranks->Prepare(std::move(effects));
        if (ready.fetchPostMatch) fetcher->EnqueuePostMatch(std::move(*ready.fetchPostMatch));
    }

    void RegisterMatch(const PostMatchMmrRefresh& refresh) {
        SideEffects effects;
        effects.postMatchMmrRefresh = refresh;
        SeedTrackerBoundary(*effects.postMatchMmrRefresh);
        ranks->Prepare(std::move(effects));
    }

    void EnqueueDestroyedMatch(
        const std::string& guid,
        int previousMmr = 1200,
        int previousMatches = 50,
        const std::string& playlist = "2v2",
        std::array<int, 2> score = {0, 0}) {
        PendingDestroyedMatchMmrRefresh pending;
        pending.matchGuid = guid;
        pending.primaryId = "Steam|123";
        pending.name = "Player";
        pending.playlist = playlist;
        pending.localTeam = 0;
        pending.score = score;
        pending.previousMmr = previousMmr;
        pending.previousMatches = previousMatches;
        pending.previousMmrIsPlaylistSpecific = true;
        pending.validCompetitiveMatch = true;
        PrepareDestroyed(pending);
    }

    void PrepareDestroyed(const PendingDestroyedMatchMmrRefresh& pending) {
        LiveMatchStoreTestAccess::Update(*sessionState->liveMatch, [&](MatchState& match) {
            auto& capture = match.pendingDestroyedMatches[pending.matchGuid];
            capture.matchGuid = pending.matchGuid;
            capture.myPrimaryId = pending.primaryId;
            capture.playlistId = PlaylistMetadata::ApiPlaylistId(pending.playlist);
            capture.mode = pending.playlist;
            capture.myTeam = pending.localTeam;
            capture.roundEverStarted = true;
            capture.localPlayerWasActive = true;
            capture.sessionGeneration = match.sessionGeneration;
        });
        SideEffects effects;
        effects.provisionalSaveSnapshot.emplace().ratingCapture = MatchRatingCapture{pending.matchGuid, 1};
        effects.pendingDestroyedMatch = pending;
        SeedTrackerBoundary(*effects.pendingDestroyedMatch);
        ranks->Prepare(std::move(effects));
    }

    void ResetMailbox() {
        mailbox = std::make_shared<SessionMailbox>();
        fetcher->SetMailbox(mailbox);
    }

    void DrainRanks() {
        ranks->Drain(*mailbox, fetcher.get());
        ResetMailbox();
    }

    CustomApiFetchResult FetchCustom(const MMRRequest& request) {
        const auto result = fetcher->FetchProfileFromCustomApi(request);
        DrainRanks();
        return result;
    }

    void ProcessBatch(AssembledBatch batch) {
        for (auto& request : batch.requests)
            request.localAccount = sessionState->liveMatch->GetSnapshot()->myPrimaryId;
        fetcher->ProcessCustomApiBatch(std::move(batch));
        DrainRanks();
    }

    void FetchRosterProfile(const std::string& playerId, const std::string& name) {
        ResetMailbox();
        fetcher->Enqueue(playerId, name);
        const auto req = fetcher->TakeNextTrackerRequest();
        ASSERT_TRUE(req);
        if (!fetcher->FetchProfile(*req)) fetcher->FinishRequest(*req);
        DrainRanks();
    }

    bool HasPendingDestroyedMatch(const std::string& guid) {
        return LiveMatchStoreTestAccess::Update(*sessionState->liveMatch, [&](MatchState& match) { return match.pendingDestroyedMatches.contains(guid); });
    }

    std::shared_ptr<SessionState> sessionState;
    std::shared_ptr<MmrService> fetcher;
    std::shared_ptr<AccountClient> accountClient;
    std::optional<SessionCore> core;
    std::optional<ScriptedRanks> ranks;
    std::shared_ptr<SessionMailbox> mailbox;

    ConfigData originalConfig;
};

TEST_F(MmrServiceTest, IdleWorkerWakesForQueuedWorkAtTheLockoutDeadline) {
    using namespace std::chrono_literals;
    using Clock = std::chrono::steady_clock;
    std::mutex mutex;
    std::condition_variable cv;
    int ticks = 0;
    std::promise<Clock::time_point> dispatch;
    auto dispatchedAt = dispatch.get_future();
    MmrServiceTestAccess::SetWorkerTick(*fetcher, [&] {
        std::lock_guard lock(mutex);
        ++ticks;
        cv.notify_all();
    });
    fetcher->SetTrackedAccountSink([&](const TrackedAccountFetchEvent& event) {
        if (event.status == TrackedAccountFetchStatus::Fetching) dispatch.set_value(Clock::now());
    });
    g_mock_response_code = 404;
    fetcher->Start();
    {
        std::unique_lock lock(mutex);
        EXPECT_TRUE(cv.wait_for(lock, 1s, [&] { return ticks >= 1; }));
        EXPECT_FALSE(cv.wait_for(lock, 150ms, [&] { return ticks > 1; }));
    }

    const auto deadline = Clock::now() + 150ms;
    fetcher->Queue().SetRateLimitedUntil(deadline);
    EXPECT_EQ(fetcher->EnqueueTrackedAccount("Steam|456", "Player"), TrackedEnqueueResult::Queued);
    EXPECT_EQ(dispatchedAt.wait_until(deadline + 1s), std::future_status::ready);
    fetcher->Stop();
    if (dispatchedAt.wait_for(0ms) == std::future_status::ready) EXPECT_GE(dispatchedAt.get(), deadline);
}

TEST_F(MmrServiceTest, StopWaitsForInFlightRankResultAndLeavesQueuedFetchUnpublished) {
    using namespace std::chrono_literals;
    constexpr auto inFlightId = "Epic|test_epic_id";
    constexpr auto queuedId = "Epic|queued_epic_id";
    SetUpSignedInDeviceAuth();
    LiveMatchStoreTestAccess::Update(*sessionState->liveMatch, [&](MatchState& match) {
        match.roster[inFlightId] = PlayerData{.primaryId = inFlightId};
        match.roster[queuedId] = PlayerData{.primaryId = queuedId};
    });

    std::promise<void> entered;
    auto enteredFuture = entered.get_future();
    std::promise<bool> cancellation;
    auto cancellationFuture = cancellation.get_future();
    std::latch releaseResponse(1);
    int rankRequests = 0;

    OmniNet::SetTransportForTesting([&](const OmniNet::Request& request) -> OmniNet::Response {
        if (request.op != OmniNet::Op::Ranks) return {};
        if (++rankRequests != 1) return {.status = 500};
        entered.set_value();
        const auto deadline = std::chrono::steady_clock::now() + 2s;
        while (request.shouldAbort && !request.shouldAbort() && std::chrono::steady_clock::now() < deadline)
            std::this_thread::sleep_for(1ms);
        cancellation.set_value(request.shouldAbort && request.shouldAbort());
        releaseResponse.wait();
        return {.status = 200, .body = R"({"players":[{"platform":"Epic","account_id":"test_epic_id","skills":[{"playlist":11,"mmr":1250,"tier":14,"division":2,"matches_played":45}]}]})"};
    });

    fetcher->Start();
    fetcher->Enqueue(inFlightId, "In flight");
    const auto enteredStatus = enteredFuture.wait_for(2s);
    EXPECT_EQ(enteredStatus, std::future_status::ready);
    if (enteredStatus == std::future_status::ready) {
        fetcher->Enqueue(queuedId, "Queued");
    }
    auto stopped = std::async(std::launch::async, [&] {
        const auto start = std::chrono::steady_clock::now();
        fetcher->Stop();
        return std::chrono::steady_clock::now() - start;
    });
    const auto cancellationStatus = cancellationFuture.wait_for(1s);
    EXPECT_EQ(cancellationStatus, std::future_status::ready);
    if (cancellationStatus == std::future_status::ready) {
        EXPECT_TRUE(cancellationFuture.get());
        EXPECT_EQ(stopped.wait_for(20ms), std::future_status::timeout);
    }
    releaseResponse.count_down();
    const auto elapsed = stopped.get();
    OmniNet::SetTransportForTesting({});
    DrainRanks();

    EXPECT_LT(elapsed, 1s);
    RecordProperty("stop_us", std::chrono::duration_cast<std::chrono::microseconds>(elapsed).count());
    const auto snapshot = sessionState->liveMatch->GetSnapshot();
    EXPECT_EQ(rankRequests, 1);
    EXPECT_TRUE(snapshot->roster.at(inFlightId).fetched);
    EXPECT_EQ(snapshot->roster.at(inFlightId).mmr, 1250);
    EXPECT_FALSE(snapshot->roster.at(queuedId).fetched);
}

TEST_F(MmrServiceTest, FetchProfileSuccess) {
    g_mock_response_code = 200;
    g_mock_response = R"({"data": {"segments": [{"stats": {"rating": {"value": 1200}}}]}})";

    fetcher->Start();
    fetcher->Enqueue("epic_123", "TestPlayer");

    // Allow worker thread to process
    std::this_thread::sleep_for(std::chrono::milliseconds(200));

    fetcher->Stop();
    SUCCEED();
}

TEST_F(MmrServiceTest, FetchProfileNotFound) {
    g_mock_response_code = 404;

    fetcher->Start();
    fetcher->Enqueue("epic_404", "MissingPlayer");

    std::this_thread::sleep_for(std::chrono::milliseconds(200));

    fetcher->Stop();
    SUCCEED();
}

TEST_F(MmrServiceTest, FetchProfileServerError) {
    g_mock_response_code = 500;

    fetcher->Start();
    fetcher->Enqueue("epic_500", "ServerErrPlayer");

    std::this_thread::sleep_for(std::chrono::milliseconds(200));

    fetcher->Stop();
    SUCCEED();
}

TEST_F(MmrServiceTest, FetchProfileRateLimitedPausesQueue) {
    g_mock_response_code = 429;
    g_mock_headers = "Retry-After: 90\r\n";

    fetcher->Start();
    fetcher->Enqueue("Epic|429", "RateLimitedPlayer");

    std::this_thread::sleep_for(std::chrono::milliseconds(100));

    EXPECT_TRUE(fetcher->IsRateLimited());
    const int attempts = g_mock_perform_count.load();
    EnqueuePostMatch("rate-limited-post-match", true);
    std::this_thread::sleep_for(std::chrono::milliseconds(650));
    EXPECT_EQ(g_mock_perform_count.load(), attempts);

    fetcher->Stop();
}

TEST(MmrServiceTournamentRankTest, UsesTournamentMmrThresholds) {
    EXPECT_EQ(RankTiers::GetTournamentTierForMmr(1421), "Grand Champion I Div I");
    EXPECT_EQ(RankTiers::GetTournamentTierForMmr(1537), "Grand Champion I Div IV");
    EXPECT_EQ(RankTiers::GetTournamentTierForMmr(1561), "Grand Champion II Div I");
    EXPECT_EQ(RankTiers::GetTournamentTierForMmr(1701), "Grand Champion III Div I");
    EXPECT_EQ(RankTiers::GetTournamentTierForMmr(1861), "Supersonic Legend");
}

TEST(MmrServiceTournamentRankTest, KeepsBoundaryGapsInPreviousDivision) {
    EXPECT_EQ(RankTiers::GetTournamentTierForMmr(1560), "Grand Champion I Div IV");
    EXPECT_EQ(RankTiers::GetTournamentTierForMmr(1530), "Grand Champion I Div III");
    EXPECT_EQ(RankTiers::GetTournamentTierForMmr(0), "Unranked");
}

TEST(MmrServicePlaylistRankThresholdsTest, UsesPlaylistSpecificMmrThresholds) {
    // Casual has no ranks
    EXPECT_EQ(RankTiers::GetRankTierForPlaylistMmr("casual", 1500), "Unranked");
    EXPECT_EQ(RankTiers::GetRankTierForPlaylistMmr("casual", 698), "Unranked");

    // 1v1 specific thresholds (playlist 10)
    EXPECT_EQ(RankTiers::GetRankTierForPlaylistMmr("1v1", 586), "Gold III Div II");
    EXPECT_EQ(RankTiers::GetRankTierForPlaylistMmr("1v1", 815), "Diamond I Div I");
    EXPECT_EQ(RankTiers::GetRankTierForPlaylistMmr("1v1", 995), "Champion I Div I");
    EXPECT_EQ(RankTiers::GetRankTierForPlaylistMmr("1v1", 1341), "Supersonic Legend");

    // 2v2 specific thresholds (playlist 11)
    EXPECT_EQ(RankTiers::GetRankTierForPlaylistMmr("2v2", 1075), "Champion I Div I");
    EXPECT_EQ(RankTiers::GetRankTierForPlaylistMmr("2v2", 1114), "Champion I Div II");
    EXPECT_EQ(RankTiers::GetRankTierForPlaylistMmr("2v2", 1860), "Supersonic Legend");

    // 3v3 specific thresholds (playlist 13)
    EXPECT_EQ(RankTiers::GetRankTierForPlaylistMmr("3v3", 699), "Platinum I Div IV");
    EXPECT_EQ(RankTiers::GetRankTierForPlaylistMmr("3v3", 1075), "Champion I Div I");

    // Tournament thresholds (playlist 34)
    EXPECT_EQ(RankTiers::GetRankTierForPlaylistMmr("t", 1061), "Champion I Div I");
    EXPECT_EQ(RankTiers::GetRankTierForPlaylistMmr("t", 1122), "Champion I Div II");

    // Extra modes thresholds (hoops, rumble, dropshot, snowday, heatseeker)
    EXPECT_EQ(RankTiers::GetRankTierForPlaylistMmr("hoops", 880), "Diamond III Div II");
    EXPECT_EQ(RankTiers::GetRankTierForPlaylistMmr("rumble", 995), "Champion I Div I");
    EXPECT_EQ(RankTiers::GetRankTierForPlaylistMmr("dropshot", 895), "Champion I Div I");
    EXPECT_EQ(RankTiers::GetRankTierForPlaylistMmr("snowday", 921), "Champion I Div I");
    EXPECT_EQ(RankTiers::GetRankTierForPlaylistMmr("heatseeker", 955), "Champion I Div I");
    // Zero or negative MMR
    EXPECT_EQ(RankTiers::GetRankTierForPlaylistMmr("2v2", 0), "Unranked");
    EXPECT_EQ(RankTiers::GetRankTierForPlaylistMmr("1v1", -10), "Unranked");
}

TEST(MmrServicePlaylistMappingTest, MapsExtraModesToSeparatePlaylists) {
    EXPECT_EQ(PlaylistMetadata::TrackerKey(10), "1v1");
    EXPECT_EQ(PlaylistMetadata::TrackerKey(11), "2v2");
    EXPECT_EQ(PlaylistMetadata::TrackerKey(13), "3v3");
    EXPECT_EQ(PlaylistMetadata::TrackerKey(27), "hoops");
    EXPECT_EQ(PlaylistMetadata::TrackerKey(28), "rumble");
    EXPECT_EQ(PlaylistMetadata::TrackerKey(29), "dropshot");
    EXPECT_EQ(PlaylistMetadata::TrackerKey(30), "snowday");
    EXPECT_EQ(PlaylistMetadata::TrackerKey(34), "t");
    EXPECT_EQ(PlaylistMetadata::TrackerKey(43), "heatseeker");
    EXPECT_EQ(PlaylistMetadata::TrackerKey(63), "heatseeker");
    EXPECT_EQ(PlaylistMetadata::TrackerKey(0), "casual");
    // Gameplay playlist IDs are not automatically Tracker segment IDs.
    EXPECT_EQ(PlaylistMetadata::TrackerKey(2), "");
    EXPECT_EQ(PlaylistMetadata::TrackerKey(999), "");
}

TEST(MmrServiceProfileTotalsTest, ExtractsOverviewWins) {
    nlohmann::json response = {
        {"data", {{"segments", nlohmann::json::array({{{"type", "overview"}, {"stats", {{"wins", {{"value", 60}}}}}}, {{"type", "playlist"}, {"stats", {{"wins", {{"value", 999}}}}}}})}}}};

    MMRProfileTotals totals = MmrService::ExtractProfileTotals(response);
    EXPECT_EQ(totals.totalWins, 60);
}

TEST(MmrServicePostMatchTest, UsesPlaylistHistoryInsteadOfIncorrectBestMmrFallback) {
    EXPECT_EQ(MmrReconciler::ResolvePostMatchBaseline(788, false, std::array{630.0f}), 630);
    EXPECT_EQ(MmrReconciler::ResolvePostMatchBaseline(788, false, {}), 788);
}

TEST(MmrServicePostMatchTest, KeepsFinalizedPlaylistBaselineWhenRosterFetchMovesAhead) {
    EXPECT_EQ(MmrReconciler::ResolvePostMatchBaseline(630, true, std::array{630.0f, 667.0f}), 630);
}

TEST(MmrServicePostMatchTest, EstimatesFromRecentNormalChanges) {
    const std::vector<float> history = {1182.0f, 1191.0f, 1200.0f};

    EXPECT_EQ(MmrReconciler::EstimatePostMatchMmr(1200, true, history), 1209);
    EXPECT_EQ(MmrReconciler::EstimatePostMatchMmr(1200, false, history), 1191);
}

TEST(MmrServicePostMatchTest, HistorySuppliesTheStepWithoutReplacingTheChosenOpening) {
    const std::array history{1190.0f, 1180.0f};

    EXPECT_EQ(MmrReconciler::EstimatePostMatchMmr(1200, false, history), 1190);
    EXPECT_EQ(MmrReconciler::EstimatePostMatchMmr(1200, true, history), 1210);
}

TEST(MmrServicePostMatchTest, IgnoresCumulativeJumpsAndUsesDefaultDelta) {
    const std::vector<float> history = {1200.0f, 1218.0f};

    EXPECT_EQ(MmrReconciler::EstimatePostMatchMmr(1218, true, history), 1227);
    EXPECT_EQ(MmrReconciler::EstimatePostMatchMmr(1218, false, history), 1209);
}

TEST_F(MmrServiceTest, NormalPublishedUpdateCreatesOneConfirmedOwnedPoint) {
    EnqueuePostMatch("normal", true);

    ranks->Reply("normal", 1209, 51);

    const auto points = PlaylistMatchPoints(*sessionState, "2v2");
    ASSERT_EQ(points.size(), 1u);
    EXPECT_EQ(points[0].matchGuid, "normal");
    EXPECT_EQ(points[0].mmr, 1209);
    EXPECT_EQ(points[0].trackerMatchesPlayed, 51);
    EXPECT_TRUE(points[0].trackerCovered);
    EXPECT_FALSE(points[0].valueEstimated);
}

TEST_F(MmrServiceTest, CasualPostMatchUsesTheSingleCasualBucket) {
    EnqueuePostMatch("casual-published", true, 900, 30, "casual");

    ranks->Reply(
        "casual-published", 912, 31);

    const auto points =
        PlaylistMatchPoints(*sessionState, "casual");
    ASSERT_EQ(points.size(), 1u);
    EXPECT_EQ(points[0].matchGuid, "casual-published");
    EXPECT_EQ(points[0].mmr, 912);
    EXPECT_EQ(points[0].trackerMatchesPlayed, 31);
    EXPECT_TRUE(points[0].trackerCovered);
    EXPECT_FALSE(points[0].valueEstimated);

    EnqueuePostMatch("casual-flat", false, 912, 31, "casual");
    ranks->Reply("casual-flat", 912, 32);
    const auto pending = PlaylistMatchPoints(*sessionState, "casual");
    ASSERT_EQ(pending.size(), 2u);
    EXPECT_FALSE(pending.back().trackerCovered);
    EXPECT_TRUE(pending.back().valueEstimated);
    ranks->Reply("casual-flat", 903, 32);
    const auto updated = PlaylistMatchPoints(*sessionState, "casual");
    ASSERT_EQ(updated.size(), 2u);
    EXPECT_TRUE(updated.back().trackerCovered);
    EXPECT_EQ(updated.back().mmr, 903);
}

TEST_F(MmrServiceTest, StaleResponseStillCreatesOneProvisionalOwnedPoint) {
    EnqueuePostMatch("stale", true);

    ranks->Reply("stale", 1200, 50);

    const auto points = PlaylistMatchPoints(*sessionState, "2v2");
    ASSERT_EQ(points.size(), 1u);
    EXPECT_EQ(points[0].matchGuid, "stale");
    EXPECT_EQ(points[0].mmr, 1209);
    EXPECT_FALSE(points[0].trackerCovered);
    EXPECT_TRUE(points[0].valueEstimated);
}

TEST_F(MmrServiceTest, ProfilePublicationRejectsStaleGenerationAndNonlocalIdentityForHistory) {
    LiveMatchStoreTestAccess::Update(*sessionState->liveMatch, [](MatchState& match) {
        match.myPrimaryId = "current";
        match.sessionGeneration = 7;
        match.inMatch = true;
        match.matchGuid = "active";
        match.roster["other"] = PlayerData{.primaryId = "other"};
    });
    MMRRequest request;
    request.primaryId = "other";
    request.sessionGeneration = 6;
    NormalizedProfileResult profile;
    profile.bestMmr = 1300;
    profile.playlistMMRs["2v2"] = 1300;

    core->Process({ProfileResult{request, profile}, SessionTimestamp::Now()});
    auto snapshot = sessionState->liveMatch->GetSnapshot();
    EXPECT_FALSE(snapshot->roster.at("other").fetched);
    EXPECT_TRUE(snapshot->preMatchMmrByGuid.empty());
    EXPECT_TRUE(snapshot->sessionGraph->accounts.empty());

    request.primaryId = "current";
    core->Process({ProfileResult{request, profile}, SessionTimestamp::Now()});
    snapshot = sessionState->liveMatch->GetSnapshot();
    EXPECT_TRUE(snapshot->preMatchMmrByGuid.empty());
    EXPECT_TRUE(snapshot->sessionGraph->accounts.empty());

    request.sessionGeneration = 7;
    core->Process({ProfileResult{request, profile}, SessionTimestamp::Now()});
    snapshot = sessionState->liveMatch->GetSnapshot();
    ASSERT_TRUE(snapshot->preMatchMmrByGuid.count("active"));
    EXPECT_EQ(snapshot->preMatchMmrByGuid.at("active").playlistMmrs.at("2v2"), 1300);
    EXPECT_EQ(snapshot->sessionGraph->mmrOwnerPrimaryId, "current");
}

TEST_F(MmrServiceTest, ProvisionalPublicationRejectsOldSessionAndKeepsOwnerHistoriesSeparate) {
    core->Process({SelectIdentity{"current"}, SessionTimestamp::Now()});
    RegisterMatch({"other", "Other", "old-session", "2v2", 1200, 50, true, true});
    LiveMatchStoreTestAccess::Update(*sessionState->liveMatch, [](MatchState& match) {
        match.StartNewSession(1700000000);
        match.SeedGraphOpening("current", "2v2", {1400, GraphOpeningSource::Profile});
    });
    const auto before = sessionState->liveMatch->GetSnapshot()->sessionGraph;
    ranks->Reply("old-session", 1200, 50);
    const auto afterOldReply = sessionState->liveMatch->GetSnapshot()->sessionGraph;
    EXPECT_EQ(afterOldReply->mmrOwnerPrimaryId, "current");
    EXPECT_EQ(afterOldReply->FindAccount("other"), nullptr);
    EXPECT_EQ(RawGraphValues(afterOldReply->FindPlaylist("2v2")), (std::vector<float>{1400.0f}));
    EXPECT_EQ(afterOldReply, before);

    RegisterMatch({"other", "Other", "other-match", "2v2", 1200, 50, true, true, true});
    const auto afterProvisional = sessionState->liveMatch->GetSnapshot()->sessionGraph;
    ranks->Reply("other-match", 1200, 50);
    const auto graph = sessionState->liveMatch->GetSnapshot()->sessionGraph;
    EXPECT_EQ(graph, afterProvisional);
    EXPECT_EQ(graph->mmrOwnerPrimaryId, "current");
    EXPECT_EQ(graph->FindPlaylist("2v2"), before->FindPlaylist("2v2"));
    EXPECT_EQ(RawGraphValues(graph->FindPlaylist("2v2")), (std::vector<float>{1400.0f}));
    const auto* other = graph->FindAccount("other");
    ASSERT_NE(other, nullptr);
    const auto* series = other->FindPlaylist("2v2");
    ASSERT_NE(series, nullptr);
    EXPECT_EQ(RawGraphValues(series), (std::vector<float>{1209.0f}));
    ASSERT_EQ(series->raw.size(), 1u);
    EXPECT_EQ(series->raw[0].matchGuid, "other-match");
    EXPECT_TRUE(series->raw[0].valueEstimated);
    EXPECT_TRUE(sessionState->liveMatch->GetSnapshot()->sessionTotals.mmrChangeByPlaylist.empty());
}

TEST_F(MmrServiceTest, ReplyWithZeroCountDoesNotEstablishAnOpening) {
    EnqueuePostMatch("missing-pre-match", true, 0, -1);

    ranks->Reply("missing-pre-match", 1200, 0);

    auto points = PlaylistMatchPoints(*sessionState, "2v2");
    ASSERT_EQ(points.size(), 1u);
    EXPECT_EQ(points[0].matchGuid, "missing-pre-match");
    EXPECT_EQ(points[0].mmr, 1200);
    EXPECT_FALSE(points[0].trackerCovered);
    EXPECT_TRUE(points[0].valueEstimated);
    EXPECT_EQ(points[0].trackerMatchesPlayed, -1);

    ranks->Reply("missing-pre-match", 1200, 1);
    points = PlaylistMatchPoints(*sessionState, "2v2");
    ASSERT_EQ(points.size(), 1u);
    EXPECT_EQ(points[0].mmr, 1200);
    EXPECT_EQ(points[0].trackerMatchesPlayed, -1);
    EXPECT_FALSE(points[0].trackerCovered);
    EXPECT_TRUE(points[0].valueEstimated);
}

TEST_F(MmrServiceTest, PlacementCanObservePostWithCapturedCountButNoNumericPre) {
    EnqueuePostMatch("first-placement", true, 0, 0, "2v2", false);
    ranks->Reply("first-placement", 1200, 1);

    const auto points = PlaylistMatchPoints(*sessionState, "2v2");
    ASSERT_EQ(points.size(), 1u);
    EXPECT_EQ(points[0].mmr, 1200);
    EXPECT_EQ(points[0].trackerMatchesPlayed, 1);
    EXPECT_TRUE(points[0].trackerCovered);
    EXPECT_FALSE(points[0].valueEstimated);
    EXPECT_TRUE(sessionState->liveMatch->GetSnapshot()->sessionTotals.mmrChangeByPlaylist.empty());
}

TEST_F(MmrServiceTest, MissingBaselineRemainsPendingUntilPlaylistInitialMmrExists) {
    EnqueuePostMatch("delayed-baseline", false, 0, -1);
    ranks->Reply("delayed-baseline", 0, -1);
    EXPECT_TRUE(PlaylistMatchPoints(*sessionState, "2v2").empty());

    LiveMatchStoreTestAccess::Update(*sessionState->liveMatch, [](MatchState& match) {
        match.SeedGraphOpening("Steam|123", "2v2", {1200, GraphOpeningSource::Covered});
    });
    ranks->Reply("delayed-baseline", 0, -1);

    const auto points = PlaylistMatchPoints(*sessionState, "2v2");
    ASSERT_EQ(points.size(), 1u);
    EXPECT_EQ(points[0].matchGuid, "delayed-baseline");
    EXPECT_EQ(points[0].mmr, 1191);
    EXPECT_FALSE(points[0].trackerCovered);
    EXPECT_TRUE(points[0].valueEstimated);
}

TEST_F(MmrServiceTest, PlaylistReconciliationStateDoesNotCrossContaminate) {
    EnqueuePostMatch("twos-pending", true, 1200, 50, "2v2");
    ranks->Reply("twos-pending", 1200, 50);

    EnqueuePostMatch("threes-published", true, 900, 100, "3v3");
    ranks->Reply("threes-published", 909, 101);

    auto twos = PlaylistMatchPoints(*sessionState, "2v2");
    auto threes = PlaylistMatchPoints(*sessionState, "3v3");
    ASSERT_EQ(twos.size(), 1u);
    ASSERT_EQ(threes.size(), 1u);
    EXPECT_EQ(twos[0].matchGuid, "twos-pending");
    EXPECT_TRUE(twos[0].valueEstimated);
    EXPECT_FALSE(twos[0].trackerCovered);
    EXPECT_EQ(threes[0].matchGuid, "threes-published");
    EXPECT_EQ(threes[0].mmr, 909);
    EXPECT_FALSE(threes[0].valueEstimated);
    EXPECT_TRUE(threes[0].trackerCovered);

    ranks->Reply("twos-pending", 1209, 51);
    twos = PlaylistMatchPoints(*sessionState, "2v2");
    ASSERT_EQ(twos.size(), 1u);
    EXPECT_EQ(twos[0].mmr, 1209);
    EXPECT_FALSE(twos[0].valueEstimated);
    EXPECT_TRUE(twos[0].trackerCovered);
}

TEST_F(MmrServiceTest, MatchesPlayedCounterRollbackStartsNewPublicationEpoch) {
    EnqueuePostMatch("old-season", true, 1200, 100, "2v2");
    ranks->Reply("old-season", 1209, 101);
    auto points = PlaylistMatchPoints(*sessionState, "2v2");
    ASSERT_EQ(points.size(), 1u);
    EXPECT_TRUE(points[0].trackerCovered);
    EXPECT_FALSE(points[0].valueEstimated);

    // Tracker's per-playlist counter can reset between seasons. With no
    // unresolved matches from the old epoch, the lower pre-match count is the
    // authoritative baseline for the next reconciliation chain.
    EnqueuePostMatch("new-season", true, 1000, 0, "2v2");
    ranks->Reply("new-season", 1009, 1);

    points = PlaylistMatchPoints(*sessionState, "2v2");
    ASSERT_EQ(points.size(), 2u);
    EXPECT_EQ(points[1].matchGuid, "new-season");
    EXPECT_EQ(points[1].mmr, 1009);
    EXPECT_EQ(points[1].trackerMatchesPlayed, 1);
    EXPECT_TRUE(points[1].trackerCovered);
    EXPECT_FALSE(points[1].valueEstimated);
}

TEST_F(MmrServiceTest, DelayedCumulativeUpdatePreservesOnePointPerMatch) {
    EnqueuePostMatch("match-a", true);
    ranks->Reply("match-a", 1200, 50);
    EnqueuePostMatch("match-b", true);

    ranks->Reply("match-b", 1218, 52);

    const auto points = PlaylistMatchPoints(*sessionState, "2v2");
    ASSERT_EQ(points.size(), 2u);
    EXPECT_EQ(points[0].matchGuid, "match-a");
    EXPECT_EQ(points[0].mmr, 1209);
    EXPECT_TRUE(points[0].trackerCovered);
    EXPECT_TRUE(points[0].valueEstimated);
    EXPECT_EQ(points[1].matchGuid, "match-b");
    EXPECT_EQ(points[1].mmr, 1218);
    EXPECT_TRUE(points[1].trackerCovered);
    EXPECT_FALSE(points[1].valueEstimated);
    ASSERT_EQ(sessionState->liveMatch->GetSnapshot()->sessionGraph->FindPlaylist("2v2")->raw.size(), 2u);
}

TEST_F(MmrServiceTest, UnexplainedGainAcrossWinAndLossKeepsTheObservedRatingWithoutCreditingTheLoss) {
    EnqueuePostMatch("win", true);
    ranks->Reply("win", 1200, 50);
    EnqueuePostMatch("loss", false);

    ranks->Reply("loss", 1215, 52);

    const auto points = PlaylistMatchPoints(*sessionState, "2v2");
    ASSERT_EQ(points.size(), 2u);
    EXPECT_EQ(points[0].mmr, 1209);
    EXPECT_EQ(points[0].matchDelta, 9);
    EXPECT_FALSE(points[1].matchDelta);
    EXPECT_EQ(points[1].matchGuid, "loss");
    EXPECT_EQ(points[1].mmr, 1215);
    EXPECT_TRUE(points[0].trackerCovered);
    EXPECT_TRUE(points[0].valueEstimated);
    EXPECT_TRUE(points[1].trackerCovered);
    EXPECT_FALSE(points[1].valueEstimated);
}

TEST_F(MmrServiceTest, EarlyForfeitEstimateStaysDirectionalAfterNextWin) {
    EnqueuePostMatch(
        "early-forfeit", false, 1274, 352);
    ranks->Reply(
        "early-forfeit", 1274, 352);
    EnqueuePostMatch(
        "next-win", true, 1274, 352);

    ranks->Reply(
        "next-win", 1273, 354);

    const auto points =
        PlaylistMatchPoints(*sessionState, "2v2");
    ASSERT_EQ(points.size(), 2u);
    EXPECT_EQ(points[0].matchGuid, "early-forfeit");
    EXPECT_EQ(points[0].mmr, 1264);
    EXPECT_EQ(points[0].matchDelta, -10);
    EXPECT_EQ(points[1].matchGuid, "next-win");
    EXPECT_EQ(points[1].mmr, 1273);
    EXPECT_EQ(points[1].matchDelta, 9);
    EXPECT_TRUE(points[0].valueEstimated);
    EXPECT_FALSE(points[1].valueEstimated);
}

TEST_F(MmrServiceTest, LargeCorrectionDoesNotReverseKnownLoss) {
    EnqueuePostMatch("large-correction-win", true);
    ranks->Reply(
        "large-correction-win", 1200, 50);
    EnqueuePostMatch("large-correction-loss", false);

    ranks->Reply(
        "large-correction-loss", 1220, 52);

    const auto points =
        PlaylistMatchPoints(*sessionState, "2v2");
    ASSERT_EQ(points.size(), 2u);
    EXPECT_EQ(points[0].mmr, 1209);
    EXPECT_EQ(points[1].mmr, 1220);
    EXPECT_FALSE(points[1].matchDelta);
    const auto graph = sessionState->liveMatch->GetSnapshot()->sessionGraph;
    EXPECT_TRUE(graph->FindPlaylist("2v2")->visible.back().breakBefore);
    EXPECT_TRUE(points[0].valueEstimated);
    EXPECT_FALSE(points[1].valueEstimated);
}

TEST_F(MmrServiceTest, TwoWinsWithSmallCumulativeGainRemainIncreasing) {
    EnqueuePostMatch("small-win-a", true);
    ranks->Reply("small-win-a", 1200, 50);
    EnqueuePostMatch("small-win-b", true);

    ranks->Reply("small-win-b", 1205, 52);

    const auto points = PlaylistMatchPoints(*sessionState, "2v2");
    ASSERT_EQ(points.size(), 2u);
    EXPECT_EQ(points[0].matchGuid, "small-win-a");
    EXPECT_EQ(points[0].mmr, 1202);
    EXPECT_EQ(points[1].matchGuid, "small-win-b");
    EXPECT_EQ(points[1].mmr, 1205);
    EXPECT_GT(points[1].mmr, points[0].mmr);
    EXPECT_TRUE(points[0].trackerCovered);
    EXPECT_TRUE(points[0].valueEstimated);
    EXPECT_TRUE(points[1].trackerCovered);
    EXPECT_FALSE(points[1].valueEstimated);
}

TEST_F(MmrServiceTest, ChangedRatingWithoutMatchAdvanceDoesNotConsumePendingMatch) {
    EnqueuePostMatch("not-published", true);

    ranks->Reply("not-published", 1209, 50);

    auto points = PlaylistMatchPoints(*sessionState, "2v2");
    ASSERT_EQ(points.size(), 1u);
    EXPECT_FALSE(points[0].trackerCovered);
    EXPECT_TRUE(points[0].valueEstimated);
    EXPECT_EQ(points[0].mmr, 1209);

    ranks->Reply("not-published", 1218, 51);
    points = PlaylistMatchPoints(*sessionState, "2v2");
    ASSERT_EQ(points.size(), 1u);
    EXPECT_TRUE(points[0].trackerCovered);
    EXPECT_FALSE(points[0].valueEstimated);
    EXPECT_EQ(points[0].mmr, 1218);
}

TEST_F(MmrServiceTest, PlacementCountBeforeRatingDoesNotShiftObservedResults) {
    EnqueuePostMatch("g1", false, 400, -1, "2v2", false);
    ranks->Reply("g1", 400, 1);
    EnqueuePostMatch("g2", true, 440, 1);
    ranks->Reply("g2", 452, 2);
    EnqueuePostMatch("g3", true, 452, 2);
    ranks->Reply("g3", 514, 3);

    const auto points = PlaylistMatchPoints(*sessionState, "2v2");
    const auto game1 = std::ranges::find(points, "g1", &GraphSample::matchGuid);
    const auto game2 = std::ranges::find(points, "g2", &GraphSample::matchGuid);
    const auto game3 = std::ranges::find(points, "g3", &GraphSample::matchGuid);
    if (game1 != points.end()) EXPECT_TRUE(game1->valueEstimated);
    ASSERT_NE(game2, points.end());
    EXPECT_EQ(game2->mmr, 452);
    EXPECT_TRUE(game2->trackerCovered);
    EXPECT_FALSE(game2->valueEstimated);
    ASSERT_NE(game3, points.end());
    EXPECT_EQ(game3->mmr, 514);
    EXPECT_TRUE(game3->trackerCovered);
    EXPECT_FALSE(game3->valueEstimated);
}

TEST_F(MmrServiceTest, MissingFetchedCountLeavesBothMatchesUncovered) {
    EnqueuePostMatch("missing-count-a", true);
    ranks->Reply("missing-count-a", 1209, -1);
    EnqueuePostMatch("missing-count-b", true);
    ranks->Reply("missing-count-b", 1218, -1);

    const auto points = PlaylistMatchPoints(*sessionState, "2v2");
    ASSERT_EQ(points.size(), 2u);
    EXPECT_EQ(points[0].matchGuid, "missing-count-a");
    EXPECT_EQ(points[0].mmr, 1209);
    EXPECT_FALSE(points[0].trackerCovered);
    EXPECT_TRUE(points[0].valueEstimated);
    EXPECT_EQ(points[1].matchGuid, "missing-count-b");
    EXPECT_FALSE(points[1].trackerCovered);
    EXPECT_TRUE(points[1].valueEstimated);
}

TEST_F(MmrServiceTest, CountlessRepliesDoNotConsumeAnAttributableLaterCount) {
    EnqueuePostMatch("countless-a", true, 1200, 50);
    ranks->Reply("countless-a", 1209, -1);
    EnqueuePostMatch("countless-b", true, 1209, 51);
    ranks->Reply("countless-b", 1218, -1);
    ranks->Reply("countless-b", 1218, -1);

    auto points = PlaylistMatchPoints(*sessionState, "2v2");
    ASSERT_EQ(points.size(), 2u);
    EXPECT_EQ(points[0].matchGuid, "countless-a");
    EXPECT_FALSE(points[0].trackerCovered);
    EXPECT_TRUE(points[0].valueEstimated);
    EXPECT_EQ(points[1].matchGuid, "countless-b");
    EXPECT_FALSE(points[1].trackerCovered);
    EXPECT_TRUE(points[1].valueEstimated);

    ranks->Reply("countless-b", 1209, 51);
    points = PlaylistMatchPoints(*sessionState, "2v2");
    ASSERT_EQ(points.size(), 2u);
    EXPECT_TRUE(points[0].trackerCovered);
    EXPECT_FALSE(points[0].valueEstimated);
    EXPECT_FALSE(points[1].trackerCovered);
    EXPECT_TRUE(points[1].valueEstimated);

    ranks->Reply("countless-b", 1218, 52);
    points = PlaylistMatchPoints(*sessionState, "2v2");
    ASSERT_EQ(points.size(), 2u);
    EXPECT_EQ(points[1].matchGuid, "countless-b");
    EXPECT_EQ(points[1].mmr, 1218);
    EXPECT_TRUE(points[1].trackerCovered);
    EXPECT_FALSE(points[1].valueEstimated);
}

TEST_F(MmrServiceTest, ConsecutiveCountlessRepliesRemainEstimates) {
    EnqueuePostMatch("sequential-a", true, 1200, 50);
    ranks->Reply("sequential-a", 1209, -1);

    auto points = PlaylistMatchPoints(*sessionState, "2v2");
    ASSERT_EQ(points.size(), 1u);
    EXPECT_EQ(points[0].matchGuid, "sequential-a");
    EXPECT_FALSE(points[0].trackerCovered);
    EXPECT_TRUE(points[0].valueEstimated);

    EnqueuePostMatch("sequential-b", true, 1209, 50);
    ranks->Reply("sequential-b", 1209, 51);

    points = PlaylistMatchPoints(*sessionState, "2v2");
    ASSERT_EQ(points.size(), 2u);
    EXPECT_EQ(points[1].matchGuid, "sequential-b");
    EXPECT_FALSE(points[1].trackerCovered);
    EXPECT_TRUE(points[1].valueEstimated);

    ranks->Reply("sequential-b", 1218, -1);

    points = PlaylistMatchPoints(*sessionState, "2v2");
    ASSERT_EQ(points.size(), 2u);
    EXPECT_EQ(points[1].matchGuid, "sequential-b");
    EXPECT_EQ(points[1].mmr, 1218);
    EXPECT_FALSE(points[1].trackerCovered);
    EXPECT_TRUE(points[1].valueEstimated);
}

TEST_F(MmrServiceTest, RosterResponseWithoutMatchesPlayedRemainsAnEstimate) {
    LiveMatchStoreTestAccess::SetLocalPrimaryId(*sessionState->liveMatch, "Steam|123");
    EnqueuePostMatch("roster-missing-count", true);
    g_mock_response_code = 200;
    g_mock_response = R"({
        "data": {
            "segments": [{
                "type": "playlist",
                "attributes": {"playlistId": 11},
                "stats": {
                    "rating": {"value": 1209},
                    "tier": {"metadata": {"name": "Diamond I"}}
                }
            }]
        }
    })";

    FetchRosterProfile("Steam|123", "Player");
    EXPECT_TRUE(PlaylistMatchPoints(*sessionState, "2v2").empty());
    ranks->Reply("roster-missing-count", 1209, -1);

    const auto points = PlaylistMatchPoints(*sessionState, "2v2");
    ASSERT_EQ(points.size(), 1u);
    EXPECT_EQ(points[0].matchGuid, "roster-missing-count");
    EXPECT_EQ(points[0].mmr, 1209);
    EXPECT_FALSE(points[0].trackerCovered);
    EXPECT_TRUE(points[0].valueEstimated);
    const auto snapshot = sessionState->liveMatch->GetSnapshot();
    EXPECT_EQ(snapshot->roster.at("Steam|123").playlists.at("2v2"), 1209);
    EXPECT_EQ(snapshot->roster.at("Steam|123").playlistMatches.count("2v2"), 0u);
}

TEST_F(MmrServiceTest, UnchangedRankedRatingWithMatchAdvanceWaitsForUpdatedRating) {
    EnqueuePostMatch("unchanged", true);

    ranks->Reply("unchanged", 1200, 51);

    auto points = PlaylistMatchPoints(*sessionState, "2v2");
    ASSERT_EQ(points.size(), 1u);
    EXPECT_EQ(points[0].matchGuid, "unchanged");
    EXPECT_FALSE(points[0].trackerCovered);
    EXPECT_TRUE(points[0].valueEstimated);

    ranks->Reply("unchanged", 1209, 51);
    points = PlaylistMatchPoints(*sessionState, "2v2");
    ASSERT_EQ(points.size(), 1u);
    EXPECT_EQ(points[0].mmr, 1209);
    EXPECT_TRUE(points[0].trackerCovered);
    EXPECT_FALSE(points[0].valueEstimated);
}

TEST_F(MmrServiceTest, FlatCasualReplyStaysPendingUntilRatingChangesAtTheSameCount) {
    EnqueuePostMatch("casual-flat", true, 1200, 50, "casual");
    ranks->Reply("casual-flat", 1200, 51);
    auto points = PlaylistMatchPoints(*sessionState, "casual");
    ASSERT_EQ(points.size(), 1u);
    EXPECT_TRUE(points[0].valueEstimated);
    EXPECT_FALSE(points[0].trackerCovered);

    ranks->Reply("casual-flat", 1211, 51);
    points = PlaylistMatchPoints(*sessionState, "casual");
    ASSERT_EQ(points.size(), 1u);
    EXPECT_EQ(points[0].mmr, 1211);
    EXPECT_TRUE(points[0].trackerCovered);
    EXPECT_FALSE(points[0].valueEstimated);
}

TEST_F(MmrServiceTest, FlatReplyAcrossWinAndLossStaysPendingPastRetries) {
    EnqueuePostMatch("early-win", true, 1200, 50);
    ranks->Reply("early-win", 1200, 51);
    EnqueuePostMatch("quick-loss", false, 1200, 51);

    ranks->Reply("quick-loss", 1200, 52);
    auto points = PlaylistMatchPoints(*sessionState, "2v2");
    ASSERT_EQ(points.size(), 2u);
    EXPECT_EQ(points[0].matchGuid, "early-win");
    EXPECT_GT(points[0].mmr, 1200);
    EXPECT_TRUE(points[0].valueEstimated);
    EXPECT_EQ(points[1].matchGuid, "quick-loss");
    EXPECT_LT(points[1].mmr, 1200);
    EXPECT_FALSE(points[0].trackerCovered);
    EXPECT_FALSE(points[1].trackerCovered);
    EXPECT_TRUE(points[1].valueEstimated);

    ranks->Reply("quick-loss", 1202, 52);
    points = PlaylistMatchPoints(*sessionState, "2v2");
    ASSERT_EQ(points.size(), 2u);
    EXPECT_TRUE(points[0].trackerCovered);
    EXPECT_TRUE(points[0].valueEstimated);
    EXPECT_TRUE(points[1].trackerCovered);
    EXPECT_FALSE(points[1].valueEstimated);
    EXPECT_EQ(points[1].mmr, 1202);
}

TEST_F(MmrServiceTest, KnownPreMatchRatingWithUnknownCountStaysEstimated) {
    EnqueuePostMatch("unknown-pre-count", true, 1200, -1);

    ranks->Reply("unknown-pre-count", 1209, 51);

    const auto points = PlaylistMatchPoints(*sessionState, "2v2");
    ASSERT_EQ(points.size(), 1u);
    EXPECT_EQ(points[0].matchGuid, "unknown-pre-count");
    EXPECT_EQ(points[0].mmr, 1209);
    EXPECT_EQ(points[0].trackerMatchesPlayed, -1);
    EXPECT_FALSE(points[0].trackerCovered);
    EXPECT_TRUE(points[0].valueEstimated);
}

TEST_F(MmrServiceTest, RosterRefreshDoesNotApplyResultToBestMmrFallback) {
    LiveMatchStoreTestAccess::SetLocalPrimaryId(*sessionState->liveMatch, "Steam|123");
    EnqueuePostMatch("best-fallback", true, 1300, 50, "2v2", false);
    g_mock_response_code = 200;
    g_mock_response = R"({
        "data": {
            "segments": [{
                "type": "playlist",
                "attributes": {"playlistId": 11},
                "stats": {
                    "rating": {"value": 1200},
                    "matchesPlayed": {"value": 50},
                    "tier": {"metadata": {"name": "Diamond I"}}
                }
            }]
        }
    })";

    FetchRosterProfile("Steam|123", "Player");
    EXPECT_TRUE(PlaylistMatchPoints(*sessionState, "2v2").empty());
    ranks->Reply("best-fallback", 1200, 50);

    const auto points = PlaylistMatchPoints(*sessionState, "2v2");
    ASSERT_EQ(points.size(), 1u);
    EXPECT_EQ(points[0].matchGuid, "best-fallback");
    EXPECT_EQ(points[0].mmr, 1200);
    EXPECT_NE(points[0].mmr, 1309);
    EXPECT_FALSE(points[0].trackerCovered);
    EXPECT_TRUE(points[0].valueEstimated);
}

TEST_F(MmrServiceTest, WorkerExhaustsThreeStaleResponsesBeforeOneProvisionalPoint) {
    g_mock_response_code = 200;
    g_mock_response = R"({
        "data": {
            "segments": [{
                "type": "playlist",
                "attributes": {"playlistId": 11},
                "stats": {
                    "rating": {"value": 1200},
                    "matchesPlayed": {"value": 50},
                    "tier": {"metadata": {"name": "Diamond I"}}
                }
            }]
        }
    })";

    auto db = std::make_shared<DatabaseManager>();
    ASSERT_TRUE(db->Initialize(":memory:"));
    SessionCoreThread workerCore(sessionState, db, nullptr, fetcher);
    const auto& ready = workerCore.Mailbox();
    LiveMatchStoreTestAccess::Update(*sessionState->liveMatch, [](MatchState& match) {
        match.inMatch = true;
        match.activeMatchGeneration = 1;
        match.matchGuid = "retry-exhausted";
        match.playlistId = 11;
        match.arenaName = "DFH Stadium";
        match.myTeam = 0;
        match.roundEverStarted = true;
        match.localPlayerWasActive = true;
        match.score = {2, 1};
        match.roster["Steam|123"] = PlayerData{.primaryId = "Steam|123", .team = 0, .mmr = 1200, .fetched = true, .enqueued = true, .rankVerificationSource = "Tracker", .rankReceivedAtMs = 1, .playlists = {{"2v2", 1200}}, .playlistMatches = {{"2v2", 50}}, .rankCounterBuckets = {{"2v2", 11}}};
        match.preMatchMmrByGuid["retry-exhausted"] = LocalPreMatchMmrSnapshot{
            .playlistMmrs = {{"2v2", 1200}}, .playlistMatches = {{"2v2", 50}}, .counterBuckets = {{"2v2", 11}}, .source = "Tracker", .receivedAtMs = 1};
    });
    ASSERT_TRUE(ready->Post(TelemetryEvents::MatchEndedEvent{.matchGuid = "retry-exhausted", .winnerTeam = 0}));
    workerCore.Start();
    fetcher->Start();

    EXPECT_TRUE(WaitForTestCondition([&] { return !PlaylistMatchPoints(*sessionState, "2v2").empty(); }));
    fetcher->Stop();
    workerCore.Stop();
    db->StopAndDrain();
    const auto points = PlaylistMatchPoints(*sessionState, "2v2");
    database::sqlite::Connection saved(db->GetRawDb(), false);
    EXPECT_TRUE(database::sqlite::Statement(saved,
                                            "SELECT 1 FROM MatchRatingAttributions WHERE post_state = 1 AND post_mmr = 1209;")
                    .Step());

    EXPECT_EQ(g_mock_perform_count.load(), 3);
    ASSERT_EQ(points.size(), 1u);
    EXPECT_EQ(points[0].matchGuid, "retry-exhausted");
    EXPECT_EQ(points[0].mmr, 1209);
    EXPECT_FALSE(points[0].trackerCovered);
    EXPECT_TRUE(points[0].valueEstimated);
    EXPECT_EQ(fetcher->PendingRequestCount(), 0u);
}

TEST_F(MmrServiceTest, TrackerDecreaseConfirmsDestroyedMatchLossOnce) {
    EnqueueDestroyedMatch("destroyed-loss", 1200, 50);

    const auto effects = ranks->Reply("destroyed-loss", 1191, 51);
    ASSERT_TRUE(effects.saveMatch);
    EXPECT_EQ(effects.saveSnapshot.matchGuid, "destroyed-loss");
    ASSERT_EQ(effects.ratingSpans.size(), 1u);
    EXPECT_EQ(effects.ratingSpans.front().front().attribution.post.mmr, 1191);
    EXPECT_EQ(effects.ratingSpans.front().front().attribution.post.state, database::repository::RatingSideState::Observed);

    ASSERT_EQ(ranks->confirmations.size(), 1u);
    EXPECT_EQ(ranks->confirmations[0].first, "destroyed-loss");
    EXPECT_FALSE(ranks->confirmations[0].second);
    EXPECT_FALSE(
        HasPendingDestroyedMatch(
            "destroyed-loss"));
    const auto points =
        PlaylistMatchPoints(*sessionState, "2v2");
    ASSERT_EQ(points.size(), 1u);
    EXPECT_EQ(points[0].matchGuid, "destroyed-loss");
    EXPECT_EQ(points[0].mmr, 1191);
    EXPECT_TRUE(points[0].trackerCovered);

    ranks->Reply(
        "destroyed-loss", 1191, 51);
    EXPECT_EQ(ranks->confirmations.size(), 1u);
    EXPECT_EQ(
        PlaylistMatchPoints(*sessionState, "2v2").size(),
        1u);
}

TEST_F(MmrServiceTest, TrackerIncreaseConfirmsDestroyedMatchWin) {
    EnqueueDestroyedMatch("destroyed-win", 1200, 50);

    const auto effects = ranks->Reply("destroyed-win", 1209, 51);
    ASSERT_TRUE(effects.saveMatch);
    EXPECT_EQ(effects.saveSnapshot.matchGuid, "destroyed-win");
    ASSERT_EQ(effects.ratingSpans.size(), 1u);
    EXPECT_EQ(effects.ratingSpans.front().front().attribution.post.mmr, 1209);

    ASSERT_EQ(ranks->confirmations.size(), 1u);
    EXPECT_EQ(ranks->confirmations[0].first, "destroyed-win");
    EXPECT_TRUE(ranks->confirmations[0].second);
    const auto points =
        PlaylistMatchPoints(*sessionState, "2v2");
    ASSERT_EQ(points.size(), 1u);
    EXPECT_EQ(points[0].mmr, 1209);
}

TEST_F(MmrServiceTest, UnpublishedDestroyedMatchRemainsUnconfirmed) {
    EnqueueDestroyedMatch("unconfirmed-disconnect", 1200, 50);

    ranks->Reply(
        "unconfirmed-disconnect", 1200, 50);

    EXPECT_TRUE(ranks->confirmations.empty());
    EXPECT_TRUE(
        HasPendingDestroyedMatch(
            "unconfirmed-disconnect"));
    const auto points =
        PlaylistMatchPoints(*sessionState, "2v2");
    ASSERT_EQ(points.size(), 1u);
    EXPECT_EQ(points[0].matchGuid, "unconfirmed-disconnect");
    EXPECT_EQ(points[0].mmr, 1200);
    EXPECT_FALSE(points[0].trackerCovered);
}

TEST_F(MmrServiceTest, FinalPassEstimateIgnoresVoidedDestroyedMatch) {
    EnqueuePostMatch("covered", true);
    ranks->Reply("covered", 1210, 51);
    EnqueueDestroyedMatch("voided", 1210, 51);
    SideEffects terminal;
    terminal.resolvedDestroyedMatch = ResolvedDestroyedMatch{.matchGuid = "voided", .account = "Steam|123"};
    ranks->Prepare(std::move(terminal));

    EnqueuePostMatch("next", true, 1210, 51);
    ranks->Reply("next", 1210, 51);
    const auto points = PlaylistMatchPoints(*sessionState, "2v2");
    ASSERT_EQ(points.size(), 3u);
    EXPECT_EQ(points[1].matchGuid, "voided");
    EXPECT_EQ(points[1].mmr, 1210);
    EXPECT_TRUE(points[1].outcomePending);
    EXPECT_EQ(points[2].matchGuid, "next");
    EXPECT_EQ(points[2].mmr, 1219);
    EXPECT_FALSE(points[2].trackerCovered);
    EXPECT_TRUE(points[2].valueEstimated);
}

TEST_F(MmrServiceTest, DelayedPrefixAndFinalPassSaveOneEstimateFromTheObservedOpening) {
    EnqueuePostMatch("win", true);
    ranks->Reply("win", 1200, 50);

    SideEffects effects;
    effects.saveMatch = true;
    effects.saveSnapshot.validResult = true;
    effects.saveSnapshot.ratingCapture = MatchRatingCapture{"session", 2};
    effects.postMatchMmrRefresh = PostMatchMmrRefresh{"Steam|123", "Player", "loss", "2v2", 1200, 50, true, false};
    SeedTrackerBoundary(*effects.postMatchMmrRefresh);
    ranks->Prepare(std::move(effects));

    const auto reply = ranks->Reply("loss", 1218, 51);
    ASSERT_EQ(reply.ratingSpans.size(), 1u);
    ASSERT_EQ(reply.ratingSpans.front().size(), 1u);
    const auto& write = reply.ratingSpans.front().front();
    EXPECT_EQ(write.matchGuid, "loss");
    EXPECT_EQ(write.attribution.pre.state, database::repository::RatingSideState::Observed);
    EXPECT_EQ(write.attribution.pre.mmr, 1218);
    EXPECT_EQ(write.attribution.post.state, database::repository::RatingSideState::Estimated);
    EXPECT_EQ(write.attribution.post.mmr, 1209);
    const auto points = PlaylistMatchPoints(*sessionState, "2v2");
    ASSERT_EQ(points.size(), 2u);
    EXPECT_EQ(points[0].mmr, 1218);
    EXPECT_EQ(points[1].mmr, 1209);
    EXPECT_TRUE(points[1].valueEstimated);
}

TEST_F(MmrServiceTest, UniqueCountPrefixConfirmsDestroyedMatchBeforeLaterPublication) {
    EnqueueDestroyedMatch(
        "partial-publication-a", 1200, 50);
    ranks->Reply(
        "partial-publication-a", 1200, 50);
    EnqueuePostMatch(
        "partial-publication-b",
        true,
        1200,
        50,
        "2v2",
        true);

    ranks->Reply(
        "partial-publication-b", 1209, 51);

    ASSERT_EQ(ranks->confirmations.size(), 1u);
    EXPECT_FALSE(HasPendingDestroyedMatch("partial-publication-a"));
    const auto partialPoints =
        PlaylistMatchPoints(*sessionState, "2v2");
    ASSERT_EQ(partialPoints.size(), 2u);
    EXPECT_EQ(
        partialPoints[0].matchGuid,
        "partial-publication-a");
    EXPECT_EQ(
        partialPoints[1].matchGuid,
        "partial-publication-b");
    EXPECT_TRUE(partialPoints[0].trackerCovered);
    EXPECT_FALSE(partialPoints[1].trackerCovered);

    ranks->Reply(
        "partial-publication-a", 1209, 51);

    EXPECT_EQ(ranks->confirmations.size(), 1u);
    ranks->Reply("partial-publication-b", 1201, 52);
    const auto conflicting = PlaylistMatchPoints(*sessionState, "2v2");
    ASSERT_EQ(conflicting.size(), 2u);
    EXPECT_FALSE(conflicting[1].trackerCovered);
    EXPECT_GT(conflicting[1].mmr, conflicting[0].mmr);
    ranks->Reply("partial-publication-b", 1219, 52);

    ASSERT_EQ(ranks->confirmations.size(), 1u);
    EXPECT_EQ(
        ranks->confirmations[0].first,
        "partial-publication-a");
    EXPECT_TRUE(ranks->confirmations[0].second);
    EXPECT_FALSE(
        HasPendingDestroyedMatch(
            "partial-publication-a"));
    const auto confirmedPoints =
        PlaylistMatchPoints(*sessionState, "2v2");
    ASSERT_EQ(confirmedPoints.size(), 2u);
    EXPECT_EQ(confirmedPoints[0].mmr, 1209);
    EXPECT_EQ(confirmedPoints[1].mmr, 1219);
    EXPECT_EQ(confirmedPoints[1].matchDelta, 10);
    EXPECT_TRUE(confirmedPoints[0].trackerCovered);
    EXPECT_TRUE(confirmedPoints[1].trackerCovered);
}

TEST_F(MmrServiceTest, CumulativeCatchUpPreservesDestroyedThenNormalMatch) {
    EnqueueDestroyedMatch("catch-up-a", 1200, 11);
    EnqueuePostMatch(
        "catch-up-b", true, 1200, 11, "2v2", true);

    ranks->Reply(
        "catch-up-b", 1200, 13);
    EXPECT_TRUE(ranks->confirmations.empty());
    ranks->Reply("catch-up-b", 1201, 13);

    ASSERT_EQ(ranks->confirmations.size(), 1u);
    EXPECT_EQ(ranks->confirmations[0].first, "catch-up-a");
    EXPECT_FALSE(ranks->confirmations[0].second);
    const auto points =
        PlaylistMatchPoints(*sessionState, "2v2");
    ASSERT_EQ(points.size(), 2u);
    EXPECT_EQ(points[0].matchGuid, "catch-up-a");
    EXPECT_LT(points[0].mmr, 1200);
    EXPECT_TRUE(points[0].valueEstimated);
    EXPECT_EQ(points[1].matchGuid, "catch-up-b");
    EXPECT_EQ(points[1].mmr, 1201);
    EXPECT_TRUE(points[0].trackerCovered);
    EXPECT_TRUE(points[1].trackerCovered);
    EXPECT_FALSE(
        HasPendingDestroyedMatch(
            "catch-up-a"));
}

TEST_F(MmrServiceTest, LeavingWhileAheadIsALossWhenTheRatingFitsBoth) {
    EnqueueDestroyedMatch(
        "score-catch-up-a",
        680,
        254,
        "1v1",
        {5, 0});
    EnqueuePostMatch(
        "score-catch-up-b", false, 680, 254, "1v1", true);

    ranks->Reply(
        "score-catch-up-b", 671, 256);

    ASSERT_EQ(ranks->confirmations.size(), 1u);
    EXPECT_EQ(ranks->confirmations[0].first, "score-catch-up-a");
    EXPECT_FALSE(ranks->confirmations[0].second);
    EXPECT_FALSE(
        HasPendingDestroyedMatch(
            "score-catch-up-a"));
}

TEST_F(MmrServiceTest, ImpossibleLowMmrPathDoesNotInferDestroyedLoss) {
    EnqueueDestroyedMatch("low-mmr-unknown", 5, 11);
    EnqueuePostMatch(
        "low-mmr-win", true, 5, 11, "2v2", true);

    ranks->Reply(
        "low-mmr-win", 5, 13);

    EXPECT_TRUE(ranks->confirmations.empty());
    EXPECT_TRUE(
        HasPendingDestroyedMatch(
            "low-mmr-unknown"));
}

TEST_F(MmrServiceTest, ConfirmationDuringNextMatchRefreshesItsPreMatchBaseline) {
    LiveMatchStoreTestAccess::SetLocalPrimaryId(*sessionState->liveMatch, "Steam|123");
    EnqueueDestroyedMatch("previous-loss", 1015, 46, "2v2", {1, 2});
    LiveMatchStoreTestAccess::Update(*sessionState->liveMatch, [](MatchState& ms) {
        ms.inMatch = true;
        ms.playlistId = 11;
        ms.matchGuid = "next-win";
        ms.preMatchMmrByGuid["next-win"] =
            LocalPreMatchMmrSnapshot{
                .playlistMmrs = {{"2v2", 1015}},
                .playlistMatches = {{"2v2", 46}},
                .counterBuckets = {{"2v2", 11}},
                .source = "Tracker",
                .receivedAtMs = 1};
    });

    ranks->Reply("previous-loss", 1005, 47);

    ASSERT_EQ(ranks->confirmations.size(), 1u);
    EXPECT_FALSE(ranks->confirmations[0].second);
    const auto snapshot = sessionState->liveMatch->GetSnapshot()->preMatchMmrByGuid.at("next-win");
    EXPECT_EQ(snapshot.playlistMmrs.at("2v2"), 1005);
    EXPECT_EQ(snapshot.playlistMatches.at("2v2"), 47);

    LiveMatchStoreTestAccess::Update(*sessionState->liveMatch, [](MatchState& ms) { ms.inMatch = false; });
    PendingDestroyedMatchMmrRefresh next;
    next.matchGuid = "next-win";
    next.primaryId = "Steam|123";
    next.name = "Player";
    next.playlist = "2v2";
    next.localTeam = 1;
    next.score = {0, 4};
    next.previousMmr = snapshot.playlistMmrs.at("2v2");
    next.previousMatches = snapshot.playlistMatches.at("2v2");
    next.previousMmrIsPlaylistSpecific = true;
    next.validCompetitiveMatch = true;
    PrepareDestroyed(next);

    ranks->Reply("next-win", 1014, 48);

    ASSERT_EQ(ranks->confirmations.size(), 2u);
    EXPECT_EQ(ranks->confirmations[1].first, "next-win");
    EXPECT_TRUE(ranks->confirmations[1].second);
}

TEST(SessionMmrAggregationTest, SumsOnlyTrackedCompetitivePlaylists) {
    std::map<std::string, int> mmrChangeByPlaylist = {
        {"1v1", 18},
        {"2v2", 27},
        {"3v3", 9},
        {"dropshot", -14},
        {"best", 999},
        {"t", 50},
        {"casual", 25},
        {"2v2_alias", 27}};

    float totalMmrChange = static_cast<float>(
        CalculateTrackedSessionMmrChange(mmrChangeByPlaylist));
    EXPECT_EQ(totalMmrChange, 40);
}

TEST(MmrServicePostMatchTest, KeepsPostMatchRequestBehindRosterRequest) {
    const ConfigData original = Config::Read();
    Config::Update([](ConfigData& config) { config.enable_mmr_tracking = true; }, false);

    auto state = std::make_shared<SessionState>();
    MmrService fetcher(state->liveMatch);
    fetcher.Enqueue("Steam|123", "Player");
    MMRRequest req{.primaryId = "Steam|123", .matchGuid = "match-guid", .playlist = "2v2"};
    fetcher.EnqueuePostMatch(req);
    fetcher.EnqueuePostMatch(std::move(req));

    EXPECT_EQ(fetcher.PendingRequestCount(), 2u);

    Config::Update([&](ConfigData& config) { config = original; }, false);
}

TEST_F(MmrServiceTest, ConfiguredLegacyKeyAloneCannotAuthorizeRankLookups) {
    Config::Update([](ConfigData& c) {
        c.custom_api_enabled = true;
        c.custom_api_key = "legacy_secret_key";
        c.enable_mmr_tracking = false;
        c.account_refresh_token.clear();
        c.account_signed_in_name.clear();
        c.account_device_public_id.clear();
    },
                   false);
    accountClient->SyncFromConfig();

    EXPECT_FALSE(accountClient->IsSignedIn());
    EXPECT_EQ(MmrService::ActiveRankProvider(), RankProvider::Unavailable);
    EXPECT_FALSE(fetcher->IsCustomApiActiveSource());

    MMRRequest req;
    req.primaryId = "Epic|test_epic_id|0";
    req.name = "TestPlayer";
    EXPECT_EQ(FetchCustom(req), CustomApiFetchResult::DisabledOrNotReady);
    EXPECT_EQ(g_mock_perform_count.load(), 0);

    Config::Update([](ConfigData& c) {
        c.enable_mmr_tracking = true;
    },
                   false);
    EXPECT_EQ(MmrService::ActiveRankProvider(), RankProvider::Tracker);
    EXPECT_FALSE(fetcher->IsCustomApiActiveSource());

    LiveMatchStoreTestAccess::Update(*sessionState->liveMatch, [](MatchState& ms) {
        ms.myPrimaryId = "Epic|test_epic_id|0";
        ms.roster["Epic|test_epic_id|0"] =
            PlayerData{.primaryId = "Epic|test_epic_id|0", .name = "TestPlayer"};
    });
    g_mock_response_code = 403;
    g_mock_custom_api_response_code = 200;
    g_mock_custom_api_response =
        R"({"players":[{"platform":"Epic","account_id":"test_epic_id","skills":[{"playlist":11,"mmr":1250}]}]})";

    FetchRosterProfile("Epic|test_epic_id|0", "TestPlayer");

    for (const auto& h : g_mock_request_headers) {
        EXPECT_TRUE(h.rfind("X-API-Key:", 0) != 0);
    }
}

TEST_F(MmrServiceTest, CustomApiMultipleSkillsParsesAllAndSetsBest) {
    SetUpSignedInDeviceAuth(false);
    g_mock_custom_api_response_code = 200;
    g_mock_custom_api_response = R"({
        "players": [{
            "platform": "Epic",
            "account_id": "test_epic_id",
            "skills": [
                { "playlist": 10, "mmr": 850.0, "tier": 8, "division": 1, "matches_played": 15, "win_streak": -3 },
                { "playlist": 11, "mmr": 1250.0, "tier": 14, "division": 2, "matches_played": 45, "win_streak": 5 },
                { "playlist": 13, "mmr": 1100.0, "tier": 12, "division": 3, "matches_played": 20 },
                { "playlist": 0, "mmr": 1400.0, "tier": 0, "division": 0, "matches_played": 100, "win_streak": 0 },
                { "playlist": 34, "mmr": 1300.0, "tier": 0, "division": 0, "matches_played": 10, "win_streak": null }
            ]
        }]
    })";

    LiveMatchStoreTestAccess::Update(*sessionState->liveMatch, [](MatchState& ms) {
        ms.roster["Epic|test_epic_id"] = PlayerData{.primaryId = "Epic|test_epic_id", .name = "TestPlayer"};
    });
    FetchRosterProfile("Epic|test_epic_id", "TestPlayer");

    auto snap = sessionState->liveMatch->GetSnapshot();
    ASSERT_TRUE(snap->roster.count("Epic|test_epic_id") > 0);
    const auto& player = snap->roster.at("Epic|test_epic_id");
    EXPECT_TRUE(player.fetched);
    EXPECT_FALSE(player.fetchFailed);
    EXPECT_EQ(player.rankVerificationSource, "ServerA");
    EXPECT_EQ(player.playlists.at("1v1"), 850);
    EXPECT_EQ(player.playlists.at("2v2"), 1250);
    EXPECT_EQ(player.playlists.at("3v3"), 1100);
    EXPECT_EQ(player.playlists.at("casual"), 1400);
    EXPECT_EQ(player.playlists.at("t"), 1300);
    EXPECT_EQ(player.playlists.at("best"), 1250);
    EXPECT_EQ(player.playlistStreaks, (std::map<std::string, int>{{"1v1", -3}, {"2v2", 5}}));
    EXPECT_EQ(player.mmr, 1250);
    EXPECT_EQ(player.rankTier, "Diamond II Div III");
    EXPECT_EQ(player.playlistTiers.at("best"), "Diamond II Div III");
    EXPECT_EQ(player.playlistTiers.at("t"), RankTiers::GetTournamentTierForMmr(1300));
}

TEST_F(MmrServiceTest, CustomApiSingleSkillParsesCorrectly) {
    SetUpSignedInDeviceAuth(false);
    g_mock_custom_api_response_code = 200;
    g_mock_custom_api_response = R"({
        "players": [{
            "platform": "Steam",
            "account_id": "76561198000000000",
            "skills": [
                { "playlist": 13, "mmr": 1050.0, "tier": 12, "division": 1, "matches_played": 30 }
            ]
        }]
    })";

    LiveMatchStoreTestAccess::Update(*sessionState->liveMatch, [](MatchState& ms) {
        ms.roster["Steam|76561198000000000|0"] = PlayerData{.primaryId = "Steam|76561198000000000|0", .name = "SteamPlayer"};
    });
    MMRRequest req;
    req.primaryId = "Steam|76561198000000000|0";
    req.name = "SteamPlayer";
    const auto res = FetchCustom(req);
    EXPECT_EQ(res, CustomApiFetchResult::SuccessFinished);

    auto snap = sessionState->liveMatch->GetSnapshot();
    ASSERT_TRUE(snap->roster.count("Steam|76561198000000000|0") > 0);
    const auto& player = snap->roster.at("Steam|76561198000000000|0");
    EXPECT_TRUE(player.fetched);
    EXPECT_FALSE(player.fetchFailed);
    EXPECT_EQ(player.mmr, 1050);
    EXPECT_EQ(player.playlists.at("3v3"), 1050);
    EXPECT_EQ(player.playlists.at("best"), 1050);
}

TEST_F(MmrServiceTest, CustomApiEmptySkillsReturnsUnusableDataAndPreventsFalseSuccess) {
    SetUpSignedInDeviceAuth(true);
    g_mock_response_code = 403;
    g_mock_custom_api_response_code = 200;
    g_mock_custom_api_response = R"({
        "players": [{
            "platform": "Xbox",
            "account_id": "2535421607154237",
            "skills": []
        }]
    })";

    MMRRequest req;
    req.primaryId = "XboxOne|2535421607154237|0";
    req.name = "RollrTraks2x";
    const auto res = FetchCustom(req);
    EXPECT_EQ(res, CustomApiFetchResult::UnusableData);

    // Now test full path: Tracker 403 followed by custom API fallback
    FetchRosterProfile("XboxOne|2535421607154237|0", "RollrTraks2x");

    auto snap = sessionState->liveMatch->GetSnapshot();
    if (snap->roster.count("XboxOne|2535421607154237|0")) {
        const auto& player = snap->roster.at("XboxOne|2535421607154237|0");
        // Must NOT be marked fetched with empty ranks!
        EXPECT_FALSE(player.fetched && !player.fetchFailed);
    }
}

TEST_F(MmrServiceTest, CustomApiUnrecognizedPlaylistIdsReturnsUnusableData) {
    SetUpSignedInDeviceAuth(false);
    g_mock_custom_api_response_code = 200;
    g_mock_custom_api_response = R"({
        "players": [{
            "platform": "Epic",
            "account_id": "test_epic_id",
            "skills": [
                { "playlist": 9999, "mmr": 1200.0, "tier": 14, "division": 1 }
            ]
        }]
    })";

    MMRRequest req;
    req.primaryId = "Epic|test_epic_id|0";
    req.name = "TestPlayer";
    const auto res = FetchCustom(req);
    EXPECT_EQ(res, CustomApiFetchResult::UnusableData);
}

TEST_F(MmrServiceTest, CustomApiMissingOrInvalidMmrReturnsUnusableData) {
    SetUpSignedInDeviceAuth(false);
    g_mock_custom_api_response_code = 200;
    g_mock_custom_api_response = R"({
        "players": [{
            "platform": "Epic",
            "account_id": "test_epic_id",
            "skills": [
                { "playlist": 11, "mmr": 0.0, "tier": 0, "division": 0 },
                { "playlist": 13, "mmr": -10.0, "tier": 0, "division": 0 }
            ]
        }]
    })";

    MMRRequest req;
    req.primaryId = "Epic|test_epic_id|0";
    req.name = "TestPlayer";
    const auto res = FetchCustom(req);
    EXPECT_EQ(res, CustomApiFetchResult::UnusableData);
}

TEST_F(MmrServiceTest, CustomApiMissingPlayersArrayReturnsUnusableData) {
    SetUpSignedInDeviceAuth(false);
    g_mock_custom_api_response_code = 200;
    g_mock_custom_api_response = R"({ "players": [] })";

    MMRRequest req;
    req.primaryId = "Epic|test_epic_id|0";
    req.name = "TestPlayer";
    const auto res = FetchCustom(req);
    EXPECT_EQ(res, CustomApiFetchResult::UnusableData);
}

TEST_F(MmrServiceTest, CustomApiMalformedJsonReturnsUnusableData) {
    SetUpSignedInDeviceAuth(false);
    g_mock_custom_api_response_code = 200;
    g_mock_custom_api_response = "{ not valid json";

    MMRRequest req;
    req.primaryId = "Epic|test_epic_id|0";
    req.name = "TestPlayer";
    const auto res = FetchCustom(req);
    EXPECT_EQ(res, CustomApiFetchResult::UnusableData);
}

TEST_F(MmrServiceTest, CustomApiNotFound404ReturnsUnusableData) {
    SetUpSignedInDeviceAuth(false);
    g_mock_custom_api_response_code = 404;
    g_mock_custom_api_response = R"({"error": {"code": "not_found", "message": "Player not found"}})";

    MMRRequest req;
    req.primaryId = "Epic|test_epic_id|0";
    req.name = "TestPlayer";
    EXPECT_EQ(FetchCustom(req), CustomApiFetchResult::UnusableData);
}

TEST_F(MmrServiceTest, CustomApiServerAndNetworkFailureReturnsTransientError) {
    SetUpSignedInDeviceAuth(false);

    MMRRequest req;
    req.primaryId = "Epic|test_epic_id|0";
    req.name = "TestPlayer";

    g_mock_custom_api_response_code = 500;
    g_mock_custom_api_response = R"({"error": {"code": "server_error", "message": "Internal error"}})";
    EXPECT_EQ(FetchCustom(req), CustomApiFetchResult::TransientError);

    g_mock_custom_api_response_code = 200;
    g_mock_custom_api_perform_res = 7; // CURLE_COULDNT_CONNECT
    EXPECT_EQ(FetchCustom(req), CustomApiFetchResult::TransientError);
}

TEST_F(MmrServiceTest, CustomApiXboxPlayerResponseHandledCorrectly) {
    SetUpSignedInDeviceAuth(false);
    g_mock_custom_api_response_code = 200;
    g_mock_custom_api_response = R"({
        "players": [{
            "platform": "Xbox",
            "account_id": "2535421607154237",
            "skills": [
                { "playlist": 11, "mmr": 1354.0, "tier": 16, "division": 1, "matches_played": 62 }
            ]
        }]
    })";

    LiveMatchStoreTestAccess::Update(*sessionState->liveMatch, [](MatchState& ms) {
        ms.roster["XboxOne|2535421607154237|0"] = PlayerData{.primaryId = "XboxOne|2535421607154237|0", .name = "RollrTraks2x"};
    });
    MMRRequest req;
    req.primaryId = "XboxOne|2535421607154237|0";
    req.name = "RollrTraks2x";
    const auto res = FetchCustom(req);
    EXPECT_EQ(res, CustomApiFetchResult::SuccessFinished);

    auto snap = sessionState->liveMatch->GetSnapshot();
    ASSERT_TRUE(snap->roster.count("XboxOne|2535421607154237|0") > 0);
    const auto& player = snap->roster.at("XboxOne|2535421607154237|0");
    EXPECT_TRUE(player.fetched);
    EXPECT_FALSE(player.fetchFailed);
    EXPECT_EQ(player.rankVerificationSource, "ServerA");
    EXPECT_EQ(player.playlists.at("2v2"), 1354);
    EXPECT_EQ(player.playlists.at("best"), 1354);
    EXPECT_EQ(player.mmr, 1354);
    EXPECT_EQ(player.rankTier, "Champion I Div II");
}

TEST_F(MmrServiceTest, CustomApiPlatformMappingsSupported) {
    SetUpSignedInDeviceAuth(false);
    g_mock_custom_api_response_code = 200;

    const std::vector<std::tuple<std::string, std::string, std::string>> platforms = {
        {"Steam|76561198000000001|0", "Steam", "76561198000000001"},
        {"PS4|123456789012|0", "PS4", "123456789012"},
        {"Epic|abcdef0123456789|0", "Epic", "abcdef0123456789"},
        {"Switch|switchaccountid|0", "Switch", "switchaccountid"}};

    for (const auto& [primaryId, platform, accountId] : platforms) {
        g_mock_custom_api_response = R"({
            "players": [{
                "platform": ")" + platform +
                                     R"(",
                "account_id": ")" + accountId +
                                     R"(",
                "skills": [
                    { "playlist": 11, "mmr": 1000.0, "tier": 11, "division": 0, "matches_played": 10 }
                ]
            }]
        })";

        LiveMatchStoreTestAccess::Update(*sessionState->liveMatch, [&](MatchState& ms) { ms.roster[primaryId] = PlayerData{.primaryId = primaryId, .name = "PlatformTestPlayer"}; });
        MMRRequest req;
        req.primaryId = primaryId;
        req.name = "PlatformTestPlayer";
        const auto res = FetchCustom(req);
        EXPECT_EQ(res, CustomApiFetchResult::SuccessFinished);

        auto snap = sessionState->liveMatch->GetSnapshot();
        ASSERT_TRUE(snap->roster.count(primaryId) > 0);
        EXPECT_EQ(snap->roster.at(primaryId).mmr, 1000);
    }
}

TEST_F(MmrServiceTest, CustomApiUpdatesLocalPlayerHistoryAndCache) {
    LiveMatchStoreTestAccess::SetLocalPrimaryId(*sessionState->liveMatch, "Epic|local_hero_id|0");
    SetUpSignedInDeviceAuth(false);
    g_mock_custom_api_response_code = 200;
    g_mock_custom_api_response = R"({
        "players": [{
            "account_id": "local_hero_id",
            "skills": [
                { "playlist": 11, "mmr": 1250.0, "tier": 14, "division": 2, "matches_played": 45 }
            ]
        }]
    })";

    MMRRequest req;
    req.primaryId = "Epic|local_hero_id|0";
    req.name = "LocalHero";
    req.reason = MMRRequestReason::Roster;

    const auto res = FetchCustom(req);
    EXPECT_EQ(res, CustomApiFetchResult::SuccessFinished);

    {
        const auto graph = sessionState->liveMatch->GetSnapshot()->sessionGraph;
        const auto* series = graph->FindPlaylist("2v2");
        ASSERT_NE(series, nullptr);
        EXPECT_EQ(series->OpeningMmr(), 1250);
        ASSERT_FALSE(series->raw.empty());
        EXPECT_EQ(series->raw.back().mmr, 1250);
    }
}

TEST_F(MmrServiceTest, SwitchingAccountsKeepsEachSessionGraphOnItsOwnRating) {
    const std::string firstId = "Epic|first_account|0";
    const std::string secondId = "Epic|second_account|0";
    SetUpSignedInDeviceAuth(false);
    g_mock_custom_api_response_code = 200;

    auto fetch = [&](const std::string& primaryId, const std::string& accountId, int mmr, int matches) {
        g_mock_custom_api_response =
            R"({"players":[{"account_id":")" + accountId +
            R"(","skills":[{"playlist":11,"mmr":)" + std::to_string(mmr) +
            R"(,"tier":14,"division":2,"matches_played":)" + std::to_string(matches) +
            R"(}]}]})";
        MMRRequest req;
        req.primaryId = primaryId;
        req.reason = MMRRequestReason::Roster;
        return FetchCustom(req);
    };

    LiveMatchStoreTestAccess::SetLocalPrimaryId(*sessionState->liveMatch, firstId);
    ASSERT_EQ(fetch(firstId, "first_account", 1425, 63), CustomApiFetchResult::SuccessFinished);
    RegisterMatch({firstId, "First", "first-loss", "2v2", 1425, 63, true, false});
    ranks->Reply("first-loss", 1416, 64);

    core->Process({SelectIdentity{secondId}, SessionTimestamp::Now()});
    EXPECT_EQ(sessionState->liveMatch->GetSnapshot()->sessionGraph->Owner(), nullptr);
    ASSERT_EQ(fetch(secondId, "second_account", 1379, 22), CustomApiFetchResult::SuccessFinished);
    RegisterMatch({firstId, "First", "late-loss", "2v2", 1416, 64, true, false});
    ranks->Reply("late-loss", 1407, 65);
    {
        const auto graph = sessionState->liveMatch->GetSnapshot()->sessionGraph;
        EXPECT_EQ(RawGraphValues(graph->FindPlaylist("2v2")), (std::vector<float>{1379.0f}));
    }

    core->Process({SelectIdentity{firstId}, SessionTimestamp::Now()});
    const auto before = sessionState->liveMatch->GetSnapshot()->sessionGraph;
    EXPECT_EQ(RawGraphValues(before->FindPlaylist("2v2")), (std::vector<float>{1425.0f, 1416.0f, 1407.0f}));
    ASSERT_EQ(fetch(firstId, "first_account", 1407, 65), CustomApiFetchResult::SuccessFinished);

    const auto graph = sessionState->liveMatch->GetSnapshot()->sessionGraph;
    EXPECT_EQ(RawGraphValues(graph->FindPlaylist("2v2")), (std::vector<float>{1425.0f, 1416.0f, 1407.0f}));
    const auto points = PlaylistMatchPoints(*sessionState, "2v2");
    ASSERT_EQ(points.size(), 2u);
    EXPECT_EQ(points[0].mmr, 1416);
    EXPECT_EQ(points[1].mmr, 1407);
}

TEST_F(MmrServiceTest, RosterAdmissionSkipsBotsAndUnsupportedIdentities) {
    SetUpSignedInDeviceAuth(false);
    LiveMatchStoreTestAccess::Update(*sessionState->liveMatch, [](MatchState& ms) {
        ms.roster["Unknown|Merlin"] = PlayerData{.primaryId = "Unknown|Merlin", .name = "Merlin", .fetched = true};
        ms.roster["Stadia|123"] = PlayerData{.primaryId = "Stadia|123", .name = "Unsupported"};
        ms.roster["Epic|   "] = PlayerData{.primaryId = "Epic|   ", .name = "Missing account"};
    });
    fetcher->Enqueue("Unknown|Merlin", "Merlin");
    fetcher->Enqueue("Stadia|123", "Unsupported");
    fetcher->Enqueue("Epic|   ", "Missing account");
    DrainRanks();
    EXPECT_EQ(fetcher->PendingRequestCount(), 0u);
    auto snapshot = sessionState->liveMatch->GetSnapshot();
    EXPECT_TRUE(snapshot->roster.at("Unknown|Merlin").fetched);
    EXPECT_FALSE(snapshot->roster.at("Unknown|Merlin").fetchFailed);
    EXPECT_TRUE(snapshot->roster.at("Stadia|123").fetched);
    EXPECT_TRUE(snapshot->roster.at("Stadia|123").fetchFailed);
    EXPECT_TRUE(snapshot->roster.at("Epic|   ").fetched);
    EXPECT_TRUE(snapshot->roster.at("Epic|   ").fetchFailed);

    fetcher->Enqueue("Steam|76561198000000001", "Human");
    const auto batch = fetcher->TakeNextCustomApiBatch();
    ASSERT_EQ(batch.requests.size(), 1u);
    EXPECT_EQ(batch.requests.front().primaryId, "Steam|76561198000000001");
}

TEST_F(MmrServiceTest, CustomApiBotOnlyBatchDoesNotSendRequest) {
    SetUpSignedInDeviceAuth(false);
    AssembledBatch batch;
    MMRRequest bot;
    bot.primaryId = "Unknown|Merlin";
    bot.name = "Merlin";
    batch.requests.push_back(bot);
    const auto result = fetcher->CustomProvider()->FetchBatch(batch);
    EXPECT_EQ(result.httpResult, CustomApiFetchResult::UnusableData);
    EXPECT_EQ(result.httpCode, 0);
    EXPECT_EQ(g_mock_perform_count.load(), 0);
}

TEST_F(MmrServiceTest, CustomApiMixedBatchStillPublishesHumanRank) {
    SetUpSignedInDeviceAuth(false);
    const std::string humanId = "Steam|76561198000000001";
    LiveMatchStoreTestAccess::Update(*sessionState->liveMatch, [&](MatchState& ms) {
        ms.roster[humanId] = PlayerData{.primaryId = humanId, .name = "Human"};
    });
    AssembledBatch batch;
    MMRRequest bot;
    bot.primaryId = "Unknown|Merlin";
    bot.name = "Merlin";
    batch.requests.push_back(bot);
    MMRRequest human;
    human.primaryId = humanId;
    human.name = "Human";
    batch.requests.push_back(human);
    g_mock_custom_api_response_code = 200;
    g_mock_custom_api_response = R"({"players":[{"platform":"Steam","account_id":"76561198000000001","skills":[{"playlist":11,"mmr":1475,"tier":17,"division":1,"matches_played":30}]}]})";
    ProcessBatch(std::move(batch));
    EXPECT_EQ(g_mock_perform_count.load(), 1);
    const auto payload = nlohmann::json::parse(g_mock_post_fields);
    ASSERT_EQ(payload.at("players").size(), 1u);
    EXPECT_EQ(payload.at("players").front().at("account_id"), "76561198000000001");
    const auto snapshot = sessionState->liveMatch->GetSnapshot();
    EXPECT_TRUE(snapshot->roster.at(humanId).fetched);
    EXPECT_FALSE(snapshot->roster.at(humanId).fetchFailed);
    EXPECT_EQ(snapshot->roster.at(humanId).mmr, 1475);
}

TEST_F(MmrServiceTest, SignedInUsesBearerHeadersAndIsPrimaryForAllPlayers) {
    auto& account = *accountClient;
    AccountClient::DeviceKeyPair keyPair;
    ASSERT_TRUE(account.EnsureDeviceKey(&keyPair));
    Config::Update([&](ConfigData& c) {
        c.enable_mmr_tracking = false;
        c.custom_api_enabled = true;
        c.custom_api_key = "legacy_key_should_not_be_used";
        c.account_refresh_token = "valid_refresh_token";
        c.account_signed_in_name = "SignedInPlayer";
        c.account_device_public_id = keyPair.publicId;
    },
                   false);
    account.SyncFromConfig();
    account.SetClockForTests([]() { return 1700000000; });
    account.SetCachedAccessTokenForTests("bearer_token_abc", 1700000900);

    g_mock_response_code = 500;
    g_mock_custom_api_response_code = 200;
    g_mock_custom_api_response = R"({
        "players": [{
            "platform": "Epic",
            "account_id": "opp_id",
            "skills": [
                { "playlist": 11, "mmr": 1310.0, "tier": 15, "division": 1, "matches_played": 30 }
            ]
        }]
    })";

    LiveMatchStoreTestAccess::Update(*sessionState->liveMatch, [](MatchState& ms) {
        ms.myPrimaryId = "Epic|local_id";
        ms.roster["Epic|opp_id"] = PlayerData{.primaryId = "Epic|opp_id", .name = "Opponent"};
    });
    OmniNet::Request capturedReq;
    OmniNet::SetTransportForTesting([&](const OmniNet::Request& req) {
        capturedReq = req;
        g_mock_perform_count.fetch_add(1);
        OmniNet::Response res;
        res.status = 200;
        res.body = g_mock_custom_api_response;
        return res;
    });

    FetchRosterProfile("Epic|opp_id", "Opponent");

    EXPECT_EQ(g_mock_perform_count.load(), 1);
    EXPECT_EQ(capturedReq.op, OmniNet::Op::Ranks);
    EXPECT_EQ(capturedReq.accessToken, "bearer_token_abc");
    EXPECT_EQ(capturedReq.devicePublicId, keyPair.publicId);
    auto snap = sessionState->liveMatch->GetSnapshot();
    ASSERT_TRUE(snap->roster.count("Epic|opp_id") > 0);
    EXPECT_EQ(snap->roster.at("Epic|opp_id").mmr, 1310);
    EXPECT_EQ(snap->roster.at("Epic|opp_id").rankVerificationSource, "ServerA");
}

TEST_F(MmrServiceTest, SignedIn401RefreshesOnceAndRetriesOnceBeforeSigningOutOnSecond401) {
    auto& account = *accountClient;
    AccountClient::DeviceKeyPair keyPair;
    ASSERT_TRUE(account.EnsureDeviceKey(&keyPair));
    Config::Update([&](ConfigData& c) {
        c.enable_mmr_tracking = false;
        c.custom_api_enabled = true;
        c.account_refresh_token = "initial_refresh_token";
        c.account_signed_in_name = "SignedInPlayer";
        c.account_device_public_id = keyPair.publicId;
    },
                   false);
    account.SyncFromConfig();
    account.SetClockForTests([]() { return 1700000000; });
    account.SetCachedAccessTokenForTests("expired_access_token", 1700000900);

    int refreshCalls = 0;
    g_mock_refresh_fn = [&](const OmniNet::Request& req) {
        EXPECT_EQ(req.op, OmniNet::Op::AuthRefresh);
        ++refreshCalls;
        OmniNet::Response resp;
        resp.status = 200;
        resp.body = nlohmann::json{
            {"access_token", "fresh_access_token_" + std::to_string(refreshCalls)},
            {"expires_in", 900},
            {"refresh_token", "rotated_refresh_token_" + std::to_string(refreshCalls)},
            {"refresh_expires_in", 2592000},
            {"account", {{"display_name", "SignedInPlayer"}}},
            {"device", {{"public_id", keyPair.publicId}, {"status", "active"}}}}
                        .dump();
        return resp;
    };

    g_mock_custom_api_response_code = 200;
    g_mock_custom_api_status_sequence = {401, 200};
    g_mock_custom_api_response = R"({
        "players": [{
            "platform": "Steam",
            "account_id": "76561198000000001",
            "skills": [
                { "playlist": 11, "mmr": 1400.0, "tier": 16, "division": 2, "matches_played": 50 }
            ]
        }]
    })";

    MMRRequest req;
    req.primaryId = "Steam|76561198000000001";
    req.name = "PlayerOne";
    EXPECT_EQ(FetchCustom(req), CustomApiFetchResult::SuccessFinished);
    EXPECT_EQ(refreshCalls, 1);
    EXPECT_EQ(g_mock_perform_count.load(), 2);
    EXPECT_TRUE(account.IsSignedIn());
    EXPECT_EQ(Config::Read().account_refresh_token, "rotated_refresh_token_1");

    g_mock_perform_count.store(0);
    g_mock_custom_api_status_sequence = {401, 401};
    EXPECT_EQ(FetchCustom(req), CustomApiFetchResult::AuthFailure);
    EXPECT_EQ(refreshCalls, 2);
    EXPECT_EQ(g_mock_perform_count.load(), 2);
    EXPECT_FALSE(account.IsSignedIn());
    EXPECT_TRUE(Config::Read().account_refresh_token.empty());
    std::string reason;
    EXPECT_TRUE(account.ConsumeSignedOutNotification(reason));
    EXPECT_FALSE(reason.empty());
}

TEST_F(MmrServiceTest, SignedInCustomApiFailureOnlyFallsBackToTrackerWhenMmrTrackingEnabled) {
    auto& account = *accountClient;
    AccountClient::DeviceKeyPair keyPair;
    ASSERT_TRUE(account.EnsureDeviceKey(&keyPair));
    Config::Update([&](ConfigData& c) {
        c.enable_mmr_tracking = false;
        c.custom_api_enabled = true;
        c.account_refresh_token = "valid_refresh_token";
        c.account_signed_in_name = "SignedInPlayer";
        c.account_device_public_id = keyPair.publicId;
    },
                   false);
    account.SyncFromConfig();
    account.SetClockForTests([]() { return 1700000000; });
    account.SetCachedAccessTokenForTests("bearer_token_abc", 1700000900);

    g_mock_custom_api_response_code = 404;
    g_mock_response_code = 200;
    g_mock_response = R"({
        "data": {
            "segments": [{
                "type": "playlist",
                "attributes": { "playlistId": 11 },
                "stats": {
                    "rating": { "value": 1350 },
                    "tier": { "metadata": { "name": "Champion I" } },
                    "division": { "metadata": { "name": "Division II" } },
                    "matchesPlayed": { "value": 40 }
                }
            }]
        }
    })";

    LiveMatchStoreTestAccess::Update(*sessionState->liveMatch, [](MatchState& ms) {
        ms.roster["Steam|76561198000000099"] =
            PlayerData{.primaryId = "Steam|76561198000000099", .name = "TestTarget"};
    });
    FetchRosterProfile("Steam|76561198000000099", "TestTarget");
    EXPECT_EQ(g_mock_perform_count.load(), 1);
    {
        auto snap = sessionState->liveMatch->GetSnapshot();
        EXPECT_TRUE(snap->roster.at("Steam|76561198000000099").fetchFailed);
    }

    g_mock_perform_count.store(0);
    Config::Update([](ConfigData& c) { c.enable_mmr_tracking = true; }, false);
    FetchRosterProfile("Steam|76561198000000099", "TestTarget");
    EXPECT_EQ(g_mock_perform_count.load(), 2);
    {
        auto snap = sessionState->liveMatch->GetSnapshot();
        EXPECT_FALSE(snap->roster.at("Steam|76561198000000099").fetchFailed);
        EXPECT_EQ(snap->roster.at("Steam|76561198000000099").mmr, 1350);
        EXPECT_EQ(snap->roster.at("Steam|76561198000000099").rankVerificationSource, "Tracker");
    }
}
TEST(MmrServiceBatchTest, SixRosterRequestsFormSingleBatchWithSixPlayers) {
    std::vector<MMRRequest> requests;
    for (int i = 1; i <= 6; ++i) {
        MMRRequest req;
        req.primaryId = "Epic|epic_player_" + std::to_string(i) + "|0";
        req.name = "Player" + std::to_string(i);
        req.reason = MMRRequestReason::Roster;
        requests.push_back(std::move(req));
    }

    const auto now = std::chrono::steady_clock::now();
    const auto batch = AssembleCustomApiBatch(requests, now, 16);
    EXPECT_EQ(batch.requests.size(), 6u);
    EXPECT_TRUE(batch.playlist.empty());
    EXPECT_EQ(batch.playlistId, 0);

    const nlohmann::json body = BuildCustomApiBatchJson(batch);
    ASSERT_TRUE(body.is_object());
    ASSERT_TRUE(body.contains("players"));
    ASSERT_TRUE(body["players"].is_array());
    EXPECT_EQ(body["players"].size(), 6u);
    EXPECT_FALSE(body.contains("playlist"));

    for (int i = 0; i < 6; ++i) {
        const auto& p = body["players"][i];
        EXPECT_EQ(p["platform"], "Epic");
        EXPECT_EQ(p["account_id"], "epic_player_" + std::to_string(i + 1));
    }
}

TEST(MmrServiceBatchTest, TwentyRosterRequestsSplitIntoSixteenAndFour) {
    std::vector<MMRRequest> all20;
    for (int i = 1; i <= 20; ++i) {
        MMRRequest req;
        req.primaryId = "Steam|765611980000000" + (i < 10 ? "0" + std::to_string(i) : std::to_string(i)) + "|0";
        req.name = "SteamPlayer" + std::to_string(i);
        req.reason = MMRRequestReason::Roster;
        all20.push_back(std::move(req));
    }

    const auto now = std::chrono::steady_clock::now();
    const auto batch1 = AssembleCustomApiBatch(all20, now, 16);
    EXPECT_EQ(batch1.requests.size(), 16u);
    EXPECT_EQ(batch1.requests.front().name, "SteamPlayer1");
    EXPECT_EQ(batch1.requests.back().name, "SteamPlayer16");

    const std::vector<MMRRequest> remaining4(all20.begin() + 16, all20.end());
    const auto batch2 = AssembleCustomApiBatch(remaining4, now, 16);
    EXPECT_EQ(batch2.requests.size(), 4u);
    EXPECT_EQ(batch2.requests.front().name, "SteamPlayer17");
    EXPECT_EQ(batch2.requests.back().name, "SteamPlayer20");
}

TEST(MmrServiceBatchTest, MixedPlaylistsSplitIntoDistinctBatches) {
    std::vector<MMRRequest> mixed;

    MMRRequest r1;
    r1.primaryId = "Epic|p1|0";
    r1.playlist = "2v2";
    r1.reason = MMRRequestReason::Roster;
    mixed.push_back(r1);

    MMRRequest r2;
    r2.primaryId = "Epic|p2|0";
    r2.playlist = "3v3";
    r2.reason = MMRRequestReason::Roster;
    mixed.push_back(r2);

    MMRRequest r3;
    r3.primaryId = "Epic|p3|0";
    r3.playlist = "2v2";
    r3.reason = MMRRequestReason::Roster;
    mixed.push_back(r3);

    MMRRequest r4;
    r4.primaryId = "Epic|p4|0";
    r4.playlist = "";
    r4.reason = MMRRequestReason::Roster;
    mixed.push_back(r4);

    const auto now = std::chrono::steady_clock::now();
    const auto batch2v2 = AssembleCustomApiBatch(mixed, now, 16);
    EXPECT_EQ(batch2v2.requests.size(), 2u);
    EXPECT_EQ(batch2v2.playlist, "2v2");
    EXPECT_EQ(batch2v2.playlistId, 11);
    EXPECT_EQ(batch2v2.requests[0].primaryId, "Epic|p1|0");
    EXPECT_EQ(batch2v2.requests[1].primaryId, "Epic|p3|0");

    const nlohmann::json body = BuildCustomApiBatchJson(batch2v2);
    ASSERT_TRUE(body.contains("playlist"));
    EXPECT_EQ(body["playlist"], 11);
    EXPECT_EQ(body["players"].size(), 2u);
}

TEST(MmrServiceBatchTest, LocalFastLaneRequestNotBatchedOrDelayed) {
    std::vector<MMRRequest> candidates;

    MMRRequest postMatch;
    postMatch.primaryId = "Epic|local_hero|0";
    postMatch.matchGuid = "match_fast_lane_guid";
    postMatch.reason = MMRRequestReason::PostMatch;
    candidates.push_back(postMatch);

    MMRRequest roster1;
    roster1.primaryId = "Epic|opp_1|0";
    roster1.reason = MMRRequestReason::Roster;
    candidates.push_back(roster1);

    MMRRequest roster2;
    roster2.primaryId = "Epic|opp_2|0";
    roster2.reason = MMRRequestReason::Roster;
    candidates.push_back(roster2);

    const auto now = std::chrono::steady_clock::now();
    const auto batch = AssembleCustomApiBatch(candidates, now, 16);
    EXPECT_EQ(batch.requests.size(), 2u);
    for (const auto& req : batch.requests) {
        EXPECT_EQ(req.reason, MMRRequestReason::Roster);
        EXPECT_NE(req.matchGuid, "match_fast_lane_guid");
    }
}

TEST(MmrServiceBatchTest, ResponseParsingMapsEachPlayerIncludingMissingAndErrored) {
    std::vector<MMRRequest> requests;

    MMRRequest r1;
    r1.primaryId = "Epic|player_success|0";
    r1.name = "SuccessPlayer";
    r1.reason = MMRRequestReason::Roster;
    requests.push_back(r1);

    MMRRequest r2;
    r2.primaryId = "Steam|76561198000000002|0";
    r2.name = "ErroredPlayer";
    r2.reason = MMRRequestReason::Roster;
    requests.push_back(r2);

    MMRRequest r3;
    r3.primaryId = "Xbox|2535421607154237|0";
    r3.name = "MissingPlayer";
    r3.reason = MMRRequestReason::Roster;
    requests.push_back(r3);

    const nlohmann::json jsonResp = {
        {"players", nlohmann::json::array({{{"platform", "Epic"},
                                            {"account_id", "player_success"},
                                            {"observed_at_unix_ms", 1'800'000'000'123},
                                            {"skills", nlohmann::json::array({{{"playlist", 11}, {"mmr", 1250.4}, {"tier", 14}, {"division", 2}, {"matches_played", 80}}})},
                                            {"wins", 450}},
                                           {{"platform", "Steam"},
                                            {"account_id", "76561198000000002"},
                                            {"error", {{"code", "not_found"}, {"message", "Player has not played competitive matches"}}}}})}};

    const auto results = ParseCustomApiBatchResponse(requests, jsonResp);
    ASSERT_EQ(results.size(), 3u);

    EXPECT_EQ(results[0].request.primaryId, "Epic|player_success|0");
    EXPECT_EQ(results[0].status, BatchPlayerStatus::Success);
    EXPECT_EQ(results[0].profile.bestMmr, 1250);
    EXPECT_EQ(results[0].profile.totalWins, 450);
    EXPECT_EQ(results[0].profile.observedAtUnixMs, 1'800'000'000'123);
    EXPECT_EQ(results[0].profile.rankVerificationSource, "ServerA");

    EXPECT_EQ(results[1].request.primaryId, "Steam|76561198000000002|0");
    EXPECT_EQ(results[1].status, BatchPlayerStatus::NotFound);
    EXPECT_EQ(results[1].errorCode, "not_found");

    EXPECT_EQ(results[2].request.primaryId, "Xbox|2535421607154237|0");
    EXPECT_EQ(results[2].status, BatchPlayerStatus::NotFound);
    EXPECT_EQ(results[2].errorCode, "not_found");
}

TEST(MmrServiceBatchTest, SharedPlaylistStreakFollowsTheDisplayedSkill) {
    auto player = nlohmann::json::parse(R"({"skills":[
        {"playlist":43,"mmr":1100,"win_streak":4},
        {"playlist":63,"mmr":1200,"win_streak":-2}
    ]})");
    NormalizedProfileResult profile;
    ASSERT_TRUE(TryParseCustomApiPlayerProfile(player, profile));
    EXPECT_EQ(profile.playlistStreaks.at("heatseeker"), -2);

    auto& skills = player["skills"];
    skills[0]["mmr"] = 1300;
    ASSERT_TRUE(TryParseCustomApiPlayerProfile(player, profile));
    EXPECT_EQ(profile.playlistStreaks.at("heatseeker"), 4);

    skills[1]["mmr"] = 1400;
    skills[1].erase("win_streak");
    ASSERT_TRUE(TryParseCustomApiPlayerProfile(player, profile));
    EXPECT_TRUE(profile.playlistStreaks.empty());
    for (const auto& invalid : nlohmann::json::array({0, "3", 1.5, -2147483648LL, 4294967295ULL})) {
        skills[1]["win_streak"] = invalid;
        ASSERT_TRUE(TryParseCustomApiPlayerProfile(player, profile));
        EXPECT_EQ(profile.playlistMMRs.at("heatseeker"), 1400);
        EXPECT_TRUE(profile.playlistStreaks.empty());
    }
}

TEST(MmrServiceBatchTest, OnlyAnOmittedObservationCanUseTheCountReceipt) {
    auto player = nlohmann::json::parse(R"({"skills":[{"playlist":11,"mmr":1200,"matches_played":50}]})");
    NormalizedProfileResult profile{.receivedAtMs = 1'800'000'000'456, .observedAtUnixMs = 1'800'000'000'123};
    ASSERT_TRUE(TryParseCustomApiPlayerProfile(player, profile));
    EXPECT_EQ(profile.observedAtUnixMs, 0);
    EXPECT_EQ(profile.EvidenceTimeMs(), profile.receivedAtMs);
    profile.playlistMatches.clear();
    EXPECT_EQ(profile.EvidenceTimeMs(), 0);
    for (const auto& invalid : nlohmann::json::array({nullptr, -1, 0, 1.5, "1800000000123"})) {
        player["observed_at_unix_ms"] = invalid;
        ASSERT_TRUE(TryParseCustomApiPlayerProfile(player, profile));
        EXPECT_EQ(profile.playlistMMRs.at("2v2"), 1200);
        EXPECT_EQ(profile.EvidenceTimeMs(), 0);
    }
}

TEST(MmrServiceBatchTest, SplitscreenGuestSharesHostLookupInBatch) {
    AssembledBatch batch;
    for (const char* id : {"Epic|host_id|0", "Epic|other_id|0", "Epic|HOST_ID|1"}) {
        MMRRequest req;
        req.primaryId = id;
        req.reason = MMRRequestReason::Roster;
        batch.requests.push_back(std::move(req));
    }

    const nlohmann::json body = BuildCustomApiBatchJson(batch);
    ASSERT_EQ(body["players"].size(), 2u);
    EXPECT_EQ(body["players"][0]["account_id"], "host_id");
    EXPECT_EQ(body["players"][1]["account_id"], "other_id");

    const nlohmann::json jsonResp = {
        {"players", nlohmann::json::array({{{"platform", "Epic"},
                                            {"account_id", "host_id"},
                                            {"skills", nlohmann::json::array({{{"playlist", 11}, {"mmr", 1250.4}, {"tier", 14}, {"division", 2}, {"matches_played", 80}}})}},
                                           {{"platform", "Epic"},
                                            {"account_id", "other_id"},
                                            {"skills", nlohmann::json::array({{{"playlist", 11}, {"mmr", 900.0}, {"tier", 10}, {"division", 1}, {"matches_played", 40}}})}}})}};
    const auto results = ParseCustomApiBatchResponse(batch.requests, jsonResp);
    ASSERT_EQ(results.size(), 3u);
    EXPECT_EQ(results[0].status, BatchPlayerStatus::Success);
    EXPECT_EQ(results[0].profile.bestMmr, 1250);
    EXPECT_EQ(results[1].profile.bestMmr, 900);
    EXPECT_EQ(results[2].status, BatchPlayerStatus::Success);
    EXPECT_EQ(results[2].profile.bestMmr, 1250);
}

TEST(MmrServiceBatchTest, TrackedAccountBatchSetsIncludeRewardsWhileRosterAndPostMatchOmit) {
    AssembledBatch trackedBatch;
    MMRRequest t1;
    t1.primaryId = "Epic|tracked_player_1|0";
    t1.name = "TrackedPlayer1";
    t1.reason = MMRRequestReason::TrackedAccount;
    trackedBatch.requests.push_back(t1);

    MMRRequest t2;
    t2.primaryId = "Steam|76561198000000001|0";
    t2.name = "TrackedPlayer2";
    t2.reason = MMRRequestReason::TrackedAccount;
    trackedBatch.requests.push_back(t2);

    const nlohmann::json trackedBody = BuildCustomApiBatchJson(trackedBatch);
    ASSERT_TRUE(trackedBody.contains("include_rewards"));
    EXPECT_TRUE(trackedBody["include_rewards"].get<bool>());

    AssembledBatch rosterBatch;
    MMRRequest r1;
    r1.primaryId = "Epic|roster_player_1|0";
    r1.name = "RosterPlayer1";
    r1.reason = MMRRequestReason::Roster;
    rosterBatch.requests.push_back(r1);

    const nlohmann::json rosterBody = BuildCustomApiBatchJson(rosterBatch);
    EXPECT_FALSE(rosterBody.contains("include_rewards"));

    AssembledBatch postMatchBatch;
    MMRRequest p1;
    p1.primaryId = "Epic|postmatch_player_1|0";
    p1.name = "PostMatchPlayer1";
    p1.reason = MMRRequestReason::PostMatch;
    postMatchBatch.requests.push_back(p1);

    const nlohmann::json postMatchBody = BuildCustomApiBatchJson(postMatchBatch);
    EXPECT_FALSE(postMatchBody.contains("include_rewards"));

    AssembledBatch mixedBatch;
    mixedBatch.requests.push_back(t1);
    mixedBatch.requests.push_back(r1);

    const nlohmann::json mixedBody = BuildCustomApiBatchJson(mixedBatch);
    EXPECT_FALSE(mixedBody.contains("include_rewards"));
}

TEST(MmrServiceBatchTest, ResponseParsingExtractsSeasonRewards) {
    std::vector<MMRRequest> requests;
    MMRRequest req;
    req.primaryId = "Epic|player_rewards|0";
    req.name = "RewardsPlayer";
    req.reason = MMRRequestReason::TrackedAccount;
    requests.push_back(req);

    const nlohmann::json jsonResp = {
        {"players", nlohmann::json::array({{{"platform", "Epic"},
                                            {"account_id", "player_rewards"},
                                            {"skills", nlohmann::json::array({{{"playlist", 11}, {"mmr", 1250.4}, {"tier", 14}, {"division", 2}, {"matches_played", 80}}})},
                                            {"season_rewards", {{"level", 6}, {"wins", 3}}}}})}};

    const auto results = ParseCustomApiBatchResponse(requests, jsonResp);
    ASSERT_EQ(results.size(), 1u);
    EXPECT_EQ(results[0].status, BatchPlayerStatus::Success);
    ASSERT_TRUE(results[0].profile.seasonRewards.has_value());
    EXPECT_EQ(results[0].profile.seasonRewards->level, 6);
    EXPECT_EQ(results[0].profile.seasonRewards->wins, 3);
}

TEST_F(MmrServiceTest, RecentServerOpeningDefersRecoveryAndPostMatchUntilCacheExpiry) {
    using namespace std::chrono_literals;
    using Clock = std::chrono::steady_clock;
    SetUpSignedInDeviceAuth();
    const std::string player = "Steam|76561198000000001";
    const auto nowMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                           std::chrono::system_clock::now().time_since_epoch())
                           .count();
    const auto start = Clock::now();
    MmrReconciler source;
    std::vector<RestorableRatingMatch> restored;
    for (int index = 0; index < 2; ++index) {
        const std::string guid = "restored-" + std::to_string(index);
        source.EnqueuePendingDestroyedMatch(
            {.primaryId = player, .matchGuid = guid, .playlist = "2v2", .previousMmr = 1200, .previousMatches = 50, .previousMmrIsPlaylistSpecific = true, .destroyedAtUnixMs = nowMs, .validCompetitiveMatch = true, .counterScope = {"ServerA", 11}, .previousRankAtMs = nowMs - (index ? 1000 : 15000)}, 1);
        source.SetCapture(guid, MatchRatingCapture{"session", index + 1});
        const auto* saved = source.GetRecord(guid);
        ASSERT_NE(saved, nullptr);
        restored.push_back({{*saved->capture, guid, saved->primaryId, saved->attribution}, "Hero", nowMs, {}, 0});
    }
    core->ResumeRatingWork(std::move(restored));
    core->RequestRestoredRatings(fetcher.get());
    ASSERT_EQ(fetcher->PendingRequestCount(), 1u);
    EXPECT_EQ(sessionState->liveMatch->GetSnapshot()->PendingRankStatus(player, "restored-1"),
              PendingRankCheck::Checking);
    EXPECT_FALSE(fetcher->Queue().PopNext(start + 18s, true));
    ASSERT_TRUE(fetcher->Queue().PopNext(start + 21s, true));

    fetcher->EnqueuePostMatch({.primaryId = player, .matchGuid = "just-ended", .previousServerObservationMs = nowMs - 2000});
    EXPECT_FALSE(fetcher->Queue().PopNextPostMatch(start + 17s, true));
    EXPECT_TRUE(fetcher->Queue().PopNextPostMatch(start + 21s, true));
    EXPECT_EQ(g_mock_perform_count.load(), 0);
}

TEST_F(MmrServiceTest, CustomApiStalePostMatchKeepsRetryWithoutProvisionalPoint) {
    SetUpSignedInDeviceAuth(false);
    fetcher->Queue().SetRunningCheck([] { return true; });
    const std::string playerId = "Steam|76561198000000001";
    RegisterMatch({playerId, "Player", "batch-stale", "2v2", 1200, 50, true, true});
    AssembledBatch batch;
    MMRRequest req;
    req.primaryId = playerId;
    req.name = "Player";
    req.matchGuid = "batch-stale";
    req.playlist = "2v2";
    req.previousMmr = 1200;
    req.previousMatches = 50;
    req.previousMmrIsPlaylistSpecific = true;
    req.won = true;
    req.reason = MMRRequestReason::PostMatch;
    batch.requests.push_back(req);
    g_mock_custom_api_response_code = 200;
    g_mock_custom_api_response = R"({"players":[{"platform":"Steam","account_id":"76561198000000001","skills":[{"playlist":11,"mmr":1200,"tier":17,"division":1,"matches_played":50}]}]})";

    ProcessBatch(std::move(batch));

    EXPECT_TRUE(PlaylistMatchPoints(*sessionState, "2v2").empty());
    EXPECT_EQ(fetcher->PendingRequestCount(), 1u);
}

TEST_F(MmrServiceTest, EpicServerARankedPostsPersistAfterTournament) {
    using database::repository::RatingSideState;
    using namespace std::chrono_literals;
    SetUpSignedInDeviceAuth(false);
    fetcher->Queue().SetRunningCheck([] { return true; });
    const std::string epic = "Epic|fixture_epic_id|0";
    LiveMatchStoreTestAccess::SetLocalPrimaryId(*sessionState->liveMatch, epic);
    DatabaseManager db;
    ASSERT_TRUE(db.Initialize(":memory:"));

    int64_t observedMs = 1'700'000'000'000;
    const auto stamp = [&] {
        return SessionTimestamp{std::chrono::steady_clock::time_point{1s},
                                std::chrono::system_clock::time_point{std::chrono::milliseconds{observedMs + 1000}}};
    };
    const auto profile = [&](int mmr, int count, int tournamentMmr, int tournamentCount) {
        observedMs += 30'000;
        const auto skills = nlohmann::json::array({
            {{"playlist", 11}, {"mmr", 0}, {"matches_played", 3}},
            {{"playlist", 13}, {"mmr", mmr}, {"matches_played", count}},
            {{"playlist", 34}, {"mmr", tournamentMmr}, {"matches_played", tournamentCount}},
        });
        return nlohmann::json{{"players", nlohmann::json::array({
                                              {{"platform", "Epic"}, {"account_id", "fixture_epic_id"}, {"skills", skills}, {"observed_at_unix_ms", observedMs}},
                                          })}}
            .dump();
    };
    const auto pump = [&] {
        ranks->PumpEffects(*mailbox, [&](const SideEffects& effects) {
            for (const auto& span : effects.ratingSpans)
                EXPECT_TRUE(db.ApplyRatingSpan(span));
            if (effects.retryPostMatch)
                fetcher->RetryPostMatch(effects.retryPostMatch->request, effects.retryPostMatch->delay);
        });
    };
    g_mock_custom_api_response_code = 200;
    g_mock_custom_api_response = profile(1059, 22, 1040, 0);
    fetcher->Enqueue(epic, "Player");
    const auto roster = fetcher->TakeNextTrackerRequest();
    ASSERT_TRUE(roster);
    ASSERT_TRUE(fetcher->FetchProfile(*roster));
    pump();

    const auto beginMatch = [&](const char* guid, int playlistId) {
        core->Process({TelemetryEvents::MatchCreatedEvent{.matchGuid = guid}, stamp()});
        LiveMatchStoreTestAccess::Update(*sessionState->liveMatch, [&](MatchState& match) {
            match.inMatch = true;
            match.playlistId = playlistId;
            match.arenaName = "DFH Stadium";
            match.myTeam = 0;
            match.roundEverStarted = true;
            match.localPlayerWasActive = true;
            match.score = {1, 2};
            auto& player = match.roster[epic];
            player.primaryId = epic;
            player.team = 0;
        });
    };
    const auto fetchPost = [&](const SideEffects& terminal, bool transient) {
        ASSERT_TRUE(terminal.fetchPostMatch);
        fetcher->EnqueuePostMatch(*terminal.fetchPostMatch);
        if (transient) g_mock_custom_api_status_sequence = {500, 200};
        for (int attempt = 0; attempt < (transient ? 2 : 1); ++attempt) {
            const auto post = fetcher->Queue().PopNextPostMatch(std::chrono::steady_clock::now() + 1s);
            ASSERT_TRUE(post);
            ASSERT_TRUE(fetcher->FetchProfile(*post));
            pump();
        }
    };
    const auto terminal = [&](auto event) {
        return core->Process({std::move(event), stamp()});
    };
    beginMatch("tournament", 34);
    const auto tournament = terminal(TelemetryEvents::MatchEndedEvent{.matchGuid = "tournament", .winnerTeam = 0});
    ASSERT_TRUE(tournament.saveMatch);
    db.SaveMatch(tournament.saveSnapshot);
    g_mock_custom_api_response = profile(1059, 22, 1060, 1);
    fetchPost(tournament, false);
    terminal(TelemetryEvents::MatchDestroyedEvent{.matchGuid = "tournament"});

    beginMatch("standard-win", 13);
    const auto win = terminal(TelemetryEvents::MatchEndedEvent{.matchGuid = "standard-win", .winnerTeam = 0});
    ASSERT_TRUE(win.saveMatch);
    db.SaveMatch(win.saveSnapshot);
    g_mock_custom_api_response = profile(1079, 23, 1060, 1);
    fetchPost(win, true);
    terminal(TelemetryEvents::MatchDestroyedEvent{.matchGuid = "standard-win"});

    beginMatch("standard-loss", 13);
    const auto loss = terminal(TelemetryEvents::MatchDestroyedEvent{.matchGuid = "standard-loss", .teamScores = {2, 2}, .hasTeamScores = true});
    ASSERT_TRUE(loss.provisionalSaveSnapshot);
    db.SaveMatch(*loss.provisionalSaveSnapshot);
    database::sqlite::Connection connection(db.GetRawDb(), false);
    {
        database::sqlite::Statement pending(connection, R"(
            SELECT result_pending, win FROM Matches WHERE match_guid = 'standard-loss';
        )");
        ASSERT_TRUE(pending.Step());
        EXPECT_TRUE(pending.Get<bool>(0));
        EXPECT_TRUE(pending.IsNull(1));
    }
    g_mock_custom_api_response = profile(1060, 24, 1060, 1);
    fetchPost(loss, false);

    LiveMatchStoreTestAccess::Update(*sessionState->liveMatch, [&](MatchState& match) {
        ASSERT_EQ(match.ratingMembers.size(), 3u);
        for (const auto& member : match.ratingMembers) {
            ASSERT_TRUE(member.attribution);
            EXPECT_EQ(member.attribution->post.state, RatingSideState::Observed) << member.guid;
            EXPECT_FALSE(member.outcomePending) << member.guid;
        }
    });

    database::sqlite::Statement rows(connection, R"(
        SELECT a.post_state, a.post_mmr, m.result_pending, m.win,
               json_extract(a.post_evidence_json, '$.count'), json_extract(a.post_evidence_json, '$.scope')
        FROM Matches m JOIN MatchPlayers p ON p.match_id = m.id AND p.primary_id = m.rating_owner
        JOIN MatchRatingAttributions a ON a.player_row_id = p.id
        WHERE m.playlist_id = 13 ORDER BY m.rating_order;
    )");
    int count = 23;
    for (const int expected : {1079, 1060}) {
        ASSERT_TRUE(rows.Step());
        EXPECT_EQ(rows.Get<int>(0), static_cast<int>(RatingSideState::Observed));
        EXPECT_EQ(rows.Get<int>(1), expected);
        EXPECT_FALSE(rows.Get<bool>(2));
        EXPECT_EQ(rows.Get<std::optional<bool>>(3), count == 23);
        EXPECT_EQ(rows.Get<int>(4), count++);
        EXPECT_EQ(rows.Get<std::string>(5), "13");
    }
    EXPECT_FALSE(rows.Step());
}

TEST_F(MmrServiceTest, WholeBatchHttpFailureYieldsPerPlayerFailures) {
    SetUpSignedInDeviceAuth(false);

    AssembledBatch batch;
    for (int i = 1; i <= 3; ++i) {
        const std::string id = "Epic|fail_player_" + std::to_string(i) + "|0";
        LiveMatchStoreTestAccess::Update(*sessionState->liveMatch, [&](MatchState& ms) { ms.roster[id] = PlayerData{.primaryId = id, .name = "FailPlayer" + std::to_string(i)}; });
        MMRRequest req;
        req.primaryId = id;
        req.name = "FailPlayer" + std::to_string(i);
        req.reason = MMRRequestReason::Roster;
        req.retriesRemaining = 0;
        batch.requests.push_back(std::move(req));
    }

    g_mock_custom_api_response_code = 500;
    ProcessBatch(std::move(batch));

    auto snap = sessionState->liveMatch->GetSnapshot();
    for (int i = 1; i <= 3; ++i) {
        const std::string id = "Epic|fail_player_" + std::to_string(i) + "|0";
        ASSERT_TRUE(snap->roster.count(id));
        EXPECT_TRUE(snap->roster.at(id).fetched);
        EXPECT_TRUE(snap->roster.at(id).fetchFailed);
    }
}

TEST_F(MmrServiceTest, EndToEndCoalescesQueuedRosterRequestsIntoSingleHttpCall) {
    SetUpSignedInDeviceAuth(false);

    nlohmann::json playersArray = nlohmann::json::array();
    for (int i = 1; i <= 6; ++i) {
        playersArray.push_back({{"platform", "Epic"},
                                {"account_id", "batch_player_" + std::to_string(i)},
                                {"skills", nlohmann::json::array({{{"playlist", 11}, {"mmr", 1000.0 + i * 50}, {"tier", 10 + i}, {"division", 1}, {"matches_played", 20}}})},
                                {"wins", 100 * i}});
    }

    const nlohmann::json respJson = {{"players", playersArray}};
    g_mock_custom_api_response = respJson.dump();
    g_mock_custom_api_response_code = 200;

    for (int i = 1; i <= 6; ++i) {
        const std::string id = "Epic|batch_player_" + std::to_string(i) + "|0";
        LiveMatchStoreTestAccess::Update(*sessionState->liveMatch, [&](MatchState& ms) { ms.roster[id] = PlayerData{.primaryId = id, .name = "LobbyPlayer" + std::to_string(i)}; });
        fetcher->Enqueue(id, "LobbyPlayer" + std::to_string(i));
    }

    fetcher->Start();
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    fetcher->Stop();
    DrainRanks();

    EXPECT_EQ(g_mock_perform_count.load(), 1);

    ASSERT_FALSE(g_mock_post_fields.empty());
    const nlohmann::json postedJson = nlohmann::json::parse(g_mock_post_fields);
    ASSERT_TRUE(postedJson.contains("players"));
    EXPECT_EQ(postedJson["players"].size(), 6u);

    auto snap = sessionState->liveMatch->GetSnapshot();
    for (int i = 1; i <= 6; ++i) {
        const std::string id = "Epic|batch_player_" + std::to_string(i) + "|0";
        ASSERT_TRUE(snap->roster.count(id));
        EXPECT_TRUE(snap->roster.at(id).fetched);
        EXPECT_FALSE(snap->roster.at(id).fetchFailed);
        EXPECT_EQ(snap->roster.at(id).mmr, 1000 + i * 50);
        EXPECT_EQ(snap->roster.at(id).rankVerificationSource, "ServerA");
    }
}

TEST_F(MmrServiceTest, TrackerPathRemainsSingleRequestWhenCustomApiNotActive) {
    Config::Update([](ConfigData& c) {
        c.custom_api_enabled = false;
        c.enable_mmr_tracking = true;
    },
                   false);

    EXPECT_FALSE(fetcher->IsCustomApiActiveSource());
}

TEST_F(MmrServiceTest, UpdateRequiredOnRanksDoesNotSignOutAndFallsBackToTracker) {
    SetUpSignedInDeviceAuth(true);
    auto& account = *accountClient;
    EXPECT_TRUE(account.IsSignedIn());

    g_mock_response_code = 200;
    g_mock_response = R"({
        "data": {
            "segments": [{
                "type": "playlist",
                "attributes": {"playlistId": 11},
                "stats": {
                    "rating": {"value": 1150},
                    "tier": {"metadata": {"name": "Diamond I"}}
                }
            }]
        }
    })";

    OmniNet::SetTransportForTesting([](const OmniNet::Request& req) {
        OmniNet::Response res;
        if (req.op == OmniNet::Op::Ranks) {
            res.status = 426;
            res.updateRequired = true;
            res.body = R"({"error":{"code":"update_required","message":"Update OmniStats to keep live ranks."}})";
            return res;
        }
        return res;
    });

    LiveMatchStoreTestAccess::Update(*sessionState->liveMatch, [](MatchState& ms) {
        ms.roster["Epic|test_epic_id|0"] = PlayerData{.primaryId = "Epic|test_epic_id|0", .name = "TrackerPlayer"};
    });
    FetchRosterProfile("Epic|test_epic_id|0", "TrackerPlayer");

    EXPECT_TRUE(account.IsSignedIn());
    EXPECT_FALSE(Config::Read().account_refresh_token.empty());

    auto snap = sessionState->liveMatch->GetSnapshot();
    ASSERT_TRUE(snap->roster.count("Epic|test_epic_id|0") > 0);
    const auto& player = snap->roster.at("Epic|test_epic_id|0");
    EXPECT_TRUE(player.fetched);
    EXPECT_EQ(player.playlists.at("2v2"), 1150);
}

TEST_F(MmrServiceTest, UpdateRequiredOnRanksWithoutTrackerFailsWithUpdateMessage) {
    SetUpSignedInDeviceAuth(false);
    auto& account = *accountClient;
    EXPECT_TRUE(account.IsSignedIn());

    OmniNet::SetTransportForTesting([](const OmniNet::Request& req) {
        OmniNet::Response res;
        if (req.op == OmniNet::Op::Ranks) {
            res.status = 426;
            res.updateRequired = true;
            return res;
        }
        return res;
    });

    LiveMatchStoreTestAccess::Update(*sessionState->liveMatch, [](MatchState& ms) {
        ms.roster["Epic|test_epic_id|0"] = PlayerData{.primaryId = "Epic|test_epic_id|0", .name = "TestPlayer"};
    });
    FetchRosterProfile("Epic|test_epic_id|0", "TestPlayer");

    EXPECT_TRUE(account.IsSignedIn());
}

TEST_F(MmrServiceTest, UnchangedRankedLossWaitsForRatingWithSameMatchCounter) {
    EnqueuePostMatch("unchanged-loss", false);
    ranks->Reply("unchanged-loss", 1200, 51);
    auto points = PlaylistMatchPoints(*sessionState, "2v2");
    ASSERT_EQ(points.size(), 1u);
    EXPECT_TRUE(points[0].valueEstimated);
    EXPECT_FALSE(points[0].trackerCovered);
    ranks->Reply("unchanged-loss", 1191, 51);
    points = PlaylistMatchPoints(*sessionState, "2v2");
    ASSERT_EQ(points.size(), 1u);
    EXPECT_EQ(points[0].mmr, 1191);
    EXPECT_FALSE(points[0].valueEstimated);
    EXPECT_TRUE(points[0].trackerCovered);
}

TEST_F(MmrServiceTest, FlatRankedResponseAcrossTwoWinsKeepsBothPending) {
    EnqueuePostMatch("flat-win-a", true, 1200, 50);
    ranks->Reply("flat-win-a", 1200, 51);
    EnqueuePostMatch("flat-win-b", true, 1200, 51);
    ranks->Reply("flat-win-b", 1200, 52);
    auto points = PlaylistMatchPoints(*sessionState, "2v2");
    ASSERT_EQ(points.size(), 2u);
    EXPECT_TRUE(points[0].valueEstimated);
    EXPECT_TRUE(points[1].valueEstimated);
    EXPECT_FALSE(points[0].trackerCovered);
    EXPECT_FALSE(points[1].trackerCovered);
    ranks->Reply("flat-win-b", 1218, 52);
    points = PlaylistMatchPoints(*sessionState, "2v2");
    ASSERT_EQ(points.size(), 2u);
    EXPECT_EQ(points[0].mmr, 1209);
    EXPECT_EQ(points[1].mmr, 1218);
    EXPECT_TRUE(points[0].trackerCovered);
    EXPECT_TRUE(points[0].valueEstimated);
    EXPECT_TRUE(points[1].trackerCovered);
    EXPECT_FALSE(points[1].valueEstimated);
}
