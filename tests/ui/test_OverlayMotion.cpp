#include "RmlUiControllerStateFixture.hpp"
#include "core/game/RankProgress.hpp"
#include "core/game/RankTiers.hpp"
#include "ui/rml/controller/Flourish.hpp"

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

    float PaintedTop(Rml::Element& element) {
        Rml::Vector2f origin{0.f, 0.f};
        element.Project(origin);
        return element.GetAbsoluteTop() - origin.y;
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
    EXPECT_TRUE(bar->IsVisible(true));
    EXPECT_NEAR(PaintedLeft(*marker), lowAt, 0.5f);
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

TEST_F(RmlUiControllerStateTest, OnlyPromotionsLightUpTheRankBar) {
    WarpDevice warp;
    if (!warp.Create(1200, 900)) GTEST_SKIP() << "WARP not available.";
    const auto config = RankConfig();
    const auto thresholds = RankTiers::RankThresholdsForPlaylist("2v2");
    const auto rankAt = [&](const std::string& label) {
        const auto at = std::ranges::find_if(thresholds, [&](const auto& t) {
            const std::string division = t.division ? t.division : "";
            return t.tier + (division.empty() ? "" : " " + division) == label;
        });
        EXPECT_NE(at, thresholds.end()) << label;
        return at->minMmr + 3;
    };
    auto state = std::make_shared<UiState>();
    SetRating(*state, rankAt("Champion I Div III"), "Champion I Div III");
    RmlUiController controller(state, nullptr);
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1200, 900, 1.f));
    EnableFullMotion(*RmlContext(controller));
    controller.Update(config);
    ASSERT_TRUE(Settle(controller));

    struct Seen {
        float shine = 0.f, glow = 0.f, pop = 0.f;
    };
    const auto changeTo = [&](const std::string& rank) {
        SetRating(*state, rankAt(rank), rank);
        controller.Update(config, false);
        auto* bar = DashboardRoot(controller)->QuerySelector(".rank-progress");
        auto* name = bar->QuerySelector(".rank-progress-tier");
        Seen seen;
        EXPECT_TRUE(WaitForTestCondition([&] {
            controller.Render();
            seen.shine = (std::max)(seen.shine, bar->QuerySelector(".rank-progress-shine")->GetComputedValues().opacity());
            seen.glow = (std::max)(seen.glow, bar->QuerySelector(".rank-progress-glow")->GetComputedValues().opacity());
            Rml::Vector2f corner{name->GetAbsoluteLeft() + 100.f, name->GetAbsoluteTop()};
            name->Project(corner);
            seen.pop = (std::max)(seen.pop, name->GetAbsoluteLeft() + 100.f - corner.x);
            return !controller.ShouldRender();
        }));
        EXPECT_FALSE(name->GetComputedValues().has_local_transform());
        return seen;
    };

    const auto division = changeTo("Champion I Div IV");
    EXPECT_GT(division.shine, 0.5f);
    EXPECT_FLOAT_EQ(division.glow, 0.f);
    EXPECT_GT(division.pop, 8.f);
    const auto tier = changeTo("Champion II Div I");
    EXPECT_GT(tier.shine, 0.5f);
    EXPECT_GT(tier.glow, 0.1f);
    EXPECT_GT(tier.pop, division.pop) << "a new tier is a bigger moment";
    const auto demotion = changeTo("Champion I Div IV");
    EXPECT_FLOAT_EQ(demotion.shine, 0.f);
    EXPECT_FLOAT_EQ(demotion.pop, 0.f);

    changeTo("Grand Champion III Div IV");
    const auto top = changeTo("Supersonic Legend");
    EXPECT_GT(top.shine, 0.5f);
    EXPECT_GT(top.pop, division.pop) << "the last rank has no bar, but still celebrates";
    EXPECT_EQ(RankName(*DashboardRoot(controller)->QuerySelector(".rank-progress")), "Supersonic Legend");
}

TEST(NumberMotion, KeepsEachValuesFormatAndJudgesOnlyRatings) {
    const auto again = [](const char* text) {
        const auto number = NumberMotion::Parse(text);
        return number ? NumberMotion::Format(*number) : std::string("none");
    };
    for (const char* text : {"0", "12", "-9", "+14", "+0", "5,200"})
        EXPECT_EQ(again(text), text);
    for (const char* text : {"", "5-2", "48%", "+14 (partial)", "\xE2\x80\x93"})
        EXPECT_EQ(again(text), "none") << text;
    EXPECT_EQ(NumberMotion::Tone("session_record", "5-2", "6-2"), 1);
    EXPECT_EQ(NumberMotion::Tone("session_record", "5-2", "5-3"), -1);
    EXPECT_EQ(NumberMotion::Tone("session_mmr", "+14", "+5"), -1);
    EXPECT_EQ(NumberMotion::Tone("session_goals", "3", "5"), 0);
}

