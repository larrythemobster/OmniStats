#include "app/App.hpp"
#include "core/accounts/AccountManager.hpp"
#include "core/config/Config.hpp"
#include "core/config/StatsApiConfig.hpp"
#include "core/game/SeasonCalendar.hpp"
#include "core/session/SessionCore.hpp"
#include "ui/UiState.hpp"
#include "core/state/LiveMatchStore.hpp"
#include "core/pro/EntitlementService.hpp"
#include "network/telemetry/SummaryService.hpp"
#include "network/api/PollService.hpp"
#include "core/tournaments/TournamentSchedule.hpp"
#include "database/AutoBackup.hpp"
#include "database/DatabaseManager.hpp"
#include "database/repository/DejaVuImporter.hpp"
#include "network/DiscordManager.hpp"
#include "network/ExternalUpdaterLauncher.hpp"
#include "network/api/AccountClient.hpp"
#include "network/api/RemoteConfig.hpp"
#include "network/api/ReplayUploader.hpp"
#include "network/api/StatsClient.hpp"
#include "network/mmr/MmrService.hpp"
#include "network/mmr/OmniNetPlayerSearch.hpp"
#include "network/mmr/OmniNetRankHistory.hpp"
#include "network/telemetry/TelemetryManager.hpp"
#include "network/http/CurlImpersonate.hpp"
#include "platform/InputManager.hpp"
#include "ui/Overlay.hpp"
#include "ui/streaming/StreamingService.hpp"
#include "utils/Storage.hpp"
#include "utils/ShutdownJoin.hpp"

#include <algorithm>
#include <ctime>
#include <format>
#include <iostream>
#include <iterator>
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

