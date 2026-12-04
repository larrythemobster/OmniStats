#include "core/state/LiveMatchStore.hpp"
#include "core/state/SessionState.hpp"
#include "core/session/SessionCore.hpp"

namespace {
    MatchState InitialMatch(std::string primaryId) {
        MatchState match;
        match.myPrimaryId = std::move(primaryId);
        return match;
    }
}

SessionState::SessionState(std::string initialPrimaryId)
    : liveMatch(std::make_shared<LiveMatchStore>(InitialMatch(std::move(initialPrimaryId)))),
      mailbox(std::make_shared<SessionMailbox>()) {}

SessionState::~SessionState() = default;
