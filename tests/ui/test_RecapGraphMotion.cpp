#include "RmlUiControllerStateFixture.hpp"
#include "ui/rml/widgets/RmlMmrGraphLines.hpp"

TEST_F(RmlUiControllerStateTest, RecapGraphMotionRevealsTheSelectedGameImmediatelyOnInterruption) {
    WarpDevice warp;
    ASSERT_TRUE(warp.Create(1600, 900));
    auto state = std::make_shared<UiState>();
    RmlUiController controller(state, nullptr);
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1600, 900, 1.f));
    controller.Update(Config::Read(), false);
    ShowRecap(controller);
    auto* context = RmlContext(controller);
    context->ActivateTheme("motion", true);
    context->ActivateTheme("full-motion", false);
    auto& view = InsightsModel(controller);
    SessionRecap session;
    session.valid = true;
    session.account = kSelfId;
    session.id = 1;
    session.totals.wins = 2;
    view.SetRecap(session, false);
    auto rows = std::make_shared<RecapReview::Rows>(2);
    int rating = 1180;
    for (auto& row : *rows) {
        row.playlistId = 11;
        row.win = true;
        row.mmrBefore = rating;
        row.mmrAfter = rating += 10;
        row.mmrDelta = 10;
        row.mmrBeforeStatus = row.mmrAfterStatus = row.mmrDeltaStatus = HistoryRatingStatus::Observed;
    }
    auto& review = view.Review();
    ASSERT_TRUE(review.Refresh(rows, false, false, true, 600));
    context->Update();
    auto* doc = InsightsDocument(controller);
    auto* card = doc->GetElementById("recap-card");
    ASSERT_NE(card, nullptr);
    auto* mark = card->QuerySelector(".review-mark.current");
    auto* icon = card->QuerySelector(".review-rank-icon");
    ASSERT_NE(mark, nullptr);
    ASSERT_NE(icon, nullptr);
    const auto opacity = [](Rml::Element& element) { return element.GetLocalProperty(Rml::PropertyId::Opacity); };
    review.StartPlotMotion(*card);
    EXPECT_EQ(opacity(*mark), nullptr);
    EXPECT_EQ(opacity(*icon), nullptr);

    context->ActivateTheme("full-motion", true);
    context->Update();
    review.StartPlotMotion(*card);
    ASSERT_NE(opacity(*mark), nullptr);
    EXPECT_FLOAT_EQ(opacity(*mark)->Get<float>(), 0.f);
    ASSERT_NE(opacity(*icon), nullptr);
    EXPECT_FLOAT_EQ(opacity(*icon)->Get<float>(), 0.f);
    ASSERT_TRUE(review.Hover(0));
    context->Update();
    EXPECT_EQ(doc->GetElementById("recap-game-title")->GetInnerRML(), "Game 1");
    EXPECT_EQ(opacity(*mark), nullptr);
    EXPECT_EQ(opacity(*icon), nullptr);
    ASSERT_TRUE(review.Hover(-1));
    context->Update();
    EXPECT_EQ(opacity(*mark), nullptr);
    EXPECT_EQ(opacity(*icon), nullptr);

    review.StartPlotMotion(*card);
    ResetRecapPlotMotion(*card);
    EXPECT_EQ(opacity(*mark), nullptr);
    EXPECT_EQ(opacity(*icon), nullptr);
    review.StartPlotMotion(*card);
    context->ActivateTheme("motion", false);
    context->Update();
    EXPECT_EQ(opacity(*mark), nullptr);
    EXPECT_EQ(opacity(*icon), nullptr);
    review.ResetPlotMotion();
}
