#include "RmlUiControllerStateFixture.hpp"

namespace {
    void EnableFullMotion(Rml::Context& context) {
        context.ActivateTheme("motion", true);
        context.ActivateTheme("full-motion", true);
    }
}

TEST_F(RmlUiControllerStateTest, ExpiredToastFadesBeforeTheOthersCloseTheGap) {
    WarpDevice warp;
    if (!warp.Create(1280, 900)) GTEST_SKIP() << "WARP not available.";
    auto state = std::make_shared<UiState>();
    RmlUiController controller(state, nullptr);
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1280, 900, 1.f));
    auto* context = RmlContext(controller);
    EnableFullMotion(*context);
    auto* root = Document(controller)->GetElementById("toast-root");
    Notify(controller, "Older");
    SeedExpiredToast(controller, "Expired");
    controller.Render();
    ASSERT_EQ(root->GetNumChildren(), 2);
    auto* older = root->GetLastChild();
    const float top = older->GetAbsoluteTop();
    RebuildVisibleUi(controller);
    controller.Render();
    EXPECT_EQ(root->GetNumChildren(), 2);
    EXPECT_FLOAT_EQ(older->GetAbsoluteTop(), top);
    ASSERT_TRUE(WaitForTestCondition([&] {
        controller.Render();
        return root->GetNumChildren() == 1;
    }));
    EXPECT_GT(older->GetAbsoluteTop(), top);
    EXPECT_TRUE(older->GetComputedValues().has_local_transform());
    ASSERT_TRUE(Settle(controller));

    context->ActivateTheme("motion", false);
    SeedExpiredToast(controller, "No motion");
    RebuildVisibleUi(controller);
    EXPECT_EQ(root->GetInnerRML().find("No motion"), std::string::npos);
}
