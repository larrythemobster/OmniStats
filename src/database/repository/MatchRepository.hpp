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
        struct WriteStatus {
            bool journaled = false;
            bool firstResult = false;
            int64_t confirmedMatchId = 0;
            bool retry = false;

            void BeforeCommit(sqlite::Connection& db, int64_t matchId);
        };

        [[nodiscard]] static SaveOutcome SaveMatch(sqlite::Connection& db, const MatchSaveSnapshot& snapshot,
                                                   WriteStatus* status = nullptr);
        // Also corrects the session the match belonged to.
        [[nodiscard]] static bool DeleteMatch(sqlite::Connection& db, int64_t matchId);
        // Settles a pending match with the user's answer and counts it in its session.
        [[nodiscard]] static bool SetPendingResult(sqlite::Connection& db, int64_t matchId, const std::string& account, bool won,
                                                   WriteStatus* status = nullptr);
        static bool ApplyRatingSpan(sqlite::Connection& db, std::span<const MatchRatingWrite> span, WriteStatus* status = nullptr);
        static std::vector<RestorableRatingMatch> LoadOpenRatingWork(sqlite::Connection& db);

      private:
        static SaveOutcome ResolvePendingMatch(sqlite::Connection& db, int64_t matchId, const MatchSaveSnapshot& snapshot,
                                               WriteStatus* status);
        static bool UpsertMatchStats(sqlite::Connection& db, int64_t matchId, const MatchSaveSnapshot& snapshot);
        static bool InsertMatchEvents(sqlite::Connection& db, int64_t matchId, const MatchSaveSnapshot& snapshot);
        static bool UpsertMatchAnalytics(sqlite::Connection& db, int64_t matchId, const MatchSaveSnapshot& snapshot);
    };

} // namespace database::repository
