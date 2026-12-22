#include "RmlUiControllerStateFixture.hpp"
#include "ui/rml/services/ShortcutBindings.hpp"
#include "ui/rml/widgets/TournamentWidget.hpp"

TEST_F(RmlUiControllerStateTest, ReplaySavingKeepsInlineLegacySaveReplayBindControl) {
    auto state = std::make_shared<UiState>();
    ConfigData config = Config::Read();
    config.auto_save_replays = true;
    config.key_save_replay = 0x52;

    RmlUiController controller(state, nullptr);
    controller.Update(config);
    std::string html = RenderIntegrationSettings(controller);
    const std::string bindTarget = SaveReplayBindTarget();
    EXPECT_NE(html.find("data-action='capture-bind' data-bind='" + bindTarget + "'"), std::string::npos);
    EXPECT_NE(html.find("data-action='clear-bind' data-bind='" + bindTarget + "'"), std::string::npos);

    BeginSaveReplayKeyCapture(controller);
    html = RenderIntegrationSettings(controller);
    EXPECT_NE(html.find("Press a key..."), std::string::npos);
    EXPECT_NE(html.find("data-action='cancel-bind' data-bind='" + bindTarget + "'"), std::string::npos);

    config.auto_save_replays = false;
    controller.Update(config);
    html = RenderIntegrationSettings(controller);
    EXPECT_EQ(html.find("Save Replay Bind"), std::string::npos);
}

TEST_F(RmlUiControllerStateTest, MenuKeyCaptureUpdatesConfigAndControllerSnapshot) {
    auto state = std::make_shared<UiState>();
    Config::Update([](ConfigData& c) { c.key_menu = 0x41; });
    RmlUiController controller(state, nullptr);
    controller.Update(Config::Read());

    CaptureMenuKey(controller, state, 0x42);

    EXPECT_EQ(Config::Read().key_menu, 0x42);
    EXPECT_EQ(ConfiguredMenuKey(controller), 0x42);
    EXPECT_FALSE(state->status->inputCaptureActive.load());
}

TEST_F(RmlUiControllerStateTest, CapturedKeyChangesOnlySelectedShortcut) {
    auto state = std::make_shared<UiState>();
    RmlUiController controller(state, nullptr);
    const ConfigData before = Config::Read();

    BeginOverlayKeyCapture(controller);
    EXPECT_TRUE(state->status->inputCaptureActive.load());
    state->ui.lastKeyboardKeyPressed = VK_F10;
    controller.Update(Config::Read());

    const ConfigData after = Config::Read();
    EXPECT_EQ(after.key_overlay, VK_F10);
    EXPECT_EQ(after.key_menu, before.key_menu);
    EXPECT_FALSE(state->status->inputCaptureActive.load());
}

TEST_F(RmlUiControllerStateTest, EscapeCancelsShortcutCaptureWithoutChangingBinding) {
    auto state = std::make_shared<UiState>();
    RmlUiController controller(state, nullptr);
    const int previous = Config::Read().key_overlay;

    BeginOverlayKeyCapture(controller);
    state->ui.lastKeyboardKeyPressed = VK_ESCAPE;
    controller.Update(Config::Read());

    EXPECT_EQ(Config::Read().key_overlay, previous);
    EXPECT_FALSE(state->status->inputCaptureActive.load());
}

TEST_F(RmlUiControllerStateTest, ClosingSettingsCancelsPendingShortcutWithoutChangingBinding) {
    auto state = std::make_shared<UiState>();
    state->ui.showMenu = true;
    RmlUiController controller(state, nullptr);
    const int previous = Config::Read().key_overlay;

    BeginOverlayKeyCapture(controller);
    ASSERT_TRUE(state->status->inputCaptureActive.load());
    state->ui.showMenu = false;
    state->ui.lastKeyboardKeyPressed = VK_F10;
    controller.Update(Config::Read());

    EXPECT_FALSE(state->status->inputCaptureActive.load());
    EXPECT_EQ(Config::Read().key_overlay, previous);
}

