#include "app/App.hpp"
#include "core/accounts/AccountManager.hpp"
#include "core/config/Config.hpp"
#include "core/config/StatsApiConfig.hpp"
#include "core/game/SeasonCalendar.hpp"
#include "core/state/SessionState.hpp"
#include "core/tournaments/TournamentSchedule.hpp"
#include "database/DatabaseManager.hpp"
#include "database/repository/DejaVuImporter.hpp"
#include "network/DiscordManager.hpp"
#include "network/ExternalUpdaterLauncher.hpp"
#include "network/api/AccountClient.hpp"
#include "network/api/RemoteConfig.hpp"
#include "network/api/ReplayUploader.hpp"
#include "network/api/StatsClient.hpp"
#include "network/mmr/MmrService.hpp"
#include "network/telemetry/TelemetryManager.hpp"
#include "network/http/CurlImpersonate.hpp"
#include "platform/InputManager.hpp"
#include "ui/Overlay.hpp"
#include "utils/Storage.hpp"

#include <algorithm>
#include <iostream>
#include <mutex>
#include <string>
#include <windows.h>

namespace {
    std::wstring WideFromUtf8(const std::string& utf8) {
        if (utf8.empty()) return {};
        const int count = MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), nullptr, 0);
        std::wstring result(static_cast<size_t>(std::max(count, 0)), L'\0');
        if (count > 0) MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), result.data(), count);
        return result;
    }
}

App::App() = default;

App::~App() {
    Stop();
}

