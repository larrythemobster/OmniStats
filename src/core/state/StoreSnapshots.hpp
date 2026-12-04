#pragma once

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

} // namespace stores