TEST_F(RmlUiControllerStateTest, RawControllerFallbackOnlyUpdatesSelectedBinding) {
    auto state = std::make_shared<UiState>();
    RmlUiController controller(state, nullptr);
    const ConfigData before = Config::Read();

    state->ui.controllerIsGameController = false;
    BeginCycleControllerCapture(controller);
    state->status->lastRawControllerButtonPressed.store(9);
    controller.Update(Config::Read());

    const ConfigData after = Config::Read();
    EXPECT_TRUE(after.gamepad_cycle_raw);
    EXPECT_EQ(after.gamepad_cycle_raw_button, 9);
    EXPECT_EQ(after.gamepad_overlay, before.gamepad_overlay);
    EXPECT_EQ(after.gamepad_overlay_raw, before.gamepad_overlay_raw);
    EXPECT_FALSE(state->status->inputCaptureActive.load());
}

TEST_F(RmlUiControllerStateTest, SettingsToggleRetainsLiveCardsAndReleasesOverlayDrag) {
    WarpDevice warp;
    ASSERT_TRUE(warp.Create(1280, 900));
    auto state = std::make_shared<UiState>();
    auto config = Config::Read();
    config.ResetLayouts();
    state->ui.showSessionView = true;
    RmlUiController controller(state, nullptr);
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1280, 900, 1.f));
    controller.Update(config);
    controller.Render();
    auto* overlay = OverlayRoot(controller);
    auto* card = overlay->QuerySelector(".overlay-card[data-container='main_stack']");
    auto* session = overlay->QuerySelector("[data-card='session-view']");
    ASSERT_TRUE(card && session);
    auto* live = card->QuerySelector("[data-live-widget='live-roster']");
    ASSERT_NE(live, nullptr);
    const auto roster = live->GetObserverPtr();
    const bool visible = card->IsVisible();
    for (bool open : {true, false, true, false}) {
        state->ui.showMenu = open;
        controller.Update(config, false);
        controller.Render();
        ASSERT_TRUE(roster);
        ASSERT_EQ(card, overlay->QuerySelector(".overlay-card[data-container='main_stack']"));
        ASSERT_EQ(session, overlay->QuerySelector("[data-card='session-view']"));
        if (open || visible)
            EXPECT_TRUE(card->IsVisible());
        else
            EXPECT_TRUE(WaitForHidden(controller, config, card));
        EXPECT_EQ(card->IsClassSet("interactive"), open);
        EXPECT_EQ(card->GetAttribute<Rml::String>("data-action", ""), open ? "overlay-drag" : "");
        EXPECT_EQ(session->IsClassSet("floating-card-movable"), open);
    }
}

TEST_F(RmlUiControllerStateTest, OverlayCardsFadeBothWaysOnlyWithMotion) {
    WarpDevice warp;
    ASSERT_TRUE(warp.Create(1280, 900));
    auto state = std::make_shared<UiState>();
    auto config = Config::Read();
    config.ResetLayouts();
    config.second_monitor_mode = false;
    RmlUiController controller(state, nullptr);
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1280, 900, 1.f));
    controller.Update(config);
    controller.Render();
    auto* card = OverlayRoot(controller)->QuerySelector(".overlay-card[data-container='main_stack']");
    ASSERT_NE(card, nullptr);
    const auto show = [&](bool visible) {
        state->SetOverlayVisible(visible);
        controller.Update(config, false);
        controller.Render();
    };
    for (bool motion : {true, false}) {
        SCOPED_TRACE(motion);
        RmlContext(controller)->ActivateTheme("motion", motion);
        show(false);
        ASSERT_TRUE(WaitForHidden(controller, config, card));
        show(true);
        ASSERT_TRUE(card->IsVisible());
        if (motion)
            EXPECT_LT(card->GetComputedValues().opacity(), 1.f);
        else
            EXPECT_FLOAT_EQ(card->GetComputedValues().opacity(), 1.f);
        ASSERT_TRUE(WaitForTestCondition([&] {
            controller.Render();
            return card->GetComputedValues().opacity() == 1.f;
        }));
        auto* roster = card->QuerySelector("[data-live-widget='live-roster']");
        ASSERT_NE(roster, nullptr);
        show(false);
        EXPECT_EQ(card->IsVisible(), motion);
        if (!motion) continue;
        EXPECT_TRUE(roster->IsVisible(true)) << "the card must not collapse while it fades";
        ASSERT_TRUE(WaitForTestCondition([&] {
            controller.Render();
            return card->GetComputedValues().opacity() < 0.8f;
        }));
        show(true);
        ASSERT_TRUE(Settle(controller));
        EXPECT_TRUE(card->IsVisible());
        EXPECT_FLOAT_EQ(card->GetComputedValues().opacity(), 1.f);
        show(false);
        EXPECT_TRUE(WaitForHidden(controller, config, card));
    }
}

