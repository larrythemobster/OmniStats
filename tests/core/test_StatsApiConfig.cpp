#include <gtest/gtest.h>
#include "core/config/StatsApiConfig.hpp"
#include "updater/StatsApiRepair.hpp"
#include "../database/TempDirectory.hpp"
#include <fstream>
#include <filesystem>

class StatsApiConfigTest : public ::testing::Test {
  protected:
    void WriteFile(const std::string& content) {
        std::ofstream file(testFilePath, std::ios::binary);
        file.write(content.data(), content.size());
    }

    std::string ReadFile(const std::filesystem::path& path) {
        std::ifstream file(path, std::ios::binary);
        return std::string((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
    }

    TempDirectory temporary;
    const std::filesystem::path& tempDir = temporary.path;
    const std::filesystem::path testFilePath = tempDir / "DefaultStatsAPI.ini";
};

TEST_F(StatsApiConfigTest, VerifyValidConfig) {
    std::string content =
        "[TAGame.MatchStatsExporter_TA]\r\n"
        "PacketSendRate=30\r\n"
        "Port=49123\r\n";
    WriteFile(content);

    auto res = StatsApiConfig::VerifyConfig(testFilePath.string(), 49123);
    EXPECT_EQ(res.status, StatsApiConfig::Status::Valid);
    EXPECT_FLOAT_EQ(res.packetSendRate, 30.0f);
    EXPECT_EQ(res.actualPort, 49123);
}

TEST_F(StatsApiConfigTest, MissingSavedConfigUsesEffectiveOverrideAndNeverOffersToRepairMissingFiles) {
    const auto overridePath = tempDir / "TAStatsAPI.ini";
    std::ofstream(overridePath) << "[TAGame.MatchStatsExporter_TA]\nPacketSendRate=30\nPort=49123\n";
    const auto path = StatsApiConfig::ResolveConfigPath(testFilePath.string());
    const auto verified = StatsApiConfig::VerifyConfig(path, 49123);
    EXPECT_EQ(verified.path, overridePath.string());
    EXPECT_EQ(verified.status, StatsApiConfig::Status::Valid);
    std::filesystem::remove(overridePath);
    const auto missing = StatsApiConfig::VerifyConfig(testFilePath.string(), 49123);
    EXPECT_EQ(missing.status, StatsApiConfig::Status::NotFound);
    EXPECT_FALSE(missing.CanRepair());
}

TEST_F(StatsApiConfigTest, LegendaryInstalledResolvesRocketLeagueOnly) {
    const auto rlRoot = tempDir / "Heroic" / "rocketleague";
    const auto otherRoot = tempDir / "Heroic" / "other";
    std::filesystem::create_directories(rlRoot / "TAGame" / "Config");
    std::filesystem::create_directories(otherRoot / "TAGame" / "Config");
    std::ofstream(rlRoot / "TAGame" / "Config" / "DefaultStatsAPI.ini") << "[TAGame.MatchStatsExporter_TA]\n";
    std::ofstream(otherRoot / "TAGame" / "Config" / "DefaultStatsAPI.ini") << "[TAGame.MatchStatsExporter_TA]\n";

    const auto manifest = tempDir / "installed.json";
    std::ofstream(manifest) << R"({"Fortnite":{"app_name":"Fortnite","install_path":")" << otherRoot.generic_string()
                            << R"("},"Sugar":{"app_name":"Sugar","install_path":")" << rlRoot.generic_string() << R"("}})";

    const std::filesystem::path found = StatsApiConfig::FindConfigPathInLegendaryInstalled(manifest);
    EXPECT_TRUE(std::filesystem::equivalent(found, rlRoot / "TAGame" / "Config" / "DefaultStatsAPI.ini"));

    std::filesystem::remove(rlRoot / "TAGame" / "Config" / "DefaultStatsAPI.ini");
    EXPECT_EQ(StatsApiConfig::FindConfigPathInLegendaryInstalled(manifest), "");
    EXPECT_EQ(StatsApiConfig::FindConfigPathInLegendaryInstalled(tempDir / "missing.json"), "");
}

