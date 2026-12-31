#include <gtest/gtest.h>
#include "../SessionTestState.hpp"
#include "core/config/Config.hpp"
#include "ui/streaming/StreamingSnapshot.hpp"
#include "ui/streaming/StreamingUrls.hpp"
#include "ui/rml/settings/SettingsPages.hpp"

TEST(StreamingSnapshotTest, RetainsLastMatchAndFiltersPrivateData) {
    ConfigData config;
    config.themeAccent = {0, 0.5f, 1, 1};
    auto live = std::make_shared<LiveMatchSnapshot>();
    live->myPrimaryId = "Epic|private-id";
    live->inMatch = true;
    live->playlistId = 11;
    live->score = {3, 2};
    live->currentMatch.goalsSelf = 2;
    live->roster.emplace("Epic|private-id", PlayerData{.primaryId = "Epic|private-id", .name = "Test Player", .team = 0, .playlists = {{"2v2", 1672}}, .playlistTiers = {{"2v2", "Grand Champion II Div III"}}});
    Streaming::SnapshotBuilder builder;
    builder.Observe(live, config);
    const auto lobby = builder.Build(config, {}, "lobby", "2v2", true);
    EXPECT_EQ(lobby["theme"]["accent"], "#0080ffff");
    ASSERT_EQ(lobby["lobby"].size(), 1);
    EXPECT_EQ(lobby["lobby"][0]["name"], "You");
    EXPECT_EQ(lobby["lobby"][0]["tier"], "GC2.III");
    EXPECT_EQ(lobby["romanDivisions"], true);
    config.use_roman_numerals = false;
    EXPECT_EQ(builder.Build(config, {}, "lobby", "2v2", true)["romanDivisions"], false);
    EXPECT_EQ(lobby["lobby"][0]["tierIcon"], 20);
    EXPECT_EQ(lobby["lobby"][0]["division"], 3);
    EXPECT_FALSE(lobby.contains("rank"));
    EXPECT_EQ(lobby.dump().find("private-id"), std::string::npos);
    EXPECT_EQ(lobby.dump().find("Test Player"), std::string::npos);
    auto idle = std::make_shared<LiveMatchSnapshot>();
    idle->myPrimaryId = live->myPrimaryId;
    builder.Observe(idle, config);
    const auto retained = builder.Build(config, {}, "match", "follow", false);
    EXPECT_EQ(retained["match"]["retained"], true);
    EXPECT_EQ(retained["match"]["goals"], 2);
    EXPECT_TRUE(builder.Build(config, {}, "lobby", "follow", false)["lobby"].empty());
    idle = std::make_shared<LiveMatchSnapshot>();
    idle->myPrimaryId = "Epic|other";
    builder.Observe(idle, config);
    EXPECT_EQ(builder.Build(config, {}, "match", "follow", false)["match"]["active"], false);
}

TEST(StreamingSnapshotTest, FinalScoreSurvivesPodiumAndQuickExitWithoutShowingTheLobby) {
    ConfigData config;
    config.streaming_hide_names = true;
    auto live = std::make_shared<LiveMatchSnapshot>();
    live->myPrimaryId = "Epic|fixture";
    live->matchGuid = "overtime";
    live->inMatch = true;
    live->playlistId = 11;
    live->score = {2, 2};
    live->roster.emplace(live->myPrimaryId, PlayerData{.primaryId = live->myPrimaryId, .name = "Private name", .team = 0});
    auto final = std::make_shared<LiveMatchSnapshot>(*live);
    final->matchFinalized = true;
    final->score = {3, 2};
    final->bOvertime = true;
    final->timeSeconds = 605;
    for (const bool podium : {true, false}) {
        Streaming::SnapshotBuilder builder;
        builder.Observe(live, config);
        EXPECT_EQ(builder.Build(config, {}, "match", "follow", false)["match"]["retained"], false);
        const auto players = builder.Build(config, {}, "lobby", "follow", false)["lobby"];
        ASSERT_EQ(players.size(), 1u);
        EXPECT_EQ(players[0]["name"], "You");
        EXPECT_FALSE(players[0].contains("platform"));
        final->inMatch = podium;
        builder.Observe(final, config);
        const auto score = builder.Build(config, {}, "match", "follow", false)["match"];
        EXPECT_EQ(score["retained"], true);
        EXPECT_EQ(score["blue"], 3);
        EXPECT_EQ(score["clock"], "+10:05");
        EXPECT_TRUE(builder.Build(config, {}, "lobby", "follow", false)["lobby"].empty());
    }
}

