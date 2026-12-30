#include <gtest/gtest.h>
#include "core/config/StatsApiConfig.hpp"
#include "utils/SupportBundle.hpp"
#include "utils/ZipWriter.hpp"

#include <sqlite3.h>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

namespace {

    class SupportBundleTest : public ::testing::Test {
      protected:
        void SetUp() override {
            testDir = std::filesystem::temp_directory_path() / ("omnistats_support_test_" + std::to_string(std::chrono::system_clock::now().time_since_epoch().count()));
            std::error_code ec;
            std::filesystem::create_directories(testDir, ec);
        }

        void TearDown() override {
            std::error_code ec;
            std::filesystem::remove_all(testDir, ec);
        }

        std::filesystem::path testDir;
    };

    TEST_F(SupportBundleTest, ConfigExportsOnlySupportedDiagnosticValues) {
        nlohmann::json input = {
            {"port", 49123},
            {"host", "127.0.0.1"},
            {"debug_logging", false},
            {"require_rl_focus", true},
            {"position", "top-right"},
            {"themeAccent", {1.0, 0.0, 0.0, 1.0}},
            {"ballchasing_token", "bc_token_abcdef123456"},
            {"streaming_token", "stream_fixture_key"},
            {"custom_api_key", "omni_key_9876543210"},
            {"pro_api_key", "legacy_pro_key_123"},
            {"account_device_key", "ed25519_private_key_hex"},
            {"account_device_public_id", "dev_pub_id_12345"},
            {"account_refresh_token", "refresh_secret_token_abc"},
            {"account_access_token", "access_jwt_token_xyz"},
            {"account_signed_in_name", "MyRLPlayerName"},
            {"client_uuid", "01234567-89ab-cdef-0123-456789abcdef"},
            {"last_primary_id", "steam:76561198000000000"},
            {"known_primary_ids", {"steam:76561198000000000", "epic:e123456789"}},
            {"optin_install_id", "summary-device-72"},
            {"poll_install_id", "poll-device-29"},
            {"seen_poll_ids", "survey-a,survey-b"},
            {"unrecognized_setting", true},
            {"future_preferences", {{"contact", "test@example.invalid"}}}};

        const nlohmann::json expected = {
            {"port", 49123}, {"host", "127.0.0.1"}, {"debug_logging", false}, {"require_rl_focus", true}};
        EXPECT_EQ(SupportBundle::RedactConfig(input), expected);
    }

