#pragma once

#include "LiveMatchStoreTestAccess.hpp"
#include "core/state/SessionState.hpp"

template <class F>
void SeedSessionMmr(SessionState& state, F&& fn) {
    LiveMatchStoreTestAccess::Update(*state.liveMatch, [&](MatchState& match) {
        std::forward<F>(fn)(match.mmrHistory);
        match.PublishMmrHistory();
    });
}
