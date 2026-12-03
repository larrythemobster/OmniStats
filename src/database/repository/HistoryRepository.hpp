#pragma once

#include "core/state/SessionTypes.hpp"
#include "core/tournaments/TournamentSchedule.hpp"
#include "database/sqlite/Connection.hpp"
#include "database/DatabaseTypes.hpp"
#include "database/StatsReadTypes.hpp"
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace database::repository {

    class HistoryRepository {
      public:
        static int GetSchemaVersion(sqlite::Connection& db);
        static void GetLifetimeMmrHistory(sqlite::Connection& db, const std::string& primaryId, const std::string& playlist, std::vector<int64_t>& outX, std::vector<float>& outY, std::vector<bool>* estimated = nullptr);
        static void GetRecentMatchHistory(sqlite::Connection& db, const std::string& primaryId, std::vector<SessionMatchSummary>& outMatches, int limit = kPreviousGamesDefaultLimit);
        static Tournaments::BracketResult GetTournamentBracketResult(sqlite::Connection& db, const std::string& primaryId,
                                                                     int64_t startUnix, int64_t secondChanceUnix, std::string_view observedMatchGuid);
        static std::optional<PersonRecord> GetPlayerEncounterRecord(sqlite::Connection& db, const std::string& account, const std::string& primaryId);
        static void GetPeopleRecords(sqlite::Connection& db, const std::string& primaryId, std::vector<PersonRecord>& outPeople);
        static void GetMatchOutcomes(sqlite::Connection& db, const std::string& primaryId, std::vector<MatchOutcome>& outMatches);
        static void GetMatchMmrContext(sqlite::Connection& db, const std::string& primaryId, std::vector<MatchMmrContext>& out);
        static AccountStats LoadAccountStats(sqlite::Connection& db, const std::string& primaryId);
        static void GetGamemodeStats(sqlite::Connection& db, const std::string& primaryId, const std::string& gamemode, int& wins, int& losses, int& gamesPlayed);
        static void GetStreakStats(sqlite::Connection& db, const std::string& primaryId, int& outCurWin, int& outCurLoss, int& outLongestWin, int& outLongestLoss);
        static std::vector<PlayerStatRow> GetPlayerStatSeries(sqlite::Connection& db, const std::string& primaryId, const std::string& playlistFilter = "", int limit = 100);
        static std::vector<AnalyticsMatchRow> GetAnalyticsMatches(sqlite::Connection& db, const std::string& primaryId, int limit = 100);
        static DetailedStatsSummary GetDetailedStatsSummary(sqlite::Connection& db);
        static void QueryMatches(sqlite::Connection& db, const MatchQuery& query, std::vector<MatchRow>& outRows, int& outTotalCount);
        static bool GetMatchDetail(sqlite::Connection& db, int64_t matchId, MatchDetail& outDetail, const std::string& accountPrimaryId = "", const std::string& liveAccount = "");
        static bool GetMatchDetailByGuid(sqlite::Connection& db, const std::string& matchGuid, MatchDetail& outDetail, const std::string& accountPrimaryId = "", const std::string& liveAccount = "");
        static std::optional<std::vector<PersonRecord>> QueryEncounterRecords(sqlite::Connection& db, const std::string& account, const std::string& onlyPlayer = {}, int64_t excludeMatchId = 0);
    };

} // namespace database::repository
