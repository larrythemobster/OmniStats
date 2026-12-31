#include "core/accounts/AccountManager.hpp"

#include "core/config/Config.hpp"
#include "core/game/SeasonCalendar.hpp"
#include "utils/PrivacyLog.hpp"
#include "database/DatabaseManager.hpp"
#include "network/mmr/MmrService.hpp"

#include <algorithm>
#include <chrono>
#include <iostream>
#include <optional>
#include <set>

using TrackedAccounts::AccountRecord;
using TrackedAccounts::DiscoverySource;
using TrackedAccounts::Identity;
using TrackedAccounts::PlaylistRank;

namespace {
    int64_t SystemNowUnix() {
        return std::chrono::duration_cast<std::chrono::seconds>(
                   std::chrono::system_clock::now().time_since_epoch())
            .count();
    }

    int64_t ToUnix(std::chrono::system_clock::time_point point) {
        return std::chrono::duration_cast<std::chrono::seconds>(point.time_since_epoch()).count();
    }

    std::string ProviderUnavailableDetail() {
        return "No rank source is configured. Enable Tracker rank lookup or sign in to OmniStats in Settings > Accounts.";
    }
}

const char* RefreshStateKey(AccountManagerService::RefreshState state) {
    using State = AccountManagerService::RefreshState;
    switch (state) {
    case State::Idle:
        return "idle";
    case State::Queued:
        return "queued";
    case State::Fetching:
        return "fetching";
    case State::RateLimited:
        return "rate_limited";
    case State::AuthRequired:
        return "auth_required";
    case State::NotFound:
        return "not_found";
    case State::NoRankedData:
        return "no_ranked_data";
    case State::ProviderUnavailable:
        return "provider_unavailable";
    case State::Unsupported:
        return "unsupported";
    case State::Failed:
        return "failed";
    }
    return "idle";
}

AccountManagerService::AccountManagerService(std::shared_ptr<DatabaseManager> dbManager,
                                             std::shared_ptr<MmrService> mmrFetcher,
                                             std::function<int64_t()> clock,
                                             std::shared_ptr<WorkQueue> worker,
                                             std::shared_ptr<IRankHistorySource> historySource,
                                             std::shared_ptr<WorkQueue> historyWorker,
                                             std::shared_ptr<IPlayerSearch> playerSearch)
    : m_db(std::move(dbManager)), m_fetcher(std::move(mmrFetcher)), m_sinkGuard(std::make_shared<SinkGuard>()),
      m_clock(std::move(clock)), m_worker(worker ? std::move(worker) : std::make_shared<WorkQueue>()),
      m_historySource(std::move(historySource)), m_playerSearch(std::move(playerSearch)), m_historyWorker(std::move(historyWorker)) {
    if ((m_historySource || m_playerSearch) && !m_historyWorker) m_historyWorker = std::make_shared<WorkQueue>();
    m_sinkGuard->owner = this;
}

AccountManagerService::~AccountManagerService() {
    Stop();
}

void AccountManagerService::Start() {
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_started) return;
        m_started = true;
    }
    if (m_fetcher) {
        m_fetcher->SetTrackedAccountSink([guard = m_sinkGuard](const TrackedAccountFetchEvent& event) {
            std::lock_guard<std::mutex> lock(guard->mutex);
            if (guard->owner) guard->owner->ApplyFetchEvent(event);
        });
    }
    m_worker->Enqueue([this]() {
        std::vector<AccountRecord> records;
        if (m_db) {
            records = m_db->ListTrackedAccounts();
            const auto season = SeasonCalendar(m_db->GetSeasons()).Current(NowUnix());
            if (season) {
                for (auto& record : records) {
                    if (const auto reward = m_db->GetTrackedAccountRewards(record.primaryId, season->season.season)) {
                        record.seasonRewards = TrackedAccounts::SeasonReward{
                            reward->season, reward->level, reward->wins, reward->observedAt};
                    }
                }
            }
        }
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_accounts.clear();
            m_accounts.reserve(records.size());
            for (auto& record : records) {
                m_nextSortOrder = (std::max)(m_nextSortOrder, record.sortOrder + 1);
                AccountView view;
                view.record = std::move(record);
                m_accounts.push_back(std::move(view));
            }
            m_loaded = true;
            const int64_t now = NowUnix();
            auto pending = std::move(m_pendingObservations);
            m_pendingObservations.clear();
            for (const auto& [primaryId, name] : pending)
                ObserveLocked(primaryId, name, now);
        }
        Publish();

        std::vector<std::string> unnamed;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            for (const auto& account : m_accounts) {
                if (account.record.lastKnownName.empty()) unnamed.push_back(account.record.primaryId);
            }
        }
        for (const auto& candidate : ImportCandidates())
            unnamed.push_back(candidate.identity.primaryId);
        ResolveNamesOnWorker(unnamed, false);
    },
                      true);

    const auto refresh = [this] {
        if (!m_fetcher || !Config::HasAccountRefreshToken() || CurrentProvider() == RankProvider::Unavailable) return;
        RefreshStale();
    };
    const auto interval = std::chrono::seconds(kStaleAfterSeconds);
    if (m_clock) {
        m_worker->SetPeriodicTask(interval, refresh, [this] {
            return WorkQueue::Clock::time_point{std::chrono::seconds(NowUnix())};
        });
    } else {
        m_worker->SetPeriodicTask(interval, refresh);
    }
}

