#include <gtest/gtest.h>
#include "TempDirectory.hpp"
#include "database/DatabaseManager.hpp"
#include "database/repository/MatchRatingAttributions.hpp"
#include "database/sqlite/Connection.hpp"
#include "utils/Storage.hpp"

#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <nlohmann/json.hpp>
#include <system_error>
#include <windows.h>

namespace {
    class ExportFailureTest : public ::testing::Test {
      protected:
        void SetUp() override {
            previousDataDirectory = Storage::GetDataDirectory();
            Storage::SetDataDirectoryOverride(directory.path.string() + "\\");
            db = std::make_unique<DatabaseManager>();
            ASSERT_TRUE(db->Initialize(":memory:"));
            ASSERT_EQ(sqlite3_exec(db->GetRawDb(),
                                   "INSERT INTO Matches (match_guid) VALUES ('export-failure');",
                                   nullptr, nullptr, nullptr),
                      SQLITE_OK);
        }

        void TearDown() override {
            if (db) sqlite3_set_authorizer(db->GetRawDb(), nullptr, nullptr);
            if (lockedFile != INVALID_HANDLE_VALUE) CloseHandle(lockedFile);
            db.reset();
            Storage::SetDataDirectoryOverride(previousDataDirectory);
        }

        TempDirectory directory;
        std::string previousDataDirectory;
        std::unique_ptr<DatabaseManager> db;
        HANDLE lockedFile = INVALID_HANDLE_VALUE;
    };

    class ExportOutputFailureTest : public ExportFailureTest,
                                    public ::testing::WithParamInterface<const char*> {};

    TEST_P(ExportOutputFailureTest, RejectsAnUnwritableRequiredOutput) {
        std::string exportPath;
        std::string error;
        struct Context {
            const std::string& exportPath;
            const char* filename;
            bool attempted = false;
            std::error_code creationError;
        } context{exportPath, GetParam()};
        ASSERT_EQ(sqlite3_set_authorizer(
                      db->GetRawDb(),
                      [](void* data, int action, const char* table, const char*, const char*, const char*) {
                          auto& context = *static_cast<Context*>(data);
                          if (action == SQLITE_READ && table && std::strcmp(table, "Matches") == 0 && !context.attempted) {
                              context.attempted = true;
                              std::filesystem::create_directory(
                                  std::filesystem::path(context.exportPath) / context.filename,
                                  context.creationError);
                          }
                          return SQLITE_OK;
                      },
                      &context),
                  SQLITE_OK);

        const bool result = db->ExportLocalData(LocalDataExport::Full, exportPath, error);

        ASSERT_TRUE(context.attempted);
        ASSERT_FALSE(context.creationError) << context.creationError.message();
        EXPECT_FALSE(result);
        EXPECT_FALSE(error.empty());
    }

    INSTANTIATE_TEST_SUITE_P(
        RequiredOutputs, ExportOutputFailureTest,
        ::testing::Values("sessions.csv", "sessions.json", "replay_uploads.csv",
                          "replay_uploads.json", "tracked_accounts.json", "player_notes.json"));

    class ExportQueryFailureTest : public ExportFailureTest,
                                   public ::testing::WithParamInterface<const char*> {};

    TEST_P(ExportQueryFailureTest, RejectsAnUnreadableDataSet) {
        struct Context {
            const char* table;
            bool denied = false;
        } context{GetParam()};
        ASSERT_EQ(sqlite3_set_authorizer(
                      db->GetRawDb(),
                      [](void* data, int action, const char* table, const char*, const char*, const char*) {
                          auto& context = *static_cast<Context*>(data);
                          if (action == SQLITE_READ && table && std::strcmp(table, context.table) == 0) {
                              context.denied = true;
                              return SQLITE_DENY;
                          }
                          return SQLITE_OK;
                      },
                      &context),
                  SQLITE_OK);

        std::string exportPath;
        std::string error;
        const bool result = db->ExportLocalData(LocalDataExport::Full, exportPath, error);

        ASSERT_TRUE(context.denied);
        EXPECT_FALSE(result);
        EXPECT_FALSE(error.empty());
    }

