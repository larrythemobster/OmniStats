#include "RmlUiControllerStateFixture.hpp"

#include "app/App.hpp"
#include "core/config/AppVersion.hpp"
#include "core/session/SessionCore.hpp"
#include "database/RenderThreadGuard.hpp"
#include "network/DiscordManager.hpp"
#include "network/api/ReplayUploader.hpp"
#include "network/api/RemoteConfig.hpp"
#include "network/api/StatsClient.hpp"
#include "network/telemetry/TelemetryManager.hpp"
#include "ui/Overlay.hpp"

class ConsentStartupTest : public RmlUiControllerStateTest {
  protected:
    void SetServices(App& app, const std::shared_ptr<SessionState>& state, const std::shared_ptr<DatabaseManager>& db) {
        app.m_state = state;
        app.m_dbManager = db;
        app.m_accountClient = std::make_shared<AccountClient>();
        app.m_telemetryManager = std::make_shared<TelemetryManager>();
        app.m_remoteConfig = std::make_shared<RemoteConfig>(false);
        app.m_tournamentService = std::make_shared<Tournaments::TournamentScheduleService>(false);
    }

    void StartAfterConsent(App& app) {
        app.StartConsentedServicesAsync();
    }

    std::shared_ptr<SessionMailbox> StartLocalServices(App& app) {
        auto& state = app.m_state;
        auto& db = app.m_dbManager;
        app.m_mmrFetcher = std::make_shared<MmrService>(state, db);
        app.m_mmrFetcher->Start();
        app.m_accountManager = std::make_shared<AccountManagerService>(db, app.m_mmrFetcher);
        app.m_accountManager->Start();
        app.m_discordManager = std::make_shared<DiscordManager>(state);
        app.m_sessionCore = std::make_unique<SessionCoreThread>(state, db, app.m_discordManager, app.m_mmrFetcher, app.m_accountManager);
        app.m_sessionCore->Start();
        auto mailbox = app.m_sessionCore->Mailbox();
        app.m_statsClient = std::make_unique<StatsClient>(state, mailbox);
        app.m_statsClient->Start();
        app.m_inputManager = std::make_unique<InputManager>(state);
        app.m_inputManager->Start();
        app.m_uploader = std::make_unique<ReplayUploader>(state, db, app.m_telemetryManager);
        app.m_uploader->Start();
        app.m_overlay = std::make_unique<Overlay>(state);
        return mailbox;
    }
};

TEST_F(ConsentStartupTest, AcceptingTermsStartsDatabaseWorkOffRenderThread) {
    WarpDevice warp;
    ASSERT_TRUE(warp.Create(1200, 900));
    Config::Update([](ConfigData& c) {
        c.onboarding_completed = false;
        c.privacy_policy_accepted_version.clear();
        c.terms_accepted_version.clear();
        c.account_refresh_token.clear();
        c.custom_api_key.clear();
        // Skip the fallback updater check, which only runs when auto-updates are off.
        c.enable_auto_updates = true;
    });
    auto state = std::make_shared<SessionState>();
    auto db = std::make_shared<DatabaseManager>();
    ASSERT_TRUE(db->Initialize(":memory:"));
    App app;
    SetServices(app, state, db);
    RmlUiController controller(state, db);
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1200, 900, 1.0f));
    ASSERT_TRUE(controller.IsOnboardingVisible());
    auto* accept = OnboardingDocument(controller)->QuerySelector("[data-action='onboarding-accept-terms']");
    ASSERT_NE(accept, nullptr);
    Click(controller, accept);
    ASSERT_TRUE(Config::HasCurrentConsent(Config::Read()));

    const auto initialViolations = database::RenderThreadGuard::ViolationCount();
    {
        database::RenderThreadGuard renderThread;
        StartAfterConsent(app);
    }
    app.Stop();
    EXPECT_EQ(db->GetSetting("last_run_version"), AppVersion::Current);
    EXPECT_EQ(database::RenderThreadGuard::ViolationCount(), initialViolations);
}

TEST_F(ConsentStartupTest, ApplicationStopDrainsCoreBeforeDatabaseWriter) {
    using namespace std::chrono_literals;
    Config::Update([](ConfigData& c) {
        c.host = "not_an_ip";
        c.enable_mmr_tracking = false;
        c.custom_api_enabled = false;
        c.auto_upload_replays = false;
        c.auto_save_replays = false;
        c.enable_auto_updates = true;
    },
                   false);
    OmniNet::SetTransportForTesting([](const OmniNet::Request&) -> OmniNet::Response { return {.status = 503}; });
    auto state = std::make_shared<SessionState>();
    auto db = std::make_shared<DatabaseManager>();
    ASSERT_TRUE(db->Initialize(":memory:"));
    App app;
    SetServices(app, state, db);
    StartAfterConsent(app);
    const auto mailbox = StartLocalServices(app);
    ASSERT_EQ(sqlite3_exec(db->GetRawDb(), R"(
        INSERT INTO Matches (id, timestamp, win, match_guid, gamemode)
        VALUES (1, '2026-01-01', 1, 'previously-saved-match', '1v1');
        INSERT INTO MatchPlayers (match_id, primary_id, name, team, mmr)
        VALUES (1, 'Steam|1', 'Hero', 0, 1200);
    )",
                           nullptr, nullptr, nullptr),
              SQLITE_OK);
    ASSERT_TRUE(mailbox->Post(DestroyedMatchConfirmed{"previously-saved-match", true, {{"previously-saved-match", "Steam|1", 1210, false}}}));
    db->AsyncSetSetting("app-shutdown-barrier", "persisted");
    const auto started = std::chrono::steady_clock::now();
    app.Stop();
    const auto elapsed = std::chrono::steady_clock::now() - started;
    RecordProperty("stop_us", std::chrono::duration_cast<std::chrono::microseconds>(elapsed).count());
    EXPECT_LT(elapsed, 5s);
    EXPECT_FALSE(mailbox->Post(TelemetryEvents::MatchCreatedEvent{"after-stop"}));
    EXPECT_EQ(mailbox->GetMetrics().messages[SessionMailbox::DestroyedConfirmationType].count, 1u);
    EXPECT_EQ(db->GetSetting("app-shutdown-barrier"), "persisted");
    sqlite3_stmt* stmt = nullptr;
    ASSERT_EQ(sqlite3_prepare_v2(db->GetRawDb(), "SELECT mmr FROM MatchPlayers WHERE match_id = 1", -1, &stmt, nullptr), SQLITE_OK);
    const std::unique_ptr<sqlite3_stmt, decltype(&sqlite3_finalize)> rating(stmt, sqlite3_finalize);
    ASSERT_EQ(sqlite3_step(stmt), SQLITE_ROW);
    EXPECT_EQ(sqlite3_column_int(stmt, 0), 1210);
    db->AsyncSetSetting("app-shutdown-barrier", "after-stop");
    EXPECT_EQ(db->GetSetting("app-shutdown-barrier"), "persisted");
}
