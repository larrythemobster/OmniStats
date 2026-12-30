#include "ExternalUpdaterLauncher.hpp"
#include "ui/UiState.hpp"
#include "core/state/LiveMatchStore.hpp"
#include "core/config/AppVersion.hpp"
#include "network/telemetry/TelemetryManager.hpp"
#include "updater/UpdateHandoff.hpp"
#include "utils/ShutdownJoin.hpp"
#include "utils/Storage.hpp"
#include <algorithm>
#include <atomic>
#include <fstream>
#include <iostream>
#include <mutex>
#include <optional>
#include <utility>
#include <string>
#include <thread>
#include <windows.h>

namespace {

    constexpr const char* kUpdaterExeName = "OmniStatsUpdater.exe";
    constexpr const char* kUpdaterMissingMessage =
        "OmniStatsUpdater.exe is missing from the OmniStats installation. Please reinstall OmniStats.";
    constexpr UINT kUpdaterMessageBoxFlags = MB_OK | MB_ICONWARNING | MB_SETFOREGROUND;
    constexpr DWORD kUpdateCheckTimeoutMs = 20000;
    constexpr DWORD kUpdateAvailableExitCode = 0;
    constexpr DWORD kNoUpdateExitCode = 1;
    constexpr ULONGLONG kSettingsUpdateCheckIntervalMs = 5ULL * 60ULL * 1000ULL;
    constexpr ULONGLONG kPeriodicUpdateCheckIntervalMs = 60ULL * 60ULL * 1000ULL;
    constexpr ULONGLONG kFailedUpdateCheckRetryMs = 5ULL * 60ULL * 1000ULL;

    enum class UpdateCheckResult {
        UpdateAvailable,
        UpToDate,
        Failed
    };

    std::optional<ExternalUpdaterLauncher::UpdateRequest> g_request;
    HANDLE g_preparation = nullptr;
    HANDLE g_approval = nullptr;

    void ResetPreparation() {
        if (g_approval) CloseHandle(std::exchange(g_approval, nullptr));
        if (g_preparation) CloseHandle(std::exchange(g_preparation, nullptr));
        g_request.reset();
    }

    void QueueUpdate(UiState& state, bool automatic) {
        if (g_request) return;
        std::lock_guard lock(state.status->updateMutex);
        g_request.emplace(state.status->updateAvailableVersion, automatic);
        state.ui.updateDownloading = true;
        state.status->updateDownloadFailed.store(false);
    }

    std::string PendingInstallPath() {
        return Storage::GetDataDirectory() + "pending-install.txt";
    }

    std::mutex g_updateThreadMutex;
    std::thread g_updateThread;
    struct BackgroundCheckState {
        std::atomic<bool> inProgress{false};
        std::atomic<bool> cancelled{false};
        std::atomic<ULONGLONG> lastSuccessfulCheckMs{0};
        unsigned failures = 0;
    };
    const auto g_backgroundCheck = std::make_shared<BackgroundCheckState>();
    std::atomic<ULONGLONG> g_lastUpdateCheckAttemptMs{0};

    std::string GetCurrentExecutablePath() {
        char path[MAX_PATH] = {0};
        DWORD length = GetModuleFileNameA(NULL, path, MAX_PATH);
        if (length == 0 || length >= MAX_PATH) {
            return "";
        }
        return std::string(path, length);
    }
    std::atomic<std::shared_ptr<TelemetryManager>> s_telemetry;

    std::string GetDirectoryForPath(const std::string& path) {
        size_t lastSlash = path.find_last_of("\\/");
        if (lastSlash == std::string::npos) {
            return ".";
        }
        return path.substr(0, lastSlash);
    }

