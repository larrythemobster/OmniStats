#include "RmlUiControllerStateFixture.hpp"

namespace {
    ConfigData DashboardConfig() {
        Config::Update([](ConfigData& c) {
            c.second_monitor_mode = true;
            c.dashboard_layout = DashboardLayout::DefaultLayout();
        });
        return Config::Read();
    }
}

TEST_F(RmlUiControllerStateTest, FailedRankLookupIsNotShownAsUnranked) {
    WarpDevice warp;
    if (!warp.Create(1280, 900)) GTEST_SKIP() << "WARP not available.";
    auto state = std::make_shared<UiState>();
    LiveMatchStoreTestAccess::Update(*state->liveMatch, [](MatchState& match) {
        match.inMatch = true;
        match.myPrimaryId = "Steam|me";
        match.roster["Steam|me"] = PlayerData{.primaryId = "Steam|me", .name = "Me", .team = 0, .fetched = true};
        match.roster["Epic|foe"] = PlayerData{.primaryId = "Epic|foe", .name = "Foe", .team = 1, .fetched = true, .fetchFailed = true};
    });
    auto config = DashboardConfig();
    config.enable_mmr_tracking = true;
    RmlUiController controller(state, nullptr);
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1280, 900, 1.f));
    controller.Update(config);
    controller.Render();
    const auto html = DashboardRoot(controller)->GetInnerRML();
    EXPECT_NE(html.find("Couldn't load rank"), std::string::npos);
    EXPECT_NE(html.find("Unranked"), std::string::npos);
}
