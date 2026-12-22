#include "RmlUiControllerStateFixture.hpp"
#include "core/game/RankProgress.hpp"
#include "core/game/RankTiers.hpp"

namespace {
    ConfigData RankConfig() {
        auto config = Config::Read();
        config.second_monitor_mode = true;
        config.dashboard_layout = DashboardLayout::DefaultLayout();
        config.show_rank_progress = true;
        config.rank_progress_mmr_category = "2v2";
        config.rank_progress_follow_current_playlist = false;
        return config;
    }

    void SetRating(UiState& state, int mmr, const std::string& tier) {
        LiveMatchStoreTestAccess::Update(*state.liveMatch, [&](MatchState& match) {
            match.myPrimaryId = kSelfId;
            PlayerData player;
            player.primaryId = kSelfId;
            player.name = "Me";
            player.fetched = true;
            player.mmr = mmr;
            player.rankTier = tier;
            player.playlists = {{"2v2", mmr}, {"3v3", 700}};
            player.playlistTiers = {{"2v2", tier}};
            match.roster[kSelfId] = std::move(player);
        });
    }

    void EnableFullMotion(Rml::Context& context) {
        context.ActivateTheme("motion", true);
        context.ActivateTheme("full-motion", true);
    }

    std::string RankName(Rml::Element& bar) {
        return bar.QuerySelector(".rank-progress-tier")->GetInnerRML();
    }

    float PaintedLeft(Rml::Element& element) {
        Rml::Vector2f origin{0.f, 0.f};
        element.Project(origin);
        return element.GetAbsoluteLeft() - origin.x;
    }
}

TEST_F(RmlUiControllerStateTest, RankBarTravelsOnlyWhenTheSameRatingMoves) {
    WarpDevice warp;
    if (!warp.Create(1200, 900)) GTEST_SKIP() << "WARP not available.";
    auto config = RankConfig();
    const auto lowerRank = RankProgress::Compute(RankTiers::RankThresholdsForPlaylist("2v2"), 1114, "Champion I Div II");
    ASSERT_TRUE(lowerRank.floor && lowerRank.next);
    const int low = lowerRank.floor->mmr + 2, high = lowerRank.next->mmr - 2;
    ASSERT_LT(low, high);
    auto state = std::make_shared<UiState>();
    SetRating(*state, low, "Champion I Div II");
    RmlUiController controller(state, nullptr);
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1200, 900, 1.f));
    EnableFullMotion(*RmlContext(controller));
    controller.Update(config);
    ASSERT_TRUE(Settle(controller));
    auto* bar = DashboardRoot(controller)->QuerySelector(".rank-progress");
    ASSERT_NE(bar, nullptr);
    auto* marker = bar->QuerySelector(".rank-progress-marker");
    ASSERT_NE(marker, nullptr);
    const auto frame = [&] {
        controller.Update(config, false);
        controller.Render();
    };
    const float lowAt = PaintedLeft(*marker);
    const auto besideTrack = [&] {
        auto* track = bar->QuerySelector(".rank-progress-track");
        RmlCapture::Image image;
        std::string error;
        EXPECT_TRUE(RmlCapture::ReadBoundRenderTargetRegion(warp.context.Get(), static_cast<int>(track->GetAbsoluteLeft()) - 5,
                                                            static_cast<int>(track->GetAbsoluteTop()) + 2, 3, 2, 0.f, image, error))
            << error;
        return image.bgra;
    };
    const auto background = besideTrack();

    SetRating(*state, high, "Champion I Div II");
    frame();
    EXPECT_EQ(besideTrack(), background) << "the travelling fill must stay inside the track";
    EXPECT_NEAR(PaintedLeft(*marker), lowAt, 4.f) << "a gain starts from the old position";
    ASSERT_TRUE(Settle(controller));
    const float highAt = PaintedLeft(*marker);
    EXPECT_GT(highAt, lowAt);
    EXPECT_FALSE(marker->GetComputedValues().has_local_transform());

    SetRating(*state, low, "Champion I Div II");
    frame();
    EXPECT_NEAR(PaintedLeft(*marker), highAt, 4.f) << "a loss starts from the old position";
    ASSERT_TRUE(Settle(controller));
    EXPECT_NEAR(PaintedLeft(*marker), lowAt, 0.5f);

    // The roster empties between matches, and the new rating arrives with the next one.
    LiveMatchStoreTestAccess::Update(*state->liveMatch, [](MatchState& match) { match.roster.clear(); });
    frame();
    EXPECT_FALSE(bar->IsVisible(true));
    SetRating(*state, high, "Champion I Div II");
    frame();
    EXPECT_NEAR(PaintedLeft(*marker), lowAt, 4.f);

    // Switching playlist mid-travel lands on the new rating at once.
    config.rank_progress_mmr_category = "3v3";
    controller.Update(config);
    controller.Render();
    bar = DashboardRoot(controller)->QuerySelector(".rank-progress");
    marker = bar->QuerySelector(".rank-progress-marker");
    const float standardAt = PaintedLeft(*marker);
    ASSERT_TRUE(Settle(controller));
    EXPECT_NEAR(PaintedLeft(*marker), standardAt, 0.5f);
}