void AccountManagerService::Stop() {
    {
        std::lock_guard<std::mutex> lock(m_sinkGuard->mutex);
        m_sinkGuard->owner = nullptr;
    }
    bool started = false;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        started = m_started;
    }
    if (started && m_fetcher) m_fetcher->SetTrackedAccountSink(nullptr);
    m_stopping = true;
    if (m_historyWorker) m_historyWorker->Stop();
    m_worker->Stop();
}

int64_t AccountManagerService::NowUnix() const {
    return m_clock ? m_clock() : SystemNowUnix();
}

void AccountManagerService::Publish() {
    m_version.fetch_add(1, std::memory_order_acq_rel);
}

void AccountManagerService::PostDb(std::function<void(DatabaseManager&)> job) {
    if (!m_db) return;
    m_worker->Enqueue([db = m_db, job = std::move(job)]() { job(*db); }, true);
}

RankProvider AccountManagerService::CurrentProvider() {
    return MmrService::ActiveRankProvider();
}

AccountManagerService::Snapshot AccountManagerService::GetSnapshot() const {
    Snapshot snapshot;
    snapshot.provider = CurrentProvider();
    std::lock_guard<std::mutex> lock(m_mutex);
    snapshot.version = m_version.load(std::memory_order_acquire);
    snapshot.loaded = m_loaded;
    snapshot.accounts = m_accounts;
    snapshot.history = m_history;
    return snapshot;
}

void AccountManagerService::RequestHistory(std::vector<std::string> accountIds,
                                           std::string playlistKey, std::string window) {
    if (!TrackedAccounts::IsSupportedPlaylistKey(playlistKey)) return;
    if (window != "day" && window != "week" && window != "month" && window != "all") return;
    std::vector<std::string> canonicalIds;
    const bool savedAvailable = m_historySource && m_historySource->Available();
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (!m_loaded) return;
        if (!savedAvailable) {
            m_savedHistory.clear();
            m_savedHistoryRequestedAt.clear();
        }
        for (const auto& rawId : accountIds) {
            const std::string id = TrackedAccounts::CanonicalPrimaryId(rawId);
            if (id.empty() || !FindLocked(id)) continue;
            if (std::find(canonicalIds.begin(), canonicalIds.end(), id) == canonicalIds.end())
                canonicalIds.push_back(id);
            if (canonicalIds.size() >= 5) break;
        }
        const int64_t now = NowUnix();
        // Relative windows age even without a successful new fetch. Refresh
        // the local graph cache at most once every five minutes while open.
        const bool expired = window != "all" && now - m_historyRequestedAtUnix >= 300;
        if (!m_historyDirty && !expired && m_history.playlistKey == playlistKey &&
            m_history.window == window && m_history.accountIds == canonicalIds) return;
        m_history.playlistKey = playlistKey;
        m_history.window = window;
        m_history.accountIds = canonicalIds;
        m_history.series.clear();
        m_history.loading = true;
        m_history.loaded = false;
        m_historyDirty = false;
        const uint64_t request = ++m_historyGeneration;
        m_historyRequestedAtUnix = now;
        const int64_t since = window == "day"     ? now - 86400
                              : window == "week"  ? now - 604800
                              : window == "month" ? now - 2592000
                                                  : 0;
        m_historySinceUnix = since;
        if (savedAvailable) RequestSavedHistoryLocked(canonicalIds, now);
        m_worker->Enqueue([this, request, ids = std::move(canonicalIds), playlistKey, since, savedAvailable]() {
            auto results = m_db ? m_db->GetTrackedAccountRankHistory(ids, playlistKey, since)
                                : std::vector<TrackedAccounts::RankHistorySeries>{};
            std::unordered_map<std::string, std::vector<TrackedAccounts::RankObservation>> everyReading;
            if (savedAvailable && m_db) {
                for (auto& series : since > 0 ? m_db->GetTrackedAccountRankHistory(ids, playlistKey, 0) : results)
                    everyReading[series.primaryId] = series.observations;
            }
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                if (request != m_historyGeneration) return;
                m_localHistory = std::move(results);
                m_everyLocalReading = std::move(everyReading);
                m_history.series = MergedHistoryLocked();
                m_history.loading = false;
                m_history.loaded = true;
            }
            Publish();
        },
                          true);
    }
    Publish();
}

