#include "RmlUiControllerStateFixture.hpp"

#include "../TestWait.hpp"
#include "database/RenderThreadGuard.hpp"

#include <ctime>
#include <latch>
#include <nlohmann/json.hpp>

using RenderThreadGuardTest = RmlUiControllerStateTest;

TEST_F(RenderThreadGuardTest, ControllerUpdatesDoNotAccessSqliteOnRenderThread) {
    WarpDevice warp;
    ASSERT_TRUE(warp.Create(1200, 900));
    auto state = std::make_shared<SessionState>();
    auto db = std::make_shared<DatabaseManager>(state);
    ASSERT_TRUE(db->Initialize(":memory:"));
    auto account = std::make_shared<AccountClient>();
    AccountClient::DeviceKeyPair keyPair;
    ASSERT_TRUE(account->EnsureDeviceKey(&keyPair));
    Config::Update([&](ConfigData& c) {
        c.second_monitor_mode = true;
        c.last_primary_id = "Steam|render";
        c.account_refresh_token = "render-test-refresh";
        c.account_signed_in_name = "Render test";
        c.account_device_public_id = keyPair.publicId;
        c.tournament_region = "USE";
        c.tournament_reminder_minutes = 10;
        c.tournament_sound_cue = false;
        c.show_season_recap = false;
        c.season_reminder_days = 0;
    });
    account->SyncFromConfig();
    const int64_t now = std::time(nullptr);
    account->SetCachedAccessTokenForTests("render-test-access", now + 900);
    ASSERT_TRUE(account->IsSignedIn());

    const std::string seed = "INSERT INTO Matches (id, timestamp, win, match_guid, playlist_id, result_pending) "
                             "VALUES (1, datetime(" +
                             std::to_string(now - 60) + ", 'unixepoch'), 0, 'lost', 34, 0); "
                                                        "INSERT INTO MatchPlayers (match_id, primary_id, is_opponent) VALUES (1, 'Steam|render', 0);";
    ASSERT_EQ(sqlite3_exec(db->GetRawDb(), seed.c_str(), nullptr, nullptr, nullptr), SQLITE_OK);

    const std::string scheduleBody = nlohmann::json{
        {"group", "US"},
        {"slots", nlohmann::json::array({{{"start_time", now - 300}, {"standard", true}, {"title", "Guard Cup"}, {"team_size", 3}, {"second_chance", {{"title", "Guard Cup Second Chance"}, {"start_time", now + 300}}}}})}}
                                         .dump();
    OmniNet::SetTransportForTesting([scheduleBody](const OmniNet::Request& req) {
        OmniNet::Response response;
        if (req.op == OmniNet::Op::TournamentSchedule) {
            response.status = 200;
            response.body = scheduleBody;
        }
        return response;
    });
    auto schedule = std::make_shared<Tournaments::TournamentScheduleService>();
    schedule->SetAccountClient(account);
    RmlUiController controller(state, db, nullptr, nullptr, schedule, nullptr, account);
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1200, 900, 1.0f));

    const auto initialViolations = database::RenderThreadGuard::ViolationCount();
    const auto update = [&](bool configChanged = true) {
        const auto config = Config::Read();
        database::RenderThreadGuard renderThread;
        controller.Update(config, configChanged);
    };
    update();
    ASSERT_NE(DashboardRoot(controller), nullptr);
    ASSERT_FALSE(DashboardRoot(controller)->GetInnerRML().empty());
    Config::Update([](ConfigData& c) { c.second_monitor_mode = false; });
    state->ui.showOverlay.store(true);
    update();
    ASSERT_NE(OverlayRoot(controller), nullptr);

    state->ui.showMenu.store(true);
    for (int page = 0; page < 12; ++page) {
        SetSettingsPage(controller, page);
        update();
    }
    SelectDataSettings(controller);
    update();
    ASSERT_NE(SettingsRoot(controller)->QuerySelector("[data-action='delete-history']"), nullptr);
    state->ui.showMenu.store(false);
    update();
    controller.OpenHistory();
    update();
    ASSERT_TRUE(IsHistoryVisible(controller));
    controller.OpenInsights();
    update();
    ASSERT_NE(InsightsDocument(controller), nullptr);
    EXPECT_TRUE(InsightsDocument(controller)->IsVisible());

    schedule->Start();
    ASSERT_TRUE(WaitForTestCondition([&] { return schedule->Snapshot()->status == Tournaments::ScheduleStatus::Ready; }));
    update(false);
    auto* toast = Document(controller)->GetElementById("toast-root");
    ASSERT_NE(toast, nullptr);
    EXPECT_EQ(toast->GetInnerRML().find("Guard Cup Second Chance"), std::string::npos);
    ASSERT_TRUE(WaitForTestCondition([&] {
        return db->TournamentBracketModel().Read().state == database::ReadState::Ready;
    }));
    update(false);
    EXPECT_NE(toast->GetInnerRML().find("Guard Cup Second Chance"), std::string::npos);
    EXPECT_EQ(database::RenderThreadGuard::ViolationCount(), initialViolations);
}

