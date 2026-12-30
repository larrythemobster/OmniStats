#pragma once

#include "core/accounts/TrackedAccounts.hpp"
#include "core/state/MatchSaveSnapshot.hpp"
#include "database/sqlite/Connection.hpp"
#include <string>
#include <vector>

namespace database::repository {

    bool HasRankHistoryEstimates(sqlite::Connection& db, const std::string& canonicalId);

    // Proposes both sides of each recovered boundary. Only ApplyRatingSpan commits them.
    std::vector<MatchRatingWrite> RecoverRankHistory(sqlite::Connection& db, const std::string& canonicalId,
                                                     const TrackedAccounts::RankHistoryByPlaylist& history);

} // namespace database::repository
