#pragma once

#include "database/DatabaseTypes.hpp"
#include "database/sqlite/Connection.hpp"
#include <filesystem>
#include <string>

namespace database::repository {

    class TransferService {
      public:
        static std::string CsvEscape(const std::string& value);
        static bool ExportLocalData(sqlite::Connection& db, LocalDataExport scope, std::string& exportPath, std::string& error);
        static void DeleteLocalMatchHistory(sqlite::Connection& db);
        static DbMergeResult MergeDatabase(sqlite::Connection& db, const std::string& sourceDbPath,
                                           const std::string& activeDbPath, const std::filesystem::path& temporaryRoot = {});
    };

} // namespace database::repository
