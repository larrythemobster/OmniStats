#include <gtest/gtest.h>

#include "../database/TempDirectory.hpp"
#include "../TestWait.hpp"
#include "core/accounts/AccountManager.hpp"
#include "core/config/Config.hpp"
#include "core/pro/EntitlementService.hpp"
#include "ui/UiState.hpp"
#include "core/session/SessionCore.hpp"
#include "core/tournaments/TournamentSchedule.hpp"
#include "database/DatabaseManager.hpp"
#include "database/ReaderPool.hpp"
#include "network/DiscordManager.hpp"
#include "network/ExternalUpdaterLauncher.hpp"
#include "network/api/AccountClient.hpp"
#include "network/api/RemoteConfig.hpp"
#include "network/api/ReplayUploader.hpp"
#include "network/api/StatsClient.hpp"
#include "network/mmr/MmrService.hpp"
#include "network/omninet/OmniNet.hpp"
#include "network/telemetry/TelemetryManager.hpp"
#include "ui/Overlay.hpp"
#include "ui/rml/services/BackgroundTaskService.hpp"
#include "ui/window/TrayIcon.hpp"
#include "utils/ShutdownJoin.hpp"
#include "utils/Storage.hpp"

#include <chrono>
#include <condition_variable>
#include <fstream>
#include <future>
#include <mutex>
#include <nlohmann/json.hpp>
#include <thread>

namespace {
    using namespace std::chrono_literals;

    void MeasureStop(auto&& stop) {
        const auto start = std::chrono::steady_clock::now();
        stop();
        const auto elapsed = std::chrono::steady_clock::now() - start;
        ::testing::Test::RecordProperty("stop_us", std::chrono::duration_cast<std::chrono::microseconds>(elapsed).count());
    }

    struct BlockedRequest {
        std::promise<void> entered;
        std::promise<void> release;
        std::promise<bool> cancelled;
        std::shared_future<void> released = release.get_future().share();

        OmniNet::Response Run(const OmniNet::Request& request) {
            entered.set_value();
            const bool ownerDestroyed = released.wait_for(2s) == std::future_status::ready;
            cancelled.set_value(ownerDestroyed && request.shouldAbort && request.shouldAbort());
            return {.status = 503};
        }
    };

    void StopBeforeUnblocking(auto& owner, auto stop, BlockedRequest& request,
                              std::future<bool> cancelled, std::future<void> workerStateDestroyed) {
        EXPECT_EQ(request.entered.get_future().wait_for(1s), std::future_status::ready);
        {
            const ShutdownJoin::Budget budget(30ms);
            const auto started = ShutdownJoin::Clock::now();
            (owner.get()->*stop)();
            owner.reset();
            EXPECT_LT(ShutdownJoin::Clock::now() - started, 1s);
        }
        EXPECT_EQ(cancelled.wait_for(0ms), std::future_status::timeout);
        request.release.set_value();
        if (const auto status = cancelled.wait_for(1s); status == std::future_status::ready) {
            EXPECT_TRUE(cancelled.get());
        } else {
            ADD_FAILURE() << "The blocked transport did not return";
        }
        EXPECT_EQ(workerStateDestroyed.wait_for(1s), std::future_status::ready);
    }

    auto ObserveWorkerLifetime(std::future<void>& workerStateDestroyed) {
        auto finished = std::make_shared<std::promise<void>>();
        workerStateDestroyed = finished->get_future();
        return std::shared_ptr<void>(nullptr, [finished](void*) { finished->set_value(); });
    }

    class ServiceShutdownTest : public ::testing::Test {
      protected:
        void SetUp() override {
            Storage::SetDataDirectoryOverride(directory.path.string() + "\\");
        }

        void TearDown() override {
            OmniNet::SetTransportForTesting({});
            Config::Update([&](ConfigData& config) { config = savedConfig; }, false);
            Storage::SetDataDirectoryOverride(savedDirectory);
        }

        TempDirectory directory;
        const ConfigData savedConfig = Config::Read();
        const std::string savedDirectory = Storage::GetDataDirectory();
    };
}

