#include "RmlUiControllerStateFixture.hpp"
#include "../LiveMatchStoreTestAccess.hpp"

TEST_F(RmlUiControllerStateTest, ExpiredToastClearsInsteadOfBecomingPermanent) {
    auto state = std::make_shared<UiState>();
    RmlUiController controller(state, nullptr);

    SeedExpiredToast(controller);
    ASSERT_TRUE(HasToastMessage(controller));

    RebuildVisibleUi(controller);

    EXPECT_FALSE(HasToastMessage(controller));
    EXPECT_EQ(ToastDeadline(controller), 0);
}

TEST_F(RmlUiControllerStateTest, DismissedUpdatePromptReopensForDifferentAvailableVersion) {
    WarpDevice warp;
    ASSERT_TRUE(warp.Create(1280, 800));
    Config::Update([](ConfigData& config) {
        config.second_monitor_mode = true;
        config.enable_auto_updates = false;
    },
                   false);
    auto state = std::make_shared<UiState>();
    RmlUiController controller(state, nullptr);
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1280, 800, 1.0f));
    const auto publishVersion = [&](std::string version) {
        {
            std::lock_guard lock(state->status->updateMutex);
            state->status->updateAvailable.store(!version.empty());
            state->status->updateAvailableVersion = std::move(version);
        }
        RebuildVisibleUi(controller);
    };
    auto* dashboard = DashboardRoot(controller);
    ASSERT_NE(dashboard, nullptr);
    publishVersion("2.7.1");
    auto* later = dashboard->QuerySelector("[data-action='dismiss-update']");
    ASSERT_NE(later, nullptr);
    Click(controller, later);
    EXPECT_EQ(dashboard->QuerySelector(".update-dialog"), nullptr);

    publishVersion("");
    publishVersion("2.7.1");
    EXPECT_EQ(dashboard->QuerySelector(".update-dialog"), nullptr);
    publishVersion("2.7.2");
    auto* prompt = dashboard->QuerySelector(".update-dialog");
    ASSERT_NE(prompt, nullptr);
    EXPECT_NE(prompt->GetInnerRML().find("v2.7.2"), std::string::npos);
}

TEST_F(RmlUiControllerStateTest, UpdateTooltipTextStaysInsideItsBox) {
    WarpDevice warp;
    if (!warp.Create(1280, 800)) GTEST_SKIP() << "WARP not available.";
    Config::Update([](ConfigData& config) {
        config.second_monitor_mode = true;
        config.enable_auto_updates = true;
    },
                   false);
    auto state = std::make_shared<UiState>();
    RmlUiController controller(state, nullptr);
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1280, 800, 1.0f));
    auto* context = RmlContext(controller);
    for (const char* version : {"", "2.6.2", "12.16.12"}) {
        for (const bool failed : {false, true}) {
            SCOPED_TRACE(std::string(version) + (failed ? " failed" : " available"));
            {
                std::lock_guard lock(state->status->updateMutex);
                state->status->updateAvailable.store(true);
                state->status->updateAvailableVersion = version;
            }
            state->status->updateDownloadFailed.store(failed);
            RebuildVisibleUi(controller);
            context->Update();
            auto* button = DashboardRoot(controller)->QuerySelector(".version-update");
            ASSERT_NE(button, nullptr);
            const auto center = button->GetAbsoluteOffset() + button->GetBox().GetSize() * 0.5f;
            context->ProcessMouseMove(static_cast<int>(center.x), static_cast<int>(center.y), 0);
            context->Update();
            auto* tooltip = button->QuerySelector(".tooltip-bubble");
            ASSERT_NE(tooltip, nullptr);
            ASSERT_TRUE(tooltip->IsVisible(true));
            EXPECT_LE(tooltip->GetScrollWidth(), tooltip->GetClientWidth() + 1.0f);
            EXPECT_GE(tooltip->GetAbsoluteLeft(), 0.0f);
            context->ProcessMouseMove(0, 0, 0);
        }
    }
}

