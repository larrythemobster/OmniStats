#include "database/AutoBackup.hpp"

#include "database/DatabaseDetail.hpp"
#include "database/repository/Migrations.hpp"
#include "database/sqlite/Connection.hpp"
#include "database/sqlite/Statement.hpp"
#include "utils/Storage.hpp"

#include <algorithm>
#include <chrono>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string_view>
#include <system_error>
#include <windows.h>

namespace fs = std::filesystem;

namespace database::AutoBackup {
    namespace {
        constexpr int64_t kIntervalSeconds = 7 * 86400;
        constexpr std::string_view kWeeklyPrefix = "omnistats-";
        constexpr std::string_view kReplacedPrefix = "before-restore-";
        constexpr size_t kKeepWeekly = 4;
        constexpr size_t kKeepReplaced = 2;

        fs::path FromUtf8(std::string_view text) {
            return fs::path(std::u8string(text.begin(), text.end()));
        }

        std::string ToUtf8(const fs::path& path) {
            const auto text = path.u8string();
            return {text.begin(), text.end()};
        }

        fs::path Directory(const std::string& dbPath) {
            return FromUtf8(dbPath).parent_path() / "backups";
        }

        bool Redirected(const fs::path& directory) {
            const DWORD attributes = GetFileAttributesW(directory.c_str());
            return attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_REPARSE_POINT);
        }

        bool Digits(std::string_view value) {
            return !value.empty() && value.find_first_not_of("0123456789") == std::string_view::npos;
        }

        bool SnapshotName(std::string_view name) {
            if (name.starts_with(kWeeklyPrefix))
                name.remove_prefix(kWeeklyPrefix.size());
            else if (name.starts_with(kReplacedPrefix))
                name.remove_prefix(kReplacedPrefix.size());
            else
                return false;
            return name.size() == 20 && name.ends_with(".db") && name[4] == '-' && name[7] == '-' && name[10] == '-' &&
                   Digits(name.substr(0, 4)) && Digits(name.substr(5, 2)) && Digits(name.substr(8, 2)) && Digits(name.substr(11, 6));
        }

        bool IsSnapshot(const fs::path& directory, const std::string& name) {
            if (!SnapshotName(name) || Redirected(directory)) return false;
            std::error_code ec;
            return fs::is_regular_file(fs::symlink_status(directory / name, ec));
        }

        // Interrupted snapshots and SQLite journals can contain the same records as a finished copy.
        bool ManagedName(std::string_view name, std::string_view database) {
            if (database == "omnistats.db" && (name == "matches.jsonl" || name == "mmr_history.jsonl")) return true;
            for (const std::string_view side : {"-wal", "-shm", "-journal"}) {
                if (name.ends_with(side)) {
                    name.remove_suffix(side.size());
                    break;
                }
            }
            const auto temp = name.rfind(".tmp-");
            if (temp != name.npos && Digits(name.substr(temp + 5))) name = name.substr(0, temp);
            if (database.empty()) return SnapshotName(name);
            if (!name.starts_with(database)) return false;
            name.remove_prefix(database.size());
            if (name == ".restore") return true;
            for (const std::string_view prefix : {".bak-v", ".bak-fk-", ".restore-"}) {
                if (name.starts_with(prefix)) return Digits(name.substr(prefix.size()));
            }
            return false;
        }

        std::string Nonce() {
            uint64_t suffix;
            sqlite3_randomness(sizeof(suffix), &suffix);
            return std::to_string(suffix);
        }

        fs::path Stamped(const fs::path& directory, std::string_view prefix) {
            // A second restore in the same second must not overwrite its own source.
            for (std::time_t now = std::time(nullptr);; ++now) {
                std::tm local{};
                localtime_s(&local, &now);
                char stamp[32]{};
                std::strftime(stamp, sizeof(stamp), "%Y-%m-%d-%H%M%S", &local);
                auto path = directory / (std::string(prefix) + stamp + ".db");
                if (!fs::exists(fs::symlink_status(path))) return path;
            }
        }

