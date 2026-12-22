#include "RmlUiControllerStateFixture.hpp"
#include "ui/rml/controller/UiMotion.hpp"

TEST_F(RmlUiControllerStateTest, MotionClipsNestedTransformedScrollAreasWithoutClippingSiblings) {
    WarpDevice warp;
    ASSERT_TRUE(warp.Create(360, 260));
    RmlUiController controller(std::make_shared<UiState>(), nullptr);
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 360, 260, 1.f));
    auto* doc = Document(controller);
    auto probe = doc->CreateElement("div");
    probe->SetProperty("position", "absolute");
    probe->SetProperty("width", "360px");
    probe->SetProperty("height", "260px");
    probe->SetProperty("background-color", "#000000");
    probe->SetInnerRML(
        "<div style='position:absolute; left:80px; top:90px; width:80px; height:64px; overflow:hidden; clip:always; transform:translateX(20px)'>"
        "<div style='display:block; position:relative; margin:20px 0 0 30px; width:60px; height:68px; overflow:hidden; transform:translateX(10px)'>"
        "<div style='display:block; width:200px; height:200px; background-color:#ff0000'/></div></div>"
        "<div style='position:absolute; left:230px; top:100px; width:20px; height:20px; background-color:#00ff00'/>");
    doc->AppendChild(std::move(probe));
    controller.Render();
    RmlCapture::Image image;
    std::string error;
    ASSERT_TRUE(RmlCapture::ReadBoundRenderTargetRegion(warp.context.Get(), 0, 0, 360, 260, 0.f, image, error)) << error;
    const auto red = [&](int x, int y) { return image.bgra[(y * image.width + x) * 4 + 2]; };
    EXPECT_EQ(red(145, 115), 255);
    EXPECT_EQ(red(175, 150), 255);
    EXPECT_EQ(red(185, 115), 0);
    EXPECT_EQ(red(145, 160), 0);
    EXPECT_EQ(red(204, 120), 0);
    EXPECT_EQ(image.bgra[(110 * image.width + 240) * 4 + 1], 255);
}

