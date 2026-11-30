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

    void HistoryStore::SetPlaylistInitialMmr(const std::string& playlist, int mmr) {
        Mutate([&](HistoryData& data) { data.playlistInitialMmr[playlist] = mmr; });
    }

    void HistoryStore::UpdatePlaylistMmrPoint(const std::string& playlist, size_t index, int mmr, bool estimated) {
        Mutate([&](HistoryData& data) {
            auto& points = data.playlistMatchPoints[playlist];
            if (index < points.size()) {
                points[index].mmr = mmr;
                points[index].valueEstimated = estimated;
            }
            auto& proj = data.playlistHistoryY[playlist];
            if (index < proj.size()) {
                proj[index] = static_cast<float>(mmr);
            }
        });
    }

    void HistoryStore::AppendPlaylistMmrPoint(const std::string& playlist, const SessionMmrPoint& point, float mmr) {
        Mutate([&](HistoryData& data) {
            data.playlistMatchPoints[playlist].push_back(point);
            data.playlistHistoryY[playlist].push_back(mmr);
        });
    }

} // namespace stores
