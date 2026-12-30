#include "core/config/StatsApiConfig.hpp"
#include "core/config/StatsApiIni.hpp"
#include <fstream>
#include <iostream>
#include <filesystem>
#include <algorithm>
#include <vector>
#include <windows.h>
#include <tlhelp32.h>
#include <psapi.h>
#include "nlohmann/json.hpp"

namespace StatsApiConfig {

    static bool PathExists(const std::filesystem::path& path) {
        std::error_code error;
        return std::filesystem::exists(path, error);
    }

    static std::string ExistingConfig(const std::filesystem::path& path) {
        const auto effective = StatsApiIni::EffectiveConfigPath(path);
        std::error_code ec;
        return std::filesystem::is_regular_file(effective, ec) ? effective.lexically_normal().string() : std::string{};
    }

    static bool SameConfig(const std::string& left, const std::string& right) {
        if (left.empty() || right.empty()) return false;
        std::error_code ec;
        return left == right || std::filesystem::equivalent(left, right, ec);
    }

    static std::string LauncherFromPath(const std::filesystem::path& path) {
        for (const auto& part : path) {
            if (_wcsicmp(part.c_str(), L"steamapps") == 0) return "Steam";
            if (_wcsicmp(part.c_str(), L"Epic Games") == 0) return "Epic Games";
            if (_wcsicmp(part.c_str(), L"Heroic") == 0) return "Heroic";
        }
        return {};
    }

    std::string GetStatusMessage(Status status) {
        switch (status) {
        case Status::Valid:
            return "Valid";
        case Status::NotFound:
            return "Config file not found.";
        case Status::DisabledPacketSendRate:
            return "PacketSendRate is 0 or disabled.";
        case Status::WrongPacketSendRate:
            return "PacketSendRate is not set to 30.";
        case Status::MissingPacketSendRate:
            return "PacketSendRate is missing.";
        case Status::MissingPort:
            return "Port is missing.";
        case Status::WrongPort:
            return "Port is misconfigured.";
        case Status::ReadError:
            return "Read error: could not open config file.";
        case Status::WriteError:
            return "Write error: permission denied or file locked.";
        }
        return "Unknown status.";
    }

    static std::string ReadRegistryString(HKEY root, const std::wstring& subKey, const wchar_t* valueName, REGSAM view) {
        HKEY key = nullptr;
        if (RegOpenKeyExW(root, subKey.c_str(), 0, KEY_READ | view, &key) != ERROR_SUCCESS) return {};
        std::wstring value;
        DWORD bytes = 0;
        // RegGetValueW checks the type is REG_SZ and NUL-terminates the result.
        if (RegGetValueW(key, nullptr, valueName, RRF_RT_REG_SZ, nullptr, nullptr, &bytes) == ERROR_SUCCESS && bytes >= sizeof(wchar_t)) {
            value.resize(bytes / sizeof(wchar_t));
            if (RegGetValueW(key, nullptr, valueName, RRF_RT_REG_SZ, nullptr, value.data(), &bytes) == ERROR_SUCCESS) {
                value.resize(wcsnlen(value.c_str(), value.size()));
            } else {
                value.clear();
            }
        }
        RegCloseKey(key);
        if (value.empty()) return {};
        const int length = WideCharToMultiByte(CP_UTF8, 0, value.data(), static_cast<int>(value.size()), nullptr, 0, nullptr, nullptr);
        std::string utf8(static_cast<size_t>(std::max(length, 0)), '\0');
        if (length > 0) WideCharToMultiByte(CP_UTF8, 0, value.data(), static_cast<int>(value.size()), utf8.data(), length, nullptr, nullptr);
        return utf8;
    }

    static std::string GetUninstallInstallLocation(const std::string& appId) {
        const std::wstring subKey = L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\Steam App " + std::wstring(appId.begin(), appId.end());
        std::string location = ReadRegistryString(HKEY_LOCAL_MACHINE, subKey, L"InstallLocation", KEY_WOW64_64KEY);
        if (location.empty()) location = ReadRegistryString(HKEY_LOCAL_MACHINE, subKey, L"InstallLocation", KEY_WOW64_32KEY);
        return location;
    }

    static std::string EnvVar(const char* name) {
        std::string value;
        char* buf = nullptr;
        size_t len = 0;
        if (_dupenv_s(&buf, &len, name) == 0 && buf != nullptr) {
            value = buf;
            free(buf);
        }
        return value;
    }

