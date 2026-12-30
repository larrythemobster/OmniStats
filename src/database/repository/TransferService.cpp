#include "TransferService.hpp"
#include "MatchRatingAttributions.hpp"
#include "Migrations.hpp"
#include "SessionRepository.hpp"
#include "database/sqlite/Statement.hpp"
#include "database/sqlite/Transaction.hpp"
#include "utils/Storage.hpp"
#include <algorithm>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <nlohmann/json.hpp>
#include <sstream>
#include <stdexcept>
#include <utility>

namespace fs = std::filesystem;

namespace database::repository {

    namespace {
        constexpr int kExportFormatVersion = 2;

        template <typename T>
        nlohmann::json Nullable(const std::optional<T>& value) {
            return value ? nlohmann::json(*value) : nlohmann::json(nullptr);
        }

        nlohmann::json ExportSide(const RatingSide& side, const char* absentStatus = "pending") {
            const char* status = side.state == RatingSideState::Observed    ? "observed"
                                 : side.state == RatingSideState::Estimated ? "estimated"
                                                                            : absentStatus;
            nlohmann::json evidence = nullptr;
            if (side.evidence) {
                const auto& sample = *side.evidence;
                evidence = {
                    {"source", sample.source},
                    {"received_at_ms", sample.receivedAtMs},
                    {"count", Nullable(sample.count)},
                    {"scope", sample.scope},
                    {"effective_from_ms", Nullable(sample.effectiveFromMs)},
                    {"effective_to_ms", Nullable(sample.effectiveToMs)},
                    {"roster_mmr", Nullable(sample.rosterMmr)},
                    {"roster_received_at_ms", Nullable(sample.rosterReceivedAtMs)},
                };
            }
            return {{"status", status}, {"mmr", Nullable(side.mmr)}, {"evidence", std::move(evidence)}};
        }

        nlohmann::json ExportRating(const sqlite::Statement& row) {
            if (const auto rating = MatchRatingAttributions::ReadJoined(row, 6)) {
                nlohmann::json coverage = nullptr;
                if (rating->coverage) {
                    switch (*rating->coverage) {
                    case RatingCoverage::Open:
                        coverage = "open";
                        break;
                    case RatingCoverage::Covered:
                        coverage = "covered";
                        break;
                    case RatingCoverage::ClosedGap:
                        coverage = "closed_gap";
                        break;
                    }
                }
                return {{"key", rating->ratingKey},
                        {"segment", Nullable(rating->segment)},
                        {"ordinal", Nullable(rating->ordinal)},
                        {"coverage", std::move(coverage)},
                        {"pre", ExportSide(rating->pre)},
                        {"post", ExportSide(rating->post, rating->segment ? "pending" : "not_applicable")}};
            }
            if (!row.IsNull(6)) return {{"pre", ExportSide({}, "unknown")}, {"post", ExportSide({}, "unknown")}};
            return {{"pre", ExportSide({}, "unknown")},
                    {"post", ExportSide({.mmr = AdaptLegacyRating({}, row.Get<std::optional<int>>(3)).after}, "legacy")}};
        }

        std::string TimestampForFilename() {
            std::time_t now = std::time(nullptr);
            std::tm localTime{};
            localtime_s(&localTime, &now);

            std::ostringstream ss;
            ss << std::put_time(&localTime, "%Y%m%d_%H%M%S");
            return ss.str();
        }

        class MergeWorkspace {
          public:
            explicit MergeWorkspace(const fs::path& root) {
                for (int attempt = 0; attempt < 100; ++attempt) {
                    uint64_t suffix;
                    sqlite3_randomness(sizeof(suffix), &suffix);
                    m_path = root / ("omnistats-merge-" + std::to_string(suffix));
                    if (fs::create_directory(m_path)) return;
                }
                throw std::runtime_error("Could not create a temporary merge directory.");
            }

            ~MergeWorkspace() {
                std::error_code ignored;
                fs::remove_all(m_path, ignored);
            }

            MergeWorkspace(const MergeWorkspace&) = delete;
            MergeWorkspace& operator=(const MergeWorkspace&) = delete;

            sqlite::Connection CopySource(const std::string& sourcePath) const {
                auto source = sqlite::Connection::OpenReadOnly(sourcePath);
                source.BusyTimeout(5000);
                const auto path = (m_path / "source.db").u8string();
                auto copy = sqlite::Connection::Open(std::string(path.begin(), path.end()));
                auto* backup = sqlite3_backup_init(copy.Handle(), "main", source.Handle(), "main");
                if (!backup) {
                    throw sqlite::SqliteError::FromDb(copy.Handle(), sqlite3_errcode(copy.Handle()));
                }
                const int copied = sqlite3_backup_step(backup, -1);
                const int finished = sqlite3_backup_finish(backup);
                if (copied != SQLITE_DONE || finished != SQLITE_OK) {
                    const int error = finished != SQLITE_OK ? finished : copied;
                    throw sqlite::SqliteError(error, sqlite3_errstr(error));
                }
                return copy;
            }

          private:
            fs::path m_path;
        };

    } // namespace

    std::string TransferService::CsvEscape(const std::string& value) {
        const auto first = value.find_first_not_of(" \t\r\n");
        const bool formula = (!value.empty() && value.find_first_of("\t\r\n") == 0) ||
                             (first != std::string::npos && value.find_first_of("=+-@", first) == first);
        const bool needsQuotes = value.find_first_of(",\"\r\n") != std::string::npos;
        if (!needsQuotes) return formula ? "'" + value : value;

        std::string escaped;
        escaped.reserve(value.size() + 2 + (formula ? 1 : 0) +
                        static_cast<size_t>(std::count(value.begin(), value.end(), '\"')));
        escaped += '\"';
        if (formula) escaped += '\'';
        for (char c : value) {
            if (c == '\"')
                escaped += "\"\"";
            else
                escaped += c;
        }
        escaped += '\"';
        return escaped;
    }