TEST(StreamingSnapshotTest, SourceSizeReservesTheFooterAndOnlySelectedRows) {
    ConfigData c;
    c.streaming_widget = "match";
    c.streaming_enabled = true;
    const auto normal = Streaming::SuggestedSourceSize(c, false);
    EXPECT_EQ(normal.width, 500);
    EXPECT_EQ(normal.height, 180);
    EXPECT_NE(SettingsPages::RenderStreaming(c, 1, {}, {}).find("500 x 180 px"), std::string::npos);
    EXPECT_LT(Streaming::SuggestedSourceSize(c, true).height, normal.height);
    c.streaming_title = false;
    EXPECT_LT(Streaming::SuggestedSourceSize(c, false).height, normal.height);
    c.streaming_title = true;
    c.streaming_text_size = 24;
    const auto large = Streaming::SuggestedSourceSize(c, false);
    EXPECT_GE(large.width, 4 * 24 * 5.5 + 3 * 8 + 32);
    EXPECT_GE(large.height, 230);
    c.streaming_font = "mono";
    EXPECT_GT(Streaming::SuggestedSourceSize(c, false).width, large.width);
    c.streaming_vertical = true;
    const auto stacked = Streaming::SuggestedSourceSize(c, false);
    EXPECT_GT(stacked.height, large.height);
    c.streaming_show_saves = c.streaming_show_shots = false;
    EXPECT_LT(Streaming::SuggestedSourceSize(c, false).height, stacked.height);
    c.streaming_show_goals = c.streaming_show_assists = false;
    EXPECT_GE(Streaming::SuggestedSourceSize(c, false).height, 180);
}

TEST(StreamingSnapshotTest, LobbyEstimateAccountsForTeamSizeAndWrappingAtLargeFonts) {
    ConfigData c;
    c.streaming_widget = "lobby";
    c.streaming_playlist = "2v2";
    c.streaming_text_size = 24;
    auto doubles = Streaming::SuggestedSourceSize(c, false);
    EXPECT_EQ(doubles.playersPerTeam, 2);
    EXPECT_GE(doubles.width, 2 * 16 * 24 + 10 + 32);
    c.streaming_playlist = "3v3";
    const auto standard = Streaming::SuggestedSourceSize(c, false);
    EXPECT_GT(standard.height, doubles.height);
    c.streaming_vertical = true;
    const auto vertical = Streaming::SuggestedSourceSize(c, false);
    EXPECT_GT(vertical.height, standard.height);
    EXPECT_LT(vertical.width, standard.width);
    c.show_account_wins_overlay = false;
    EXPECT_LT(Streaming::SuggestedSourceSize(c, false).height, vertical.height);
}

TEST(StreamingSnapshotTest, RosterStreakUsesLivePlaylistAndRespectsVisibility) {
    ConfigData config;
    config.show_player_streaks = true;
    auto live = std::make_shared<LiveMatchSnapshot>();
    live->inMatch = true;
    live->playlistId = 11;
    auto& player = live->roster["Epic|player"];
    player.team = 0;
    player.playlistStreaks = {{"2v2", -3}, {"3v3", 4}};
    Streaming::SnapshotBuilder builder;
    builder.Observe(live, config);
    EXPECT_EQ(builder.Build(config, {}, "lobby", "3v3", false)["lobby"][0]["streak"], -3);
    config.show_player_streaks = false;
    EXPECT_FALSE(builder.Build(config, {}, "lobby", "3v3", false)["lobby"][0].contains("streak"));
}

