#include "utils/SupportBundle.hpp"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <shlobj.h>

#ifdef small
#undef small
#endif

#include "database/sqlite/Connection.hpp"
#include "database/sqlite/Statement.hpp"
#include <algorithm>
#include <chrono>
#include <ctime>
#include <iomanip>
#include <sstream>

#include "core/config/AppVersion.hpp"
#include "core/config/Config.hpp"
#include "core/config/StatsApiConfig.hpp"
#include "utils/Storage.hpp"
#include "utils/ZipWriter.hpp"
#include "network/api/RemoteConfig.hpp"

namespace SupportBundle {

    namespace {

        std::string ReadFileShared(const std::filesystem::path& path) {
            HANDLE hFile = CreateFileW(path.c_str(), GENERIC_READ,
                                       FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                       nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (hFile == INVALID_HANDLE_VALUE) {
                return "";
            }
            LARGE_INTEGER size;
            if (!GetFileSizeEx(hFile, &size) || size.QuadPart <= 0) {
                CloseHandle(hFile);
                return "";
            }

            // Caps memory for oversized logs.
            const DWORD bytesToRead = static_cast<DWORD>(std::min<int64_t>(size.QuadPart, 10 * 1024 * 1024));
            std::string buffer(bytesToRead, '\0');
            DWORD bytesRead = 0;
            ReadFile(hFile, buffer.data(), bytesToRead, &bytesRead, nullptr);
            CloseHandle(hFile);
            buffer.resize(bytesRead);
            return buffer;
        }

        std::string GetTimestampString() {
            const auto now = std::chrono::system_clock::now();
            const std::time_t tt = std::chrono::system_clock::to_time_t(now);
            std::tm tm{};
#if defined(_WIN32)
            localtime_s(&tm, &tt);
#else
            localtime_r(&tt, &tm);
#endif
            std::ostringstream ss;
            ss << std::put_time(&tm, "%Y%m%d-%H%M%S");
            return ss.str();
        }

        // Old logs can contain names, tokens and paths that are no longer in the current
        // config or account database. Export event labels, never the free-form payload.
        std::string_view DiagnosticEvent(std::string_view line) {
            if (!line.starts_with('[')) return {};
            if (line.size() >= 11 && line[3] == ':' && line[6] == ':' && line.substr(9, 2) == "] ") {
                line.remove_prefix(11);
            }
            if (line.starts_with("[Event] OWN GOAL by ")) return "[Event] OWN GOAL!";
            static constexpr std::string_view events[] = {
                "[StatsClient] Background thread started.",
                "[StatsClient] Connecting",
                "[StatsClient] Connected to Rocket League!",
                "[StatsClient] Connection error",
                "[StatsClient] Error processing line",
                "[StatsClient] Error: Network packet buffer exceeded 1MB.",
                "[StatsApiConfig] Rocket League Stats API config check failed",
                "[StatsApiConfig] Rocket League Stats API config is valid.",
                "[Config] No config found.",
                "[Config] Loaded config.json successfully.",
                "[Config] config.json could not be read.",
                "[Config] Failed to parse config.json",
                "[Config] Failed to write config.json",
                "[Config] Failed to decrypt",
                "[Config] DPAPI encryption failed",
                "[Config] DPAPI decryption failed",
                "[Storage] Failed to create data directory",
                "[Database] Failed to open SQLite database",
                "[Database] Database file is unreadable",
                "[Database] Initialization failed.",
                "[Database] Queue full",
                "[Database] Job exception",
                "[Database] Weekly backup failed",
                "[Accounts] Failed to save tracked account",
                "[Accounts] Registered local account",
                "[Identity] Identified local player",
                "[Identity] Detected account switch.",
                "[Identity] Missed saved ID",
                "[Event] GOAL SCORED!",
                "[Event] OWN GOAL!",
                "[Event] MATCH VOIDED",
                "[Event] Match Destroyed",
                "[TelemetryReducer] MatchCreated",
                "[TelemetryReducer] Telemetry disconnected",
                "[Telemetry] Heartbeat sent",
                "[Telemetry] Heartbeat failed",
                "[Telemetry] Worker error",
                "[DeviceAuthFlow] Sign-in could not reach OmniStats",
                "[DeviceAuthFlow] Sign-in start failed",
                "[TokenStore] Refresh failed",
                "[TokenStore] Refresh rejected",
                "[MmrService] Rate limited by Tracker.gg (HTTP 429)",
                "[MmrService] Tracker.gg blocked requests (HTTP 403)",
                "[MmrService] Tracker.gg requests recovered",
                "[ReplayUploader] Could not analyze replay",
                "[ReplayUploader] Rocket League saved no replay",
                "[ReplayUploader] Upload loop error",
                "[ReplayUploader] curl error",
                "[Input] Failed to register hotkey",
                "[RmlUi] Failed to initialize UI.",
                "[RmlUi] Failed to load font",
                "[Overlay] Failed to register window class.",
                "[UpdaterLauncher] Installed updater check failed",
                "[Main] Shutting down components...",
                "[Main] Cleanup complete.",
            };
            for (const auto event : events) {
                if (line.starts_with(event)) return event;
            }
            return {};
        }

        StatsApiConfig::CheckResult CheckStatsApi() {
            const ConfigData conf = Config::Read();
            return StatsApiConfig::VerifyConfig(StatsApiConfig::ResolveConfigPath(conf.rocket_league_stats_api_config_path), conf.port);
        }

    } // namespace