bool App::OfferBackup(const std::string& dbPath, const std::string& account) {
    const auto backup = database::AutoBackup::NewestUsable(dbPath);
    if (!backup) return false;
    const auto when = static_cast<std::time_t>(backup->createdAtUnix);
    std::tm local{};
    localtime_s(&local, &when);
    wchar_t date[64]{};
    std::wcsftime(date, std::size(date), L"%d %b %Y, %H:%M", &local);
    const auto message = std::format(L"OmniStats could not open your match database.\n\n{}\n\n"
                                     L"Restore this {} from {}?\n{} ({:.1f} MiB)\n\nThe current file will be kept in the backups folder.",
                                     WideFromUtf8(m_dbManager->InitializationError()), backup->replaced ? L"pre-restore copy" : L"weekly backup",
                                     date, WideFromUtf8(backup->name), static_cast<double>(backup->bytes) / 1048576.0);
    if (MessageBoxW(nullptr, message.c_str(), L"OmniStats database error", MB_YESNO | MB_DEFBUTTON2 | MB_ICONWARNING | MB_SETFOREGROUND) != IDYES) return false;
    const auto restored = database::AutoBackup::Restore(dbPath, backup->name);
    if (!restored.ok) {
        MessageBoxW(nullptr, WideFromUtf8(restored.error).c_str(), L"OmniStats could not restore this backup", MB_OK | MB_ICONERROR);
        return false;
    }
    if (!m_dbManager->Initialize(dbPath, account)) return false;
    m_state->ui.startupNotices.push_back({"Restored your match history from the backup."});
    return true;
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

    Config::InitSaver();
    m_saverStarted = true;

    ConfigData startupConf = Config::Read();
    m_state = std::make_shared<UiState>(startupConf.last_primary_id);
    if (consentedAtStartup && startupConf.enable_auto_updates) {
        ExternalUpdaterLauncher::StartBackgroundUpdateCheck(
            m_state->status, ExternalUpdaterLauncher::BackgroundUpdateCheckReason::AutoInstall);
    }
    m_state->ui.showLifetimeGraph = startupConf.graph_default_lifetime;
    m_state->ui.announceUpdates = true;
    if (Config::LastLoadProblem() == Config::LoadProblem::Damaged)
        m_state->ui.startupNotices.push_back({"Your settings file was damaged, so settings are back to defaults. The old file is saved as config.json.corrupt in the OmniStats data folder.", true});
    else if (Config::LastLoadProblem() == Config::LoadProblem::Unreadable)
        m_state->ui.startupNotices.push_back({"Your settings file couldn't be read, so changes won't be saved. Close other programs that may be using it, then restart OmniStats.", true});

    const auto checkRes = StatsApiConfig::CheckConfig(startupConf.rocket_league_stats_api_config_path, startupConf.port);
    {
        std::lock_guard<std::mutex> lock(m_state->status->statsApiMutex);
        m_state->status->statsApiResult = checkRes;
        m_state->status->statsApiChecked.store(true);
    }
    if (checkRes.status == StatsApiConfig::Status::Valid) {
        std::cout << "[StatsApiConfig] Rocket League Stats API config is valid.\n";
    } else {
        std::cout << "[StatsApiConfig] Rocket League Stats API config check failed: " << StatsApiConfig::GetStatusMessage(checkRes.status) << "\n";
    }

    m_dbManager = std::make_shared<DatabaseManager>();
    const std::string dbPath = Storage::GetDataDirectory() + Storage::APP_NAME + ".db";
    if (const auto restored = database::AutoBackup::ApplyRequestedRestore(dbPath)) {
        if (restored->pending) {
            MessageBoxW(nullptr, WideFromUtf8(restored->error).c_str(), L"OmniStats restore still pending", MB_OK | MB_ICONWARNING);
            return 1;
        }
        if (restored->ok)
            m_state->ui.startupNotices.push_back({"Restored your match history from the backup."});
        else
            m_state->ui.startupNotices.push_back({"Couldn't restore the backup: " + restored->error + ". Your current history is unchanged.", true});
    }
    bool opened = m_dbManager->Initialize(dbPath, startupConf.last_primary_id);
    if (!opened && !m_dbManager->RequiresNewerVersion()) opened = OfferBackup(dbPath, startupConf.last_primary_id);
    if (!opened) {
        std::cerr << "[Database] Initialization failed. Match recording is unavailable.\n";
        std::wstring message =
            L"OmniStats could not open your match database, so it cannot record matches.\n\n" +
            WideFromUtf8(m_dbManager->InitializationError()) + L"\n\nDatabase file:\n" + WideFromUtf8(dbPath);
        if (!m_dbManager->RequiresNewerVersion())
            message += L"\n\nIf the file is damaged, rename it and restart OmniStats to begin a new database. "
                       L"The renamed file keeps your existing history.";
        MessageBoxW(nullptr, message.c_str(), L"OmniStats database error", MB_OK | MB_ICONERROR);
        return 1;
    }
    {
        const ConfigData conf = Config::Read();
        if (conf.auto_backups) m_dbManager->AsyncBackUpIfDue();
        std::vector<std::string> localAccounts = conf.known_primary_ids;
        localAccounts.insert(localAccounts.begin(), conf.last_primary_id);
        m_dbManager->AsyncOfferDejaVuImport(database::repository::DejaVuImporter::DefaultPlayerCounterPath(), std::move(localAccounts));
    }

    m_remoteConfig = std::make_shared<RemoteConfig>();
    m_state->entitlements = std::make_shared<EntitlementService>(m_accountClient, m_remoteConfig);
    m_state->summaries = std::make_shared<SummaryService>(std::filesystem::path(Storage::GetDataDirectory()) / "match-summaries.json",
                                                          m_accountClient, m_state->entitlements, m_remoteConfig);
    m_dbManager->SetSummaryService(m_state->summaries);
    m_state->polls = std::make_shared<PollService>(m_accountClient);
    m_remoteConfig->SetSnapshotCallback([db = std::weak_ptr<DatabaseManager>(m_dbManager)](const RemoteConfigData& config) {
        if (!config.season) return;
        if (const auto manager = db.lock()) {
            (void)manager->UpsertSeasons(SeasonCalendar::Merge({}, *config.season));
        }
    });
    m_tournamentService = std::make_shared<Tournaments::TournamentScheduleService>();

    m_accountClient->SetTelemetryManager(m_telemetryManager);
    m_tournamentService->SetAccountClient(m_accountClient);
    m_curlImpersonate = std::make_shared<CurlImpersonate>();
    m_mmrFetcher = std::make_shared<MmrService>(m_state->liveMatch, m_accountClient, nullptr, nullptr, MmrTimings{}, m_curlImpersonate);

    m_accountManager = std::make_shared<AccountManagerService>(m_dbManager, m_mmrFetcher, nullptr, nullptr,
                                                               std::make_shared<OmniNetRankHistory>(m_accountClient), nullptr,
                                                               std::make_shared<OmniNetPlayerSearch>(m_accountClient));
#if OMNISTATS_ENABLE_DISCORD
    if (startupConf.discord_rpc_enabled) m_discordManager = std::make_shared<DiscordManager>(m_telemetryManager);
#endif
    m_sessionCore = std::make_unique<SessionCoreThread>(m_state, m_dbManager, m_discordManager, m_mmrFetcher, m_accountManager);
    const auto& mailbox = m_sessionCore->Mailbox();
    m_uploader = std::make_unique<ReplayUploader>(m_state->liveMatch, m_state->status, m_dbManager, m_telemetryManager);
    if (consentedAtStartup) StartConsentedServices(m_state->status);

    m_sessionCore->Start();
    m_statsClient = std::make_unique<StatsClient>(m_state->status, mailbox);
    m_statsClient->SetTelemetryManager(m_telemetryManager);
    m_statsClient->Start();

    m_inputManager = std::make_unique<InputManager>(m_state, m_telemetryManager);
    m_inputManager->Start();

    m_overlay = std::make_unique<Overlay>(m_state, m_dbManager, m_accountManager, m_remoteConfig, m_tournamentService, m_telemetryManager, m_accountClient);
    if (!m_overlay->Initialize()) {
        Overlay::ShowGraphicsError();
        return 1;
    }

    if (!consentedAtStartup) {
        m_overlay->SetConsentHandler([this] { StartConsentedServicesAsync(); });
    }

    m_overlay->RunLoop();

    Stop();
    return 0;
}

