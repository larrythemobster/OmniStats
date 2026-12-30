#include "RmlUiControllerStateFixture.hpp"
#include "../LiveMatchStoreTestAccess.hpp"

#include <future>

#include "app/App.hpp"
#include "core/config/AppVersion.hpp"
#include "core/pro/EntitlementService.hpp"
#include "network/telemetry/SummaryService.hpp"
#include "network/api/PollService.hpp"
#include "core/session/SessionCore.hpp"
#include "database/RenderThreadGuard.hpp"
#include "network/DiscordManager.hpp"
#include "network/api/ReplayUploader.hpp"
#include "network/api/RemoteConfig.hpp"
#include "network/api/StatsClient.hpp"
#include "network/telemetry/TelemetryManager.hpp"
#include "ui/Overlay.hpp"

namespace {
    class CapturePostMatchRequest final : public ITrackerRankProvider {
      public:
        TrackerFetchResult FetchProfile(const MMRRequest& req) override {
            if (req.reason != MMRRequestReason::PostMatch) return {.failure = TrackerFetchFailure::Unsupported};
            dispatched.set_value(req);
            return {.failure = TrackerFetchFailure::Http, .statusCode = 429, .retryAfterSeconds = 60};
        }

        std::promise<MMRRequest> dispatched;
    };
}

class ConsentStartupTest : public RmlUiControllerStateTest {
  protected:
    void SetServices(App& app, const std::shared_ptr<UiState>& state, const std::shared_ptr<DatabaseManager>& db) {
        app.m_state = state;
        app.m_dbManager = db;
        app.m_accountClient = std::make_shared<AccountClient>();
        app.m_telemetryManager = std::make_shared<TelemetryManager>();
        app.m_remoteConfig = std::make_shared<RemoteConfig>(false);
        state->entitlements = std::make_shared<EntitlementService>(app.m_accountClient, app.m_remoteConfig);
        state->summaries = std::make_shared<SummaryService>(std::filesystem::temp_directory_path() / "omnistats-consent-summaries.json",
                                                            app.m_accountClient, state->entitlements, app.m_remoteConfig);
        db->SetSummaryService(state->summaries);
        state->polls = std::make_shared<PollService>(app.m_accountClient);
        app.m_tournamentService = std::make_shared<Tournaments::TournamentScheduleService>(false);
        app.m_mmrFetcher = std::make_shared<MmrService>(state->liveMatch);
        app.m_accountManager = std::make_shared<AccountManagerService>(db, app.m_mmrFetcher);
        app.m_uploader = std::make_unique<ReplayUploader>(state->liveMatch, state->status, db, app.m_telemetryManager);
    }

    void StartAfterConsent(App& app) {
        app.StartConsentedServicesAsync();
    }

    bool StartedServices(const App& app) const {
        return app.m_consentStartup.joinable() || app.m_streaming != nullptr;
    }

    std::shared_ptr<SessionMailbox> StartLocalServices(App& app, std::shared_ptr<ITrackerRankProvider> tracker) {
        auto& state = app.m_state;
        auto& db = app.m_dbManager;
        MmrTimings timings;
        timings.postMatchInitialDelay = std::chrono::milliseconds{0};
        app.m_mmrFetcher = std::make_shared<MmrService>(state->liveMatch, nullptr, nullptr, std::move(tracker), timings);
        app.m_accountManager = std::make_shared<AccountManagerService>(db, app.m_mmrFetcher);
#if OMNISTATS_ENABLE_DISCORD
        app.m_discordManager = std::make_shared<DiscordManager>();
#endif
        app.m_sessionCore = std::make_unique<SessionCoreThread>(state, db, app.m_discordManager, app.m_mmrFetcher, app.m_accountManager);
        app.m_sessionCore->Start();
        auto mailbox = app.m_sessionCore->Mailbox();
        app.m_statsClient = std::make_unique<StatsClient>(state->status, mailbox);
        app.m_inputManager = std::make_unique<InputManager>(state);
        app.m_inputManager->Start();
        app.m_overlay = std::make_unique<Overlay>(state);
        return mailbox;
    }

    void StartStatsClient(App& app) {
        app.m_statsClient->Start();
    }
};