    nlohmann::json RedactConfig(const nlohmann::json& config) {
        auto result = nlohmann::json::object();
        if (!config.is_object()) return result;

        for (const auto* key : {"debug_logging", "require_rl_focus", "streaming_enabled", "streaming_lan",
                                "enable_mmr_tracking", "enable_auto_updates", "auto_save_replays", "analyze_saved_replays"}) {
            const auto value = config.find(key);
            if (value != config.end() && value->is_boolean()) result[key] = *value;
        }
        for (const auto* key : {"port", "streaming_port"}) {
            const auto value = config.find(key);
            if (value != config.end() && value->is_number_integer() && *value > 0 && *value <= 65535) result[key] = *value;
        }
        const auto host = config.find("host");
        if (host != config.end() && (*host == "127.0.0.1" || *host == "::1" || *host == "localhost")) {
            result["host"] = *host;
        }
        return result;
    }

    std::string RedactConfigString(const std::string& jsonText) {
        return RedactConfig(nlohmann::json::parse(jsonText, nullptr, false, true)).dump(2);
    }

    std::string RedactLog(std::string_view logText) {
        std::string result;
        size_t omitted = 0;
        while (!logText.empty()) {
            const auto end = logText.find('\n');
            const auto line = logText.substr(0, end);
            const auto event = DiagnosticEvent(line);
            if (event.empty()) {
                ++omitted;
            } else {
                result.append(event);
                if (end != std::string_view::npos) result.append(line.ends_with('\r') ? "\r\n" : "\n");
            }
            if (end == std::string_view::npos) break;
            logText.remove_prefix(end + 1);
        }
        if (omitted) {
            if (!result.empty() && result.back() != '\n') result.push_back('\n');
            result.append("Other lines omitted: ").append(std::to_string(omitted)).append("\n");
        }
        return result;
    }