TEST(ServiceShutdown, OverlayDiscardsCompletionWhenStoppingBackgroundWork) {
    Overlay overlay(std::make_shared<UiState>());
    overlay.ShutdownBackgroundTasks();
    overlay.ShutdownBackgroundTasks();

    std::promise<void> entered;
    auto started = entered.get_future();
    bool cancelled = false;
    bool published = false;
    std::mutex mutex;
    std::condition_variable_any cv;
    BackgroundTaskService tasks;
    tasks.Shutdown();
    ASSERT_TRUE(tasks.StartTask({}, [&](std::stop_token stop) {
        std::unique_lock lock(mutex);
        entered.set_value();
        cv.wait_for(lock, stop, 2s, [] { return false; });
        cancelled = stop.stop_requested();
        return [&] { published = true; };
    },
                                {}));
    EXPECT_EQ(started.wait_for(2s), std::future_status::ready);
    MeasureStop([&] { tasks.Shutdown(); });
    EXPECT_TRUE(cancelled);
    EXPECT_FALSE(tasks.IsRunning());
    tasks.Shutdown();
    tasks.PublishCompletion();
    EXPECT_FALSE(published);
}

TEST(ServiceShutdown, UpdaterCanStopWithoutStartingAProcess) {
    MeasureStop(ExternalUpdaterLauncher::ShutdownBackgroundTasks);
    ExternalUpdaterLauncher::ShutdownBackgroundTasks();
}

TEST(ServiceShutdown, StatsAndMmrCanStopBeforeStart) {
    auto state = std::make_shared<UiState>();
    auto mmr = std::make_shared<MmrService>(state->liveMatch);
    SessionCoreThread core(state, nullptr, nullptr, mmr);
    StatsClient stats(state->status, core.Mailbox());
    stats.Stop();
    stats.Stop();
    core.Stop();
    core.Stop();
    mmr->Stop();
    mmr->Stop();
}

TEST(ServiceShutdown, AccountManagerStopsItsQueueBeforeStartAndAfterWork) {
    auto unusedQueue = std::make_shared<WorkQueue>();
    AccountManagerService unused(nullptr, nullptr, {}, unusedQueue);
    unused.Stop();
    unused.Stop();
    EXPECT_FALSE(unusedQueue->Enqueue([] {}));

    std::promise<void> ran;
    auto completed = ran.get_future();
    auto queue = std::make_shared<WorkQueue>();
    AccountManagerService accounts(nullptr, nullptr, {}, queue);
    accounts.Start();
    ASSERT_TRUE(queue->Enqueue([&] { ran.set_value(); }));
    EXPECT_EQ(completed.wait_for(2s), std::future_status::ready);
    MeasureStop([&] { accounts.Stop(); });
    accounts.Stop();
    EXPECT_FALSE(queue->Enqueue([] {}));
}

#if OMNISTATS_ENABLE_DISCORD
TEST(ServiceShutdown, DiscordCanStopWithoutOpeningSdkIpc) {
    DiscordManager discord;
    MeasureStop([&] { discord.Shutdown(); });
    discord.Shutdown();
}
#endif

TEST(ServiceShutdown, TrayCanStopWithoutCreatingAShellIcon) {
    TrayIcon tray(nullptr);
    MeasureStop([&] { tray.Shutdown(); });
    tray.Shutdown();
}

TEST_F(ServiceShutdownTest, ReplayUploaderStopsBothIdleWorkers) {
    Config::Update([](ConfigData& config) {
        config.auto_upload_replays = false;
        config.auto_save_replays = false;
    },
                   false);
    ReplayUploader uploader;
    uploader.Stop();
    uploader.Stop();
    uploader.Start();
    MeasureStop([&] { uploader.Stop(); });
    uploader.Stop();
}

TEST(ServiceShutdown, TournamentScheduleStopsAfterPublishingSignedOutState) {
    Tournaments::TournamentScheduleService schedule;
    schedule.Stop();
    schedule.Stop();
    const auto previous = schedule.Snapshot();
    schedule.Start();
    const auto deadline = std::chrono::steady_clock::now() + 2s;
    while (schedule.Snapshot() == previous && std::chrono::steady_clock::now() < deadline)
        std::this_thread::sleep_for(1ms);
    MeasureStop([&] { schedule.Stop(); });
    schedule.Stop();
    EXPECT_NE(schedule.Snapshot(), previous);
    EXPECT_EQ(schedule.Snapshot()->status, Tournaments::ScheduleStatus::SignedOut);
}

