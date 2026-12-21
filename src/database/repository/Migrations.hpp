#pragma once

#include "database/sqlite/Connection.hpp"
#include <filesystem>
#include <string>

namespace database::repository {

    class Migrations {
      public:
        static int LatestVersion();
        static void WriteBackup(sqlite::Connection& source, const std::filesystem::path& path);
        [[nodiscard]] static bool BackupBeforeUpgrade(sqlite::Connection& db, int oldVersion, std::string& error);
        static bool Migrate(sqlite::Connection& db, int currentVersion, std::string& error);
        // Backs up the file, then clears or deletes rows whose referenced parent no longer exists.
        static bool RepairForeignKeyViolations(sqlite::Connection& db, std::string& error);
        static void RepairArenaNames(sqlite::Connection& db);
        static bool HasStatsTables(sqlite::Connection& db);
        static bool HasSessionsTable(sqlite::Connection& db);
        static bool HasAnyUserTable(sqlite::Connection& db);
    };

} // namespace database::repository
