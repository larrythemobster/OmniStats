#pragma once
#include <cstdint>
#include <memory>
#include <stop_token>
#include <string>

class TelemetryManager;

class UiState;
struct UiStatus;

namespace ExternalUpdaterLauncher {

    enum class BackgroundUpdateCheckReason {
        AutoInstall,
        Initial,
        SettingsOpened,
        Periodic
    };

    bool IsBackgroundUpdateCheckDue(BackgroundUpdateCheckReason reason, uint64_t now,
                                    uint64_t lastAttempt, uint64_t lastSuccess, unsigned failures);

    class PeriodicUpdateCheckPoll {
      public:
        bool Due(uint64_t nowMs, bool consented) {
            if (!consented || nowMs < m_nextPollMs) return false;
            m_nextPollMs = nowMs + 60'000;
            return true;
        }

      private:
        uint64_t m_nextPollMs = 0;
    };

    void SetTelemetryManager(std::shared_ptr<TelemetryManager> tm);
    void PollUpdatePreparation(UiState& state);
    bool StartBackgroundUpdateCheck(std::shared_ptr<UiStatus> status,
                                    BackgroundUpdateCheckReason reason = BackgroundUpdateCheckReason::Initial);
    void StartInteractiveUpdate(UiState& state);
    // Waits for the elevated updater; returns false if it fails, times out, or `stop` is requested.
    bool RepairStatsApiConfig(const std::string& filePath, int expectedPort, std::stop_token stop);
    bool WaitForRepairProcess(void* processHandle, std::stop_token stop, unsigned long timeoutMs, unsigned long& exitCode);
    void ShutdownBackgroundTasks();

} // namespace ExternalUpdaterLauncher
