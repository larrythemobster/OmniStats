#include "database/AutoBackup.hpp"

#include "database/repository/Migrations.hpp"
#include "database/sqlite/Connection.hpp"
#include "database/sqlite/Statement.hpp"

#include <algorithm>
#include <chrono>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string_view>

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

        std::string Stamped(std::string_view prefix) {
            const std::time_t now = std::time(nullptr);
            std::tm local{};
            localtime_s(&local, &now);
            char stamp[32]{};
            std::strftime(stamp, sizeof(stamp), "%Y-%m-%d-%H%M%S", &local);
            return std::string(prefix) + stamp + ".db";
        }

        void Prune(const std::string& dbPath) {
            size_t weekly = 0, replaced = 0;
            for (const auto& entry : List(dbPath)) {
                const bool keep = entry.replaced ? ++replaced <= kKeepReplaced : ++weekly <= kKeepWeekly;
                std::error_code ignored;
                if (!keep) fs::remove(Directory(dbPath) / entry.name, ignored);
            }
        }

        void RequireUsable(const fs::path& path) {
            auto db = sqlite::Connection::Open(ToUtf8(path), SQLITE_OPEN_READWRITE);
            const int version = db.UserVersion();
            if (version > repository::Migrations::LatestVersion()) throw std::runtime_error("it was made by a newer version of OmniStats");
            sqlite::Statement tables(db, "SELECT 1 FROM sqlite_master WHERE type = 'table' AND name = 'Matches';");
            if (!tables.Step()) throw std::runtime_error("it is not an OmniStats database");
            sqlite::Statement check(db, "PRAGMA quick_check(1);");
            if (!check.Step() || check.Get<std::string>(0) != "ok") throw std::runtime_error("the backup is damaged");
        }
    }

    std::vector<Entry> List(const std::string& dbPath) {
        std::vector<Entry> entries;
        std::error_code ec;
        for (const auto& file : fs::directory_iterator(Directory(dbPath), ec)) {
            const auto name = ToUtf8(file.path().filename());
            const bool replaced = name.starts_with(kReplacedPrefix);
            if (!name.ends_with(".db") || (!replaced && !name.starts_with(kWeeklyPrefix))) continue;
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
                RequireUsable(Directory(dbPath) / FromUtf8(entry.name));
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
        fs::create_directories(Directory(dbPath));
        const auto copy = Directory(dbPath) / Stamped(kWeeklyPrefix);
        repository::Migrations::WriteBackup(source, copy);
        try {
            RequireUsable(copy);
        } catch (...) {
            std::error_code ignored;
            fs::remove(copy, ignored);
            throw;
        }
        Prune(dbPath);
        return true;
    }

    void DeleteAll(const std::string& dbPath) {
        for (const auto& entry : List(dbPath)) {
            std::error_code ignored;
            fs::remove(Directory(dbPath) / entry.name, ignored);
        }
    }

    RestoreResult Restore(const std::string& dbPath, const std::string& name) {
        const auto directory = Directory(dbPath);
        const auto active = FromUtf8(dbPath);
        const auto backup = directory / FromUtf8(name).filename();
        auto incoming = active;
        incoming += ".restore";
        try {
            RequireUsable(backup);
            fs::copy_file(backup, incoming, fs::copy_options::overwrite_existing);
            if (fs::exists(active)) {
                const auto kept = directory / Stamped(kReplacedPrefix);
                try {
                    auto current = sqlite::Connection::Open(dbPath, SQLITE_OPEN_READWRITE);
                    repository::Migrations::WriteBackup(current, kept);
                } catch (const sqlite::SqliteError&) {
                    // a damaged database can't be read by SQLite, so keep its raw bytes
                    fs::copy_file(active, kept, fs::copy_options::overwrite_existing);
                }
            }
            for (const char* suffix : {"-wal", "-shm"}) {
                auto side = active;
                side += suffix;
                fs::remove(side);
            }
            fs::rename(incoming, active);
        } catch (const std::exception& e) {
            std::error_code ignored;
            fs::remove(incoming, ignored);
            return {false, e.what()};
        }
        Prune(dbPath);
        return {true, {}};
    }

    bool RequestRestore(const std::string& dbPath, const std::string& name) {
        std::ofstream request(Directory(dbPath) / "restore.txt", std::ios::trunc | std::ios::binary);
        request << name;
        request.close();
        return static_cast<bool>(request);
    }

    std::optional<RestoreResult> ApplyRequestedRestore(const std::string& dbPath) {
        const auto path = Directory(dbPath) / "restore.txt";
        std::string name;
        {
            std::ifstream request(path, std::ios::binary);
            if (!request) return std::nullopt;
            std::getline(request, name);
        }
        // removed first so a failing restore can't repeat on every start
        std::error_code ignored;
        fs::remove(path, ignored);
        if (name.empty()) return std::nullopt;
        return Restore(dbPath, name);
    }
}