TEST_F(RmlUiControllerStateTest, WindowMotionReleasesInputAndCancelsStaleDismissals) {
    WarpDevice warp;
    ASSERT_TRUE(warp.Create(1280, 900));
    auto state = std::make_shared<UiState>();
    RmlUiController controller(state, nullptr);
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1280, 900, 1.f));
    auto* context = RmlContext(controller);
    auto* settings = SettingsRoot(controller);
    auto* history = HistoryDocument(controller);
    const auto update = [&] {
        controller.Update(Config::Read(), false);
        controller.Render();
    };
    const auto settle = [&] {
        return WaitForTestCondition([&] {
            controller.Render();
            return !controller.ShouldRender();
        });
    };
    for (const bool motion : {true, false}) {
        SCOPED_TRACE(motion);
        context->ActivateTheme("motion", motion);
        controller.OpenSettings();
        update();
        auto* done = settings->QuerySelector("[data-action='close-settings']");
        ASSERT_NE(done, nullptr);
        ASSERT_TRUE(done->Focus());
        const auto pos = done->GetAbsoluteOffset() + done->GetBox().GetSize() * 0.5f;
        Click(controller, done);
        update();
        EXPECT_FALSE(controller.WantsInteraction());
        EXPECT_NE(context->GetFocusElement(), done);
        auto* hit = context->GetElementAtPoint(pos);
        EXPECT_FALSE(hit && hit->Closest(".settings-window"));
        if (!motion) EXPECT_EQ(settings->GetFirstChild(), nullptr);

        controller.OpenSettings();
        update();
        ASSERT_TRUE(settle());
        ASSERT_NE(settings->QuerySelector(".settings-window"), nullptr);
        controller.OpenHistory();
        update();
        ASSERT_TRUE(IsHistoryVisible(controller));
        ASSERT_TRUE(controller.ProcessWindowMessage(nullptr, WM_KEYDOWN, VK_ESCAPE, 0));
        controller.Render();
        EXPECT_FALSE(IsHistoryVisible(controller));
        if (!motion) EXPECT_FALSE(history->IsVisible());
        auto* center = context->GetElementAtPoint({640.f, 450.f});
        EXPECT_TRUE(center && center->Closest(".settings-window"));
        controller.OpenHistory();
        update();
        ASSERT_TRUE(settle());
        ASSERT_TRUE(history->IsVisible());
        if (motion) CaptureKickoffView(warp, controller, "window-open.png");
        ASSERT_TRUE(controller.ProcessWindowMessage(nullptr, WM_KEYDOWN, VK_ESCAPE, 0));
        controller.Render();
        if (motion) {
            auto* backdrop = history->QuerySelector(".view-backdrop");
            ASSERT_NE(backdrop, nullptr);
            ASSERT_TRUE(WaitForTestCondition([&] {
                controller.Render();
                return !history->IsVisible() || backdrop->GetComputedValues().opacity() < 0.8f;
            }));
            if (history->IsVisible()) CaptureKickoffView(warp, controller, "window-closing.png");
        }
        ASSERT_TRUE(settle());
        EXPECT_FALSE(history->IsVisible());
        state->ui.showMenu = false;
        update();
        ASSERT_TRUE(settle());
        EXPECT_EQ(settings->GetFirstChild(), nullptr);
        EXPECT_FALSE(controller.WantsInteraction());
    }
}

