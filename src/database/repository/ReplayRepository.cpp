#include "ReplayRepository.hpp"
#include "core/game/PlaylistMetadata.hpp"
#include "database/sqlite/Statement.hpp"
#include "database/sqlite/Transaction.hpp"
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

        bool ValidFingerprint(const std::string& value) {
            return value.size() == 64 && value.find_first_not_of("0123456789abcdef") == std::string::npos;
        }

        bool ValidVisibility(const std::string& value) {
            return value == "private" || value == "unlisted" || value == "public";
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
            r.destinationFingerprint = stmt.Get<std::string>(13);
            r.visibility = stmt.Get<std::string>(14);
            r.keepPrivate = stmt.Get<bool>(15);
            r.lifetimeAttempts = stmt.Get<int>(16);
            return r;
        }

    } // namespace

    bool ReplayRepository::RecordDiscoveredReplay(sqlite::Connection& db, const std::string& filePath, const std::string& fileName,
                                                  const std::string& matchGuid, const std::string& initialState,
                                                  const std::string& error, const std::string& destinationFingerprint,
                                                  const std::string& visibility) {
        if (!db.IsOpen() || filePath.empty()) return false;
        if (!destinationFingerprint.empty() && !ValidFingerprint(destinationFingerprint)) return false;
        const bool queued = initialState == "pending" || initialState == "failed" || initialState == "uploading";
        const bool validVisibility = ValidVisibility(visibility);
        const bool review = queued && (destinationFingerprint.empty() || !validVisibility);

        const char* sql = R"(
            INSERT OR IGNORE INTO ReplayUploads (file_path, file_name, match_guid, state, last_error, created_at, updated_at,
                                                 destination_fingerprint, visibility)
            VALUES (?1, ?2, NULLIF(?3, ''), ?4, NULLIF(?5, ''), ?6, ?6, ?7, ?8);
        )";

        try {
            sqlite::Statement stmt(db, sql);
            stmt.Bind(1, filePath);
            stmt.Bind(2, fileName);
            stmt.Bind(3, matchGuid);
            stmt.Bind(4, review ? "review" : initialState.c_str());
            stmt.Bind(5, error);
            stmt.Bind(6, NowUnix());
            stmt.Bind(7, destinationFingerprint);
            stmt.Bind(8, validVisibility ? visibility.c_str() : "");
            stmt.Execute();
            return db.Changes() > 0;
        } catch (...) {
            return false;
        }
    }

    bool ReplayRepository::UpdateReplayUploadState(sqlite::Connection& db, int64_t id, const std::string& state, int attempts,
                                                   int64_t nextAttemptAt, int lastHttpStatus, const std::string& lastError,
                                                   const std::string& ballchasingId, const std::string& ballchasingUrl,
                                                   const std::string& cooldownReason) {
        if (!db.IsOpen() || id <= 0) return false;

        const char* sql =
            "UPDATE ReplayUploads SET state = ?1, attempts = ?2, next_attempt_at = ?3, last_http_status = ?4, "
            "last_error = NULLIF(?5, ''), ballchasing_id = COALESCE(NULLIF(?6, ''), ballchasing_id), "
            "ballchasing_url = COALESCE(NULLIF(?7, ''), ballchasing_url), updated_at = ?8, "
            "lifetime_attempts = MAX(lifetime_attempts, ?2) WHERE id = ?9 AND state IN ('pending', 'uploading');";

        try {
            std::optional<sqlite::Transaction> tx;
            if (!cooldownReason.empty()) {
                tx.emplace(db, sqlite::TransactionType::Immediate);
                // A provider wait covers the account, including files discovered after this request.
                sqlite::Statement wait(db, R"(
                    INSERT INTO ReplayUploadCooldowns (destination_fingerprint, retry_at, reason)
                    SELECT destination_fingerprint, ?2, ?3 FROM ReplayUploads WHERE id = ?1
                    ON CONFLICT(destination_fingerprint) DO UPDATE SET retry_at = excluded.retry_at, reason = excluded.reason
                    WHERE retry_at < excluded.retry_at;
                )");
                wait.Bind(1, id);
                wait.Bind(2, nextAttemptAt);
                wait.Bind(3, cooldownReason);
                wait.Execute();
            }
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
            if (!db.Changes()) return false;
            if (tx) tx->Commit();
            return true;
        } catch (...) {
            return false;
        }
    }

    bool ReplayRepository::SetReplayUploading(sqlite::Connection& db, const ReplayUploadRecord& record) {
        if (!db.IsOpen() || !ValidFingerprint(record.destinationFingerprint) || !ValidVisibility(record.visibility)) return false;
        try {
            // The batch may predate a review decision or a cooldown on an earlier file.
            sqlite::Statement stmt(db, R"(
                UPDATE ReplayUploads SET state = 'uploading', updated_at = ?1, visibility = ?4, lifetime_attempts = lifetime_attempts + 1
                WHERE id = ?2 AND state = 'pending' AND next_attempt_at <= ?1
                  AND destination_fingerprint = ?3 AND keep_private = ?5
                  AND (visibility = ?4 OR (?4 = 'private' AND visibility IN ('public', 'unlisted'))
                                      OR (?4 = 'unlisted' AND visibility = 'public'))
                  AND NOT EXISTS (SELECT 1 FROM ReplayUploadCooldowns WHERE destination_fingerprint = ?3 AND retry_at > ?1);
            )");
            stmt.Bind(1, NowUnix());
            stmt.Bind(2, record.id);
            stmt.Bind(3, record.destinationFingerprint);
            stmt.Bind(4, record.visibility);
            stmt.Bind(5, record.keepPrivate);
            stmt.Execute();
            return db.Changes() > 0;
        } catch (const sqlite::SqliteError&) {
            return false;
        }
    }

    bool ReplayRepository::PauseReplayUploadsForReview(sqlite::Connection& db, const std::string& destinationFingerprint,
                                                       const std::string& visibility) {
        if (!db.IsOpen()) return false;
        try {
            sqlite::Statement stmt(db, R"(
                UPDATE ReplayUploads SET state = 'review', updated_at = ?1
                WHERE state IN ('pending', 'failed') AND (
                    ?2 = '' OR destination_fingerprint <> ?2 OR visibility NOT IN ('private', 'unlisted', 'public')
                    OR ?3 NOT IN ('private', 'unlisted', 'public')
                    OR (keep_private = 0 AND ((?3 = 'public' AND visibility <> 'public')
                                         OR (?3 = 'unlisted' AND visibility = 'private')))
                );
            )");
            stmt.Bind(1, NowUnix());
            stmt.Bind(2, destinationFingerprint);
            stmt.Bind(3, visibility);
            stmt.Execute();
            return true;
        } catch (const sqlite::SqliteError&) {
            return false;
        }
    }

    bool ReplayRepository::ResolveReplayReview(sqlite::Connection& db, int64_t id, const std::string& destinationFingerprint) {
        if (!db.IsOpen() || id <= 0) return false;
        const bool discard = destinationFingerprint.empty();
        if (!discard && !ValidFingerprint(destinationFingerprint)) return false;
        try {
            // Keep the row so a later scan cannot put a discarded file back into the queue.
            sqlite::Statement stmt(db, discard ? R"(
                UPDATE ReplayUploads SET state = 'skipped', updated_at = ?1, next_attempt_at = 0, last_error = 'Upload discarded'
                WHERE id = ?2 AND state = 'review';
            )"
                                               : R"(
                UPDATE ReplayUploads SET state = 'pending', updated_at = ?1, destination_fingerprint = ?3,
                    visibility = 'private', keep_private = 1, attempts = 0, last_error = NULL, last_http_status = 0,
                    next_attempt_at = CASE WHEN destination_fingerprint IN ('', ?3) AND next_attempt_at > ?1
                                           THEN next_attempt_at ELSE 0 END
                WHERE id = ?2 AND state = 'review';
            )");
            stmt.Bind(1, NowUnix());
            stmt.Bind(2, id);
            if (!discard) stmt.Bind(3, destinationFingerprint);
            stmt.Execute();
            return db.Changes() > 0;
        } catch (const sqlite::SqliteError&) {
            return false;
        }
    }

    bool ReplayRepository::RecoverStuckUploadingReplays(sqlite::Connection& db) {
        if (!db.IsOpen()) return false;

        const char* sql =
            "UPDATE ReplayUploads SET state = CASE WHEN destination_fingerprint = '' OR visibility NOT IN ('private', 'unlisted', 'public') "
            "THEN 'review' ELSE 'pending' END, updated_at = ?1 WHERE state = 'uploading';";

        try {
            const auto now = NowUnix();
            sqlite::Statement stmt(db, sql);
            stmt.Bind(1, now);
            stmt.Execute();
            sqlite::Statement prune(db, "DELETE FROM ReplayUploadCooldowns WHERE retry_at <= ?1;");
            prune.Bind(1, now);
            prune.Execute();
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
            "last_http_status, COALESCE(last_error, ''), COALESCE(ballchasing_id, ''), COALESCE(ballchasing_url, ''), created_at, updated_at, "
            "destination_fingerprint, visibility, keep_private, lifetime_attempts "
            "FROM ReplayUploads WHERE state = 'pending' AND next_attempt_at <= ?1 AND destination_fingerprint <> '' "
            "AND NOT EXISTS (SELECT 1 FROM ReplayUploadCooldowns c WHERE c.destination_fingerprint = ReplayUploads.destination_fingerprint "
            "AND c.retry_at > ?1) "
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
            "last_http_status, COALESCE(last_error, ''), COALESCE(ballchasing_id, ''), COALESCE(ballchasing_url, ''), created_at, updated_at, "
            "destination_fingerprint, visibility, keep_private, lifetime_attempts FROM ReplayUploads WHERE file_path = ?1 LIMIT 1;";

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

    ReplayUploadStatus ReplayRepository::GetReplayUploadStatus(sqlite::Connection& db, const std::string& destinationFingerprint) {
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

        const char* sql = R"(
            WITH queue AS (
                SELECT COUNT(*) FILTER (WHERE state IN ('done', 'duplicate') AND updated_at >= ?1) AS uploaded,
                       COUNT(*) FILTER (WHERE state = 'pending' AND (attempts > 0 OR next_attempt_at > 0)) AS retrying,
                       COUNT(*) FILTER (WHERE state = 'failed') AS failed,
                       COUNT(*) AS total, COUNT(*) FILTER (WHERE state = 'review') AS review,
                       MIN(id) FILTER (WHERE state = 'review') AS review_id
                FROM ReplayUploads
            )
            SELECT q.*, r.file_name, r.visibility, c.retry_at, c.reason
            FROM queue q LEFT JOIN ReplayUploads r ON r.id = q.review_id
            LEFT JOIN ReplayUploadCooldowns c ON c.destination_fingerprint = ?2 AND c.retry_at > ?3;
        )";

        try {
            sqlite::Statement stmt(db, sql);
            stmt.Bind(1, startOfToday);
            stmt.Bind(2, destinationFingerprint);
            stmt.Bind(3, NowUnix());
            if (stmt.Step()) {
                status.uploadedToday = stmt.Get<int>(0);
                status.retrying = stmt.Get<int>(1);
                status.failed = stmt.Get<int>(2);
                status.total = stmt.Get<int>(3);
                status.review = stmt.Get<int>(4);
                status.reviewId = stmt.Get<int64_t>(5);
                status.reviewFileName = stmt.Get<std::string>(6);
                status.reviewVisibility = stmt.Get<std::string>(7);
                status.retryAt = stmt.Get<int64_t>(8);
                status.retryReason = stmt.Get<std::string>(9);
            }
        } catch (...) {
        }
        return status;
    }

    bool ReplayRepository::RetryFailedReplayUploads(sqlite::Connection& db) {
        if (!db.IsOpen()) return false;

        const char* sql = R"(
            UPDATE ReplayUploads SET state = CASE WHEN destination_fingerprint = '' OR visibility NOT IN ('private', 'unlisted', 'public')
                                                  THEN 'review' ELSE 'pending' END,
                attempts = 0, next_attempt_at = CASE WHEN next_attempt_at > ?1 THEN next_attempt_at ELSE 0 END,
                updated_at = ?1, last_error = NULL, last_http_status = 0
            WHERE state = 'failed';
        )";
        try {
            sqlite::Statement stmt(db, sql);
            stmt.Bind(1, NowUnix());
            stmt.Execute();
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