void AccountManagerService::RequestRatingRecovery(const std::string& owner) {
    if (!m_db || !m_historySource || m_stopping) return;
    auto id = TrackedAccounts::CanonicalRatingOwner(owner);
    if (!owner.empty() && id.empty()) return;
    m_worker->Enqueue([this, id = std::move(id)] {
        if (m_stopping || !m_historySource->Available()) return;
        std::vector<std::string> candidates;
        {
            std::lock_guard lock(m_mutex);
            if (!m_started || !m_loaded) return;
            for (const auto& account : m_accounts) {
                const auto& record = account.record;
                if (id.empty() ? record.lastSeenAtUnix > 0 : id == record.primaryId)
                    candidates.push_back(record.primaryId);
            }
        }
        std::erase_if(candidates, [&](const auto& candidate) { return !m_db->HasRankHistoryEstimates(candidate); });
        if (candidates.empty() || m_stopping) return;
        std::lock_guard lock(m_mutex);
        std::erase_if(candidates, [&](const auto& candidate) { return !FindLocked(candidate); });
        RequestSavedHistoryLocked(candidates, NowUnix());
    });
}

void AccountManagerService::RequestSavedHistoryLocked(const std::vector<std::string>& primaryIds, int64_t now) {
    std::vector<std::string> due;
    for (const auto& id : primaryIds) {
        // Failed requests also wait, so an outage is not retried on every UI refresh.
        const auto requested = m_savedHistoryRequestedAt.find(id);
        if (requested != m_savedHistoryRequestedAt.end() && now - requested->second < kSavedHistorySeconds) continue;
        m_savedHistoryRequestedAt[id] = now;
        due.push_back(id);
    }
    if (due.empty()) return;
    m_historyWorker->Enqueue([this, due = std::move(due)]() {
        for (size_t offset = 0; offset < due.size(); offset += IRankHistorySource::kMaxAccounts) {
            if (m_stopping || !m_historySource->Available()) return;
            const auto end = (std::min)(offset + IRankHistorySource::kMaxAccounts, due.size());
            const std::vector<std::string> batch(due.begin() + offset, due.begin() + end);
            auto histories = m_historySource->Fetch(batch, [this] { return m_stopping.load(); });
            if (!histories || m_stopping) continue;
            for (const auto& id : batch) {
                const auto found = histories->find(id);
                {
                    std::lock_guard lock(m_mutex);
                    if (!FindLocked(id)) continue;
                    if (found == histories->end()) {
                        m_savedHistory.erase(id);
                        continue;
                    }
                }
                if (m_db && !m_stopping) {
                    auto writes = m_db->RecoverRankHistory(id, found->second);
                    if (!writes.empty() && m_fetcher) m_fetcher->PublishRecoveredRatings(std::move(writes));
                }
                std::lock_guard lock(m_mutex);
                if (FindLocked(id)) m_savedHistory[id] = std::move(found->second);
            }
        }
        {
            std::lock_guard lock(m_mutex);
            if (!m_history.loaded) return;
            m_history.series = MergedHistoryLocked();
        }
        Publish();
    });
}

std::vector<TrackedAccounts::RankHistorySeries> AccountManagerService::MergedHistoryLocked() const {
    std::vector<TrackedAccounts::RankHistorySeries> merged;
    merged.reserve(m_localHistory.size());
    for (const auto& local : m_localHistory) {
        // An account removed while a query ran must not reappear in the graph.
        const bool tracked = std::any_of(m_accounts.begin(), m_accounts.end(), [&](const AccountView& view) {
            return view.record.primaryId == local.primaryId;
        });
        if (!tracked) continue;
        merged.push_back(local);
        const auto saved = m_savedHistory.find(local.primaryId);
        const auto every = m_everyLocalReading.find(local.primaryId);
        if (saved == m_savedHistory.end() || every == m_everyLocalReading.end()) continue;
        const auto playlist = saved->second.find(m_history.playlistKey);
        if (playlist == saved->second.end()) continue;
        TrackedAccounts::MergeSavedHistory(merged.back(), every->second, playlist->second, m_historySinceUnix);
    }
    return merged;
}

