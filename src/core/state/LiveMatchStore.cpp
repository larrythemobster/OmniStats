#include "core/state/LiveMatchStore.hpp"

#include <utility>

#include "core/config/Config.hpp"

SessionBackfillContext CaptureSessionBackfill(const LiveMatchSnapshot* live) {
    SessionBackfillContext context;
    context.preferredAccount = live && !live->myPrimaryId.empty() ? live->myPrimaryId : Config::Read().last_primary_id;
    if (live && live->sessionTotals.wins + live->sessionTotals.losses > 0) {
        context.activeMatchGuids = live->sessionMatchGuids;
    }
    if (live && live->inactiveSessionMatchGuids) {
        const auto& guids = *live->inactiveSessionMatchGuids;
        context.activeMatchGuids.insert(context.activeMatchGuids.end(), guids.begin(), guids.end());
    }
    return context;
}

LiveMatchStore::LiveMatchStore()
    : m_state() {
    m_snapshot.store(std::make_shared<LiveMatchSnapshot>(m_state), std::memory_order_relaxed);
}

LiveMatchStore::LiveMatchStore(MatchState initialState)
    : m_state(std::move(initialState)) {
    m_state.ProjectSessionGraph();
    m_snapshot.store(std::make_shared<LiveMatchSnapshot>(m_state), std::memory_order_relaxed);
}

std::shared_ptr<const LiveMatchSnapshot> LiveMatchStore::GetSnapshot() const {
    return m_snapshot.load(std::memory_order_acquire);
}

void LiveMatchStore::PublishSnapshot(bool rosterMetadataChanged) {
    m_state.version++;
    if (rosterMetadataChanged) ++m_state.rosterMetadataVersion;
    m_state.ProjectSessionGraph();
    m_snapshot.store(std::make_shared<LiveMatchSnapshot>(m_state), std::memory_order_release);
}
