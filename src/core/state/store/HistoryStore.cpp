#include "HistoryStore.hpp"
#include <algorithm>
#include <cmath>

std::map<std::string, int> AccountMmrHistory::CalculateSessionChanges() const {
    std::map<std::string, int> changes;
    for (const auto& [playlist, projection] : playlistHistoryY) {
        const auto initial = playlistInitialMmr.find(playlist);
        if (!projection.empty() && initial != playlistInitialMmr.end() && initial->second > 0) {
            changes[playlist] = static_cast<int>(std::lround(projection.back())) - initial->second;
        }
    }
    return changes;
}

bool AccountMmrHistory::RecordMatchPoint(const std::string& playlist, SessionMmrPoint point, int sessionStartMmr) {
    auto& points = playlistMatchPoints[playlist];
    auto& samples = playlistHistoryY[playlist];
    auto existing = std::find_if(points.begin(), points.end(), [&](const auto& saved) {
        return saved.matchGuid == point.matchGuid;
    });
    if (existing == points.end()) {
        point.historyIndex = samples.size();
        samples.push_back(static_cast<float>(point.mmr));
        points.push_back(std::move(point));
        existing = std::prev(points.end());
    } else {
        if (!point.trackerCovered) return false;
        point.historyIndex = existing->historyIndex;
        *existing = std::move(point);
        if (existing->historyIndex < samples.size()) {
            samples[existing->historyIndex] = static_cast<float>(existing->mmr);
        }
    }
    if (existing->historyIndex == 0 && sessionStartMmr > 0) {
        playlistInitialMmr.try_emplace(playlist, sessionStartMmr);
    }
    return true;
}

namespace stores {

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

    void HistoryStore::SetLifetimeMmr(std::vector<int64_t> x, std::vector<float> y) {
        Mutate([&](HistoryData& data) {
            data.lifetimeMmrX = std::move(x);
            data.lifetimeMmrY = std::move(y);
        });
    }

    void HistoryStore::SetRecentSavedMatches(std::vector<SessionMatchSummary> matches) {
        Mutate([&](HistoryData& data) {
            auto& pendingMatches = data.pendingRecentMatches;
            pendingMatches.erase(
                std::remove_if(pendingMatches.begin(), pendingMatches.end(),
                               [&](const SessionMatchSummary& pending) {
                                   return !pending.matchGuid.empty() &&
                                          std::any_of(matches.begin(), matches.end(),
                                                      [&](const SessionMatchSummary& saved) {
                                                          return saved.matchGuid == pending.matchGuid;
                                                      });
                               }),
                pendingMatches.end());
            data.recentSavedMatches = std::move(matches);
            data.recentSavedMatchesLoaded = true;
        });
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

    void HistoryStore::SetShowLifetimeGraph(bool show) {
        Mutate([&](HistoryData& data) { data.showLifetimeGraph = show; });
    }

} // namespace stores
