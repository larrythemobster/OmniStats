#include "RmlUiControllerStateFixture.hpp"
#include "core/config/ConfigSchema.hpp"
#include "core/config/SecretStore.hpp"
#include "ui/config/LayoutPresets.hpp"
#include "ui/streaming/StreamingUrls.hpp"
#include <nlohmann/json.hpp>

namespace {
    using Id = DashboardLayout::WidgetId;
    using Zone = DashboardLayout::Zone;
    using Visibility = OverlayLayout::Visibility;

    bool Enabled(const ConfigData& config, Id widget) {
        return WidgetSettings::Enabled(config, widget, config.second_monitor_mode);
    }
}

TEST(LayoutPresets, RestoresCustomAndEditedPresetsIndependentlyAfterReload) {
    ConfigData config;
    config.second_monitor_show_roster = false;
    config.second_monitor_show_session = false;
    config.show_rank_progress = false;
    config.dashboard_layout.leftColumnWeight = 0.66f;
    config.dashboard_layout.widgets.front().collapsed = true;
    config.overlay_layout.containers = {{.id = "mine", .w = 512.0f, .widgets = {Id::RankProgress, Id::LiveRoster}}};
    config.overlay_layout.containers.front().SetPosition(71.5f, 230.0f);
    config.overlay_layout.containers.front().alignRight = true;
    config.overlay_layout.containers.front().alignBottom = true;
    config.overlay_layout.disabledWidgets = {Id::LiveRoster};
    config.overlay_layout.widgetVisibility[Id::LiveRoster] = {.mode = Visibility::MenusOnly, .alsoWhileKeyHeld = false};
    config.overlay_layout.toolboxOpen = true;
    config.second_monitor_mode = false;
    ASSERT_TRUE(LayoutPresets::Apply(config, "competitive", 1920, 1080));
    EXPECT_TRUE(Enabled(config, Id::RankProgress));
    EXPECT_FALSE(WidgetSettings::Enabled(config, Id::RankProgress, true));
    ASSERT_FALSE(config.overlay_layout.containers.empty());
    config.overlay_layout.containers.front().x = 421.0f;
    config.overlay_layout.widgetVisibility[Id::RankProgress] = {.mode = Visibility::AfterEvent, .event = Visibility::Goal, .seconds = 7};
    EXPECT_FALSE(LayoutPresets::Apply(config, "competitive", 1920, 1080));
    ASSERT_TRUE(LayoutPresets::Apply(config, "minimal", 1920, 1080));
    config.second_monitor_mode = true;
    EXPECT_EQ(LayoutPresets::Current(config), "custom");
    ASSERT_TRUE(LayoutPresets::Apply(config, "competitive", 1920, 1080));
    EXPECT_TRUE(Enabled(config, Id::LiveRoster));
    EXPECT_TRUE(Enabled(config, Id::RankProgress));
    EXPECT_TRUE(Enabled(config, Id::SessionStats));
    config.dashboard_layout.leftColumnWeight = 0.38f;
    ASSERT_TRUE(LayoutPresets::Apply(config, "analyst", 1920, 1080));
    EXPECT_TRUE(Enabled(config, Id::MmrGraph));
    EXPECT_TRUE(Enabled(config, Id::PreviousGames));
    EXPECT_FALSE(Enabled(config, Id::LiveRoster));

    SecretStore secrets;
    const auto json = ConfigSchema::Encode(config, secrets);
    ConfigData restored;
    bool save = false, migrate = false;
    ConfigSchema::Decode(json, restored, secrets, save, migrate);
    EXPECT_EQ(LayoutPresets::Current(restored), "analyst");
    ASSERT_TRUE(LayoutPresets::Apply(restored, "competitive", 1920, 1080));
    EXPECT_FLOAT_EQ(restored.dashboard_layout.leftColumnWeight, 0.38f);
    ASSERT_TRUE(LayoutPresets::Apply(restored, "custom", 1920, 1080));
    EXPECT_FLOAT_EQ(restored.dashboard_layout.leftColumnWeight, 0.66f);
    EXPECT_FALSE(Enabled(restored, Id::LiveRoster));
    EXPECT_FALSE(Enabled(restored, Id::RankProgress));
    EXPECT_FALSE(Enabled(restored, Id::SessionStats));
    const auto& cards = restored.dashboard_layout.widgets;
    const auto roster = std::ranges::find(cards, Id::LiveRoster, &DashboardLayout::WidgetPlacement::id);
    ASSERT_NE(roster, cards.end());
    EXPECT_TRUE(roster->collapsed);
    EXPECT_EQ(roster->zone, Zone::Left);

    restored.second_monitor_mode = false;
    EXPECT_EQ(LayoutPresets::Current(restored), "minimal");
    ASSERT_TRUE(LayoutPresets::Apply(restored, "competitive", 1920, 1080));
    ASSERT_FALSE(restored.overlay_layout.containers.empty());
    EXPECT_FLOAT_EQ(restored.overlay_layout.containers.front().x, 421.0f);
    const auto edited = OverlayLayout::GetWidgetVisibility(restored.overlay_layout, Id::RankProgress);
    EXPECT_EQ(edited.event, Visibility::Goal);
    EXPECT_EQ(edited.seconds, 7);
    ASSERT_TRUE(LayoutPresets::Apply(restored, "custom", 1920, 1080));
    ASSERT_EQ(restored.overlay_layout.containers.size(), 1u);
    const auto& mine = restored.overlay_layout.containers.front();
    EXPECT_TRUE(mine.alignRight);
    EXPECT_TRUE(mine.alignBottom);
    EXPECT_TRUE(mine.userPositioned);
    EXPECT_EQ(mine.id, "mine");
    EXPECT_FLOAT_EQ(mine.x, 71.5f);
    EXPECT_FLOAT_EQ(mine.y, 230.0f);
    EXPECT_FLOAT_EQ(mine.w, 512.0f);
    EXPECT_EQ(mine.widgets, (std::vector<Id>{Id::RankProgress, Id::LiveRoster}));
    EXPECT_TRUE(restored.overlay_layout.toolboxOpen);
    EXPECT_FALSE(Enabled(restored, Id::LiveRoster));
    EXPECT_FALSE(Enabled(restored, Id::RankProgress));
    const auto original = OverlayLayout::GetWidgetVisibility(restored.overlay_layout, Id::LiveRoster);
    EXPECT_EQ(original.mode, Visibility::MenusOnly);
    EXPECT_FALSE(original.alsoWhileKeyHeld);
}