    bool FileExists(const std::string& path) {
        DWORD attributes = GetFileAttributesA(path.c_str());
        return attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_DIRECTORY) == 0;
    }

    // The main application never downloads, refreshes, stages, or replaces the updater.
    // It only launches the side-by-side updater provisioned by the OmniStats installer.
    bool FindUpdaterExecutable(std::string& updaterPath) {
        const std::string currentExePath = GetCurrentExecutablePath();
        if (currentExePath.empty()) {
            updaterPath.clear();
            return false;
        }

        const std::string candidate = GetDirectoryForPath(currentExePath) + "\\" + kUpdaterExeName;
        if (!FileExists(candidate)) {
            updaterPath.clear();
            return false;
        }

        updaterPath = candidate;
        return true;
    }

    void ShowUpdaterMissingMessage() {
        MessageBoxA(NULL, kUpdaterMissingMessage, "OmniStats Update", kUpdaterMessageBoxFlags);
    }

    std::string GetUpdateCheckResultPath() {
        char tempPath[MAX_PATH] = {0};
        DWORD length = GetTempPathA(MAX_PATH, tempPath);
        if (length == 0 || length >= MAX_PATH) {
            return "";
        }

        return std::string(tempPath, length) + "OmniStats-update-check-" +
               std::to_string(GetCurrentProcessId()) + ".txt";
    }

    std::string ReadFirstLine(const std::string& path) {
        std::ifstream in(path);
        if (!in.is_open()) {
            return "";
        }

        std::string line;
        std::getline(in, line);
        while (!line.empty() && (line.back() == '\r' || line.back() == '\n' || line.back() == ' ' || line.back() == '\t')) {
            line.pop_back();
        }
        return line;
    }

    bool LaunchUpdater(const std::string& arguments, HANDLE* processHandle, HANDLE approvalReader = nullptr) {
        std::string updaterPath;
        if (!FindUpdaterExecutable(updaterPath)) {
            return false;
        }

        STARTUPINFOA si = {sizeof(si)};
        PROCESS_INFORMATION pi = {};
        std::string commandLine = "\"" + updaterPath + "\"";
        if (!arguments.empty()) {
            commandLine += " ";
            commandLine += arguments;
        }
        const std::string workingDirectory = GetDirectoryForPath(updaterPath);
        const bool started = approvalReader
                                 ? UpdateHandoff::StartPreparation(updaterPath.c_str(), commandLine.data(), workingDirectory.c_str(), approvalReader, pi)
                                 : CreateProcessA(updaterPath.c_str(), commandLine.data(), nullptr, nullptr, FALSE, 0, nullptr,
                                                  workingDirectory.c_str(), &si, &pi) != FALSE;
        if (!started) {
            std::cout << "[UpdaterLauncher] Failed to launch installed updater. Error: " << GetLastError() << "\n";
            return false;
        }

        CloseHandle(pi.hThread);
        *processHandle = pi.hProcess;
        return true;
    }

    UpdateCheckResult RunInstalledUpdaterCheck(std::string& latestVersion,
                                               const std::shared_ptr<TelemetryManager>& telemetry,
                                               const BackgroundCheckState* state = nullptr) {
        latestVersion.clear();
        if (state && state->cancelled.load()) return UpdateCheckResult::Failed;

        std::string updaterPath;
        if (!FindUpdaterExecutable(updaterPath)) {
            std::cout << "[UpdaterLauncher] Installed updater not found; skipping update check.\n";
            if (telemetry) telemetry->RecordUpdaterEvent("update_check_failed", "", "updater_missing", AppVersion::Current);
            return UpdateCheckResult::Failed;
        }

        const std::string resultPath = GetUpdateCheckResultPath();
        if (resultPath.empty()) {
            std::cout << "[UpdaterLauncher] Failed to create updater check result path.\n";
            return UpdateCheckResult::Failed;
        }
        DeleteFileA(resultPath.c_str());

        HANDLE processHandle = nullptr;
        const std::string arguments = "--check --result-file \"" + resultPath + "\"";
        if (!LaunchUpdater(arguments, &processHandle) || !processHandle) {
            DeleteFileA(resultPath.c_str());
            if (telemetry) telemetry->RecordUpdaterEvent("update_check_failed", "", "launch_failed", AppVersion::Current);
            return UpdateCheckResult::Failed;
        }

        bool cancelled = false;
        const ULONGLONG deadline = GetTickCount64() + kUpdateCheckTimeoutMs;
        DWORD waitResult = WAIT_TIMEOUT;
        while ((waitResult = WaitForSingleObject(processHandle, 100)) == WAIT_TIMEOUT) {
            cancelled = state && state->cancelled.load();
            if (cancelled || GetTickCount64() >= deadline) break;
        }
        if (waitResult != WAIT_OBJECT_0) {
            std::cout << "[UpdaterLauncher] Installed updater check " << (cancelled ? "cancelled" : "timed out") << ".\n";
            TerminateProcess(processHandle, 1);
            CloseHandle(processHandle);
            DeleteFileA(resultPath.c_str());
            if (telemetry && !cancelled) {
                telemetry->RecordUpdaterEvent("update_check_failed", "", "timeout", AppVersion::Current);
            }
            return UpdateCheckResult::Failed;
        }

        DWORD exitCode = static_cast<DWORD>(-1);
        if (!GetExitCodeProcess(processHandle, &exitCode)) {
            std::cout << "[UpdaterLauncher] Failed to read updater check exit code. Error: " << GetLastError() << "\n";
            CloseHandle(processHandle);
            DeleteFileA(resultPath.c_str());
            return UpdateCheckResult::Failed;
        }
        CloseHandle(processHandle);

        latestVersion = ReadFirstLine(resultPath);
        DeleteFileA(resultPath.c_str());

        if (exitCode == kUpdateAvailableExitCode && !latestVersion.empty()) {
            return UpdateCheckResult::UpdateAvailable;
        }
        if (exitCode == kNoUpdateExitCode && !latestVersion.empty()) {
            return UpdateCheckResult::UpToDate;
        }

        std::cout << "[UpdaterLauncher] Installed updater check failed with exit code " << exitCode << ".\n";
        return UpdateCheckResult::Failed;
    }

    ULONGLONG MinimumIntervalFor(ExternalUpdaterLauncher::BackgroundUpdateCheckReason reason) {
        switch (reason) {
        case ExternalUpdaterLauncher::BackgroundUpdateCheckReason::AutoInstall:
        case ExternalUpdaterLauncher::BackgroundUpdateCheckReason::Initial:
            return 0;
        case ExternalUpdaterLauncher::BackgroundUpdateCheckReason::SettingsOpened:
            return kSettingsUpdateCheckIntervalMs;
        case ExternalUpdaterLauncher::BackgroundUpdateCheckReason::Periodic:
            return kPeriodicUpdateCheckIntervalMs;
        }
        return kPeriodicUpdateCheckIntervalMs;
    }

    constexpr DWORD kStatsApiRepairTimeoutMs = 10 * 60 * 1000;

    bool RunStatsApiRepair(const std::string& filePath, int expectedPort, std::stop_token stop) {
        if (filePath.empty()) {
            return false;
        }

        HANDLE processHandle = nullptr;
        const std::string arguments = "--repair-stats-api \"" + filePath + "\" " +
                                      std::to_string(expectedPort);
        if (!LaunchUpdater(arguments, &processHandle) || !processHandle) {
            return false;
        }

        unsigned long exitCode = static_cast<unsigned long>(-1);
        const bool exited = ExternalUpdaterLauncher::WaitForRepairProcess(processHandle, stop, kStatsApiRepairTimeoutMs, exitCode);
        CloseHandle(processHandle);
        return exited && exitCode == 0;
    }

    void JoinBackgroundThread() {
        std::lock_guard<std::mutex> lock(g_updateThreadMutex);
        g_backgroundCheck->cancelled.store(true);
        ShutdownJoin::JoinUntil(g_updateThread, ShutdownJoin::Deadline(), "UpdaterLauncher");
    }
    struct BackgroundThreadGuard {
        ~BackgroundThreadGuard() {
            JoinBackgroundThread();
        }
    } g_backgroundThreadGuard;

} // namespace