    std::string FindConfigPathInLegendaryInstalled(const std::filesystem::path& installedJson) {
        std::ifstream file(installedJson);
        if (!file.is_open()) return "";
        try {
            const nlohmann::json installed = nlohmann::json::parse(file);
            if (!installed.is_object()) return "";
            for (const auto& [appName, game] : installed.items()) {
                if (appName != "Sugar" || !game.is_object()) continue;
                const auto installPath = game.find("install_path");
                if (installPath == game.end() || !installPath->is_string()) continue;
                const std::string utf8 = installPath->get<std::string>();
                const std::filesystem::path iniPath = std::filesystem::path(std::u8string(utf8.begin(), utf8.end())) / "TAGame" / "Config" / "DefaultStatsAPI.ini";
                return ExistingConfig(iniPath);
            }
        } catch (...) {
        }
        return "";
    }

    static HWND FindRocketLeagueWindow() {
        HWND rlHwnd = ::FindWindowW(L"LaunchUnrealUWindowsClient", nullptr);
        if (!rlHwnd) rlHwnd = ::FindWindowW(nullptr, L"Rocket League (64-bit, DX11)");
        if (!rlHwnd) rlHwnd = ::FindWindowW(nullptr, L"Rocket League (32-bit, DX11)");
        if (!rlHwnd) rlHwnd = ::FindWindowW(nullptr, L"Rocket League");
        return rlHwnd;
    }

    bool IsRocketLeagueRunning() {
        HANDLE hSnap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
        if (hSnap != INVALID_HANDLE_VALUE) {
            PROCESSENTRY32W pe32;
            pe32.dwSize = sizeof(pe32);
            if (Process32FirstW(hSnap, &pe32)) {
                do {
                    if (_wcsicmp(pe32.szExeFile, L"RocketLeague.exe") == 0) {
                        CloseHandle(hSnap);
                        return true;
                    }
                } while (Process32NextW(hSnap, &pe32));
            }
            CloseHandle(hSnap);
        }

        return FindRocketLeagueWindow() != nullptr;
    }

    std::string FindConfigPathFromExecutable(const std::filesystem::path& exePath) {
        if (exePath.empty()) {
            return "";
        }

        std::error_code ec;
        std::filesystem::path current;
        try {
            current = exePath.parent_path();
        } catch (...) {
            return "";
        }

        std::filesystem::path candidate;

        for (int i = 0; i < 5 && !current.empty(); ++i) {
            std::filesystem::path iniPath = current / "TAGame" / "Config" / "DefaultStatsAPI.ini";
            if (auto existing = ExistingConfig(iniPath); !existing.empty()) return existing;

            if (candidate.empty()) {
                std::filesystem::path configDir = current / "TAGame" / "Config";
                if (std::filesystem::is_directory(configDir, ec)) {
                    candidate = iniPath;
                } else {
                    std::filesystem::path tagameDir = current / "TAGame";
                    if (std::filesystem::is_directory(tagameDir, ec)) {
                        candidate = iniPath;
                    }
                }
            }

            std::filesystem::path parent = current.parent_path();
            if (parent == current) {
                break;
            }
            current = parent;
        }

        if (!candidate.empty()) {
            return candidate.string();
        }

        return "";
    }

    static std::string QueryProcessPath(DWORD pid) {
        HANDLE hProc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
        if (!hProc) {
            hProc = OpenProcess(PROCESS_QUERY_INFORMATION | PROCESS_VM_READ, FALSE, pid);
        }
        if (!hProc) {
            return "";
        }

        wchar_t pathBuf[MAX_PATH * 4] = {0};
        DWORD size = static_cast<DWORD>(std::size(pathBuf));
        if (!QueryFullProcessImageNameW(hProc, 0, pathBuf, &size) || size == 0) {
            size = GetModuleFileNameExW(hProc, NULL, pathBuf, static_cast<DWORD>(std::size(pathBuf)));
        }
        CloseHandle(hProc);

        if (size > 0 && pathBuf[0] != L'\0') {
            std::error_code ec;
            std::filesystem::path p(pathBuf);
            if (std::filesystem::exists(p, ec)) {
                return p.string();
            }
        }
        return "";
    }