AccountManagerService::PlayerHistory AccountManagerService::GetPlayerHistory() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_playerHistory;
}

void AccountManagerService::RequestPlayerHistory(const std::string& primaryId) {
    using State = PlayerHistory::State;
    const std::string id = TrackedAccounts::CanonicalPrimaryId(primaryId);
    const bool savedAvailable = !id.empty() && m_historySource && m_historySource->Available();
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        const int64_t now = NowUnix();
        const bool current = m_playerHistory.primaryId == id && now - m_playerHistoryRequestedAtUnix < kSavedHistorySeconds;
        if (current && savedAvailable && (m_playerHistory.state == State::Loading || m_playerHistory.state == State::Ready)) return;
        const uint64_t request = ++m_playerHistoryGeneration;
        const bool tracked = !id.empty() && FindLocked(id);
        m_playerHistory = {id, savedAvailable || tracked ? State::Loading : State::Unavailable, {}};
        m_playerHistoryRequestedAtUnix = now;
        if (savedAvailable || tracked) {
            (savedAvailable ? m_historyWorker : m_worker)->Enqueue([this, request, id, tracked, savedAvailable]() {
                const auto stale = [this, request] { return m_stopping || request != m_playerHistoryGeneration; };
                if (stale()) return;
                TrackedAccounts::RankHistoryByPlaylist playlists;
                if (tracked && m_db) {
                    for (const auto& playlist : TrackedAccounts::SupportedPlaylists()) {
                        for (auto& series : m_db->GetTrackedAccountRankHistory({id}, playlist.key, 0))
                            if (!series.observations.empty()) playlists[playlist.key] = std::move(series.observations);
                    }
                }
                std::optional<IRankHistorySource::Histories> saved;
                if (savedAvailable) saved = m_historySource->Fetch({id}, stale);
                if (saved) {
                    for (const auto& [playlist, observations] : (*saved)[id]) {
                        TrackedAccounts::RankHistorySeries series{id, playlists[playlist], {}, 0};
                        TrackedAccounts::MergeSavedHistory(series, playlists[playlist], observations, 0);
                        playlists[playlist] = std::move(series.observations);
                    }
                }
                {
                    std::lock_guard<std::mutex> lock(m_mutex);
                    if (stale()) return;
                    m_playerHistory.playlists = std::move(playlists);
                    m_playerHistory.state = saved ? State::Ready : savedAvailable ? State::Failed
                                                                                  : State::Unavailable;
                }
                Publish();
            });
        }
    }
    Publish();
}

AccountManagerService::AccountView* AccountManagerService::FindLocked(const std::string& primaryId) {
    const auto it = std::find_if(m_accounts.begin(), m_accounts.end(),
                                 [&](const AccountView& view) { return view.record.primaryId == primaryId; });
    return it == m_accounts.end() ? nullptr : &*it;
}

AccountManagerService::AddResult AccountManagerService::RegisterLocked(const Identity& identity,
                                                                       std::string_view nickname,
                                                                       std::string_view lastKnownName,
                                                                       DiscoverySource source,
                                                                       int64_t now) {
    AccountRecord record = TrackedAccounts::MakeRecord(identity, nickname, lastKnownName, source);
    record.createdAtUnix = now;
    record.sortOrder = m_nextSortOrder++;
    if (source == DiscoverySource::Auto) record.lastSeenAtUnix = now;

    AccountView view;
    view.record = record;
    m_accounts.push_back(std::move(view));
    PostDb([record](DatabaseManager& db) {
        if (db.RegisterTrackedAccount(record) == TrackedAccountInsertResult::Failed) {
            std::cout << "[Accounts] Failed to save tracked account "
                      << PrivacyLog::Sensitive(record.primaryId, "player ID") << ".\n";
        }
    });

    AddResult result;
    result.status = AddResult::Status::Added;
    result.primaryId = identity.primaryId;
    return result;
}