TEST(LayoutPresets, CompetitiveClearsAfterKickoffAndAnalystFitsScaledReviewAtMatchEnd) {
    ConfigData config;
    config.ui_scale = 1.25f;
    ASSERT_TRUE(LayoutPresets::Apply(config, "competitive", 1280, 800, 1.25f));
    OverlayLayout::VisibilityState state;
    state.inMatch = true;
    state.inMenus = false;
    state.timestamps.firstCountdownMs = 5000;
    const auto roster = OverlayLayout::GetWidgetVisibility(config.overlay_layout, Id::LiveRoster);
    EXPECT_TRUE(OverlayLayout::IsVisibilityActive(roster, state, 5500));
    EXPECT_EQ(OverlayLayout::GetWidgetVisibility(config.overlay_layout, Id::RankProgress), roster);
    EXPECT_EQ(OverlayLayout::NextVisibilityChangeMs(config.overlay_layout, state, 5500), 10000);
    const auto performance = OverlayLayout::GetWidgetVisibility(config.overlay_layout, Id::SessionStats);
    EXPECT_FALSE(OverlayLayout::IsVisibilityActive(performance, state, 5500));
    EXPECT_FALSE(OverlayLayout::IsVisibilityActive(roster, state, 12000));
    state.keyHeld = true;
    EXPECT_TRUE(OverlayLayout::IsVisibilityActive(roster, state, 12000));
    state.inReplay = true;
    EXPECT_FALSE(OverlayLayout::IsVisibilityActive(roster, state, 12000));
    state = {};
    state.timestamps.matchEndMs = 30000;
    EXPECT_TRUE(OverlayLayout::IsVisibilityActive(performance, state, 31000));
    EXPECT_EQ(OverlayLayout::NextVisibilityChangeMs(config.overlay_layout, state, 31000), 38000);

    ASSERT_TRUE(LayoutPresets::Apply(config, "analyst", 1280, 800, 1.25f));
    const auto& cards = config.overlay_layout.containers;
    ASSERT_EQ(cards.size(), 2u);
    const auto left = RmlUiDetail::OverlayContainerSize(cards[0], 1.25f, &config);
    const auto right = RmlUiDetail::OverlayContainerSize(cards[1], 1.25f, &config);
    EXPECT_LT(cards[0].x + left.first, cards[1].x);
    EXPECT_LE(cards[1].x + right.first, 1280.0f);
    for (auto widget : {Id::PreviousGames, Id::MmrGraph, Id::GamemodeBreakdown}) {
        EXPECT_TRUE(Enabled(config, widget));
        const auto vis = OverlayLayout::GetWidgetVisibility(config.overlay_layout, widget);
        EXPECT_FALSE(OverlayLayout::IsVisibilityActive(vis, state, 29999));
        EXPECT_TRUE(OverlayLayout::IsVisibilityActive(vis, state, 31000));
        EXPECT_FALSE(OverlayLayout::IsVisibilityActive(vis, state, 46000));
    }
    ASSERT_TRUE(LayoutPresets::Apply(config, "minimal", 1280, 800));
    const auto session = OverlayLayout::GetWidgetVisibility(config.overlay_layout, Id::SessionStats);
    EXPECT_FALSE(OverlayLayout::IsVisibilityActive(session, state, 31000));
    state.keyHeld = true;
    EXPECT_TRUE(OverlayLayout::IsVisibilityActive(session, state, 31000));
    EXPECT_TRUE(Enabled(config, Id::SessionStats));
    EXPECT_FALSE(Enabled(config, Id::MmrGraph));
}

