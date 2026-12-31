#include "RmlUiControllerStateFixture.hpp"
#include "../LiveMatchStoreTestAccess.hpp"
#include "core/game/RankProgress.hpp"
#include "core/game/RankTiers.hpp"
#include <RmlUi/Core/ElementText.h>

namespace {
    ConfigData RankWidgetsConfig() {
        auto config = Config::Read();
        config.second_monitor_mode = true;
        config.dashboard_layout = DashboardLayout::DefaultLayout();
        config.second_monitor_show_roster = config.show_lobby_ranks_overlay = config.show_rank_progress = true;
        config.mmr_category = "best";
        config.auto_switch_mmr_category = false;
        config.rank_progress_mmr_category = "2v2";
        config.rank_progress_follow_current_playlist = false;
        config.LobbyRankColumn(MmrCategory::TwoVTwo) = true;
        return config;
    }

    std::string DirectText(Rml::Element* element) {
        if (element) {
            if (auto* text = dynamic_cast<Rml::ElementText*>(element->GetFirstChild())) return text->GetText();
        }
        return {};
    }

    Rml::ElementList Elements(Rml::Element* root, const char* selector) {
        Rml::ElementList elements;
        root->QuerySelectorAll(elements, selector);
        return elements;
    }

    Rml::Element* RosterRow(Rml::Element* root, std::string_view name) {
        const auto rows = Elements(root, "[data-live-widget='live-roster'] .player-row");
        const auto it = std::find_if(rows.begin(), rows.end(), [&](auto* row) {
            return DirectText(row->QuerySelector(".player-name-text")) == name;
        });
        return it != rows.end() ? *it : nullptr;
    }

    void SeedRankPlayer(UiState& state) {
        state.ui.SelectRosterCategory(MmrCategory::Best, 0);
        LiveMatchStoreTestAccess::Update(*state.liveMatch, [](MatchState& match) {
            match.myPrimaryId = kSelfId;
            PlayerData player;
            player.primaryId = kSelfId;
            player.name = "Ranked Player";
            player.team = 0;
            player.mmr = 1114;
            player.fetched = true;
            player.rankTier = "Champion I Div II";
            player.playlists["2v2"] = 1114;
            player.playlistTiers["2v2"] = player.rankTier;
            match.roster[kSelfId] = std::move(player);
        });
    }
}

TEST_F(RmlUiControllerStateTest, HeadlessUpdateHandlesEmptyAndMalformedRoster) {
    auto state = std::make_shared<UiState>();
    RmlUiController controller(state, nullptr);

    ConfigData config = Config::Read();
    state->SetOverlayVisible(true);
    EXPECT_NO_THROW(controller.Update(config));

    LiveMatchStoreTestAccess::Update(*state->liveMatch, [](MatchState& ms) {
        ms.inMatch = true;
        ms.myPrimaryId = "steam|111";

        PlayerData local;
        local.primaryId = "steam|111";
        local.name = "\x80\x81\x82\xFE\xFF";
        local.team = 0;
        local.mmr = 1200;
        ms.roster[local.primaryId] = local;

        PlayerData opponent;
        opponent.primaryId = "epic|222";
        opponent.name = "Player\xC0\xAF\xE0\x80";
        opponent.team = 1;
        opponent.mmr = 1100;
        ms.roster[opponent.primaryId] = opponent;
    });

    EXPECT_NO_THROW(controller.Update(config));
}

TEST_F(RmlUiControllerStateTest, RosterStreaksFollowTheMatchInsteadOfTheDisplayedRank) {
    WarpDevice warp;
    ASSERT_TRUE(warp.Create(1280, 900));
    auto state = std::make_shared<UiState>();
    SeedRankPlayer(*state);
    LiveMatchStoreTestAccess::Update(*state->liveMatch, [](MatchState& match) {
        match.inMatch = true;
        match.playlistId = 13;
        match.roster.at(kSelfId).playlistStreaks = {{"2v2", -2}, {"3v3", 3}};
        auto& other = match.roster["Epic|other"];
        other.primaryId = "Epic|other";
        other.name = "Opponent";
        other.team = 1;
        other.playlistStreaks["3v3"] = -4;
    });
    auto config = RankWidgetsConfig();
    config.show_player_streaks = true;
    RmlUiController controller(state, nullptr);
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1280, 900, 1.0f));
    const auto refresh = [&] {
        controller.Update(config);
        controller.Render();
    };
    const auto streak = [&](const char* name) {
        auto* row = RosterRow(DashboardRoot(controller), name);
        auto* label = row ? row->QuerySelector(".player-streak") : nullptr;
        return label && label->IsVisible(true) ? DirectText(label) : std::string{};
    };
    refresh();
    EXPECT_EQ(streak("Ranked Player"), "W3");
    EXPECT_EQ(streak("Opponent"), "L4");
    config.show_player_streaks = false;
    refresh();
    EXPECT_TRUE(streak("Ranked Player").empty());
    EXPECT_TRUE(streak("Opponent").empty());
    config.show_player_streaks = true;
    LiveMatchStoreTestAccess::Update(*state->liveMatch, [](MatchState& match) { match.playlistId = 11; });
    refresh();
    EXPECT_EQ(streak("Ranked Player"), "L2");
    EXPECT_TRUE(streak("Opponent").empty());
    LiveMatchStoreTestAccess::Update(*state->liveMatch, [](MatchState& match) { match.playlistId = -1; });
    refresh();
    EXPECT_TRUE(streak("Ranked Player").empty());
}

TEST_F(RmlUiControllerStateTest, RosterWaitsOnceUntilBothTeamsHavePlayers) {
    WarpDevice warp;
    if (!warp.Create(1200, 900)) GTEST_SKIP() << "WARP not available.";
    auto state = std::make_shared<UiState>();
    const auto config = RankWidgetsConfig();
    RmlUiController controller(state, nullptr);
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1200, 900, 1.0f));
    controller.Update(config);
    auto* context = RmlContext(controller);
    context->Update();
    auto* roster = DashboardRoot(controller)->QuerySelector("[data-live-widget='live-roster']");
    ASSERT_NE(roster, nullptr);
    const auto visibleCount = [&](const char* selector) {
        const auto items = Elements(roster, selector);
        return std::count_if(items.begin(), items.end(), [](auto* element) { return element->IsVisible(true); });
    };
    EXPECT_EQ(visibleCount(".muted"), 1);
    EXPECT_EQ(visibleCount(".team-header"), 0);

    SeedRankPlayer(*state);
    controller.Update(config, false);
    context->Update();
    EXPECT_EQ(visibleCount(".team-header"), 2);
    EXPECT_EQ(visibleCount(".team-block .muted"), 1);
    EXPECT_EQ(visibleCount(".muted"), 1);

    LiveMatchStoreTestAccess::Update(*state->liveMatch, [](MatchState& match) {
        match.roster["Epic|other"] = PlayerData{.primaryId = "Epic|other", .name = "Opponent", .team = 1};
    });
    controller.Update(config, false);
    context->Update();
    EXPECT_EQ(visibleCount(".muted"), 0);
    EXPECT_EQ(visibleCount(".player-name-text"), 2);
}

TEST_F(RmlUiControllerStateTest, RosterTeamColorSurvivesMenusAndFreeplayUntilTeamChanges) {
    WarpDevice warp;
    if (!warp.Create(1200, 900)) GTEST_SKIP() << "WARP not available.";
    auto state = std::make_shared<UiState>();
    LiveMatchStoreTestAccess::Update(*state->liveMatch, [](MatchState& match) { match.myPrimaryId = "Steam|1"; });
    auto config = RankWidgetsConfig();
    config.ResetThemeColors();
    config.compact_dashboard = false;
    config.raised_cards = true;
    RmlUiController controller(state, nullptr);
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1200, 900, 1.0f));
    controller.Update(config);
    const auto apply = [&](const char* event, const char* data) {
        const auto parsed = TelemetryEvents::ParseEventFromJson(event, data);
        ASSERT_TRUE(parsed) << event;
        LiveMatchStoreTestAccess::ApplyEvent(*state->liveMatch, *parsed, MakeReducerContext());
        controller.Update(config, false);
        RmlContext(controller)->Update();
    };
    const auto expectTeam = [&](const char* step, const char* css, Rml::Colourb color) {
        SCOPED_TRACE(step);
        controller.Render();
        auto* row = RosterRow(DashboardRoot(controller), "Local");
        ASSERT_NE(row, nullptr);
        auto* team = row->Closest(css);
        ASSERT_NE(team, nullptr);
        auto* label = team->QuerySelector(".team-header .value");
        ASSERT_NE(label, nullptr);
        EXPECT_TRUE(label->IsVisible(true));
        EXPECT_EQ(label->GetProperty<Rml::Colourb>("color"), color);

        // Sample the row padding, clear of the team border and rank art.
        RmlCapture::Image pixel;
        std::string error;
        ASSERT_TRUE(RmlCapture::ReadBoundRenderTargetRegion(warp.context.Get(), static_cast<int>(row->GetAbsoluteLeft() + 5),
                                                            static_cast<int>(row->GetAbsoluteTop() + row->GetOffsetHeight() / 2),
                                                            1, 1, 0.f, pixel, error))
            << error;
        if (color.blue > color.red)
            EXPECT_GT(pixel.bgra[0], pixel.bgra[2]);
        else
            EXPECT_GT(pixel.bgra[2], pixel.bgra[0]);
    };
    const Rml::Colourb blue(74, 150, 255), orange(255, 150, 62);

    apply("MatchCreated", R"({"MatchGuid":"tint-1"})");
    apply("UpdateState", R"({"MatchGuid":"tint-1","Game":{"Arena":"Stadium_P","PlaylistId":11,"bSpectator":false},"Players":[{"PrimaryId":"Steam|1","Name":"Local","TeamNum":1,"Boost":30},{"PrimaryId":"Steam|2","Name":"Rival","TeamNum":0}]})");
    expectTeam("match", ".team-block.orange", orange);
    apply("MatchDestroyed", R"({"MatchGuid":"tint-1"})");
    ASSERT_FALSE(state->liveMatch->GetSnapshot()->inMatch);
    expectTeam("menu", ".team-block.orange", orange);
    apply("UpdateState", R"({"Game":{"Arena":"Park_P","bSpectator":false},"Players":[{"PrimaryId":"Steam|1","Name":"Local","TeamNum":1,"Boost":100}]})");
    expectTeam("freeplay", ".team-block.orange", orange);
    apply("UpdateState", R"({"Game":{"Arena":"Park_P","bSpectator":false},"Players":[{"PrimaryId":"Steam|1","Name":"Local","TeamNum":0,"Boost":100}]})");
    expectTeam("team change", ".team-block.blue", blue);
    config.raised_cards = false;
    controller.Update(config, true);
    expectTeam("flat cards", ".team-block.blue", blue);
}

