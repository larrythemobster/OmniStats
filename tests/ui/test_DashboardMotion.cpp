#include "RmlUiControllerStateFixture.hpp"
#include "ui/config/LayoutPresets.hpp"
#include <tuple>

namespace {
    void CompetitiveDashboard() {
        Config::Update([](ConfigData& c) {
            c.ResetLayouts();
            c.onboarding_checklist_pending = false;
            c.ui_scale = 1.f;
            c.second_monitor_mode = true;
            EXPECT_TRUE(LayoutPresets::Apply(c, "competitive", 1280, 900));
        },
                       true);
    }

    bool Settled(RmlUiController& controller) {
        return WaitForTestCondition([&] {
            controller.Render();
            return !controller.ShouldRender();
        });
    }
}

TEST_F(RmlUiControllerStateTest, DashboardMotionStartsOnceAndReordersOnlyOnDrop) {
    WarpDevice warp;
    if (!warp.Create(1280, 900)) GTEST_SKIP() << "WARP not available.";
    CompetitiveDashboard();
    auto state = std::make_shared<UiState>();
    RmlUiController controller(state, nullptr);
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1280, 900, 1.f));
    controller.Update(Config::Read());
    auto* context = RmlContext(controller);
    context->ActivateTheme("motion", true);
    context->ActivateTheme("full-motion", true);
    controller.Render();
    auto* root = DashboardRoot(controller);
    auto* roster = root->QuerySelector(".dashboard-widget[data-widget='live-roster']");
    auto* lobby = root->QuerySelector(".dashboard-widget[data-widget='lobby-ranks']");
    ASSERT_TRUE(roster && lobby);
    EXPECT_LT(lobby->GetComputedValues().opacity(), 1.f);
    ASSERT_TRUE(Settled(controller));
    LiveMatchStoreTestAccess::Update(*state->liveMatch, [](MatchState& match) { match.timeSeconds = 12.f; });
    controller.Update(Config::Read(), false);
    controller.Render();
    ASSERT_EQ(root->QuerySelector(".dashboard-widget[data-widget='lobby-ranks']"), lobby);
    EXPECT_FLOAT_EQ(lobby->GetComputedValues().opacity(), 1.f);

    auto* title = roster->QuerySelector(".dashboard-widget-title");
    ASSERT_NE(title, nullptr);
    const int x = static_cast<int>(title->GetAbsoluteLeft() + 20.f);
    context->ProcessMouseMove(x, static_cast<int>(title->GetAbsoluteTop() + 8.f), 0);
    context->ProcessMouseButtonDown(0, 0);
    context->ProcessMouseMove(x, static_cast<int>(lobby->GetAbsoluteTop() + lobby->GetOffsetHeight() * 0.75f), 0);
    controller.Render();
    EXPECT_LT(roster->GetAbsoluteTop(), lobby->GetAbsoluteTop());
    EXPECT_EQ(lobby->GetLocalProperty(Rml::PropertyId::Transform), nullptr);
    context->ProcessMouseButtonUp(0, 0);
    controller.Render();
    ASSERT_EQ(root->QuerySelector(".dashboard-widget[data-widget='lobby-ranks']"), lobby);
    ASSERT_EQ(root->QuerySelector(".dashboard-widget[data-widget='live-roster']"), roster);
    EXPECT_LT(lobby->GetAbsoluteTop(), roster->GetAbsoluteTop());
    EXPECT_NE(lobby->GetLocalProperty(Rml::PropertyId::Transform), nullptr);
    ASSERT_TRUE(Settled(controller));
    EXPECT_EQ(lobby->GetLocalProperty(Rml::PropertyId::Transform), nullptr);
}