    bool TransferService::ExportLocalData(sqlite::Connection& db, LocalDataExport scope, std::string& exportPath, std::string& error) {
        if (!db.IsOpen()) {
            error = "Database is not open.";
            return false;
        }

        const auto prefix = Storage::GetDataDirectory() + "exports\\omnistats_export_" + TimestampForFilename();
        std::error_code ec;
        exportPath = prefix;
        for (unsigned suffix = 1; !fs::create_directories(exportPath, ec); ++suffix) {
            if (ec) {
                error = "Failed to create export folder.";
                return false;
            }
            exportPath = prefix + "_" + std::to_string(suffix);
        }
        exportPath += "\\";

        error.clear();
        if (scope == LocalDataExport::Backup) {
            try {
                Migrations::WriteBackup(db, exportPath + "omnistats.db");
                return true;
            } catch (const std::exception& e) {
                error = e.what();
                return false;
            }
        }

        const auto finishFile = [&error](std::ofstream& file, const char* filename) {
            file.close();
            if (!file) {
                error = std::string("Failed to finish export file: ") + filename;
                return false;
            }
            return true;
        };

        nlohmann::json matches = nlohmann::json::array();
        std::ofstream matchesCsv(exportPath + "matches.csv", std::ios::trunc);
        std::ofstream playersCsv(exportPath + "match_players.csv", std::ios::trunc);
        if (!matchesCsv.is_open() || !playersCsv.is_open()) {
            error = "Failed to open export files.";
            return false;
        }

        matchesCsv << "id,timestamp,arena,our_score,their_score,win,match_guid,playlist_id,gamemode,player_count,"
                      "result_pending,session_id,rating_generation,rating_owner,rating_order,format_version\n";
        playersCsv << "match_id,primary_id,name,team,legacy_mmr,legacy_mmr_estimated,is_opponent,"
                      "rating_key,rating_segment,rating_ordinal,rating_coverage,"
                      "pre_status,pre_mmr,pre_evidence,post_status,post_mmr,post_evidence,format_version\n";
        std::ofstream eventsCsv(exportPath + "match_events.csv", std::ios::trunc);
        if (!eventsCsv.is_open()) {
            error = "Failed to open match event export.";
            return false;
        }
        eventsCsv << "match_id,event_type,observed_at_ms,match_clock_seconds,actor_id,actor_name,secondary_id,secondary_name,team,value,ball_speed,source,event_key\n";

        try {
            const char* sql = "SELECT match_id,event_type,observed_at_ms,match_clock_seconds,actor_id,actor_name,secondary_id,secondary_name,team,value,ball_speed,source,event_key FROM MatchEvents ORDER BY match_id,observed_at_ms,id;";
            sqlite::Statement events(db, sql);
            while (events.Step()) {
                for (int c = 0; c < 13; ++c) {
                    if (c) eventsCsv << ',';
                    if (!events.IsNull(c)) {
                        eventsCsv << CsvEscape(events.Get<std::string>(c));
                    }
                }
                eventsCsv << '\n';
            }
        } catch (...) {
            error = "Failed to query match events for export.";
            return false;
        }

        const char* matchesSql =
            "SELECT id, timestamp, arena, our_score, their_score, win, match_guid, playlist_id, gamemode, player_count, "
            "session_id, COALESCE(result_pending, 0), rating_generation, rating_owner, rating_order FROM Matches ORDER BY timestamp, id;";
        const auto playersSql =
            std::string("SELECT p.primary_id, p.name, p.team, p.mmr, p.mmr_estimated, p.is_opponent, ") + kJoinedRatingColumns +
            " FROM MatchPlayers p LEFT JOIN MatchRatingAttributions r ON r.player_row_id = p.id AND ?2 "
            " WHERE p.match_id = ?1 ORDER BY p.id;";
        const auto csvCell = [](const nlohmann::json& value) {
            if (value.is_null()) return std::string{};
            if (value.is_string()) return CsvEscape(value.get_ref<const std::string&>());
            if (value.is_boolean()) return std::string(value.get<bool>() ? "1" : "0");
            return value.is_number() ? value.dump() : CsvEscape(value.dump());
        };

        try {
            sqlite::Statement matchStmt(db, matchesSql);
            sqlite::Statement playerStmt(db, playersSql);
            sqlite::Statement localStatsStmt(
                db, "SELECT boost_collected, demoed, crossbars, hardest_crossbar, max_ball_speed, own_goals, "
                    "duration_seconds, overtime_seconds, stats_version FROM MatchLocalStats WHERE match_id = ?;");
            sqlite::Statement playerStatsStmt(
                db, "SELECT score, goals, assists, saves, shots, demos, touches, car_touches, max_goal_speed, fastest_goal_time "
                    "FROM MatchPlayerStats WHERE match_id = ? AND primary_id = ?;");
            sqlite::Statement analyticsStmt(db, "SELECT format_version, data FROM MatchAnalytics WHERE match_id = ?;");
            while (matchStmt.Step()) {
                nlohmann::json match;
                int64_t matchId = matchStmt.Get<int64_t>(0);
                match["id"] = matchId;
                match["timestamp"] = matchStmt.Get<std::string>(1);
                match["arena"] = matchStmt.Get<std::string>(2);
                match["our_score"] = matchStmt.Get<int>(3);
                match["their_score"] = matchStmt.Get<int>(4);
                match["win"] = Nullable(matchStmt.Get<std::optional<bool>>(5));
                match["match_guid"] = matchStmt.Get<std::string>(6);
                if (matchStmt.IsNull(7))
                    match["playlist_id"] = nullptr;
                else
                    match["playlist_id"] = matchStmt.Get<int>(7);
                match["gamemode"] = matchStmt.Get<std::string>(8);
                match["player_count"] = matchStmt.Get<int>(9);
                if (matchStmt.IsNull(10))
                    match["session_id"] = nullptr;
                else
                    match["session_id"] = matchStmt.Get<int64_t>(10);
                match["result_pending"] = matchStmt.Get<bool>(11);
                match["rating_generation"] = Nullable(matchStmt.Get<std::optional<std::string>>(12));
                match["rating_owner"] = Nullable(matchStmt.Get<std::optional<std::string>>(13));
                match["rating_order"] = Nullable(matchStmt.Get<std::optional<int64_t>>(14));
                match["players"] = nlohmann::json::array();
                match["analytics"] = nullptr;

                analyticsStmt.Reset();
                analyticsStmt.Bind(1, matchId);
                if (analyticsStmt.Step()) {
                    nlohmann::json aObj;
                    aObj["format_version"] = analyticsStmt.Get<int>(0);
                    std::string aData = analyticsStmt.Get<std::string>(1);
                    aObj["data"] = nlohmann::json::parse(aData, nullptr, false);
                    if (aObj["data"].is_discarded()) aObj["data"] = aData;
                    match["analytics"] = std::move(aObj);
                }

                match["local_stats"] = nullptr;
                localStatsStmt.Reset();
                localStatsStmt.Bind(1, matchId);
                if (localStatsStmt.Step()) {
                    const auto optionalInt = [&](int column) -> nlohmann::json {
                        return localStatsStmt.IsNull(column)
                                   ? nlohmann::json(nullptr)
                                   : nlohmann::json(localStatsStmt.Get<int>(column));
                    };
                    const auto optionalDouble = [&](int column) -> nlohmann::json {
                        return localStatsStmt.IsNull(column)
                                   ? nlohmann::json(nullptr)
                                   : nlohmann::json(localStatsStmt.Get<double>(column));
                    };
                    match["local_stats"] = {
                        {"boost_collected", optionalInt(0)},
                        {"demoed", optionalInt(1)},
                        {"crossbars", optionalInt(2)},
                        {"hardest_crossbar", optionalDouble(3)},
                        {"max_ball_speed", optionalDouble(4)},
                        {"own_goals", optionalInt(5)},
                        {"duration_seconds", optionalDouble(6)},
                        {"overtime_seconds", optionalDouble(7)},
                        {"stats_version", localStatsStmt.Get<int>(8)},
                    };
                }

                matchesCsv << matchId << ","
                           << CsvEscape(match["timestamp"].get<std::string>()) << ","
                           << CsvEscape(match["arena"].get<std::string>()) << ","
                           << match["our_score"].get<int>() << ","
                           << match["their_score"].get<int>() << ","
                           << csvCell(match["win"]) << ","
                           << CsvEscape(match["match_guid"].get<std::string>()) << ",";
                if (match["playlist_id"].is_null())
                    matchesCsv << ",";
                else
                    matchesCsv << match["playlist_id"].get<int>() << ",";
                matchesCsv << CsvEscape(match["gamemode"].get<std::string>()) << ","
                           << match["player_count"].get<int>() << ","
                           << csvCell(match["result_pending"]) << "," << csvCell(match["session_id"]) << ","
                           << csvCell(match["rating_generation"]) << "," << csvCell(match["rating_owner"]) << ","
                           << csvCell(match["rating_order"]) << "," << kExportFormatVersion << "\n";

                playerStmt.Reset();
                playerStmt.Bind(1, matchId);
                playerStmt.Bind(2, !matchStmt.IsNull(12));
                try {
                    while (playerStmt.Step()) {
                        nlohmann::json player;
                        std::string pid = playerStmt.Get<std::string>(0);
                        player["primary_id"] = pid;
                        player["name"] = playerStmt.Get<std::string>(1);
                        player["team"] = playerStmt.Get<int>(2);
                        player["legacy_mmr"] = Nullable(playerStmt.Get<std::optional<int>>(3));
                        player["legacy_mmr_estimated"] = Nullable(playerStmt.Get<std::optional<bool>>(4));
                        player["is_opponent"] = playerStmt.Get<int>(5) != 0;
                        player["rating"] = ExportRating(playerStmt);
                        player["stats"] = nullptr;

                        playerStatsStmt.Reset();
                        playerStatsStmt.Bind(1, matchId);
                        playerStatsStmt.Bind(2, pid);
                        if (playerStatsStmt.Step()) {
                            const auto optionalInt = [&](int column) -> nlohmann::json {
                                return playerStatsStmt.IsNull(column)
                                           ? nlohmann::json(nullptr)
                                           : nlohmann::json(playerStatsStmt.Get<int>(column));
                            };
                            const auto optionalDouble = [&](int column) -> nlohmann::json {
                                return playerStatsStmt.IsNull(column)
                                           ? nlohmann::json(nullptr)
                                           : nlohmann::json(playerStatsStmt.Get<double>(column));
                            };
                            player["stats"] = {
                                {"score", optionalInt(0)},
                                {"goals", optionalInt(1)},
                                {"assists", optionalInt(2)},
                                {"saves", optionalInt(3)},
                                {"shots", optionalInt(4)},
                                {"demos", optionalInt(5)},
                                {"touches", optionalInt(6)},
                                {"car_touches", optionalInt(7)},
                                {"max_goal_speed", optionalDouble(8)},
                                {"fastest_goal_time", optionalDouble(9)},
                            };
                        }

                        const auto& rating = player["rating"];
                        playersCsv << matchId << ","
                                   << CsvEscape(pid) << ","
                                   << csvCell(player["name"]) << ","
                                   << player["team"].get<int>() << ","
                                   << csvCell(player["legacy_mmr"]) << ","
                                   << csvCell(player["legacy_mmr_estimated"]) << ","
                                   << csvCell(player["is_opponent"]) << ",";
                        for (const auto* field : {"key", "segment", "ordinal", "coverage"}) {
                            const auto value = rating.find(field);
                            if (value != rating.end()) playersCsv << csvCell(*value);
                            playersCsv << ",";
                        }
                        for (const auto* side : {"pre", "post"}) {
                            const auto& value = rating.at(side);
                            playersCsv << csvCell(value.at("status")) << "," << csvCell(value.at("mmr")) << ","
                                       << csvCell(value.at("evidence")) << ",";
                        }
                        playersCsv << kExportFormatVersion << "\n";

                        match["players"].push_back(std::move(player));
                    }
                } catch (...) {
                    error = "Failed to query match players for export.";
                    return false;
                }

                matches.push_back(std::move(match));
            }
        } catch (const std::exception& e) {
            error = std::string("Failed to read matches: ") + e.what();
            return false;
        }

        std::ofstream jsonFile(exportPath + "matches.json", std::ios::trunc);
        if (!jsonFile.is_open()) {
            error = "Failed to write JSON export.";
            return false;
        }
        jsonFile << nlohmann::json({{"format_version", kExportFormatVersion}, {"matches", std::move(matches)}}).dump(2);
        if (!finishFile(matchesCsv, "matches.csv") ||
            !finishFile(playersCsv, "match_players.csv") ||
            !finishFile(eventsCsv, "match_events.csv") ||
            !finishFile(jsonFile, "matches.json")) return false;
        if (scope == LocalDataExport::Matches) return true;

        {
            nlohmann::json sessionsJson = nlohmann::json::array();
            std::ofstream sessionsCsv(exportPath + "sessions.csv", std::ios::trunc);
            if (!sessionsCsv.is_open()) {
                error = "Failed to open session CSV export.";
                return false;
            }
            sessionsCsv << "id,account,started_at,ended_at,wins,losses,source,mmr_change_json,totals_json,rating_generation,format_version\n";
            const char* sessSql =
                "SELECT id, account, COALESCE(started_at, 0), COALESCE(ended_at, 0), COALESCE(wins, 0), COALESCE(losses, 0), "
                "COALESCE(mmr_change_json, '{}'), COALESCE(totals_json, '{}'), COALESCE(source, 'live'), rating_generation "
                "FROM Sessions ORDER BY started_at ASC, id ASC;";
            try {
                sqlite::Statement sessStmt(db, sessSql);
                while (sessStmt.Step()) {
                    const int64_t sid = sessStmt.Get<int64_t>(0);
                    const std::string account = sessStmt.Get<std::string>(1);
                    const int64_t startedAt = sessStmt.Get<int64_t>(2);
                    const int64_t endedAt = sessStmt.Get<int64_t>(3);
                    const int wins = sessStmt.Get<int>(4);
                    const int losses = sessStmt.Get<int>(5);
                    const std::string mmrJsonStr = sessStmt.Get<std::string>(6);
                    const std::string totalsJsonStr = sessStmt.Get<std::string>(7);
                    const std::string source = sessStmt.Get<std::string>(8);

                    nlohmann::json sObj;
                    sObj["id"] = sid;
                    sObj["account"] = account;
                    sObj["started_at"] = startedAt;
                    sObj["ended_at"] = endedAt;
                    sObj["wins"] = wins;
                    sObj["losses"] = losses;
                    sObj["source"] = source;
                    sObj["rating_generation"] = Nullable(sessStmt.Get<std::optional<std::string>>(9));
                    sObj["format_version"] = kExportFormatVersion;
                    sObj["mmr_change"] = nlohmann::json::parse(mmrJsonStr, nullptr, false);
                    if (sObj["mmr_change"].is_discarded()) sObj["mmr_change"] = nlohmann::json::object();
                    sObj["totals"] = nlohmann::json::parse(totalsJsonStr, nullptr, false);
                    if (sObj["totals"].is_discarded()) sObj["totals"] = nlohmann::json::object();
                    sessionsJson.push_back(std::move(sObj));

                    sessionsCsv << sid << ","
                                << CsvEscape(account) << ","
                                << startedAt << ","
                                << endedAt << ","
                                << wins << ","
                                << losses << ","
                                << CsvEscape(source) << ","
                                << CsvEscape(mmrJsonStr) << ","
                                << CsvEscape(totalsJsonStr) << ","
                                << CsvEscape(sessStmt.Get<std::string>(9)) << "," << kExportFormatVersion << "\n";
                }
            } catch (...) {
                error = "Failed to query sessions for export.";
                return false;
            }

            std::ofstream sessJsonFile(exportPath + "sessions.json", std::ios::trunc);
            if (!sessJsonFile.is_open()) {
                error = "Failed to open session JSON export.";
                return false;
            }
            sessJsonFile << sessionsJson.dump(2);
            if (!finishFile(sessionsCsv, "sessions.csv") || !finishFile(sessJsonFile, "sessions.json")) return false;
        }

        {
            nlohmann::json replaysJson = nlohmann::json::array();
            std::ofstream replaysCsv(exportPath + "replay_uploads.csv", std::ios::trunc);
            if (!replaysCsv.is_open()) {
                error = "Failed to open replay upload CSV export.";
                return false;
            }
            replaysCsv << "id,file_path,file_name,match_guid,state,attempts,next_attempt_at,last_http_status,last_error,ballchasing_id,ballchasing_url,created_at,updated_at,lifetime_attempts,visibility\n";
            const char* ruSql =
                "SELECT id, file_path, file_name, COALESCE(match_guid, ''), state, attempts, next_attempt_at, last_http_status, COALESCE(last_error, ''), "
                "COALESCE(ballchasing_id, ''), COALESCE(ballchasing_url, ''), created_at, updated_at, lifetime_attempts, visibility "
                "FROM ReplayUploads ORDER BY id ASC;";
            try {
                sqlite::Statement ruStmt(db, ruSql);
                while (ruStmt.Step()) {
                    int64_t rId = ruStmt.Get<int64_t>(0);
                    std::string filePath = ruStmt.Get<std::string>(1);
                    std::string fileName = ruStmt.Get<std::string>(2);
                    std::string matchGuid = ruStmt.Get<std::string>(3);
                    std::string state = ruStmt.Get<std::string>(4);
                    int attempts = ruStmt.Get<int>(5);
                    int64_t nextAttemptAt = ruStmt.Get<int64_t>(6);
                    int lastHttpStatus = ruStmt.Get<int>(7);
                    std::string lastError = ruStmt.Get<std::string>(8);
                    std::string ballchasingId = ruStmt.Get<std::string>(9);
                    std::string ballchasingUrl = ruStmt.Get<std::string>(10);
                    int64_t createdAt = ruStmt.Get<int64_t>(11);
                    int64_t updatedAt = ruStmt.Get<int64_t>(12);
                    const int lifetimeAttempts = ruStmt.Get<int>(13);
                    const auto visibility = ruStmt.Get<std::string>(14);

                    nlohmann::json rObj;
                    rObj["id"] = rId;
                    rObj["file_path"] = filePath;
                    rObj["file_name"] = fileName;
                    rObj["match_guid"] = matchGuid;
                    rObj["state"] = state;
                    rObj["attempts"] = attempts;
                    rObj["lifetime_attempts"] = lifetimeAttempts;
                    rObj["visibility"] = visibility;
                    rObj["next_attempt_at"] = nextAttemptAt;
                    rObj["last_http_status"] = lastHttpStatus;
                    rObj["last_error"] = lastError;
                    rObj["ballchasing_id"] = ballchasingId;
                    rObj["ballchasing_url"] = ballchasingUrl;
                    rObj["created_at"] = createdAt;
                    rObj["updated_at"] = updatedAt;
                    replaysJson.push_back(std::move(rObj));

                    replaysCsv << rId << ","
                               << CsvEscape(filePath) << ","
                               << CsvEscape(fileName) << ","
                               << CsvEscape(matchGuid) << ","
                               << CsvEscape(state) << ","
                               << attempts << ","
                               << nextAttemptAt << ","
                               << lastHttpStatus << ","
                               << CsvEscape(lastError) << ","
                               << CsvEscape(ballchasingId) << ","
                               << CsvEscape(ballchasingUrl) << ","
                               << createdAt << ","
                               << updatedAt << ","
                               << lifetimeAttempts << ","
                               << CsvEscape(visibility) << "\n";
                }
            } catch (...) {
                error = "Failed to query replay uploads for export.";
                return false;
            }

            std::ofstream ruJsonFile(exportPath + "replay_uploads.json", std::ios::trunc);
            if (!ruJsonFile.is_open()) {
                error = "Failed to open replay upload JSON export.";
                return false;
            }
            ruJsonFile << replaysJson.dump(2);
            if (!finishFile(replaysCsv, "replay_uploads.csv") || !finishFile(ruJsonFile, "replay_uploads.json")) return false;
        }

        {
            nlohmann::json accountsJson = nlohmann::json::array();
            std::map<std::string, nlohmann::json> ranksByPrimary;
            {
                const char* ranksSql =
                    "SELECT primary_id, playlist_key, mmr, rank_tier, matches_played, source, fetched_at "
                    "FROM TrackedAccountRanks ORDER BY primary_id ASC, playlist_key ASC;";
                try {
                    sqlite::Statement rStmt(db, ranksSql);
                    while (rStmt.Step()) {
                        std::string pid = rStmt.Get<std::string>(0);
                        nlohmann::json rObj;
                        rObj["playlist_key"] = rStmt.Get<std::string>(1);
                        if (rStmt.IsNull(2))
                            rObj["mmr"] = nullptr;
                        else
                            rObj["mmr"] = rStmt.Get<int>(2);
                        if (rStmt.IsNull(3))
                            rObj["rank_tier"] = nullptr;
                        else
                            rObj["rank_tier"] = rStmt.Get<std::string>(3);
                        if (rStmt.IsNull(4))
                            rObj["matches_played"] = nullptr;
                        else
                            rObj["matches_played"] = rStmt.Get<int>(4);
                        if (rStmt.IsNull(5))
                            rObj["source"] = nullptr;
                        else
                            rObj["source"] = rStmt.Get<std::string>(5);
                        rObj["fetched_at"] = rStmt.Get<int64_t>(6);
                        ranksByPrimary[pid].push_back(std::move(rObj));
                    }
                } catch (...) {
                    error = "Failed to query tracked account ranks for export.";
                    return false;
                }
            }

            const char* accSql =
                "SELECT primary_id, platform, platform_account_id, nickname, last_known_name, "
                "created_at, last_seen_at, last_refresh_attempt_at, last_successful_refresh_at, "
                "sort_order, discovery_source FROM TrackedAccounts "
                "ORDER BY sort_order ASC, created_at ASC, primary_id ASC;";
            try {
                sqlite::Statement accStmt(db, accSql);
                while (accStmt.Step()) {
                    std::string pid = accStmt.Get<std::string>(0);
                    nlohmann::json aObj;
                    aObj["nickname"] = accStmt.Get<std::string>(3);
                    aObj["platform"] = accStmt.Get<std::string>(1);
                    aObj["platform_account_id"] = accStmt.Get<std::string>(2);
                    aObj["primary_id"] = pid;
                    if (accStmt.IsNull(4))
                        aObj["last_known_name"] = nullptr;
                    else
                        aObj["last_known_name"] = accStmt.Get<std::string>(4);
                    aObj["created_at"] = accStmt.Get<int64_t>(5);
                    if (accStmt.IsNull(6))
                        aObj["last_seen_at"] = nullptr;
                    else
                        aObj["last_seen_at"] = accStmt.Get<int64_t>(6);
                    if (accStmt.IsNull(7))
                        aObj["last_refresh_attempt_at"] = nullptr;
                    else
                        aObj["last_refresh_attempt_at"] = accStmt.Get<int64_t>(7);
                    if (accStmt.IsNull(8))
                        aObj["last_successful_refresh_at"] = nullptr;
                    else
                        aObj["last_successful_refresh_at"] = accStmt.Get<int64_t>(8);
                    aObj["sort_order"] = accStmt.Get<int64_t>(9);
                    aObj["discovery_source"] = accStmt.Get<std::string>(10);
                    auto rIt = ranksByPrimary.find(pid);
                    if (rIt != ranksByPrimary.end())
                        aObj["ranks"] = rIt->second;
                    else
                        aObj["ranks"] = nlohmann::json::array();
                    accountsJson.push_back(std::move(aObj));
                }
            } catch (...) {
                error = "Failed to query tracked accounts for export.";
                return false;
            }

            std::ofstream taJsonFile(exportPath + "tracked_accounts.json", std::ios::trunc);
            if (!taJsonFile.is_open()) {
                error = "Failed to open tracked account export.";
                return false;
            }
            taJsonFile << accountsJson.dump(2);
            if (!finishFile(taJsonFile, "tracked_accounts.json")) return false;
        }

        {
            std::ofstream historyCsv(exportPath + "tracked_account_rank_observations.csv", std::ios::trunc);
            if (!historyCsv.is_open()) {
                error = "Failed to open account rank history export.";
                return false;
            }
            historyCsv << "primary_id,playlist_key,mmr,rank_tier,matches_played,source,observed_at\n";
            const char* sql = "SELECT primary_id,playlist_key,mmr,rank_tier,matches_played,source,observed_at "
                              "FROM TrackedAccountRankObservations ORDER BY primary_id,playlist_key,observed_at,id;";
            try {
                sqlite::Statement historyStmt(db, sql);
                while (historyStmt.Step()) {
                    for (int col = 0; col < 7; ++col) {
                        if (col) historyCsv << ',';
                        if (!historyStmt.IsNull(col)) {
                            historyCsv << CsvEscape(historyStmt.Get<std::string>(col));
                        }
                    }
                    historyCsv << '\n';
                }
            } catch (...) {
                error = "Failed to query account rank observations for export.";
                return false;
            }
            if (!finishFile(historyCsv, "tracked_account_rank_observations.csv")) return false;
        }

        {
            nlohmann::json notesJson = nlohmann::json::array();
            const char* notesSql =
                "SELECT platform, account_id, splitscreen, note, last_known_name, created_at, updated_at "
                "FROM PlayerNotes ORDER BY updated_at DESC;";
            try {
                sqlite::Statement nStmt(db, notesSql);
                while (nStmt.Step()) {
                    notesJson.push_back({{"platform", nStmt.Get<std::string>(0)},
                                         {"account_id", nStmt.Get<std::string>(1)},
                                         {"splitscreen", nStmt.Get<int>(2)},
                                         {"note", nStmt.Get<std::string>(3)},
                                         {"last_known_name", nStmt.Get<std::string>(4)},
                                         {"created_at", nStmt.Get<int64_t>(5)},
                                         {"updated_at", nStmt.Get<int64_t>(6)}});
                }
            } catch (...) {
                error = "Failed to query player notes for export.";
                return false;
            }

            std::ofstream notesFile(exportPath + "player_notes.json", std::ios::trunc);
            if (!notesFile.is_open()) {
                error = "Failed to open player notes export.";
                return false;
            }
            notesFile << notesJson.dump(2);
            if (!finishFile(notesFile, "player_notes.json")) return false;
        }

        {
            std::ofstream tagsCsv(exportPath + "player_tags.csv", std::ios::trunc);
            if (!tagsCsv.is_open()) {
                error = "Couldn't open the local player tags export.";
                return false;
            }
            tagsCsv << "platform,account_id,splitscreen,tag,created_at\n";
            try {
                sqlite::Statement stmt(db, "SELECT platform,account_id,splitscreen,tag,created_at FROM PlayerTags;");
                while (stmt.Step()) {
                    for (int col = 0; col < 5; ++col) {
                        if (col) tagsCsv << ',';
                        tagsCsv << CsvEscape(stmt.Get<std::string>(col));
                    }
                    tagsCsv << '\n';
                }
            } catch (...) {
                error = "Couldn't query local player tags.";
                return false;
            }
            if (!finishFile(tagsCsv, "player_tags.csv")) return false;
        }

        return true;
    }

