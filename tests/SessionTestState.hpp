#pragma once

#include "core/state/LiveMatchStore.hpp"
#include "core/state/SessionState.hpp"

template <class F>
void SeedSessionMmr(SessionState& state, F&& fn) {
    state.liveMatch->Update([&](MatchState& match) {
        std::forward<F>(fn)(match.mmrHistory);
        match.PublishMmrHistory();
    });
}