namespace ExternalUpdaterLauncher {
    void SetTelemetryManager(std::shared_ptr<TelemetryManager> tm) {
        s_telemetry.store(std::move(tm));
    }

    bool IsBackgroundUpdateCheckDue(BackgroundUpdateCheckReason reason, uint64_t now,
                                    uint64_t lastAttempt, uint64_t lastSuccess, unsigned failures) {
        if (failures) {
            const auto exponent = reason == BackgroundUpdateCheckReason::SettingsOpened ? 0u : (std::min)(failures - 1, 4u);
            const auto delay = (std::min)(kFailedUpdateCheckRetryMs << exponent, kPeriodicUpdateCheckIntervalMs);
            if (now - lastAttempt < delay) return false;
        }
        const auto minimumInterval = MinimumIntervalFor(reason);
        return minimumInterval == 0 || lastSuccess == 0 || now - lastSuccess >= minimumInterval;
    }

    bool StartBackgroundUpdateCheck(std::shared_ptr<UiStatus> status, BackgroundUpdateCheckReason reason) {
        if (!status) {
            return false;
        }

        std::lock_guard<std::mutex> lock(g_updateThreadMutex);
        const ULONGLONG now = GetTickCount64();
        if (g_backgroundCheck->inProgress.load() ||
            !IsBackgroundUpdateCheckDue(reason, now, g_lastUpdateCheckAttemptMs.load(std::memory_order_relaxed),
                                        g_backgroundCheck->lastSuccessfulCheckMs.load(std::memory_order_relaxed),
                                        g_backgroundCheck->failures)) return false;
        g_lastUpdateCheckAttemptMs.store(now, std::memory_order_relaxed);
        g_backgroundCheck->cancelled.store(false);
        g_backgroundCheck->inProgress.store(true);
        if (g_updateThread.joinable()) {
            g_updateThread.join();
        }
        try {
            g_updateThread = std::thread([status = std::move(status), state = g_backgroundCheck,
                                          telemetry = s_telemetry.load(), reason] {
                std::string latestVersion;
                const UpdateCheckResult result = RunInstalledUpdaterCheck(latestVersion, telemetry, state.get());

                if (result == UpdateCheckResult::Failed) {
                    if (!state->cancelled.load()) state->failures = (std::min)(state->failures + 1, 5u);
                } else if (!state->cancelled.load()) {
                    state->failures = 0;
                    state->lastSuccessfulCheckMs.store(GetTickCount64(), std::memory_order_relaxed);
                    const bool updateAvailable = result == UpdateCheckResult::UpdateAvailable;
                    {
                        std::lock_guard<std::mutex> lock(status->updateMutex);
                        status->updateAvailableVersion = updateAvailable ? latestVersion : std::string{};
                        status->updateAvailable.store(updateAvailable);
                    }
                    status->updateChecked.store(true);
                    if (!updateAvailable) {
                        DeleteFileA(PendingInstallPath().c_str());
                        status->updateDownloadFailed.store(false);
                    } else if (reason == BackgroundUpdateCheckReason::AutoInstall) {
                        if (ReadFirstLine(PendingInstallPath()) == latestVersion) {
                            status->updateDownloadFailed.store(true);
                        } else {
                            status->autoUpdateRequested.store(true);
                        }
                    }
                }

                std::cout << "[UpdaterLauncher] Background updater check finished. Result: "
                          << (result == UpdateCheckResult::UpdateAvailable ? "update available"
                              : result == UpdateCheckResult::UpToDate      ? "up to date"
                                                                           : "failed")
                          << (latestVersion.empty() ? "" : ", latest version: ") << latestVersion << "\n";
                state->inProgress.store(false);
            });
        } catch (...) {
            g_backgroundCheck->inProgress.store(false);
            throw;
        }
        return true;
    }