TEST_F(RmlUiControllerStateTest, SessionNumbersCountUpAfterAMatchOnly) {
    WarpDevice warp;
    if (!warp.Create(1280, 900)) GTEST_SKIP() << "WARP not available.";
    auto config = RankConfig();
    auto state = std::make_shared<UiState>();
    const auto update = [&](int wins, int losses, int mmr, bool playing) {
        LiveMatchStoreTestAccess::Update(*state->liveMatch, [&](MatchState& match) {
            match.sessionTotals.wins = wins;
            match.sessionTotals.losses = losses;
            match.sessionTotals.totalMmrChange = static_cast<float>(mmr);
            match.inMatch = playing;
            match.matchFinalized = false;
            match.summarySequence = 1;
        });
    };
    RmlUiController controller(state, nullptr);
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1280, 900, 1.f));
    EnableFullMotion(*RmlContext(controller));
    controller.Update(config);
    ASSERT_TRUE(Settle(controller));
    const auto value = [&](const char* field) { return DashboardRoot(controller)->QuerySelector(std::string("[data-roll='") + field + "']"); };
    ASSERT_NE(value("session_mmr"), nullptr);
    const auto frame = [&] {
        controller.Update(config, false);
        controller.Render();
    };

    update(5, 2, 10, false);
    frame();
    ASSERT_TRUE(Settle(controller));
    EXPECT_EQ(value("session_mmr")->GetInnerRML(), "+10");
    update(6, 2, 60, false);
    frame();
    EXPECT_TRUE(value("session_mmr")->IsClassSet("roll-up"));
    EXPECT_TRUE(value("session_record")->IsClassSet("roll-up"));
    EXPECT_NE(value("session_mmr")->GetInnerRML(), "+60") << "it counts from the old value";
    ASSERT_TRUE(Settle(controller));
    EXPECT_EQ(value("session_mmr")->GetInnerRML(), "+60");
    EXPECT_EQ(value("session_record")->GetInnerRML(), "6-2");
    EXPECT_FALSE(value("session_mmr")->IsClassSet("roll-up"));

    update(7, 2, 80, false);
    frame();
    update(6, 2, 40, true);
    frame();
    EXPECT_EQ(value("session_mmr")->GetInnerRML(), "+40") << "nothing moves during play, not even a roll already under way";
    update(0, 0, 0, false);
    frame();
    EXPECT_EQ(value("session_mmr")->GetInnerRML(), "+0") << "a reset is not a loss";
    EXPECT_FALSE(value("session_mmr")->IsClassSet("roll-down"));

    update(1, 0, 30, false);
    frame();
    update(1, 1, 5, false);
    frame();
    EXPECT_TRUE(value("session_mmr")->IsClassSet("roll-down"));
    RmlContext(controller)->ActivateTheme("full-motion", false);
    frame();
    EXPECT_EQ(value("session_mmr")->GetInnerRML(), "+5") << "turning animations off lands on the real value";
}