TEST(LayoutPresets, DefaultHoldExplainsDetailShortcutWithoutChangingExplicitRules) {
    using LayoutPresets::OverlayPage;
    ConfigData config;
    config.gamepad_expand = -1;
    config.key_expand = VK_F3;
    EXPECT_EQ(LayoutPresets::PageFor(config, Id::LiveRoster), OverlayPage::Roster);
    EXPECT_EQ(LayoutPresets::PageFor(config, Id::LiveMatchStats), OverlayPage::Details);
    EXPECT_EQ(LayoutPresets::PageFor(config, Id::LobbyRanks), OverlayPage::Details);
    EXPECT_EQ(LayoutPresets::PageFor(config, Id::PreviousGames), OverlayPage::Details);
    const auto overview = SettingsPages::RenderCards(config, false, false, 1280, 720, 1.f);
    EXPECT_NE(overview.find("F3 for details"), std::string::npos);

    config.overlay_layout.widgetVisibility[Id::LiveMatchStats] = {.mode = Visibility::KeyHeld};
    EXPECT_EQ(LayoutPresets::PageFor(config, Id::LiveMatchStats), OverlayPage::Both);
    config.key_expand = 0;
    EXPECT_EQ(LayoutPresets::PageFor(config, Id::PreviousGames), OverlayPage::Both);
    config.gamepad_expand_raw = true;
    config.gamepad_expand_raw_button = 8;
    EXPECT_EQ(LayoutPresets::PageFor(config, Id::PreviousGames), OverlayPage::Details);
    WidgetSettings::SetEnabled(config, Id::LiveRoster, false, false, 1280, 720);
    EXPECT_EQ(LayoutPresets::PageFor(config, Id::LobbyRanks), OverlayPage::Both);
}

