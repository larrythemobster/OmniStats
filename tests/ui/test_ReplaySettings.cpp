#include "RmlUiControllerStateFixture.hpp"
#include "network/api/ReplayUploader.hpp"
#include <ctime>

TEST_F(RmlUiControllerStateTest, ReplayReviewShowsProviderWaitAndRequiresConsentForPrivateUpload) {
    auto config = Config::Read();
    config.auto_upload_replays = true;
    config.ballchasing_upload_notice_accepted = true;
    config.ballchasing_token = "current-account-token";
    config.ballchasing_visibility = "public";
    auto state = std::make_shared<UiState>();
    auto& queue = state->status->replayUploadStatus;
    queue.review = 2;
    queue.reviewId = 4'294'967'297LL;
    queue.reviewFileName = "Final & <rematch>.replay";
    queue.reviewVisibility = "unlisted";
    queue.retryAt = 2'000'000'000;
    queue.retryReason = "Ballchasing daily upload quota reached";
    auto render = [&] { return SettingsPages::RenderReplays(config, {}, false, state, BindCaptureTarget::None, {}); };
    const auto page = render();
    EXPECT_NE(page.find("2 awaiting review"), std::string::npos);
    EXPECT_NE(page.find(EscapeText(queue.reviewFileName)), std::string::npos);
    EXPECT_NE(page.find("Original visibility: unlisted"), std::string::npos);
    EXPECT_NE(page.find("Upload privately to current account"), std::string::npos);
    EXPECT_EQ(page.find(config.ballchasing_token), std::string::npos);
    EXPECT_EQ(page.find("rejected"), std::string::npos);
    EXPECT_NE(page.find(queue.retryReason), std::string::npos);
    const std::time_t retry = queue.retryAt;
    std::tm local{};
    ASSERT_EQ(localtime_s(&local, &retry), 0);
    char expected[48]{};
    ASSERT_NE(std::strftime(expected, sizeof expected, "%d %b %Y at %H:%M:%S", &local), 0u);
    EXPECT_NE(page.find(expected), std::string::npos);

    auto expectDiscardOnly = [&] {
        const auto paused = render();
        EXPECT_NE(paused.find("Discard upload"), std::string::npos);
        EXPECT_EQ(paused.find("replay-review-private"), std::string::npos);
    };
    state->status->ballchasingTokenRejected.store(true);
    expectDiscardOnly();
    state->status->ballchasingTokenRejected.store(false);
    config.auto_upload_replays = false;
    expectDiscardOnly();
    config.auto_upload_replays = true;
    config.ballchasing_upload_notice_accepted = false;
    expectDiscardOnly();
    config.ballchasing_upload_notice_accepted = true;
    config.terms_accepted_version.clear();
    expectDiscardOnly();
    config.terms_accepted_version = Config::CurrentTermsVersion;
    config.ballchasing_token = "invalid\r\ntoken";
    expectDiscardOnly();
    config.ballchasing_token.clear();
    expectDiscardOnly();
}

TEST_F(RmlUiControllerStateTest, ReplayReviewBindsOnlyTheChosenFileToTheSavedAccountPrivately) {
    WarpDevice warp;
    if (!warp.Create(1280, 900)) GTEST_SKIP() << "WARP not available.";
    Config::Update([](ConfigData& c) {
        c.auto_upload_replays = true;
        c.ballchasing_upload_notice_accepted = true;
        c.ballchasing_token = "new-account";
        c.ballchasing_visibility = "public";
    },
                   false);
    auto db = std::make_shared<DatabaseManager>();
    ASSERT_TRUE(db->Initialize(":memory:"));
    ASSERT_TRUE(db->RecordDiscoveredReplay("one.replay", "one.replay", "", "review", "", ReplayDestinationFingerprint("old-account"), "unlisted"));
    ASSERT_TRUE(db->RecordDiscoveredReplay("two.replay", "two.replay", "", "review"));
    auto state = std::make_shared<UiState>();
    state->ui.showMenu = true;
    state->status->replayUploadStatus = db->GetReplayUploadStatus();
    RmlUiController controller(state, db);
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1280, 900, 1.0f));
    SetSettingsPage(controller, 9);
    controller.Update(Config::Read());
    auto* approve = SettingsRoot(controller)->QuerySelector("[data-action='replay-review-private']");
    ASSERT_NE(approve, nullptr);
    const auto violations = database::RenderThreadGuard::ViolationCount();
    {
        database::RenderThreadGuard renderThread;
        Click(controller, approve);
    }
    EXPECT_EQ(database::RenderThreadGuard::ViolationCount(), violations);
    ASSERT_TRUE(WaitForTestCondition([&] { return db->GetReplayUploadStatus().review == 1; }));
    const auto chosen = db->GetReplayUploadByPath("one.replay");
    ASSERT_TRUE(chosen);
    EXPECT_EQ(chosen->state, "pending");
    EXPECT_EQ(chosen->destinationFingerprint, ReplayDestinationFingerprint("new-account"));
    EXPECT_EQ(chosen->visibility, "private");
    EXPECT_TRUE(chosen->keepPrivate);
    EXPECT_EQ(db->GetReplayUploadStatus().reviewFileName, "two.replay");
    EXPECT_EQ(Config::Read().ballchasing_visibility, "public");
}