TEST_F(ServiceShutdownTest, AccountClientCanStopBeforeAndAfterAnAuthRequest) {
    Config::Update([](ConfigData& config) {
        config.custom_api_enabled = true;
        config.account_device_key.clear();
        config.account_device_public_id.clear();
        config.account_refresh_token.clear();
    },
                   false);
    std::promise<void> entered;
    auto started = entered.get_future();
    OmniNet::SetTransportForTesting([&](const OmniNet::Request& request) -> OmniNet::Response {
        if (request.op == OmniNet::Op::AuthStart) entered.set_value();
        return {.status = 503};
    });
    AccountClient account;
    account.Shutdown();
    account.Shutdown();
    account.BeginSignInAsync(false);
    EXPECT_EQ(started.wait_for(2s), std::future_status::ready);
    MeasureStop([&] { account.Shutdown(); });
    account.Shutdown();
}

TEST_F(ServiceShutdownTest, RemoteConfigCanStopBeforeAndAfterARefresh) {
    std::promise<void> entered;
    auto started = entered.get_future();
    OmniNet::SetTransportForTesting([&](const OmniNet::Request& request) -> OmniNet::Response {
        if (request.op == OmniNet::Op::ClientConfig) entered.set_value();
        return {.status = 503};
    });
    RemoteConfig config;
    config.Shutdown();
    config.Shutdown();
    config.Start();
    EXPECT_EQ(started.wait_for(2s), std::future_status::ready);
    MeasureStop([&] { config.Shutdown(); });
    config.Shutdown();
}

TEST_F(ServiceShutdownTest, AccountClientCanBeDestroyedBeforeBlockedAuthorizationReturns) {
    Config::Update([](ConfigData& config) {
        config.custom_api_enabled = true;
        config.custom_api_key.clear();
        config.account_refresh_token.clear();
    },
                   false);

    auto blocked = std::make_shared<BlockedRequest>();
    auto cancelled = blocked->cancelled.get_future();
    OmniNet::SetTransportForTesting([blocked](const OmniNet::Request& request) -> OmniNet::Response {
        if (request.op == OmniNet::Op::AuthStart) return blocked->Run(request);
        return {};
    });
    auto account = std::make_unique<AccountClient>();
    std::future<void> workerStateDestroyed;
    account->SetOpenUrlForTests([lifetime = ObserveWorkerLifetime(workerStateDestroyed)](const std::string&) {
        (void)lifetime;
    });
    account->BeginSignInAsync(false);
    StopBeforeUnblocking(account, &AccountClient::Shutdown, *blocked, std::move(cancelled),
                         std::move(workerStateDestroyed));
}

TEST_F(ServiceShutdownTest, EntitlementsFollowSignInRefreshAndSignOut) {
    Config::Update([](ConfigData& config) {
        config.account_refresh_token.clear();
        config.account_device_public_id = "device";
        config.custom_api_key.clear();
    },
                   false);
    auto config = std::make_shared<RemoteConfig>(false);
    RemoteConfigData offer;
    offer.pro = {true, "https://omnistats.org/pro"};
    config->SetSnapshotForTests(offer);
    auto account = std::make_shared<AccountClient>();
    account->SetCachedAccessTokenForTests("access", INT64_MAX);
    std::promise<void> first, refresh, release;
    auto released = release.get_future().share();
    int requests = 0;
    OmniNet::SetTransportForTesting([&](const OmniNet::Request& request) -> OmniNet::Response {
        EXPECT_EQ(request.op, OmniNet::Op::Entitlements);
        EXPECT_EQ(request.devicePublicId, "device");
        EXPECT_EQ(request.accessToken, "access");
        if (++requests == 1) {
            first.set_value();
        } else {
            refresh.set_value();
            released.wait_for(2s);
        }
        return {.status = 200, .body = R"({"pro":{"active":true,"status":"active","source":"beta","plan":"beta",
            "expires_at":null,"cancel_at_period_end":false},"offer_enabled":true,"checked_at":"2026-12-09T18:00:00Z"})"};
    });
    EntitlementService service(account, config);
    service.Start();
    EXPECT_EQ(service.Snapshot().state, EntitlementSnapshot::State::SignedOut);
    EXPECT_TRUE(service.Snapshot().offerEnabled);
    Config::Update([](ConfigData& c) { c.account_refresh_token = "refresh"; }, false);
    ASSERT_EQ(first.get_future().wait_for(2s), std::future_status::ready);
    service.RequestRefresh();
    EXPECT_EQ(refresh.get_future().wait_for(2s), std::future_status::ready);
    EXPECT_TRUE(service.Snapshot().IsPro());
    config->SetSnapshotForTests({});
    EXPECT_FALSE(service.Snapshot().offerEnabled);
    Config::Update([](ConfigData& c) { c.account_refresh_token.clear(); }, false);
    EXPECT_EQ(service.Snapshot().state, EntitlementSnapshot::State::SignedOut);
    release.set_value();
    service.Stop();
    EXPECT_FALSE(service.Snapshot().IsPro());
}