TEST(LayoutPresets, MovedCardsKeepTheMatchStatsShortcut) {
    using LayoutPresets::OverlayPage;
    ConfigData config;
    config.key_expand = VK_F7;
    for (auto& card : config.overlay_layout.containers)
        card.SetPosition(card.x, card.y);
    EXPECT_EQ(LayoutPresets::PageFor(config, Id::LiveMatchStats), OverlayPage::Details);
    for (Id id : {Id::LiveRoster, Id::RankProgress, Id::LobbyRanks, Id::PreviousGames})
        EXPECT_EQ(LayoutPresets::PageFor(config, id), OverlayPage::Both);

    // Undocking a card saves its inherited rule.
    config.overlay_layout.widgetVisibility[Id::LiveMatchStats] = {.mode = Visibility::KeyHeld};
    EXPECT_EQ(LayoutPresets::PageFor(config, Id::LiveMatchStats), OverlayPage::Details);

    config.overlay_layout.widgetVisibility[Id::LiveMatchStats] = {.mode = Visibility::AlwaysInMatch};
    EXPECT_EQ(LayoutPresets::PageFor(config, Id::LiveMatchStats), OverlayPage::Both);
    config.overlay_layout.widgetVisibility.erase(Id::LiveMatchStats);

    WidgetSettings::SetEnabled(config, Id::LiveRoster, false, false, 1280, 720);
    EXPECT_EQ(LayoutPresets::PageFor(config, Id::LiveMatchStats), OverlayPage::Both);
    WidgetSettings::SetEnabled(config, Id::LiveRoster, false, true, 1280, 720);

    config.key_expand = 0;
    config.gamepad_expand = -1;
    config.gamepad_expand_raw = false;
    EXPECT_EQ(LayoutPresets::PageFor(config, Id::LiveMatchStats), OverlayPage::Both);
}

TEST(LayoutPresets, NeverGrantsSharingOrRollsBackPrivacyWhenRestoringCards) {
    ConfigData config;
    config.custom_api_enabled = false;
    config.last_primary_id = "Epic|local";
    config.known_primary_ids = {"Epic|local", "Steam|second"};
    config.account_refresh_token = "account-token";
    config.card_text_percent[static_cast<size_t>(Id::SessionStats)] = 150;
    for (bool dashboard : {false, true}) {
        config.second_monitor_mode = dashboard;
        for (auto key : {"competitive", "analyst", "streamer", "minimal", "custom"}) {
            ASSERT_TRUE(LayoutPresets::Apply(config, key, 1280, 800));
            EXPECT_FALSE(config.streaming_enabled);
            EXPECT_FALSE(config.streaming_lan);
            EXPECT_TRUE(config.streaming_token.empty());
            EXPECT_FALSE(config.auto_upload_replays);
            EXPECT_FALSE(config.ballchasing_upload_notice_accepted);
            EXPECT_FALSE(config.enable_mmr_tracking);
            EXPECT_FALSE(config.custom_api_enabled);
            EXPECT_FALSE(config.optin_summaries);
            EXPECT_EQ(config.second_monitor_mode, dashboard);
            EXPECT_EQ(config.CardTextPercent(Id::SessionStats), 150);
        }
    }
    EXPECT_TRUE(config.streaming_hide_names);
    EXPECT_EQ(config.last_primary_id, "Epic|local");
    EXPECT_EQ(config.known_primary_ids, (std::vector<std::string>{"Epic|local", "Steam|second"}));
    EXPECT_EQ(config.account_refresh_token, "account-token");
    config.streaming_enabled = true;
    config.streaming_lan = true;
    config.streaming_token.assign(64, 'a');
    config.streaming_widget = "lobby";
    config.streaming_anonymous_source = true;
    config.streaming_hide_names = false;
    const auto source = Streaming::SourceUrl(config, "127.0.0.1");
    ASSERT_FALSE(source.empty());
    ASSERT_TRUE(LayoutPresets::Apply(config, "streamer", 1280, 800));
    EXPECT_TRUE(config.streaming_hide_names);
    for (auto widget : {Id::LiveRoster, Id::LobbyRanks}) {
        WidgetSettings::SetEnabled(config, widget, true, true, 1280, 800);
        EXPECT_FALSE(Enabled(config, widget));
    }
    WidgetSettings::SetEnabled(config, Id::SessionStats, true, false, 1280, 800);
    LayoutPresets::Reset(config, true, 1280, 800);
    EXPECT_TRUE(Enabled(config, Id::SessionStats));
    EXPECT_FALSE(Enabled(config, Id::LiveRoster));
    ASSERT_TRUE(LayoutPresets::Apply(config, "custom", 1280, 800));
    EXPECT_TRUE(config.streaming_enabled);
    EXPECT_TRUE(config.streaming_lan);
    EXPECT_TRUE(config.streaming_hide_names);
    EXPECT_EQ(Streaming::SourceUrl(config, "127.0.0.1"), source);
}