TEST_F(RmlUiControllerStateTest, ReplayReviewBlocksStaleApprovalAndRetryDoesNotResetRejectedToken) {
    WarpDevice warp;
    if (!warp.Create(1280, 900)) GTEST_SKIP() << "WARP not available.";
    Config::Update([](ConfigData& c) {
        c.auto_upload_replays = true;
        c.ballchasing_upload_notice_accepted = true;
        c.ballchasing_token = "first-account";
    },
                   false);
    auto db = std::make_shared<DatabaseManager>();
    ASSERT_TRUE(db->Initialize(":memory:"));
    ASSERT_TRUE(db->RecordDiscoveredReplay("review.replay", "review.replay", "", "review"));
    ASSERT_TRUE(db->RecordDiscoveredReplay("failed.replay", "failed.replay", "", "failed", "", ReplayDestinationFingerprint("second-account"), "private"));
    auto state = std::make_shared<UiState>();
    state->ui.showMenu = true;
    state->status->replayUploadStatus = db->GetReplayUploadStatus();
    RmlUiController controller(state, db);
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1280, 900, 1.0f));
    SetSettingsPage(controller, 9);
    controller.Update(Config::Read());
    auto* root = SettingsRoot(controller);
    auto* approve = root->QuerySelector("[data-action='replay-review-private']");
    ASSERT_NE(approve, nullptr);
    Config::Update([](ConfigData& c) { c.ballchasing_token = "second-account"; }, false);
    Click(controller, approve);
    controller.Update(Config::Read());
    approve = root->QuerySelector("[data-action='replay-review-private']");
    ASSERT_NE(approve, nullptr);
    state->status->ballchasingTokenRejected.store(true);
    Click(controller, approve);
    controller.Update(Config::Read(), false);
    EXPECT_EQ(root->QuerySelector("[data-action='replay-review-private']"), nullptr);
    auto* retry = root->QuerySelector("[data-action='retry-failed-uploads']");
    ASSERT_NE(retry, nullptr);
    Click(controller, retry);
    ASSERT_TRUE(WaitForTestCondition([&] { return db->GetReplayUploadStatus().failed == 0; }));
    EXPECT_TRUE(state->status->ballchasingTokenRejected.load());
    auto* discard = root->QuerySelector("[data-action='replay-review-discard']");
    ASSERT_NE(discard, nullptr);
    Click(controller, discard);
    ASSERT_TRUE(WaitForTestCondition([&] { return db->GetReplayUploadStatus().review == 0; }));
    const auto file = db->GetReplayUploadByPath("review.replay");
    ASSERT_TRUE(file);
    EXPECT_EQ(file->state, "skipped");
    EXPECT_TRUE(file->destinationFingerprint.empty());
}

TEST_F(RmlUiControllerStateTest, ReplaySaveShortcutErrorIsEscapedAndOnlyShownDuringCapture) {
    auto config = Config::Read();
    config.auto_save_replays = true;
    auto state = std::make_shared<UiState>();
    state->ui.shortcutError = "Already used by <menu> & overlay";
    const auto escaped = EscapeText(state->ui.shortcutError);
    const auto active = SettingsPages::RenderReplays(config, {}, false, state, BindCaptureTarget::KeySaveReplay, {});
    EXPECT_NE(active.find(escaped), std::string::npos);
    EXPECT_EQ(active.find(state->ui.shortcutError), std::string::npos);
    const auto idle = SettingsPages::RenderReplays(config, {}, false, state, BindCaptureTarget::None, {});
    EXPECT_EQ(idle.find(escaped), std::string::npos);
}

TEST_F(RmlUiControllerStateTest, HistoryEnablesLocalReplayAnalysisWithoutSavingOrUploading) {
    WarpDevice warp;
    if (!warp.Create(1280, 900)) GTEST_SKIP() << "WARP not available.";
    Config::Update([](ConfigData& config) {
        config.analyze_saved_replays = false;
        config.auto_save_replays = false;
        config.auto_upload_replays = false;
        config.ballchasing_upload_notice_accepted = false;
    },
                   false);
    auto state = std::make_shared<UiState>();
    RmlUiController controller(state, nullptr);
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1280, 900, 1.0f));
    controller.Update(Config::Read(), false);
    controller.OpenHistory();
    auto& history = HistoryModel(controller);
    history.OpenDetail();
    history.SetDetailTab("boost");
    auto detail = std::make_shared<MatchDetail>();
    detail->found = true;
    detail->accountPrimaryId = "Epic|me|0";
    auto& analytics = detail->analytics.emplace();
    analytics.playSeconds = 300;
    auto& player = analytics.players.emplace_back();
    player.primaryId = detail->accountPrimaryId;
    player.team = 0;
    player.name = "Me";
    player.car.emplace().sampledSeconds = 300;
    history.SetDetail(detail);
    controller.Render();

    auto* settings = HistoryDocument(controller)->QuerySelector("[data-action='open-replay-settings']");
    ASSERT_NE(settings, nullptr);
    Click(controller, settings);
    controller.Update(Config::Read(), true);
    controller.Render();
    EXPECT_FALSE(IsHistoryVisible(controller));
    ASSERT_TRUE(state->ui.showMenu);
    auto* toggle = SettingsRoot(controller)->QuerySelector("[data-setting='analyze_saved_replays']");
    ASSERT_NE(toggle, nullptr);
    toggle->Click();
    controller.Update(Config::Read(), true, Config::Revision());
    const auto updated = Config::Read();
    EXPECT_TRUE(updated.analyze_saved_replays);
    EXPECT_FALSE(updated.auto_save_replays);
    EXPECT_FALSE(updated.auto_upload_replays);
    EXPECT_FALSE(updated.ballchasing_upload_notice_accepted);
}
