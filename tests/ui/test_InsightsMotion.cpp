#include "RmlUiControllerStateFixture.hpp"
#include "ui/rml/controller/TabInk.hpp"

TEST_F(RmlUiControllerStateTest, InsightsMotionRetargetsFromTheVisibleUnderline) {
    WarpDevice warp;
    if (!warp.Create(1600, 900)) GTEST_SKIP() << "WARP not available.";
    RmlUiController controller(std::make_shared<UiState>(), nullptr);
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1600, 900, 1.25f));
    auto* context = RmlContext(controller);
    context->ActivateTheme("motion", true);
    context->ActivateTheme("full-motion", true);
    ShowRecap(controller);
    controller.Render();
    auto* doc = InsightsDocument(controller);
    auto* ink = doc->QuerySelector(".view-tabs .active .tab-ink");
    ASSERT_NE(ink, nullptr);
    const auto layout = ink->GetAbsoluteOffset(Rml::BoxArea::Border);
    const auto size = ink->GetBox().GetSize(Rml::BoxArea::Border);
    ASSERT_GT(size.x, 0);

    // Freeze an in-flight underline between two unequal, wrapped tabs without a wall clock dependency.
    ink->SetProperty(Rml::PropertyId::Transform, Rml::Transform::MakeProperty({Rml::Transforms::Translate2D(72.f, 19.f),
                                                                               Rml::Transforms::Scale2D(1.4f, 1.f)}));
    context->Update();
    Rml::Vector2f offset, displayed;
    UiMotion::SampleBox(*ink, offset, displayed);
    EXPECT_NEAR(offset.x, layout.x + 72.f - 0.2f * size.x, 0.01f);
    EXPECT_NEAR(offset.y, layout.y + 19.f, 0.01f);
    EXPECT_NEAR(displayed.x, 1.4f * size.x, 0.01f);
    EXPECT_FLOAT_EQ(displayed.y, size.y);
}

TEST_F(RmlUiControllerStateTest, InsightsMotionRapidSwitchSettlesOnLastTabAndRespectsBothGates) {
    WarpDevice warp;
    if (!warp.Create(1280, 800)) GTEST_SKIP() << "WARP not available.";
    RmlUiController controller(std::make_shared<UiState>(), nullptr);
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1280, 800, 1.f));
    auto* context = RmlContext(controller);
    auto* doc = InsightsDocument(controller);
    ShowRecap(controller);
    auto* people = doc->QuerySelector(".view-tabs [data-tab='people']");
    auto* playstyle = doc->QuerySelector(".view-tabs [data-tab='playstyle']");
    auto* recap = doc->QuerySelector(".view-tabs [data-tab='recap']");
    ASSERT_NE(people, nullptr);
    ASSERT_NE(playstyle, nullptr);
    ASSERT_NE(recap, nullptr);
    for (const auto [motion, full] : {std::pair{true, true}, std::pair{true, false}, std::pair{false, true}}) {
        SCOPED_TRACE(::testing::Message() << "motion=" << motion << " full=" << full);
        context->ActivateTheme("motion", motion);
        context->ActivateTheme("full-motion", full);
        controller.Render();
        Click(controller, playstyle);
        controller.Render();
        Click(controller, recap);
        Click(controller, people);
        controller.Render();
        ASSERT_EQ(InsightsModel(controller).CurrentTab(), InsightsView::Tab::People);
        auto* filter = doc->QuerySelector("[data-action='people-filter']");
        ASSERT_NE(filter, nullptr);
        auto* body = filter->Closest(".view-body");
        ASSERT_NE(body, nullptr);
        EXPECT_TRUE(body->IsVisible(true));
        if (!motion || !full) {
            EXPECT_FALSE(body->GetComputedValues().transform());
            EXPECT_FLOAT_EQ(body->GetComputedValues().opacity(), 1.f);
        }
        ASSERT_TRUE(WaitForTestCondition([&] {
            controller.Render();
            return !controller.ShouldRender();
        }));
        EXPECT_FALSE(body->GetComputedValues().transform());
        EXPECT_FLOAT_EQ(body->GetComputedValues().opacity(), 1.f);
        auto* ink = people->QuerySelector(".tab-ink");
        ASSERT_NE(ink, nullptr);
        EXPECT_EQ(doc->QuerySelector(".view-tabs .active .tab-ink"), ink);
        EXPECT_EQ(ink->IsVisible(true), motion);
        if (motion) EXPECT_FLOAT_EQ(ink->GetComputedValues().opacity(), 1.f);
    }
}
