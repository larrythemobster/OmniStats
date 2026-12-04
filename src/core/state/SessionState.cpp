#include "core/state/LiveMatchStore.hpp"
#include "core/state/SessionState.hpp"
#include <cmath>
#include <algorithm>

SessionState::SessionState()
    : liveMatch(std::make_shared<LiveMatchStore>()) {}

SessionState::~SessionState() = default;

void SessionState::clearActiveMatchOnDisconnect() {
    if (liveMatch) {
        liveMatch->ClearActiveMatchOnDisconnect();
    }
    ui.inGoalReplay.store(false, std::memory_order_relaxed);
    ui.firstCountdownOfMatchMs.store(0, std::memory_order_relaxed);
    ui.lastCountdownMs.store(0, std::memory_order_relaxed);
    ui.lastGoalMs.store(0, std::memory_order_relaxed);
    ui.lastMatchStartMs.store(0, std::memory_order_relaxed);
}

bool SessionState::startNewSessionLocked(int64_t endedAtUnix, stores::HistoryData& data) {
    const bool capture = liveMatch ? liveMatch->StartNewSession(endedAtUnix, data) : false;
    ui.graphOffset.store(0);
    return capture;
}

void SessionState::syncSessionMmrChangeLocked(stores::HistoryData& data) {
    if (!liveMatch) return;
    auto changes = data.CalculateSessionChanges();
    const float total = static_cast<float>(CalculateTrackedSessionMmrChange(changes));
    liveMatch->SyncSessionMmrChange(changes, total);
}

void SessionState::selectMmrOwnerLocked(const std::string& primaryId, stores::HistoryData& data) {
    if (!liveMatch) {
        data.SelectMmrOwner(primaryId);
        return;
    }
    liveMatch->Update([&](MatchState& match) {
        data.SelectMmrOwner(primaryId);
        match.myPrimaryId = primaryId;
        match.myTeam = -1;
        const auto it = match.roster.find(primaryId);
        if (!primaryId.empty() && it != match.roster.end()) match.myTeam = it->second.team;
        auto changes = data.CalculateSessionChanges();
        match.sessionTotals.mmrChangeByPlaylist = std::move(changes);
        match.sessionTotals.totalMmrChange =
            static_cast<float>(CalculateTrackedSessionMmrChange(match.sessionTotals.mmrChangeByPlaylist));
    });
}