    TEST_F(SupportBundleTest, ConfigRejectsMalformedDataAndUnexpectedTypesEvenForKnownKeys) {
        EXPECT_EQ(SupportBundle::RedactConfigString(R"({"port": 49123, "name":)"), "{}");
        EXPECT_EQ(SupportBundle::RedactConfigString(R"(["Private Person", "example-key"])"), "{}");
        EXPECT_EQ(SupportBundle::RedactConfigString(R"("private")"), "{}");
        EXPECT_EQ(SupportBundle::RedactConfigString(R"({
            "debug_logging": {"access": "test"},
            "require_rl_focus": ["TestPlayer"],
            "streaming_enabled": "test-token",
            "port": 76561198000000000,
            "streaming_port": 49123.5,
            "host": "private-host.example.invalid"
        })"),
                  "{}");
    }

    TEST_F(SupportBundleTest, LogRetainsEventsWithoutCredentialsOrLegacyClientIds) {
        const std::string rawLog =
            "[10:00:00] [Network] Connecting with Authorization: Bearer eyJhbGciOiJIUzI1NiJ9.payload.sig\n"
            "[10:00:01] [Network] Request headers include X-API-Key: super_secret_omnistats_key_123\n"
            "[10:00:02] [Telemetry] Initialized client_uuid: 44556677-8899-aabb-ccdd-eeff00112233\n"
            "[10:00:03] [Uploader] Ballchasing token: plant_token_sec_999 verified successfully.\n"
            "[10:00:04] [StatsClient] Connection error: Authorization: Basic dGVzdA==\n"
            "[Config] Failed to decrypt account_device_key=fictional-device-key\n"
            "[StatsClient] Connected to Rocket League!\n";
        EXPECT_EQ(SupportBundle::RedactLog(rawLog),
                  "[StatsClient] Connection error\n[Config] Failed to decrypt\n"
                  "[StatsClient] Connected to Rocket League!\nOther lines omitted: 4\n");
    }

    TEST_F(SupportBundleTest, RemovesUnknownScorersFromRotatedVerboseLogs) {
        const auto log = SupportBundle::RedactLog("[Event] OWN GOAL by Untracked player!\r\n[Event] GOAL SCORED!\n[Event] OWN GOAL by Second");
        EXPECT_EQ(log, "[Event] OWN GOAL!\r\n[Event] GOAL SCORED!\n[Event] OWN GOAL!");
    }

    TEST_F(SupportBundleTest, ArchiveFiltersCurrentAndRotatedLogsWithoutRelyingOnSavedAccounts) {
        std::ofstream(testDir / "config.json") << R"({
            "port": 49123,
            "streaming_enabled": true,
            "account_signed_in_name": "Fixture Player",
            "account_access_token": "fictional-access-token",
            "rocket_league_stats_api_config_path": "C:\\Users\\Private Folder\\Fixture.ini",
            "optin_install_id": "fixture-summary-id",
            "poll_install_id": "fixture-poll-id",
            "seen_poll_ids": "poll-one,poll-two",
            "unsupported_key": "private-setting"
        })";
        std::ofstream(testDir / "omnistats_log.txt", std::ios::binary)
            << "[Identity] Identified local player: Fixture Player\n"
               "[ReplayUploader] Could not analyze replay C:\\Users\\Private Folder\\Fixture.replay\n"
               "[Telemetry] Heartbeat failed (HTTP 400) optin_install_id=fixture-summary-id\n"
               "poll_install_id=fixture-poll-id seen_poll_ids=poll-one,poll-two\n";
        std::ofstream(testDir / "omnistats_log.1.txt", std::ios::binary)
            << "[Config] Failed to parse config.json: {\"pro_api_key\":\"old-secret\"}\n"
               "[Accounts] Registered local account steam:76561198000000000\n"
               "[Event] OWN GOAL by Zy!\n"
               "[Telemetry] Loaded existing client UUID: 44556677-8899-aabb-ccdd-eeff00112233\n";
        std::ofstream(testDir / "omnistats_log.5.txt", std::ios::binary)
            << "[Storage] Failed to create data directory: \\\\test-share\\Old Name\\logs\n"
               "[RmlUi] Failed to load font D:/Documents/Private Folder/font.ttf\n"
               "[TelemetryReducer] MatchCreated: old-match-guid\n"
               "[StatsClient] Connecting to https://example.invalid?token=rotated-secret";
        std::ofstream(testDir / "omnistats_log.6.txt") << "[Event] GOAL SCORED!\n";
        std::ofstream(testDir / "crash_pending.dmp") << "never export dumps";

        StatsApiConfig::CheckResult check;
        check.status = StatsApiConfig::Status::WrongPort;
        check.path = R"(C:\Users\Private Folder\Fixture.ini)";
        check.message = "Can't read Fixture Player's file at " + check.path;
        check.expectedPort = 49123;
        check.actualPort = 49124;
        const auto destination = testDir / "support.zip";
        ASSERT_TRUE(SupportBundle::WriteArchive(testDir, destination, check));

        std::ifstream in(destination, std::ios::binary);
        const std::vector<uint8_t> bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        std::vector<Core::ZipEntryInfo> entries;
        ASSERT_TRUE(Core::ReadZipEntries(bytes, entries));
        ASSERT_EQ(entries.size(), 5u);
        EXPECT_EQ(entries[0].filename, "summary.txt");
        EXPECT_NE(entries[0].data.find("Actual Port: 49124"), std::string::npos);
        EXPECT_EQ(entries[0].data.find("Private Folder"), std::string::npos);
        EXPECT_EQ(entries[0].data.find("Fixture"), std::string::npos);
        EXPECT_EQ(entries[1].filename, "config.json");
        const nlohmann::json expected = {{"port", 49123}, {"streaming_enabled", true}};
        EXPECT_EQ(nlohmann::json::parse(entries[1].data), expected);
        EXPECT_EQ(entries[2].filename, "omnistats_log.txt");
        EXPECT_EQ(entries[2].data, "[Identity] Identified local player\n[ReplayUploader] Could not analyze replay\n"
                                   "[Telemetry] Heartbeat failed\nOther lines omitted: 1\n");
        EXPECT_EQ(entries[3].filename, "omnistats_log.1.txt");
        EXPECT_EQ(entries[3].data, "[Config] Failed to parse config.json\n[Accounts] Registered local account\n"
                                   "[Event] OWN GOAL!\nOther lines omitted: 1\n");
        EXPECT_EQ(entries[4].filename, "omnistats_log.5.txt");
        EXPECT_EQ(entries[4].data, "[Storage] Failed to create data directory\n[RmlUi] Failed to load font\n"
                                   "[TelemetryReducer] MatchCreated\n[StatsClient] Connecting");
    }

    TEST_F(SupportBundleTest, ZipWriterRoundTripReadable) {
        Core::ZipWriter zip;

        const std::string helloText = "Hello, OmniStats Support!";
        const std::string emptyText = "";
        std::string largeText;
        largeText.reserve(50000);
        for (int i = 0; i < 1000; ++i) {
            largeText += "Line " + std::to_string(i) + ": Repeating payload for Deflate compression test.\n";
        }

        EXPECT_TRUE(zip.AddFile("hello.txt", helloText));
        EXPECT_TRUE(zip.AddFile("empty.dat", emptyText));
        EXPECT_TRUE(zip.AddFile("large.txt", largeText));

        const std::vector<uint8_t> zipBytes = zip.Finalize();
        EXPECT_GT(zipBytes.size(), 100u);

        std::vector<Core::ZipEntryInfo> entries;
        const bool readOk = Core::ReadZipEntries(zipBytes, entries);
        EXPECT_TRUE(readOk);
        ASSERT_EQ(entries.size(), 3u);

        EXPECT_EQ(entries[0].filename, "hello.txt");
        EXPECT_EQ(entries[0].data, helloText);
        EXPECT_EQ(entries[0].uncompressedSize, helloText.size());

        EXPECT_EQ(entries[1].filename, "empty.dat");
        EXPECT_EQ(entries[1].data, emptyText);
        EXPECT_EQ(entries[1].uncompressedSize, 0u);
        EXPECT_EQ(entries[1].compressedSize, 0u);

        EXPECT_EQ(entries[2].filename, "large.txt");
        EXPECT_EQ(entries[2].data, largeText);
        EXPECT_EQ(entries[2].uncompressedSize, largeText.size());
        EXPECT_LT(entries[2].compressedSize, entries[2].uncompressedSize);
    }

    TEST_F(SupportBundleTest, ZipWriterWriteToFileAtomic) {
        Core::ZipWriter zip;
        zip.AddFile("summary.txt", "Support diagnostics summary text");

        const std::filesystem::path destZip = testDir / "bundle.zip";
        EXPECT_TRUE(zip.WriteToFile(destZip));
        EXPECT_TRUE(std::filesystem::exists(destZip));

        std::ifstream in(destZip, std::ios::binary);
        ASSERT_TRUE(in.is_open());
        const std::vector<uint8_t> bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        in.close();

        std::vector<Core::ZipEntryInfo> entries;
        EXPECT_TRUE(Core::ReadZipEntries(bytes, entries));
        ASSERT_EQ(entries.size(), 1u);
        EXPECT_EQ(entries[0].filename, "summary.txt");
        EXPECT_EQ(entries[0].data, "Support diagnostics summary text");
    }

    TEST_F(SupportBundleTest, DatabaseSummaryReadOnlyOnTestDb) {
        const std::filesystem::path dbPath = testDir / "test.db";

        sqlite3* db = nullptr;
        ASSERT_EQ(sqlite3_open_v2(dbPath.string().c_str(), &db, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, nullptr), SQLITE_OK);

        char* errMsg = nullptr;
        const char* sql =
            "PRAGMA user_version = 42;"
            "CREATE TABLE Matches (id INTEGER PRIMARY KEY, note TEXT);"
            "CREATE TABLE SecretPlayerTable (id INTEGER PRIMARY KEY);"
            "INSERT INTO Matches VALUES (1, 'SecretPlayerA');"
            "INSERT INTO Matches VALUES (2, 'SecretPlayerB');"
            "INSERT INTO Matches VALUES (3, 'SecretPlayerC');";
        ASSERT_EQ(sqlite3_exec(db, sql, nullptr, nullptr, &errMsg), SQLITE_OK);
        sqlite3_close(db);

        const std::string summary = SupportBundle::GetDatabaseSummary(dbPath);

        EXPECT_NE(summary.find("Schema Version (user_version): 42"), std::string::npos);
        EXPECT_NE(summary.find("Matches: 3 rows"), std::string::npos);
        EXPECT_EQ(summary.find("SecretPlayer"), std::string::npos);
    }

} // namespace