        void Prune(const std::string& dbPath) {
            size_t weekly = 0, replaced = 0;
            for (const auto& entry : List(dbPath)) {
                const bool keep = entry.replaced ? ++replaced <= kKeepReplaced : ++weekly <= kKeepWeekly;
                std::error_code ignored;
                if (!keep) fs::remove(Directory(dbPath) / entry.name, ignored);
            }
        }

        struct NeedsNewer : std::runtime_error {
            explicit NeedsNewer(int version)
                : std::runtime_error("Needs newer OmniStats. Update OmniStats to open database version " + std::to_string(version)) {}
        };

        int SupportedVersion(sqlite::Connection& db) {
            const int version = db.UserVersion();
            if (version > repository::Migrations::LatestVersion()) throw NeedsNewer(version);
            return version;
        }

        // Only run on a new copy. Migrate validates all required tables and columns even at the latest version.
        void PrepareCopy(const fs::path& path) {
            auto db = sqlite::Connection::Open(ToUtf8(path), SQLITE_OPEN_READWRITE);
            const int version = SupportedVersion(db);
            if (!db.TableExists("Matches") || !db.TableExists("MatchPlayers"))
                throw std::runtime_error("This is not an OmniStats backup");
            // Only the database file moves into place. Do not publish a migration that still depends on a WAL.
            {
                sqlite::Statement journal(db, "PRAGMA journal_mode=DELETE;");
                if (!journal.Step() || journal.Get<std::string>(0) != "delete")
                    throw std::runtime_error("Could not prepare a standalone copy of the backup");
            }
            db.Execute("PRAGMA foreign_keys=ON;");
            std::string error;
            if (!repository::Migrations::Migrate(db, version, error)) throw std::runtime_error(error);
            sqlite::Statement check(db, "PRAGMA integrity_check(1);");
            if (!check.Step() || check.Get<std::string>(0) != "ok") throw std::runtime_error("The backup is damaged");
            sqlite::Statement keys(db, "PRAGMA foreign_key_check;");
            if (keys.Step()) throw std::runtime_error("The backup has broken links in " + keys.Get<std::string>(0));
        }

        struct Incoming {
            fs::path path;

            Incoming(const fs::path& active, const fs::path& backup) : path(active) {
                path += ".restore-" + Nonce();
                auto source = sqlite::Connection::OpenReadOnly(ToUtf8(backup));
                SupportedVersion(source);
                repository::Migrations::WriteBackup(source, path);
            }

            Incoming(const Incoming&) = delete;
            Incoming& operator=(const Incoming&) = delete;

            ~Incoming() {
                std::error_code ignored;
                fs::remove(path, ignored);
                for (const char* suffix : {"-wal", "-shm", "-journal"}) {
                    auto side = path;
                    side += suffix;
                    fs::remove(side, ignored);
                }
            }
        };

