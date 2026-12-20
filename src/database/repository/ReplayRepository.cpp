#include "ReplayRepository.hpp"
#include "core/game/PlaylistMetadata.hpp"
#include "database/sqlite/Statement.hpp"
#include <chrono>
#include <ctime>
#include <utility>

namespace database::repository {

    namespace {

        int64_t NowUnix() {
            return std::chrono::duration_cast<std::chrono::seconds>(
                       std::chrono::system_clock::now().time_since_epoch())
                .count();
        }

        ReplayUploadRecord ReadReplayRecord(sqlite::Statement& stmt) {
            ReplayUploadRecord r;
            r.id = stmt.Get<int64_t>(0);
            r.filePath = stmt.Get<std::string>(1);
            r.fileName = stmt.Get<std::string>(2);
            r.matchGuid = stmt.Get<std::string>(3);
            r.state = stmt.Get<std::string>(4);
            r.attempts = stmt.Get<int>(5);
            r.nextAttemptAt = stmt.Get<int64_t>(6);
            r.lastHttpStatus = stmt.Get<int>(7);
            r.lastError = stmt.Get<std::string>(8);
            r.ballchasingId = stmt.Get<std::string>(9);
            r.ballchasingUrl = stmt.Get<std::string>(10);
            r.createdAt = stmt.Get<int64_t>(11);
            r.updatedAt = stmt.Get<int64_t>(12);
            return r;
        }

    } // namespace

    bool ReplayRepository::RecordDiscoveredReplay(sqlite::Connection& db, const std::string& filePath, const std::string& fileName,
                                                  const std::string& matchGuid, const std::string& initialState,
                                                  const std::string& error) {
        if (!db.IsOpen() || filePath.empty()) return false;

        const char* sql =
            "INSERT OR IGNORE INTO ReplayUploads (file_path, file_name, match_guid, state, attempts, next_attempt_at, last_http_status, last_error, created_at, updated_at) "
            "VALUES (?1, ?2, NULLIF(?3, ''), ?4, 0, 0, 0, NULLIF(?5, ''), ?6, ?6);";

        try {
            sqlite::Statement stmt(db, sql);
            stmt.Bind(1, filePath);
            stmt.Bind(2, fileName);
            stmt.Bind(3, matchGuid);
            stmt.Bind(4, initialState);
            stmt.Bind(5, error);
            stmt.Bind(6, NowUnix());
            stmt.Execute();
            return db.Changes() > 0;
        } catch (...) {
            return false;
        }
    }

    bool ReplayRepository::UpdateReplayUploadState(sqlite::Connection& db, int64_t id, const std::string& state, int attempts,
                                                   int64_t nextAttemptAt, int lastHttpStatus, const std::string& lastError,
                                                   const std::string& ballchasingId, const std::string& ballchasingUrl) {
        if (!db.IsOpen() || id <= 0) return false;

        const char* sql =
            "UPDATE ReplayUploads SET state = ?1, attempts = ?2, next_attempt_at = ?3, last_http_status = ?4, "
            "last_error = NULLIF(?5, ''), ballchasing_id = COALESCE(NULLIF(?6, ''), ballchasing_id), "
            "ballchasing_url = COALESCE(NULLIF(?7, ''), ballchasing_url), updated_at = ?8 WHERE id = ?9;";

        try {
            sqlite::Statement stmt(db, sql);
            stmt.Bind(1, state);
            stmt.Bind(2, attempts);
            stmt.Bind(3, nextAttemptAt);
            stmt.Bind(4, lastHttpStatus);
            stmt.Bind(5, lastError);
            stmt.Bind(6, ballchasingId);
            stmt.Bind(7, ballchasingUrl);
            stmt.Bind(8, NowUnix());
            stmt.Bind(9, id);
            stmt.Execute();
            return true;
        } catch (...) {
            return false;
        }
    }

    bool ReplayRepository::SetReplayUploading(sqlite::Connection& db, int64_t id) {
        if (!db.IsOpen() || id <= 0) return false;

        try {
            sqlite::Statement stmt(db, "UPDATE ReplayUploads SET state = 'uploading', updated_at = ?1 WHERE id = ?2 AND state = 'pending';");
            stmt.Bind(1, NowUnix());
            stmt.Bind(2, id);
            stmt.Execute();
            return db.Changes() > 0;
        } catch (...) {
            return false;
        }
    }