TEST_F(RmlUiControllerStateTest, DashboardMotionCollapseSurvivesSaveAndAlwaysAllowsExpansion) {
    WarpDevice warp;
    if (!warp.Create(1280, 900)) GTEST_SKIP() << "WARP not available.";
    CompetitiveDashboard();
    auto state = std::make_shared<UiState>();
    RmlUiController controller(state, nullptr);
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1280, 900, 1.f));
    controller.Update(Config::Read());
    auto* context = RmlContext(controller);
    context->ActivateTheme("motion", true);
    context->ActivateTheme("full-motion", true);
    controller.Render();
    auto* root = DashboardRoot(controller);
    const auto edit = [&] {
        auto* button = root->QuerySelector("[data-action='dashboard-edit']");
        ASSERT_NE(button, nullptr);
        button->Click();
        controller.Render();
    };
    const auto fold = [&] {
        auto* button = root->QuerySelector("[data-action='dashboard-collapse'][data-widget='live-roster']");
        ASSERT_NE(button, nullptr);
        button->Click();
        controller.Render();
    };
    const auto lobby = [&] { return root->QuerySelector(".dashboard-widget[data-widget='lobby-ranks']"); };
    ASSERT_NO_FATAL_FAILURE(edit());
    ASSERT_NE(lobby(), nullptr);
    const float top = lobby()->GetAbsoluteTop();
    ASSERT_NO_FATAL_FAILURE(fold());
    EXPECT_EQ(root->QuerySelector("[data-live-widget='live-roster']"), nullptr);
    ASSERT_NE(lobby(), nullptr);
    EXPECT_LT(lobby()->GetAbsoluteTop(), top);
    EXPECT_NE(lobby()->GetLocalProperty(Rml::PropertyId::Transform), nullptr);
    ASSERT_NO_FATAL_FAILURE(fold());
    ASSERT_NE(lobby(), nullptr);
    EXPECT_NEAR(lobby()->GetAbsoluteTop(), top, 1.f);
    EXPECT_NE(root->QuerySelector("[data-live-widget='live-roster']"), nullptr);
    ASSERT_NO_FATAL_FAILURE(edit());
    EXPECT_EQ(root->QuerySelector(".dashboard-saved"), nullptr);

    ASSERT_NO_FATAL_FAILURE(edit());
    ASSERT_NO_FATAL_FAILURE(fold());
    ASSERT_NO_FATAL_FAILURE(edit());
    auto* saved = root->QuerySelector(".dashboard-saved");
    ASSERT_NE(saved, nullptr);
    EXPECT_GT(saved->GetComputedValues().opacity(), 0.f);
    ASSERT_TRUE(Settled(controller));
    EXPECT_FLOAT_EQ(saved->GetComputedValues().opacity(), 0.f);
    EXPECT_FLOAT_EQ(saved->GetParentNode()->GetFirstChild()->GetComputedValues().opacity(), 1.f);
    auto* title = root->QuerySelector("[data-action='dashboard-drag'][data-widget='live-roster']");
    ASSERT_NE(title, nullptr);
    title->Click();
    EXPECT_EQ(root->QuerySelector("[data-live-widget='live-roster']"), nullptr);
    ASSERT_NO_FATAL_FAILURE(fold());
    EXPECT_NE(root->QuerySelector("[data-live-widget='live-roster']"), nullptr);
}

TEST_F(RmlUiControllerStateTest, DashboardMotionSkipsMatchesAndBothReducedModes) {
    WarpDevice warp;
    if (!warp.Create(1280, 900)) GTEST_SKIP() << "WARP not available.";
    for (const auto& [playing, motion, full] : {std::tuple{true, true, true}, std::tuple{false, true, false}, std::tuple{false, false, true}}) {
        CompetitiveDashboard();
        auto state = std::make_shared<UiState>();
        LiveMatchStoreTestAccess::Update(*state->liveMatch, [inMatch = playing](MatchState& match) { match.inMatch = inMatch; });
        RmlUiController controller(state, nullptr);
        ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1280, 900, 1.f));
        controller.Update(Config::Read());
        auto* context = RmlContext(controller);
        context->ActivateTheme("motion", motion);
        context->ActivateTheme("full-motion", full);
        controller.Render();
        auto* root = DashboardRoot(controller);
        const auto lobby = [&] { return root->QuerySelector(".dashboard-widget[data-widget='lobby-ranks']"); };
        ASSERT_NE(lobby(), nullptr);
        EXPECT_FLOAT_EQ(lobby()->GetComputedValues().opacity(), 1.f);
        state->ui.dashboardLayoutEditMode = true;
        controller.Update(Config::Read(), false);
        controller.Render();
        auto* button = root->QuerySelector("[data-action='dashboard-collapse'][data-widget='live-roster']");
        ASSERT_NE(button, nullptr);
        button->Click();
        controller.Render();
        EXPECT_EQ(root->QuerySelector("[data-live-widget='live-roster']"), nullptr);
        ASSERT_NE(lobby(), nullptr);
        EXPECT_EQ(lobby()->GetLocalProperty(Rml::PropertyId::Transform), nullptr);
    }
}
