#include "RmlUiControllerStateFixture.hpp"
#include "../LiveMatchStoreTestAccess.hpp"

TEST_F(RmlUiControllerStateTest, SessionLedgerGraphUsesOwnDeltaAndBreaksAtSegmentChanges) {
    auto state = std::make_shared<UiState>();
    LiveMatchStoreTestAccess::SetLocalPrimaryId(*state->liveMatch, "Steam|A");
    LiveMatchStoreTestAccess::Update(*state->liveMatch, [](MatchState& match) {
        const std::string account = "Steam|A";
        match.mmrOwnerPrimaryId = account;
        AddGraphFixtureMatch(match, account, "2v2", "a", 1209, 1, 9, 0, "before", true);
        AddGraphFixtureMatch(match, account, "2v2", "b", 900, 1, -7, 0, "after");
        using namespace database::repository;
        match.ratingMembers.push_back({3, account, "c", "2v2", false,
                                       MatchRatingAttribution{.ratingKey = "2v2", .post = {RatingSideState::Estimated, 891}}});
        match.RecordGraphSlot(account, "2v2", "c", 0, MatchState::GraphProvisional{-1, {}});
        match.ratingMembers.push_back({4, account, "pending-outcome", "2v2", true, {}});
        match.RecordGraphSlot(account, "2v2", "pending-outcome", 0, MatchState::GraphProvisional{-1, 777});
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