AccountManagerService::AddResult AccountManagerService::AddManual(TrackedAccounts::Platform platform,
                                                                  std::string_view accountInput,
                                                                  std::string_view nickname) {
    auto parsed = TrackedAccounts::ParseManualInput(platform, accountInput);
    if (parsed.identity) return AddResolved({std::move(*parsed.identity), {}}, nickname);

    AddResult result;
    if (parsed.searchName.empty()) {
        result.message = std::move(parsed.message);
        return result;
    }
    if (m_playerSearch) {
        auto pending = std::make_shared<PendingSearch>();
        if (m_historyWorker->Enqueue([this, weak = std::weak_ptr(pending), platform, name = std::move(parsed.searchName)] {
                const auto cancelled = [&] { return m_stopping || weak.expired(); };
                if (cancelled()) return;
                auto found = m_playerSearch->Search(platform, name, cancelled);
                if (auto lookup = weak.lock()) {
                    lookup->result = std::move(found);
                    lookup->ready.store(true, std::memory_order_release);
                    Publish();
                }
            })) {
            result.status = AddResult::Status::Searching;
            result.search = std::move(pending);
            return result;
        }
    }
    result.message = "Player search is unavailable. Enter the account ID instead.";
    return result;
}

AccountManagerService::AddResult AccountManagerService::AddResolved(const IPlayerSearch::Match& player, std::string_view nickname) {
    AddResult result;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (!m_loaded) {
            result.message = "Accounts are still loading. Try again in a moment.";
            return result;
        }
        if (const AccountView* existing = FindLocked(player.identity.primaryId)) {
            result.status = AddResult::Status::AlreadyTracked;
            result.primaryId = existing->record.primaryId;
            result.message = "This account is already tracked as \"" + TrackedAccounts::DisplayLabel(existing->record) + "\".";
            return result;
        }
        const int64_t now = NowUnix();
        result = RegisterLocked(player.identity, nickname, player.displayName, DiscoverySource::Manual, now);
        if (player.displayName.empty())
            PostResolveNames({result.primaryId}, true);
        else
            RefreshLocked(m_accounts.back(), now, false);
    }
    Publish();
    return result;
}

bool AccountManagerService::Rename(const std::string& primaryId, std::string_view nickname) {
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        AccountView* account = FindLocked(primaryId);
        if (!account) return false;
        std::string normalized = TrackedAccounts::NormalizeLabel(nickname, TrackedAccounts::kMaxNicknameLength);
        if (normalized == account->record.nickname) return true;
        account->record.nickname = normalized;
        PostDb([primaryId, normalized](DatabaseManager& db) { (void)db.UpdateTrackedAccountNickname(primaryId, normalized); });
    }
    Publish();
    return true;
}

bool AccountManagerService::Remove(const std::string& primaryId) {
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        const auto it = std::find_if(m_accounts.begin(), m_accounts.end(),
                                     [&](const AccountView& view) { return view.record.primaryId == primaryId; });
        if (it == m_accounts.end()) return false;
        m_accounts.erase(it);
        std::erase(m_history.accountIds, primaryId);
        std::erase_if(m_history.series, [&](const auto& series) { return series.primaryId == primaryId; });
        m_pending.erase(primaryId);
        m_lastManualRefresh.erase(primaryId);
        m_seenThisRun.erase(primaryId);
        m_savedHistory.erase(primaryId);
        m_savedHistoryRequestedAt.erase(primaryId);
        if (m_fetcher) m_fetcher->CancelTrackedAccount(primaryId);
        PostDb([primaryId](DatabaseManager& db) { (void)db.DeleteTrackedAccount(primaryId); });
    }
    Publish();
    return true;
}

AccountManagerService::RefreshRequest AccountManagerService::RefreshLocked(AccountView& account, int64_t now, bool manual) {
    const std::string& primaryId = account.record.primaryId;
    if (m_pending.count(primaryId)) return RefreshRequest::AlreadyQueued;
    if (manual) {
        const auto last = m_lastManualRefresh.find(primaryId);
        if (last != m_lastManualRefresh.end() && now - last->second < kManualRefreshCooldownSeconds) {
            return RefreshRequest::CoolingDown;
        }
    }
    if (!m_fetcher || CurrentProvider() == RankProvider::Unavailable) {
        account.refreshState = RefreshState::ProviderUnavailable;
        account.refreshDetail = ProviderUnavailableDetail();
        return RefreshRequest::ProviderUnavailable;
    }

    switch (m_fetcher->EnqueueTrackedAccount(primaryId, account.record.lastKnownName)) {
    case TrackedEnqueueResult::Queued:
    case TrackedEnqueueResult::AlreadyQueued:
        m_pending.insert(primaryId);
        account.refreshState = RefreshState::Queued;
        account.refreshDetail.clear();
        account.retryAtUnix = 0;
        if (manual) m_lastManualRefresh[primaryId] = now;
        return RefreshRequest::Queued;
    case TrackedEnqueueResult::ProviderUnavailable:
        account.refreshState = RefreshState::ProviderUnavailable;
        account.refreshDetail = ProviderUnavailableDetail();
        return RefreshRequest::ProviderUnavailable;
    case TrackedEnqueueResult::InvalidIdentity:
        account.refreshState = RefreshState::Unsupported;
        account.refreshDetail = "This identity cannot be looked up.";
        return RefreshRequest::Unsupported;
    }
    return RefreshRequest::Unsupported;
}

