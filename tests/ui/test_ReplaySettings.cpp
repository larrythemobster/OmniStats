#include "RmlUiControllerStateFixture.hpp"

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
