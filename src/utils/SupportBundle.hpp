#pragma once

#include <filesystem>
#include <string>
#include <string_view>
#include <nlohmann/json.hpp>

class RemoteConfig;
namespace StatsApiConfig {
    struct CheckResult;
}

namespace SupportBundle {

    inline constexpr char ContentsPreview[] =
        "Local ZIP: versions, connection checks, database counts, selected settings and filtered log events. Review before sharing privately.";

    nlohmann::json RedactConfig(const nlohmann::json& config);

    std::string RedactConfigString(const std::string& jsonText);

    std::string RedactLog(std::string_view logText);

    std::string GetDatabaseSummary(const std::filesystem::path& dbPath);

    std::string GetWindowsVersionInfo();

    std::string BuildDiagnosticsSummary(const RemoteConfig* remoteConfig = nullptr);

    bool WriteArchive(const std::filesystem::path& dataDir, const std::filesystem::path& zipPath,
                      const StatsApiConfig::CheckResult& statsCheck, const RemoteConfig* remoteConfig = nullptr);

    bool CreateSupportBundle(std::string& outZipPath, std::string& outError, const RemoteConfig* remoteConfig = nullptr);

} // namespace SupportBundle