TEST_F(RmlUiControllerStateTest, RosterKeepsLegacyPlatformLabelsAndBotsNonClickable) {
    WarpDevice warp;
    if (!warp.Create(1200, 900)) GTEST_SKIP() << "WARP not available.";
    auto state = std::make_shared<UiState>();
    LiveMatchStoreTestAccess::Update(*state->liveMatch, [](MatchState& ms) {
        PlayerData bot;
        bot.primaryId = "Unknown|Bot_01";
        bot.name = "Merlin";
        bot.team = 0;
        bot.fetched = true;
        ms.roster[bot.primaryId] = bot;
    });

    RmlUiController controller(state, nullptr);
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1200, 900, 1.0f));
    controller.Update(RankWidgetsConfig());
    RmlContext(controller)->Update();
    auto* row = RosterRow(DashboardRoot(controller), "Merlin");
    ASSERT_NE(row, nullptr);
    EXPECT_EQ(DirectText(row->QuerySelector(".player-meta .platform")), "BOT");
    EXPECT_EQ(row->QuerySelector("[data-action='player-profile-open']"), nullptr);
}

TEST_F(RmlUiControllerStateTest, ClickingAPlayerOpensTheirRankHistory) {
    WarpDevice warp;
    if (!warp.Create(1200, 900)) GTEST_SKIP() << "WARP not available.";
    auto state = std::make_shared<UiState>();
    LiveMatchStoreTestAccess::Update(*state->liveMatch, [](MatchState& ms) {
        PlayerData player;
        player.primaryId = "Steam|76561198000000007";
        player.name = "Zylo";
        player.team = 0;
        player.fetched = true;
        player.playlists["2v2"] = 1108;
        player.playlistTiers["2v2"] = "Champion I Div III";
        ms.roster[player.primaryId] = player;
    });
    RmlUiController controller(state, nullptr);
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1200, 900, 1.0f));
    controller.Update(RankWidgetsConfig());
    RmlContext(controller)->Update();
    auto* row = RosterRow(DashboardRoot(controller), "Zylo");
    ASSERT_NE(row, nullptr);
    auto* name = row->QuerySelector("[data-action='player-profile-open']");
    ASSERT_NE(name, nullptr);
    Click(controller, name);
    controller.Update(RankWidgetsConfig());
    RmlContext(controller)->Update();

    ASSERT_TRUE(ProfileVisible(controller));
    EXPECT_TRUE(controller.WantsInteraction());
    ASSERT_EQ(ProfileModel(controller).Cards().size(), 1u);
    EXPECT_EQ(ProfileModel(controller).Cards()[0].mmr, "1108");
    auto* tracker = ProfileDocument(controller)->QuerySelector("[data-action='open-player-tracker']");
    ASSERT_NE(tracker, nullptr);
    EXPECT_EQ(tracker->GetAttribute<Rml::String>("data-url", ""),
              "https://rocketleague.tracker.network/rocket-league/profile/steam/76561198000000007/overview");
    EXPECT_NE(ProfileDocument(controller)->QuerySelector(".rank-chart-column"), nullptr);

    EXPECT_TRUE(controller.ProcessWindowMessage(nullptr, WM_KEYDOWN, VK_ESCAPE, 0));
    EXPECT_FALSE(ProfileVisible(controller));
}

TEST_F(RmlUiControllerStateTest, RosterSeparatesUnloadedFirstMeetingAndBothEncounterRecords) {
    WarpDevice warp;
    if (!warp.Create(1200, 900)) GTEST_SKIP() << "WARP not available.";
    auto state = std::make_shared<UiState>();
    LiveMatchStoreTestAccess::Update(*state->liveMatch, [](MatchState& ms) {
        ms.myPrimaryId = "Steam|self";

        const auto add = [&](const std::string& id, const std::string& name, bool loaded, int ww, int lw, int wa, int la) {
            PlayerData p;
            p.primaryId = id;
            p.name = name;
            p.team = 0;
            p.fetched = true;
            p.hasLifetimeData = loaded;
            p.lifetimeWinsWith = ww;
            p.lifetimeLossesWith = lw;
            p.lifetimeWinsAgainst = wa;
            p.lifetimeLossesAgainst = la;
            ms.roster[id] = p;
        };
        add("Steam|self", "Self", false, 0, 0, 0, 0);
        add("Epic|pending", "StillLoading", false, 0, 0, 0, 0);
        add("Epic|new", "FirstEncounter", true, 0, 0, 0, 0);
        add("Epic|both", "BothSides", true, 5, 3, 4, 2);
        add("Epic|undecided", "PendingRematch", true, 0, 0, 0, 0);
        ms.roster.at("Epic|undecided").lifetimeUndecided = 1;
    });

    RmlUiController controller(state, nullptr);
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1200, 900, 1.0f));
    controller.Update(RankWidgetsConfig());
    RmlContext(controller)->Update();
    auto* dashboard = DashboardRoot(controller);
    auto* pending = RosterRow(dashboard, "StillLoading");
    auto* first = RosterRow(dashboard, "FirstEncounter");
    auto* both = RosterRow(dashboard, "BothSides");
    ASSERT_NE(pending, nullptr);
    ASSERT_NE(first, nullptr);
    ASSERT_NE(both, nullptr);
    const auto firstMeeting = [](Rml::Element* row) {
        for (auto* badge : Elements(row, ".player-flags .badge"))
            if (badge->IsVisible() && DirectText(badge) == "NEW") return badge;
        return static_cast<Rml::Element*>(nullptr);
    };
    EXPECT_EQ(firstMeeting(pending), nullptr);
    EXPECT_NE(firstMeeting(first), nullptr);
    EXPECT_EQ(firstMeeting(both), nullptr);
    auto* rematch = RosterRow(dashboard, "PendingRematch");
    ASSERT_NE(rematch, nullptr);
    EXPECT_EQ(firstMeeting(rematch), nullptr);
    const auto encounters = Elements(both, ".encounter");
    ASSERT_EQ(encounters.size(), 2u);
    EXPECT_EQ(DirectText(encounters[0]), "with 5-3");
    EXPECT_EQ(DirectText(encounters[1]), "vs 4-2");
    EXPECT_EQ(DirectText(encounters[0]->QuerySelector(".tooltip-bubble")), "As teammates: 8 matches · 5W 3L · 63%");
    EXPECT_EQ(DirectText(encounters[1]->QuerySelector(".tooltip-bubble")), "As opponents: 6 matches · 4W 2L · 67%");
}

TEST_F(RmlUiControllerStateTest, DashboardKeepsRatingsAlignedBesidePlayerHistoryAt720p) {
    WarpDevice warp;
    if (!warp.Create(1280, 720)) GTEST_SKIP() << "WARP not available.";
    auto state = std::make_shared<UiState>();
    SeedRankPlayer(*state);
    LiveMatchStoreTestAccess::Update(*state->liveMatch, [](MatchState& match) {
        PlayerData mate;
        mate.primaryId = "Epic|teammate";
        mate.name = "LongNameWithNoSpaces";
        mate.team = 0;
        mate.fetched = true;
        mate.mmr = mate.playlists["2v2"] = 987;
        mate.playlistMatches["2v2"] = 159;
        mate.totalWins = 4260;
        mate.hasLifetimeData = true;
        mate.lifetimeWinsWith = 12;
        mate.lifetimeLossesWith = 8;
        mate.lifetimeWinsAgainst = 6;
        mate.lifetimeLossesAgainst = 2;
        match.roster[mate.primaryId] = mate;
        match.roster["Epic|other"] = PlayerData{.primaryId = "Epic|other", .name = "Opponent", .team = 1};
    });
    auto config = RankWidgetsConfig();
    config.use_rank_icons = true;
    config.show_account_wins_overlay = true;
    config.compact_dashboard = true;
    RmlUiController controller(state, nullptr);
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1280, 720, 1.0f));
    controller.Update(config);
    controller.Render();

    auto* dashboard = DashboardRoot(controller);
    auto* self = RosterRow(dashboard, "Ranked Player");
    auto* mate = RosterRow(dashboard, "LongNameWithNoSpaces");
    auto* other = RosterRow(dashboard, "Opponent");
    ASSERT_NE(self, nullptr);
    ASSERT_NE(mate, nullptr);
    ASSERT_NE(other, nullptr);
    EXPECT_GT(other->GetAbsoluteLeft(), self->GetAbsoluteLeft());
    auto* myRating = self->QuerySelector(".chip-mmr");
    auto* rating = mate->QuerySelector(".chip-mmr");
    ASSERT_NE(myRating, nullptr);
    ASSERT_NE(rating, nullptr);
    EXPECT_EQ(DirectText(rating), "987");
    auto* platform = mate->QuerySelector(".player-meta .platform");
    ASSERT_NE(platform, nullptr);
    EXPECT_EQ(platform->GetProperty<Rml::Colourb>("background-color").alpha, 0);
    auto* crest = mate->QuerySelector(".player-crest");
    auto* name = mate->QuerySelector(".player-name-text");
    auto* records = mate->QuerySelector(".player-records");
    ASSERT_NE(crest, nullptr);
    ASSERT_NE(name, nullptr);
    ASSERT_NE(records, nullptr);
    EXPECT_GE(name->GetAbsoluteLeft() - crest->GetAbsoluteLeft() - crest->GetOffsetWidth(), 10);
    EXPECT_LE(name->GetAbsoluteLeft() + name->GetOffsetWidth(), records->GetAbsoluteLeft());
    EXPECT_LT(records->GetAbsoluteLeft() + records->GetOffsetWidth(), rating->GetAbsoluteLeft());
    EXPECT_NEAR(rating->GetAbsoluteLeft() + rating->GetOffsetWidth(), myRating->GetAbsoluteLeft() + myRating->GetOffsetWidth(), 1.0f);
    const auto encounters = Elements(mate, ".encounter");
    ASSERT_EQ(encounters.size(), 2u);
    const auto counts = Elements(mate, ".player-count");
    ASSERT_EQ(counts.size(), 2u);
    EXPECT_EQ(DirectText(counts[0]), "159 matches");
    EXPECT_EQ(DirectText(counts[1]), "4260 wins");
    auto* countLine = mate->QuerySelector(".player-counts");
    ASSERT_NE(countLine, nullptr);
    EXPECT_GE(counts[1]->GetAbsoluteTop(), countLine->GetAbsoluteTop() + countLine->GetOffsetHeight());
    EXPECT_FLOAT_EQ(mate->GetOffsetHeight(), self->GetOffsetHeight());
    for (auto* field : {name, counts[0], encounters[0], encounters[1]}) {
        EXPECT_TRUE(field->IsVisible(true));
        EXPECT_LE(field->GetAbsoluteLeft() + field->GetOffsetWidth(), rating->GetAbsoluteLeft() + 1.0f);
        EXPECT_LE(field->GetAbsoluteTop() + field->GetOffsetHeight(), mate->GetAbsoluteTop() + mate->GetOffsetHeight() + 1.0f);
    }

    config.compact_dashboard = false;
    controller.Update(config, true);
    controller.Render();
    mate = RosterRow(dashboard, "LongNameWithNoSpaces");
    ASSERT_NE(mate, nullptr);
    rating = mate->QuerySelector(".chip-mmr");
    ASSERT_NE(rating, nullptr);
    const auto expandedCounts = Elements(mate, ".player-count");
    ASSERT_EQ(expandedCounts.size(), 2u);
    for (auto* field : expandedCounts) {
        EXPECT_LE(field->GetAbsoluteLeft() + field->GetOffsetWidth(), rating->GetAbsoluteLeft());
        EXPECT_LE(field->GetAbsoluteTop() + field->GetOffsetHeight(), mate->GetAbsoluteTop() + mate->GetOffsetHeight() + 1.f);
    }
}