int App::Run() {
    std::cout << "OmniStats Starting...\n";
    Config::Load();
    m_telemetryManager = std::make_shared<TelemetryManager>();
    ExternalUpdaterLauncher::SetTelemetryManager(m_telemetryManager);
    m_accountClient = std::make_shared<AccountClient>();

    // Network services wait for the Privacy Policy and Terms, which the first-run window collects.
    const bool consentedAtStartup = Config::HasCurrentConsent(Config::Read());
    if (consentedAtStartup) {
        m_accountClient->SyncFromConfig();
    }

    ConfigData startupUpdateConf = Config::Read();
    if (consentedAtStartup && startupUpdateConf.enable_auto_updates && ExternalUpdaterLauncher::RunStartupUpdateCheck()) {
        std::cout << "[Main] External updater launched for startup update.\n";
        return 0;
    }

    Config::InitSaver();
    m_saverStarted = true;

    m_state = std::make_shared<SessionState>();

    // Remember the selected MMR category from previous session
    ConfigData startupConf = Config::Read();
    MmrCategory liveCategory = StringToMmrCategory(startupConf.mmr_category);
    if (!startupConf.show_extra_playlists && IsExtraMmrCategory(liveCategory)) {
        liveCategory = MmrCategory::Best;
    }
    m_state->ui.rosterMmrCategory.store(liveCategory);

    MmrCategory graphCategory = StringToMmrCategory(startupConf.graph_mmr_category);
    if (graphCategory == MmrCategory::Best ||
        (!startupConf.show_extra_playlists && IsExtraMmrCategory(graphCategory))) {
        graphCategory = MmrCategory::TwoVTwo;
    }
    m_state->ui.graphMmrCategory.store(graphCategory);
    m_state->history.SetShowLifetimeGraph(startupConf.graph_default_lifetime);

    MmrCategory rankProgressCategory = StringToMmrCategory(startupConf.rank_progress_mmr_category);
    if (!startupConf.show_extra_playlists && IsExtraMmrCategory(rankProgressCategory)) {
        rankProgressCategory = MmrCategory::TwoVTwo;
    }
    m_state->ui.rankProgressMmrCategory.store(rankProgressCategory);

    // Stats API config check
    std::string apiPath = startupConf.rocket_league_stats_api_config_path;
    if (apiPath.empty()) {
        apiPath = StatsApiConfig::DetectConfigPath();
    }
    StatsApiConfig::CheckResult checkRes = StatsApiConfig::VerifyConfig(apiPath, startupConf.port);
    {
        std::lock_guard<std::mutex> lock(m_state->ui.statsApiMutex);
        m_state->ui.statsApiResult = checkRes;
        m_state->ui.statsApiChecked.store(true);
    }
    if (checkRes.status == StatsApiConfig::Status::Valid) {
        std::cout << "[StatsApiConfig] Rocket League Stats API config is valid.\n";
    } else {
        std::cout << "[StatsApiConfig] Rocket League Stats API config check failed: " << StatsApiConfig::GetStatusMessage(checkRes.status) << "\n";
    }

    m_dbManager = std::make_shared<DatabaseManager>();
    const std::string dbPath = Storage::GetDataDirectory() + Storage::APP_NAME + ".db";
    if (!m_dbManager->Initialize(dbPath, startupConf.last_primary_id)) {
        std::cerr << "[Database] Initialization failed. Match recording is unavailable.\n";
        const std::wstring message =
            L"OmniStats could not open your match database, so it cannot record matches.\n\n" +
            WideFromUtf8(m_dbManager->InitializationError()) + L"\n\nDatabase file:\n" + WideFromUtf8(dbPath) +
            L"\n\nIf the file is damaged, rename it and restart OmniStats to begin a new database. "
            L"The renamed file keeps your existing history.";
        MessageBoxW(nullptr, message.c_str(), L"OmniStats database error", MB_OK | MB_ICONERROR);
        return 1;
    }
    if (m_dbManager->SchemaUpgradeIncomplete()) {
        std::cerr << "[Database] Schema upgrade incomplete; running on the older schema until the next launch retries it.\n";
        m_state->ui.databaseUpgradeIncomplete.store(true);
    }
    {
        const ConfigData conf = Config::Read();
        std::vector<std::string> localAccounts = conf.known_primary_ids;
        localAccounts.insert(localAccounts.begin(), conf.last_primary_id);
        m_dbManager->AsyncOfferDejaVuImport(database::repository::DejaVuImporter::DefaultPlayerCounterPath(), std::move(localAccounts));
    }

    m_remoteConfig = std::make_shared<RemoteConfig>();
    m_remoteConfig->SetSnapshotCallback([db = std::weak_ptr<DatabaseManager>(m_dbManager)](const RemoteConfigData& config) {
        if (!config.season) return;
        if (const auto manager = db.lock()) {
            (void)manager->UpsertSeasons(SeasonCalendar::Merge({}, *config.season));
        }
    });
    m_tournamentService = std::make_shared<Tournaments::TournamentScheduleService>();

    m_dbManager->SetTelemetryManager(m_telemetryManager);
    m_accountClient->SetTelemetryManager(m_telemetryManager);
    m_tournamentService->SetAccountClient(m_accountClient);

    if (consentedAtStartup) StartConsentedServices();

    // Start Backend Threads
    m_curlImpersonate = std::make_shared<CurlImpersonate>();
    m_mmrFetcher = std::make_shared<MmrService>(m_state, m_dbManager, m_accountClient, nullptr, nullptr, MmrTimings{}, m_curlImpersonate);
    m_mmrFetcher->Start();

    m_accountManager = std::make_shared<AccountManagerService>(m_dbManager, m_mmrFetcher);
    m_accountManager->Start();
    m_accountManager->QueueStartupRefresh();

    m_statsClient = std::make_unique<StatsClient>(m_state, m_mmrFetcher, m_dbManager);
    m_statsClient->SetAccountManager(m_accountManager);
    m_statsClient->SetTelemetryManager(m_telemetryManager);

    if (Config::ReadFlag(&ConfigData::discord_rpc_enabled)) {
        m_discordManager = std::make_shared<DiscordManager>(m_state, m_telemetryManager);
        m_discordManager->Initialize();
        m_statsClient->SetDiscordManager(m_discordManager);
    }
    m_statsClient->Start();

    m_inputManager = std::make_unique<InputManager>(m_state, m_telemetryManager);
    m_inputManager->Start();

    m_uploader = std::make_unique<ReplayUploader>(m_state, m_dbManager, m_telemetryManager);
    m_uploader->Start();

    m_overlay = std::make_unique<Overlay>(m_state, m_dbManager, m_accountManager, m_remoteConfig, m_tournamentService, m_telemetryManager, m_accountClient);
    if (!m_overlay->Initialize()) {
        return 1;
    }

    if (!consentedAtStartup) {
        m_overlay->SetConsentHandler([this] { StartConsentedServicesAsync(); });
    }

    m_overlay->RunLoop();

    Stop();
    return 0;
}