    std::string GetDatabaseSummary(const std::filesystem::path& dbPath) {
        std::error_code ec;
        if (!std::filesystem::exists(dbPath, ec)) {
            return "Database file not found.\n";
        }

        try {
            auto db = database::sqlite::Connection::OpenReadOnly(dbPath.string());
            std::ostringstream out;
            out << "Schema Version (user_version): " << db.UserVersion() << "\n";
            database::sqlite::Statement tables(db,
                                               "SELECT name FROM sqlite_master WHERE type='table' AND name IN ("
                                               "'ImportedEncounters','MatchAnalytics','MatchEvents','Matches','MatchLocalStats','MatchPlayers',"
                                               "'MatchPlayerStats','MatchRatingAttributions','PlayerNotes','PlayerTags','ProChallengeMatches',"
                                               "'ProChallenges','ProCoachingFindings','ProCoachingReports','ProRankGoals','RankedSeasonObservation',"
                                               "'ReplayUploads','Seasons','Sessions','Settings','TrackedAccountRankObservations','TrackedAccountRanks',"
                                               "'TrackedAccountRewards','TrackedAccounts') ORDER BY name;");
            out << "Table row counts:\n";
            while (tables.Step()) {
                const auto name = tables.Get<std::string>(0);
                database::sqlite::Statement count(db, "SELECT COUNT(*) FROM \"" + name + "\";");
                if (count.Step()) out << "  " << name << ": " << count.Get<int64_t>(0) << " rows\n";
            }
            return out.str();
        } catch (const std::exception&) {
            return "Failed to read database summary.\n";
        }
    }

    std::string GetWindowsVersionInfo() {
        typedef LONG(NTAPI * RtlGetVersionPtr)(PRTL_OSVERSIONINFOW);
        std::string verString = "Windows (unknown version)";

        HMODULE hNtdll = GetModuleHandleW(L"ntdll.dll");
        if (hNtdll) {
            auto pRtlGetVersion = reinterpret_cast<RtlGetVersionPtr>(GetProcAddress(hNtdll, "RtlGetVersion"));
            if (pRtlGetVersion) {
                RTL_OSVERSIONINFOW rovi{};
                rovi.dwOSVersionInfoSize = sizeof(rovi);
                if (pRtlGetVersion(&rovi) == 0) {
                    std::ostringstream ss;
                    ss << "Windows " << rovi.dwMajorVersion << "." << rovi.dwMinorVersion << " (Build " << rovi.dwBuildNumber << ")";
                    verString = ss.str();
                }
            }
        }

        HKEY hKey = nullptr;
        if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion", 0, KEY_READ, &hKey) == ERROR_SUCCESS) {
            wchar_t prodName[256] = {0};
            DWORD prodSize = sizeof(prodName);
            if (RegQueryValueExW(hKey, L"ProductName", nullptr, nullptr, reinterpret_cast<LPBYTE>(prodName), &prodSize) == ERROR_SUCCESS) {
                wchar_t dispVer[64] = {0};
                DWORD dispSize = sizeof(dispVer);
                std::string nameUtf8;
                const int nLen = WideCharToMultiByte(CP_UTF8, 0, prodName, -1, nullptr, 0, nullptr, nullptr);
                if (nLen > 0) {
                    nameUtf8.resize(nLen - 1);
                    WideCharToMultiByte(CP_UTF8, 0, prodName, -1, nameUtf8.data(), nLen, nullptr, nullptr);
                }
                if (RegQueryValueExW(hKey, L"DisplayVersion", nullptr, nullptr, reinterpret_cast<LPBYTE>(dispVer), &dispSize) == ERROR_SUCCESS) {
                    std::string verUtf8;
                    const int vLen = WideCharToMultiByte(CP_UTF8, 0, dispVer, -1, nullptr, 0, nullptr, nullptr);
                    if (vLen > 0) {
                        verUtf8.resize(vLen - 1);
                        WideCharToMultiByte(CP_UTF8, 0, dispVer, -1, verUtf8.data(), vLen, nullptr, nullptr);
                    }
                    if (!nameUtf8.empty()) {
                        verString = nameUtf8 + " " + verUtf8 + " (" + verString + ")";
                    }
                } else if (!nameUtf8.empty()) {
                    verString = nameUtf8 + " (" + verString + ")";
                }
            }
            RegCloseKey(hKey);
        }

        return verString;
    }