TEST_F(ServiceShutdownTest, VerificationOutageSuppressesOffersUntilRefreshSucceeds) {
    Config::Update([](ConfigData& config) {
        config.account_refresh_token = "refresh";
        config.account_device_public_id = "device";
        config.custom_api_key.clear();
    },
                   false);
    auto config = std::make_shared<RemoteConfig>(false);
    RemoteConfigData offer;
    offer.pro = {true, "https://omnistats.org/pro"};
    config->SetSnapshotForTests(offer);
    auto account = std::make_shared<AccountClient>();
    account->SetCachedAccessTokenForTests("access", INT64_MAX);
    std::atomic<bool> offline{false};
    OmniNet::SetTransportForTesting([&](const OmniNet::Request&) -> OmniNet::Response {
        if (offline.load()) return {.status = 503};
        return {.status = 200, .body = R"({"pro":{"active":true,"status":"active","source":"stripe","plan":"monthly",
            "expires_at":null,"cancel_at_period_end":false},"offer_enabled":true,"checked_at":"2026-12-09T18:00:00Z"})"};
    });
    EntitlementService service(account, config);
    service.Start();
    ASSERT_TRUE(WaitForTestCondition([&] { return service.Snapshot().IsPro(); }));
    offline = true;
    service.RequestRefresh();
    ASSERT_TRUE(WaitForTestCondition([&] { return service.Snapshot().state == EntitlementSnapshot::State::Error; }));
    EXPECT_FALSE(service.Snapshot().offerEnabled);
    offline = false;
    service.RequestRefresh();
    EXPECT_TRUE(WaitForTestCondition([&] { return service.Snapshot().IsPro(); }));
}

TEST_F(ServiceShutdownTest, CheckoutRefreshHandlesDelayedActivation) {
    Config::Update([](ConfigData& config) {
        config.account_refresh_token = "refresh";
        config.account_device_public_id = "device";
        config.custom_api_key.clear();
    },
                   false);
    auto account = std::make_shared<AccountClient>();
    account->SetCachedAccessTokenForTests("access", INT64_MAX);
    std::promise<void> returned;
    int requests = 0;
    OmniNet::SetTransportForTesting([&](const OmniNet::Request& request) -> OmniNet::Response {
        EXPECT_EQ(request.op, OmniNet::Op::Entitlements);
        if (++requests == 2) returned.set_value();
        if (requests <= 2)
            return {.status = 200, .body = R"({"pro":{"active":false,"status":"none","source":null,"plan":null,
                "expires_at":null,"cancel_at_period_end":false},"offer_enabled":true,"checked_at":"2026-12-09T18:00:00Z"})"};
        return {.status = 200, .body = R"({"pro":{"active":true,"status":"trialing","source":"stripe","plan":"monthly",
            "expires_at":null,"cancel_at_period_end":false},"offer_enabled":true,"checked_at":"2026-12-09T18:00:03Z"})"};
    });
    EntitlementService service(account, std::make_shared<RemoteConfig>(false));
    service.Start();
    ASSERT_TRUE(WaitForTestCondition([&] { return service.Snapshot().state == EntitlementSnapshot::State::Inactive; }));
    service.RefreshAfterCheckout();
    ASSERT_EQ(returned.get_future().wait_for(1s), std::future_status::ready);
    ASSERT_TRUE(WaitForTestCondition([&] { return service.Snapshot().IsPro(); }));
    EXPECT_EQ(service.Snapshot().status, "trialing");
    service.Stop();
    EXPECT_EQ(requests, 3);
}

