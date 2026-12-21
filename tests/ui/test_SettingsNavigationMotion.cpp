#include "RmlUiControllerStateFixture.hpp"
#include <RmlUi/Core/Transform.h>

namespace {
    Rml::Vector2f MotionOffset(Rml::Element& element) {
        if (const auto transform = element.GetProperty<Rml::TransformPtr>("transform")) {
            for (const auto& primitive : transform->GetPrimitives()) {
                if (primitive.type == Rml::TransformPrimitive::TRANSLATE2D)
                    return {primitive.translate_2d.values[0].number, primitive.translate_2d.values[1].number};
            }
        }
        return {0.f, 0.f};
    }
}

TEST_F(RmlUiControllerStateTest, SettingsNavigationMotionRetargetsInkAndOnlyExposesTheCurrentPage) {
    WarpDevice warp;
    ASSERT_TRUE(warp.Create(1280, 900));
    auto state = std::make_shared<UiState>();
    state->ui.showMenu = true;
    RmlUiController controller(state, nullptr);
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1280, 900, 1.f));
    controller.Update(Config::Read(), true);
    auto* context = RmlContext(controller);
    context->ActivateTheme("motion", true);
    context->ActivateTheme("full-motion", true);
    RefreshSettings(controller);
    auto* root = SettingsRoot(controller);
    auto* stage = root->QuerySelector(".settings-stage");
    ASSERT_NE(stage, nullptr);
    const auto inkCenter = [&] {
        auto* ink = root->QuerySelector(".settings-rail-ink");
        return ink->GetAbsoluteTop() + ink->GetOffsetHeight() * 0.5f + MotionOffset(*ink).y;
    };
    auto* initial = root->QuerySelector(".settings-rail-ink");
    ASSERT_NE(initial, nullptr);
    ASSERT_GT(initial->GetOffsetHeight(), 0.f);
    const auto start = inkCenter();
    const float footerTop = root->QuerySelector(".settings-footer")->GetAbsoluteTop();
    auto* more = root->QuerySelector("[data-action='settings-more']");
    ASSERT_NE(more, nullptr);
    Click(controller, more);
    ASSERT_NE(root->QuerySelector(".settings-more .settings-rail-ink"), nullptr);
    EXPECT_NEAR(inkCenter(), start, 1.f);
    EXPECT_GT(MotionOffset(*stage->GetFirstChild()).x, 0.f);
    EXPECT_EQ(root->QuerySelector("[data-setting='display_mode']"), nullptr);
    controller.Render();
    const auto midFlight = inkCenter();
    auto* cards = root->QuerySelector(".settings-nav [data-page='6']");
    ASSERT_NE(cards, nullptr);
    Click(controller, cards);
    ASSERT_NE(root->QuerySelector(".settings-nav [data-page='6'] .settings-rail-ink"), nullptr);
    EXPECT_NEAR(inkCenter(), midFlight, 1.f);
    EXPECT_LT(MotionOffset(*stage->GetFirstChild()).x, 0.f);
    EXPECT_EQ(root->QuerySelector("[data-setting='enable_auto_updates']"), nullptr);
    EXPECT_NE(root->QuerySelector("[data-action='toggle-card-details']"), nullptr);
    EXPECT_EQ(stage->GetNumChildren(true), 1);
    EXPECT_FLOAT_EQ(root->QuerySelector(".settings-footer")->GetAbsoluteTop(), footerTop);
    controller.Render();
    EXPECT_FLOAT_EQ(stage->GetFirstChild()->GetComputedValues().opacity(), 1.f);
    ASSERT_TRUE(WaitForTestCondition([&] {
        controller.Render();
        return !controller.ShouldRender();
    }));
    RefreshSettings(controller);
    EXPECT_FLOAT_EQ(MotionOffset(*stage->GetFirstChild()).x, 0.f);
    EXPECT_NEAR(inkCenter(), cards->GetAbsoluteTop() + cards->GetOffsetHeight() * 0.5f, 1.f);
    EXPECT_FALSE(controller.ShouldRender());

    auto* search = root->QuerySelector(".settings-search");
    ASSERT_NE(search, nullptr);
    ASSERT_TRUE(search->Focus());
    for (const char ch : std::string_view("motion"))
        controller.ProcessWindowMessage(nullptr, WM_CHAR, ch, 0);
    RefreshSettings(controller);
    ASSERT_NE(root->QuerySelector(".search-result[data-page='2']"), nullptr);
    EXPECT_EQ(root->QuerySelector(".settings-rail-ink"), nullptr);
    ASSERT_TRUE(controller.ProcessWindowMessage(nullptr, WM_KEYDOWN, VK_RETURN, 0));
    EXPECT_NE(root->QuerySelector(".settings-page[data-page='2']"), nullptr);
    EXPECT_EQ(root->QuerySelector(".search-result"), nullptr);
    EXPECT_EQ(root->QuerySelector("[data-action='toggle-card-details']"), nullptr);
}

TEST_F(RmlUiControllerStateTest, SettingsNavigationMotionRequiresBothThemes) {
    WarpDevice warp;
    ASSERT_TRUE(warp.Create(1280, 900));
    auto state = std::make_shared<UiState>();
    state->ui.showMenu = true;
    RmlUiController controller(state, nullptr);
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1280, 900, 1.f));
    controller.Update(Config::Read(), true);
    auto* context = RmlContext(controller);
    auto* root = SettingsRoot(controller);
    for (bool subtle : {true, false}) {
        context->ActivateTheme("motion", subtle);
        context->ActivateTheme("full-motion", !subtle);
        RefreshSettings(controller);
        auto* option = root->QuerySelector(subtle ? ".settings-nav [data-page='6']" : ".settings-nav [data-page='0']");
        ASSERT_NE(option, nullptr);
        Click(controller, option);
        auto* page = root->QuerySelector(".settings-page");
        ASSERT_NE(page, nullptr);
        EXPECT_EQ(page->GetAttribute<int>("data-page", -1), subtle ? 6 : 0);
        EXPECT_EQ(page->GetParentNode()->GetNumChildren(true), 1);
        EXPECT_FLOAT_EQ(MotionOffset(*page).x, 0.f);
        EXPECT_EQ(root->QuerySelector(".settings-rail-ink"), nullptr);
    }
}
