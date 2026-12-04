#include "core/state/LiveMatchStore.hpp"
#include "core/state/SessionState.hpp"
#include <cmath>
#include <algorithm>

SessionState::SessionState()
    : liveMatch(std::make_shared<LiveMatchStore>()) {}

SessionState::~SessionState() = default;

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