    std::string DetectConfigPathFromRunningProcess() {
        std::string candidatePath;

        // 1. Enumerate processes via Toolhelp snapshot
        HANDLE hSnap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
        if (hSnap != INVALID_HANDLE_VALUE) {
            PROCESSENTRY32W pe32;
            pe32.dwSize = sizeof(pe32);
            if (Process32FirstW(hSnap, &pe32)) {
                do {
                    if (_wcsicmp(pe32.szExeFile, L"RocketLeague.exe") == 0) {
                        std::string exePath = QueryProcessPath(pe32.th32ProcessID);
                        if (!exePath.empty()) {
                            std::string found = FindConfigPathFromExecutable(exePath);
                            if (!found.empty()) {
                                std::error_code ec;
                                if (std::filesystem::exists(found, ec)) {
                                    CloseHandle(hSnap);
                                    return found;
                                }
                                if (candidatePath.empty()) {
                                    candidatePath = found;
                                }
                            }
                        }
                    }
                } while (Process32NextW(hSnap, &pe32));
            }
            CloseHandle(hSnap);
        }

        // 2. Fallback: Window lookup
        HWND rlHwnd = FindRocketLeagueWindow();
        if (rlHwnd) {
            DWORD pid = 0;
            GetWindowThreadProcessId(rlHwnd, &pid);
            if (pid != 0) {
                std::string exePath = QueryProcessPath(pid);
                if (!exePath.empty()) {
                    std::string found = FindConfigPathFromExecutable(exePath);
                    if (!found.empty()) {
                        std::error_code ec;
                        if (std::filesystem::exists(found, ec)) {
                            return found;
                        }
                        if (candidatePath.empty()) {
                            candidatePath = found;
                        }
                    }
                }
            }
        }

        if (!candidatePath.empty()) {
            return candidatePath;
        }

        return "";
    }

