#pragma once

#include "core/state/MatchSaveSnapshot.hpp"
#include "database/sqlite/Connection.hpp"
#include <cstdint>
#include <string>

namespace database::repository {

    class MatchRepository {
      public:
        enum class SaveOutcome {
            Skipped,
            Inserted,
            Confirmed,
            Removed,
            Failed
        };
        [[nodiscard]] static SaveOutcome SaveMatch(sqlite::Connection& db, const MatchSaveSnapshot& snapshot, bool hasStatsTables);
        static bool UpdateMatchPlayerMmr(sqlite::Connection& db, const std::string& matchGuid, const std::string& primaryId, int mmr, bool estimated = false);

      private:
        static SaveOutcome ResolvePendingMatch(sqlite::Connection& db, int64_t matchId, const MatchSaveSnapshot& snapshot, bool hasStatsTables);
        static bool UpsertMatchStats(sqlite::Connection& db, int64_t matchId, const MatchSaveSnapshot& snapshot);
        static bool InsertMatchEvents(sqlite::Connection& db, int64_t matchId, const MatchSaveSnapshot& snapshot);
        static bool UpsertMatchAnalytics(sqlite::Connection& db, int64_t matchId, const MatchSaveSnapshot& snapshot);
    };

} // namespace database::repository