TEST_F(StatsApiConfigTest, VerifyDisabledPacketSendRate) {
    std::string content =
        "[TAGame.MatchStatsExporter_TA]\r\n"
        "PacketSendRate=0\r\n"
        "Port=49123\r\n";
    WriteFile(content);

    auto res = StatsApiConfig::VerifyConfig(testFilePath.string(), 49123);
    EXPECT_EQ(res.status, StatsApiConfig::Status::DisabledPacketSendRate);
}

TEST_F(StatsApiConfigTest, VerifyWrongPacketSendRate) {
    std::string content =
        "[TAGame.MatchStatsExporter_TA]\r\n"
        "PacketSendRate=10\r\n"
        "Port=49123\r\n";
    WriteFile(content);

    auto res = StatsApiConfig::VerifyConfig(testFilePath.string(), 49123);
    EXPECT_EQ(res.status, StatsApiConfig::Status::WrongPacketSendRate);
}

TEST_F(StatsApiConfigTest, VerifyMissingPacketSendRate) {
    std::string content =
        "[TAGame.MatchStatsExporter_TA]\r\n"
        "Port=49123\r\n";
    WriteFile(content);

    auto res = StatsApiConfig::VerifyConfig(testFilePath.string(), 49123);
    EXPECT_EQ(res.status, StatsApiConfig::Status::MissingPacketSendRate);
}

TEST_F(StatsApiConfigTest, VerifyMissingPort) {
    std::string content =
        "[TAGame.MatchStatsExporter_TA]\r\n"
        "PacketSendRate=30\r\n";
    WriteFile(content);

    auto res = StatsApiConfig::VerifyConfig(testFilePath.string(), 49123);
    EXPECT_EQ(res.status, StatsApiConfig::Status::MissingPort);
}

TEST_F(StatsApiConfigTest, VerifyWrongPort) {
    std::string content =
        "[TAGame.MatchStatsExporter_TA]\r\n"
        "PacketSendRate=30\r\n"
        "Port=55555\r\n";
    WriteFile(content);

    auto res = StatsApiConfig::VerifyConfig(testFilePath.string(), 49123);
    EXPECT_EQ(res.status, StatsApiConfig::Status::WrongPort);
    EXPECT_EQ(res.actualPort, 55555);
}

TEST_F(StatsApiConfigTest, VerifyWhitespaceAndCaseInsensitive) {
    std::string content =
        " [tagame.matchstatsexporter_ta] \r\n"
        " packetsendrate = 30 \r\n"
        " port = 49123 \r\n";
    WriteFile(content);

    auto res = StatsApiConfig::VerifyConfig(testFilePath.string(), 49123);
    EXPECT_EQ(res.status, StatsApiConfig::Status::Valid);
    EXPECT_FLOAT_EQ(res.packetSendRate, 30.0f);
    EXPECT_EQ(res.actualPort, 49123);
}

TEST_F(StatsApiConfigTest, FixConfigPreservesCommentsAndFormat) {
    std::string content =
        "; Some initial comment\r\n"
        "[TAGame.MatchStatsExporter_TA]\r\n"
        "PacketSendRate=0\r\n"
        "; Another comment\r\n"
        "Port=12345\r\n"
        "UnrelatedSetting=True\r\n";
    WriteFile(content);

    // Call repair
    int exitCode = UpdaterStatsApiRepair::FixConfigStrictHeadless(testFilePath.string(), 49123);
    EXPECT_EQ(exitCode, 0);

    // Verify file content
    std::string newContent = ReadFile(testFilePath);
    EXPECT_NE(newContent.find("; Some initial comment\r\n"), std::string::npos);
    EXPECT_NE(newContent.find("; Another comment\r\n"), std::string::npos);
    EXPECT_NE(newContent.find("UnrelatedSetting=True\r\n"), std::string::npos);
    EXPECT_NE(newContent.find("PacketSendRate=30\r\n"), std::string::npos);
    EXPECT_NE(newContent.find("Port=49123\r\n"), std::string::npos);

    // Check backup was created
    std::filesystem::path backupPath = testFilePath.string() + ".omnistats.bak";
    EXPECT_TRUE(std::filesystem::exists(backupPath));
    EXPECT_EQ(ReadFile(backupPath), content);
}