TEST(StreamingSnapshotTest, SessionStreakUsesOnlyCurrentSession) {
    ConfigData config;
    auto live = std::make_shared<LiveMatchSnapshot>();
    live->myPrimaryId = "fixture";
    live->sessionTotals.wins = 2;
    live->sessionMatchGuids = {"one", "two"};
    std::vector<SessionMatchSummary> recent = {
        {.matchGuid = "two", .win = true, .endedAtUnix = 3, .account = "fixture"},
        {.matchGuid = "one", .win = true, .endedAtUnix = 2, .account = "fixture"},
        {.matchGuid = "old", .win = true, .endedAtUnix = 1, .account = "fixture"}};
    live->finalizedSessionMatches = std::make_shared<const std::vector<SessionMatchSummary>>(
        std::vector<SessionMatchSummary>{recent[1], recent[0]});
    Streaming::SnapshotBuilder builder;
    builder.Observe(live, config);
    EXPECT_EQ(builder.Build(config, {}, "streak", "", false)["session"]["streak"], 2);
    EXPECT_EQ(builder.Build(config, recent, "session", "", false)["session"]["winRate"], 100.0);
}

TEST(StreamingSnapshotTest, LongStreakAndHistoryDoNotDependOnDatabasePersistence) {
    ConfigData config;
    auto live = std::make_shared<LiveMatchSnapshot>();
    live->myPrimaryId = "fixture";
    std::vector<SessionMatchSummary> outcomes;
    for (int i = 0; i < 35; ++i)
        outcomes.push_back({.matchGuid = std::to_string(i), .win = true, .endedAtUnix = i + 1, .account = "fixture"});
    live->finalizedSessionMatches = std::make_shared<const std::vector<SessionMatchSummary>>(outcomes);
    live->sessionTotals.wins = 35;
    Streaming::SnapshotBuilder builder;
    builder.Observe(live, config);
    EXPECT_EQ(builder.Build(config, {}, "streak", "", false)["session"]["streak"], 35);
    auto history = builder.Build(config, {}, "history", "", false)["history"];
    ASSERT_EQ(history.size(), 20u);
    EXPECT_EQ(history[0]["win"], true);
    EXPECT_NE(history[0]["id"], history[1]["id"]);
    config.motion_level = 0;
    const auto still = builder.Build(config, {}, "history", "", false);
    EXPECT_EQ(still["motion"], false);
    EXPECT_EQ(still["history"], history);
    auto updated = std::make_shared<LiveMatchSnapshot>(*live);
    outcomes.push_back({.matchGuid = "pending", .win = false, .pendingTrackerConfirmation = true, .endedAtUnix = 36, .account = "fixture"});
    updated->finalizedSessionMatches = std::make_shared<const std::vector<SessionMatchSummary>>(outcomes);
    builder.Observe(updated, config);
    EXPECT_EQ(builder.Build(config, {}, "streak", "", false)["session"]["streak"], 35);
    outcomes.back().pendingTrackerConfirmation = false;
    updated = std::make_shared<LiveMatchSnapshot>(*updated);
    updated->finalizedSessionMatches = std::make_shared<const std::vector<SessionMatchSummary>>(outcomes);
    builder.Observe(updated, config);
    EXPECT_EQ(builder.Build(config, {}, "streak", "", false)["session"]["streak"], -1);
    auto reset = std::make_shared<LiveMatchSnapshot>();
    reset->myPrimaryId = "fixture";
    builder.Observe(reset, config);
    EXPECT_EQ(builder.Build(config, {}, "streak", "", false)["session"]["streak"], 0);
}