TEST_F(RmlUiControllerStateTest, OnlyANewestMatchSlidesIntoPreviousGames) {
    WarpDevice warp;
    if (!warp.Create(1280, 900)) GTEST_SKIP() << "WARP not available.";
    const std::string kAccount = "Steam|A";
    auto config = RankConfig();
    config.show_previous_games_summary = true;
    auto state = std::make_shared<UiState>();
    auto db = std::make_shared<DatabaseManager>();
    ASSERT_TRUE(db->Initialize(":memory:"));
    LiveMatchStoreTestAccess::SetLocalPrimaryId(*state->liveMatch, kAccount);
    LiveMatchStoreTestAccess::Update(*state->liveMatch, [](MatchState& match) { match.summarySequence = 1; });
    const auto save = [&](const std::string& guid, int64_t endedAt) {
        MatchSaveSnapshot match;
        match.matchGuid = guid;
        match.arenaName = "DFH Stadium";
        match.playlistId = 11;
        match.myPrimaryId = kAccount;
        match.myTeam = match.winnerTeam = 0;
        match.score[0] = 3;
        match.score[1] = 1;
        match.validResult = true;
        match.endedAtUnixMs = endedAt * 1000;
        match.roster[match.myPrimaryId] = PlayerData{.primaryId = match.myPrimaryId, .name = "Me", .team = 0, .mmr = 1200};
        db->SaveMatch(match);
    };
    for (int i = 1; i <= 4; ++i)
        save("game-" + std::to_string(i), 1'700'000'000 + i * 600);
    RmlUiController controller(state, db);
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1280, 900, 1.f));
    EnableFullMotion(*RmlContext(controller));
    const auto rows = [&] {
        Rml::ElementList found;
        DashboardRoot(controller)->QuerySelectorAll(found, ".previous-games-list .match-data");
        return found;
    };
    const auto waitFor = [&](size_t count) {
        return WaitForTestCondition([&] {
            controller.Update(config, false);
            controller.Render();
            return rows().size() == count;
        });
    };
    controller.Update(config);
    ASSERT_TRUE(waitFor(4));
    EXPECT_FALSE(rows()[1]->GetComputedValues().has_local_transform()) << "the first load stays still";

    save("game-5", 1'700'000'000 + 5 * 600);
    ASSERT_TRUE(waitFor(5));
    EXPECT_EQ(rows()[0]->GetAttribute<Rml::String>("data-match-guid", ""), "game-5");
    EXPECT_LT(rows()[0]->GetComputedValues().opacity(), 0.5f);
    const float pitch = rows()[2]->GetAbsoluteTop() - rows()[1]->GetAbsoluteTop();
    EXPECT_NEAR(PaintedTop(*rows()[1]), rows()[0]->GetAbsoluteTop(), pitch * 0.3f) << "older rows start where they were";
    ASSERT_TRUE(Settle(controller));
    EXPECT_FALSE(rows()[1]->GetComputedValues().has_local_transform());
    EXPECT_FLOAT_EQ(rows()[0]->GetComputedValues().opacity(), 1.f);

    save("imported-old", 1'600'000'000);
    ASSERT_TRUE(waitFor(6));
    EXPECT_FALSE(rows()[1]->GetComputedValues().has_local_transform()) << "an older match joins at the bottom";
}

TEST_F(RmlUiControllerStateTest, UpdateIconSpinsOnlyWhileDownloading) {
    WarpDevice warp;
    if (!warp.Create(1280, 900)) GTEST_SKIP() << "WARP not available.";
    auto config = RankConfig();
    config.enable_auto_updates = true;
    auto state = std::make_shared<UiState>();
    state->status->updateAvailable = true;
    RmlUiController controller(state, nullptr);
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1280, 900, 1.f));
    EnableFullMotion(*RmlContext(controller));
    controller.Update(config);
    ASSERT_TRUE(Settle(controller));
    state->ui.updateDownloading = true;
    controller.Update(config, false);
    const auto spinning = [&] {
        const auto* icon = DashboardRoot(controller)->QuerySelector(".version-update-icon");
        return icon && icon->GetComputedValues().has_local_transform();
    };
    ASSERT_TRUE(WaitForTestCondition([&] {
        controller.Render();
        return spinning();
    }));
    state->ui.updateDownloading = false;
    controller.Update(config, false);
    ASSERT_TRUE(Settle(controller));
    EXPECT_FALSE(spinning());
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
            match.currentMatch.saves = match.currentMatch.savesSelf = 3;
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
    const auto shown = [&](const char* selector) { return summary()->QuerySelector(selector)->GetComputedValues().opacity(); };
    ASSERT_TRUE(WaitForTestCondition([&] {
        controller.Render();
        EXPECT_GE(shown(".summary-result > .grow") + 0.01f, shown(".summary-result > .mono"));
        EXPECT_GE(shown(".summary-result > .mono") + 0.01f, shown(".stat-cell"));
        return !controller.ShouldRender();
    }));
    EXPECT_FLOAT_EQ(shown(".stat-cell"), 1.f);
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

TEST(Flourish, IsRareAndLimitedToOneADay) {
    using namespace Flourish;
    int bounces = 0, launches = 0;
    std::string bounce, launch;
    for (int i = 0; i < 12000; ++i) {
        const auto guid = "match-" + std::to_string(i);
        if (Pick({guid, 2, false, false}, "today", "yesterday") == Kind::Bounce) {
            ++bounces;
            bounce = guid;
        }
        if (Pick({guid, 0, true, true}, "today", "yesterday") == Kind::Launch) {
            ++launches;
            launch = guid;
        }
    }
    EXPECT_NEAR(bounces, 1000, 120);
    EXPECT_NEAR(launches, 120, 40);
    EXPECT_EQ(Pick({bounce, 2, false, true}, "today", ""), Kind::Bounce);
    EXPECT_EQ(Pick({bounce, 1, false, false}, "today", ""), Kind::None);
    EXPECT_EQ(Pick({bounce, 2, false, false}, "today", "today"), Kind::None);
    EXPECT_EQ(Pick({launch, 0, false, true}, "today", ""), Kind::None) << "only wins";
    EXPECT_EQ(Pick({launch, 0, true, false}, "today", ""), Kind::None) << "the overlay has no logo";
    EXPECT_EQ(Pick({"", 9, true, true}, "today", ""), Kind::None);
}