TEST_F(RmlUiControllerStateTest, DashboardControlsTakeClicksAndOpeningSettingsPreservesGraphState) {
    constexpr int width = 1071, height = 1032;
    WarpDevice warp;
    if (!warp.Create(width, height)) GTEST_SKIP() << "WARP not available.";
    Config::Update([](ConfigData& config) { config.second_monitor_mode = true; }, false);
    auto state = std::make_shared<UiState>();
    RmlUiController controller(state, nullptr);
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), width, height, 1.0f));
    const auto draw = [&] {
        controller.Update(Config::Read(), false);
        controller.Render();
    };
    draw();
    auto* dashboard = DashboardRoot(controller);
    const auto caption = [&](Rml::Element* element) {
        const auto center = element->GetAbsoluteOffset() + element->GetBox().GetSize() * 0.5f;
        return controller.IsDashboardCaption(static_cast<int>(center.x), static_cast<int>(center.y));
    };
    auto* title = dashboard->QuerySelector(".brand-title");
    ASSERT_NE(title, nullptr);
    EXPECT_TRUE(caption(title));
    Rml::ElementList controls;
    dashboard->QuerySelectorAll(controls, ".topbar-actions button");
    ASSERT_FALSE(controls.empty());
    for (auto* control : controls)
        EXPECT_FALSE(caption(control)) << control->GetInnerRML();
    auto* graph = dashboard->QuerySelector("[data-live-widget='mmr-graph']");
    ASSERT_NE(graph, nullptr);
    graph->SetAttribute("data-graph-probe", "active");
    const auto click = [&](Rml::Element* button) {
        ASSERT_NE(button, nullptr);
        const auto point = button->GetAbsoluteOffset() + button->GetBox().GetSize() * 0.5f;
        auto* context = RmlContext(controller);
        context->ProcessMouseMove(static_cast<int>(point.x), static_cast<int>(point.y), 0);
        context->ProcessMouseButtonDown(0, 0);
        context->ProcessMouseButtonUp(0, 0);
        draw();
    };
    ASSERT_NO_FATAL_FAILURE(click(dashboard->QuerySelector("[data-action='open-settings']")));
    ASSERT_NE(SettingsRoot(controller)->QuerySelector(".layout-map"), nullptr);
    EXPECT_NE(dashboard->QuerySelector("[data-graph-probe='active']"), nullptr);
    ASSERT_NO_FATAL_FAILURE(click(SettingsRoot(controller)->QuerySelector("[data-action='close-settings']")));
    EXPECT_FALSE(state->ui.showMenu);
    EXPECT_NE(dashboard->QuerySelector("[data-graph-probe='active']"), nullptr);
}

