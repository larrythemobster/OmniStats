#include "RmlUiControllerStateFixture.hpp"
#include "ui/config/LayoutPresets.hpp"

namespace {
    class LayoutMotionTest : public RmlUiControllerStateTest {
      protected:
        void SetUp() override {
            RmlUiControllerStateTest::SetUp();
            if (!warp.Create(1600, 1000)) GTEST_SKIP() << "WARP not available.";
            Config::Update([](ConfigData& c) {
                c.ResetLayouts();
                c.onboarding_checklist_pending = false;
                c.second_monitor_mode = true;
                c.ui_scale = 1.f;
                LayoutPresets::Apply(c, "competitive", 1600, 1000);
            },
                           false);
            state->ui.showMenu = true;
            ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1600, 1000, 1.f));
            controller.Update(Config::Read());
            context = RmlContext(controller);
            context->ActivateTheme("motion", true);
            context->ActivateTheme("full-motion", true);
            controller.Render();
            root = SettingsRoot(controller);
            ASSERT_NE(root, nullptr);
        }

        void Point(Rml::Element& element, float fraction = 0.5f) {
            context->ProcessMouseMove(static_cast<int>(element.GetAbsoluteLeft() + element.GetOffsetWidth() * 0.5f),
                                      static_cast<int>(element.GetAbsoluteTop() + element.GetOffsetHeight() * fraction), 0);
        }

        WarpDevice warp;
        std::shared_ptr<UiState> state = std::make_shared<UiState>();
        RmlUiController controller{state, nullptr};
        Rml::Context* context = nullptr;
        Rml::Element* root = nullptr;
    };
}

TEST_F(LayoutMotionTest, ReorderMakesRoomWithoutMovingTheDropBoundary) {
    auto* source = root->QuerySelector(".desk [data-card='live-roster']");
    auto* target = root->QuerySelector(".desk [data-card='lobby-ranks']");
    ASSERT_TRUE(source && target);
    auto* face = target->QuerySelector(".layout-face");
    ASSERT_NE(face, nullptr);
    const auto center = target->GetAbsoluteOffset() + target->GetBox().GetSize() * 0.5f;
    Point(*source);
    context->ProcessMouseButtonDown(0, 0);
    Point(*target, 0.75f);
    ASSERT_TRUE(WaitForTestCondition([&] {
        controller.Render();
        auto point = center;
        return face->Project(point) && point.y > center.y + 1.f;
    }));
    EXPECT_NEAR(target->GetAbsoluteTop() + target->GetOffsetHeight() * 0.5f, center.y, 0.5f);
    context->ProcessMouseButtonUp(0, 0);
    controller.Render();
    source = root->QuerySelector(".desk [data-card='live-roster']");
    target = root->QuerySelector(".desk [data-card='lobby-ranks']");
    ASSERT_TRUE(source && target);
    EXPECT_GT(source->GetAbsoluteTop(), target->GetAbsoluteTop());
    Point(*source);
    context->ProcessMouseButtonDown(0, 0);
    Point(*target, 0.25f);
    context->ProcessMouseButtonUp(0, 0);
    controller.Render();
    source = root->QuerySelector(".desk [data-card='live-roster']");
    target = root->QuerySelector(".desk [data-card='lobby-ranks']");
    ASSERT_TRUE(source && target);
    EXPECT_LT(source->GetAbsoluteTop(), target->GetAbsoluteTop());
}

TEST_F(LayoutMotionTest, HideReleasesInputBeforeTheFaceShrinksAndRestoreSurvivesRefresh) {
    const auto roster = [&] { return root->QuerySelector(".desk [data-card='live-roster']"); };
    ASSERT_NE(roster(), nullptr);
    Click(controller, roster());
    auto* hide = root->QuerySelector("[data-action='preview-hide']");
    ASSERT_NE(hide, nullptr);
    Click(controller, hide);
    EXPECT_EQ(roster(), nullptr);
    ASSERT_NE(root->QuerySelector(".layout-departures .layout-face"), nullptr);
    EXPECT_EQ(root->QuerySelector(".layout-departures [data-action]"), nullptr);
    ASSERT_TRUE(WaitForTestCondition([&] {
        controller.Render();
        return !root->QuerySelector(".layout-departures");
    }));
    auto* hidden = root->QuerySelector("[data-action='preview-hidden']");
    ASSERT_NE(hidden, nullptr);
    Click(controller, hidden);
    auto* restore = root->QuerySelector("[data-action='preview-restore'][data-card='live-roster']");
    ASSERT_NE(restore, nullptr);
    Click(controller, restore);
    ASSERT_NE(roster(), nullptr);
    auto* face = roster()->QuerySelector(".layout-face");
    ASSERT_NE(face, nullptr);
    EXPECT_NE(face->GetLocalProperty(Rml::PropertyId::Transform), nullptr);
    ASSERT_TRUE(WaitForTestCondition([&] {
        controller.Render();
        return !face->GetLocalProperty(Rml::PropertyId::Transform);
    }));
    RefreshSettings(controller);
    controller.Render();
    ASSERT_NE(roster(), nullptr);
    EXPECT_EQ(roster()->GetFirstChild()->GetLocalProperty(Rml::PropertyId::Transform), nullptr);
}

TEST_F(LayoutMotionTest, ReducedAndSubtleModesSkipDepartureFaces) {
    for (const bool subtle : {true, false}) {
        context->ActivateTheme("motion", subtle);
        context->ActivateTheme("full-motion", !subtle);
        controller.Render();
        auto* item = root->QuerySelector(subtle ? ".desk [data-card='live-roster']" : ".desk [data-card='lobby-ranks']");
        ASSERT_NE(item, nullptr);
        Click(controller, item);
        auto* hide = root->QuerySelector("[data-action='preview-hide']");
        ASSERT_NE(hide, nullptr);
        Click(controller, hide);
        EXPECT_EQ(root->QuerySelector(".layout-departures"), nullptr);
    }
}