namespace {
    std::string GuidFor(Flourish::Kind kind, bool dashboard) {
        for (int i = 0;; ++i) {
            auto guid = "flourish-" + std::to_string(i);
            const int hits = kind == Flourish::Kind::Bounce ? 2 : 0;
            if (Flourish::Pick({guid, hits, true, dashboard}, "today", "") == kind) return guid;
        }
    }

    void FinishMatch(UiState& state, const std::string& guid, int crossbars, bool isVoid = false) {
        LiveMatchStoreTestAccess::Update(*state.liveMatch, [&](MatchState& match) {
            ++match.summarySequence;
            match.matchGuid = guid;
            match.lastMatchWasVoid = isVoid;
            match.matchSummaryMyTeam = match.matchSummaryWinnerTeam = 0;
            match.currentMatch.crossbars = match.currentMatch.crossbarsSelf = crossbars;
            match.summaryMatchGeneration = match.activeMatchGeneration;
            match.matchSummaryStartMs = RmlUiDetail::SteadyNowMs();
        });
    }
}

TEST_F(RmlUiControllerStateTest, OverlayBouncePlaysOnceADayWithFullMotionOnly) {
    WarpDevice warp;
    if (!warp.Create(1280, 900)) GTEST_SKIP() << "WARP not available.";
    const auto guid = GuidFor(Flourish::Kind::Bounce, false);
    Config::Update([](ConfigData& c) {
        c.ResetLayouts();
        c.flourish_last_day.clear();
        c.second_monitor_mode = false;
        c.show_match_summary = true;
        c.match_summary_seconds = 20;
        c.match_summary_x = c.match_summary_y = 400.f;
    },
                   false);
    auto state = std::make_shared<UiState>();
    RmlUiController controller(state, nullptr);
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1280, 900, 1.f));
    auto* context = RmlContext(controller);
    const auto draw = [&] {
        controller.Update(Config::Read(), false);
        controller.Render();
    };
    controller.Update(Config::Read());
    controller.Render();
    const auto ball = [&] { return OverlayRoot(controller)->QuerySelector(".flourish-ball"); };

    context->ActivateTheme("motion", true);
    context->ActivateTheme("full-motion", false);
    FinishMatch(*state, guid, 2);
    draw();
    EXPECT_EQ(ball(), nullptr);
    EnableFullMotion(*context);
    FinishMatch(*state, guid, 2, true);
    draw();
    EXPECT_EQ(ball(), nullptr);
    EXPECT_TRUE(Config::Read().flourish_last_day.empty()) << "a match that could not show it must not use up the day";

    FinishMatch(*state, guid, 2);
    draw();
    ASSERT_NE(ball(), nullptr);
    EXPECT_FALSE(Config::Read().flourish_last_day.empty());
    state->ui.showMenu = true;
    draw();
    EXPECT_NE(ball(), nullptr) << "redrawing the summary must not remove the ball";
    state->ui.showMenu = false;
    draw();

    auto* card = OverlayRoot(controller)->QuerySelector(".match-summary[data-card='match-summary']");
    float highest = 0.f, lowest = 0.f;
    ASSERT_TRUE(WaitForTestCondition([&] {
        controller.Render();
        if (ball() && ball()->GetComputedValues().opacity() > 0.5f) {
            const float offset = PaintedTop(*ball()->GetFirstChild()) - card->GetAbsoluteTop();
            highest = (std::min)(highest, offset);
            lowest = (std::max)(lowest, offset);
        }
        return !controller.ShouldRender() && !ball();
    }));
    EXPECT_LT(highest, -150.f);
    EXPECT_GT(lowest, 50.f) << "it falls past the card after the bounce";
    EXPECT_FLOAT_EQ(card->GetComputedValues().opacity(), 1.f);

    FinishMatch(*state, guid, 2);
    draw();
    EXPECT_EQ(ball(), nullptr) << "once a day";
}