TEST(LayoutPresets, CardsOverviewUsesEditedVisibilityAndActualShortcuts) {
    ConfigData config;
    config.key_overlay = VK_F4;
    config.gamepad_overlay_raw = true;
    config.gamepad_overlay_raw_button = 13;
    ASSERT_TRUE(LayoutPresets::Apply(config, "competitive", 1280, 800));
    config.overlay_layout.widgetVisibility[Id::SessionStats] = {
        .mode = Visibility::AfterEvent, .event = Visibility::Goal, .seconds = 12, .alsoWhileKeyHeld = false};
    const auto overview = SettingsPages::RenderCards(config, false, false, 1280, 800, 1.0f);
    EXPECT_NE(overview.find("F4 or Raw Button 13"), std::string::npos);
    EXPECT_NE(overview.find("Goal for 12s"), std::string::npos);
    EXPECT_EQ(overview.find("Match end"), std::string::npos);
    EXPECT_EQ(overview.find("data-action='edit-card' data-card='mmr-graph'"), std::string::npos);

    config.key_overlay = 0;
    config.gamepad_overlay_raw_button = -1;
    ASSERT_TRUE(LayoutPresets::Apply(config, "minimal", 1280, 800));
    const auto unbound = SettingsPages::RenderCards(config, false, false, 1280, 800, 1.0f);
    EXPECT_NE(unbound.find("Show overlay"), std::string::npos);
    EXPECT_NE(unbound.find("Session Stats"), std::string::npos);
    EXPECT_EQ(unbound.find("Hold "), std::string::npos);
}

TEST_F(RmlUiControllerStateTest, LayoutPresetAddingCardExposesTimingAndRemovingItKeepsTheRule) {
    WarpDevice warp;
    if (!warp.Create(1280, 800)) GTEST_SKIP() << "WARP not available.";
    Config::Update([](ConfigData& c) {
        c.ResetLayouts();
        LayoutPresets::Apply(c, "minimal", 1280, 800);
        c.overlay_layout.widgetVisibility[Id::MmrGraph] = {
            .mode = Visibility::AfterEvent, .event = Visibility::Goal, .seconds = 12};
    },
                   false);
    auto state = std::make_shared<UiState>();
    state->ui.showMenu = true;
    RmlUiController controller(state, nullptr);
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1280, 800, 1.0f));
    SetSettingsPage(controller, 6);
    controller.Update(Config::Read(), true);
    auto* root = SettingsRoot(controller);
    auto* edit = root->QuerySelector("[data-action='toggle-card-details']");
    ASSERT_NE(edit, nullptr);
    Click(controller, edit);
    const auto graph = [&] { return root->QuerySelector("[data-setting='widget_enabled:mmr-graph']"); };
    const auto duration = [&] {
        return dynamic_cast<Rml::ElementFormControlSelect*>(root->QuerySelector("[data-setting='widget_vis_seconds:mmr-graph']"));
    };
    ASSERT_NE(graph(), nullptr);
    EXPECT_EQ(duration(), nullptr);
    controller.Render();
    auto* add = graph()->Closest(".card-add");
    ASSERT_NE(add, nullptr);
    auto* label = add->QuerySelector(".card-add > .setting-name");
    ASSERT_NE(label, nullptr);
    EXPECT_LT(graph()->GetAbsoluteLeft() + graph()->GetOffsetWidth(), label->GetAbsoluteLeft());
    graph()->Click();
    controller.Update(Config::Read(), true, Config::Revision());
    ASSERT_TRUE(Enabled(Config::Read(), Id::MmrGraph));
    ASSERT_NE(duration(), nullptr);
    EXPECT_EQ(duration()->GetValue(), "12");
    duration()->SetValue("7");
    controller.Update(Config::Read(), true, Config::Revision());
    ASSERT_NE(graph(), nullptr);
    graph()->Click();
    controller.Update(Config::Read(), true, Config::Revision());
    EXPECT_FALSE(Enabled(Config::Read(), Id::MmrGraph));
    EXPECT_EQ(duration(), nullptr);
    ASSERT_NE(graph(), nullptr);
    graph()->Click();
    controller.Update(Config::Read(), true, Config::Revision());
    ASSERT_NE(duration(), nullptr);
    EXPECT_EQ(duration()->GetValue(), "7");
}