TEST_F(ServiceShutdownTest, EntitlementsCanStopDuringDeviceRequest) {
    Config::Update([](ConfigData& config) {
        config.account_refresh_token = "refresh";
        config.account_device_public_id = "device";
        config.custom_api_key.clear();
    },
                   false);
    auto blocked = std::make_shared<BlockedRequest>();
    auto cancelled = blocked->cancelled.get_future();
    OmniNet::SetTransportForTesting([blocked](const OmniNet::Request& request) -> OmniNet::Response {
        if (request.op == OmniNet::Op::Entitlements) return blocked->Run(request);
        return {};
    });
    auto account = std::make_shared<AccountClient>();
    account->SetCachedAccessTokenForTests("access", INT64_MAX);
    std::future<void> destroyed;
    account->SetOpenUrlForTests([lifetime = ObserveWorkerLifetime(destroyed)](const std::string&) {
        (void)lifetime;
    });
    auto service = std::make_unique<EntitlementService>(std::move(account), std::make_shared<RemoteConfig>(false));
    service->Start();
    StopBeforeUnblocking(service, &EntitlementService::Stop, *blocked, std::move(cancelled), std::move(destroyed));
}

TEST_F(ServiceShutdownTest, RemoteConfigCanBeDestroyedBeforeBlockedFetchReturns) {
    auto blocked = std::make_shared<BlockedRequest>();
    auto cancelled = blocked->cancelled.get_future();
    OmniNet::SetTransportForTesting([blocked](const OmniNet::Request& request) -> OmniNet::Response {
        if (request.op == OmniNet::Op::ClientConfig) return blocked->Run(request);
        return {};
    });
    auto config = std::make_unique<RemoteConfig>();
    std::future<void> workerStateDestroyed;
    config->SetSnapshotCallback([lifetime = ObserveWorkerLifetime(workerStateDestroyed)](const RemoteConfigData&) {
        (void)lifetime;
    });
    config->Start();
    StopBeforeUnblocking(config, &RemoteConfig::Shutdown, *blocked, std::move(cancelled),
                         std::move(workerStateDestroyed));
}

TEST_F(ServiceShutdownTest, TelemetrySendsOnlyOneShutdownHeartbeat) {
    Config::Update([](ConfigData& config) {
        config.client_uuid = "shutdown-test";
        config.crash_reports_enabled = false;
    },
                   false);
    auto db = std::make_shared<DatabaseManager>();
    ASSERT_TRUE(db->Initialize((directory.path / "telemetry.db").string()));
    std::promise<void> entered;
    auto started = entered.get_future();
    int heartbeats = 0;
    OmniNet::SetTransportForTesting([&](const OmniNet::Request& request) -> OmniNet::Response {
        if (request.op == OmniNet::Op::Telemetry) entered.set_value();
        if (request.op == OmniNet::Op::Heartbeat) ++heartbeats;
        return {.status = 200};
    });
    {
        TelemetryManager telemetry;
        telemetry.Shutdown();
        telemetry.Shutdown();
        EXPECT_EQ(heartbeats, 0);
        telemetry.Initialize(db);
        EXPECT_EQ(started.wait_for(2s), std::future_status::ready);
        MeasureStop([&] { telemetry.Shutdown(); });
        telemetry.Shutdown();
    }
    EXPECT_EQ(heartbeats, 1);
}

