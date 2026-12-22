#include "RmlUiControllerStateFixture.hpp"

TEST_F(RmlUiControllerStateTest, HistoryMotionReturnsToListWithoutBlockingTheNextMatch) {
    WarpDevice warp;
    if (!warp.Create(1280, 800)) GTEST_SKIP() << "WARP not available.";
    auto state = std::make_shared<UiState>();
    RmlUiController controller(state, nullptr);
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1280, 800, 1.f));
    controller.Update(Config::Read(), false);
    auto* context = RmlContext(controller);
    context->ActivateTheme("motion", true);
    context->ActivateTheme("full-motion", true);
    controller.OpenHistory();
    const MatchRow rows[] = {{.matchId = 12}, {.matchId = 23}};
    auto& view = HistoryModel(controller);
    view.SetPage(rows, 2);
    controller.Render();
    auto* doc = HistoryDocument(controller);
    auto* first = doc->QuerySelector(".history-row[data-match-id='12']");
    auto* second = doc->QuerySelector(".history-row[data-match-id='23']");
    auto* modal = doc->GetElementById("history-detail-modal");
    auto* shell = doc->GetElementById("history-return");
    ASSERT_TRUE(first && second && modal && shell);
    first->Click();
    controller.Render();
    EXPECT_TRUE(modal->IsVisible(true));
    EXPECT_FALSE(modal->GetFirstChild()->GetComputedValues().has_local_transform());
    EXPECT_TRUE(shell->IsVisible(true));
    EXPECT_TRUE(shell->GetFirstChild()->GetComputedValues().has_local_transform());
    ASSERT_TRUE(controller.ProcessWindowMessage(nullptr, WM_KEYDOWN, VK_ESCAPE, 0));
    EXPECT_FALSE(view.IsDetailOpen());
    controller.Render();
    EXPECT_FALSE(modal->IsVisible(true));
    EXPECT_TRUE(shell->IsVisible(true));
    second->Click();
    controller.Render();
    EXPECT_TRUE(view.IsDetailOpen());
    EXPECT_TRUE(modal->IsVisible(true));
    ASSERT_TRUE(WaitForTestCondition([&] {
        if (controller.ShouldRender()) controller.Render();
        return !shell->IsVisible(true);
    }));
    EXPECT_FLOAT_EQ(modal->GetComputedValues().opacity(), 1.f);
    auto* back = modal->QuerySelector("[data-action='history-close-detail']");
    ASSERT_NE(back, nullptr);
    back->Click();
    controller.Render();
    EXPECT_FALSE(view.IsDetailOpen());
    ASSERT_TRUE(WaitForTestCondition([&] {
        if (controller.ShouldRender()) controller.Render();
        return !shell->IsVisible(true);
    }));
    context->ActivateTheme("motion", false);
    first->Click();
    controller.Render();
    EXPECT_FALSE(modal->GetFirstChild()->GetComputedValues().has_local_transform());
    back->Click();
    controller.Render();
    EXPECT_FALSE(shell->IsVisible(true));
}

TEST_F(RmlUiControllerStateTest, HistoryMotionKeepsFilteredMatchesInFlightByIdAndRevealsNewRows) {
    WarpDevice warp;
    if (!warp.Create(1280, 800)) GTEST_SKIP() << "WARP not available.";
    auto state = std::make_shared<UiState>();
    auto db = std::make_shared<DatabaseManager>();
    ASSERT_TRUE(db->Initialize(":memory:"));
    ASSERT_EQ(sqlite3_exec(db->GetRawDb(), R"(
        INSERT INTO Matches(id,timestamp,match_guid,gamemode,win,our_score,their_score)
        VALUES(1,'2024-01-01 12:00:00','first','2v2',1,2,0),
              (2,'2024-01-01 12:10:00','second','2v2',1,3,0),
              (3,'2024-01-01 12:20:00','third','2v2',0,1,2);
        INSERT INTO MatchPlayers(match_id,primary_id,name,team,mmr,is_opponent)
        SELECT id,'Steam|motion','Me',0,1200,0 FROM Matches;
    )",
                           nullptr, nullptr, nullptr),
              SQLITE_OK);
    LiveMatchStoreTestAccess::SetLocalPrimaryId(*state->liveMatch, "Steam|motion");
    RmlUiController controller(state, db);
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1280, 800, 1.f));
    const auto config = Config::Read();
    controller.Update(config, false);
    auto* context = RmlContext(controller);
    context->ActivateTheme("motion", true);
    context->ActivateTheme("full-motion", true);
    controller.OpenHistory();
    auto& view = HistoryModel(controller);
    auto* doc = HistoryDocument(controller);
    const auto loaded = [&](size_t count) {
        return WaitForTestCondition([&] {
            controller.Update(config, false);
            return !view.IsLoading() && view.Rows().size() == count;
        });
    };
    ASSERT_TRUE(loaded(3));
    controller.Render();
    auto* all = doc->QuerySelector("[data-result='all']");
    auto* wins = doc->QuerySelector("[data-result='win']");
    ASSERT_TRUE(wins && all);
    auto* newest = doc->QuerySelector(".history-row[data-match-id='3']");
    ASSERT_NE(newest, nullptr);
    EXPECT_FALSE(newest->GetParentNode()->GetComputedValues().has_local_transform());
    wins->Click();
    ASSERT_TRUE(loaded(2));
    controller.Render();
    auto* winner = doc->QuerySelector(".history-row[data-match-id='2']");
    ASSERT_NE(winner, nullptr);
    auto* moving = winner->GetParentNode();
    Rml::Vector2f parentPoint(0.f, 0.f), itemPoint(0.f, 0.f);
    ASSERT_TRUE(moving->GetParentNode()->Project(parentPoint));
    ASSERT_TRUE(moving->Project(itemPoint));
    EXPECT_GT(parentPoint.y, itemPoint.y);
    all->Click();
    ASSERT_TRUE(loaded(3));
    controller.Render();
    auto* added = doc->QuerySelector(".history-row[data-match-id='3']");
    ASSERT_NE(added, nullptr);
    EXPECT_LT(added->GetParentNode()->GetComputedValues().opacity(), 1.f);
    context->ActivateTheme("full-motion", false);
    wins->Click();
    ASSERT_TRUE(loaded(2));
    controller.Render();
    auto* staticWinner = doc->QuerySelector(".history-row[data-match-id='2']");
    ASSERT_NE(staticWinner, nullptr);
    EXPECT_FALSE(staticWinner->GetParentNode()->GetComputedValues().has_local_transform());
}