TEST_F(RmlUiControllerStateTest, LayoutPresetSessionFieldsCanChangeWithoutAddingTheCard) {
    WarpDevice warp;
    if (!warp.Create(1440, 900)) GTEST_SKIP() << "WARP not available.";
    Config::Update([](ConfigData& c) {
        c.ResetLayouts();
        LayoutPresets::Apply(c, "analyst", 1440, 900);
        c.show_session_goals = true;
        c.reset_session_on_close = false;
        c.show_session_recap_on_close = true;
    },
                   false);
    auto state = std::make_shared<UiState>();
    state->ui.showMenu = true;
    RmlUiController controller(state, nullptr);
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1440, 900, 1.0f));
    SetSettingsPage(controller, 7);
    controller.Update(Config::Read(), true);
    controller.Render();
    auto* root = SettingsRoot(controller);
    EXPECT_EQ(root->QuerySelector("[data-setting='show_session_recap_on_close']"), nullptr);
    auto* reset = root->QuerySelector("[data-setting='reset_session_on_close']");
    ASSERT_NE(reset, nullptr);
    reset->Click();
    controller.Update(Config::Read(), true, Config::Revision());
    auto* recap = root->QuerySelector("[data-setting='show_session_recap_on_close']");
    ASSERT_NE(recap, nullptr);
    EXPECT_TRUE(recap->HasAttribute("checked"));

    auto* fields = root->QuerySelector("[data-action='settings-group:session-fields']");
    ASSERT_NE(fields, nullptr);
    Click(controller, fields);
    auto* goals = root->QuerySelector("[data-setting='show_session_goals']");
    ASSERT_NE(goals, nullptr);
    goals->Click();
    EXPECT_FALSE(Config::Read().show_session_goals);
    EXPECT_FALSE(Enabled(Config::Read(), Id::SessionStats));
    auto* show = root->QuerySelector("[data-setting='widget_enabled:session']");
    ASSERT_NE(show, nullptr);
    show->Click();
    const auto updated = Config::Read();
    EXPECT_TRUE(Enabled(updated, Id::SessionStats));
    EXPECT_FALSE(updated.show_session_goals);
    EXPECT_EQ(LayoutPresets::Current(updated), "analyst");
}

TEST(LayoutPresets, PartialPlaylistDataDoesNotClaimMissingRanksAreUnranked) {
    ConfigData config;
    RmlRenderSnapshot snapshot;
    snapshot.myPrimaryId = "Epic|PrivateRankAccount";
    auto live = std::make_shared<LiveMatchSnapshot>();
    auto& player = live->roster[snapshot.myPrimaryId];
    player.playlists["2v2"] = 1217;
    player.playlistMatches["2v2"] = 43;
    snapshot.live = live;

    const auto ranks = SettingsPages::RenderRanks(config, snapshot);
    EXPECT_NE(ranks.find("1217"), std::string::npos);
    EXPECT_NE(ranks.find(">43<"), std::string::npos);
    EXPECT_EQ(ranks.find("Unranked"), std::string::npos);
    EXPECT_EQ(ranks.find(snapshot.myPrimaryId), std::string::npos);
}