TEST_F(RmlUiControllerStateTest, RankBarReachesTheEdgeBeforeTheRankChanges) {
    WarpDevice warp;
    if (!warp.Create(1200, 900)) GTEST_SKIP() << "WARP not available.";
    const auto config = RankConfig();
    const auto lowerRank = RankProgress::Compute(RankTiers::RankThresholdsForPlaylist("2v2"), 1114, "Champion I Div II");
    ASSERT_TRUE(lowerRank.next);
    const std::string upperTier = lowerRank.next->label;
    const int upper = lowerRank.next->mmr + 3;
    auto state = std::make_shared<UiState>();
    SetRating(*state, 1114, "Champion I Div II");
    RmlUiController controller(state, nullptr);
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1200, 900, 1.f));
    auto* context = RmlContext(controller);
    EnableFullMotion(*context);
    controller.Update(config);
    ASSERT_TRUE(Settle(controller));
    auto* bar = DashboardRoot(controller)->QuerySelector(".rank-progress");
    ASSERT_NE(bar, nullptr);
    auto* marker = bar->QuerySelector(".rank-progress-marker");
    const auto lowerName = RankName(*bar);
    const float start = PaintedLeft(*marker);
    const auto frame = [&] {
        controller.Update(config, false);
        controller.Render();
    };

    for (const bool promotion : {true, false}) {
        SCOPED_TRACE(promotion);
        const auto before = RankName(*bar);
        SetRating(*state, promotion ? upper : 1114, promotion ? upperTier : "Champion I Div II");
        frame();
        EXPECT_EQ(RankName(*bar), before);
        float edge = PaintedLeft(*marker);
        ASSERT_TRUE(WaitForTestCondition([&] {
            const float at = PaintedLeft(*marker);
            frame();
            if (RankName(*bar) != before) return true;
            edge = at;
            return false;
        }));
        EXPECT_GT(std::abs(PaintedLeft(*marker) - edge), bar->QuerySelector(".rank-progress-track")->GetClientWidth() * 0.6f)
            << "the new rank starts from the opposite edge";
        ASSERT_TRUE(Settle(controller));
        EXPECT_FALSE(marker->GetComputedValues().has_local_transform());
    }
    EXPECT_EQ(RankName(*bar), lowerName);
    EXPECT_NEAR(PaintedLeft(*marker), start, 0.5f);

    SetRating(*state, upper, upperTier);
    frame();
    ASSERT_EQ(RankName(*bar), lowerName);
    context->ActivateTheme("full-motion", false);
    ASSERT_TRUE(Settle(controller));
    EXPECT_NE(RankName(*bar), lowerName) << "turning animations off mid-travel must not strand the old rank";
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
    auto* root = ToastRoot(controller);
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

TEST_F(RmlUiControllerStateTest, ToastsStayAboveWindowsAndHoldWhileHovered) {
    WarpDevice warp;
    if (!warp.Create(1280, 900)) GTEST_SKIP() << "WARP not available.";
    RmlUiController controller(std::make_shared<UiState>(), nullptr);
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1280, 900, 1.f));
    auto* context = RmlContext(controller);
    EnableFullMotion(*context);
    Notify(controller, "Copied match summary to clipboard.");
    controller.OpenHistory();
    controller.Update(Config::Read());
    ASSERT_TRUE(Settle(controller));
    auto* toast = ToastRoot(controller)->QuerySelector(".toast");
    ASSERT_NE(toast, nullptr);
    const auto center = toast->GetAbsoluteOffset() + toast->GetBox().GetSize() * 0.5f;
    auto* hit = context->GetElementAtPoint(center);
    ASSERT_TRUE(hit && (hit == toast || hit->Closest(".toast") == toast)) << "an open window must not cover the toast";
    EXPECT_NE(HistoryDocument(controller), hit->GetOwnerDocument());

    context->ProcessMouseMove(static_cast<int>(center.x), static_cast<int>(center.y), 0);
    SeedExpiredToast(controller, "Copied match summary to clipboard.");
    RebuildVisibleUi(controller);
    EXPECT_TRUE(HasToastMessage(controller)) << "a hovered toast stays";
    toast->Click();
    EXPECT_FALSE(HasToastMessage(controller));
    ASSERT_TRUE(Settle(controller));
    EXPECT_FALSE(ToastRoot(controller)->HasChildNodes());
    hit = context->GetElementAtPoint(center);
    EXPECT_TRUE(hit && hit->GetOwnerDocument() == HistoryDocument(controller)) << "the empty layer must not take clicks";
}

TEST_F(RmlUiControllerStateTest, WizardStepsSlideInTheDirectionOfTravel) {
    WarpDevice warp;
    if (!warp.Create(1280, 900)) GTEST_SKIP() << "WARP not available.";
    Config::Update([](ConfigData& c) { c.onboarding_completed = false; }, true);
    RmlUiController controller(std::make_shared<UiState>(), nullptr);
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1280, 900, 1.f));
    EnableFullMotion(*RmlContext(controller));
    controller.Update(Config::Read());
    ASSERT_TRUE(Settle(controller));
    const auto page = [&]() -> Rml::Element* {
        Rml::ElementList pages;
        OnboardingDocument(controller)->QuerySelectorAll(pages, ".view-body");
        for (auto* body : pages)
            if (body->IsVisible(true)) return body;
        return nullptr;
    };
    ASSERT_NE(page(), nullptr);
    const float rest = page()->GetAbsoluteLeft();
    ASSERT_TRUE(ViewAction(controller, "onboarding-next"));
    controller.Render();
    EXPECT_GT(PaintedLeft(*page()), rest);
    ASSERT_TRUE(Settle(controller));
    EXPECT_FLOAT_EQ(PaintedLeft(*page()), rest);
    ASSERT_TRUE(ViewAction(controller, "onboarding-back"));
    controller.Render();
    EXPECT_LT(PaintedLeft(*page()), rest);
}