    static std::vector<Installation> InstalledConfigs() {
        namespace fs = std::filesystem;
        std::vector<Installation> found;
        const auto add = [&](const char* launcher, std::string path) {
            if (path.empty()) return;
            for (const auto& other : found)
                if (SameConfig(path, other.path)) return;
            found.push_back({launcher, std::move(path)});
        };
        const auto addRoot = [&](const char* launcher, const fs::path& root) {
            if (!root.empty() && root.is_absolute()) add(launcher, ExistingConfig(root / "TAGame" / "Config" / "DefaultStatsAPI.ini"));
        };

        addRoot("Steam", GetUninstallInstallLocation("252950"));
        std::string steamPath = ReadRegistryString(HKEY_CURRENT_USER, L"Software\\Valve\\Steam", L"SteamPath", 0);
        if (steamPath.empty()) steamPath = ReadRegistryString(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Valve\\Steam", L"InstallPath", KEY_WOW64_32KEY);
        if (!steamPath.empty()) {
            std::ifstream file(fs::path(steamPath) / "steamapps" / "libraryfolders.vdf");
            for (std::string line; std::getline(file, line);) {
                const auto key = line.find("\"path\"");
                if (key == std::string::npos) continue;
                const auto first = line.find('"', key + 6);
                if (first == std::string::npos) continue;
                const auto last = line.find('"', first + 1);
                if (last == std::string::npos) continue;
                std::string library;
                for (size_t i = first + 1; i < last; ++i) {
                    if (line[i] == '\\' && line[i + 1] == '\\') ++i;
                    library += line[i];
                }
                addRoot("Steam", fs::path(library) / "steamapps" / "common" / "rocketleague");
            }
        }

        auto programData = EnvVar("ProgramData");
        if (programData.empty()) programData = "C:\\ProgramData";
        const auto manifests = fs::path(programData) / "Epic" / "EpicGamesLauncher" / "Data" / "Manifests";
        std::error_code ec;
        for (auto it = fs::directory_iterator(manifests, ec); !ec && it != fs::directory_iterator(); it.increment(ec)) {
            if (it->path().extension() != ".item") continue;
            std::ifstream file(it->path());
            if (!file) continue;
            const auto item = nlohmann::json::parse(file, nullptr, false);
            if (!item.is_object() || !item.contains("InstallLocation") || !item["InstallLocation"].is_string()) continue;
            if ((item.contains("MandatoryAppFolderName") && item["MandatoryAppFolderName"] == "rocketleague") ||
                (item.contains("AppName") && item["AppName"] == "Sugar")) {
                addRoot("Epic Games", item["InstallLocation"].get<std::string>());
            }
        }

        const fs::path appData = EnvVar("APPDATA");
        const fs::path profile = EnvVar("USERPROFILE");
        if (!appData.empty())
            add("Heroic", FindConfigPathInLegendaryInstalled(appData / "heroic" / "legendaryConfig" / "legendary" / "installed.json"));
        if (!profile.empty()) {
            add("Legendary", FindConfigPathInLegendaryInstalled(profile / ".config" / "legendary" / "installed.json"));
            addRoot("Heroic", profile / "Games" / "Heroic" / "rocketleague");
        }

        for (const auto* library : {"C:\\Program Files (x86)\\Steam", "C:\\Program Files\\Steam", "D:\\SteamLibrary", "E:\\SteamLibrary"})
            addRoot("Steam", fs::path(library) / "steamapps" / "common" / "rocketleague");
        for (const auto* library : {"C:\\Program Files\\Epic Games", "D:\\Games\\Epic Games", "E:\\Games\\Epic Games"})
            addRoot("Epic Games", fs::path(library) / "rocketleague");
        return found;
    }

    Discovery DetectInstallations() {
        return {DetectConfigPathFromRunningProcess(), InstalledConfigs()};
    }

    std::string DetectConfigPath() {
        auto running = DetectConfigPathFromRunningProcess();
        if (!running.empty()) return running;
        auto installed = InstalledConfigs();
        return installed.size() == 1 ? std::move(installed.front().path) : std::string{};
    }

    std::string ResolveConfigPath(const std::string& savedPath) {
        return savedPath.empty() ? DetectConfigPath() : savedPath;
    }

    CheckResult CheckConfig(const std::string& savedPath, int expectedPort, Discovery discovery) {
        auto& installed = discovery.installations;
        auto& running = discovery.runningPath;
        if (!running.empty()) running = StatsApiIni::EffectiveConfigPath(running).string();
        const std::string& selected = !savedPath.empty() ? savedPath : running.empty() && installed.size() == 1 ? installed.front().path
                                                                                                                : running;
        auto result = VerifyConfig(selected, expectedPort);
        if (selected.empty() && installed.size() > 1) result.message = "Choose which Rocket League installation to use.";
        result.rlRunning = result.rlRunning || !running.empty();

        const auto include = [&](std::string& path) {
            if (path.empty()) return std::string{};
            for (const auto& entry : installed) {
                if (SameConfig(path, entry.path)) {
                    path = entry.path;
                    return entry.launcher;
                }
            }
            auto launcher = LauncherFromPath(path);
            if (!ExistingConfig(path).empty()) installed.push_back({launcher, path});
            return launcher;
        };
        include(running);
        result.launcher = include(result.path);
        result.runningPath = std::move(running);
        result.installations = std::move(installed);
        return result;
    }

    static std::optional<std::vector<std::string>> ReadLines(const std::filesystem::path& path) {
        std::ifstream file{path};
        if (!file.is_open()) return std::nullopt;
        std::vector<std::string> lines;
        for (std::string line; std::getline(file, line);)
            lines.push_back(std::move(line));
        if (file.bad()) return std::nullopt;
        return lines;
    }

    int WebPort(const std::string& savedPath) {
        constexpr int gameDefault = 49124;
        const auto lines = ReadLines(StatsApiIni::EffectiveConfigPath(ResolveConfigPath(savedPath)));
        return lines ? StatsApiIni::ReadExporterValues(*lines).webPort.value_or(gameDefault) : gameDefault;
    }

    CheckResult VerifyConfig(const std::string& requestedPath, int expectedPort) {
        CheckResult result;
        result.expectedPort = expectedPort;
        result.rlRunning = IsRocketLeagueRunning();
        if (requestedPath.empty()) {
            result.status = Status::NotFound;
            result.message = "Stats API config file path is empty.";
            return result;
        }
        const std::string filePath = StatsApiIni::EffectiveConfigPath(std::filesystem::path(requestedPath)).string();
        result.path = filePath;

        if (!PathExists(filePath)) {
            result.status = Status::NotFound;
            result.message = "Stats API config file not found.";
            return result;
        }

        const auto lines = ReadLines(filePath);
        if (!lines) {
            result.status = Status::ReadError;
            result.message = "Could not open Stats API config file for reading.";
            return result;
        }

        const StatsApiIni::ExporterValues values = StatsApiIni::ReadExporterValues(*lines);
        const bool hasPacketSendRate = values.packetSendRate.has_value();
        const bool hasPort = values.port.has_value();
        if (hasPacketSendRate) result.packetSendRate = *values.packetSendRate;
        if (hasPort) result.actualPort = *values.port;

        if (!hasPacketSendRate) {
            result.status = Status::MissingPacketSendRate;
            result.message = "PacketSendRate setting is missing in configuration.";
        } else if (result.packetSendRate <= 0.0f) {
            result.status = Status::DisabledPacketSendRate;
            result.message = "PacketSendRate is set to 0 (disabled).";
        } else if (result.packetSendRate != 30.0f) {
            result.status = Status::WrongPacketSendRate;
            result.message = "PacketSendRate is set to " + std::to_string(result.packetSendRate) + " (expected 30).";
        } else if (!hasPort) {
            result.status = Status::MissingPort;
            result.message = "Port setting is missing in configuration.";
        } else if (result.actualPort != expectedPort) {
            result.status = Status::WrongPort;
            result.message = "Port is misconfigured (found " + std::to_string(result.actualPort) + ", expected " + std::to_string(expectedPort) + ").";
        } else {
            result.status = Status::Valid;
            result.message = "Stats API is correctly configured.";
        }

        return result;
    }

} // namespace StatsApiConfig