TEST_F(RmlUiControllerStateTest, AvailableUpdateDoesNotBringHiddenOverlayToFront) {
    auto state = std::make_shared<UiState>();
    RmlUiController controller(state, nullptr);

    state->status->updateAvailableVersion = "2.7.1";
    state->status->updateAvailable.store(true);

    EXPECT_FALSE(controller.WantsAttention());
}

TEST_F(RmlUiControllerStateTest, HeadlessControllerDoesNotClearForeignRmlInterfaces) {
    RmlSystemInterfaceWin32 sentinel;
    Rml::SystemInterface* previous = Rml::GetSystemInterface();
    Rml::SetSystemInterface(&sentinel);
    {
        auto state = std::make_shared<UiState>();
        RmlUiController controller(state, nullptr);
    }
    EXPECT_EQ(Rml::GetSystemInterface(), &sentinel);
    Rml::SetSystemInterface(previous);
}

TEST_F(RmlUiControllerStateTest, DynamicRmlTextEscapesMarkupAndSanitizesInvalidUtf8) {
    const std::string input = std::string("<&\"'>") + "\xC0\xAF" + "ok" + "\xF0\x9F\x98\x80" + "\xED\xA0\x80";
    const std::string escaped = EscapeText(input);

    EXPECT_EQ(escaped, "&lt;&amp;&quot;&#39;&gt;\xEF\xBF\xBD\xEF\xBF\xBDok\xF0\x9F\x98\x80\xEF\xBF\xBD\xEF\xBF\xBD\xEF\xBF\xBD");
}

TEST_F(RmlUiControllerStateTest, EffectivePrimarySelectsAccountStatsAndLifetimeHistory) {
    auto state = std::make_shared<UiState>();
    auto db = std::make_shared<DatabaseManager>();
    ASSERT_TRUE(db->Initialize(":memory:"));
    auto& stats = db->AccountStatsModel();
    auto& lifetime = db->LifetimeMmrModel();

    Config::Update([](ConfigData& c) { c.last_primary_id = "Steam|TEST123"; }, true);
    ConfigData config = Config::Read();
    RmlUiController controller(state, db);

    controller.Update(config);
    EXPECT_EQ(stats.ObservedKey(), AccountStatsKey{"Steam|TEST123"});
    EXPECT_EQ(lifetime.ObservedKey(), LifetimeMmrKey({"Steam|TEST123", "2v2"}));
    ASSERT_TRUE(WaitForTestCondition([&] {
        return stats.Read().state == database::ReadState::Ready && lifetime.Read().state == database::ReadState::Ready;
    }));
    const auto saved = stats.Read();
    const auto savedLifetime = lifetime.Read();

    controller.Update(config);
    EXPECT_EQ(Snapshot(controller).lifetimeMmr.revision, savedLifetime.revision);
    EXPECT_EQ(Snapshot(controller).accountStats.revision, saved.revision);

    LiveMatchStoreTestAccess::SetLocalPrimaryId(*state->liveMatch, "Steam|LIVE456");
    controller.Update(config, false);
    EXPECT_EQ(stats.ObservedKey(), AccountStatsKey{"Steam|LIVE456"});
    EXPECT_EQ(Snapshot(controller).accountStats.state, database::ReadState::Loading);
    EXPECT_FALSE(Snapshot(controller).accountStats.value);
    EXPECT_EQ(lifetime.ObservedKey(), LifetimeMmrKey({"Steam|LIVE456", "2v2"}));
    EXPECT_EQ(Snapshot(controller).lifetimeMmr.state, database::ReadState::Loading);
    EXPECT_FALSE(Snapshot(controller).lifetimeMmr.value);
}

TEST_F(RmlUiControllerStateTest, InvalidDpiScaleFallsBackSafely) {
    auto state = std::make_shared<UiState>();
    RmlUiController controller(state, nullptr);

    controller.SetDpiScale(std::numeric_limits<float>::quiet_NaN());
    EXPECT_FLOAT_EQ(DpiScale(controller), 1.0f);
    controller.SetDpiScale(-10.0f);
    EXPECT_FLOAT_EQ(DpiScale(controller), 1.0f);
    controller.SetDpiScale(1.5f);
    EXPECT_FLOAT_EQ(DpiScale(controller), 1.5f);
}

