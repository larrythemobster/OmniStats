#include "core/state/SessionMmrHistory.hpp"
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

const AccountMmrHistory* SessionMmrHistory::FindAccountHistory(const std::string& primaryId) const {
    if (mmrOwnerPrimaryId.empty() || mmrOwnerPrimaryId == primaryId) return this;
    const auto it = inactiveMmrHistories.find(primaryId);
    return it == inactiveMmrHistories.end() ? nullptr : &it->second;
}

std::shared_ptr<const SessionMmrHistory> EmptySessionMmrHistory() {
    static const auto empty = std::make_shared<const SessionMmrHistory>();
    return empty;
}
void SessionMmrHistory::SelectMmrOwner(const std::string& primaryId) {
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

void SessionMmrHistory::ResetSessionMmr() {
    static_cast<AccountMmrHistory&>(*this) = {};
    inactiveMmrHistories.clear();
}
