#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

// Weekly and pre-restore snapshots live in backups. Upgrade and repair copies sit beside the database.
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
        bool needsNewer = false;
        // The request could not be claimed. Do not record games that a later start could overwrite.
        bool pending = false;
    };

    // Restorable snapshots, newest first.
    std::vector<Entry> List(const std::string& dbPath);
    // Skips copies that are damaged or were made by a newer version.
    std::optional<Entry> NewestUsable(const std::string& dbPath);
    // Throws when the new copy is damaged, and keeps the older ones.
    bool RunIfDue(const std::string& dbPath);
    // Paths relative to the data folder. An incomplete scan blocks deletion.
    std::vector<std::string> ManagedCopies(const std::string& dbPath, std::string& error);
    [[nodiscard]] std::string DeleteAll(const std::string& dbPath, const std::vector<std::string>* reviewed = nullptr);

    // The database must be closed. The current one is kept as a replaced entry.
    RestoreResult Restore(const std::string& dbPath, const std::string& name);
    bool RequestRestore(const std::string& dbPath, const std::string& name);
    std::optional<RestoreResult> ApplyRequestedRestore(const std::string& dbPath);
}