TEST_F(RmlUiControllerStateTest, DashboardBounceLandsOnAVisibleCardAndLeavesItUntouched) {
    WarpDevice warp;
    if (!warp.Create(1280, 900)) GTEST_SKIP() << "WARP not available.";
    const auto guid = GuidFor(Flourish::Kind::Bounce, true);
    Config::Update([](ConfigData& c) {
        c.flourish_last_day.clear();
        c.second_monitor_mode = true;
        c.dashboard_layout = DashboardLayout::DefaultLayout();
    },
                   false);
    auto state = std::make_shared<UiState>();
    RmlUiController controller(state, nullptr);
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1280, 900, 1.f));
    EnableFullMotion(*RmlContext(controller));
    controller.Update(Config::Read());
    ASSERT_TRUE(Settle(controller));
    const auto stage = [&] { return DashboardRoot(controller)->QuerySelector(".flourish"); };
    const auto draw = [&] {
        controller.Update(Config::Read(), false);
        controller.Render();
    };

    state->ui.showMenu = true;
    FinishMatch(*state, guid, 2);
    draw();
    EXPECT_EQ(stage(), nullptr) << "nobody would see it behind Settings";
    EXPECT_TRUE(Config::Read().flourish_last_day.empty());
    state->ui.showMenu = false;
    draw();
    ASSERT_TRUE(Settle(controller));

    auto* card = Flourish::LandingCard(*DashboardRoot(controller)->QuerySelector(".dashboard-shell"));
    ASSERT_NE(card, nullptr);
    const int children = card->GetNumChildren();
    FinishMatch(*state, guid, 2);
    draw();
    ASSERT_NE(stage(), nullptr);
    EXPECT_NEAR(stage()->GetAbsoluteTop(), card->GetAbsoluteTop(), 0.6f);
    EXPECT_NEAR(stage()->GetAbsoluteLeft(), card->GetAbsoluteLeft(), 0.6f);
    ASSERT_TRUE(WaitForTestCondition([&] {
        controller.Render();
        return !stage() && !controller.ShouldRender();
    }));
    EXPECT_EQ(card->GetNumChildren(), children);
    EXPECT_EQ(card->GetLocalProperty(Rml::PropertyId::Transform), nullptr) << "a leftover transform traps the card's menus under its neighbours";
}

TEST_F(RmlUiControllerStateTest, SevenQuickLogoClicksLaunchItAndItComesBack) {
    WarpDevice warp;
    if (!warp.Create(1280, 900)) GTEST_SKIP() << "WARP not available.";
    Config::Update([](ConfigData& c) {
        c.flourish_last_day.clear();
        c.second_monitor_mode = true;
    },
                   false);
    auto state = std::make_shared<UiState>();
    RmlUiController controller(state, nullptr);
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1280, 900, 1.f));
    EnableFullMotion(*RmlContext(controller));
    controller.Update(Config::Read());
    ASSERT_TRUE(Settle(controller));
    auto* logo = DashboardRoot(controller)->QuerySelector(".brand-logo");
    const auto stage = [&] { return DashboardRoot(controller)->QuerySelector(".flourish"); };
    const auto center = logo->GetAbsoluteOffset() + logo->GetBox().GetSize() * 0.5f;
    EXPECT_FALSE(controller.IsDashboardCaption(static_cast<int>(center.x), static_cast<int>(center.y))) << "the title bar would swallow the clicks";
    const auto click = [&](int times) {
        auto* context = RmlContext(controller);
        context->ProcessMouseMove(static_cast<int>(center.x), static_cast<int>(center.y), 0);
        for (int i = 0; i < times; ++i) {
            context->ProcessMouseButtonDown(0, 0);
            context->ProcessMouseButtonUp(0, 0);
        }
        controller.Update(Config::Read(), false);
        controller.Render();
    };
    click(6);
    EXPECT_EQ(stage(), nullptr);
    click(1);
    ASSERT_NE(stage(), nullptr);
    EXPECT_TRUE(Config::Read().flourish_last_day.empty()) << "clicking must not use up the random one";
    float furthest = 0.f, faintest = 1.f;
    ASSERT_TRUE(WaitForTestCondition([&] {
        controller.Render();
        if (stage()) furthest = (std::max)(furthest, PaintedLeft(*stage()->QuerySelector(".flourish-rocket")));
        faintest = (std::min)(faintest, logo->GetComputedValues().opacity());
        return !stage() && !controller.ShouldRender();
    }));
    EXPECT_GT(furthest, 900.f);
    EXPECT_LT(faintest, 0.1f);
    EXPECT_FLOAT_EQ(logo->GetComputedValues().opacity(), 1.f);
    EXPECT_EQ(logo->GetLocalProperty(Rml::PropertyId::Transform), nullptr);
    click(7);
    EXPECT_NE(stage(), nullptr) << "it works every time";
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
