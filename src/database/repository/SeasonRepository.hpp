#pragma once

#include "core/game/SeasonWrapped.hpp"
#include "database/DatabaseTypes.hpp"
#include "database/sqlite/Connection.hpp"
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace database::repository {

    class SeasonRepository {
      public:
        static bool UpsertSeasons(sqlite::Connection& db, const std::vector<SeasonRecord>& seasons);
        static std::vector<SeasonRecord> GetSeasons(sqlite::Connection& db);
        enum class ObserveOutcome { Failed,
                                    CalendarUnchanged,
                                    SeasonInserted };
        static ObserveOutcome ObserveRankedSeason(sqlite::Connection& db, const std::string& primaryId,
                                                  const std::string& playlistKey, int matchesPlayed, int64_t observedAt);
        static bool SaveTrackedAccountRewards(sqlite::Connection& db, const std::string& primaryId, int season, int level, int wins, int64_t observedAt);
        static std::optional<TrackedAccountReward> GetTrackedAccountRewards(sqlite::Connection& db, const std::string& primaryId, int season);
        static std::vector<SeasonSummary> GetSeasonSummaries(sqlite::Connection& db, const std::string& primaryId);
        static std::optional<OmniStats::SeasonWrapped::Payload> GetWrappedPayload(sqlite::Connection& db, const std::string& primaryId, const SeasonSummary& summary);
    };

} // namespace database::repository
