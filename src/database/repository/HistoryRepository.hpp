#pragma once

#include "core/state/SessionTypes.hpp"
#include "core/tournaments/TournamentSchedule.hpp"
#include "database/sqlite/Connection.hpp"
#include "database/DatabaseTypes.hpp"
#include "database/HistoryReadTypes.hpp"
#include "database/InsightsReadTypes.hpp"
#include "database/StatsReadTypes.hpp"
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace database::repository {

    struct MatchRatingAttribution;

    struct AnalyticsWindow {
        int64_t startUnix = 0;
        int64_t endExclusive = INT64_MAX;
        int playlistId = -1;
        bool includeHits = false;
    };

    class HistoryRepository {
      public:
        static int GetSchemaVersion(sqlite::Connection& db);
        static void ProjectLifetimeRating(LifetimeMmrRecord& record, const MatchRatingAttribution& rating);
        static LifetimeMmrSeries ProjectLifetimeHistory(std::vector<LifetimeMmrRecord> records, std::string_view playlist);
        static LifetimeMmrSeries GetLifetimeMmrHistory(sqlite::Connection& db, std::string_view primaryId, std::string_view playlist);
        static void ProjectRecentRating(SessionMatchSummary& match, const MatchRatingAttribution& rating);
        static std::vector<SessionMatchSummary> GetRecentMatchHistory(sqlite::Connection& db, std::string_view primaryId, int limit, bool confirmedOnly = false);
        static Tournaments::BracketResult GetTournamentBracketResult(sqlite::Connection& db, const std::string& primaryId,
                                                                     int64_t startUnix, int64_t secondChanceUnix, std::string_view observedMatchGuid);
        static std::optional<PersonRecord> GetPlayerEncounterRecord(sqlite::Connection& db, const std::string& account, const std::string& primaryId);
        static void GetPeopleRecords(sqlite::Connection& db, const std::string& primaryId, std::vector<PersonRecord>& outPeople);
        static void GetMatchOutcomes(sqlite::Connection& db, const std::string& primaryId, std::vector<MatchOutcome>& outMatches);
        static void GetMatchMmrContext(sqlite::Connection& db, const std::string& primaryId, std::vector<MatchMmrContext>& out,
                                       const AnalyticsWindow* window = nullptr);
        static AccountStats LoadAccountStats(sqlite::Connection& db, const std::string& primaryId);
        static void GetGamemodeStats(sqlite::Connection& db, const std::string& primaryId, const std::string& gamemode, int& wins, int& losses, int& gamesPlayed);
        static void GetStreakStats(sqlite::Connection& db, const std::string& primaryId, int& outCurWin, int& outCurLoss, int& outLongestWin, int& outLongestLoss);
        static std::vector<PlayerStatRow> GetPlayerStatSeries(sqlite::Connection& db, const std::string& primaryId, const std::string& playlistFilter = "", int limit = 100);
        static std::vector<AnalyticsMatchRow> GetAnalyticsMatches(sqlite::Connection& db, const std::string& primaryId, int limit = 100);
        static std::vector<AnalyticsMatchRow> GetAnalysisHistory(sqlite::Connection& db, const std::string& primaryId, const AnalyticsWindow& window);
        static DetailedStatsSummary GetDetailedStatsSummary(sqlite::Connection& db);
        static std::vector<MatchRow> GetRecapMatches(sqlite::Connection& db, const RecapMatchesKey& key);
        static void QueryMatches(sqlite::Connection& db, const MatchQuery& query, std::vector<MatchRow>& outRows, int& outTotalCount);
        static bool GetMatchDetail(sqlite::Connection& db, int64_t matchId, MatchDetail& outDetail, const std::string& accountPrimaryId);
        // Rating after a stuck match from an old build, when the surrounding ratings agree with `won`.
        static std::optional<int> EstimateStuckRating(sqlite::Connection& db, const std::string& account, int64_t matchId, bool won);
        static bool GetMatchDetailByGuid(sqlite::Connection& db, const std::string& matchGuid, MatchDetail& outDetail, const std::string& accountPrimaryId);
        static std::optional<std::vector<PersonRecord>> QueryEncounterRecords(sqlite::Connection& db, const std::string& account, const std::string& onlyPlayer = {}, int64_t excludeMatchId = 0);
    };

} // namespace database::repository