    HistoryReview TransferService::ReviewLocalMatchHistory(sqlite::Connection& db) {
        sqlite::Statement counts(db, R"(
            SELECT (SELECT count(*) FROM Matches), (SELECT count(*) FROM Sessions),
                   (SELECT count(*) FROM ImportedEncounters), (SELECT count(*) FROM ProCoachingReports),
                   (SELECT count(*) FROM ProChallenges), (SELECT count(*) FROM PlayerNotes),
                   (SELECT count(*) FROM PlayerTags), (SELECT count(*) FROM ProRankGoals),
                   (SELECT count(*) FROM ReplayUploads), (SELECT count(*) FROM TrackedAccounts);
        )");
        if (!counts.Step()) throw std::runtime_error("Could not count the records in match history.");
        return {.matches = counts.Get<int64_t>(0),
                .sessions = counts.Get<int64_t>(1),
                .encounters = counts.Get<int64_t>(2),
                .reports = counts.Get<int64_t>(3),
                .challenges = counts.Get<int64_t>(4),
                .notes = counts.Get<int64_t>(5),
                .tags = counts.Get<int64_t>(6),
                .rankGoals = counts.Get<int64_t>(7),
                .uploads = counts.Get<int64_t>(8),
                .trackedAccounts = counts.Get<int64_t>(9)};
    }