TEST_F(RmlUiControllerStateTest, TopbarBrandStaysClearOfTheButtonsAtLargeScales) {
    WarpDevice warp;
    if (!warp.Create(1200, 900)) GTEST_SKIP() << "WARP not available.";
    Config::Update([](ConfigData& config) { config.second_monitor_mode = true; }, false);
    auto state = std::make_shared<UiState>();
    RmlUiController controller(state, nullptr);
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1200, 900, 1.0f));
    Tournaments::ScheduleSnapshot schedule;
    schedule.status = Tournaments::ScheduleStatus::Ready;
    schedule.slots = {{1000 + 22860, true, "2v2 Pentathlon", 2, {}}};
    for (int width : {1200, 1071, 1000, 900, 800, 720, 680, 640, 600, 533, 470, 400}) {
        SCOPED_TRACE(width);
        controller.Resize(width, 800, 1.0f);
        controller.Update(Config::Read());
        controller.Render();
        Rml::ElementList buttons;
        DashboardRoot(controller)->QuerySelectorAll(buttons, ".topbar-actions button");
        ASSERT_FALSE(buttons.empty());
        for (const char* selector : {".brand-logo", ".brand-title", ".match-status"}) {
            auto* element = DashboardRoot(controller)->QuerySelector(std::string(".dashboard-topbar ") + selector);
            ASSERT_NE(element, nullptr) << selector;
            if (element->IsVisible(true))
                EXPECT_LE(element->GetAbsoluteLeft() + element->GetOffsetWidth(), buttons.front()->GetAbsoluteLeft()) << selector;
        }
        EXPECT_LE(buttons.back()->GetAbsoluteLeft() + buttons.back()->GetOffsetWidth(), width);

        auto* actions = DashboardRoot(controller)->QuerySelector(".topbar-actions");
        auto pro = actions->GetOwnerDocument()->CreateElement("button");
        pro->SetClassNames("ghost compact");
        pro->SetInnerRML("Pro");
        auto* added = actions->InsertBefore(std::move(pro), buttons.front());
        DashboardRoot(controller)->QuerySelector("#tournament-topbar-root")->SetInnerRML(TournamentUi::RenderTopbar(schedule, 1000, false, 10));
        DashboardRoot(controller)->QuerySelector("#season-topbar-root")->SetInnerRML(TournamentUi::RenderSeasonChip({20, 100, 9000000, "official"}, 1000));
        RmlContext(controller)->Update();
        float edge = 0;
        for (const char* selector : {".brand-logo", ".brand-title", ".match-status", ".tournament-topbar", ".season-chip", ".topbar-actions"}) {
            auto* element = DashboardRoot(controller)->QuerySelector(std::string(".dashboard-topbar ") + selector);
            ASSERT_NE(element, nullptr) << selector;
            if (!element->IsVisible(true)) continue;
            EXPECT_GE(element->GetAbsoluteLeft() + 0.5f, edge) << selector;
            edge = element->GetAbsoluteLeft() + element->GetOffsetWidth();
        }
        EXPECT_LE(edge, width);
        actions->RemoveChild(added);
        for (const char* chip : {"#tournament-topbar-root", "#season-topbar-root"})
            DashboardRoot(controller)->QuerySelector(chip)->SetInnerRML("");
    }
}

TEST_F(RmlUiControllerStateTest, UncapturedKeyboardAndGamepadInputDoNotInvalidateSettings) {
    WarpDevice warp;
    if (!warp.Create(1200, 900)) GTEST_SKIP() << "WARP not available.";
    auto state = std::make_shared<UiState>();
    state->ui.showMenu = true;
    RmlUiController controller(state, nullptr);
    const ConfigData config = Config::Read();
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1200, 900, 1.0f));
    controller.Update(config);
    controller.Render();
    auto* behavior = SettingsRoot(controller)->QuerySelector("[data-action='settings-more']");
    ASSERT_NE(behavior, nullptr);
    Click(controller, behavior);
    controller.Render();
    auto* before = SettingsRoot(controller)->QuerySelector("[data-setting='require_rl_focus']");
    ASSERT_NE(before, nullptr);

    state->ui.lastKeyboardKeyPressed = 'Q';
    state->status->lastControllerButtonPressed.store(3);
    state->status->lastRawControllerButtonPressed.store(8);
    controller.Update(config, false);
    controller.Render();
    EXPECT_EQ(SettingsRoot(controller)->QuerySelector("[data-setting='require_rl_focus']"), before);

    state->ui.lastKeyboardKeyPressed = 'Z';
    state->status->lastControllerButtonPressed.store(12);
    state->status->lastRawControllerButtonPressed.store(20);
    controller.Update(config, false);
    controller.Render();
    EXPECT_EQ(SettingsRoot(controller)->QuerySelector("[data-setting='require_rl_focus']"), before);
}