TEST_F(RmlUiControllerStateTest, RosterSortFallsBackToBestMmrWhenSelectedPlaylistIsMissing) {
    WarpDevice warp;
    if (!warp.Create(1200, 900)) GTEST_SKIP() << "WARP not available.";
    auto state = std::make_shared<UiState>();
    state->ui.SelectRosterCategory(MmrCategory::TwoVTwo, 0);
    {
        LiveMatchStoreTestAccess::Update(*state->liveMatch, [](MatchState& ms) {
            PlayerData fallback;
            fallback.primaryId = "Unknown|Fallback";
            fallback.name = "FallbackHigh";
            fallback.team = 0;
            fallback.mmr = 1500;
            fallback.fetched = true;
            ms.roster[fallback.primaryId] = fallback;

            PlayerData selected;
            selected.primaryId = "Steam|123";
            selected.name = "SelectedLow";
            selected.team = 0;
            selected.mmr = 1200;
            selected.playlists["2v2"] = 1200;
            selected.playlistTiers["2v2"] = "Champion I Division I";
            selected.fetched = true;
            ms.roster[selected.primaryId] = selected;
        });
    }

    RmlUiController controller(state, nullptr);
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1200, 900, 1.0f));
    controller.Update(RankWidgetsConfig());
    RmlContext(controller)->Update();
    const auto names = Elements(DashboardRoot(controller), "[data-live-widget='live-roster'] .player-name-text");
    ASSERT_EQ(names.size(), 2u);
    EXPECT_EQ(DirectText(names[0]), "FallbackHigh");
    EXPECT_EQ(DirectText(names[1]), "SelectedLow");
}

TEST_F(RmlUiControllerStateTest, LobbyRanksKeepsEnabledPlaylistColumnHeaders) {
    WarpDevice warp;
    if (!warp.Create(1200, 900)) GTEST_SKIP() << "WARP not available.";
    auto state = std::make_shared<UiState>();
    auto config = RankWidgetsConfig();
    config.LobbyRankColumn(MmrCategory::OneVOne) = true;
    config.LobbyRankColumn(MmrCategory::TwoVTwo) = true;
    config.LobbyRankColumn(MmrCategory::ThreeVThree) = false;
    config.LobbyRankColumn(MmrCategory::Casual) = true;
    config.LobbyRankColumn(MmrCategory::Tourny) = true;
    config.show_extra_playlists = false;

    RmlUiController controller(state, nullptr);
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1200, 900, 1.0f));
    controller.Update(config);
    RmlContext(controller)->Update();
    const auto headings = Elements(DashboardRoot(controller), ".lobby-rank-header .lobby-rank-heading");
    std::vector<std::string> names;
    for (auto* heading : headings)
        names.push_back(DirectText(heading));
    EXPECT_EQ(names, (std::vector<std::string>{"Name", "1v1", "2v2", "Casual", "Tourney"}));
}

TEST_F(RmlUiControllerStateTest, LobbyRanksKeepsSelectedColumnsWhenOnlyThreeRatingsAreAvailable) {
    WarpDevice warp;
    if (!warp.Create(1568, 886)) GTEST_SKIP() << "WARP not available.";
    auto state = std::make_shared<UiState>();
    SeedRankPlayer(*state);
    LiveMatchStoreTestAccess::Update(*state->liveMatch, [](MatchState& match) {
        auto& player = match.roster.at(kSelfId);
        player.playlists = {{"1v1", 723}, {"2v2", 1170}, {"casual", 1225}};
    });
    auto config = RankWidgetsConfig();
    config.enable_mmr_tracking = true;
    config.use_rank_icons = true;
    config.motion_level = 0;
    config.show_extra_playlists = false;
    config.lobby_rank_columns.fill(false);
    for (const auto mode : {MmrCategory::OneVOne, MmrCategory::TwoVTwo, MmrCategory::ThreeVThree, MmrCategory::Casual, MmrCategory::Tourny})
        config.LobbyRankColumn(mode) = true;

    Config::Update([&](ConfigData& c) { c = config; }, false);
    RmlUiController controller(state, nullptr);
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1568, 886, 1.f));
    controller.Update(config);
    controller.Render();
    auto* dashboard = DashboardRoot(controller);
    std::vector<std::string> headings;
    for (auto* heading : Elements(dashboard, ".lobby-rank-header .lobby-rank-heading"))
        headings.push_back(DirectText(heading));
    EXPECT_EQ(headings, (std::vector<std::string>{"Name", "1v1", "2v2", "3v3", "Casual", "Tourney"}));
    const auto cells = Elements(dashboard, ".lobby-rank-value");
    ASSERT_EQ(cells.size(), 5u);
    EXPECT_EQ(DirectText(cells[0]->QuerySelector("span.mono")), "723");
    EXPECT_EQ(DirectText(cells[1]->QuerySelector("span.mono")), "1170");
    EXPECT_EQ(DirectText(cells[2]->GetLastChild()), "–");
    EXPECT_EQ(DirectText(cells[3]->QuerySelector("span.mono")), "1225");
    EXPECT_EQ(DirectText(cells[4]->GetLastChild()), "–");

    state->ui.showMenu = true;
    SetSettingsPage(controller, 7);
    const auto refresh = [&] {
        controller.Update(Config::Read(), true, Config::Revision());
        controller.Render();
    };
    refresh();
    auto* settings = SettingsRoot(controller);
    const auto openTab = [&](SettingsPages::StatGroup group) {
        auto* tab = settings->QuerySelector("[data-action='stats-group'][data-group='" + std::to_string(static_cast<int>(group)) + "']");
        ASSERT_NE(tab, nullptr);
        tab->Click();
        refresh();
    };
    const auto toggle = [&](const char* key) {
        auto* input = settings->QuerySelector(std::string("[data-setting='") + key + "']");
        ASSERT_NE(input, nullptr);
        input->Click();
        refresh();
    };
    ASSERT_NO_FATAL_FAILURE(openTab(SettingsPages::StatGroup::Ranks));
    EXPECT_EQ(settings->QuerySelector("[data-setting='use_rank_icons']"), nullptr);
    CaptureKickoffView(warp, controller, "settings-lobby-columns.png");
    ASSERT_NO_FATAL_FAILURE(toggle("show_lobby_rank_3v3"));
    EXPECT_EQ(Elements(dashboard, ".lobby-rank-value").size(), 4u);
    ASSERT_NE(dashboard->QuerySelector(".player-crest"), nullptr);
    EXPECT_TRUE(dashboard->QuerySelector(".player-crest")->IsVisible(true));
    ASSERT_NO_FATAL_FAILURE(toggle("show_lobby_rank_3v3"));
    ASSERT_NO_FATAL_FAILURE(openTab(SettingsPages::StatGroup::Roster));
    EXPECT_EQ(settings->QuerySelector("[data-setting='show_lobby_rank_3v3']"), nullptr);
    CaptureKickoffView(warp, controller, "settings-live-roster.png");
    const bool streaks = Config::Read().show_player_streaks;
    ASSERT_NO_FATAL_FAILURE(toggle("show_player_streaks"));
    EXPECT_EQ(Config::Read().show_player_streaks, !streaks);
    ASSERT_NO_FATAL_FAILURE(toggle("use_rank_icons"));
    ASSERT_NE(dashboard->QuerySelector(".player-crest"), nullptr);
    EXPECT_FALSE(dashboard->QuerySelector(".player-crest")->IsVisible(true));
    EXPECT_EQ(Elements(dashboard, ".lobby-rank-value").size(), 5u);
}

TEST_F(RmlUiControllerStateTest, LobbyRanksKeepsEnabledPlaylistsThroughoutLoading) {
    WarpDevice warp;
    if (!warp.Create(1200, 900)) GTEST_SKIP() << "WARP not available.";
    auto state = std::make_shared<UiState>();
    SeedRankPlayer(*state);
    LiveMatchStoreTestAccess::Update(*state->liveMatch, [](MatchState& match) {
        PlayerData rival;
        rival.primaryId = kRivalId;
        rival.name = "Rival";
        rival.team = 1;
        match.roster[kRivalId] = std::move(rival);
    });
    auto config = RankWidgetsConfig();
    config.show_extra_playlists = false;
    config.lobby_rank_columns.fill(false);
    config.LobbyRankColumn(MmrCategory::OneVOne) = true;
    config.LobbyRankColumn(MmrCategory::TwoVTwo) = true;
    config.LobbyRankColumn(MmrCategory::ThreeVThree) = true;
    RmlUiController controller(state, nullptr);
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1200, 900, 1.0f));
    const auto headings = [&] {
        controller.Update(config);
        RmlContext(controller)->Update();
        std::vector<std::string> names;
        for (auto* heading : Elements(DashboardRoot(controller), ".lobby-rank-header .lobby-rank-heading"))
            names.push_back(DirectText(heading));
        return names;
    };
    EXPECT_EQ(headings(), (std::vector<std::string>{"Name", "1v1", "2v2", "3v3"}));

    LiveMatchStoreTestAccess::Update(*state->liveMatch, [](MatchState& match) {
        auto& rival = match.roster.at(kRivalId);
        rival.fetched = true;
        rival.playlists["3v3"] = 900;
    });
    EXPECT_EQ(headings(), (std::vector<std::string>{"Name", "1v1", "2v2", "3v3"}));

    LiveMatchStoreTestAccess::Update(*state->liveMatch, [](MatchState& match) {
        for (auto& [_, player] : match.roster)
            player.playlists.clear();
    });
    EXPECT_EQ(headings(), (std::vector<std::string>{"Name", "1v1", "2v2", "3v3"}));
}