    static std::string BuildSummary(const std::filesystem::path& dataDir, const StatsApiConfig::CheckResult& statsCheck,
                                    const RemoteConfig* remoteConfig) {
        std::ostringstream out;
        out << "OmniStats Diagnostics Summary\n";
        out << "=============================\n";
        out << "Generated: " << GetTimestampString() << "\n\n";

        out << "[Application]\n";
        out << "Version: " << AppVersion::Current << "\n";
        out << "OS: " << GetWindowsVersionInfo() << "\n\n";

        out << "[Rocket League Connection]\n";
        out << "Configuration: " << StatsApiConfig::GetStatusMessage(statsCheck.status) << "\n";
        out << "Expected Port: " << statsCheck.expectedPort << "\n";
        out << "Actual Port: " << statsCheck.actualPort << "\n";
        out << "Packet Send Rate: " << statsCheck.packetSendRate << "\n";
        out << "Rocket League Running: " << (statsCheck.rlRunning ? "Yes" : "No") << "\n\n";

        out << "[Database]\n";
        out << GetDatabaseSummary(dataDir / (std::string(Storage::APP_NAME) + ".db")) << "\n";

        out << "[Remote Config & Announcements]\n";
        if (remoteConfig) {
            const RemoteConfigData remoteSnap = remoteConfig->GetSnapshot();
            out << "Schema: " << remoteSnap.schema << "\n";
            out << "TTL Seconds: " << remoteSnap.ttl_seconds << "\n";
            out << "Min Supported Version: " << (remoteSnap.min_supported_version.empty() ? "(none)" : remoteSnap.min_supported_version) << "\n";
            out << "Active Announcements: " << remoteConfig->ActiveAnnouncements().size() << "\n";
        } else {
            out << "Remote config unavailable.\n";
        }
        return out.str();
    }

    std::string BuildDiagnosticsSummary(const RemoteConfig* remoteConfig) {
        return BuildSummary(Storage::GetDataDirectory(), CheckStatsApi(), remoteConfig);
    }

    bool WriteArchive(const std::filesystem::path& dataDir, const std::filesystem::path& zipPath,
                      const StatsApiConfig::CheckResult& statsCheck, const RemoteConfig* remoteConfig) {
        Core::ZipWriter zip;
        if (!zip.AddFile("summary.txt", BuildSummary(dataDir, statsCheck, remoteConfig)) ||
            !zip.AddFile("config.json", RedactConfigString(ReadFileShared(dataDir / "config.json")))) {
            return false;
        }

        const std::string base = std::string(Storage::APP_NAME) + "_log";
        for (int i = 0; i <= 5; ++i) {
            const auto name = base + (i == 0 ? "" : "." + std::to_string(i)) + ".txt";
            const auto log = ReadFileShared(dataDir / name);
            if (!log.empty() && !zip.AddFile(name, RedactLog(log))) return false;
        }
        return zip.WriteToFile(zipPath);
    }

    bool CreateSupportBundle(std::string& outZipPath, std::string& outError, const RemoteConfig* remoteConfig) {
        PWSTR desktopPath = nullptr;
        std::filesystem::path targetDir;
        if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Desktop, 0, nullptr, &desktopPath)) && desktopPath) {
            targetDir = desktopPath;
            CoTaskMemFree(desktopPath);
        } else {
            targetDir = Storage::GetDataDirectory();
        }

        std::error_code ec;
        if (!std::filesystem::exists(targetDir, ec)) {
            targetDir = Storage::GetDataDirectory();
        }

        const std::string timestamp = GetTimestampString();
        std::filesystem::path zipPath = targetDir / ("omnistats-support-" + timestamp + ".zip");
        int counter = 1;
        while (std::filesystem::exists(zipPath, ec)) {
            zipPath = targetDir / ("omnistats-support-" + timestamp + "_" + std::to_string(counter++) + ".zip");
        }

        if (!WriteArchive(Storage::GetDataDirectory(), zipPath, CheckStatsApi(), remoteConfig)) {
            outError = "Failed to write the support ZIP.";
            return false;
        }

        outZipPath = zipPath.string();
        return true;
    }

} // namespace SupportBundle
