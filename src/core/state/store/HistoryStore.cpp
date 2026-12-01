#include "HistoryStore.hpp"
#include <algorithm>
#include <cmath>

std::map<std::string, int> AccountMmrHistory::CalculateSessionChanges() const {
    std::map<std::string, int> changes;
    for (const auto& [playlist, history] : playlists) {
        if (!history.samples.empty() && history.initialMmr && *history.initialMmr > 0) {
            changes[playlist] = static_cast<int>(std::lround(history.samples.back())) - *history.initialMmr;
        }
    }
    return changes;
}

const PlaylistMmrHistory* AccountMmrHistory::FindPlaylist(const std::string& playlist) const {
    const auto it = playlists.find(playlist);
    return it == playlists.end() ? nullptr : &it->second;
}

std::map<std::string, int> AccountMmrHistory::PlaylistBaselines() const {
    std::map<std::string, int> result;
    for (const auto& [playlist, history] : playlists) {
        if (history.initialMmr) result.emplace(playlist, *history.initialMmr);
    }
    return result;
}

bool PlaylistMmrHistory::RecordMatchPoint(SessionMmrPoint point, int sessionStartMmr) {
    auto existing = std::find_if(matches.begin(), matches.end(), [&](const auto& saved) {
        return saved.matchGuid == point.matchGuid;
    });
    if (existing == matches.end()) {
        point.historyIndex = samples.size();
        samples.push_back(static_cast<float>(point.mmr));
        matches.push_back(std::move(point));
        existing = std::prev(matches.end());
    } else {
        if (!point.trackerCovered) return false;
        point.historyIndex = existing->historyIndex;
        *existing = std::move(point);
        if (existing->historyIndex < samples.size()) {
            samples[existing->historyIndex] = static_cast<float>(existing->mmr);
        }
    }
    if (existing->historyIndex == 0 && sessionStartMmr > 0 && !initialMmr) {
        initialMmr = sessionStartMmr;
    }
    return true;
}

namespace stores {

    const AccountMmrHistory* HistorySnapshot::FindAccountHistory(const std::string& primaryId) const {
        if (mmrOwnerPrimaryId.empty() || mmrOwnerPrimaryId == primaryId) return this;
        const auto it = inactiveMmrHistories.find(primaryId);
        return it == inactiveMmrHistories.end() ? nullptr : &it->second;
    }

    HistoryStore::HistoryStore() {
        m_data.version = 1;
        m_snapshot.store(std::make_shared<const HistorySnapshot>(m_data), std::memory_order_release);
    }

    std::shared_ptr<const HistorySnapshot> HistoryStore::GetSnapshot() const {
        return m_snapshot.load(std::memory_order_acquire);
    }

    void HistoryData::SelectMmrOwner(const std::string& primaryId) {
        if (mmrOwnerPrimaryId == primaryId) return;

        auto& active = static_cast<AccountMmrHistory&>(*this);
        if (!mmrOwnerPrimaryId.empty()) {
            inactiveMmrHistories[mmrOwnerPrimaryId] = std::move(active);
        }
        mmrOwnerPrimaryId = primaryId;
        const auto previous = inactiveMmrHistories.find(primaryId);
        if (previous != inactiveMmrHistories.end()) {
            active = std::move(previous->second);
            inactiveMmrHistories.erase(previous);
        } else {
            active = {};
        }
    }

    void HistoryData::ResetSessionMmr() {
        static_cast<AccountMmrHistory&>(*this) = {};
        inactiveMmrHistories.clear();
    }

    void HistoryStore::SelectMmrOwner(const std::string& primaryId) {
        Mutate([&](HistoryData& data) { data.SelectMmrOwner(primaryId); });
    }

    void HistoryStore::ResetSessionMmr() {
        Mutate([](HistoryData& data) { data.ResetSessionMmr(); });
    }

    void HistoryData::InvalidateLifetimeMmr() {
        ++lifetimeRequestId;
        lifetimeAccount.clear();
        lifetimePlaylist.clear();
        lifetimeMmr = std::make_shared<const LifetimeMmrSeries>();
    }

    void HistoryStore::PublishCurrentLocked() {
        ++m_data.version;
        m_snapshot.store(std::make_shared<const HistorySnapshot>(m_data), std::memory_order_release);
    }

    uint64_t HistoryStore::RequestLifetimeMmrLocked(const std::string& account, const std::string& playlist) {
        if (m_data.lifetimeAccount != account || m_data.lifetimePlaylist != playlist) {
            m_data.InvalidateLifetimeMmr();
            m_data.lifetimeAccount = account;
            m_data.lifetimePlaylist = playlist;
            PublishCurrentLocked();
        }
        return m_data.lifetimeRequestId;
    }