TEST_F(ServiceShutdownTest, ReferralBatchSurvivesLostRepliesNewMatchesAndRestart) {
    Config::Update([](ConfigData& config) {
        config.client_uuid = "32d07e96-57b8-4e35-9c3e-babf20462155";
        config.account_refresh_token = "refresh";
        config.account_device_public_id = "device";
        config.account_holder_id = std::string(64, 'a');
        config.custom_api_key.clear();
        config.crash_reports_enabled = false;
    },
                   false);
    auto db = std::make_shared<DatabaseManager>();
    ASSERT_TRUE(db->Initialize((directory.path / "referrals.db").string()));
    auto account = std::make_shared<AccountClient>();
    account->SetCachedAccessTokenForTests("access", INT64_MAX);
    std::vector<nlohmann::json> referrals;
    std::vector<std::string> receipts;
    OmniNet::SetTransportForTesting([&](const OmniNet::Request& request) -> OmniNet::Response {
        if (request.op != OmniNet::Op::Heartbeat) return {.status = 200};
        auto body = nlohmann::json::parse(request.payload);
        EXPECT_EQ(request.payload.find(std::string(64, 'a')), std::string::npos);
        if (body.contains("referral_matches")) {
            EXPECT_EQ(request.accessToken, "access");
            EXPECT_EQ(request.devicePublicId, "device");
            EXPECT_FALSE(body.contains("matches"));
            EXPECT_FALSE(body.contains("open_minutes"));
            referrals.push_back(std::move(body));
            if (referrals.size() <= 2) return {.transportError = 28};
        } else {
            EXPECT_TRUE(request.accessToken.empty());
            EXPECT_TRUE(request.devicePublicId.empty());
            EXPECT_FALSE(body.contains("referral_report_id"));
            if (body.at("matches") != 0) {
                EXPECT_EQ(body.at("matches"), 1);
                receipts.push_back(body.at("match_report_id").get<std::string>());
            }
        }
        return {.status = 200};
    });
    {
        TelemetryManager telemetry;
        telemetry.Initialize(db, account);
        telemetry.RecordMatchTracked(telemetry.CaptureMatchAttribution());
        telemetry.SendHeartbeat();
        telemetry.RecordMatchTracked(telemetry.CaptureMatchAttribution());
        telemetry.Shutdown();
    }
    ASSERT_EQ(referrals.size(), 2u);
    const auto id = referrals[0].at("referral_report_id").get<std::string>();
    ASSERT_NE(db->GetSetting("heartbeat_unreported_matches").find(id), std::string::npos);
    {
        TelemetryManager telemetry;
        telemetry.Initialize(db, account);
        ASSERT_TRUE(WaitForTestCondition([&] {
            const auto pending = db->GetSetting("heartbeat_unreported_matches");
            return !pending.empty() && pending.find(id) == std::string::npos;
        }));
        telemetry.Shutdown();
    }
    ASSERT_EQ(receipts.size(), 2u);
    EXPECT_NE(receipts[0], receipts[1]);
    ASSERT_EQ(referrals.size(), 4u);
    for (size_t i = 0; i < 3; ++i) {
        EXPECT_EQ(referrals[i].at("referral_matches"), 1);
        EXPECT_EQ(referrals[i].at("referral_report_id"), id);
    }
    EXPECT_EQ(referrals[3].at("referral_matches"), 1);
    EXPECT_NE(referrals[3].at("referral_report_id"), id);
    EXPECT_EQ(db->GetSetting("heartbeat_unreported_matches"), "0");
}

TEST_F(ServiceShutdownTest, ReferralUsesTheHolderAtMatchTimeNotSaveOrDeliveryTime) {
    Config::Update([](ConfigData& config) {
        config.client_uuid = "32d07e96-57b8-4e35-9c3e-babf20462155";
        config.account_refresh_token.clear();
        config.account_holder_id.clear();
        config.account_device_public_id = "shared-device";
        config.custom_api_key.clear();
        config.crash_reports_enabled = false;
    },
                   false);
    auto db = std::make_shared<DatabaseManager>();
    ASSERT_TRUE(db->Initialize((directory.path / "holders.db").string()));
    auto account = std::make_shared<AccountClient>();
    const auto select = [&](const std::string& id) {
        Config::Update([&](ConfigData& c) {
            c.account_refresh_token = id;
            c.account_signed_in_name = "Same display name";
            c.account_holder_id = id.empty() ? "" : std::string(64, id[0]);
        },
                       false);
        account->SyncFromConfig();
        account->SetCachedAccessTokenForTests(id, INT64_MAX);
    };
    int games = 0;
    std::vector<std::string> credited;
    OmniNet::SetTransportForTesting([&](const OmniNet::Request& request) -> OmniNet::Response {
        if (request.op != OmniNet::Op::Heartbeat) return {.status = 200};
        const auto body = nlohmann::json::parse(request.payload);
        if (body.contains("matches")) {
            EXPECT_TRUE(request.accessToken.empty());
            games += body.at("matches").get<int>();
        } else {
            EXPECT_EQ(body.at("referral_matches"), 1);
            credited.push_back(request.accessToken);
        }
        return {.status = 200};
    });
    {
        TelemetryManager telemetry;
        telemetry.Initialize(db, account);
        auto guest = telemetry.CaptureMatchAttribution();
        select("a");
        auto savedLater = telemetry.CaptureMatchAttribution();
        select("b");
        telemetry.RecordMatchTracked(std::move(guest));
        telemetry.RecordMatchTracked(std::move(savedLater));
        telemetry.RecordMatchTracked(telemetry.CaptureMatchAttribution());
        telemetry.SendHeartbeat();
        select("");
        telemetry.Shutdown();
    }
    EXPECT_EQ(games, 3);
    EXPECT_EQ(credited, std::vector<std::string>{"b"});
    select("a");
    {
        TelemetryManager telemetry;
        telemetry.Initialize(db, account);
        ASSERT_TRUE(WaitForTestCondition([&] { return db->GetSetting("heartbeat_unreported_matches") == "0"; }));
        telemetry.Shutdown();
    }
    EXPECT_EQ(games, 3);
    EXPECT_EQ(credited, (std::vector<std::string>{"b", "a"}));
}