void App::StartConsentedServices() {
    if (!Config::ReadFlag(&ConfigData::enable_auto_updates)) {
        ExternalUpdaterLauncher::StartBackgroundUpdateCheck(
            m_state, ExternalUpdaterLauncher::BackgroundUpdateCheckReason::Initial);
    }
    m_telemetryManager->Initialize(m_dbManager);
    if (m_dbManager->SchemaUpgradeIncomplete()) {
        m_telemetryManager->RecordMilestone(TelemetryManager::Milestone::DatabaseUpgradeFailed);
    }
    if (m_state->ui.statsApiChecked.load()) {
        std::lock_guard<std::mutex> lock(m_state->ui.statsApiMutex);
        m_telemetryManager->RecordStatsApiCheck(m_state->ui.statsApiResult.status);
    }
    m_remoteConfig->Start();
    m_tournamentService->Start();
}

void App::StartConsentedServicesAsync() {
    m_consentStartup = std::jthread([this] {
        try {
            m_accountClient->SyncFromConfig();
            StartConsentedServices();
        } catch (const std::exception& e) {
            std::cerr << "[Main] Could not start consented services: " << e.what() << "\n";
        }
    });
}

void App::Stop() {
    if (m_stopped) return;
    m_stopped = true;
    if (m_consentStartup.joinable()) m_consentStartup.join();

    std::cout << "[Main] Shutting down components...\n";
    if (m_overlay) m_overlay->ShutdownBackgroundTasks();
    ExternalUpdaterLauncher::ShutdownBackgroundTasks();
    if (m_inputManager) {
        if (m_inputManager->Stop() == InputManager::StopResult::TimedOut) {
            std::cout << "[Main] InputManager shutdown timed out.\n";
        } else {
            std::cout << "[Main] InputManager stopped.\n";
        }
    }
    if (m_statsClient) {
        m_statsClient->Stop();
        std::cout << "[Main] StatsClient stopped.\n";
    }
    if (m_mmrFetcher) {
        m_mmrFetcher->Stop();
        std::cout << "[Main] MmrService stopped.\n";
    }
    if (m_accountManager) {
        m_accountManager->Stop();
        std::cout << "[Main] AccountManager stopped.\n";
    }
    if (m_discordManager) {
        m_discordManager->Shutdown();
        std::cout << "[Main] DiscordManager stopped.\n";
    }
    if (m_uploader) {
        m_uploader->Stop();
        std::cout << "[Main] ReplayUploader stopped.\n";
    }
    if (m_tournamentService) {
        m_tournamentService->Stop();
    }
    if (m_accountClient) m_accountClient->Shutdown();
    if (m_remoteConfig) {
        m_remoteConfig->Shutdown();
    }
    if (m_telemetryManager) {
        m_telemetryManager->Shutdown();
        std::cout << "[Main] TelemetryManager stopped.\n";
    }
    if (m_saverStarted) {
        Config::ShutdownSaver();
        m_saverStarted = false;
        std::cout << "[Main] Config Saver stopped.\n";
    }
    std::cout << "[Main] Cleanup complete. Exiting.\n";
}