    uint64_t HistoryStore::RequestLifetimeMmr(const std::string& account, const std::string& playlist) {
        std::lock_guard lock(m_mutex);
        return RequestLifetimeMmrLocked(account, playlist);
    }

    std::optional<uint64_t> HistoryStore::LifetimeMmrRefreshRequest(const std::string& account, const std::string& playlist) {
        std::lock_guard lock(m_mutex);
        if (!m_data.graphAccount.empty() && m_data.graphAccount != account) return std::nullopt;
        if (!m_data.lifetimeAccount.empty() &&
            (m_data.lifetimeAccount != account || m_data.lifetimePlaylist != playlist)) return std::nullopt;
        return RequestLifetimeMmrLocked(account, playlist);
    }

    void HistoryStore::PublishLifetimeMmr(uint64_t requestId, std::vector<int64_t> x, std::vector<float> y, std::vector<bool> estimated) {
        std::lock_guard lock(m_mutex);
        if (requestId != m_data.lifetimeRequestId) return;
        m_data.lifetimeMmr = std::make_shared<const LifetimeMmrSeries>(LifetimeMmrSeries{std::move(x), std::move(y), std::move(estimated)});
        PublishCurrentLocked();
    }

    void HistoryData::InvalidateRecentMatches(bool loaded) {
        ++recentRequestId;
        recentSelectionSet = false;
        recentAccount.clear();
        recentLimit = 0;
        recentSavedMatches.clear();
        recentSavedMatchesLoaded = loaded;
    }

    uint64_t HistoryStore::RequestRecentMatchesLocked(const std::string& account, int limit) {
        if (!m_data.recentSelectionSet || m_data.recentAccount != account || m_data.recentLimit != limit) {
            m_data.InvalidateRecentMatches();
            m_data.recentSelectionSet = true;
            m_data.recentAccount = account;
            m_data.recentLimit = limit;
            PublishCurrentLocked();
        }
        return m_data.recentRequestId;
    }

    uint64_t HistoryStore::RequestRecentMatches(const std::string& account, int limit) {
        std::lock_guard lock(m_mutex);
        return RequestRecentMatchesLocked(account, limit);
    }

    std::optional<uint64_t> HistoryStore::RecentMatchesRefreshRequest(const std::string& account, int limit, bool activeAccount) {
        std::lock_guard lock(m_mutex);
        if (m_data.recentSelectionSet) {
            if (m_data.recentAccount == account && m_data.recentLimit != limit) return std::nullopt;
            if (m_data.recentAccount != account && !activeAccount) return std::nullopt;
        }
        return RequestRecentMatchesLocked(account, limit);
    }

    void HistoryStore::PublishRecentMatches(uint64_t requestId, std::vector<SessionMatchSummary> matches) {
        std::lock_guard lock(m_mutex);
        if (requestId != m_data.recentRequestId) return;
        auto& pending = m_data.pendingRecentMatches;
        std::erase_if(pending, [&](const SessionMatchSummary& placeholder) {
            return (placeholder.account.empty() || placeholder.account == m_data.recentAccount) &&
                   !placeholder.matchGuid.empty() &&
                   std::any_of(matches.begin(), matches.end(), [&](const auto& saved) {
                       return saved.matchGuid == placeholder.matchGuid;
                   });
        });
        m_data.recentSavedMatches = std::move(matches);
        m_data.recentSavedMatchesLoaded = true;
        PublishCurrentLocked();
    }

    void HistoryStore::AddPendingRecentMatch(SessionMatchSummary match) {
        Mutate([&](HistoryData& data) {
            auto& pending = data.pendingRecentMatches;
            if (std::any_of(pending.begin(), pending.end(), [&](const auto& saved) {
                    return saved.matchGuid == match.matchGuid;
                })) return;
            pending.insert(pending.begin(), std::move(match));
            if (pending.size() > static_cast<size_t>(kPreviousGamesMaxLimit)) {
                pending.resize(kPreviousGamesMaxLimit);
            }
        });
    }

    void HistoryStore::SetGraphAccount(const std::string& primaryId, bool showLifetime) {
        Mutate([&](HistoryData& data) {
            if (data.graphAccount != primaryId) {
                data.graphAccount = primaryId;
                data.InvalidateLifetimeMmr();
            }
            if (showLifetime) data.showLifetimeGraph = true;
        });
    }

    void HistoryStore::SetShowLifetimeGraph(bool show) {
        Mutate([&](HistoryData& data) { data.showLifetimeGraph = show; });
    }

} // namespace stores