TEST_F(RmlUiControllerStateTest, RankWidgetsExplainMissingRankSourceUntilOneIsEnabled) {
    WarpDevice warp;
    if (!warp.Create(1200, 900)) GTEST_SKIP() << "WARP not available.";
    auto state = std::make_shared<UiState>();
    {
        LiveMatchStoreTestAccess::Update(*state->liveMatch, [](MatchState& ms) {
            PlayerData player;
            player.primaryId = "Epic|unranked";
            player.name = "NoSource";
            player.team = 0;
            ms.roster[player.primaryId] = player;
        });
    }
    auto config = RankWidgetsConfig();
    config.use_rank_icons = false;
    config.enable_mmr_tracking = false;
    config.custom_api_enabled = true;

    RmlUiController controller(state, nullptr);
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1200, 900, 1.0f));
    controller.Update(config);
    RmlContext(controller)->Update();
    auto* dashboard = DashboardRoot(controller);
    auto* roster = dashboard->QuerySelector("[data-live-widget='live-roster']");
    auto* lobby = dashboard->QuerySelector("[data-live-widget='lobby-ranks']");
    ASSERT_NE(roster, nullptr);
    ASSERT_NE(lobby, nullptr);
    const auto hints = Elements(dashboard, ".rank-source-hint");
    ASSERT_EQ(hints.size(), 1u);
    EXPECT_TRUE(hints.front()->IsVisible(true));
    EXPECT_NE(hints.front()->QuerySelector("[data-action='open-rank-settings']"), nullptr);
    auto* chip = roster->QuerySelector(".chip-mmr");
    ASSERT_NE(chip, nullptr);
    EXPECT_FALSE(chip->IsVisible(true));
    EXPECT_EQ(DirectText(lobby->QuerySelector(".tooltip-bubble")), "");

    auto lobbyOnly = config;
    for (auto& placement : lobbyOnly.dashboard_layout.widgets)
        if (placement.id != DashboardLayout::WidgetId::LobbyRanks) placement.enabled = false;
    controller.Update(lobbyOnly);
    RmlContext(controller)->Update();
    auto* setup = dashboard->QuerySelector("[data-live-widget='lobby-ranks'] [data-action='open-rank-settings']");
    ASSERT_NE(setup, nullptr);
    EXPECT_TRUE(setup->IsVisible(true));

    config.second_monitor_mode = false;
    config.overlay_layout = OverlayLayout::DefaultOverlayLayout();
    state->ui.showMenu = true;
    controller.Update(config);
    RmlContext(controller)->Update();
    auto* overlayHint = OverlayRoot(controller)->QuerySelector("[data-live-widget='live-roster'] .rank-source-hint");
    ASSERT_NE(overlayHint, nullptr);
    EXPECT_TRUE(overlayHint->IsVisible());
    EXPECT_EQ(overlayHint->QuerySelector("button"), nullptr);
    const auto overlayHints = Elements(OverlayRoot(controller), ".rank-source-hint");
    EXPECT_EQ(std::count_if(overlayHints.begin(), overlayHints.end(), [](auto* hint) { return hint->IsVisible(true); }), 1);
    config.overlay_layout.disabledWidgets.push_back(DashboardLayout::WidgetId::LiveRoster);
    controller.Update(config);
    RmlContext(controller)->Update();
    auto* lobbyHint = OverlayRoot(controller)->QuerySelector("[data-live-widget='lobby-ranks'] .rank-source-hint");
    ASSERT_NE(lobbyHint, nullptr);
    EXPECT_TRUE(lobbyHint->IsVisible(true));

    config.second_monitor_mode = true;
    config.enable_mmr_tracking = true;
    state->ui.showMenu = false;
    controller.Update(config);
    RmlContext(controller)->Update();
    auto* hint = dashboard->QuerySelector(".rank-source-hint");
    ASSERT_NE(hint, nullptr);
    EXPECT_FALSE(hint->IsVisible());
    EXPECT_EQ(DirectText(dashboard->QuerySelector(".lobby-rank-cell .tooltip-bubble")), "Fetching rank...");
}

TEST_F(RmlUiControllerStateTest, RosterBestUsesUnderlyingPlaylistMatchCountWhenSyntheticBestIsMissing) {
    WarpDevice warp;
    if (!warp.Create(1200, 900)) GTEST_SKIP() << "WARP not available.";
    auto state = std::make_shared<UiState>();
    state->ui.SelectRosterCategory(MmrCategory::Best, 0);
    {
        LiveMatchStoreTestAccess::Update(*state->liveMatch, [](MatchState& ms) {
            PlayerData player;
            player.primaryId = "Epic|test1";
            player.name = "TestPlayer";
            player.team = 0;
            player.mmr = 1250;
            player.rankTier = "Diamond II Div III";
            player.playlists["2v2"] = 1250;
            player.playlistTiers["2v2"] = "Diamond II Div III";
            player.playlistMatches["2v2"] = 45;
            player.fetched = true;
            ms.roster[player.primaryId] = player;
        });
    }

    RmlUiController controller(state, nullptr);
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1200, 900, 1.0f));
    controller.Update(RankWidgetsConfig());
    RmlContext(controller)->Update();
    auto* dashboard = DashboardRoot(controller);
    auto* row = RosterRow(dashboard, "TestPlayer");
    ASSERT_NE(row, nullptr);
    const auto chips = Elements(row, ".chip");
    EXPECT_TRUE(std::any_of(chips.begin(), chips.end(), [](auto* chip) { return DirectText(chip) == "45 matches"; }));
    const auto matches = Elements(dashboard, ".lobby-rank-matches");
    EXPECT_TRUE(std::any_of(matches.begin(), matches.end(), [](auto* cell) { return DirectText(cell) == "(45)"; }));
}

TEST_F(RmlUiControllerStateTest, RosterBestComparesRanksAcrossVisiblePlaylists) {
    WarpDevice warp;
    if (!warp.Create(1200, 900)) GTEST_SKIP() << "WARP not available.";
    auto state = std::make_shared<UiState>();
    state->ui.SelectRosterCategory(MmrCategory::Best, 0);
    LiveMatchStoreTestAccess::Update(*state->liveMatch, [](MatchState& ms) {
        const auto add = [&](const char* id, const char* name, const char* extra, int extraMmr, const char* extraTier) {
            PlayerData player;
            player.primaryId = id;
            player.name = name;
            player.team = 0;
            player.mmr = 1000;
            player.rankTier = "Diamond III Div I";
            player.playlists = {{"2v2", 1000}, {extra, extraMmr}, {"best", 1000}};
            player.playlistTiers = {{"2v2", "Diamond III Div I"}, {extra, extraTier}, {"best", "Diamond III Div I"}};
            player.playlistMatches = {{"2v2", 45}, {extra, 12}, {"best", 45}};
            player.fetched = true;
            ms.roster[player.primaryId] = player;
        };
        add("Epic|hoops", "HoopsPlayer", "hoops", 980, "Champion I Div IV");
        add("Epic|rumble", "RumblePlayer", "rumble", 940, "Champion I Div II");
        add("Epic|dropshot", "DropshotPlayer", "dropshot", 960, "Champion I Div III");
        add("Epic|snowday", "SnowDayPlayer", "snowday", 925, "Champion I Div I");
        add("Epic|unplayed", "UnplayedPlayer", "hoops", 1300, "Unranked");
    });

    auto config = RankWidgetsConfig();
    config.use_rank_icons = false;
    RmlUiController controller(state, nullptr);
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1200, 900, 1.0f));
    const auto expect = [&](const char* name, const char* mmr, const char* tier, const char* matches) {
        SCOPED_TRACE(name);
        auto* row = RosterRow(DashboardRoot(controller), name);
        ASSERT_NE(row, nullptr);
        EXPECT_EQ(DirectText(row->QuerySelector(".chip-mmr")), mmr);
        EXPECT_EQ(DirectText(row->QuerySelector(".roster-tier")), tier);
        const auto chips = Elements(row, ".chip");
        EXPECT_TRUE(std::any_of(chips.begin(), chips.end(), [&](auto* chip) { return DirectText(chip) == matches; }));
    };

    config.use_roman_numerals = true;
    config.show_extra_playlists = true;
    controller.Update(config);
    RmlContext(controller)->Update();
    expect("HoopsPlayer", "980", "Champion I Div IV", "12 matches");
    expect("RumblePlayer", "940", "Champion I Div II", "12 matches");
    expect("DropshotPlayer", "960", "Champion I Div III", "12 matches");
    expect("SnowDayPlayer", "925", "Champion I Div I", "12 matches");
    expect("UnplayedPlayer", "1000", "Diamond III Div I", "45 matches");
    auto* hoops = RosterRow(DashboardRoot(controller), "HoopsPlayer");
    ASSERT_NE(hoops, nullptr);
    EXPECT_EQ(DirectText(hoops->QuerySelector(".chip-mmr .rank-source")), "Hoops");
    std::vector<std::string> names;
    for (auto* name : Elements(DashboardRoot(controller), "[data-live-widget='live-roster'] .player-name-text"))
        names.push_back(DirectText(name));
    EXPECT_EQ(names, (std::vector<std::string>{"HoopsPlayer", "DropshotPlayer", "RumblePlayer", "SnowDayPlayer", "UnplayedPlayer"}));

    config.show_extra_playlists = false;
    controller.Update(config);
    RmlContext(controller)->Update();
    for (const char* name : {"HoopsPlayer", "RumblePlayer", "DropshotPlayer", "SnowDayPlayer", "UnplayedPlayer"})
        expect(name, "1000", "Diamond III Div I", "45 matches");
}