TEST_F(StatsApiConfigTest, FixConfigDoesNotOverwriteExistingBackup) {
    std::string originalContent = "Original\r\n";
    WriteFile(originalContent);

    // Create manual backup
    std::filesystem::path backupPath = testFilePath.string() + ".omnistats.bak";
    std::string existingBackupContent = "ExistingBackup\r\n";
    {
        std::ofstream bakFile(backupPath, std::ios::binary);
        bakFile.write(existingBackupContent.data(), existingBackupContent.size());
    }

    std::string modifiedContent =
        "[StatsAPI]\r\n"
        "PacketSendRate=0\r\n"
        "Port=12345\r\n";
    WriteFile(modifiedContent);

    int exitCode = UpdaterStatsApiRepair::FixConfigStrictHeadless(testFilePath.string(), 49123);
    EXPECT_EQ(exitCode, 0);

    // Verify backup content was not overwritten
    EXPECT_EQ(ReadFile(backupPath), existingBackupContent);
}

TEST_F(StatsApiConfigTest, EachRepairKeepsTheOriginalAndTheMostRecentSettings) {
    const std::string first = "[TAGame.MatchStatsExporter_TA]\r\nPacketSendRate=0\r\nPort=1\r\n";
    const std::string latest = "[TAGame.MatchStatsExporter_TA]\nPacketSendRate=0\nWebPort=52000\nPort=2\n; player edit";
    WriteFile(first);
    ASSERT_EQ(UpdaterStatsApiRepair::FixConfigStrictHeadless(testFilePath.string(), 49123), 0);
    WriteFile(latest);
    ASSERT_EQ(UpdaterStatsApiRepair::FixConfigStrictHeadless(testFilePath.string(), 49123), 0);
    EXPECT_EQ(ReadFile(testFilePath), "[TAGame.MatchStatsExporter_TA]\nPacketSendRate=30\nWebPort=52000\nPort=49123\n; player edit");
    ASSERT_EQ(UpdaterStatsApiRepair::FixConfigStrictHeadless(testFilePath.string(), 49123), 0);
    EXPECT_EQ(ReadFile(testFilePath.string() + ".omnistats.bak"), first);
    EXPECT_EQ(ReadFile(testFilePath.string() + ".omnistats.latest.bak"), latest);
}

TEST_F(StatsApiConfigTest, DiskFullDuringSecondRepairKeepsBothLiveAndBackedUpSettings) {
    const std::string first = "[TAGame.MatchStatsExporter_TA]\nPacketSendRate=0\n";
    const std::string latest = "[TAGame.MatchStatsExporter_TA]\nWebPort=55555\nPacketSendRate=10\n";
    WriteFile(first);
    ASSERT_EQ(UpdaterStatsApiRepair::FixConfigStrictHeadless(testFilePath.string(), 49123), 0);
    WriteFile(latest);
    const auto diskFull = [](HANDLE file, LPCVOID data, DWORD size, LPDWORD written, LPOVERLAPPED overlap) -> BOOL {
        ::WriteFile(file, data, size / 2, written, overlap);
        SetLastError(ERROR_DISK_FULL);
        return FALSE;
    };
    EXPECT_EQ(UpdaterStatsApiRepair::FixConfigStrictHeadless(testFilePath.string(), 49123, diskFull), 5);
    EXPECT_EQ(ReadFile(testFilePath), latest);
    EXPECT_EQ(ReadFile(testFilePath.string() + ".omnistats.bak"), first);
    EXPECT_EQ(ReadFile(testFilePath.string() + ".omnistats.latest.bak"), first);
    for (const auto& entry : std::filesystem::directory_iterator(tempDir))
        EXPECT_NE(entry.path().extension(), ".tmp");
}

