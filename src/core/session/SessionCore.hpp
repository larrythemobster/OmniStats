#pragma once

#include <array>
#include <condition_variable>
#include <deque>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>
#include <unordered_set>

#include "core/effects/EffectRouter.hpp"
#include "core/reducer/TelemetryReducer.hpp"
#include "core/session/SessionMessage.hpp"
#include "network/mmr/MmrReconciler.hpp"

class SessionCore {
  public:
    explicit SessionCore(SessionState& state, MmrTimings timings = {});
    SideEffects Process(SessionMessage&& message, bool draining = false);
    SideEffects PrepareEffects(SideEffects effects);
    void ResumeRatingWork(std::vector<RestorableRatingMatch> matches);
    void RequestRestoredRatings(MmrService* service);
    SideEffects ApplyTrackedRank(const std::string& primaryId, const NormalizedProfileResult& profile,
                                 const ReducerContext& context);

  private:
    SideEffects ApplyPostMatchResult(PostMatchResult result, const ReducerContext& context, bool draining);
    void ApplyProfileResult(MMRRequest request, NormalizedProfileResult profile, const ReducerContext& context,
                            SideEffects& effects);
    enum class RankPass { Poll,
                          Final,
                          Tracked };
    bool Reconcile(const PendingPostMatchRecord& record, int fetchedMmr, int fetchedMatches,
                   const RankCounterScope& scope, const NormalizedProfileResult* profile, RankPass pass,
                   const ReducerContext& context, SideEffects& effects);
    bool UpdatePendingRankChecks(MatchState& match) const;
    std::chrono::milliseconds ServerRetryDelay(const MMRRequest& req, int64_t observedMs, int64_t nowMs) const;
    bool PrepareEffects(MatchState& match, SideEffects& effects);
    bool AwaitsQuickReply(const std::string& matchGuid) const;

    struct PostMatchPoll {
        int retriesRemaining = 0;
        int followUps = 0;
    };

    struct RestoredAccount {
        std::string name;
        int64_t observedMs = -1;
    };

    SessionState& m_state;
    MmrTimings m_rankTimings;
    MmrReconciler m_reconciler;
    std::unordered_map<std::string, RestoredAccount> m_restoredAccounts;
    std::unordered_map<std::string, PostMatchPoll> m_postMatchPolls;
    std::unordered_set<std::string> m_pendingRosterChecks;
    NormalizedProfileResult m_localProfile;
    std::string m_cachedAccount;
    uint64_t m_cachedSession = 0;
    bool m_cacheValid = false;
    uint64_t m_historyFloor = 0;
    bool m_waitForNewMatch = false;
    ReducerSettings m_settings;
    std::optional<uint64_t> m_configRevision;
    std::unique_ptr<InterruptedMatch> m_interrupted;
    bool m_disconnected = false;
    bool m_resetAfterDisconnect = false;
};

class SessionMailbox {
  public:
    static constexpr size_t TelemetryTypeCount = std::variant_size_v<TelemetryEvents::TelemetryEvent>;
    static constexpr size_t MessageTypeCount = TelemetryTypeCount + std::variant_size_v<SessionMessage::Payload> - 1;
    static constexpr size_t DisconnectedType = TelemetryTypeCount;
    static constexpr size_t PostMatchResultType = TelemetryTypeCount + 1;

    struct Metrics {
        size_t depth = 0;
        size_t peakDepth = 0;
        size_t queuedBytes = 0;
        size_t peakQueuedBytes = 0;
        std::chrono::steady_clock::duration oldestAge{};
        std::chrono::steady_clock::duration peakOldestAge{};
        size_t rejectedPosts = 0;
        std::array<WorkTiming, MessageTypeCount> messages;
        std::array<WorkTiming, EffectRouter::EffectCount> effects;
    };

    bool Post(SessionMessage::Payload payload, SessionTimestamp postedAt = SessionTimestamp::Now());
    std::string DeleteLocalHistory(std::shared_ptr<const LocalHistoryReview> reviewed = {});
    void Close();
    bool IsClosed() const;
    Metrics GetMetrics() const;

  private:
    friend class SessionCoreThread;
    friend class ScriptedRanks;

    struct Entry {
        SessionMessage message;
        size_t bytes;
    };

    struct Watermark {
        size_t depth;
        size_t bytes;
        std::chrono::steady_clock::duration oldest;
    };

    std::optional<Entry> Take();
    std::chrono::steady_clock::duration OldestAgeLocked() const;
    std::optional<Watermark> CheckWatermarkLocked();
    static void LogWatermark(const std::optional<Watermark>& watermark);

    mutable std::mutex m_mutex;
    std::condition_variable m_ready;
    std::deque<Entry> m_queue;
    bool m_closed = false;
    size_t m_peakDepth = 0;
    size_t m_queuedBytes = 0;
    size_t m_peakQueuedBytes = 0;
    size_t m_rejectedPosts = 0;
    std::chrono::steady_clock::duration m_peakOldestAge{};
    size_t m_nextDepthWarning = 512;
    std::chrono::steady_clock::duration m_nextAgeWarning = std::chrono::seconds(1);
    std::array<WorkTimer, MessageTypeCount> m_messageTimes;
    EffectRouter::Timings m_effectTimes;
};

class SessionCoreThread {
  public:
    SessionCoreThread(std::shared_ptr<SessionState> state,
                      std::shared_ptr<DatabaseManager> db = {},
                      std::shared_ptr<DiscordManager> discord = {},
                      std::shared_ptr<MmrService> mmr = {},
                      std::shared_ptr<AccountManagerService> accounts = {});
    ~SessionCoreThread();

    const std::shared_ptr<SessionMailbox>& Mailbox() const {
        return m_mailbox;
    }
    void Start();
    void Stop();

  private:
    void Run();

    std::shared_ptr<SessionMailbox> m_mailbox;
    std::shared_ptr<SessionState> m_state;
    std::shared_ptr<DatabaseManager> m_db;
    std::shared_ptr<DiscordManager> m_discord;
    std::shared_ptr<MmrService> m_mmr;
    std::shared_ptr<AccountManagerService> m_accounts;
    std::jthread m_worker;
};