TEST_F(RmlUiControllerStateTest, DependentCardDetailControlsStayDisabledWithParentCards) {
    auto state = std::make_shared<UiState>();
    RmlUiController controller(state, nullptr);
    ConfigData config = Config::Read();
    config.show_previous_games_summary = false;
    config.show_gamemode_breakdown = false;
    controller.Update(config);

    const std::string html = RenderCardSettings(controller);
    EXPECT_NE(html.find("data-setting='previous_games_limit' disabled='disabled'"), std::string::npos);
    EXPECT_NE(html.find("data-setting='gamemode_breakdown_scope' disabled='disabled'"), std::string::npos);
}

TEST_F(RmlUiControllerStateTest, HotReloadAppliesEditedStylesheet) {
    WarpDevice warp;
    if (!warp.Create(800, 600)) GTEST_SKIP() << "WARP not available.";
    const std::filesystem::path source = std::filesystem::path(OMNISTATS_SOURCE_DIR) / "resources" / "rml";
    const std::filesystem::path dev = std::filesystem::temp_directory_path() / "omnistats_rml_dev";
    std::filesystem::remove_all(dev);
    std::filesystem::copy(source, dev);
    SetEnvironmentVariableA("OMNISTATS_RML_DIR", dev.string().c_str());

    auto state = std::make_shared<UiState>();
    {
        RmlUiController controller(state, nullptr);
        ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 800, 600, 1.0f));
        controller.Update(Config::Read(), false);
        controller.Render();
        EXPECT_FLOAT_EQ(Document(controller)->GetProperty<float>("opacity"), 1.0f);

        std::ofstream(dev / "omnistats.rcss", std::ios::app) << "\nbody { opacity: 0.5; }\n";
        ReloadUi(controller);
        controller.Render();
        EXPECT_FLOAT_EQ(Document(controller)->GetProperty<float>("opacity"), 0.5f);
    }
    SetEnvironmentVariableA("OMNISTATS_RML_DIR", nullptr);
    std::filesystem::remove_all(dev);
}

TEST_F(RmlUiControllerStateTest, DeferredSelectRebuildSurvivesBlockedUpdateUntilInteractionEnds) {
    WarpDevice warp;
    if (!warp.Create(1280, 800)) GTEST_SKIP() << "WARP not available.";

    auto state = std::make_shared<UiState>();
    state->ui.showMenu = true;

    RmlUiController controller(state, nullptr);
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1280, 800, 1.0f));
    SetSettingsPage(controller, 6);
    controller.Update(Config::Read(), true);
    controller.Render();

    auto* root = SettingsRoot(controller);
    ASSERT_NE(root, nullptr);
    auto* details = root->QuerySelector("[data-action='toggle-card-details']");
    ASSERT_NE(details, nullptr);
    Click(controller, details);
    ASSERT_EQ(root->QuerySelector("[data-setting='widget_vis_event:live-roster']"), nullptr);

    auto* modeSelect = dynamic_cast<Rml::ElementFormControl*>(
        root->QuerySelector("[data-setting='widget_vis_mode:live-roster']"));
    ASSERT_NE(modeSelect, nullptr);
    modeSelect->SetValue("after_event");
    EXPECT_TRUE(HasDeferredSelectRebuild(controller));

    SimulateOverlayDragStart(controller, "main_stack", 1490.0f, 0.0f);
    controller.Update(Config::Read(), true, Config::Revision());
    EXPECT_TRUE(HasDeferredSelectRebuild(controller));
    EXPECT_EQ(SettingsRoot(controller)->QuerySelector("[data-setting='widget_vis_event:live-roster']"), nullptr);

    ClearOverlayDrag(controller);
    controller.Update(Config::Read(), false, Config::Revision());
    controller.Render();
    EXPECT_FALSE(HasDeferredSelectRebuild(controller));
    EXPECT_NE(SettingsRoot(controller)->QuerySelector("[data-setting='widget_vis_event:live-roster']"), nullptr);
    EXPECT_NE(SettingsRoot(controller)->QuerySelector("[data-setting='widget_vis_seconds:live-roster']"), nullptr);
}