    bool ReplayRepository::RecoverStuckUploadingReplays(sqlite::Connection& db) {
        if (!db.IsOpen()) return false;

        const char* sql =
            "UPDATE ReplayUploads SET state = 'pending', updated_at = ?1 "
            "WHERE state = 'uploading';";

        try {
            sqlite::Statement stmt(db, sql);
            stmt.Bind(1, NowUnix());
            stmt.Execute();
            return true;
        } catch (...) {
            return false;
        }
    }

    std::vector<ReplayUploadRecord> ReplayRepository::GetPendingReplayUploads(sqlite::Connection& db, int limit) {
        std::vector<ReplayUploadRecord> records;
        if (!db.IsOpen()) return records;

        const char* sql =
            "SELECT id, file_path, file_name, COALESCE(match_guid, ''), state, attempts, next_attempt_at, "
            "last_http_status, COALESCE(last_error, ''), COALESCE(ballchasing_id, ''), COALESCE(ballchasing_url, ''), created_at, updated_at "
            "FROM ReplayUploads WHERE state = 'pending' AND next_attempt_at <= ?1 "
            "ORDER BY next_attempt_at, id LIMIT ?2;";

        try {
            sqlite::Statement stmt(db, sql);
            stmt.Bind(1, NowUnix());
            stmt.Bind(2, limit > 0 ? limit : 10);

            while (stmt.Step()) {
                records.push_back(ReadReplayRecord(stmt));
            }
        } catch (...) {
        }
        return records;
    }

    std::optional<ReplayUploadRecord> ReplayRepository::GetReplayUploadByPath(sqlite::Connection& db, const std::string& filePath) {
        if (!db.IsOpen() || filePath.empty()) return std::nullopt;

        const char* sql =
            "SELECT id, file_path, file_name, COALESCE(match_guid, ''), state, attempts, next_attempt_at, "
            "last_http_status, COALESCE(last_error, ''), COALESCE(ballchasing_id, ''), COALESCE(ballchasing_url, ''), created_at, updated_at "
            "FROM ReplayUploads WHERE file_path = ?1 LIMIT 1;";

        try {
            sqlite::Statement stmt(db, sql);
            stmt.Bind(1, filePath);
            if (stmt.Step()) {
                return ReadReplayRecord(stmt);
            }
        } catch (...) {
        }
        return std::nullopt;
    }

    ReplayUploadStatus ReplayRepository::GetReplayUploadStatus(sqlite::Connection& db) {
        ReplayUploadStatus status;
        if (!db.IsOpen()) return status;

        auto now = std::chrono::system_clock::now();
        std::time_t nowTime = std::chrono::system_clock::to_time_t(now);
        std::tm tmNow{};
        localtime_s(&tmNow, &nowTime);
        tmNow.tm_hour = 0;
        tmNow.tm_min = 0;
        tmNow.tm_sec = 0;
        int64_t startOfToday = static_cast<int64_t>(std::mktime(&tmNow));

        const char* sql =
            "SELECT "
            "SUM(CASE WHEN state IN ('done', 'duplicate') AND updated_at >= ?1 THEN 1 ELSE 0 END), "
            "SUM(CASE WHEN state = 'pending' AND (attempts > 0 OR next_attempt_at > 0) THEN 1 ELSE 0 END), "
            "SUM(CASE WHEN state = 'failed' THEN 1 ELSE 0 END), "
            "COUNT(*) "
            "FROM ReplayUploads;";

        try {
            sqlite::Statement stmt(db, sql);
            stmt.Bind(1, startOfToday);
            if (stmt.Step()) {
                status.uploadedToday = stmt.IsNull(0) ? 0 : stmt.Get<int>(0);
                status.retrying = stmt.IsNull(1) ? 0 : stmt.Get<int>(1);
                status.failed = stmt.IsNull(2) ? 0 : stmt.Get<int>(2);
                status.total = stmt.IsNull(3) ? 0 : stmt.Get<int>(3);
            }
        } catch (...) {
        }
        return status;
    }