TEST_F(StatsApiConfigTest, RejectsCorruptStagedContentsAndUnsafeBackupBeforeReplacingTheFile) {
    const std::string original = "[TAGame.MatchStatsExporter_TA]\nWebPort=54321\n";
    WriteFile(original);
    const auto corrupt = [](HANDLE file, LPCVOID data, DWORD size, LPDWORD written, LPOVERLAPPED overlap) -> BOOL {
        std::string bytes(static_cast<const char*>(data), size);
        bytes.front() = '?';
        return ::WriteFile(file, bytes.data(), size, written, overlap);
    };
    EXPECT_EQ(UpdaterStatsApiRepair::FixConfigStrictHeadless(testFilePath.string(), 49123, corrupt), 5);
    EXPECT_EQ(ReadFile(testFilePath), original);

    const auto latest = testFilePath.string() + ".omnistats.latest.bak";
    ASSERT_TRUE(std::filesystem::create_directory(latest));
    EXPECT_EQ(UpdaterStatsApiRepair::FixConfigStrictHeadless(testFilePath.string(), 49123), 3);
    EXPECT_EQ(ReadFile(testFilePath), original);
    EXPECT_TRUE(std::filesystem::is_directory(latest));
}

TEST_F(StatsApiConfigTest, DistinguishesAccessDeniedFromSharingViolations) {
    const std::string original = "[TAGame.MatchStatsExporter_TA]\nPacketSendRate=0\n";
    WriteFile(original);
    const auto denied = [](HANDLE, LPCVOID, DWORD, LPDWORD, LPOVERLAPPED) -> BOOL {
        SetLastError(ERROR_ACCESS_DENIED);
        return FALSE;
    };
    EXPECT_EQ(UpdaterStatsApiRepair::FixConfigStrictHeadless(testFilePath.string(), 49123, denied), UpdaterStatsApiRepair::kPermissionDenied);
    const auto lock = CreateFileW(testFilePath.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    ASSERT_NE(lock, INVALID_HANDLE_VALUE);
    EXPECT_EQ(UpdaterStatsApiRepair::FixConfigStrictHeadless(testFilePath.string(), 49123), 4);
    CloseHandle(lock);
    EXPECT_EQ(ReadFile(testFilePath), original);
    EXPECT_FALSE(std::filesystem::exists(testFilePath.string() + ".omnistats.bak"));
}

TEST_F(StatsApiConfigTest, FixConfigStrictValidationErrors) {
    // 1. Filename must be exactly DefaultStatsAPI.ini
    std::filesystem::path wrongNamePath = tempDir / "WrongName.ini";
    {
        std::ofstream f(wrongNamePath);
        f << "Port=123";
    }
    int exitCode = UpdaterStatsApiRepair::FixConfigStrictHeadless(wrongNamePath.string(), 49123);
    EXPECT_EQ(exitCode, 2);

    // 2. File must exist
    std::filesystem::path nonExistentPath = tempDir / "DefaultStatsAPI.ini.missing";
    // We pass filename DefaultStatsAPI.ini but inside a missing folder
    std::filesystem::path missingSubdir = tempDir / "missing_subdir" / "DefaultStatsAPI.ini";
    exitCode = UpdaterStatsApiRepair::FixConfigStrictHeadless(missingSubdir.string(), 49123);
    EXPECT_EQ(exitCode, 2);
}

TEST_F(StatsApiConfigTest, VerifyIgnoresKeysOutsideExporterSection) {
    WriteFile("[StatsAPI]\r\nPacketSendRate=30\r\nPort=49123\r\n");
    const auto res = StatsApiConfig::VerifyConfig(testFilePath.string(), 49123);
    EXPECT_EQ(res.status, StatsApiConfig::Status::MissingPacketSendRate);
}

TEST_F(StatsApiConfigTest, VerifyReadsExporterSectionAfterUtf8Bom) {
    WriteFile("\xEF\xBB\xBF[TAGame.MatchStatsExporter_TA]\r\nPacketSendRate=30\r\nPort=49123\r\n");
    const auto res = StatsApiConfig::VerifyConfig(testFilePath.string(), 49123);
    EXPECT_EQ(res.status, StatsApiConfig::Status::Valid);
}

TEST_F(StatsApiConfigTest, VerifyRejectsPortWithTrailingGarbage) {
    WriteFile("[TAGame.MatchStatsExporter_TA]\r\nPacketSendRate=30\r\nPort=49123abc\r\n");
    const auto res = StatsApiConfig::VerifyConfig(testFilePath.string(), 49123);
    EXPECT_EQ(res.status, StatsApiConfig::Status::MissingPort);
}

TEST_F(StatsApiConfigTest, TAStatsApiOverridesDefaultForVerifyAndRepair) {
    const std::string defaultContent = "[TAGame.MatchStatsExporter_TA]\r\nPacketSendRate=30\r\nPort=49123\r\n";
    WriteFile(defaultContent);
    const std::filesystem::path overridePath = tempDir / "TAStatsAPI.ini";
    {
        std::ofstream file(overridePath, std::ios::binary);
        file << "[TAGame.MatchStatsExporter_TA]\r\nPacketSendRate=0\r\nPort=49123\r\n";
    }

    auto res = StatsApiConfig::VerifyConfig(testFilePath.string(), 49123);
    EXPECT_EQ(std::filesystem::path(res.path).filename(), "TAStatsAPI.ini");
    EXPECT_EQ(res.status, StatsApiConfig::Status::DisabledPacketSendRate);

    EXPECT_EQ(UpdaterStatsApiRepair::FixConfigStrictHeadless(testFilePath.string(), 49123), 0);
    EXPECT_EQ(ReadFile(testFilePath), defaultContent);
    res = StatsApiConfig::VerifyConfig(testFilePath.string(), 49123);
    EXPECT_EQ(res.status, StatsApiConfig::Status::Valid);
}

TEST_F(StatsApiConfigTest, RepairAddsExporterKeysWithoutTouchingOtherSections) {
    WriteFile("[Other]\r\nPort=1\r\n\r\n[TAGame.MatchStatsExporter_TA]\r\nPacketSendRate=0\r\nWebPort=49124\r\n\r\n[Tail]\r\nKey=Value\r\n");
    EXPECT_EQ(UpdaterStatsApiRepair::FixConfigStrictHeadless(testFilePath.string(), 49123), 0);
    EXPECT_EQ(ReadFile(testFilePath),
              "[Other]\r\nPort=1\r\n\r\n[TAGame.MatchStatsExporter_TA]\r\nPacketSendRate=30\r\nWebPort=49124\r\nPort=49123\r\n\r\n[Tail]\r\nKey=Value\r\n");

    WriteFile("[StatsAPI]\r\nPacketSendRate=30\r\nPort=49123\r\n");
    std::filesystem::remove(testFilePath.string() + ".omnistats.bak");
    EXPECT_EQ(UpdaterStatsApiRepair::FixConfigStrictHeadless(testFilePath.string(), 49123), 0);
    EXPECT_EQ(StatsApiConfig::VerifyConfig(testFilePath.string(), 49123).status, StatsApiConfig::Status::Valid);
}

TEST_F(StatsApiConfigTest, FindConfigPathFromExecutable_Standard64Bit) {
    auto gameRoot = tempDir / "RocketLeague";
    auto exePath = gameRoot / "Binaries" / "Win64" / "RocketLeague.exe";
    auto configPath = gameRoot / "TAGame" / "Config" / "DefaultStatsAPI.ini";

    std::filesystem::create_directories(exePath.parent_path());
    std::filesystem::create_directories(configPath.parent_path());
    {
        std::ofstream exeFile(exePath);
        exeFile << "dummy_exe";
        std::ofstream configFile(configPath);
        configFile << "[StatsAPI]\nPacketSendRate=30\nPort=49123\n";
    }

    std::string detected = StatsApiConfig::FindConfigPathFromExecutable(exePath);
    EXPECT_EQ(detected, configPath.string());
}

TEST_F(StatsApiConfigTest, FindConfigPathFromExecutable_Legacy32Bit) {
    auto gameRoot = tempDir / "RocketLeague32";
    auto exePath = gameRoot / "Binaries" / "Win32" / "RocketLeague.exe";
    auto configPath = gameRoot / "TAGame" / "Config" / "DefaultStatsAPI.ini";

    std::filesystem::create_directories(exePath.parent_path());
    std::filesystem::create_directories(configPath.parent_path());
    {
        std::ofstream exeFile(exePath);
        exeFile << "dummy_exe";
        std::ofstream configFile(configPath);
        configFile << "[StatsAPI]\nPacketSendRate=30\nPort=49123\n";
    }

    std::string detected = StatsApiConfig::FindConfigPathFromExecutable(exePath);
    EXPECT_EQ(detected, configPath.string());
}

TEST_F(StatsApiConfigTest, FindConfigPathFromExecutable_MultipleInstallsDisambiguation) {
    auto steamRoot = tempDir / "SteamInstall" / "steamapps" / "common" / "rocketleague";
    auto steamExe = steamRoot / "Binaries" / "Win64" / "RocketLeague.exe";
    auto steamConfig = steamRoot / "TAGame" / "Config" / "DefaultStatsAPI.ini";

    auto epicRoot = tempDir / "EpicInstall" / "rocketleague";
    auto epicExe = epicRoot / "Binaries" / "Win64" / "RocketLeague.exe";
    auto epicConfig = epicRoot / "TAGame" / "Config" / "DefaultStatsAPI.ini";

    std::filesystem::create_directories(steamExe.parent_path());
    std::filesystem::create_directories(steamConfig.parent_path());
    std::filesystem::create_directories(epicExe.parent_path());
    std::filesystem::create_directories(epicConfig.parent_path());

    {
        std::ofstream(steamExe) << "steam_exe";
        std::ofstream(steamConfig) << "[StatsAPI]\nPacketSendRate=30\nPort=49123\n";
        std::ofstream(epicExe) << "epic_exe";
        std::ofstream(epicConfig) << "[StatsAPI]\nPacketSendRate=30\nPort=49123\n";
    }

    // When Steam instance runs, it must return the Steam config path
    EXPECT_EQ(StatsApiConfig::FindConfigPathFromExecutable(steamExe), steamConfig.string());
    // When Epic instance runs, it must return the Epic config path
    EXPECT_EQ(StatsApiConfig::FindConfigPathFromExecutable(epicExe), epicConfig.string());
}

TEST_F(StatsApiConfigTest, MultipleInstallsRequireAChoiceUnlessRocketLeagueIsRunning) {
    const auto steam = tempDir / "Steam" / "DefaultStatsAPI.ini";
    const auto epic = tempDir / "Custom install" / "TAStatsAPI.ini";
    ASSERT_TRUE(std::filesystem::create_directory(steam.parent_path()));
    ASSERT_TRUE(std::filesystem::create_directory(epic.parent_path()));
    std::ofstream(steam) << "[TAGame.MatchStatsExporter_TA]\nPacketSendRate=0\n";
    std::ofstream(epic) << "[TAGame.MatchStatsExporter_TA]\nPacketSendRate=30\nPort=49123\n";
    StatsApiConfig::Discovery installs{"", {{"Steam", steam.string()}, {"Epic Games", epic.string()}}};
    const auto ambiguous = StatsApiConfig::CheckConfig("", 49123, installs);
    EXPECT_TRUE(ambiguous.path.empty());
    EXPECT_FALSE(ambiguous.CanRepair());
    EXPECT_EQ(ambiguous.installations.size(), 2u);

    installs.runningPath = (epic.parent_path() / "DefaultStatsAPI.ini").string();
    const auto active = StatsApiConfig::CheckConfig("", 49123, installs);
    EXPECT_EQ(active.launcher, "Epic Games");
    EXPECT_EQ(active.path, epic.string());
    EXPECT_EQ(active.runningPath, active.path);
    EXPECT_EQ(active.status, StatsApiConfig::Status::Valid);
    EXPECT_EQ(active.installations.size(), 2u);

    const auto manual = StatsApiConfig::CheckConfig(steam.string(), 49123, installs);
    EXPECT_EQ(manual.launcher, "Steam");
    EXPECT_EQ(manual.path, steam.string());
    EXPECT_EQ(manual.runningPath, epic.string());
    EXPECT_EQ(manual.status, StatsApiConfig::Status::DisabledPacketSendRate);

    std::filesystem::remove(steam);
    installs.installations.erase(installs.installations.begin());
    const auto missing = StatsApiConfig::CheckConfig(steam.string(), 49123, installs);
    EXPECT_EQ(missing.path, steam.string());
    EXPECT_EQ(missing.status, StatsApiConfig::Status::NotFound);
    EXPECT_FALSE(missing.CanRepair());
    EXPECT_EQ(StatsApiConfig::ResolveConfigPath(steam.string()), steam.string());
}

TEST_F(StatsApiConfigTest, DiscoversAnOverrideEvenWhenTheInstallationHasNoDefaultIni) {
    const auto game = tempDir / "steamapps" / "common" / "rocketleague";
    const auto config = game / "TAGame" / "Config" / "TAStatsAPI.ini";
    ASSERT_TRUE(std::filesystem::create_directories(config.parent_path()));
    std::ofstream(config) << "[TAGame.MatchStatsExporter_TA]\nPacketSendRate=30\nPort=49123\n";
    const auto exe = game / "Binaries" / "Win64" / "RocketLeague.exe";
    const auto running = StatsApiConfig::FindConfigPathFromExecutable(exe);
    ASSERT_EQ(running, config.string());
    const auto result = StatsApiConfig::CheckConfig("", 49123, {running, {}});
    ASSERT_EQ(result.installations.size(), 1u);
    EXPECT_EQ(result.installations[0].launcher, "Steam");
    EXPECT_EQ(result.installations[0].path, config.string());
    EXPECT_EQ(result.status, StatsApiConfig::Status::Valid);
}

TEST_F(StatsApiConfigTest, FindConfigPathFromExecutable_CandidateDirectoryWhenFileMissing) {
    auto gameRoot = tempDir / "RocketLeagueMissingIni";
    auto exePath = gameRoot / "Binaries" / "Win64" / "RocketLeague.exe";
    auto expectedConfig = gameRoot / "TAGame" / "Config" / "DefaultStatsAPI.ini";

    std::filesystem::create_directories(exePath.parent_path());
    std::filesystem::create_directories(expectedConfig.parent_path());
    {
        std::ofstream exeFile(exePath);
        exeFile << "dummy_exe";
    }

    // File doesn't exist yet, but TAGame/Config folder does exist
    EXPECT_FALSE(std::filesystem::exists(expectedConfig));
    std::string detected = StatsApiConfig::FindConfigPathFromExecutable(exePath);
    EXPECT_EQ(detected, expectedConfig.string());
}

TEST_F(StatsApiConfigTest, FindConfigPathFromExecutable_EmptyOrInvalidPath) {
    EXPECT_TRUE(StatsApiConfig::FindConfigPathFromExecutable("").empty());

    auto nonGameExe = tempDir / "OtherApp" / "bin" / "app.exe";
    std::filesystem::create_directories(nonGameExe.parent_path());
    {
        std::ofstream f(nonGameExe);
        f << "other";
    }
    EXPECT_TRUE(StatsApiConfig::FindConfigPathFromExecutable(nonGameExe).empty());
}