TEST_F(RmlUiControllerStateTest, ClearingAnEditedShortcutEndsCaptureAndKeepsTheMenuReachable) {
    WarpDevice warp;
    ASSERT_TRUE(warp.Create(1280, 800));
    auto state = std::make_shared<UiState>();
    state->ui.showMenu = true;
    RmlUiController controller(state, nullptr);
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1280, 800, 1.0f));
    SetSettingsPage(controller, 3);
    controller.Update(Config::Read());
    controller.Render();
    auto* root = SettingsRoot(controller);
    const auto start = [&](BindCaptureTarget target) {
        auto* edit = root->QuerySelector("[data-action='capture-bind'][data-bind='" + std::to_string(static_cast<int>(target)) + "']");
        ASSERT_NE(edit, nullptr);
        Click(controller, edit);
        EXPECT_TRUE(state->status->inputCaptureActive.load());
    };
    const auto menu = Config::Read().key_menu;
    start(BindCaptureTarget::KeyOverlay);
    auto* clear = root->QuerySelector("[data-action='clear-bind']");
    ASSERT_NE(clear, nullptr);
    Click(controller, clear);
    EXPECT_FALSE(state->status->inputCaptureActive.load());
    state->ui.lastKeyboardKeyPressed = 'Q';
    controller.Update(Config::Read(), false);
    EXPECT_EQ(Config::Read().key_overlay, -1);
    start(BindCaptureTarget::KeyMenu);
    EXPECT_EQ(root->QuerySelector("[data-action='clear-bind']"), nullptr);
    auto* cancel = root->QuerySelector("[data-action='cancel-bind']");
    ASSERT_NE(cancel, nullptr);
    Click(controller, cancel);
    EXPECT_EQ(Config::Read().key_menu, menu);
    EXPECT_FALSE(state->status->inputCaptureActive.load());
}

TEST_F(RmlUiControllerStateTest, EscapeNeutralizesDataBindingBraces) {
    EXPECT_EQ(EscapeText("{{match_saves}}"), "&#123;&#123;match_saves&#125;&#125;");
    EXPECT_EQ(EscapeText("<b>&'\""), "&lt;b&gt;&amp;&#39;&quot;");
}

TEST_F(RmlUiControllerStateTest, EveryShortcutCanBeCapturedAndClearedAccordingToItsDefinition) {
    auto state = std::make_shared<UiState>();
    InputCaptureService capture;
    for (const auto& binding : ShortcutBindings::Keyboard) {
        SCOPED_TRACE(binding.label);
        const auto before = Config::Read();
        capture.BeginCapture(state, binding.target);
        state->ui.lastKeyboardKeyPressed = VK_F10;
        ASSERT_TRUE(capture.Update(state));
        const auto after = Config::Read();
        for (const auto& other : ShortcutBindings::Keyboard)
            EXPECT_EQ(after.*other.key, other.target == binding.target ? VK_F10 : before.*other.key);
        capture.ClearBind(binding.target);
        EXPECT_EQ(Config::Read().*binding.key, binding.canClear ? -1 : VK_F10);
        EXPECT_FALSE(state->status->inputCaptureActive.load());
    }
    for (const auto& binding : ShortcutBindings::Controller) {
        SCOPED_TRACE(binding.label);
        const auto before = Config::Read();
        capture.BeginCapture(state, binding.target);
        state->ui.controllerIsGameController = true;
        state->status->lastControllerButtonPressed.store(3);
        state->status->lastRawControllerButtonPressed.store(9);
        ASSERT_TRUE(capture.Update(state));
        auto after = Config::Read();
        EXPECT_EQ(after.*binding.button, 3);
        EXPECT_FALSE(after.*binding.raw);
        EXPECT_EQ(after.*binding.rawButton, before.*binding.rawButton);
        capture.BeginCapture(state, binding.target);
        state->ui.controllerIsGameController = false;
        state->status->lastRawControllerButtonPressed.store(7);
        ASSERT_TRUE(capture.Update(state));
        after = Config::Read();
        EXPECT_TRUE(after.*binding.raw);
        EXPECT_EQ(after.*binding.button, 3);
        EXPECT_EQ(after.*binding.rawButton, 7);
        capture.ClearBind(binding.target);
        after = Config::Read();
        EXPECT_EQ(after.*binding.button, -1);
        EXPECT_FALSE(after.*binding.raw);
        EXPECT_EQ(after.*binding.rawButton, -1);
        for (const auto& other : ShortcutBindings::Controller) {
            if (other.target == binding.target) continue;
            EXPECT_EQ(after.*other.button, before.*other.button);
            EXPECT_EQ(after.*other.raw, before.*other.raw);
            EXPECT_EQ(after.*other.rawButton, before.*other.rawButton);
        }
        EXPECT_FALSE(state->status->inputCaptureActive.load());
    }
}