        void PreserveCurrent(const std::string& dbPath, const fs::path& directory) {
            const auto active = FromUtf8(dbPath);
            if (fs::exists(active)) {
                const auto kept = Stamped(directory, kReplacedPrefix);
                try {
                    auto current = sqlite::Connection::Open(dbPath, SQLITE_OPEN_READWRITE);
                    SupportedVersion(current);
                    // Never unlink a WAL: a failed replacement must leave every committed game readable.
                    {
                        sqlite::Statement checkpoint(current, "PRAGMA wal_checkpoint(TRUNCATE);");
                        if (!checkpoint.Step() || checkpoint.Get<int>(0) != 0)
                            throw std::runtime_error("Close other programs using the match database and try again");
                    }
                    repository::Migrations::WriteBackup(current, kept);
                } catch (const sqlite::SqliteError& e) {
                    if (e.ErrorCode() != SQLITE_NOTADB && e.ErrorCode() != SQLITE_CORRUPT) throw;
                    fs::copy_file(active, kept);
                }
            }
            for (const char* suffix : {"-wal", "-shm", "-journal"}) {
                auto side = active;
                side += suffix;
                if (fs::exists(side)) throw std::runtime_error("The database still has a journal: " + ToUtf8(side.filename()));
            }
        }
    }

    std::vector<Entry> List(const std::string& dbPath) {
        std::vector<Entry> entries;
        const auto directory = Directory(dbPath);
        if (Redirected(directory)) return entries;
        std::error_code ec;
        for (fs::directory_iterator it(directory, ec); it != fs::directory_iterator{}; it.increment(ec)) {
            const auto& file = *it;
            const auto name = ToUtf8(file.path().filename());
            if (!SnapshotName(name) || !fs::is_regular_file(file.symlink_status(ec))) continue;
            const bool replaced = name.starts_with(kReplacedPrefix);
            std::error_code timeError, sizeError;
            const auto written = file.last_write_time(timeError);
            const auto bytes = file.file_size(sizeError);
            if (timeError || sizeError) continue;
            const auto when = std::chrono::clock_cast<std::chrono::system_clock>(written);
            entries.push_back({name, std::chrono::duration_cast<std::chrono::seconds>(when.time_since_epoch()).count(), bytes, replaced});
        }
        std::ranges::sort(entries, [](const Entry& a, const Entry& b) {
            return a.createdAtUnix != b.createdAtUnix ? a.createdAtUnix > b.createdAtUnix : a.name > b.name;
        });
        return entries;
    }

    std::optional<Entry> NewestUsable(const std::string& dbPath) {
        for (auto& entry : List(dbPath)) {
            if (entry.replaced) continue;
            try {
                const Incoming copy(FromUtf8(dbPath), Directory(dbPath) / entry.name);
                PrepareCopy(copy.path);
                return std::move(entry);
            } catch (const std::exception& e) {
                std::cerr << "[Database] Skipping backup " << entry.name << ": " << e.what() << "\n";
            }
        }
        return std::nullopt;
    }

    bool RunIfDue(const std::string& dbPath) {
        const auto entries = List(dbPath);
        const auto newest = std::ranges::find(entries, false, &Entry::replaced);
        if (newest != entries.end() && std::time(nullptr) - newest->createdAtUnix < kIntervalSeconds) return false;

        auto source = sqlite::Connection::OpenReadOnly(dbPath);
        sqlite::Statement matches(source, "SELECT EXISTS(SELECT 1 FROM Matches);");
        if (!matches.Step() || matches.Get<int>(0) == 0) return false;
        matches.Reset();
        const auto directory = Directory(dbPath);
        if (Redirected(directory)) throw std::runtime_error("The backups folder points to another location");
        fs::create_directories(directory);
        const auto copy = Stamped(directory, kWeeklyPrefix);
        repository::Migrations::WriteBackup(source, copy);
        try {
            PrepareCopy(copy);
        } catch (...) {
            std::error_code ignored;
            fs::remove(copy, ignored);
            throw;
        }
        Prune(dbPath);
        return true;
    }

    std::vector<std::string> ManagedCopies(const std::string& dbPath, std::string& error) {
        error.clear();
        std::vector<std::string> copies;
        if (DatabaseDetail::IsInMemoryDbPath(dbPath)) return copies;
        try {
            const auto active = FromUtf8(dbPath);
            const auto scan = [&](const fs::path& directory, std::string_view database) {
                for (const auto& file : fs::directory_iterator(directory)) {
                    const auto name = ToUtf8(file.path().filename());
                    if (ManagedName(name, database) && fs::is_regular_file(file.symlink_status()))
                        copies.push_back(database.empty() ? "backups/" + name : name);
                }
            };
            scan(active.has_parent_path() ? active.parent_path() : fs::path("."), ToUtf8(active.filename()));
            const auto directory = Directory(dbPath);
            if (Redirected(directory)) throw std::runtime_error("The backups folder points to another location");
            if (fs::exists(directory)) scan(directory, {});
            std::ranges::sort(copies);
        } catch (const std::exception& e) {
            error = std::string("Could not check all automatic copies: ") + e.what();
        }
        return copies;
    }

    std::string DeleteAll(const std::string& dbPath, const std::vector<std::string>* reviewed) {
        std::string error;
        const auto copies = ManagedCopies(dbPath, error);
        if (!error.empty()) return error;
        if (reviewed && *reviewed != copies) return "The list of automatic copies changed. Review the files again before deleting them.";
        if (DatabaseDetail::IsInMemoryDbPath(dbPath)) return {};
        const auto root = FromUtf8(dbPath).parent_path();
        const auto remove = [&](const std::string& relative) {
            const auto path = root / FromUtf8(relative);
            if (DeleteFileW(path.c_str())) return true;
            const auto code = GetLastError();
            if (code == ERROR_FILE_NOT_FOUND || code == ERROR_PATH_NOT_FOUND) return false;
            error += error.empty() ? "Could not remove: " : "; ";
            error += relative + " (" + std::system_category().message(code) + ")";
            return false;
        };
        remove("backups/restore.txt");
        size_t removed = 0;
        for (const auto& copy : copies) {
            if (remove(copy)) ++removed;
        }
        if (!error.empty() && removed != 0)
            error = "Removed " + std::to_string(removed) + " of " + std::to_string(copies.size()) + " automatic files. " + error;
        return error;
    }

    RestoreResult Restore(const std::string& dbPath, const std::string& name) {
        try {
            const auto directory = Directory(dbPath);
            if (!IsSnapshot(directory, name)) return {false, "Select an available automatic backup"};
            const auto active = FromUtf8(dbPath);
            const Incoming incoming(active, directory / name);
            PrepareCopy(incoming.path);
            PreserveCurrent(dbPath, directory);
            if (!MoveFileExW(incoming.path.c_str(), active.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
                throw std::system_error(GetLastError(), std::system_category(), "Could not replace the match database");
        } catch (const NeedsNewer& e) {
            return {false, e.what(), true};
        } catch (const std::exception& e) {
            return {false, e.what()};
        }
        Prune(dbPath);
        return {true, {}};
    }

    bool RequestRestore(const std::string& dbPath, const std::string& name) {
        const auto directory = Directory(dbPath);
        return IsSnapshot(directory, name) && Storage::WriteFileAtomically(directory / "restore.txt", name);
    }

    std::optional<RestoreResult> ApplyRequestedRestore(const std::string& dbPath) {
        const auto directory = Directory(dbPath);
        if (Redirected(directory)) return RestoreResult{false, "The backups folder points to another location"};
        const auto path = directory / "restore.txt";
        std::error_code ec;
        const auto status = fs::symlink_status(path, ec);
        if (status.type() == fs::file_type::not_found || ec == std::errc::no_such_file_or_directory) return std::nullopt;
        if (ec) {
            return RestoreResult{.error = "Could not check restore.txt. Close other programs and restart OmniStats. " + ec.message(),
                                 .pending = true};
        }
        if (!fs::is_regular_file(status)) return RestoreResult{false, "restore.txt is not a regular file"};
        const auto claimed = directory / ("restore.txt.claimed-" + Nonce());
        // Only the process that moved the request can apply it. A crash cannot leave a live request behind.
        if (!MoveFileExW(path.c_str(), claimed.c_str(), MOVEFILE_WRITE_THROUGH)) {
            const auto code = GetLastError();
            if (code == ERROR_FILE_NOT_FOUND || code == ERROR_PATH_NOT_FOUND) return std::nullopt;
            return RestoreResult{.error = "Restore is still pending. Close programs using restore.txt and restart OmniStats. " +
                                          std::system_category().message(code),
                                 .pending = true};
        }
        std::string name;
        {
            std::ifstream request(claimed, std::ios::binary);
            char bytes[128];
            request.read(bytes, sizeof(bytes));
            if (request.eof() && !request.bad()) name.assign(bytes, static_cast<size_t>(request.gcount()));
        }
        if (!DeleteFileW(claimed.c_str()))
            return RestoreResult{false, "Could not remove " + ToUtf8(claimed.filename()) + ". Select the backup again"};
        return Restore(dbPath, name);
    }
}