    void TransferService::DeleteLocalMatchHistory(sqlite::Connection& db) {
        db.Execute(R"(
            DELETE FROM ProChallenges;
            DELETE FROM ProCoachingReports;
            DELETE FROM MatchEvents;
            DELETE FROM MatchPlayerStats;
            DELETE FROM MatchLocalStats;
            DELETE FROM MatchAnalytics;
            DELETE FROM MatchPlayers;
            DELETE FROM Matches;
            DELETE FROM Sessions;
            DELETE FROM ImportedEncounters;
            UPDATE ReplayUploads SET match_guid = NULL;
            DELETE FROM sqlite_sequence WHERE name IN ('Matches', 'MatchPlayers', 'Sessions');
        )");
    }

    DbMergeResult TransferService::MergeDatabase(sqlite::Connection& db, const std::string& sourceDbPath,
                                                 const std::string& activeDbPath, const fs::path& temporaryRoot) {
        DbMergeResult result;
        if (sourceDbPath.empty()) {
            result.error = "No database file selected.";
            return result;
        }

        std::error_code ec;
        fs::path srcPath(sourceDbPath);
        if (!fs::exists(srcPath, ec) || !fs::is_regular_file(srcPath, ec)) {
            result.error = "Selected file does not exist or is not a regular file.";
            return result;
        }

        if (!db.IsOpen()) {
            result.error = "Target database is not open.";
            return result;
        }

        if (!activeDbPath.empty()) {
            fs::path targetPath(activeDbPath);
            if (fs::equivalent(srcPath, targetPath, ec)) {
                result.error = "Cannot merge the active database into itself.";
                return result;
            }
        }

        const char* failureContext = "Failed to copy the source database: ";
        try {
            const MergeWorkspace workspace(temporaryRoot.empty() ? fs::temp_directory_path() : temporaryRoot);
            auto srcDb = workspace.CopySource(sourceDbPath);
            failureContext = "Failed to upgrade the source database: ";
            const int version = srcDb.UserVersion();
            if (version > Migrations::LatestVersion()) {
                result.error = "The source database uses schema version " + std::to_string(version) +
                               ", which is newer than this version of OmniStats supports. Update OmniStats to merge it.";
                return result;
            }
            if (!srcDb.TableExists("Matches") || !srcDb.TableExists("MatchPlayers")) {
                result.error = "Selected file is not an OmniStats database (missing Matches or MatchPlayers table).";
                return result;
            }

            std::string migrationError;
            srcDb.Execute("PRAGMA foreign_keys = ON;");
            if (!Migrations::Migrate(srcDb, version, migrationError)) {
                if (migrationError.empty()) migrationError = "Required OmniStats database tables are missing.";
                result.error = failureContext + migrationError;
                return result;
            }

            failureContext = "Failed to merge the source database: ";
            sqlite::Transaction tx(db, sqlite::TransactionType::Immediate);

            const char* checkGuidSql = "SELECT id FROM Matches WHERE match_guid = ? AND match_guid != '' LIMIT 1;";
            sqlite::Statement checkGuidStmt(db, checkGuidSql);

            const char* checkFallbackSql =
                "SELECT id FROM Matches WHERE timestamp = ? AND arena = ? AND our_score = ? AND their_score = ? AND win IS ? LIMIT 1;";
            sqlite::Statement checkFallbackStmt(db, checkFallbackSql);

            const bool hasNativeRatings = version >= 14;
            std::string ratingNamespace;
            if (hasNativeRatings) {
                // Keep imported generations and segments together without sharing destination identities.
                sqlite::Statement nonce(db, "SELECT lower(hex(randomblob(16))) || ':';");
                nonce.Step();
                ratingNamespace = nonce.Get<std::string>(0);
            }
            const char* insertMatchSql =
                "INSERT INTO Matches (timestamp, arena, our_score, their_score, win, match_guid, playlist_id, gamemode, player_count, result_pending, "
                "rating_generation, rating_owner, rating_order) VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?);";
            sqlite::Statement insertMatchStmt(db, insertMatchSql);

            const char* insertPlayerSql =
                "INSERT INTO MatchPlayers (match_id, primary_id, name, team, mmr, mmr_estimated, is_opponent) "
                "VALUES (?, ?, ?, ?, ?, ?, ?);";
            sqlite::Statement insertPlayerStmt(db, insertPlayerSql);

            sqlite::Statement selectMatchesStmt(
                srcDb, "SELECT id, timestamp, arena, our_score, their_score, win, match_guid, playlist_id, "
                       "gamemode, player_count, COALESCE(result_pending, 0), ?1 || rating_generation, rating_owner, rating_order "
                       "FROM Matches ORDER BY id ASC;");
            selectMatchesStmt.Bind(1, ratingNamespace);
            const auto selectPlayersSql = std::string("SELECT p.primary_id, p.name, p.team, p.mmr, p.mmr_estimated, ") +
                                          (srcDb.TableHasColumn("MatchPlayers", "is_opponent") ? "p.is_opponent, " : "0, ") +
                                          kJoinedRatingColumns +
                                          " FROM MatchPlayers p LEFT JOIN MatchRatingAttributions r ON r.player_row_id = p.id AND ?2 "
                                          "WHERE p.match_id = ?1 ORDER BY p.id ASC;";
            sqlite::Statement selectPlayersStmt(srcDb, selectPlayersSql);

            // Imported captures keep their facts but cannot resume against the destination's live counter.
            sqlite::Statement insertRatingStmt(db, R"(
                INSERT INTO MatchRatingAttributions (player_row_id, rating_key, segment, ordinal, coverage,
                    counter_origin_json, pending_outcome_json, pre_state, pre_mmr, pre_evidence_json,
                    post_state, post_mmr, post_evidence_json)
                VALUES (?1, ?2, ?14 || ?3, ?4, CASE ?5 WHEN ?15 THEN ?16 ELSE ?5 END,
                    ?6, ?7, ?8, ?9, ?10, ?11, ?12, ?13);
            )");

            sqlite::Statement selectPlayerStatsStmt(
                srcDb, "SELECT primary_id, score, goals, assists, saves, shots, demos, touches, car_touches, "
                       "max_goal_speed, fastest_goal_time FROM MatchPlayerStats WHERE match_id = ?;");
            sqlite::Statement insertPlayerStatsStmt(
                db, "INSERT OR REPLACE INTO MatchPlayerStats (match_id, primary_id, score, goals, assists, saves, "
                    "shots, demos, touches, car_touches, max_goal_speed, fastest_goal_time) "
                    "VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?);");

            sqlite::Statement selectLocalStatsStmt(
                srcDb, "SELECT boost_collected, demoed, crossbars, hardest_crossbar, max_ball_speed, own_goals, "
                       "duration_seconds, overtime_seconds, stats_version FROM MatchLocalStats WHERE match_id = ?;");
            sqlite::Statement insertLocalStatsStmt(
                db, "INSERT OR REPLACE INTO MatchLocalStats (match_id, boost_collected, demoed, crossbars, "
                    "hardest_crossbar, max_ball_speed, own_goals, duration_seconds, overtime_seconds, stats_version) "
                    "VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?);");

            sqlite::Statement selectAnalyticsStmt(srcDb, "SELECT format_version, data FROM MatchAnalytics WHERE match_id = ?;");
            sqlite::Statement insertAnalyticsStmt(
                db, "INSERT OR REPLACE INTO MatchAnalytics (match_id, format_version, data) VALUES (?, ?, ?);");

            sqlite::Statement selectEventsStmt(
                srcDb, "SELECT event_type,observed_at_ms,match_clock_seconds,actor_id,actor_name,secondary_id,secondary_name,"
                       "team,value,ball_speed,source,event_key,format_version FROM MatchEvents WHERE match_id=? ORDER BY id LIMIT 512;");
            sqlite::Statement insertEventsStmt(
                db, "INSERT OR IGNORE INTO MatchEvents (match_id,event_type,observed_at_ms,match_clock_seconds,actor_id,actor_name,"
                    "secondary_id,secondary_name,team,value,ball_speed,source,event_key,format_version,match_guid) "
                    "VALUES (?,?,?,?,?,?,?,?,?,?,?,?,?,?,?);");

            while (selectMatchesStmt.Step()) {
                int64_t oldMatchId = selectMatchesStmt.Get<int64_t>(0);
                std::string timestamp = selectMatchesStmt.Get<std::string>(1);
                std::string arena = selectMatchesStmt.Get<std::string>(2);
                int ourScore = selectMatchesStmt.Get<int>(3);
                int theirScore = selectMatchesStmt.Get<int>(4);
                const auto win = selectMatchesStmt.Get<std::optional<int>>(5);
                std::string matchGuid = selectMatchesStmt.Get<std::string>(6);
                bool playlistNull = selectMatchesStmt.IsNull(7);
                int playlistId = playlistNull ? 0 : selectMatchesStmt.Get<int>(7);
                std::string gamemode = selectMatchesStmt.Get<std::string>(8);
                int playerCount = selectMatchesStmt.Get<int>(9);
                int resultPending = selectMatchesStmt.Get<int>(10);

                if (arena.empty()) {
                    result.matchesSkipped++;
                    continue;
                }

                bool isDuplicate = false;
                if (!matchGuid.empty()) {
                    checkGuidStmt.Reset();
                    checkGuidStmt.Bind(1, matchGuid);
                    if (checkGuidStmt.Step()) {
                        isDuplicate = true;
                    }
                }

                if (!isDuplicate && !timestamp.empty()) {
                    checkFallbackStmt.Reset();
                    checkFallbackStmt.Bind(1, timestamp);
                    checkFallbackStmt.Bind(2, arena);
                    checkFallbackStmt.Bind(3, ourScore);
                    checkFallbackStmt.Bind(4, theirScore);
                    checkFallbackStmt.Bind(5, win);
                    if (checkFallbackStmt.Step()) {
                        isDuplicate = true;
                    }
                }

                if (isDuplicate) {
                    result.matchesSkipped++;
                    continue;
                }

                insertMatchStmt.Reset();
                insertMatchStmt.Bind(1, timestamp);
                insertMatchStmt.Bind(2, arena);
                insertMatchStmt.Bind(3, ourScore);
                insertMatchStmt.Bind(4, theirScore);
                insertMatchStmt.Bind(5, win);
                insertMatchStmt.Bind(6, matchGuid);
                if (playlistNull)
                    insertMatchStmt.BindNull(7);
                else
                    insertMatchStmt.Bind(7, playlistId);
                insertMatchStmt.Bind(8, gamemode);
                insertMatchStmt.Bind(9, playerCount);
                insertMatchStmt.Bind(10, resultPending);
                insertMatchStmt.Bind(11, selectMatchesStmt.Get<std::optional<std::string>>(11));
                insertMatchStmt.Bind(12, selectMatchesStmt.Get<std::optional<std::string>>(12));
                insertMatchStmt.Bind(13, selectMatchesStmt.Get<std::optional<int64_t>>(13));
                insertMatchStmt.Execute();

                int64_t newMatchId = db.LastInsertRowId();
                result.matchesImported++;

                selectPlayersStmt.Reset();
                selectPlayersStmt.Bind(1, oldMatchId);
                selectPlayersStmt.Bind(2, hasNativeRatings);
                while (selectPlayersStmt.Step()) {
                    std::string primaryId = selectPlayersStmt.Get<std::string>(0);
                    std::string name = selectPlayersStmt.Get<std::string>(1);
                    int team = selectPlayersStmt.Get<int>(2);
                    int mmr = selectPlayersStmt.Get<int>(3);
                    int mmrEstimated = selectPlayersStmt.Get<int>(4);
                    int isOpponent = selectPlayersStmt.Get<int>(5);

                    insertPlayerStmt.Reset();
                    insertPlayerStmt.Bind(1, newMatchId);
                    insertPlayerStmt.Bind(2, primaryId);
                    insertPlayerStmt.Bind(3, name);
                    insertPlayerStmt.Bind(4, team);
                    insertPlayerStmt.Bind(5, mmr);
                    insertPlayerStmt.Bind(6, mmrEstimated);
                    insertPlayerStmt.Bind(7, isOpponent);
                    insertPlayerStmt.Execute();
                    if (!selectPlayersStmt.IsNull(6)) {
                        insertRatingStmt.Bind(1, db.LastInsertRowId());
                        insertRatingStmt.Bind(14, ratingNamespace);
                        insertRatingStmt.Bind(15, static_cast<int>(RatingCoverage::Open));
                        insertRatingStmt.Bind(16, static_cast<int>(RatingCoverage::ClosedGap));
                        for (int col = 6, parameter = 2; col < selectPlayersStmt.ColumnCount(); ++col, ++parameter) {
                            const int rc = sqlite3_bind_value(insertRatingStmt.Handle(), parameter,
                                                              sqlite3_column_value(selectPlayersStmt.Handle(), col));
                            if (rc != SQLITE_OK) throw sqlite::SqliteError::FromDb(db.Handle(), rc);
                        }
                        insertRatingStmt.Execute();
                    }
                    result.playersImported++;
                }

                selectEventsStmt.Reset();
                selectEventsStmt.Bind(1, oldMatchId);
                while (selectEventsStmt.Step()) {
                    insertEventsStmt.Reset();
                    insertEventsStmt.Bind(1, newMatchId);
                    for (int col = 0; col < 13; ++col) {
                        insertEventsStmt.Bind(col + 2, selectEventsStmt.Get<std::optional<std::string>>(col));
                    }
                    insertEventsStmt.Bind(15, matchGuid);
                    insertEventsStmt.Execute();
                }

                selectPlayerStatsStmt.Reset();
                selectPlayerStatsStmt.Bind(1, oldMatchId);
                while (selectPlayerStatsStmt.Step()) {
                    insertPlayerStatsStmt.Reset();
                    insertPlayerStatsStmt.Bind(1, newMatchId);
                    insertPlayerStatsStmt.Bind(2, selectPlayerStatsStmt.Get<std::string>(0));
                    for (int col = 1; col <= 8; ++col) {
                        insertPlayerStatsStmt.Bind(col + 2, selectPlayerStatsStmt.Get<std::optional<int>>(col));
                    }
                    for (int col = 9; col <= 10; ++col) {
                        insertPlayerStatsStmt.Bind(col + 2, selectPlayerStatsStmt.Get<std::optional<double>>(col));
                    }
                    insertPlayerStatsStmt.Execute();
                }

                selectLocalStatsStmt.Reset();
                selectLocalStatsStmt.Bind(1, oldMatchId);
                if (selectLocalStatsStmt.Step()) {
                    insertLocalStatsStmt.Reset();
                    insertLocalStatsStmt.Bind(1, newMatchId);
                    for (int i = 0; i <= 2; ++i) {
                        insertLocalStatsStmt.Bind(i + 2, selectLocalStatsStmt.Get<std::optional<int>>(i));
                    }
                    for (int i = 3; i <= 4; ++i) {
                        insertLocalStatsStmt.Bind(i + 2, selectLocalStatsStmt.Get<std::optional<double>>(i));
                    }
                    insertLocalStatsStmt.Bind(7, selectLocalStatsStmt.Get<std::optional<int>>(5));
                    for (int i = 6; i <= 7; ++i) {
                        insertLocalStatsStmt.Bind(i + 2, selectLocalStatsStmt.Get<std::optional<double>>(i));
                    }
                    insertLocalStatsStmt.Bind(10, selectLocalStatsStmt.Get<int>(8));
                    insertLocalStatsStmt.Execute();
                }

                selectAnalyticsStmt.Reset();
                selectAnalyticsStmt.Bind(1, oldMatchId);
                if (selectAnalyticsStmt.Step()) {
                    insertAnalyticsStmt.Reset();
                    insertAnalyticsStmt.Bind(1, newMatchId);
                    insertAnalyticsStmt.Bind(2, selectAnalyticsStmt.Get<int>(0));
                    insertAnalyticsStmt.Bind(3, selectAnalyticsStmt.Get<std::string>(1));
                    insertAnalyticsStmt.Execute();
                }
            }

            {
                const char* selReplaySql =
                    "SELECT file_path, file_name, match_guid, state, attempts, next_attempt_at, last_http_status, last_error, "
                    "ballchasing_id, ballchasing_url, created_at, updated_at, lifetime_attempts, visibility "
                    "FROM ReplayUploads WHERE ballchasing_url != '' AND state IN ('done', 'duplicate', 'uploaded');";
                const char* insReplaySql =
                    "INSERT OR IGNORE INTO ReplayUploads (file_path, file_name, match_guid, state, attempts, next_attempt_at, last_http_status, "
                    "last_error, ballchasing_id, ballchasing_url, created_at, updated_at, lifetime_attempts, visibility) "
                    "VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9, ?10, ?11, ?12, ?13, ?14);";
                sqlite::Statement selReplayStmt(srcDb, selReplaySql);
                sqlite::Statement insReplayStmt(db, insReplaySql);
                while (selReplayStmt.Step()) {
                    insReplayStmt.Reset();
                    for (int i = 0; i < selReplayStmt.ColumnCount(); ++i) {
                        if (selReplayStmt.IsNull(i)) {
                            insReplayStmt.BindNull(i + 1);
                        } else if (i == 4 || i == 6 || i == 12) {
                            insReplayStmt.Bind(i + 1, selReplayStmt.Get<int>(i));
                        } else if (i == 5 || i == 10 || i == 11) {
                            insReplayStmt.Bind(i + 1, selReplayStmt.Get<int64_t>(i));
                        } else {
                            insReplayStmt.Bind(i + 1, selReplayStmt.Get<std::string>(i));
                        }
                    }
                    insReplayStmt.Execute();
                }
            }

            tx.Commit();
            result.matchesCommitted = result.matchesImported > 0;

            while (result.matchesImported > 0) {
                bool moreRemaining = false;
                int linked = 0;
                SessionRepository::BackfillSessionsChunk(db, 500, moreRemaining, linked);
                if (!moreRemaining || linked == 0) break;
            }

            result.success = true;
            return result;
        } catch (const std::exception& e) {
            result.error = failureContext + std::string(e.what());
            return result;
        }
    }

} // namespace database::repository