    bool ReplayRepository::RetryFailedReplayUploads(sqlite::Connection& db) {
        if (!db.IsOpen()) return false;

        const char* sql = "UPDATE ReplayUploads SET state = 'pending', next_attempt_at = 0, last_error = NULL WHERE state = 'failed';";
        try {
            db.Execute(sql);
            return true;
        } catch (...) {
            return false;
        }
    }

    std::optional<ReplayMatchInfo> ReplayRepository::QueryMatchReplayInfo(sqlite::Connection& db, const std::string& matchGuid) {
        if (matchGuid.empty() || !db.IsOpen()) return std::nullopt;
        try {
            sqlite::Statement stmt(db, R"(
                SELECT match_guid, playlist_id, gamemode, win, result_pending
                FROM Matches WHERE match_guid = ?1 COLLATE NOCASE LIMIT 2;
            )");
            stmt.Bind(1, matchGuid);
            if (!stmt.Step()) return std::nullopt;
            ReplayMatchInfo info;
            info.matchGuid = stmt.Get<std::string>(0);
            if (stmt.IsNull(1)) {
                const auto mode = stmt.Get<std::string>(2);
                if (PlaylistMetadata::FindRatingMode(mode)) info.ranked = PlaylistMetadata::IsRankedMode(mode);
            } else if (const auto* playlist = PlaylistMetadata::Find(stmt.Get<int>(1))) {
                info.ranked = playlist->playlistClass == PlaylistMetadata::PlaylistClass::Ranked;
            }
            if (!stmt.Get<bool>(4)) info.win = stmt.Get<std::optional<bool>>(3);
            // Imported matches for different accounts can disagree on the outcome.
            if (stmt.Step()) return std::nullopt;
            return info;
        } catch (...) {
            return std::nullopt;
        }
    }

    bool ReplayRepository::SetReplayMatchGuid(sqlite::Connection& db, int64_t id, const std::string& matchGuid) {
        if (!db.IsOpen()) return false;
        try {
            sqlite::Statement stmt(db, "UPDATE ReplayUploads SET match_guid = NULLIF(?2, '') WHERE id = ?1 AND state = 'pending';");
            stmt.Bind(1, id);
            stmt.Bind(2, matchGuid);
            stmt.Execute();
            return db.Changes() > 0;
        } catch (...) {
            return false;
        }
    }

    std::vector<ReplayAnalysisTarget> ReplayRepository::ListReplaysNeedingAnalysis(sqlite::Connection& db, int version, int limit, int64_t beforeId) {
        std::vector<ReplayAnalysisTarget> out;
        if (!db.IsOpen()) return out;
        sqlite::Statement stmt(db, "SELECT id, file_path, analysis_version FROM ReplayUploads WHERE analysis_version < ?1 AND (?3 = 0 OR id < ?3) ORDER BY id DESC LIMIT ?2;");
        stmt.Bind(1, version);
        stmt.Bind(2, limit);
        stmt.Bind(3, beforeId);
        while (stmt.Step())
            out.push_back({stmt.Get<int64_t>(0), stmt.Get<std::string>(1), stmt.Get<int>(2)});
        return out;
    }

    bool ReplayRepository::MarkReplayAnalyzed(sqlite::Connection& db, int64_t id, int version, const std::string& matchGuid) {
        if (!db.IsOpen()) return false;
        sqlite::Statement stmt(db, R"(
            UPDATE ReplayUploads SET analysis_version = ?2,
                match_guid = CASE WHEN ?3 = '' OR match_guid = ?3 COLLATE NOCASE THEN match_guid ELSE ?3 END
            WHERE id = ?1;
        )");
        stmt.Bind(1, id);
        stmt.Bind(2, version);
        stmt.Bind(3, matchGuid);
        stmt.Execute();
        return db.Changes() > 0;
    }

    bool ReplayRepository::HasMatchAnalytics(sqlite::Connection& db, const std::string& matchGuid) {
        if (!db.IsOpen() || matchGuid.empty()) return false;
        sqlite::Statement stmt(db, R"(
            SELECT 1 FROM MatchAnalytics a JOIN Matches m ON m.id = a.match_id
            WHERE m.match_guid = ?1 COLLATE NOCASE LIMIT 1;
        )");
        stmt.Bind(1, matchGuid);
        return stmt.Step();
    }

} // namespace database::repository