TEST_F(RmlUiControllerStateTest, RosterFollowsMatchUntilBestRankIsChosenAndLabelsEstimates) {
    WarpDevice warp;
    if (!warp.Create(1280, 720)) GTEST_SKIP() << "WARP not available.";
    auto state = std::make_shared<UiState>();
    state->SetOverlayVisible(true);
    LiveMatchStoreTestAccess::Update(*state->liveMatch, [](MatchState& match) {
        match.inMatch = true;
        match.playlistId = 10;
        match.activeMatchGeneration = 1;
        PlayerData player;
        player.primaryId = "Epic|placement";
        player.name = "Placement";
        player.team = 0;
        player.fetched = true;
        player.playlists = {{"1v1", 400}, {"3v3", 1200}};
        player.playlistTiers["3v3"] = "Unranked";
        match.roster[player.primaryId] = player;
    });
    auto config = Config::Read();
    config.second_monitor_mode = false;
    config.use_rank_icons = true;
    RmlUiController controller(state, nullptr);
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1280, 720, 1.f));
    controller.Update(config);
    controller.Render();
    auto* row = RosterRow(OverlayRoot(controller), "Placement");
    ASSERT_NE(row, nullptr);
    EXPECT_EQ(DirectText(row->QuerySelector(".chip-mmr")), "400");

    state->ui.SelectRosterCategory(MmrCategory::Best, 1);
    for (bool dashboard : {false, true}) {
        config.second_monitor_mode = dashboard;
        config.use_rank_icons = !dashboard;
        controller.Update(config);
        controller.Render();
        row = RosterRow(dashboard ? DashboardRoot(controller) : OverlayRoot(controller), "Placement");
        ASSERT_NE(row, nullptr);
        EXPECT_EQ(DirectText(row->QuerySelector(".chip-mmr")), "1200");
        auto* source = row->QuerySelector(".chip-mmr .rank-source");
        ASSERT_NE(source, nullptr);
        EXPECT_TRUE(source->IsVisible(true));
        EXPECT_EQ(DirectText(source), "3v3 est.");
    }
}

TEST_F(RmlUiControllerStateTest, LobbyRanksCalculatesRanksPerPlaylistForUnrankedPlacementPlayers) {
    WarpDevice warp;
    if (!warp.Create(1200, 900)) GTEST_SKIP() << "WARP not available.";
    auto state = std::make_shared<UiState>();
    LiveMatchStoreTestAccess::Update(*state->liveMatch, [](MatchState& ms) {
        PlayerData player;
        player.primaryId = "Epic|test1";
        player.name = "TestPlayer";
        player.playlists["casual"] = 698;
        player.playlistTiers["casual"] = "Unranked";
        player.playlists["1v1"] = 586;
        player.playlistTiers["1v1"] = "Unranked";
        player.playlists["2v2"] = 1114;
        player.playlistTiers["2v2"] = "Champion I Div II";
        player.playlists["3v3"] = 699;
        player.playlistTiers["3v3"] = "Unranked";
        player.playlists["t"] = 1122;
        player.playlistTiers["t"] = "Unranked";
        player.fetched = true;
        ms.roster[player.primaryId] = player;
    });

    auto config = RankWidgetsConfig();
    config.show_extra_playlists = false;
    config.LobbyRankColumn(MmrCategory::OneVOne) = true;
    config.LobbyRankColumn(MmrCategory::TwoVTwo) = true;
    config.LobbyRankColumn(MmrCategory::ThreeVThree) = true;
    config.LobbyRankColumn(MmrCategory::Casual) = true;
    config.LobbyRankColumn(MmrCategory::Tourny) = true;
    RmlUiController controller(state, nullptr);
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1200, 900, 1.0f));
    for (bool roman : {true, false}) {
        config.use_roman_numerals = roman;
        controller.Update(config);
        RmlContext(controller)->Update();
        const auto cells = Elements(DashboardRoot(controller), ".lobby-rank-value");
        ASSERT_EQ(cells.size(), 5u);
        const auto check = [&](const char* mmr, const char* tier) {
            for (auto* cell : cells) {
                if (DirectText(cell->QuerySelector("span.mono")) != mmr) continue;
                auto* rank = cell->QuerySelector("div.mono");
                ASSERT_NE(rank, nullptr);
                EXPECT_EQ(DirectText(rank), tier);
                EXPECT_EQ(rank->IsVisible(), *tier != '\0');
                return;
            }
            ADD_FAILURE() << "Missing lobby rating " << mmr;
        };
        check("1114", roman ? "C1.II" : "C1.D2");
        check("1122", roman ? "C1.II" : "C1.D2");
        check("586", roman ? "G3.II" : "G3.D2");
        check("699", roman ? "P1.IV" : "P1.D4");
        check("698", "");
    }
}

TEST_F(RmlUiControllerStateTest, IdentitySelectorExcludesUnknownLobbyIdsButKeepsSavedIdentity) {
    auto state = std::make_shared<UiState>();
    LiveMatchStoreTestAccess::Update(*state->liveMatch, [](MatchState& ms) {
        PlayerData unknown;
        unknown.primaryId = "Unknown|Bot_01";
        unknown.name = "Bot";
        ms.roster[unknown.primaryId] = unknown;
        PlayerData valid;
        valid.primaryId = "Steam|123";
        valid.name = "Player";
        ms.roster[valid.primaryId] = valid;
    });

    ConfigData config = Config::Read();
    config.last_primary_id.clear();
    config.known_primary_ids = {"Unknown|Old", "Steam|456"};
    RmlUiController controller(state, nullptr);
    controller.Update(config);
    auto values = IdentityValues(controller);
    EXPECT_EQ(std::find(values.begin(), values.end(), "Unknown|Bot_01"), values.end());
    EXPECT_EQ(std::find(values.begin(), values.end(), "Unknown|Old"), values.end());
    EXPECT_NE(std::find(values.begin(), values.end(), "Steam|123"), values.end());
    EXPECT_NE(std::find(values.begin(), values.end(), "Steam|456"), values.end());

    config.last_primary_id = "Unknown|Old";
    controller.Update(config);
    values = IdentityValues(controller);
    EXPECT_NE(std::find(values.begin(), values.end(), "Unknown|Old"), values.end());
}

TEST_F(RmlUiControllerStateTest, LobbyRanksContainerWidthGrowsWithEnabledColumns) {
    auto state = std::make_shared<UiState>();
    state->SetOverlayVisible(true);
    state->ui.h2hExpanded = true;
    RmlUiController controller(state, nullptr);

    OverlayLayout::ContainerConfig container;
    container.id = "lobby_ranks";
    container.widgets = {DashboardLayout::WidgetId::LobbyRanks};

    const auto widthOf = [&](const std::string& html) {
        const auto pos = html.find("width:");
        if (pos == std::string::npos) return -1.0f;
        return std::strtof(html.c_str() + pos + 6, nullptr);
    };

    ConfigData config = Config::Read();
    config.show_lobby_ranks_overlay = true;
    config.show_extra_playlists = false;
    config.LobbyRankColumn(MmrCategory::OneVOne) = true;
    config.LobbyRankColumn(MmrCategory::TwoVTwo) = true;
    config.LobbyRankColumn(MmrCategory::ThreeVThree) = true;
    config.LobbyRankColumn(MmrCategory::Casual) = true;
    config.LobbyRankColumn(MmrCategory::Tourny) = true;
    controller.Update(config);
    const float fiveColumns = widthOf(RenderOverlayContainer(controller, container));
    ASSERT_GT(fiveColumns, 0.0f);
    EXPECT_LE(fiveColumns, 520.0f);

    config.LobbyRankColumn(MmrCategory::OneVOne) = false;
    config.LobbyRankColumn(MmrCategory::TwoVTwo) = true;
    config.LobbyRankColumn(MmrCategory::ThreeVThree) = false;
    config.LobbyRankColumn(MmrCategory::Casual) = false;
    config.LobbyRankColumn(MmrCategory::Tourny) = false;
    controller.Update(config);
    const float oneColumn = widthOf(RenderOverlayContainer(controller, container));
    EXPECT_LT(oneColumn, fiveColumns);
    EXPECT_LE(oneColumn, 240.0f);

    config.LobbyRankColumn(MmrCategory::OneVOne) = true;
    config.LobbyRankColumn(MmrCategory::TwoVTwo) = true;
    config.LobbyRankColumn(MmrCategory::ThreeVThree) = true;
    config.LobbyRankColumn(MmrCategory::Casual) = true;
    config.LobbyRankColumn(MmrCategory::Tourny) = true;

    config.show_extra_playlists = true;
    config.LobbyRankColumn(MmrCategory::Hoops) = true;
    config.LobbyRankColumn(MmrCategory::Rumble) = true;
    config.LobbyRankColumn(MmrCategory::Dropshot) = true;
    config.LobbyRankColumn(MmrCategory::SnowDay) = true;
    config.LobbyRankColumn(MmrCategory::Heatseeker) = true;
    controller.Update(config);
    const float tenColumns = widthOf(RenderOverlayContainer(controller, container));
    EXPECT_GT(tenColumns, fiveColumns) << "ten rank columns must reserve more width than five";

    // Docking other widgets into the lobby container must not shrink the rank
    // table below the width its columns need.
    OverlayLayout::ContainerConfig merged = container;
    merged.widgets = {DashboardLayout::WidgetId::LobbyRanks, DashboardLayout::WidgetId::DemoTracker,
                      DashboardLayout::WidgetId::SessionStats};
    const float mergedWidth = widthOf(RenderOverlayContainer(controller, merged));
    EXPECT_GE(mergedWidth, fiveColumns) << "merged container clipped the lobby rank columns";
}

