#pragma once

#include "core/state/SessionTypes.hpp"
#include "database/DatabaseTypes.hpp"
#include "database/sqlite/Connection.hpp"
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace database::repository {

    class ReplayRepository {
      public:
        static bool RecordDiscoveredReplay(sqlite::Connection& db, const std::string& filePath, const std::string& fileName,
                                           const std::string& matchGuid = "", const std::string& initialState = "pending",
                                           const std::string& error = "", const std::string& destinationFingerprint = "",
                                           const std::string& visibility = "");
        static bool UpdateReplayUploadState(sqlite::Connection& db, int64_t id, const std::string& state, int attempts,
                                            int64_t nextAttemptAt, int lastHttpStatus, const std::string& lastError,
                                            const std::string& ballchasingId = "", const std::string& ballchasingUrl = "",
                                            const std::string& cooldownReason = "");
        static bool SetReplayUploading(sqlite::Connection& db, const ReplayUploadRecord& record);
        static bool PauseReplayUploadsForReview(sqlite::Connection& db, const std::string& destinationFingerprint,
                                                const std::string& visibility);
        static bool ResolveReplayReview(sqlite::Connection& db, int64_t id, const std::string& destinationFingerprint);
        static bool RecoverStuckUploadingReplays(sqlite::Connection& db);
        static std::vector<ReplayUploadRecord> GetPendingReplayUploads(sqlite::Connection& db, int limit = 10);
        static std::optional<ReplayUploadRecord> GetReplayUploadByPath(sqlite::Connection& db, const std::string& filePath);
        static ReplayUploadStatus GetReplayUploadStatus(sqlite::Connection& db, const std::string& destinationFingerprint = "");
        static bool RetryFailedReplayUploads(sqlite::Connection& db);
        static std::optional<ReplayMatchInfo> QueryMatchReplayInfo(sqlite::Connection& db, const std::string& matchGuid);
        static bool SetReplayMatchGuid(sqlite::Connection& db, int64_t id, const std::string& matchGuid);
        // Newest first.
        static std::vector<ReplayAnalysisTarget> ListReplaysNeedingAnalysis(sqlite::Connection& db, int version, int limit, int64_t beforeId);
        static bool MarkReplayAnalyzed(sqlite::Connection& db, int64_t id, int version, const std::string& matchGuid);
        static bool HasMatchAnalytics(sqlite::Connection& db, const std::string& matchGuid);
    };

} // namespace database::repository