    void StartInteractiveUpdate(UiState& state) {
        QueueUpdate(state, false);
    }

    void CancelUpdate(UiState& state) {
        state.status->autoUpdateRequested.store(false);
        state.ui.updateDownloading = false;
        ResetPreparation();
    }

    void PollUpdatePreparation(UiState& state, bool consented, bool autoUpdatesEnabled) {
        if (state.status->autoUpdateRequested.load() && state.status->autoUpdateRequested.exchange(false))
            QueueUpdate(state, true);
        if (!g_request) return;

        using Step = UpdateRequest::Step;
        const auto next = [&] {
            return g_request->Next(state.liveMatch->GetSnapshot()->inMatch, consented, autoUpdatesEnabled);
        };
        const auto& version = g_request->Version();
        switch (next()) {
        case Step::Cancel:
            CancelUpdate(state);
            return;
        case Step::Wait:
            return;
        case Step::Prepare: {
            HANDLE reader = nullptr;
            if (!UpdateHandoff::OpenPipe(reader, g_approval)) break;
            const std::string args = "--prepare-deferred-update " + std::to_string(GetCurrentProcessId()) +
                                     " --approval-pipe " + std::to_string(reinterpret_cast<uintptr_t>(reader)) +
                                     (version.empty() ? "" : " --target-version " + version);
            const bool started = LaunchUpdater(args, &g_preparation, reader);
            CloseHandle(reader);
            if (!started) {
                ShowUpdaterMissingMessage();
                break;
            }
            g_request->Started();
            return;
        }
        case Step::Poll: {
            const DWORD wait = WaitForSingleObject(g_preparation, 0);
            if (wait == WAIT_TIMEOUT) return;
            DWORD code = 0;
            if (wait != WAIT_OBJECT_0 || !GetExitCodeProcess(g_preparation, &code) || code != 0) break;
            CloseHandle(std::exchange(g_preparation, nullptr));
            g_request->Prepared();
            return;
        }
        case Step::Handoff: {
            // A rollback leaves the same release available. Require an explicit retry in that case.
            const auto marker = PendingInstallPath();
            if (!version.empty() && !Storage::WriteFileAtomically(marker, version)) break;
            const bool deferred = next() == Step::Wait;
            if (!deferred && UpdateHandoff::Approve(g_approval)) {
                state.ui.appExitRequested = true;
                state.ui.updateDownloading = false;
                ResetPreparation();
                return;
            }
            if (!version.empty()) DeleteFileA(marker.c_str());
            if (deferred) return;
            break;
        }
        }
        state.ui.updateDownloading = false;
        state.status->updateDownloadFailed.store(true);
        ResetPreparation();
    }

    bool RepairStatsApiConfig(const std::string& filePath, int expectedPort, std::stop_token stop) {
        return RunStatsApiRepair(filePath, expectedPort, std::move(stop));
    }

    bool WaitForRepairProcess(void* processHandle, std::stop_token stop, unsigned long timeoutMs, unsigned long& exitCode) {
        constexpr DWORD kPollMs = 250;
        const ULONGLONG deadline = GetTickCount64() + timeoutMs;
        while (true) {
            const DWORD waitResult = WaitForSingleObject(processHandle, kPollMs);
            if (waitResult == WAIT_OBJECT_0) break;
            if (waitResult != WAIT_TIMEOUT || stop.stop_requested() || GetTickCount64() >= deadline) return false;
        }
        DWORD code = 0;
        if (!GetExitCodeProcess(processHandle, &code)) return false;
        exitCode = code;
        return true;
    }

    void ShutdownBackgroundTasks() {
        JoinBackgroundThread();
        ResetPreparation();
        s_telemetry.store(nullptr);
    }

} // namespace ExternalUpdaterLauncher
