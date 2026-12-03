#include "RmlUiControllerStateFixture.hpp"

#include "app/App.hpp"
#include "core/config/AppVersion.hpp"
#include "database/RenderThreadGuard.hpp"
#include "network/api/RemoteConfig.hpp"
#include "network/telemetry/TelemetryManager.hpp"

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
    auto db = std::make_shared<DatabaseManager>(state);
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