TEST(TournamentBracketModelTest, ProvisionalSaveRefreshesTheSameKeyAndConfirmationResolvesIt) {
    using database::ReadState;
    using Tournaments::BracketResult;
    DatabaseManager db(std::make_shared<SessionState>());
    ASSERT_TRUE(db.Initialize(":memory:"));
    auto& model = db.TournamentBracketModel();
    const TournamentBracketKey::View key{"Steam|bracket", 1000, 1900, ""};
    model.Use(key);
    const auto ready = [&] { return model.Read().state == ReadState::Ready; };
    ASSERT_TRUE(WaitForTestCondition(ready));
    const auto empty = model.Read();
    ASSERT_TRUE(empty.value);
    EXPECT_EQ(*empty.value, BracketResult::NoMatch);

    MatchSaveSnapshot match;
    match.arenaName = "DFH Stadium";
    match.matchGuid = "bracket-loss";
    match.endedAtUnixMs = 1'100'000;
    match.playlistId = Tournaments::kOfficialTournamentPlaylist;
    match.myPrimaryId = key.account;
    match.myTeam = 0;
    match.winnerTeam = 1;
    match.validResult = true;
    match.resultPending = true;
    match.roster[match.myPrimaryId] = PlayerData{
        .primaryId = match.myPrimaryId, .name = "Player", .team = 0};

    struct LoadGate {
        std::thread::id testThread = std::this_thread::get_id();
        std::latch entered{1};
        std::latch resume{1};
    } gate;
    auto* raw = db.GetRawDb();
    ASSERT_EQ(sqlite3_trace_v2(raw, SQLITE_TRACE_STMT, [](unsigned, void* context, void*, void*) {
        auto& gate = *static_cast<LoadGate*>(context);
        if (std::this_thread::get_id() != gate.testThread && !gate.entered.try_wait()) {
            gate.entered.count_down();
            gate.resume.wait();
        }
        return 0; }, &gate), SQLITE_OK);
    db.SaveMatch(match);
    const bool entered = WaitForTestCondition([&] { return gate.entered.try_wait(); });
    const auto reloading = model.Read();
    gate.resume.count_down();
    const bool loaded = WaitForTestCondition(ready);
    sqlite3_trace_v2(raw, 0, nullptr, nullptr);

    ASSERT_TRUE(entered);
    EXPECT_EQ(reloading.state, ReadState::Loading);
    EXPECT_EQ(reloading.value, empty.value);
    ASSERT_TRUE(loaded);
    ASSERT_TRUE(model.Read().value);
    EXPECT_EQ(*model.Read().value, BracketResult::Unknown);

    match.resultPending = false;
    db.SaveMatch(match);
    ASSERT_TRUE(WaitForTestCondition(ready));
    ASSERT_TRUE(model.Read().value);
    EXPECT_EQ(*model.Read().value, BracketResult::Lost);

    const auto changed = model.Use(TournamentBracketKey::View{key.account, key.startUnix, key.secondChanceUnix, "not-yet-saved"});
    EXPECT_EQ(changed.state, ReadState::Loading);
    EXPECT_FALSE(changed.value);
    ASSERT_TRUE(WaitForTestCondition(ready));
    ASSERT_TRUE(model.Read().value);
    EXPECT_EQ(*model.Read().value, BracketResult::Unknown);
}

TEST(TournamentBracketModelTest, SqlFailureIsNotAnUnknownResultAndRecovers) {
    using database::ReadState;
    using Tournaments::BracketResult;
    DatabaseManager db(std::make_shared<SessionState>());
    ASSERT_TRUE(db.Initialize(":memory:"));
    auto* raw = db.GetRawDb();
    ASSERT_EQ(sqlite3_exec(raw, "ALTER TABLE MatchPlayers RENAME TO UnavailableMatchPlayers", nullptr, nullptr, nullptr), SQLITE_OK);
    auto& model = db.TournamentBracketModel();
    const TournamentBracketKey::View key{"Steam|bracket", 1000, 1900, ""};
    model.Use(key);
    ASSERT_TRUE(WaitForTestCondition([&] { return model.Read().state == ReadState::Failed; }));
    EXPECT_FALSE(model.Read().value);

    ASSERT_EQ(sqlite3_exec(raw, "ALTER TABLE UnavailableMatchPlayers RENAME TO MatchPlayers", nullptr, nullptr, nullptr), SQLITE_OK);
    ASSERT_TRUE(WaitForTestCondition([&] { return model.Use(key).state == ReadState::Ready; }));
    ASSERT_TRUE(model.Read().value);
    EXPECT_EQ(*model.Read().value, BracketResult::NoMatch);
}

TEST(ReplayUploadRetryTest, QueuedRetryMakesFailedUploadsPending) {
    DatabaseManager db(std::make_shared<SessionState>());
    ASSERT_TRUE(db.Initialize(":memory:"));
    ASSERT_TRUE(db.RecordDiscoveredReplay("failed.replay", "failed.replay", "", "failed", "Upload failed"));
    ASSERT_TRUE(db.RecordDiscoveredReplay("done.replay", "done.replay", "", "done"));

    db.AsyncRetryFailedReplayUploads();
    ASSERT_TRUE(WaitForTestCondition([&] {
        const auto pending = db.GetPendingReplayUploads();
        return pending.size() == 1 && pending.front().fileName == "failed.replay";
    }));
}