TEST_F(RmlUiControllerStateTest, RosterSwitchesBetweenNumericAndNamedRanks) {
    WarpDevice warp;
    if (!warp.Create(1200, 900)) GTEST_SKIP() << "WARP not available.";
    auto state = std::make_shared<UiState>();
    state->ui.SelectRosterCategory(MmrCategory::TwoVTwo, 0);
    LiveMatchStoreTestAccess::Update(*state->liveMatch, [](MatchState& ms) {
        PlayerData player;
        player.primaryId = "Epic|test1";
        player.name = "TestPlayer";
        player.team = 0;
        player.mmr = 1114;
        player.playlists["2v2"] = 1114;
        player.playlistTiers["2v2"] = "Champion I Div II";
        player.playlists["casual"] = 1410;
        player.fetched = true;
        ms.roster[player.primaryId] = player;
    });

    auto config = RankWidgetsConfig();
    config.use_rank_icons = true;
    config.use_roman_numerals = true;
    RmlUiController controller(state, nullptr);
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1200, 900, 1.0f));
    controller.Update(config);
    RmlContext(controller)->Update();
    auto* row = RosterRow(DashboardRoot(controller), "TestPlayer");
    ASSERT_NE(row, nullptr);
    auto* chip = row->QuerySelector(".chip-mmr");
    ASSERT_NE(chip, nullptr);
    EXPECT_EQ(DirectText(chip), "1114");
    EXPECT_FALSE(chip->IsClassSet("tooltip-host"));
    auto* icon = row->QuerySelector(".rank-icon");
    ASSERT_NE(icon, nullptr);
    EXPECT_EQ(icon->GetAttribute<Rml::String>("src", ""), "res://images/Tiers/" + std::to_string(RmlUiDetail::TierResourceIndex("Champion I Div II")) + ".png");
    const auto emblem = [&] {
        auto* badge = RosterRow(DashboardRoot(controller), "TestPlayer")->QuerySelector(".division-emblem");
        return badge && badge->IsVisible(true) ? badge->GetAttribute<Rml::String>("src", "") : Rml::String{};
    };
    EXPECT_EQ(emblem(), "res://images/Divisions/1.png");
    config.use_roman_numerals = false;
    controller.Update(config);
    RmlContext(controller)->Update();
    EXPECT_EQ(emblem(), "res://images/Divisions/5.png");

    config.use_roman_numerals = true;
    config.use_rank_icons = false;
    controller.Update(config);
    RmlContext(controller)->Update();
    row = RosterRow(DashboardRoot(controller), "TestPlayer");
    ASSERT_NE(row, nullptr);
    chip = row->QuerySelector(".chip-mmr");
    ASSERT_NE(chip, nullptr);
    EXPECT_EQ(DirectText(chip), "1114");
    EXPECT_EQ(DirectText(row->QuerySelector(".roster-tier")), "Champion I Div II");
    EXPECT_FALSE(chip->IsClassSet("tooltip-host"));
    auto* crest = row->QuerySelector(".player-crest");
    ASSERT_NE(crest, nullptr);
    EXPECT_FALSE(crest->IsVisible());

    config.use_roman_numerals = false;
    controller.Update(config);
    RmlContext(controller)->Update();
    row = RosterRow(DashboardRoot(controller), "TestPlayer");
    ASSERT_NE(row, nullptr);
    EXPECT_EQ(DirectText(row->QuerySelector(".chip-mmr")), "1114");
    EXPECT_EQ(DirectText(row->QuerySelector(".roster-tier")), "Champion 1 Div 2");

    config.second_monitor_mode = false;
    config.overlay_layout = OverlayLayout::DefaultOverlayLayout();
    state->ui.showMenu = true;
    controller.Update(config);
    RmlContext(controller)->Update();
    auto* overlayRow = RosterRow(OverlayRoot(controller), "TestPlayer");
    ASSERT_NE(overlayRow, nullptr);
    EXPECT_EQ(DirectText(overlayRow->QuerySelector(".chip-mmr")), "Champion 1 Div 2 (1114)");
    state->ui.showMenu = false;
    config.second_monitor_mode = true;

    state->ui.SelectRosterCategory(MmrCategory::Casual, 0);
    controller.Update(config);
    RmlContext(controller)->Update();
    row = RosterRow(DashboardRoot(controller), "TestPlayer");
    ASSERT_NE(row, nullptr);
    EXPECT_EQ(DirectText(row->QuerySelector(".chip-mmr")), "1410");
}

TEST_F(RmlUiControllerStateTest, RosterShowsEscapedNoteBadgeOnlyForStableIdentities) {
    WarpDevice warp;
    if (!warp.Create(1200, 900)) GTEST_SKIP() << "WARP not available.";
    const std::string otherId = "Epic|fedcba9876543210fedcba9876543210|0";
    auto state = std::make_shared<UiState>();
    LiveMatchStoreTestAccess::Update(*state->liveMatch, [&](MatchState& ms) {
        ms.myPrimaryId = kSelfId;
        for (const auto& [id, name] : std::vector<std::pair<std::string, std::string>>{
                 {kSelfId, "Me"}, {kRivalId, "Rival"}, {otherId, "Stranger"}, {"Unknown|Bot", "Bot"}}) {
            PlayerData p;
            p.primaryId = id;
            p.name = name;
            p.team = 0;
            p.fetched = true;
            ms.roster[id] = p;
        }
    });
    auto db = std::make_shared<DatabaseManager>();
    ASSERT_TRUE(db->Initialize(":memory:"));
    ASSERT_TRUE(db->SavePlayerNote(*PlayerNotes::IdentityFromPrimaryId(kRivalId), "Toxic <b>{{match_saves}}</b>\nreports", "Rival", 1));
    db->AsyncLoadPlayerNotes();
    ASSERT_TRUE(WaitForTestCondition([&] {
        const auto notes = db->GetPlayerNotesSnapshot();
        return notes && notes->loaded;
    }));
    RmlUiController controller(state, db);
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1200, 900, 1.0f));
    controller.Update(RankWidgetsConfig());
    RmlContext(controller)->Update();
    auto* dashboard = DashboardRoot(controller);
    auto* rival = RosterRow(dashboard, "Rival");
    auto* stranger = RosterRow(dashboard, "Stranger");
    auto* bot = RosterRow(dashboard, "Bot");
    auto* self = RosterRow(dashboard, "Me");
    ASSERT_NE(rival, nullptr);
    ASSERT_NE(stranger, nullptr);
    ASSERT_NE(bot, nullptr);
    ASSERT_NE(self, nullptr);
    auto* badge = rival->QuerySelector(".note-badge");
    ASSERT_NE(badge, nullptr);
    EXPECT_EQ(badge->GetAttribute<Rml::String>("data-pid", ""), kRivalId);
    EXPECT_EQ(badge->GetAttribute<Rml::String>("data-name", ""), "Rival");
    auto* preview = badge->QuerySelector(".note-preview");
    EXPECT_EQ(DirectText(preview), "Toxic <b>{{match_saves}}</b> reports");
    ASSERT_NE(preview, nullptr);
    EXPECT_EQ(preview->QuerySelector("b"), nullptr);
    EXPECT_NE(stranger->QuerySelector(".note-add"), nullptr);
    EXPECT_EQ(stranger->QuerySelector(".note-badge"), nullptr);
    EXPECT_EQ(bot->QuerySelector("[data-action='player-note-open']"), nullptr);
    EXPECT_EQ(self->QuerySelector("[data-action='player-note-open']"), nullptr);

    auto* lobby = dashboard->QuerySelector("[data-live-widget='lobby-ranks']");
    ASSERT_NE(lobby, nullptr);
    const auto players = Elements(lobby, ".player-name .value");
    EXPECT_TRUE(std::any_of(players.begin(), players.end(), [](auto* name) { return DirectText(name) == "Rival"; }));
    EXPECT_EQ(lobby->QuerySelector("[data-action='player-note-open']"), nullptr);
}

TEST_F(RmlUiControllerStateTest, RosterShowsEscapedTagChipsWithOverflow) {
    WarpDevice warp;
    if (!warp.Create(1200, 900)) GTEST_SKIP() << "WARP not available.";
    auto state = std::make_shared<UiState>();
    LiveMatchStoreTestAccess::Update(*state->liveMatch, [&](MatchState& ms) {
        ms.myPrimaryId = kSelfId;
        for (const auto& [id, name] : std::vector<std::pair<std::string, std::string>>{{kSelfId, "Me"}, {kRivalId, "Rival"}}) {
            PlayerData p;
            p.primaryId = id;
            p.name = name;
            p.team = 0;
            p.fetched = true;
            ms.roster[id] = p;
        }
    });
    auto db = std::make_shared<DatabaseManager>();
    ASSERT_TRUE(db->Initialize(":memory:"));
    const auto rivalIdentity = *PlayerNotes::IdentityFromPrimaryId(kRivalId);
    ASSERT_TRUE(db->SetPlayerTag(rivalIdentity, "Fast <b>{{x}}</b>", true, 1));
    ASSERT_TRUE(db->SetPlayerTag(rivalIdentity, "Ball chaser", true, 2));
    ASSERT_TRUE(db->SetPlayerTag(rivalIdentity, "Tilts", true, 3));
    ASSERT_TRUE(db->SetPlayerTag(*PlayerNotes::IdentityFromPrimaryId(kSelfId), "Me tag", true, 1));
    db->AsyncLoadPlayerNotes();
    ASSERT_TRUE(WaitForTestCondition([&] {
        const auto notes = db->GetPlayerNotesSnapshot();
        return notes && notes->loaded;
    }));
    RmlUiController controller(state, db);
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1200, 900, 1.0f));
    controller.Update(RankWidgetsConfig());
    RmlContext(controller)->Update();
    auto* dashboard = DashboardRoot(controller);
    auto* rival = RosterRow(dashboard, "Rival");
    auto* self = RosterRow(dashboard, "Me");
    ASSERT_NE(rival, nullptr);
    ASSERT_NE(self, nullptr);
    const auto chips = Elements(rival, ".chip-tag");
    ASSERT_EQ(chips.size(), 3u);
    EXPECT_EQ(DirectText(chips[0]), "Fast <b>{{x}}</b>");
    EXPECT_EQ(chips[0]->QuerySelector("b"), nullptr);
    EXPECT_EQ(DirectText(chips[1]), "Ball chaser");
    EXPECT_EQ(DirectText(chips[2]), "+1");
    EXPECT_EQ(DirectText(rival->QuerySelector(".note-badge .note-preview")), "Tags: Fast <b>{{x}}</b>, Ball chaser, Tilts");
    EXPECT_EQ(self->QuerySelector(".chip-tag"), nullptr);
}

