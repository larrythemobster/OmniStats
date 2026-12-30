#pragma once
#include <filesystem>
#include <string>
#include <vector>
namespace StatsApiConfig {

    enum class Status {
        Valid = 0,
        NotFound,
        DisabledPacketSendRate,
        WrongPacketSendRate,
        MissingPacketSendRate,
        MissingPort,
        WrongPort,
        ReadError,
        WriteError
    };

    enum class Connection { Disconnected,
                            WaitingForData,
                            Receiving };

    enum class RepairState { Idle,
                             InProgress,
                             Failed };

    struct Installation {
        std::string launcher;
        std::string path;
    };

    struct Discovery {
        std::string runningPath;
        std::vector<Installation> installations;
    };

    struct CheckResult {
        Status status = Status::NotFound;
        std::string path;
        std::string message;
        int expectedPort = 0;
        int actualPort = 0;
        float packetSendRate = 0.0f;
        bool rlRunning = false;
        RepairState repair = RepairState::Idle;
        std::string launcher;
        std::string runningPath;
        std::vector<Installation> installations;

        bool CanRepair() const {
            return !path.empty() && (status == Status::DisabledPacketSendRate || status == Status::WrongPacketSendRate ||
                                     status == Status::MissingPacketSendRate || status == Status::MissingPort || status == Status::WrongPort);
        }
    };

    std::string GetStatusMessage(Status status);
    std::string DetectConfigPath();
    std::string ResolveConfigPath(const std::string& savedPath);
    std::string DetectConfigPathFromRunningProcess();
    std::string FindConfigPathFromExecutable(const std::filesystem::path& exePath);
    std::string FindConfigPathInLegendaryInstalled(const std::filesystem::path& installedJson);
    bool IsRocketLeagueRunning();
    CheckResult VerifyConfig(const std::string& filePath, int expectedPort);
    Discovery DetectInstallations();
    CheckResult CheckConfig(const std::string& savedPath, int expectedPort, Discovery discovery = DetectInstallations());
    // The WebSocket port the game takes commands on. 0 means it is turned off.
    int WebPort(const std::string& savedPath);

} // namespace StatsApiConfig