    INSTANTIATE_TEST_SUITE_P(
        RequiredDataSets, ExportQueryFailureTest,
        ::testing::Values("MatchLocalStats", "MatchPlayerStats", "MatchAnalytics", "MatchPlayers",
                          "Sessions", "ReplayUploads", "TrackedAccountRanks", "TrackedAccounts", "PlayerNotes"));

    TEST_F(ExportFailureTest, RejectsAWriteFailureWhenClosingAnOutput) {
        std::string exportPath;
        std::string error;
        struct Context {
            const std::string& exportPath;
            HANDLE& lockedFile;
            bool attempted = false;
            DWORD lockError = ERROR_SUCCESS;
            OVERLAPPED overlap{};
        } context{exportPath, lockedFile};
        ASSERT_EQ(sqlite3_set_authorizer(
                      db->GetRawDb(),
                      [](void* data, int action, const char* table, const char*, const char*, const char*) {
                          auto& context = *static_cast<Context*>(data);
                          if (action == SQLITE_READ && table && std::strcmp(table, "Matches") == 0 && !context.attempted) {
                              context.attempted = true;
                              const auto path = std::filesystem::path(context.exportPath) / "matches.csv";
                              context.lockedFile = CreateFileW(
                                  path.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                  nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
                              if (context.lockedFile == INVALID_HANDLE_VALUE ||
                                  !LockFileEx(context.lockedFile, LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY,
                                              0, MAXDWORD, MAXDWORD, &context.overlap)) {
                                  context.lockError = GetLastError();
                              }
                          }
                          return SQLITE_OK;
                      },
                      &context),
                  SQLITE_OK);

        const bool result = db->ExportLocalData(LocalDataExport::Full, exportPath, error);

        ASSERT_TRUE(context.attempted);
        ASSERT_EQ(context.lockError, ERROR_SUCCESS);
        EXPECT_FALSE(result);
        EXPECT_FALSE(error.empty());
    }

    TEST_F(ExportFailureTest, MatchesOnlyNeverReusesPrivateExportFiles) {
        std::string first, second, error;
        ASSERT_TRUE(db->ExportLocalData(LocalDataExport::Full, first, error)) << error;
        ASSERT_TRUE(db->ExportLocalData(LocalDataExport::Matches, second, error)) << error;
        EXPECT_NE(first, second);
        EXPECT_TRUE(std::filesystem::exists(second + "matches.json"));
        for (const char* file : {"replay_uploads.json", "replay_uploads.csv", "player_notes.json", "player_tags.csv", "tracked_accounts.json"}) {
            EXPECT_TRUE(std::filesystem::exists(first + file));
            EXPECT_FALSE(std::filesystem::exists(second + file));
        }
    }

    TEST_F(ExportFailureTest, DatabaseBackupOpensWithOriginalMatchAndWithoutLaterWrites) {
        std::string path, error;
        ASSERT_TRUE(db->ExportLocalData(LocalDataExport::Backup, path, error)) << error;
        ASSERT_EQ(sqlite3_exec(db->GetRawDb(), "DELETE FROM Matches;", nullptr, nullptr, nullptr), SQLITE_OK);
        auto restored = database::sqlite::Connection::OpenReadOnly(path + "omnistats.db");
        sqlite3_stmt* stmt = nullptr;
        ASSERT_EQ(sqlite3_prepare_v2(restored.Handle(), "SELECT match_guid FROM Matches;", -1, &stmt, nullptr), SQLITE_OK);
        EXPECT_EQ(sqlite3_step(stmt), SQLITE_ROW);
        EXPECT_STREQ(reinterpret_cast<const char*>(sqlite3_column_text(stmt, 0)), "export-failure");
        sqlite3_finalize(stmt);
    }

    TEST_F(ExportFailureTest, TypedRatingsRoundTripFromJsonAndCsv) {
        using namespace database::repository;
        ASSERT_EQ(sqlite3_exec(db->GetRawDb(), R"(
            UPDATE Matches SET timestamp='2026-01-01 10:00:00', win=0 WHERE id=1;
            INSERT INTO Matches (id, timestamp, match_guid, win, result_pending, rating_generation, rating_owner, rating_order)
            VALUES (2, '2026-01-01 11:00:00', 'native-open', NULL, 1, 'generation', 'Steam|export', 1),
                   (3, '2026-01-01 12:00:00', 'native-covered', 1, 0, 'generation', 'Steam|export', 2);
            INSERT INTO MatchPlayers (id, match_id, primary_id, name, mmr, mmr_estimated)
            VALUES (1, 1, 'Steam|export', 'Legacy', 1000, 1),
                   (4, 1, 'Steam|older', 'Raw unknown', -5, 0),
                   (2, 2, 'Steam|export', 'Pending', 1100, 1),
                   (3, 3, 'Steam|export', 'Covered', 1110, 0);
        )",
                               nullptr, nullptr, nullptr),
                  SQLITE_OK);
        database::sqlite::Connection conn(db->GetRawDb(), false);
        MatchRatingAttributions ratings(conn);
        ratings.Insert(2, {.ratingKey = "2v2", .segment = "open", .ordinal = 1, .coverage = RatingCoverage::Open, .pre = {RatingSideState::Estimated, 1100, RatingEvidence{.source = "Tracker", .receivedAtMs = 1000}}});
        ratings.Insert(3, {.ratingKey = "2v2", .segment = "covered", .ordinal = 1, .coverage = RatingCoverage::Covered, .post = {RatingSideState::Observed, 1120, RatingEvidence{"Tracker", 3000, 42, "2v2", 2000, 2500}}});

        std::string exportPath, error;
        ASSERT_TRUE(db->ExportLocalData(LocalDataExport::Full, exportPath, error)) << error;
        std::ifstream json(exportPath + "matches.json");
        const auto bundle = nlohmann::json::parse(json);
        ASSERT_EQ(bundle.at("format_version"), 2);
        const auto& matches = bundle.at("matches");
        ASSERT_EQ(matches.size(), 3u);
        const auto& oldPlayer = matches.at(0).at("players").at(0);
        EXPECT_EQ(oldPlayer.at("legacy_mmr"), 1000);
        EXPECT_TRUE(oldPlayer.at("legacy_mmr_estimated").get<bool>());
        EXPECT_EQ(oldPlayer.at("rating").at("post").at("status"), "legacy");
        const auto& pending = matches.at(1);
        EXPECT_TRUE(pending.at("win").is_null());
        EXPECT_TRUE(pending.at("result_pending").get<bool>());
        EXPECT_EQ(pending.at("rating_generation"), "generation");
        const auto& open = pending.at("players").at(0).at("rating");
        EXPECT_EQ(open.at("pre").at("status"), "estimated");
        EXPECT_EQ(open.at("post").at("status"), "pending");
        EXPECT_TRUE(open.at("post").at("mmr").is_null());
        const auto& covered = matches.at(2).at("players").at(0).at("rating");
        EXPECT_EQ(covered.at("post").at("status"), "observed");
        EXPECT_EQ(covered.at("post").at("mmr"), 1120);
        EXPECT_EQ(covered.at("post").at("evidence").at("count"), 42);

        std::ifstream csv(exportPath + "match_players.csv");
        std::string line;
        for (int n = 0; n != 5; ++n) {
            ASSERT_TRUE(std::getline(csv, line));
            if (n == 2) EXPECT_NE(line.find(",-5,0,"), std::string::npos);
        }
        std::vector<std::string> columns(1);
        bool quoted = false;
        for (size_t i = 0; i < line.size(); ++i) {
            const char c = line[i];
            if (c == '"' && quoted && i + 1 < line.size() && line[i + 1] == '"') {
                columns.back() += c;
                ++i;
            } else if (c == '"') {
                quoted = !quoted;
            } else if (c == ',' && !quoted) {
                columns.emplace_back();
            } else {
                columns.back() += c;
            }
        }
        ASSERT_FALSE(quoted);
        ASSERT_EQ(columns.size(), 18u);
        EXPECT_EQ(columns[14], "observed");
        EXPECT_EQ(columns[15], "1120");
        EXPECT_EQ(nlohmann::json::parse(columns[16]), covered.at("post").at("evidence"));
        EXPECT_EQ(columns[17], "2");

        std::ifstream matchCsv(exportPath + "matches.csv");
        for (int n = 0; n != 3; ++n)
            ASSERT_TRUE(std::getline(matchCsv, line));
        EXPECT_NE(line.find(",0,0,,native-open,"), std::string::npos);
        EXPECT_NE(line.find(",1,,generation,Steam|export,1,2"), std::string::npos);
    }
} // namespace
