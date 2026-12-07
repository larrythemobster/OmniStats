#pragma once

#include <string>
#include <utility>

#include "core/reducer/TelemetryReducer.hpp"
#include "core/state/LiveMatchStore.hpp"

struct LiveMatchStoreTestAccess {
    template <class F>
    static auto Update(LiveMatchStore& store, F&& fn) {
        return store.Update(std::forward<F>(fn));
    }

    static SideEffects ApplyEvent(LiveMatchStore& store, const TelemetryEvents::TelemetryEvent& event,
                                  const ReducerContext& context) {
        auto result = TelemetryReducer::ReduceInPlace(store.m_state, event, context);
        if (result.snapshotChanged) store.PublishSnapshot(result.rosterMetadataChanged);
        return std::move(result.effects);
    }

    static void SetLocalPrimaryId(LiveMatchStore& store, const std::string& primaryId) {
        store.Update([&](MatchState& state) {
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
};