TEST_F(RmlUiControllerStateTest, OverlayNoteBadgeOpensTheEditorInsteadOfMovingTheCard) {
    WarpDevice warp;
    if (!warp.Create(1920, 1080)) GTEST_SKIP() << "WARP not available.";
    HWND hwnd = CreateWindowExA(0, "STATIC", "test", WS_POPUP, 0, 0, 1920, 1080, nullptr, nullptr, GetModuleHandle(nullptr), nullptr);
    ASSERT_NE(hwnd, nullptr);
    Config::Update(
        [](ConfigData& c) {
            c.second_monitor_mode = false;
            c.overlay_layout = OverlayLayout::DefaultOverlayLayout();
        },
        true);
    auto state = std::make_shared<UiState>();
    state->ui.showMenu = true;
    LiveMatchStoreTestAccess::Update(*state->liveMatch, [&](MatchState& ms) {
        ms.myPrimaryId = kSelfId;
        PlayerData rival;
        rival.primaryId = kRivalId;
        rival.name = "Rival";
        rival.team = 1;
        rival.fetched = true;
        ms.roster[kRivalId] = rival;
    });
    auto db = std::make_shared<DatabaseManager>();
    ASSERT_TRUE(db->Initialize(":memory:"));
    ASSERT_TRUE(db->SavePlayerNote(*PlayerNotes::IdentityFromPrimaryId(kRivalId), "Rotates well", "Rival", 1));
    db->AsyncLoadPlayerNotes();
    ASSERT_TRUE(WaitForTestCondition([&] {
        const auto notes = db->GetPlayerNotesSnapshot();
        return notes && notes->loaded;
    }));
    RmlUiController controller(state, db);
    ASSERT_TRUE(controller.Initialize(hwnd, warp.device.Get(), warp.context.Get(), 1920, 1080, 1.0f));
    controller.Update(Config::Read());
    controller.Render();

    auto* badge = OverlayRoot(controller)->QuerySelector("[data-container='main_stack'] .note-badge");
    ASSERT_NE(badge, nullptr);
    const Rml::Vector2f center = badge->GetAbsoluteOffset() + Rml::Vector2f(badge->GetOffsetWidth() * 0.5f, badge->GetOffsetHeight() * 0.5f);
    const LPARAM position = MAKELPARAM(static_cast<int>(center.x), static_cast<int>(center.y));
    const auto before = Config::Read().overlay_layout.containers;

    controller.ProcessWindowMessage(hwnd, WM_MOUSEMOVE, 0, position);
    controller.Render();
    controller.ProcessWindowMessage(hwnd, WM_LBUTTONDOWN, MK_LBUTTON, position);
    controller.ProcessWindowMessage(hwnd, WM_MOUSEMOVE, MK_LBUTTON, MAKELPARAM(static_cast<int>(center.x) + 2, static_cast<int>(center.y) + 2));
    controller.ProcessWindowMessage(hwnd, WM_LBUTTONUP, 0, position);
    controller.Render();

    EXPECT_TRUE(IsNoteVisible(controller));
    const auto after = Config::Read().overlay_layout.containers;
    ASSERT_EQ(after.size(), before.size());
    for (size_t i = 0; i < after.size(); ++i) {
        EXPECT_FLOAT_EQ(after[i].x, before[i].x) << after[i].id;
        EXPECT_FLOAT_EQ(after[i].y, before[i].y) << after[i].id;
    }
    DestroyWindow(hwnd);
}

TEST_F(RmlUiControllerStateTest, PlayerNoteEditorSavesEditsDeletesAndGuardsUnsavedChanges) {
    WarpDevice warp;
    if (!warp.Create(1280, 800)) GTEST_SKIP() << "WARP not available.";

    auto state = std::make_shared<UiState>();
    auto db = std::make_shared<DatabaseManager>();
    ASSERT_TRUE(db->Initialize(":memory:"));
    LiveMatchStoreTestAccess::Update(*state->liveMatch, [&](MatchState& ms) {
        ms.myPrimaryId = kSelfId;
        PlayerData rival;
        rival.primaryId = kRivalId;
        rival.name = "Rival";
        rival.team = 1;
        rival.fetched = true;
        ms.roster[kRivalId] = rival;
    });
    int barrier = 0;
    const auto drain = [&]() {
        const std::string key = "note_ui_barrier_" + std::to_string(++barrier);
        db->AsyncSetSetting(key, "done");
        for (int i = 0; i < 400 && db->GetSetting(key, "") != "done"; ++i)
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
    };

    const auto config = RankWidgetsConfig();
    RmlUiController controller(state, db);
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1280, 800, 1.0f));
    drain();
    controller.Update(config);
    auto* context = RmlContext(controller);
    const auto rivalRow = [&] { return RosterRow(DashboardRoot(controller), "Rival"); };

    OpenNote(controller, kRivalId, "Rival");
    ASSERT_TRUE(IsNoteVisible(controller));
    EXPECT_TRUE(controller.WantsAttention());
    EXPECT_TRUE(controller.WantsInteraction());
    controller.Render();
    ASSERT_NE(NoteDocument(controller), nullptr);
    EXPECT_NE(NoteDocument(controller)->QuerySelector(".player-note-input"), nullptr);
    EXPECT_FALSE(NoteModel(controller).IsDirty());

    // Escape with unsaved text asks first instead of discarding.
    NoteModel(controller).SetDraft("Strong teammate\nrotates well");
    EXPECT_TRUE(NoteModel(controller).IsDirty());
    EXPECT_TRUE(controller.ProcessWindowMessage(nullptr, WM_KEYDOWN, VK_ESCAPE, 0));
    EXPECT_TRUE(IsNoteVisible(controller));
    EXPECT_TRUE(NoteModel(controller).ConfirmingDiscard());
    EXPECT_TRUE(ViewAction(controller, "player-note-keep-editing"));

    EXPECT_TRUE(ViewAction(controller, "player-note-save"));
    EXPECT_TRUE(NoteModel(controller).IsSaving());
    drain();
    controller.Update(config, false);
    context->Update();
    EXPECT_FALSE(NoteModel(controller).IsSaving());
    EXPECT_FALSE(NoteModel(controller).IsDirty());
    const auto identity = *PlayerNotes::IdentityFromPrimaryId(kRivalId);
    ASSERT_TRUE(db->GetPlayerNote(identity));
    EXPECT_EQ(db->GetPlayerNote(identity)->text, "Strong teammate\nrotates well");
    ASSERT_NE(rivalRow(), nullptr);
    EXPECT_NE(rivalRow()->QuerySelector(".note-badge"), nullptr);

    EXPECT_TRUE(controller.ProcessWindowMessage(nullptr, WM_KEYDOWN, VK_ESCAPE, 0));
    EXPECT_FALSE(IsNoteVisible(controller));
    OpenNote(controller, kRivalId, "Rival");
    EXPECT_EQ(NoteModel(controller).Draft(), "Strong teammate\nrotates well");

    EXPECT_TRUE(ViewAction(controller, "player-note-delete"));
    EXPECT_TRUE(NoteModel(controller).ConfirmingDelete());
    EXPECT_TRUE(ViewAction(controller, "player-note-confirm-delete"));
    drain();
    controller.Update(config, false);
    context->Update();
    EXPECT_FALSE(db->GetPlayerNote(identity));
    ASSERT_NE(rivalRow(), nullptr);
    EXPECT_EQ(rivalRow()->QuerySelector(".note-badge"), nullptr);
    EXPECT_TRUE(ViewAction(controller, "player-note-close"));
    EXPECT_FALSE(IsNoteVisible(controller));

    // Bots have no stable identity, so the editor explains instead of saving.
    OpenNote(controller, "Unknown|Bot", "Bot");
    EXPECT_TRUE(IsNoteVisible(controller));
    EXPECT_FALSE(NoteModel(controller).Identity().has_value());
    NoteModel(controller).SetDraft("ignored");
    EXPECT_FALSE(NoteModel(controller).IsDirty());
    EXPECT_FALSE(NoteModel(controller).BeginSave(1000));
}

TEST_F(RmlUiControllerStateTest, DashboardLobbyRanksFitANarrowColumnWithoutScrolling) {
    WarpDevice warp;
    if (!warp.Create(800, 1000)) GTEST_SKIP() << "WARP not available.";
    Config::Update(
        [](ConfigData& c) {
            c.second_monitor_mode = true;
            c.show_lobby_ranks_overlay = true;
            c.LobbyRankColumn(MmrCategory::OneVOne) = c.LobbyRankColumn(MmrCategory::TwoVTwo) = c.LobbyRankColumn(MmrCategory::ThreeVThree) = true;
            c.LobbyRankColumn(MmrCategory::Casual) = c.LobbyRankColumn(MmrCategory::Tourny) = true;
            c.dashboard_layout = DashboardLayout::DefaultLayout();
        },
        true);
    auto state = std::make_shared<UiState>();
    LiveMatchStoreTestAccess::Update(*state->liveMatch, [&](MatchState& ms) {
        ms.myPrimaryId = kSelfId;
        for (const auto& [id, name] : std::vector<std::pair<std::string, std::string>>{{kSelfId, "SparePrinter948"}, {kRivalId, "AVeryLongOpponentName"}}) {
            PlayerData p;
            p.primaryId = id;
            p.name = name;
            p.fetched = true;
            for (const char* key : {"1v1", "2v2", "3v3", "casual", "t"}) {
                p.playlists[key] = 1749;
                p.playlistMatches[key] = 114;
            }
            ms.roster[id] = p;
        }
    });
    RmlUiController controller(state, nullptr);
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 800, 1000, 1.0f));
    controller.Update(Config::Read(), false);
    controller.Render();

    Rml::Element* table = Document(controller)->QuerySelector("[data-widget='lobby-ranks'] .lobby-rank-table");
    ASSERT_NE(table, nullptr);
    EXPECT_LE(table->GetScrollWidth(), table->GetClientWidth() + 1.0f);
    const float tableRight = table->GetAbsoluteLeft() + table->GetClientWidth();
    Rml::ElementList cells;
    table->QuerySelectorAll(cells, ".lobby-rank-cell");
    ASSERT_EQ(cells.size(), 15u);
    for (Rml::Element* cell : cells) {
        EXPECT_GE(cell->GetOffsetWidth(), 44.0f);
        EXPECT_LE(cell->GetAbsoluteLeft() + cell->GetOffsetWidth(), tableRight + 1.0f);
    }
}