AccountManagerService::RefreshRequest AccountManagerService::Refresh(const std::string& primaryId) {
    RefreshRequest result = RefreshRequest::UnknownAccount;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        AccountView* account = FindLocked(primaryId);
        if (!account) return RefreshRequest::UnknownAccount;
        result = RefreshLocked(*account, NowUnix(), true);
    }
    Publish();
    return result;
}

size_t AccountManagerService::RefreshAll() {
    size_t queued = 0;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        const int64_t now = NowUnix();
        for (auto& account : m_accounts) {
            if (RefreshLocked(account, now, true) == RefreshRequest::Queued) ++queued;
        }
    }
    Publish();
    return queued;
}

size_t AccountManagerService::RefreshStale() {
    size_t queued = 0;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (!m_loaded) return 0;
        const int64_t now = NowUnix();
        for (auto& account : m_accounts) {
            const auto& record = account.record;
            const bool stale = record.lastSuccessfulRefreshAtUnix <= 0 ||
                               now - record.lastSuccessfulRefreshAtUnix >= kStaleAfterSeconds;
            const bool retryDue = record.lastRefreshAttemptAtUnix <= 0 ||
                                  now - record.lastRefreshAttemptAtUnix >= kAutoRefreshRetrySeconds;
            if (!stale || !retryDue) continue;
            if (RefreshLocked(account, now, false) == RefreshRequest::Queued) ++queued;
        }
    }
    Publish();
    return queued;
}

void AccountManagerService::QueueStartupRefresh() {
    m_worker->Enqueue([this]() { RefreshStale(); }, true);
}

std::vector<AccountManagerService::ImportCandidate> AccountManagerService::ImportCandidates() const {
    const ConfigData config = Config::Read();
    std::vector<std::string> ids = config.known_primary_ids;
    ids.push_back(config.last_primary_id);

    std::vector<ImportCandidate> candidates;
    std::set<std::string> seen;
    std::lock_guard<std::mutex> lock(m_mutex);
    for (const auto& id : ids) {
        const auto identity = TrackedAccounts::FromPrimaryId(id);
        if (!identity || !seen.insert(identity->primaryId).second) continue;
        const bool tracked = std::any_of(m_accounts.begin(), m_accounts.end(), [&](const AccountView& view) {
            return view.record.primaryId == identity->primaryId;
        });
        if (tracked) continue;
        ImportCandidate candidate{*identity, {}};
        if (const auto name = m_resolvedNames.find(identity->primaryId); name != m_resolvedNames.end()) {
            candidate.lastKnownName = name->second;
        }
        candidates.push_back(std::move(candidate));
    }
    return candidates;
}

size_t AccountManagerService::ImportKnown() {
    const auto candidates = ImportCandidates();
    size_t imported = 0;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (!m_loaded) return 0;
        const int64_t now = NowUnix();
        std::vector<AccountRecord> records;
        for (const auto& candidate : candidates) {
            if (FindLocked(candidate.identity.primaryId)) continue;
            AccountRecord record = TrackedAccounts::MakeRecord(candidate.identity, {}, candidate.lastKnownName, DiscoverySource::Import);
            record.createdAtUnix = now;
            record.sortOrder = m_nextSortOrder++;
            AccountView view;
            view.record = record;
            m_accounts.push_back(std::move(view));
            records.push_back(std::move(record));
            ++imported;
        }
        if (!records.empty()) {
            PostDb([records](DatabaseManager& db) { (void)db.ImportTrackedAccounts(records); });
            std::vector<std::string> ids;
            ids.reserve(records.size());
            for (const auto& record : records)
                ids.push_back(record.primaryId);
            PostResolveNames(std::move(ids), true);
        }
    }
    if (imported > 0) Publish();
    return imported;
}