TEST_F(RmlUiControllerStateTest, RankFollowSwitchesKeepIndependentManualPlaylists) {
    WarpDevice warp;
    if (!warp.Create(1440, 900)) GTEST_SKIP() << "WARP not available.";
    Config::Update([](ConfigData& c) {
        c.auto_switch_mmr_category = true;
        c.rank_progress_follow_current_playlist = true;
        c.rank_progress_mmr_category = "1v1";
        c.graph_follow_current_playlist = true;
        c.graph_mmr_category = "3v3";
    },
                   false);
    auto state = std::make_shared<UiState>();
    state->ui.showMenu = true;
    RmlUiController controller(state, nullptr);
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1440, 900, 1.0f));
    SetSettingsPage(controller, 8);
    controller.Update(Config::Read(), true);
    controller.Render();
    auto* root = SettingsRoot(controller);
    const auto picker = [&](const char* key) {
        return dynamic_cast<Rml::ElementFormControlSelect*>(root->QuerySelector(std::string("[data-setting='") + key + "']"));
    };
    ASSERT_NE(picker("mmr_category"), nullptr);
    EXPECT_EQ(picker("rank_progress_mmr_category"), nullptr);
    EXPECT_EQ(picker("graph_mmr_category"), nullptr);
    auto* graph = root->QuerySelector("[data-setting='graph_follow_current_playlist']");
    ASSERT_NE(graph, nullptr);
    graph->Click();
    controller.Update(Config::Read(), true, Config::Revision());
    ASSERT_NE(picker("graph_mmr_category"), nullptr);
    EXPECT_EQ(picker("graph_mmr_category")->GetValue(), "3v3");
    EXPECT_EQ(picker("rank_progress_mmr_category"), nullptr);
    picker("graph_mmr_category")->SetValue("2v2");
    controller.Update(Config::Read(), true, Config::Revision());
    auto* progress = root->QuerySelector("[data-setting='rank_progress_follow_current_playlist']");
    ASSERT_NE(progress, nullptr);
    progress->Click();
    controller.Update(Config::Read(), true, Config::Revision());
    ASSERT_NE(picker("rank_progress_mmr_category"), nullptr);
    EXPECT_EQ(picker("rank_progress_mmr_category")->GetValue(), "1v1");
    ASSERT_NE(picker("graph_mmr_category"), nullptr);
    EXPECT_EQ(picker("graph_mmr_category")->GetValue(), "2v2");
}

TEST(LayoutPresets, UnknownChoiceOrCorruptBackupCannotReplaceAnExistingLayout) {
    ConfigData config;
    config.overlay_layout.containers = {{.id = "personal", .x = 64.0f, .widgets = {Id::SessionStats}}};
    SecretStore secrets;
    auto json = ConfigSchema::Encode(config, secrets);
    json["overlay_layout"]["preset"] = "analyst";
    json["overlay_layout"]["saved_layouts"]["custom"]["containers"] = "invalid";
    ConfigData loaded;
    bool save = false, migrate = false;
    ConfigSchema::Decode(json, loaded, secrets, save, migrate);
    EXPECT_EQ(LayoutPresets::Current(loaded), "custom");
    EXPECT_FALSE(LayoutPresets::Apply(loaded, "invalid", 1280, 800));
    ASSERT_TRUE(LayoutPresets::Apply(loaded, "minimal", 1280, 800));
    ASSERT_TRUE(LayoutPresets::Apply(loaded, "custom", 1280, 800));
    ASSERT_EQ(loaded.overlay_layout.containers.size(), 1u);
    EXPECT_EQ(loaded.overlay_layout.containers.front().id, "personal");
    EXPECT_FLOAT_EQ(loaded.overlay_layout.containers.front().x, 64.0f);
}

