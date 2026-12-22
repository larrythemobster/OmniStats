#include "RmlUiControllerStateFixture.hpp"

namespace {
    void EnableFullMotion(Rml::Context& context) {
        context.ActivateTheme("motion", true);
        context.ActivateTheme("full-motion", true);
    }
}

TEST_F(RmlUiControllerStateTest, MatchSummaryArrivesOncePerMatch) {
    WarpDevice warp;
    if (!warp.Create(1280, 900)) GTEST_SKIP() << "WARP not available.";
    auto config = Config::Read();
    config.ResetLayouts();
    config.second_monitor_mode = false;
    config.show_match_summary = true;
    config.match_summary_seconds = 20;
    auto state = std::make_shared<UiState>();
    RmlUiController controller(state, nullptr);
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1280, 900, 1.f));
    EnableFullMotion(*RmlContext(controller));
    controller.Update(config);
    controller.Render();
    const auto summary = [&] { return OverlayRoot(controller)->QuerySelector(".match-summary[data-card='match-summary']"); };
    const auto finishMatch = [&] {
        LiveMatchStoreTestAccess::Update(*state->liveMatch, [](MatchState& match) {
            ++match.summarySequence;
            match.summaryMatchGeneration = match.activeMatchGeneration;
            match.matchSummaryStartMs = RmlUiDetail::SteadyNowMs();
        });
        controller.Update(config, false);
        controller.Render();
    };
    auto* card = OverlayRoot(controller)->QuerySelector(".overlay-card");
    ASSERT_NE(card, nullptr);
    finishMatch();
    ASSERT_NE(summary(), nullptr);
    EXPECT_EQ(OverlayRoot(controller)->QuerySelector(".overlay-card"), card) << "showing the summary must not rebuild the overlay";
    EXPECT_LT(summary()->GetComputedValues().opacity(), 1.f);
    ASSERT_TRUE(Settle(controller));
    EXPECT_FLOAT_EQ(summary()->GetComputedValues().opacity(), 1.f);
    EXPECT_FLOAT_EQ(summary()->QuerySelector(".summary-result")->GetComputedValues().opacity(), 1.f);
    config.show_running_indicator = !config.show_running_indicator;
    controller.Update(config);
    controller.Render();
    ASSERT_NE(summary(), nullptr);
    EXPECT_FLOAT_EQ(summary()->GetComputedValues().opacity(), 1.f) << "a rebuild must not replay the entrance";

    finishMatch();
    ASSERT_TRUE(Settle(controller));
    LiveMatchStoreTestAccess::Update(*state->liveMatch, [](MatchState& match) { match.matchSummaryStartMs -= 60000; });
    controller.Update(config, false);
    controller.Render();
    ASSERT_NE(summary(), nullptr);
    EXPECT_GT(summary()->GetComputedValues().opacity(), 0.5f) << "an expired summary fades out";
    ASSERT_TRUE(Settle(controller));
    EXPECT_EQ(summary(), nullptr);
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
