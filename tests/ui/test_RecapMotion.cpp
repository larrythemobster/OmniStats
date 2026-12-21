#include "RmlUiControllerStateFixture.hpp"
#include "ui/rml/controller/UiMotion.hpp"

namespace {
    TEST(RecapMotionTest, ComparesLikeUnitsAndOmitsUnconfirmedPairs) {
        SessionRecap live{.valid = true, .account = "Steam|A"};
        live.totals.wins = 6;
        live.totals.losses = 2;
        live.totals.mmrChangeByPlaylist["2v2"] = -12;
        live.ordinaryUnknownFields.insert("saves");
        SessionRecap previous{.valid = true, .endedAtUnix = 1000, .id = 4, .account = live.account};
        previous.totals.wins = 2;
        previous.totals.losses = 2;
        previous.totals.mmrChangeByPlaylist["2v2"] = 6;
        previous.totals.saves = 5;
        InsightsView view;
        view.SetLiveAndEndedSession(live, {}, false);
        view.SetSessions({previous});
        const auto& rows = view.CompareRows();
        ASSERT_EQ(rows.size(), 6u);
        EXPECT_EQ(rows[0].current_width, "100.00%");
        EXPECT_EQ(rows[0].previous_width, "50.00%");
        EXPECT_EQ(rows[2].current_width, "75.00%");
        EXPECT_EQ(rows[2].previous_width, "50.00%");
        EXPECT_TRUE(rows[3].diverging);
        EXPECT_TRUE(rows[3].current_negative);
        EXPECT_FALSE(rows[3].previous_negative);
        EXPECT_EQ(rows[3].current_width, "50.00%");
        EXPECT_EQ(rows[3].previous_width, "25.00%");
        EXPECT_TRUE(rows[5].current_width.empty());
        EXPECT_TRUE(rows[5].previous_width.empty());

        live.totals.SetRating({.ranked = {SessionRating::Status::Partial, 7, 1, 8}});
        view.SetLiveAndEndedSession(live, {}, false);
        ASSERT_GT(rows.size(), 3u);
        EXPECT_TRUE(rows[3].current_width.empty());
        EXPECT_TRUE(rows[3].previous_width.empty());
    }

    TEST_F(RmlUiControllerStateTest, RecapMotionKeepsFinalTotalsForExportAndStopsOnReducedMotion) {
        WarpDevice warp;
        if (!warp.Create(1280, 800)) GTEST_SKIP() << "WARP not available.";
        auto state = std::make_shared<UiState>();
        LiveMatchStoreTestAccess::Update(*state->liveMatch, [](MatchState& match) {
            match.sessionTotals.wins = 6;
            match.sessionTotals.losses = 4;
            match.sessionTotals.mmrChangeByPlaylist["2v2"] = -24;
        });
        RmlUiController controller(state, nullptr);
        ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1280, 800, 1.f));
        controller.Update(Config::Read(), false);
        auto* context = RmlContext(controller);
        context->ActivateTheme("motion", true);
        context->ActivateTheme("full-motion", true);
        ShowRecap(controller);
        controller.Render();
        auto* doc = InsightsDocument(controller);
        ASSERT_NE(doc, nullptr);
        auto* mmr = doc->QuerySelector(".review-change .recap-roll");
        auto* final = doc->QuerySelector(".recap-mmr-value");
        auto* rate = doc->QuerySelector(".review-rate .recap-roll");
        auto* wins = doc->QuerySelector(".recap-roll .win");
        auto* losses = doc->QuerySelector(".recap-roll .loss");
        ASSERT_TRUE(mmr && final && rate && wins && losses);
        ASSERT_TRUE(mmr->IsVisible(true));
        auto& model = InsightsModel(controller);
        model.SetRecapProgress(0.5);
        context->Update();
        EXPECT_EQ(wins->GetInnerRML(), "3W");
        EXPECT_EQ(losses->GetInnerRML(), "2L");
        EXPECT_EQ(rate->GetInnerRML(), "30%");
        EXPECT_EQ(mmr->GetInnerRML(), "-12");
        EXPECT_EQ(model.RecapMmr(), "-24");
        EXPECT_FLOAT_EQ(final->GetComputedValues().opacity(), 0.f);
        UiMotion::Finish(*doc);
        doc->SetClass("recap-export", true);
        doc->UpdateDocument();
        EXPECT_FALSE(mmr->IsVisible(true));
        EXPECT_FLOAT_EQ(final->GetComputedValues().opacity(), 1.f);
        EXPECT_TRUE(final->GetInnerRML().starts_with("-24<"));
        doc->SetClass("recap-export", false);

        SessionRecap missing{.valid = true};
        missing.totals.wins = 1;
        model.SetRecap(missing, true);
        model.SetRecapProgress(0.5);
        context->Update();
        EXPECT_EQ(mmr->GetInnerRML(), "--");
        context->ActivateTheme("motion", false);
        controller.Render();
        EXPECT_FALSE(mmr->IsVisible(true));
        EXPECT_FLOAT_EQ(final->GetComputedValues().opacity(), 1.f);
        context->ActivateTheme("motion", true);
        controller.Render();
        EXPECT_FALSE(mmr->IsVisible(true));
        context->ActivateTheme("full-motion", false);
        ShowRecap(controller);
        controller.Render();
        EXPECT_FALSE(mmr->IsVisible(true));
        EXPECT_FLOAT_EQ(final->GetComputedValues().opacity(), 1.f);
    }
}