void AccountManagerService::ObserveLocalAccount(const std::string& primaryId, const std::string& displayName) {
    if (!TrackedAccounts::FromPrimaryId(primaryId)) return;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (!m_loaded) {
            m_pendingObservations.emplace_back(primaryId, displayName);
            return;
        }
        ObserveLocked(primaryId, displayName, NowUnix());
    }
    Publish();
}

void AccountManagerService::ObserveLocked(const std::string& primaryId, const std::string& displayName, int64_t now) {
    const auto identity = TrackedAccounts::FromPrimaryId(primaryId);
    if (!identity) return;
    const std::string name = TrackedAccounts::NormalizeLabel(displayName, TrackedAccounts::kMaxDisplayNameLength);

    AccountView* account = FindLocked(identity->primaryId);
    if (!account) {
        RegisterLocked(*identity, {}, name, DiscoverySource::Auto, now);
        m_seenThisRun.insert(identity->primaryId);
        std::cout << "[Accounts] Registered local account "
                  << PrivacyLog::Sensitive(identity->primaryId, "player ID") << ".\n";
        return;
    }

    const bool nameChanged = !name.empty() && name != account->record.lastKnownName;
    const bool firstSighting = m_seenThisRun.insert(identity->primaryId).second;
    if (!nameChanged && !firstSighting) return;
    if (nameChanged) account->record.lastKnownName = name;
    account->record.lastSeenAtUnix = now;
    PostDb([id = identity->primaryId, storedName = nameChanged ? name : std::string(), now](DatabaseManager& db) {
        (void)db.UpdateTrackedAccountLastSeen(id, storedName, now);
    });
}

void AccountManagerService::PostResolveNames(std::vector<std::string> primaryIds, bool refreshAfter) {
    m_worker->Enqueue([this, ids = std::move(primaryIds), refreshAfter]() { ResolveNamesOnWorker(ids, refreshAfter); }, true);
}

void AccountManagerService::ResolveNamesOnWorker(const std::vector<std::string>& primaryIds, bool refreshAfter) {
    std::vector<std::pair<std::string, std::string>> found;
    if (m_db) {
        for (const auto& id : primaryIds) {
            const auto name = m_db->FindLatestPlayerName(id);
            if (!name) continue;
            std::string normalized = TrackedAccounts::NormalizeLabel(*name, TrackedAccounts::kMaxDisplayNameLength);
            if (!normalized.empty()) found.emplace_back(id, std::move(normalized));
        }
    }

    std::vector<std::pair<std::string, std::string>> persist;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        for (const auto& [id, name] : found) {
            m_resolvedNames[id] = name;
            AccountView* account = FindLocked(id);
            if (!account || !account->record.lastKnownName.empty()) continue;
            account->record.lastKnownName = name;
            persist.emplace_back(id, name);
        }
        if (refreshAfter) {
            const int64_t now = NowUnix();
            for (const auto& id : primaryIds) {
                if (AccountView* account = FindLocked(id)) RefreshLocked(*account, now, false);
            }
        }
    }
    for (const auto& [id, name] : persist)
        (void)m_db->UpdateTrackedAccountLastKnownName(id, name);
    if (!found.empty() || refreshAfter) Publish();
}