TEST_F(RmlUiControllerStateTest, LayoutPresetSelectChangesVisibleOverlayAndRestoresCustomWithoutSigningIn) {
    WarpDevice warp;
    if (!warp.Create(1280, 800)) GTEST_SKIP() << "WARP not available.";
    Config::Update([](ConfigData& c) {
        c.ResetLayouts();
        c.account_refresh_token.clear();
        c.streaming_enabled = false;
        c.streaming_hide_names = false;
        c.onboarding_layout_chosen = false;
        c.overlay_layout.containers = {{.id = "personal", .x = 88.0f, .widgets = {Id::LiveRoster}}};
    },
                   false);
    auto state = std::make_shared<UiState>();
    state->ui.showMenu = true;
    RmlUiController controller(state, nullptr);
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1280, 800, 1.0f));
    SetSettingsPage(controller, 6);
    controller.Update(Config::Read(), true);
    controller.Render();
    const auto preset = [&] {
        return dynamic_cast<Rml::ElementFormControlSelect*>(SettingsRoot(controller)->QuerySelector("[data-setting='layout_preset']"));
    };
    ASSERT_NE(preset(), nullptr);
    EXPECT_EQ(preset()->GetValue(), "custom");
    ASSERT_NE(OverlayRoot(controller)->QuerySelector("[data-container='personal']"), nullptr);
    preset()->SetValue("streamer");
    controller.Update(Config::Read(), true, Config::Revision());
    controller.Render();
    EXPECT_TRUE(Config::Read().onboarding_layout_chosen);
    EXPECT_TRUE(Config::Read().streaming_hide_names);
    EXPECT_FALSE(Config::Read().streaming_enabled);
    EXPECT_EQ(OverlayRoot(controller)->QuerySelector("[data-live-widget='live-roster']"), nullptr);
    EXPECT_NE(OverlayRoot(controller)->QuerySelector("[data-live-widget='session']"), nullptr);
    EXPECT_NE(OverlayRoot(controller)->QuerySelector("[data-live-widget='streaks']"), nullptr);
    auto* details = SettingsRoot(controller)->QuerySelector("[data-action='toggle-card-details']");
    ASSERT_NE(details, nullptr);
    Click(controller, details);
    auto* roster = SettingsRoot(controller)->QuerySelector("[data-setting='widget_enabled:live-roster']");
    ASSERT_NE(roster, nullptr);
    EXPECT_TRUE(roster->HasAttribute("disabled"));
    auto* lobby = SettingsRoot(controller)->QuerySelector("[data-setting='widget_enabled:lobby-ranks']");
    ASSERT_NE(lobby, nullptr);
    EXPECT_TRUE(lobby->HasAttribute("disabled"));
    ASSERT_NE(preset(), nullptr);
    preset()->SetValue("custom");
    controller.Update(Config::Read(), true, Config::Revision());
    controller.Render();
    EXPECT_NE(OverlayRoot(controller)->QuerySelector("[data-container='personal'] [data-live-widget='live-roster']"), nullptr);
    EXPECT_FLOAT_EQ(GetContainerPos(controller, "personal").first, 88.0f);
    EXPECT_TRUE(Config::Read().streaming_hide_names);
}

TEST_F(RmlUiControllerStateTest, LayoutPresetDashboardEditorKeepsStreamerNamesPrivate) {
    WarpDevice warp;
    if (!warp.Create(1280, 900)) GTEST_SKIP() << "WARP not available.";
    Config::Update([](ConfigData& c) {
        c.ResetLayouts();
        c.second_monitor_mode = true;
        c.second_monitor_show_roster = false;
    },
                   false);
    auto state = std::make_shared<UiState>();
    state->ui.showMenu = true;
    state->ui.graphAccount = "Epic|PrivateGraphAccount";
    RmlUiController controller(state, nullptr);
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1280, 900, 1.0f));
    SetSettingsPage(controller, 6);
    controller.Update(Config::Read(), true);
    const auto choose = [&](const char* key) {
        auto* preset = dynamic_cast<Rml::ElementFormControlSelect*>(SettingsRoot(controller)->QuerySelector("[data-setting='layout_preset']"));
        ASSERT_NE(preset, nullptr);
        preset->SetValue(key);
        controller.Update(Config::Read(), true, Config::Revision());
        controller.Render();
    };
    choose("competitive");
    EXPECT_NE(DashboardRoot(controller)->QuerySelector("[data-live-widget='live-roster']"), nullptr);
    choose("analyst");
    EXPECT_NE(DashboardRoot(controller)->QuerySelector("[data-live-widget='mmr-graph']"), nullptr);
    EXPECT_NE(DashboardRoot(controller)->GetInnerRML().find("PrivateGraphAccount"), std::string::npos);
    choose("streamer");
    auto* edit = SettingsRoot(controller)->QuerySelector("[data-action='dashboard-edit']");
    ASSERT_NE(edit, nullptr);
    Click(controller, edit);
    controller.Update(Config::Read(), true);
    controller.Render();
    ASSERT_TRUE(state->ui.dashboardLayoutEditMode);
    auto* dashboard = DashboardRoot(controller);
    EXPECT_NE(dashboard->QuerySelector("[data-live-widget='mmr-graph']"), nullptr);
    EXPECT_EQ(dashboard->GetInnerRML().find("PrivateGraphAccount"), std::string::npos);
    EXPECT_EQ(dashboard->QuerySelector("[data-live-widget='live-roster']"), nullptr);
    EXPECT_EQ(dashboard->QuerySelector("[data-live-widget='lobby-ranks']"), nullptr);
    EXPECT_NE(dashboard->QuerySelector("[data-live-widget='session']"), nullptr);
}