TEST_F(ServiceShutdownTest, ReferralDoesNotRetryWithAnotherAccountAfterUnauthorized) {
    Config::Update([](ConfigData& c) {
        c.account_refresh_token = "refresh-a";
        c.account_holder_id = std::string(64, 'a');
        c.account_device_public_id = "shared-device";
        c.custom_api_key.clear();
        c.crash_reports_enabled = false;
    },
                   false);
    auto db = std::make_shared<DatabaseManager>();
    ASSERT_TRUE(db->Initialize((directory.path / "reauth.db").string()));
    auto account = std::make_shared<AccountClient>();
    account->SetCachedAccessTokenForTests("access-a", INT64_MAX);
    std::vector<std::string> attempts;
    OmniNet::SetTransportForTesting([&](const OmniNet::Request& request) -> OmniNet::Response {
        EXPECT_NE(request.op, OmniNet::Op::AuthRefresh);
        if (request.op != OmniNet::Op::Heartbeat || request.accessToken.empty()) return {.status = 200};
        attempts.push_back(request.accessToken);
        Config::Update([](ConfigData& c) {
            c.account_refresh_token = "refresh-b";
            c.account_holder_id = std::string(64, 'b');
        },
                       false);
        account->SyncFromConfig();
        account->SetCachedAccessTokenForTests("access-b", INT64_MAX);
        return {.status = 401};
    });
    TelemetryManager telemetry;
    telemetry.Initialize(db, account);
    telemetry.RecordMatchTracked(telemetry.CaptureMatchAttribution());
    telemetry.SendHeartbeat();
    telemetry.Shutdown();
    EXPECT_EQ(attempts, std::vector<std::string>{"access-a"});
    EXPECT_NE(db->GetSetting("heartbeat_unreported_matches"), "0");
    EXPECT_TRUE(account->IsSignedIn());
}

TEST_F(ServiceShutdownTest, TelemetryStopsDuringStalledHeartbeatAndReplaysItsReceipt) {
    Config::Update([](ConfigData& c) { c.crash_reports_enabled = false; }, false);
    auto db = std::make_shared<DatabaseManager>();
    ASSERT_TRUE(db->Initialize((directory.path / "heartbeat.db").string()));
    ASSERT_TRUE(db->SetSetting("heartbeat_unreported_matches", "2"));
    auto blocked = std::make_shared<BlockedRequest>();
    auto cancelled = blocked->cancelled.get_future();
    auto receipt = std::make_shared<std::string>();
    OmniNet::SetTransportForTesting([blocked, receipt](const OmniNet::Request& request) -> OmniNet::Response {
        if (request.op != OmniNet::Op::Heartbeat) return {.status = 200};
        *receipt = nlohmann::json::parse(request.payload).at("match_report_id").get<std::string>();
        return blocked->Run(request);
    });
    {
        auto telemetry = std::make_unique<TelemetryManager>(db);
        ASSERT_EQ(blocked->entered.get_future().wait_for(1s), std::future_status::ready);
        telemetry->RecordMatchTracked({});
        const ShutdownJoin::Budget budget(30ms);
        const auto start = ShutdownJoin::Clock::now();
        telemetry.reset();
        EXPECT_LT(ShutdownJoin::Clock::now() - start, 1s);
    }
    EXPECT_NE(db->GetSetting("heartbeat_unreported_matches").find(*receipt), std::string::npos);
    blocked->release.set_value();
    ASSERT_EQ(cancelled.wait_for(1s), std::future_status::ready);
    EXPECT_TRUE(cancelled.get());

    std::vector<nlohmann::json> sent;
    OmniNet::SetTransportForTesting([&](const OmniNet::Request& request) -> OmniNet::Response {
        if (request.op == OmniNet::Op::Heartbeat) sent.push_back(nlohmann::json::parse(request.payload));
        return {.status = 200};
    });
    TelemetryManager resumed(db);
    ASSERT_TRUE(WaitForTestCondition([&] { return db->GetSetting("heartbeat_unreported_matches") == "1"; }));
    resumed.Shutdown();
    ASSERT_EQ(sent.size(), 2u);
    EXPECT_EQ(sent[0].at("matches"), 2);
    EXPECT_EQ(sent[0].at("match_report_id"), *receipt);
    EXPECT_EQ(sent[1].at("matches"), 1);
    EXPECT_NE(sent[1].at("match_report_id"), *receipt);
    EXPECT_EQ(db->GetSetting("heartbeat_unreported_matches"), "0");
}

