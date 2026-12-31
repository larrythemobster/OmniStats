#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "utils/WorkQueue.hpp"
#include "core/accounts/PlayerSearch.hpp"
#include "core/accounts/RankHistorySource.hpp"
#include "core/accounts/TrackedAccounts.hpp"
#include "network/mmr/IRankProvider.hpp"

class DatabaseManager;
class MmrService;

class AccountManagerService {
  public:
    enum class RefreshState {
        Idle,
        Queued,
        Fetching,
        RateLimited,
        AuthRequired,
        NotFound,
        NoRankedData,
        ProviderUnavailable,
        Unsupported,
        Failed
    };

    struct AccountView {
        TrackedAccounts::AccountRecord record;
        RefreshState refreshState = RefreshState::Idle;
        std::string refreshDetail;
        int64_t retryAtUnix = 0;
    };

    struct HistorySnapshot {
        std::string playlistKey;
        std::string window;
        std::vector<std::string> accountIds;
        std::vector<TrackedAccounts::RankHistorySeries> series;
        bool loading = false;
        bool loaded = false;
    };

    struct PlayerHistory {
        enum class State {
            Loading,
            Ready,
            Unavailable, // saved history needs a signed-in OmniStats account
            Failed
        };
        std::string primaryId;
        State state = State::Unavailable;
        TrackedAccounts::RankHistoryByPlaylist playlists;
    };

    struct Snapshot {
        uint64_t version = 0;
        bool loaded = false;
        RankProvider provider = RankProvider::Unavailable;
        std::vector<AccountView> accounts;
        HistorySnapshot history;
    };

    struct PendingSearch {
        IPlayerSearch::Result result;
        std::atomic<bool> ready{false};
    };

    struct AddResult {
        enum class Status {
            Added,
            AlreadyTracked,
            Searching,
            Invalid
        };
        Status status = Status::Invalid;
        std::string primaryId;
        std::string message;
        std::shared_ptr<PendingSearch> search;
    };

    enum class RefreshRequest {
        Queued,
        AlreadyQueued,
        CoolingDown,
        ProviderUnavailable,
        Unsupported,
        UnknownAccount
    };

    struct ImportCandidate {
        TrackedAccounts::Identity identity;
        std::string lastKnownName;
    };

    static constexpr int64_t kStaleAfterSeconds = 30 * 60;
    static constexpr int64_t kManualRefreshCooldownSeconds = 60;
    static constexpr int64_t kAutoRefreshRetrySeconds = 5 * 60;
    static constexpr int64_t kSavedHistorySeconds = 5 * 60;

    AccountManagerService(std::shared_ptr<DatabaseManager> dbManager,
                          std::shared_ptr<MmrService> mmrFetcher,
                          std::function<int64_t()> clock = nullptr,
                          std::shared_ptr<WorkQueue> worker = nullptr,
                          std::shared_ptr<IRankHistorySource> historySource = nullptr,
                          std::shared_ptr<WorkQueue> historyWorker = nullptr,
                          std::shared_ptr<IPlayerSearch> playerSearch = nullptr);
    ~AccountManagerService();
    AccountManagerService(const AccountManagerService&) = delete;
    AccountManagerService& operator=(const AccountManagerService&) = delete;

    void Start();
    void Stop();

    uint64_t Version() const {
        return m_version.load(std::memory_order_acquire);
    }
    Snapshot GetSnapshot() const;

    AddResult AddManual(TrackedAccounts::Platform platform,
                        std::string_view accountInput,
                        std::string_view nickname);
    AddResult AddResolved(const IPlayerSearch::Match& player, std::string_view nickname);
    bool Rename(const std::string& primaryId, std::string_view nickname);
    bool Remove(const std::string& primaryId);