void AccountManagerService::ApplyFetchEvent(const TrackedAccountFetchEvent& event) {
    using Status = TrackedAccountFetchStatus;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (!m_fetcher || !m_fetcher->Queue().IsTrackedCurrent(event.primaryId, event.trackedGeneration)) return;
        AccountView* account = FindLocked(event.primaryId);
        if (!account) return;
        const int64_t now = NowUnix();
        const bool retryNotice = event.retryAt != std::chrono::system_clock::time_point{};

        switch (event.status) {
        case Status::Fetching:
            account->refreshState = RefreshState::Fetching;
            account->refreshDetail.clear();
            account->retryAtUnix = 0;
            account->record.lastRefreshAttemptAtUnix = now;
            PostDb([id = event.primaryId, now](DatabaseManager& db) { (void)db.UpdateTrackedAccountRefreshAttempt(id, now); });
            break;
        case Status::Retrying:
        case Status::RateLimited:
            account->refreshState = event.status == Status::RateLimited ? RefreshState::RateLimited : RefreshState::Queued;
            account->refreshDetail = event.detail;
            account->retryAtUnix = retryNotice ? ToUnix(event.retryAt) : 0;
            if (!retryNotice) m_pending.erase(event.primaryId);
            break;
        case Status::Success: {
            std::vector<PlaylistRank> ranks;
            const std::string source = TrackedAccounts::RankSourceLabel(event.profile.rankVerificationSource);
            for (const auto& [key, mmr] : event.profile.playlistMMRs) {
                if (mmr <= 0 || !TrackedAccounts::IsSupportedPlaylistKey(key)) continue;
                PlaylistRank rank;
                rank.playlistKey = key;
                rank.mmr = mmr;
                if (const auto tier = event.profile.playlistTiers.find(key); tier != event.profile.playlistTiers.end()) {
                    rank.rankTier = tier->second;
                }
                if (const auto matches = event.profile.playlistMatches.find(key);
                    matches != event.profile.playlistMatches.end() && matches->second >= 0) {
                    rank.matchesPlayed = matches->second;
                }
                rank.source = source;
                rank.fetchedAtUnix = event.profile.observedAtUnixMs > 0 ? event.profile.observedAtUnixMs / 1000 : now;
                ranks.push_back(std::move(rank));
            }
            for (const auto& rank : ranks)
                account->record.ranks[rank.playlistKey] = rank;
            if (account->record.lastKnownName.empty()) {
                const std::string name = TrackedAccounts::NormalizeLabel(event.profile.displayName, TrackedAccounts::kMaxDisplayNameLength);
                if (!name.empty()) {
                    account->record.lastKnownName = name;
                    PostDb([id = event.primaryId, name](DatabaseManager& db) { (void)db.UpdateTrackedAccountLastKnownName(id, name); });
                }
            }
            account->record.lastSuccessfulRefreshAtUnix = now;
            account->record.lastRefreshAttemptAtUnix = now;
            account->refreshState = RefreshState::Idle;
            account->refreshDetail.clear();
            account->retryAtUnix = 0;
            m_pending.erase(event.primaryId);
            if (account->record.lastSeenAtUnix > 0) {
                PostDb([id = event.primaryId, observations = event.profile.playlistMatches, now](DatabaseManager& db) {
                    for (const auto& [key, matches] : observations) {
                        if (matches >= 0 && key != "casual" && key != "t" &&
                            TrackedAccounts::IsSupportedPlaylistKey(key)) {
                            (void)db.ObserveRankedSeason(id, key, matches, now);
                        }
                    }
                });
            }
            if (event.profile.seasonRewards) {
                PostDb([this, id = event.primaryId, rewards = *event.profile.seasonRewards, now](DatabaseManager& db) {
                    const auto season = SeasonCalendar(db.GetSeasons()).Current(now);
                    if (!season || !db.SaveTrackedAccountRewards(id, season->season.season, rewards.level, rewards.wins, now)) return;
                    {
                        std::lock_guard<std::mutex> lock(m_mutex);
                        if (auto* account = FindLocked(id)) {
                            account->record.seasonRewards = TrackedAccounts::SeasonReward{
                                season->season.season, rewards.level, rewards.wins, now};
                        }
                    }
                    Publish();
                });
            }
            PostDb([this, id = event.primaryId, ranks = std::move(ranks), now](DatabaseManager& db) {
                if (db.SaveTrackedAccountRanks(id, ranks, now)) {
                    {
                        std::lock_guard<std::mutex> lock(m_mutex);
                        m_historyDirty = true;
                    }
                    Publish();
                }
            });
            break;
        }
        case Status::NotFound:
        case Status::NoRankedData:
        case Status::AuthRequired:
        case Status::ProviderUnavailable:
        case Status::Unsupported:
        case Status::Failed:
            account->refreshState = event.status == Status::NotFound              ? RefreshState::NotFound
                                    : event.status == Status::NoRankedData        ? RefreshState::NoRankedData
                                    : event.status == Status::AuthRequired        ? RefreshState::AuthRequired
                                    : event.status == Status::ProviderUnavailable ? RefreshState::ProviderUnavailable
                                    : event.status == Status::Unsupported         ? RefreshState::Unsupported
                                                                                  : RefreshState::Failed;
            account->refreshDetail = event.detail;
            account->retryAtUnix = 0;
            account->record.lastRefreshAttemptAtUnix = now;
            m_pending.erase(event.primaryId);
            PostDb([id = event.primaryId, now](DatabaseManager& db) { (void)db.UpdateTrackedAccountRefreshAttempt(id, now); });
            break;
        }
    }
    Publish();
}
