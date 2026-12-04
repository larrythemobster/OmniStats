#include "core/state/LiveMatchStore.hpp"

#include <algorithm>
#include <utility>

#include "core/config/Config.hpp"
#include "core/reducer/TelemetryReducer.hpp"
#include "core/state/SessionState.hpp"

SessionBackfillContext CaptureSessionBackfill(const LiveMatchSnapshot* live) {
    SessionBackfillContext context;
    context.preferredAccount = live && !live->myPrimaryId.empty() ? live->myPrimaryId : Config::Read().last_primary_id;
    if (live && live->sessionTotals.wins + live->sessionTotals.losses > 0) {
        context.activeMatchGuids = live->sessionMatchGuids;
    }
    return context;
}

LiveMatchStore::LiveMatchStore()
    : m_state() {
    m_snapshot.store(std::make_shared<LiveMatchSnapshot>(m_state), std::memory_order_relaxed);
}

LiveMatchStore::LiveMatchStore(MatchState initialState)
    : m_state(std::move(initialState)) {
    m_snapshot.store(std::make_shared<LiveMatchSnapshot>(m_state), std::memory_order_relaxed);
}

std::shared_ptr<const LiveMatchSnapshot> LiveMatchStore::GetSnapshot() const {
    return m_snapshot.load(std::memory_order_acquire);
}

void LiveMatchStore::PublishSnapshot(bool rosterMetadataChanged) {
    m_state.version++;
    if (rosterMetadataChanged) ++m_state.rosterMetadataVersion;
    m_snapshot.store(std::make_shared<LiveMatchSnapshot>(m_state), std::memory_order_release);
}

SideEffects LiveMatchStore::ApplyEvent(const TelemetryEvents::TelemetryEvent& event, const ReducerContext& context) {
    auto result = TelemetryReducer::ReduceInPlace(m_state, event, context);
    if (result.snapshotChanged) PublishSnapshot(result.rosterMetadataChanged);
    return std::move(result.effects);
}

void LiveMatchStore::SetLocalPrimaryId(const std::string& primaryId) {
    Update([&](MatchState& state) {
        state.myPrimaryId = primaryId;
        state.myTeam = -1;
        if (!primaryId.empty()) {
            auto it = state.roster.find(primaryId);
            if (it != state.roster.end()) {
                state.myTeam = it->second.team;
            }
        }
    });
}
