#include "RmlUiControllerStateFixture.hpp"
#include "../LiveMatchStoreTestAccess.hpp"

TEST_F(RmlUiControllerStateTest, SessionLedgerGraphUsesOwnDeltaAndBreaksAtSegmentChanges) {
    auto state = std::make_shared<UiState>();
    LiveMatchStoreTestAccess::SetLocalPrimaryId(*state->liveMatch, "Steam|A");
    LiveMatchStoreTestAccess::Update(*state->liveMatch, [](MatchState& match) {
        auto& graph = match.mmrHistory.playlists["2v2"];
        graph.RecordMatchPoint({.matchGuid = "a", .mmr = 1209, .trackerCovered = true, .matchDelta = 9, .deltaEstimated = true, .segment = "before", .ordinal = 1}, 0);
        graph.RecordMatchPoint({.matchGuid = "b", .mmr = 900, .trackerCovered = true, .valueEstimated = false, .matchDelta = -7, .segment = "after", .ordinal = 1}, 0);
        graph.RecordMatchPoint({.matchGuid = "c", .mmr = 891}, 0);
        graph.RecordMatchPoint({.matchGuid = "pending-outcome", .mmr = 777, .outcomePending = true}, 0);
        match.PublishMmrHistory();
    });
    RmlUiController controller(state, nullptr);
    controller.Update(Config::Read());
    const auto html = RenderGraph(controller);
    EXPECT_NE(html.find("1209 MMR (~+9)"), std::string::npos);
    EXPECT_NE(html.find("900 MMR (-7)"), std::string::npos);
    EXPECT_EQ(html.find("900 MMR (-309)"), std::string::npos);
    EXPECT_NE(html.find("estimated MMR, awaiting confirmation"), std::string::npos);
    EXPECT_EQ(html.find("777 MMR"), std::string::npos);
    EXPECT_EQ(html.find("class='graph-polyline'"), std::string::npos);
}