TEST(StreamingSnapshotTest, TrainingAndReplayDoNotOverwriteRetainedMatch) {
    ConfigData config;
    auto live = std::make_shared<LiveMatchSnapshot>();
    live->myPrimaryId = "fixture";
    live->inMatch = true;
    live->playlistId = 11;
    live->score = {4, 1};
    live->currentMatch.goalsSelf = 3;
    live->roster.emplace("fixture", PlayerData{.primaryId = "fixture", .name = "Self", .team = 0});
    Streaming::SnapshotBuilder builder;
    builder.Observe(live, config);
    for (int mode : {6, 8, 9, 19, 24, 73}) {
        auto other = std::make_shared<LiveMatchSnapshot>();
        other->myPrimaryId = "fixture";
        other->inMatch = true;
        other->playlistId = mode;
        builder.Observe(other, config);
        const auto match = builder.Build(config, {}, "match", "follow", false)["match"];
        EXPECT_EQ(match["retained"], true);
        EXPECT_EQ(match["goals"], 3);
        EXPECT_TRUE(builder.Build(config, {}, "lobby", "follow", false)["lobby"].empty());
    }
    for (bool replay : {false, true}) {
        auto other = std::make_shared<LiveMatchSnapshot>();
        other->myPrimaryId = "fixture";
        other->inMatch = true;
        other->playlistId = 11;
        other->nonLiveReplayActive = replay;
        other->spectating = !replay;
        builder.Observe(other, config);
        EXPECT_EQ(builder.Build(config, {}, "match", "follow", false)["match"]["retained"], true);
        EXPECT_TRUE(builder.Build(config, {}, "lobby", "follow", false)["lobby"].empty());
    }
}

TEST(StreamingSnapshotTest, FlatFirstMatchIncludesGraphBaselineAndRankFormatting) {
    ConfigData config;
    config.use_roman_numerals = false;
    auto live = std::make_shared<LiveMatchSnapshot>();
    live->myPrimaryId = "fixture";
    live->inMatch = true;
    live->playlistId = 11;
    live->roster.emplace("fixture", PlayerData{.primaryId = "fixture", .name = "Self", .team = 0, .playlists = {{"2v2", 1672}}, .playlistTiers = {{"2v2", "Grand Champion II Div III"}}});
    LiveMatchStore store;
    LiveMatchStoreTestAccess::Update(store, [](MatchState& match) {
        match.mmrOwnerPrimaryId = "fixture";
        AddGraphFixtureMatch(match, "fixture", "2v2", "flat", 1672, 1, 0, 1672);
    });
    live->sessionGraph = store.GetSnapshot()->sessionGraph;
    Streaming::SnapshotBuilder builder;
    builder.Observe(live, config);
    EXPECT_EQ(builder.Build(config, {}, "graph", "follow", false)["graph"]["points"], nlohmann::json::array({1672, 1672}));
    EXPECT_EQ(builder.Build(config, {}, "rank", "follow", false)["rank"]["division"], "Division 3");
    EXPECT_EQ(builder.Build(config, {}, "lobby", "follow", false)["lobby"][0]["tier"], "GC2.D3");
    EXPECT_EQ(builder.Build(config, {}, "mmr", "follow", false)["session"]["startMmr"], 1672);
}

TEST(StreamingSnapshotTest, HiddenVoidedEstimateDoesNotAffectGraphOrRankFallback) {
    LiveMatchStore store;
    LiveMatchStoreTestAccess::Update(store, [](MatchState& match) {
        match.myPrimaryId = "fixture";
        match.mmrOwnerPrimaryId = "fixture";
        match.SeedGraphOpening("fixture", "2v2", {1200, GraphOpeningSource::Profile});
        match.RecordGraphSlot("fixture", "2v2", "voided", 0, MatchState::GraphProvisional{50, 1191});
    });
    ConfigData config;
    Streaming::SnapshotBuilder builder;
    builder.Observe(store.GetSnapshot(), config);
    const auto graph = builder.Build(config, {}, "graph", "2v2", false)["graph"];
    EXPECT_EQ(graph["points"], nlohmann::json::array({1200}));
    EXPECT_EQ(graph["baseline"], 1200);
    EXPECT_EQ(builder.Build(config, {}, "rank", "2v2", false)["rank"]["mmr"], 1200);
}

