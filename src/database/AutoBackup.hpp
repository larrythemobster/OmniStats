#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

// Weekly copies of the database, kept in a backups folder beside it.
namespace database::AutoBackup {
    struct Entry {
        std::string name;
        int64_t createdAtUnix = 0;
        uintmax_t bytes = 0;
        // the history that a restore replaced
        bool replaced = false;
    };

    struct RestoreResult {
        bool ok = false;
        std::string error;
    };

    // newest first
    std::vector<Entry> List(const std::string& dbPath);
    // Skips copies that are damaged or were made by a newer version.
    std::optional<Entry> NewestUsable(const std::string& dbPath);
    // Throws when the new copy is damaged, and keeps the older ones.
    bool RunIfDue(const std::string& dbPath);
    void DeleteAll(const std::string& dbPath);

    // The database must be closed. The current one is kept as a replaced entry.
    RestoreResult Restore(const std::string& dbPath, const std::string& name);
    bool RequestRestore(const std::string& dbPath, const std::string& name);
    std::optional<RestoreResult> ApplyRequestedRestore(const std::string& dbPath);
}