TEST_F(ConsentStartupTest, PreviousAgreementCannotStartIntegrationsOnExit) {
    Config::Update([](ConfigData& c) {
        c.onboarding_completed = true;
        c.privacy_policy_accepted_version = "2026-12-16";
        c.terms_accepted_version = "2026-07-12";
        c.enable_mmr_tracking = c.auto_upload_replays = c.streaming_enabled = true;
    },
                   false);
    auto state = std::make_shared<UiState>();
    auto db = std::make_shared<DatabaseManager>();
    ASSERT_TRUE(db->Initialize(":memory:"));
    App app;
    SetServices(app, state, db);
    StartAfterConsent(app);
    EXPECT_FALSE(StartedServices(app));
    app.Stop();
    EXPECT_TRUE(db->GetSetting("last_run_version").empty());
}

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
    auto state = std::make_shared<UiState>();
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
        c.enable_mmr_tracking = true;
        c.custom_api_enabled = false;
        c.auto_upload_replays = false;
        c.auto_save_replays = false;
        c.enable_auto_updates = true;
    },
                   false);
    OmniNet::SetTransportForTesting([](const OmniNet::Request&) -> OmniNet::Response { return {.status = 503}; });
    auto state = std::make_shared<UiState>();
    auto db = std::make_shared<DatabaseManager>();
    ASSERT_TRUE(db->Initialize(":memory:"));
    App app;
    SetServices(app, state, db);
    constexpr auto account = "Steam|76561198000000001";
    constexpr auto guid = "destroyed-before-app-shutdown";
    LiveMatchStoreTestAccess::Update(*state->liveMatch, [&](MatchState& match) {
        match.myPrimaryId = account;
        match.roster[account] = PlayerData{.primaryId = account, .name = "Hero", .team = 0, .rankVerificationSource = "Tracker", .rankReceivedAtMs = 1, .playlists = {{"1v1", 1200}}, .playlistMatches = {{"1v1", 50}}, .rankCounterBuckets = {{"1v1", 10}}};
    });
    auto tracker = std::make_shared<CapturePostMatchRequest>();
    auto dispatched = tracker->dispatched.get_future();
    const auto mailbox = StartLocalServices(app, tracker);
    StartAfterConsent(app);
    ASSERT_TRUE(mailbox->Post(TelemetryEvents::MatchCreatedEvent{guid}));
    ASSERT_TRUE(mailbox->Post(TelemetryEvents::UpdateStateEvent{
        .arena = "stadium_p", .matchGuid = guid, .playlistId = 10, .teamScores = {2, 2}, .hasTeamScores = true, .teamScorePresent = {true, true}, .players = {{.primaryId = account, .name = "Hero", .team = 0}, {.primaryId = "Epic|opponent", .name = "Opponent", .team = 1}}}));
    ASSERT_TRUE(mailbox->Post(TelemetryEvents::RoundStartedEvent{guid}));
    ASSERT_TRUE(mailbox->Post(TelemetryEvents::MatchDestroyedEvent{.matchGuid = guid}));
    ASSERT_EQ(dispatched.wait_for(2s), std::future_status::ready);
    auto request = dispatched.get();
    ASSERT_EQ(request.previousMmr, 1200);
    ASSERT_EQ(request.previousMatches, 50);
    ASSERT_TRUE(mailbox->Post(PostMatchResult{std::move(request), 1210, 51, {}, {"Tracker", 10}}));
    StartStatsClient(app);
    db->AsyncSetSetting("app-shutdown-barrier", "persisted");
    const auto started = std::chrono::steady_clock::now();
    app.Stop();
    const auto elapsed = std::chrono::steady_clock::now() - started;
    RecordProperty("stop_us", std::chrono::duration_cast<std::chrono::microseconds>(elapsed).count());
    EXPECT_LT(elapsed, 5s);
    EXPECT_FALSE(mailbox->Post(TelemetryEvents::MatchCreatedEvent{"after-stop"}));
    EXPECT_EQ(mailbox->GetMetrics().messages[SessionMailbox::PostMatchResultType].count, 1u);
    EXPECT_EQ(db->GetSetting("app-shutdown-barrier"), "persisted");
    sqlite3_stmt* stmt = nullptr;
    ASSERT_EQ(sqlite3_prepare_v2(db->GetRawDb(), R"(
        SELECT r.post_mmr, r.post_state FROM MatchRatingAttributions r
        JOIN MatchPlayers p ON p.id = r.player_row_id JOIN Matches m ON m.id = p.match_id
        WHERE p.primary_id = ? AND m.match_guid = 'destroyed-before-app-shutdown' AND m.result_pending = 0;
    )",
                                 -1, &stmt, nullptr),
              SQLITE_OK);
    const std::unique_ptr<sqlite3_stmt, decltype(&sqlite3_finalize)> rating(stmt, sqlite3_finalize);
    sqlite3_bind_text(stmt, 1, account, -1, SQLITE_STATIC);
    ASSERT_EQ(sqlite3_step(stmt), SQLITE_ROW);
    EXPECT_EQ(sqlite3_column_int(stmt, 0), 1210);
    EXPECT_EQ(sqlite3_column_int(stmt, 1), static_cast<int>(database::repository::RatingSideState::Observed));
    db->AsyncSetSetting("app-shutdown-barrier", "after-stop");
    EXPECT_EQ(db->GetSetting("app-shutdown-barrier"), "persisted");
}
