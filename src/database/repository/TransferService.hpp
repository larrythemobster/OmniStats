#pragma once

#include "database/DatabaseTypes.hpp"
#include "database/sqlite/Connection.hpp"
#include <cstdint>
#include <filesystem>
#include <string>

namespace database::repository {

    struct HistoryReview {
        int64_t matches = 0;
        int64_t sessions = 0;
        int64_t encounters = 0;
        int64_t reports = 0;
        int64_t challenges = 0;
        int64_t notes = 0;
        int64_t tags = 0;
        int64_t rankGoals = 0;
        int64_t uploads = 0;
        int64_t trackedAccounts = 0;

        bool operator==(const HistoryReview&) const = default;
    };

    class TransferService {
      public:
        static std::string CsvEscape(const std::string& value);
        static bool ExportLocalData(sqlite::Connection& db, LocalDataExport scope, std::string& exportPath, std::string& error);
        static HistoryReview ReviewLocalMatchHistory(sqlite::Connection& db);
        static void DeleteLocalMatchHistory(sqlite::Connection& db);
        static DbMergeResult MergeDatabase(sqlite::Connection& db, const std::string& sourceDbPath,
                                           const std::string& activeDbPath, const std::filesystem::path& temporaryRoot = {});
    };

} // namespace database::repository
