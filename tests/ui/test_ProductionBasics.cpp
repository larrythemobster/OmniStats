#include "RmlUiControllerStateFixture.hpp"

#include "ui/WhatsNew.hpp"

namespace {
    ConfigData DashboardConfig() {
        Config::Update([](ConfigData& c) {
            c.second_monitor_mode = true;
            c.dashboard_layout = DashboardLayout::DefaultLayout();
        });
        return Config::Read();
    }
}

TEST(WhatsNew, NotesOnlyApplyToTheirOwnVersion) {
    const auto changes = WhatsNew::For("2.7.0\r\nnew: Backups | Saved weekly.\r\n\r\nnot a change\r\nfix: No detail\nmore: Overlay | Cards fade.", "2.7.0");
    ASSERT_EQ(changes.size(), 3u);
    EXPECT_EQ(changes[0].title, "Backups");
    EXPECT_EQ(changes[0].detail, "Saved weekly.");
    EXPECT_EQ(changes[0].kind, WhatsNew::Kind::New);
    EXPECT_EQ(changes[1].title, "No detail");
    EXPECT_TRUE(changes[1].detail.empty());
    EXPECT_EQ(changes[1].kind, WhatsNew::Kind::Fix);
    EXPECT_EQ(changes[2].title, "Overlay");
    EXPECT_EQ(changes[2].detail, "Cards fade.");
    EXPECT_EQ(changes[2].kind, WhatsNew::Kind::More);
    EXPECT_TRUE(WhatsNew::For("2.7.0\nnew: Backups", "2.7.1").empty());
    EXPECT_TRUE(WhatsNew::For("", "2.7.0").empty());
}

TEST_F(RmlUiControllerStateTest, ResettingTheDashboardCanBeUndone) {
    WarpDevice warp;
    if (!warp.Create(1280, 900)) GTEST_SKIP() << "WARP not available.";
    auto config = DashboardConfig();
    Config::Update([](ConfigData& c) { c.dashboard_layout.leftColumnWeight = 0.7f; });
    config = Config::Read();
    RmlUiController controller(std::make_shared<UiState>(), nullptr);
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1280, 900, 1.f));
    controller.Update(config);
    const auto press = [&](const char* action) {
        auto button = Document(controller)->CreateElement("button");
        button->SetAttribute("data-action", action);
        Click(controller, button.get());
    };
    press("reset-dashboard");
    EXPECT_NE(Config::Read().dashboard_layout.leftColumnWeight, 0.7f);
    EXPECT_FALSE(SettingsRoot(controller)->HasChildNodes()) << "a reset must not open Settings";
    auto* undo = ToastRoot(controller)->QuerySelector(".toast-undo");
    ASSERT_NE(undo, nullptr);
    undo->Click();
    EXPECT_FLOAT_EQ(Config::Read().dashboard_layout.leftColumnWeight, 0.7f);
}

TEST_F(RmlUiControllerStateTest, TabReachesButtonsAndStaysInFrontOfTheDashboard) {
    WarpDevice warp;
    if (!warp.Create(1280, 900)) GTEST_SKIP() << "WARP not available.";
    auto state = std::make_shared<UiState>();
    RmlUiController controller(state, nullptr);
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1280, 900, 1.f));
    const auto config = DashboardConfig();
    controller.Update(config);
    controller.Render();
    auto* context = RmlContext(controller);
    const auto tab = [&] {
        controller.ProcessWindowMessage(nullptr, WM_KEYDOWN, VK_TAB, 0);
        controller.Render();
        return context->GetFocusElement();
    };
    auto* first = tab();
    ASSERT_NE(first, nullptr);
    EXPECT_EQ(first->GetTagName(), "button");
    EXPECT_TRUE(first->IsPseudoClassSet("focus-visible"));

    state->ui.showMenu = true;
    controller.Update(config, false);
    controller.Render();
    auto* settings = SettingsRoot(controller);
    bool openedPage = false;
    for (int i = 0; i < 40; ++i) {
        auto* focus = tab();
        ASSERT_NE(focus, nullptr);
        ASSERT_TRUE(focus->Closest("#settings-root") == settings) << "Tab left Settings at step " << i;
        if (focus->GetAttribute<Rml::String>("data-action", "") != "settings-page" || focus->IsClassSet("active")) continue;
        const auto page = focus->GetAttribute<Rml::String>("data-page", "");
        context->ProcessKeyDown(Rml::Input::KI_RETURN, 0);
        controller.Update(config, false);
        controller.Render();
        openedPage = settings->QuerySelector(".settings-page")->GetAttribute<Rml::String>("data-page", "") == page;
        break;
    }
    EXPECT_TRUE(openedPage) << "Enter must press the focused button";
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

TEST_F(RmlUiControllerStateTest, ReplacingTheSourceKeyAsksFirst) {
    WarpDevice warp;
    if (!warp.Create(1280, 900)) GTEST_SKIP() << "WARP not available.";
    Config::Update([](ConfigData& c) { c.streaming_token = "original"; });
    auto state = std::make_shared<UiState>();
    state->ui.showMenu = true;
    RmlUiController controller(state, nullptr);
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1280, 900, 1.f));
    controller.Update(Config::Read());
    const auto press = [&](const char* action) {
        auto button = Document(controller)->CreateElement("button");
        button->SetAttribute("data-action", action);
        Click(controller, button.get());
    };
    press("streaming-rotate-key");
    EXPECT_EQ(Config::Read().streaming_token, "original");
    ASSERT_NE(SettingsRoot(controller)->QuerySelector("[data-action='confirm-rotate-key']"), nullptr);
    press("confirm-rotate-key");
    EXPECT_NE(Config::Read().streaming_token, "original");
    EXPECT_EQ(SettingsRoot(controller)->QuerySelector("[data-action='confirm-rotate-key']"), nullptr);
}

TEST_F(RmlUiControllerStateTest, StartupNoticesAreShownOnce) {
    WarpDevice warp;
    if (!warp.Create(1280, 900)) GTEST_SKIP() << "WARP not available.";
    auto state = std::make_shared<UiState>();
    state->ui.startupNotices.push_back({"Your settings file was damaged.", true});
    RmlUiController controller(state, nullptr);
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1280, 900, 1.f));
    controller.Update(DashboardConfig());
    ASSERT_NE(ToastRoot(controller)->QuerySelector(".toast.error"), nullptr);
    EXPECT_TRUE(state->ui.startupNotices.empty());
}
