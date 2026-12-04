#include <gtest/gtest.h>

#include "../database/TempDirectory.hpp"
#include "core/accounts/AccountManager.hpp"
#include "core/config/Config.hpp"
#include "core/state/SessionState.hpp"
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
    Overlay overlay(std::make_shared<SessionState>());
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
    auto state = std::make_shared<SessionState>();
    auto mmr = std::make_shared<MmrService>(state);
    SessionCoreThread core(state, nullptr, nullptr, mmr);
    StatsClient stats(state, core.Mailbox());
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

TEST(ServiceShutdown, DiscordCanStopWithoutOpeningSdkIpc) {
    DiscordManager discord(std::make_shared<SessionState>());
    MeasureStop([&] { discord.Shutdown(); });
    discord.Shutdown();
}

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