void App::StartConsentedServices(const std::shared_ptr<UiStatus>& status) {
    if (!Config::ReadFlag(&ConfigData::enable_auto_updates)) {
        ExternalUpdaterLauncher::StartBackgroundUpdateCheck(
            status, ExternalUpdaterLauncher::BackgroundUpdateCheckReason::Initial);
    }
    m_telemetryManager->Initialize(m_dbManager, m_accountClient);
    m_dbManager->SetTelemetryManager(m_telemetryManager);
    if (status->statsApiChecked.load()) {
        std::lock_guard<std::mutex> lock(status->statsApiMutex);
        m_telemetryManager->RecordStatsApiCheck(status->statsApiResult.status);
    }
    m_remoteConfig->Start();
    m_state->entitlements->Start();
    m_state->summaries->Start();
    m_state->polls->Start();
    m_tournamentService->Start();
    m_accountManager->Start();
    m_mmrFetcher->Start();
    m_accountManager->QueueStartupRefresh();
#if OMNISTATS_ENABLE_DISCORD
    if (m_discordManager && Config::ReadFlag(&ConfigData::discord_rpc_enabled)) m_discordManager->Initialize();
#endif
    m_uploader->Start();
    m_streaming = std::make_unique<Streaming::Service>(m_state, m_dbManager);
}

void App::StartConsentedServicesAsync() {
    if (!Config::HasCurrentConsent(Config::Read())) return;
    m_consentStartup = std::jthread([this, status = m_state->status] {
        try {
            m_accountClient->SyncFromConfig();
            StartConsentedServices(status);
        } catch (const std::exception& e) {
            std::cerr << "[Main] Could not start consented services: " << e.what() << "\n";
        }
    });
}

void App::Stop() {
    if (m_stopped) return;
    m_stopped = true;
    const ShutdownJoin::Budget shutdownBudget(std::chrono::seconds(5));
    if (m_consentStartup.joinable()) m_consentStartup.join();

    std::cout << "[Main] Shutting down components...\n";
    if (m_streaming) m_streaming->Stop();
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
    if (m_sessionCore) m_sessionCore->Stop();
    if (m_mmrFetcher) {
        m_mmrFetcher->Stop();
        std::cout << "[Main] MmrService stopped.\n";
    }
    if (m_accountManager) {
        m_accountManager->Stop();
        std::cout << "[Main] AccountManager stopped.\n";
    }
#if OMNISTATS_ENABLE_DISCORD
    if (m_discordManager) m_discordManager->Shutdown();
#endif
    if (m_uploader) {
        m_uploader->Stop();
        std::cout << "[Main] ReplayUploader stopped.\n";
    }
    if (m_dbManager && m_dbManager->UnsavedMatchCount() > 0) m_dbManager->AsyncRetryUnsavedMatches();
    if (m_tournamentService) {
        m_tournamentService->Stop();
    }
    if (m_state && m_state->entitlements) m_state->entitlements->Stop();
    if (m_state && m_state->summaries) m_state->summaries->Stop();
    if (m_state && m_state->polls) m_state->polls->Stop();
    if (m_remoteConfig) {
        m_remoteConfig->Shutdown();
    }
    // Telemetry persists its reported counters through the writer, so it stops before the drain.
    if (m_telemetryManager) {
        m_telemetryManager->Shutdown();
        std::cout << "[Main] TelemetryManager stopped.\n";
    }
    if (m_accountClient) m_accountClient->Shutdown();
    if (m_dbManager) m_dbManager->StopAndDrain();
    if (m_saverStarted) {
        Config::ShutdownSaver();
        m_saverStarted = false;
        std::cout << "[Main] Config Saver stopped.\n";
    }
    std::cout << "[Main] Cleanup complete. Exiting.\n";
}