TEST_F(ServiceShutdownTest, TelemetryCancelsStalledReferralRefreshAndNeverRefreshesOnExit) {
    Config::Update([](ConfigData& config) {
        config.account_device_key.clear();
        config.account_refresh_token = "refresh";
        config.account_holder_id = std::string(64, 'a');
        config.custom_api_key.clear();
        config.crash_reports_enabled = false;
    },
                   false);
    auto db = std::make_shared<DatabaseManager>();
    ASSERT_TRUE(db->Initialize((directory.path / "refresh.db").string()));
    auto account = std::make_shared<AccountClient>();
    ASSERT_TRUE(account->EnsureDeviceKey());
    OmniNet::SetTransportForTesting([](const OmniNet::Request& request) -> OmniNet::Response {
        EXPECT_NE(request.op, OmniNet::Op::AuthRefresh);
        return {.status = 200};
    });
    {
        TelemetryManager telemetry;
        telemetry.Initialize(db, account);
        telemetry.RecordMatchTracked(telemetry.CaptureMatchAttribution());
        telemetry.Shutdown();
    }
    auto blocked = std::make_shared<BlockedRequest>();
    auto cancelled = blocked->cancelled.get_future();
    OmniNet::SetTransportForTesting([blocked](const OmniNet::Request& request) -> OmniNet::Response {
        if (request.op == OmniNet::Op::AuthRefresh) return blocked->Run(request);
        return {.status = 200};
    });
    std::future<void> destroyed;
    account->SetOpenUrlForTests([lifetime = ObserveWorkerLifetime(destroyed)](const std::string&) {
        (void)lifetime;
    });
    auto telemetry = std::make_unique<TelemetryManager>();
    telemetry->Initialize(db, account);
    auto started = blocked->entered.get_future();
    ASSERT_EQ(started.wait_for(2s), std::future_status::ready);
    account.reset();
    {
        const ShutdownJoin::Budget budget(30ms);
        const auto start = ShutdownJoin::Clock::now();
        telemetry.reset();
        EXPECT_LT(ShutdownJoin::Clock::now() - start, 1s);
    }
    blocked->release.set_value();
    ASSERT_EQ(cancelled.wait_for(1s), std::future_status::ready);
    EXPECT_TRUE(cancelled.get());
    EXPECT_EQ(destroyed.wait_for(1s), std::future_status::ready);
    EXPECT_NE(db->GetSetting("heartbeat_unreported_matches"), "0");
}

TEST_F(ServiceShutdownTest, ConfigSaverFlushesPendingUpdateOnShutdown) {
    Config::ShutdownSaver();
    Config::ShutdownSaver();
    Config::InitSaver();
    Config::Update([](ConfigData& config) { config.match_summary_seconds = 42; });
    MeasureStop(Config::ShutdownSaver);
    Config::ShutdownSaver();

    std::ifstream file(directory.path / "config.json");
    ASSERT_TRUE(file);
    const auto saved = nlohmann::json::parse(file, nullptr, false);
    ASSERT_TRUE(saved.is_object());
    EXPECT_EQ(saved.value("match_summary_seconds", 0), 42);
}

TEST(ServiceShutdown, ReaderPoolCanShutDownBeforeInitializationAndAfterUse) {
    database::ReaderPool pool;
    pool.Shutdown();
    pool.Shutdown();
    EXPECT_FALSE(pool.Acquire());
    ASSERT_TRUE(pool.Initialize(":memory:", 1));
    {
        auto lease = pool.Acquire();
        EXPECT_TRUE(lease);
    }
    MeasureStop([&] { pool.Shutdown(); });
    pool.Shutdown();
    EXPECT_FALSE(pool.Acquire());
}