TEST_F(RmlUiControllerStateTest, RosterUpdatesRatingWithoutReplacingThePlayerRow) {
    WarpDevice warp;
    if (!warp.Create(1200, 900)) GTEST_SKIP() << "WARP not available.";
    const auto config = RankWidgetsConfig();
    auto state = std::make_shared<UiState>();
    SeedRankPlayer(*state);
    RmlUiController controller(state, nullptr);
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1200, 900, 1.0f));
    controller.Update(config);
    auto* context = RmlContext(controller);
    context->Update();

    auto* dashboard = DashboardRoot(controller);
    auto* widget = dashboard->QuerySelector("[data-live-widget='live-roster']");
    auto* row = RosterRow(dashboard, "Ranked Player");
    ASSERT_NE(widget, nullptr);
    ASSERT_NE(row, nullptr);
    auto* chip = row->QuerySelector(".chip-mmr");
    ASSERT_NE(chip, nullptr);
    EXPECT_EQ(DirectText(chip), "1114");

    LiveMatchStoreTestAccess::Update(*state->liveMatch, [](MatchState& match) {
        auto& player = match.roster.at(kSelfId);
        player.mmr = player.playlists["2v2"] = 1115;
    });
    controller.Update(config, false);
    context->Update();

    ASSERT_EQ(DashboardRoot(controller)->QuerySelector("[data-live-widget='live-roster']"), widget);
    ASSERT_EQ(RosterRow(dashboard, "Ranked Player"), row);
    ASSERT_EQ(row->QuerySelector(".chip-mmr"), chip);
    EXPECT_EQ(DirectText(chip), "1115");
}

TEST_F(RmlUiControllerStateTest, LobbyRanksUpdatesAPlaylistRatingWithoutReplacingTheTable) {
    WarpDevice warp;
    if (!warp.Create(1200, 900)) GTEST_SKIP() << "WARP not available.";
    auto config = RankWidgetsConfig();
    config.lobby_rank_columns.fill(false);
    config.LobbyRankColumn(MmrCategory::TwoVTwo) = true;
    auto state = std::make_shared<UiState>();
    SeedRankPlayer(*state);
    RmlUiController controller(state, nullptr);
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1200, 900, 1.0f));
    controller.Update(config);
    auto* context = RmlContext(controller);
    context->Update();

    auto* widget = DashboardRoot(controller)->QuerySelector("[data-live-widget='lobby-ranks']");
    ASSERT_NE(widget, nullptr);
    auto* table = widget->QuerySelector(".lobby-rank-table");
    ASSERT_NE(table, nullptr);
    auto* rating = table->QuerySelector(".lobby-rank-value span.mono");
    ASSERT_NE(rating, nullptr);
    EXPECT_EQ(DirectText(rating), "1114");

    LiveMatchStoreTestAccess::Update(*state->liveMatch, [](MatchState& match) {
        match.roster.at(kSelfId).playlists["2v2"] = 1115;
    });
    controller.Update(config, false);
    context->Update();

    ASSERT_EQ(DashboardRoot(controller)->QuerySelector("[data-live-widget='lobby-ranks']"), widget);
    ASSERT_EQ(widget->QuerySelector(".lobby-rank-table"), table);
    ASSERT_EQ(table->QuerySelector(".lobby-rank-value span.mono"), rating);
    EXPECT_EQ(DirectText(rating), "1115");
}

TEST_F(RmlUiControllerStateTest, RankProgressKeepsThePlayedPlaylistUntilTheNextMatchLoads) {
    WarpDevice warp;
    ASSERT_TRUE(warp.Create(1200, 900));
    auto config = RankWidgetsConfig();
    config.mmr_category = "2v2";
    config.rank_progress_follow_current_playlist = true;
    Config::Update([&](ConfigData& c) { c = config; }, false);
    auto state = std::make_shared<UiState>();
    RmlUiController controller(state, nullptr);
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1200, 900, 1.0f));
    const auto ctx = MakeReducerContext();
    const auto send = [&](const TelemetryEvents::TelemetryEvent& event) {
        LiveMatchStoreTestAccess::ApplyEvent(*state->liveMatch, event, ctx);
    };
    const auto frame = [&] {
        controller.Update(config);
        controller.Render();
    };
    send(TelemetryEvents::MatchCreatedEvent{.matchGuid = "duel"});
    LiveMatchStoreTestAccess::SetLocalPrimaryId(*state->liveMatch, kSelfId);
    send(TelemetryEvents::UpdateStateEvent{.matchGuid = "duel", .playlistId = 10, .players = {{.primaryId = kSelfId, .team = 0}}});
    send(TelemetryEvents::RoundStartedEvent{.matchGuid = "duel"});
    LiveMatchStoreTestAccess::Update(*state->liveMatch, [](MatchState& match) {
        auto& player = match.roster.at(kSelfId);
        player.fetched = true;
        player.playlists = {{"1v1", 821}, {"2v2", 1114}};
    });
    frame();
    auto* widget = DashboardRoot(controller)->QuerySelector("[data-live-widget='rank-progress']");
    ASSERT_NE(widget, nullptr);
    const auto expectProgress = [&](const char* playlist, int rating) {
        const auto progress = RankProgress::Compute(RankTiers::RankThresholdsForPlaylist(playlist), rating, "");
        EXPECT_TRUE(widget->QuerySelector(".rank-progress")->IsVisible(true));
        EXPECT_EQ(DirectText(widget->QuerySelector(".rank-progress-delta.win")), "+" + std::to_string(progress.toNext));
    };
    const auto expectDuel = [&] {
        frame();
        EXPECT_EQ(state->ui.rosterMmrCategory, MmrCategory::TwoVTwo);
        EXPECT_EQ(state->ui.rankProgressMmrCategory, MmrCategory::OneVOne);
        expectProgress("1v1", 821);
    };
    expectDuel();
    send(TelemetryEvents::GoalReplayStartEvent{.matchGuid = "duel"});
    send(TelemetryEvents::UpdateStateEvent{.matchGuid = "duel", .bReplay = true, .bSpectator = true});
    expectDuel();
    send(TelemetryEvents::GoalReplayEndEvent{.matchGuid = "duel"});
    send(TelemetryEvents::UpdateStateEvent{.matchGuid = "duel"});
    send(TelemetryEvents::MatchEndedEvent{.matchGuid = "duel", .winnerTeam = 0});
    send(TelemetryEvents::PodiumStartEvent{.matchGuid = "duel"});
    send(TelemetryEvents::UpdateStateEvent{.matchGuid = "duel", .bSpectator = true});
    expectDuel();
    send(TelemetryEvents::MatchDestroyedEvent{.matchGuid = "duel"});
    expectDuel();
    send(TelemetryEvents::MatchCreatedEvent{.matchGuid = "next"});
    expectDuel();
    send(TelemetryEvents::UpdateStateEvent{.matchGuid = "next", .players = {{.primaryId = kSelfId, .team = 0}}});
    expectDuel();
    send(TelemetryEvents::UpdateStateEvent{.matchGuid = "next", .playlistId = 11});
    frame();
    EXPECT_EQ(state->ui.rankProgressMmrCategory, MmrCategory::TwoVTwo);
    expectProgress("2v2", 1114);
    LiveMatchStoreTestAccess::Update(*state->liveMatch, [](MatchState& match) {
        auto& player = match.roster.at(kSelfId);
        player.fetched = true;
        player.playlists["2v2"] = 1117;
    });
    frame();
    expectProgress("2v2", 1117);
    LiveMatchStoreTestAccess::SetLocalPrimaryId(*state->liveMatch, "Epic|other");
    frame();
    EXPECT_FALSE(widget->QuerySelector(".rank-progress")->IsVisible(true));
}

TEST_F(RmlUiControllerStateTest, RankProgressUpdatesThePromotionDeltaWithoutReplacingTheBar) {
    WarpDevice warp;
    if (!warp.Create(1200, 900)) GTEST_SKIP() << "WARP not available.";
    const auto config = RankWidgetsConfig();
    auto state = std::make_shared<UiState>();
    SeedRankPlayer(*state);
    RmlUiController controller(state, nullptr);
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1200, 900, 1.0f));
    controller.Update(config);
    auto* context = RmlContext(controller);
    context->Update();

    auto* widget = DashboardRoot(controller)->QuerySelector("[data-live-widget='rank-progress']");
    ASSERT_NE(widget, nullptr);
    auto* bar = widget->QuerySelector(".rank-progress");
    ASSERT_NE(bar, nullptr);
    auto* delta = bar->QuerySelector(".rank-progress-delta.win");
    ASSERT_NE(delta, nullptr);
    const auto before = DirectText(delta);
    const auto expected = RankProgress::Compute(RankTiers::RankThresholdsForPlaylist("2v2"), 1114, "Champion I Div II");
    ASSERT_GT(expected.toNext, 1);
    EXPECT_EQ(before, "+" + std::to_string(expected.toNext));
    ASSERT_TRUE(expected.next.has_value());
    auto* tooltip = delta->QuerySelector(".tooltip-bubble");
    ASSERT_NE(tooltip, nullptr);
    EXPECT_NE(DirectText(tooltip).find(std::to_string(expected.next->mmr)), std::string::npos);

    LiveMatchStoreTestAccess::Update(*state->liveMatch, [](MatchState& match) {
        match.roster.at(kSelfId).playlists["2v2"] = 1115;
    });
    controller.Update(config, false);
    context->Update();

    ASSERT_EQ(DashboardRoot(controller)->QuerySelector("[data-live-widget='rank-progress']"), widget);
    ASSERT_EQ(widget->QuerySelector(".rank-progress"), bar);
    ASSERT_EQ(bar->QuerySelector(".rank-progress-delta.win"), delta);
    EXPECT_EQ(DirectText(delta), "+" + std::to_string(expected.toNext - 1));
    EXPECT_NE(DirectText(tooltip).find("Gain " + std::to_string(expected.toNext - 1) + " MMR"), std::string::npos);

    LiveMatchStoreTestAccess::Update(*state->liveMatch, [&](MatchState& match) {
        match.roster.at(kSelfId).playlists["2v2"] = expected.next->mmr + 1;
    });
    controller.Update(config, false);
    context->Update();
    EXPECT_EQ(DirectText(bar->QuerySelector(".rank-progress-delta.neutral")), "Threshold met");
    EXPECT_NE(DirectText(bar->QuerySelector(".rank-progress-note")).find("Reported:"), std::string::npos);
    EXPECT_EQ(bar->QuerySelector(".rank-progress-delta.win"), nullptr);
}
