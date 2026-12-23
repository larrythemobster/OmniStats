#pragma once

#include <memory>
#include <string>
#include <thread>

class UiState;
struct UiStatus;
class DatabaseManager;
class MmrService;
class CurlImpersonate;
class AccountClient;
class AccountManagerService;
class StatsClient;
class SessionCoreThread;
class DiscordManager;
class InputManager;
class ReplayUploader;
class Overlay;
class RemoteConfig;
class TelemetryManager;
namespace Streaming {
    class Service;
}
namespace Tournaments {
    class TournamentScheduleService;
}

class App {
  public:
    App();
    ~App();

    App(const App&) = delete;
    App& operator=(const App&) = delete;

    int Run();
    void Stop();

  private:
    friend class ConsentStartupTest;

    bool OfferBackup(const std::string& dbPath, const std::string& account);
    void StartConsentedServices(const std::shared_ptr<UiStatus>& status);
    void StartConsentedServicesAsync();

    std::shared_ptr<UiState> m_state;
    std::shared_ptr<DatabaseManager> m_dbManager;
    std::shared_ptr<RemoteConfig> m_remoteConfig;
    std::shared_ptr<Tournaments::TournamentScheduleService> m_tournamentService;
    std::shared_ptr<TelemetryManager> m_telemetryManager;
    std::shared_ptr<MmrService> m_mmrFetcher;
    std::shared_ptr<CurlImpersonate> m_curlImpersonate;
    std::shared_ptr<AccountClient> m_accountClient;
    std::shared_ptr<AccountManagerService> m_accountManager;
    std::unique_ptr<SessionCoreThread> m_sessionCore;
    std::unique_ptr<StatsClient> m_statsClient;
    std::shared_ptr<DiscordManager> m_discordManager;
    std::unique_ptr<InputManager> m_inputManager;
    std::unique_ptr<ReplayUploader> m_uploader;
    std::unique_ptr<Overlay> m_overlay;
    std::unique_ptr<Streaming::Service> m_streaming;
    std::jthread m_consentStartup;

    bool m_saverStarted = false;
    bool m_stopped = false;
};
