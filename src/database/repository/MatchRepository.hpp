#pragma once

#include "core/state/MatchSaveSnapshot.hpp"
#include "database/sqlite/Connection.hpp"
#include <cstdint>
#include <string>
#include <span>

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
        [[nodiscard]] static SaveOutcome SaveMatch(sqlite::Connection& db, const MatchSaveSnapshot& snapshot);
        // Also corrects the session the match belonged to.
        [[nodiscard]] static bool DeleteMatch(sqlite::Connection& db, int64_t matchId);
        // Settles a pending match with the user's answer and counts it in its session.
        [[nodiscard]] static bool SetPendingResult(sqlite::Connection& db, int64_t matchId, const std::string& account, bool won);
        static bool ApplyRatingSpan(sqlite::Connection& db, std::span<const MatchRatingWrite> span);
        static std::vector<RestorableRatingMatch> LoadOpenRatingWork(sqlite::Connection& db);

      private:
        static SaveOutcome ResolvePendingMatch(sqlite::Connection& db, int64_t matchId, const MatchSaveSnapshot& snapshot);
        static bool UpsertMatchStats(sqlite::Connection& db, int64_t matchId, const MatchSaveSnapshot& snapshot);
        static bool InsertMatchEvents(sqlite::Connection& db, int64_t matchId, const MatchSaveSnapshot& snapshot);
        static bool UpsertMatchAnalytics(sqlite::Connection& db, int64_t matchId, const MatchSaveSnapshot& snapshot);
    };

} // namespace database::repository