TEST_F(RmlUiControllerStateTest, SettingsMotionChangesModeWithoutLosingControlState) {
    WarpDevice warp;
    ASSERT_TRUE(warp.Create(1280, 900));
    auto state = std::make_shared<UiState>();
    RmlUiController controller(state, nullptr);
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1280, 900, 1.f));
    auto* context = RmlContext(controller);
    context->ActivateTheme("motion", true);
    context->ActivateTheme("full-motion", true);
    auto* root = SettingsRoot(controller);
    const auto settle = [&] {
        return WaitForTestCondition([&] {
            controller.Render();
            return !controller.ShouldRender();
        });
    };
    const auto frames = [&](const std::string& prefix) {
        if (!std::getenv("OMNISTATS_CAPTURE_DIR")) return;
        const auto start = std::chrono::steady_clock::now();
        for (int i = 0; i < 14 && controller.ShouldRender(); ++i) {
            const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start);
            CaptureKickoffView(warp, controller, (prefix + std::to_string(ms.count()) + ".png").c_str());
        }
    };
    controller.OpenSettings();
    controller.Update(Config::Read(), false);
    frames("settings-enter-");
    ASSERT_TRUE(settle());
    CaptureKickoffView(warp, controller, "settings-full.png");
    Click(controller, root->QuerySelector(".settings-nav [data-page='2']"));
    frames("appearance-enter-");
    ASSERT_TRUE(settle());
    CaptureKickoffView(warp, controller, "appearance-full.png");
    const auto panelColor = [&] { return root->QuerySelector(".settings-window")->GetProperty<Rml::Colourb>("background-color"); };
    const auto dark = panelColor();
    auto* light = root->QuerySelector("[data-theme-id='light']");
    ASSERT_NE(light, nullptr);
    Click(controller, light);
    controller.Render();
    const auto startColor = panelColor();
    frames("palette-change-");
    ASSERT_TRUE(settle());
    const auto endColor = panelColor();
    EXPECT_NE(dark, endColor);
    EXPECT_NE(startColor, endColor);
    CaptureKickoffView(warp, controller, "appearance-light.png");
    Click(controller, root->QuerySelector("[data-action='theme-revert']"));
    ASSERT_TRUE(settle());
    EXPECT_EQ(panelColor(), dark);
    const auto select = [&] { return dynamic_cast<Rml::ElementFormControlSelect*>(root->QuerySelector("select[data-setting='motion_level']")); };
    ASSERT_NE(select(), nullptr);
    select()->ShowSelectBox();
    controller.Render();
    ASSERT_TRUE(select()->IsSelectBoxVisible());
    CaptureKickoffView(warp, controller, "appearance-dropdown.png");
    select()->HideSelectBox();
    BOOL systemMotion = FALSE;
    SystemParametersInfoW(SPI_GETCLIENTAREAANIMATION, 0, &systemMotion, 0);
    for (int level : {1, 0, 2}) {
        select()->SetSelection(level);
        controller.Update(Config::Read(), true, Config::Revision());
        controller.Render();
        ASSERT_NE(select(), nullptr);
        EXPECT_EQ(select()->GetSelection(), level);
        EXPECT_EQ(Config::Read().motion_level, level);
        EXPECT_EQ(context->IsThemeActive("motion"), systemMotion && level > 0);
        EXPECT_EQ(UiMotion::Full(context), systemMotion && level == 2);
    }
    context->ActivateTheme("motion", true);
    context->ActivateTheme("full-motion", true);
    Click(controller, root->QuerySelector("[data-action='edit-color']"));
    ASSERT_TRUE(settle());
    auto* slider = root->GetElementById("theme-color-r");
    ASSERT_NE(slider, nullptr);
    ASSERT_TRUE(slider->Focus());
    const auto before = slider->GetAttribute("value", 0);
    const WPARAM direction = before < 128 ? VK_RIGHT : VK_LEFT;
    for (int step = 0; step < 6; ++step) {
        controller.ProcessWindowMessage(nullptr, WM_KEYDOWN, direction, 0);
        controller.ProcessWindowMessage(nullptr, WM_KEYUP, direction, 0);
    }
    controller.Render();
    EXPECT_NE(slider->GetAttribute("value", 0), before);
    auto bar = ControlMotion::CaptureSlider(context).bar;
    ASSERT_TRUE(bar);
    ASSERT_TRUE(settle());
    EXPECT_FALSE(bar->GetComputedValues().has_local_transform());
    Click(controller, root->QuerySelector("[data-action='close-color-editor']"));
    Click(controller, root->QuerySelector("[data-action='toggle-advanced-appearance']"));
    controller.Render();
    auto* advanced = root->GetElementById("advanced-appearance");
    ASSERT_NE(advanced, nullptr);
    EXPECT_TRUE(advanced->GetComputedValues().has_local_transform());
    Click(controller, root->QuerySelector("[data-action='toggle-advanced-appearance']"));
    controller.Render();
    EXPECT_EQ(root->QuerySelector("[data-setting='theme_name']"), nullptr);
    Click(controller, root->QuerySelector("[data-action='toggle-advanced-appearance']"));
    ASSERT_TRUE(settle());
    auto* copy = root->QuerySelector("[data-action='theme-copy']");
    ASSERT_NE(copy, nullptr);
    ControlMotion confirmation;
    confirmation.Confirm(copy);
    controller.Render();
    ASSERT_NE(copy->QuerySelector(".action-confirmed"), nullptr);
    context->ActivateTheme("motion", false);
    confirmation.Advance();
    controller.Render();
    EXPECT_EQ(copy->QuerySelector(".action-confirmed"), nullptr);
}

TEST_F(RmlUiControllerStateTest, FullMotionStacksOnlyRecentNotificationsOutsideMatches) {
    WarpDevice warp;
    ASSERT_TRUE(warp.Create(1280, 900));
    auto state = std::make_shared<UiState>();
    RmlUiController controller(state, nullptr);
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1280, 900, 1.f));
    auto* context = RmlContext(controller);
    context->ActivateTheme("motion", true);
    context->ActivateTheme("full-motion", true);
    auto* root = ToastRoot(controller);
    for (const auto* message : {"One", "Two", "Three", "Four", "Four"}) {
        Notify(controller, message);
        controller.Render();
    }
    ASSERT_EQ(root->GetNumChildren(), 3);
    EXPECT_EQ(root->GetInnerRML().find("One"), std::string::npos);
    EXPECT_EQ(root->QuerySelector(".toast-text")->GetInnerRML(), "Four");
    EXPECT_EQ(root->QuerySelector(".toast-count")->GetInnerRML(), "\xC3\x97"
                                                                  "2");
    ASSERT_TRUE(WaitForTestCondition([&] {
        controller.Render();
        return !controller.ShouldRender();
    }));
    EXPECT_GT(root->GetFirstChild()->GetAbsoluteTop(), root->GetLastChild()->GetAbsoluteTop());
    LiveMatchStoreTestAccess::Update(*state->liveMatch, [](MatchState& match) { match.inMatch = true; });
    controller.Update(Config::Read(), false);
    Notify(controller, "Match reminder");
    controller.Render();
    EXPECT_EQ(root->GetNumChildren(), 1);
    EXPECT_EQ(root->QuerySelector(".toast-text")->GetInnerRML(), "Match reminder");
}