    RefreshRequest Refresh(const std::string& primaryId);
    size_t RefreshAll();
    size_t RefreshStale();
    // Worker-owned, nonblocking historical graph query. Repeated requests for
    // the same selection use cache until a successful rank save invalidates it.
    // Local readings appear first; saved server history joins them when it arrives.
    void RequestHistory(std::vector<std::string> accountIds,
                        std::string playlistKey, std::string window);
    // Loads one player's history in every playlist, tracked or not. Only the latest player is kept.
    void RequestPlayerHistory(const std::string& primaryId);
    PlayerHistory GetPlayerHistory() const;
    // Runs RefreshStale on the worker after Start's initial load.
    void QueueStartupRefresh();
    void RequestRatingRecovery(const std::string& owner = {});

    std::vector<ImportCandidate> ImportCandidates() const;
    size_t ImportKnown();

    void ObserveLocalAccount(const std::string& primaryId, const std::string& displayName);

    static RankProvider CurrentProvider();

  private:
    struct SinkGuard {
        std::mutex mutex;
        AccountManagerService* owner = nullptr;
    };

    int64_t NowUnix() const;
    void Publish();
    void ApplyFetchEvent(const TrackedAccountFetchEvent& event);
    RefreshRequest RefreshLocked(AccountView& account, int64_t now, bool manual);
    AccountView* FindLocked(const std::string& primaryId);
    void RequestSavedHistoryLocked(const std::vector<std::string>& primaryIds, int64_t now);
    std::vector<TrackedAccounts::RankHistorySeries> MergedHistoryLocked() const;
    AddResult RegisterLocked(const TrackedAccounts::Identity& identity,
                             std::string_view nickname,
                             std::string_view lastKnownName,
                             TrackedAccounts::DiscoverySource source,
                             int64_t now);
    void ObserveLocked(const std::string& primaryId, const std::string& displayName, int64_t now);
    void ResolveNamesOnWorker(const std::vector<std::string>& primaryIds, bool refreshAfter);
    void PostResolveNames(std::vector<std::string> primaryIds, bool refreshAfter);
    void PostDb(std::function<void(DatabaseManager&)> job);

    std::shared_ptr<DatabaseManager> m_db;
    std::shared_ptr<MmrService> m_fetcher;
    std::shared_ptr<SinkGuard> m_sinkGuard;

    mutable std::mutex m_mutex;
    bool m_loaded = false;
    bool m_started = false;
    std::vector<AccountView> m_accounts;
    HistorySnapshot m_history;
    bool m_historyDirty = true;
    uint64_t m_historyGeneration = 0;
    int64_t m_historyRequestedAtUnix = 0;
    int64_t m_historySinceUnix = 0;
    std::vector<TrackedAccounts::RankHistorySeries> m_localHistory;
    std::unordered_map<std::string, std::vector<TrackedAccounts::RankObservation>> m_everyLocalReading;
    // Memory only: a player can delete saved history, so it must not outlive the server's copy for long.
    IRankHistorySource::Histories m_savedHistory;
    std::unordered_map<std::string, int64_t> m_savedHistoryRequestedAt;
    PlayerHistory m_playerHistory;
    int64_t m_playerHistoryRequestedAtUnix = 0;
    std::atomic<uint64_t> m_playerHistoryGeneration{0};
    std::vector<std::pair<std::string, std::string>> m_pendingObservations;
    std::unordered_set<std::string> m_pending;
    std::unordered_set<std::string> m_seenThisRun;
    std::unordered_map<std::string, int64_t> m_lastManualRefresh;
    std::unordered_map<std::string, std::string> m_resolvedNames;
    int64_t m_nextSortOrder = 1;
    std::function<int64_t()> m_clock;
    std::atomic<uint64_t> m_version{1};

    std::shared_ptr<WorkQueue> m_worker;
    std::shared_ptr<IRankHistorySource> m_historySource;
    std::shared_ptr<IPlayerSearch> m_playerSearch;
    std::atomic<bool> m_stopping{false};
    // Separate from m_worker so a slow request never delays database work.
    std::shared_ptr<WorkQueue> m_historyWorker;
};

const char* RefreshStateKey(AccountManagerService::RefreshState state);
