#pragma once

#include "core/accounts/PlayerNotes.hpp"
#include "core/accounts/PlayerScout.hpp"
#include "core/game/Insights.hpp"
#include "core/state/SessionTypes.hpp"
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace stores {

    struct HistorySnapshot : AccountMmrHistory {
        std::string mmrOwnerPrimaryId;
        std::map<std::string, AccountMmrHistory> inactiveMmrHistories;
        bool showLifetimeGraph = false;
        std::string graphAccount;
        std::vector<SessionMatchSummary> pendingRecentMatches;
        uint64_t version = 0;

        const AccountMmrHistory* FindAccountHistory(const std::string& primaryId) const;
    };

    struct PlayerNotesSnapshot {
        bool loaded = false;
        bool loadFailed = false;
        std::unordered_map<std::string, PlayerNotes::Note> byKey;
        std::unordered_map<std::string, std::vector<std::string>> tagsByKey;
        uint64_t completedRequestId = 0;
        bool lastRequestOk = true;
        std::string lastRequestError;
        uint64_t completedTagRequestId = 0;
        bool lastTagRequestOk = true;
        std::string lastTagRequestError;
        uint64_t version = 0;
    };

    struct PlayerScoutSnapshot {
        uint64_t requestId = 0;
        std::string playerId;
        bool loaded = false;
        bool success = false;
        PlayerScoutProfile profile;
        uint64_t version = 0;
    };

} // namespace stores