TEST(StreamingSnapshotTest, GraphOmitsHiddenEstimateBetweenVisibleMatches) {
    LiveMatchStore store;
    LiveMatchStoreTestAccess::Update(store, [](MatchState& match) {
        match.myPrimaryId = "fixture";
        match.mmrOwnerPrimaryId = "fixture";
        AddGraphFixtureMatch(match, "fixture", "2v2", "before", 1210, 1, 10, 1200);
        match.RecordGraphSlot("fixture", "2v2", "hidden", 0, MatchState::GraphProvisional{51, 1201});
        AddGraphFixtureMatch(match, "fixture", "2v2", "after", 1221, 2, 11);
    });
    ConfigData config;
    Streaming::SnapshotBuilder builder;
    builder.Observe(store.GetSnapshot(), config);
    const auto graph = builder.Build(config, {}, "graph", "2v2", false)["graph"];
    EXPECT_EQ(graph["points"], nlohmann::json::array({1200, 1210, 1221}));
}

TEST(StreamingSnapshotTest, UnidentifiedOutcomesDoNotLeakAcrossAccounts) {
    ConfigData config;
    config.last_primary_id = "fixture";
    auto live = std::make_shared<LiveMatchSnapshot>();
    live->finalizedSessionMatches = std::make_shared<const std::vector<SessionMatchSummary>>(
        std::vector<SessionMatchSummary>{
            {.matchGuid = "known", .win = true, .endedAtUnix = 1, .account = "fixture"},
            {.matchGuid = "unknown", .win = false, .endedAtUnix = 2}});
    Streaming::SnapshotBuilder builder;
    builder.Observe(live, config);
    EXPECT_EQ(builder.Build(config, {}, "streak", "", false)["session"]["streak"], 1);
    const auto recent = builder.Build(config, {}, "history", "", false)["history"];
    ASSERT_EQ(recent.size(), 1u);
    EXPECT_EQ(recent[0]["win"], true);
    auto switched = std::make_shared<LiveMatchSnapshot>(*live);
    switched->myPrimaryId = "other-account";
    builder.Observe(switched, config);
    EXPECT_TRUE(builder.Build(config, {}, "history", "", false)["history"].empty());
    EXPECT_EQ(builder.Build(config, {}, "streak", "", false)["session"]["streak"], 0);
}

TEST(StreamingSnapshotTest, ProRemovesTheMarkAndUnlocksTheChosenStyle) {
    ConfigData config;
    config.streaming_style = "broadcast";
    nlohmann::json free;
    Streaming::ApplyProPerks(free, config, false);
    EXPECT_EQ(free["brand"], true);
    EXPECT_EQ(free["style"], "default");
    nlohmann::json pro;
    Streaming::ApplyProPerks(pro, config, true);
    EXPECT_EQ(pro["brand"], false);
    EXPECT_EQ(pro["style"], "broadcast");
}

TEST(StreamingSnapshotTest, FailedProVerificationOffersRetryWithoutPurchase) {
    const EntitlementSnapshot error{.state = EntitlementSnapshot::State::Error, .offerEnabled = true};
    for (const auto& page : {SettingsPages::RenderPro(error, true), SettingsPages::RenderStreaming(ConfigData{}, 1, error, {"obs-design"})}) {
        EXPECT_NE(page.find("pro-refresh"), std::string::npos);
        EXPECT_EQ(page.find("pro-open-pricing"), std::string::npos);
        EXPECT_EQ(page.find("Not active"), std::string::npos);
    }
}

TEST(StreamingSnapshotTest, StylePickerFollowsPlanAndOffer) {
    ConfigData config;
    using State = EntitlementSnapshot::State;
    const auto proPage = SettingsPages::RenderStreaming(config, 1, {.state = State::Active}, {"obs-design"});
    EXPECT_NE(proPage.find("streaming_style"), std::string::npos);
    const auto offerPage = SettingsPages::RenderStreaming(config, 1, {.state = State::Inactive, .offerEnabled = true}, {"obs-design"});
    EXPECT_EQ(offerPage.find("streaming_style"), std::string::npos);
    EXPECT_NE(offerPage.find("pro-open-pricing"), std::string::npos);
    const auto plainPage = SettingsPages::RenderStreaming(config, 1, {.state = State::Inactive}, {"obs-design"});
    EXPECT_EQ(plainPage.find("streaming_style"), std::string::npos);
    EXPECT_EQ(plainPage.find("pro-open-pricing"), std::string::npos);
}
