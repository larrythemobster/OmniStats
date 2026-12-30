#include "RmlUiControllerStateFixture.hpp"
#include "../LiveMatchStoreTestAccess.hpp"
#include "../database/TempDirectory.hpp"
#include "core/session/SessionCore.hpp"

TEST_F(RmlUiControllerStateTest, FirstRunSkipOpensChecklistWithCurrentShortcutAndMissingFileHelp) {
    WarpDevice warp;
    if (!warp.Create(1280, 800)) GTEST_SKIP() << "WARP not available.";
    Config::Update([](ConfigData& c) {
        c.onboarding_completed = false;
        c.onboarding_layout_chosen = false;
        c.key_menu = VK_F11;
        c.key_menu_global = -1;
    });

    auto state = std::make_shared<UiState>();
    state->status->statsApiChecked = true;
    state->status->statsApiResult.status = StatsApiConfig::Status::NotFound;
    RmlUiController controller(state, nullptr);
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1280, 800, 1.0f));
    controller.Update(Config::Read(), false);
    controller.Render();
    EXPECT_TRUE(controller.WantsAttention());
    EXPECT_TRUE(controller.WantsInteraction());

    auto* skip = OnboardingDocument(controller)->QuerySelector("[data-action='onboarding-skip']");
    ASSERT_NE(skip, nullptr);
    Click(controller, skip);

    EXPECT_TRUE(Config::Read().onboarding_completed);
    EXPECT_TRUE(Config::Read().onboarding_skipped);
    EXPECT_TRUE(Config::Read().onboarding_checklist_pending);
    EXPECT_FALSE(Config::Read().onboarding_layout_chosen);
    EXPECT_FALSE(controller.IsOnboardingVisible());
    EXPECT_TRUE(controller.WantsAttention());
    auto* checklist = SettingsRoot(controller)->QuerySelector(".first-match-checklist");
    ASSERT_NE(checklist, nullptr);
    const auto help = checklist->GetInnerRML();
    EXPECT_NE(help.find("Setup skipped"), std::string::npos);
    EXPECT_NE(help.find("F11"), std::string::npos);
    EXPECT_NE(help.find("system tray"), std::string::npos);
    EXPECT_NE(help.find("file not found"), std::string::npos);
    EXPECT_NE(checklist->QuerySelector("[data-action='statsapi-browse']"), nullptr);
    state->status->statsApiConnection = StatsApiConfig::Connection::Receiving;
    controller.Update(Config::Read(), false);
    EXPECT_NE(SettingsRoot(controller)->GetInnerRML().find("Finish this match"), std::string::npos);
    EXPECT_EQ(SettingsRoot(controller)->QuerySelector(".first-match-checklist [data-action='statsapi-browse']"), nullptr);
}

TEST_F(RmlUiControllerStateTest, FirstMatchChecklistLinksToRepairAndCardLayouts) {
    WarpDevice warp;
    if (!warp.Create(1280, 800)) GTEST_SKIP() << "WARP not available.";
    Config::Update([](ConfigData& c) {
        c.onboarding_checklist_pending = true;
        c.onboarding_layout_chosen = false;
        c.onboarding_connection_verified = false;
        c.stats_api_startup_behavior = "never";
    },
                   false);
    auto state = std::make_shared<UiState>();
    state->ui.showMenu = true;
    state->status->statsApiChecked = true;
    state->status->statsApiResult.status = StatsApiConfig::Status::WrongPort;
    state->status->statsApiResult.path = "C:/Rocket League/TAGame/Config/DefaultStatsAPI.ini";
    state->status->statsApiResult.expectedPort = 49123;
    RmlUiController controller(state, nullptr);
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1280, 800, 1.0f));
    auto* root = SettingsRoot(controller);
    ASSERT_NE(root, nullptr);
    auto* checklist = root->QuerySelector(".first-match-checklist");
    ASSERT_NE(checklist, nullptr);
    EXPECT_NE(checklist->GetInnerRML().find("49123"), std::string::npos);
    EXPECT_NE(checklist->QuerySelector("[data-action='statsapi-fix']"), nullptr);
    auto* repair = checklist->QuerySelector("[data-action='settings-page'][data-page='10']");
    ASSERT_NE(repair, nullptr);
    Click(controller, repair);
    EXPECT_NE(root->QuerySelector("[data-action='statsapi-fix']"), nullptr);
    state->status->statsApiResult.status = StatsApiConfig::Status::Valid;
    auto* display = root->QuerySelector(".settings-nav [data-page='0']");
    ASSERT_NE(display, nullptr);
    Click(controller, display);
    auto* cards = root->QuerySelector(".first-match-checklist [data-action='settings-page'][data-page='6']");
    ASSERT_NE(cards, nullptr);
    Click(controller, cards);
    EXPECT_NE(root->QuerySelector(".settings-page[data-page='6']"), nullptr);
    EXPECT_FALSE(Config::ReadFlag(&ConfigData::onboarding_layout_chosen));
}

TEST_F(RmlUiControllerStateTest, FirstMatchChecklistPersistsAcrossPagesUntilConfirmedDetailIsShown) {
    WarpDevice warp;
    if (!warp.Create(1280, 800)) GTEST_SKIP() << "WARP not available.";
    Config::Update([](ConfigData& c) {
        c.onboarding_checklist_pending = true;
        c.onboarding_layout_chosen = true;
        c.onboarding_connection_verified = false;
        c.last_primary_id = "Steam|local";
        c.account_refresh_token.clear();
        c.optin_summaries = false;
    },
                   false);
    auto state = std::make_shared<UiState>();
    state->ui.showMenu = true;
    state->status->statsApiChecked = true;
    state->status->statsApiResult.status = StatsApiConfig::Status::Valid;
    auto db = std::make_shared<DatabaseManager>();
    ASSERT_TRUE(db->Initialize(":memory:"));
    RmlUiController controller(state, db);
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1280, 800, 1.0f));
    auto* root = SettingsRoot(controller);
    ASSERT_NE(root, nullptr);
    using Connection = StatsApiConfig::Connection;
    const auto expectProgress = [&](Connection connection, const char* progress, const char* hint) {
        state->status->statsApiConnection = connection;
        controller.Update(Config::Read(), false);
        auto* checklist = root->QuerySelector(".first-match-checklist");
        ASSERT_NE(checklist, nullptr);
        const auto text = checklist->GetInnerRML();
        EXPECT_NE(text.find(progress), std::string::npos);
        EXPECT_NE(text.find(hint), std::string::npos);
    };
    expectProgress(Connection::Disconnected, "3 of 5 complete", "Start Rocket League");
    expectProgress(Connection::WaitingForData, "3 of 5 complete", "first game event");
    expectProgress(Connection::Receiving, "4 of 5 complete", "Finish this match");

    MatchSaveSnapshot match;
    match.arenaName = "DFH Stadium";
    match.matchGuid = "local-game";
    match.playlistId = 11;
    match.myTeam = 0;
    match.winnerTeam = 0;
    match.validResult = true;
    match.myPrimaryId = "Steam|local";
    match.roster[match.myPrimaryId] = PlayerData{.primaryId = match.myPrimaryId, .team = 0};
    match.resultPending = true;
    db->SaveMatch(match);
    expectProgress(Connection::Receiving, "4 of 5 complete", "Finish this match");
    auto* troubleshooting = root->QuerySelector(".settings-support [data-page='10']");
    ASSERT_NE(troubleshooting, nullptr);
    Click(controller, troubleshooting);
    EXPECT_NE(root->GetInnerRML().find("Receiving game data"), std::string::npos);
    EXPECT_EQ(root->QuerySelector("[data-action='onboarding-first-result']"), nullptr);
    match.resultPending = false;
    ASSERT_TRUE(db->SaveMatch(match));
    controller.Update(Config::Read(), false);
    EXPECT_NE(root->GetInnerRML().find("First match saved"), std::string::npos);
    EXPECT_TRUE(Config::ReadFlag(&ConfigData::onboarding_checklist_pending));
    auto* display = root->QuerySelector(".settings-nav [data-page='0']");
    ASSERT_NE(display, nullptr);
    Click(controller, display);
    EXPECT_EQ(root->QuerySelector(".first-match-checklist"), nullptr);
    EXPECT_NE(root->QuerySelector("[data-action='onboarding-first-result']"), nullptr);
    controller.Shutdown();
    match.matchGuid = "later-game";
    ASSERT_TRUE(db->SaveMatch(match));
    RmlUiController reopened(state, db);
    ASSERT_TRUE(reopened.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1280, 800, 1.0f));
    auto* open = SettingsRoot(reopened)->QuerySelector("[data-action='onboarding-first-result']");
    ASSERT_NE(open, nullptr);
    Click(reopened, open);
    ASSERT_TRUE(IsHistoryVisible(reopened));
    ASSERT_TRUE(WaitForTestCondition([&] {
        reopened.Update(Config::Read(), false);
        return HistoryModel(reopened).Detail() != nullptr;
    }));
    EXPECT_EQ(HistoryModel(reopened).Detail()->matchGuid, "local-game");
    EXPECT_FALSE(Config::ReadFlag(&ConfigData::onboarding_checklist_pending));
    reopened.Update(Config::Read(), false);
    EXPECT_EQ(SettingsRoot(reopened)->QuerySelector("[data-action='onboarding-first-result']"), nullptr);
}

TEST_F(RmlUiControllerStateTest, FirstMatchDismissalLeavesTheSavedGameInHistory) {
    WarpDevice warp;
    if (!warp.Create(1280, 800)) GTEST_SKIP() << "WARP not available.";
    Config::Update([](ConfigData& c) {
        c.last_primary_id = "Steam|local";
        c.onboarding_checklist_pending = true;
    },
                   false);
    auto db = std::make_shared<DatabaseManager>();
    ASSERT_TRUE(db->Initialize(":memory:"));
    MatchSaveSnapshot match;
    match.matchGuid = "saved-game";
    match.arenaName = "DFH Stadium";
    match.playlistId = 11;
    match.myTeam = 0;
    match.winnerTeam = 0;
    match.validResult = true;
    match.myPrimaryId = "Steam|local";
    match.roster[match.myPrimaryId] = PlayerData{.primaryId = match.myPrimaryId, .team = 0};
    ASSERT_TRUE(db->SaveMatch(match));
    ASSERT_GT(db->FirstRecordedMatchId(), 0);
    auto state = std::make_shared<UiState>();
    state->ui.showMenu = true;
    RmlUiController controller(state, db);
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1280, 800, 1.0f));
    auto* dismiss = SettingsRoot(controller)->QuerySelector("[data-action='onboarding-dismiss-result']");
    ASSERT_NE(dismiss, nullptr);
    Click(controller, dismiss);
    controller.Update(Config::Read(), false);
    EXPECT_FALSE(Config::ReadFlag(&ConfigData::onboarding_checklist_pending));
    EXPECT_FALSE(IsHistoryVisible(controller));
    EXPECT_EQ(SettingsRoot(controller)->QuerySelector("[data-action='onboarding-first-result']"), nullptr);
    controller.OpenHistory();
    ASSERT_TRUE(WaitForTestCondition([&] {
        controller.Update(Config::Read(), false);
        return HistoryModel(controller).TotalCount() == 1;
    }));
}

TEST_F(RmlUiControllerStateTest, SettingsShowsSessionOnlyChangesAndRetriesAfterWriteFailure) {
    WarpDevice warp;
    if (!warp.Create(1280, 800)) GTEST_SKIP() << "WARP not available.";
    TempDirectory dir;
    struct RestoreDirectory {
        std::string previous = Storage::GetDataDirectory();
        ~RestoreDirectory() {
            if (Config::GetSaveState() == Config::SaveState::Blocked) Config::Load();
            Storage::SetDataDirectoryOverride(previous);
        }
    } restore;
    Storage::SetDataDirectoryOverride(dir.path.string() + "\\");
    Config::Update([](ConfigData& c) {
        c.optin_summaries = true;
        c.optin_prompt_shown = true;
    });
    ASSERT_TRUE(Config::Save());
    auto state = std::make_shared<UiState>();
    state->ui.showMenu = true;
    RmlUiController controller(state, nullptr);
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1280, 800, 1.0f));
    auto* root = SettingsRoot(controller);
    const auto status = [&] {
        controller.Update(Config::Read(), false);
        auto* label = root->GetElementById("settings-save-status");
        return label ? label->GetInnerRML() : std::string{};
    };
    const auto path = dir.path / "config.json";
    {
        std::ifstream locked(path);
        ASSERT_TRUE(locked);
        Config::Update([](ConfigData& c) { c.optin_summaries = false; });
        EXPECT_FALSE(Config::Save());
        EXPECT_NE(status().find("Only changed for this session"), std::string::npos);
    }
    auto* retry = root->QuerySelector("[data-action='retry-settings-save']");
    ASSERT_NE(retry, nullptr);
    Click(controller, retry);
    EXPECT_NE(status().find("Saving"), std::string::npos);
    ASSERT_TRUE(Config::Save());
    EXPECT_NE(status().find("Saved"), std::string::npos);
    EXPECT_EQ(root->QuerySelector("[data-action='retry-settings-save']"), nullptr);
    HANDLE locked = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    ASSERT_NE(locked, INVALID_HANDLE_VALUE);
    Config::Load();
    CloseHandle(locked);
    EXPECT_NE(status().find("Settings file unavailable"), std::string::npos);
    EXPECT_EQ(root->QuerySelector("[data-action='retry-settings-save']"), nullptr);
    Config::Load();
    EXPECT_FALSE(Config::Read().optin_summaries);
}

TEST_F(RmlUiControllerStateTest, SettingsRanksExplainsAndEnablesHiddenPlaylistsAtThePicker) {
    WarpDevice warp;
    if (!warp.Create(1280, 800)) GTEST_SKIP() << "WARP not available.";
    Config::Update([](ConfigData& c) { c.show_extra_playlists = false; }, false);
    auto state = std::make_shared<UiState>();
    state->ui.showMenu = true;
    RmlUiController controller(state, nullptr);
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1280, 800, 1.0f));
    auto* root = SettingsRoot(controller);
    auto* ranks = root->QuerySelector(".settings-nav [data-page='8']");
    ASSERT_NE(ranks, nullptr);
    Click(controller, ranks);
    auto* picker = root->QuerySelector("[data-setting='mmr_category']");
    ASSERT_NE(picker, nullptr);
    auto* section = picker->Closest(".setting-section");
    ASSERT_NE(section, nullptr);
    EXPECT_NE(section->GetInnerRML().find("Want Hoops or Rumble?"), std::string::npos);
    auto* extras = section->QuerySelector("[data-setting='show_extra_playlists']");
    ASSERT_NE(extras, nullptr);
    extras->Click();
    controller.Update(Config::Read(), true);
    auto* updated = dynamic_cast<Rml::ElementFormControlSelect*>(root->QuerySelector("[data-setting='mmr_category']"));
    ASSERT_NE(updated, nullptr);
    bool hoops = false;
    for (int i = 0; i < updated->GetNumOptions(); ++i)
        hoops |= updated->GetOption(i)->GetInnerRML().find("Hoops") != std::string::npos;
    EXPECT_TRUE(hoops);
}

TEST_F(RmlUiControllerStateTest, FirstRunRequiresConsentBeforeSetupCanFinish) {
    WarpDevice warp;
    if (!warp.Create(1280, 900)) GTEST_SKIP() << "WARP not available.";
    Config::Update([](ConfigData& c) {
        c.onboarding_completed = false;
        c.privacy_policy_accepted_version.clear();
        c.terms_accepted_version.clear();
    },
                   true);

    auto state = std::make_shared<UiState>();
    RmlUiController controller(state, nullptr);
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1280, 900, 1.0f));
    controller.Update(Config::Read(), false);
    controller.Render();
    ASSERT_TRUE(controller.IsOnboardingVisible());
    CaptureKickoffView(warp, controller, "privacy-consent.png");

    Rml::ElementList finishButtons;
    OnboardingDocument(controller)->QuerySelectorAll(finishButtons, "[data-action='onboarding-finish']");
    ASSERT_FALSE(finishButtons.empty());
    Click(controller, finishButtons.front());
    auto* skip = OnboardingDocument(controller)->QuerySelector("[data-action='onboarding-skip']");
    auto* next = OnboardingDocument(controller)->QuerySelector("[data-action='onboarding-next']");
    ASSERT_TRUE(skip && next);
    Click(controller, skip);
    Click(controller, next);
    EXPECT_EQ(OnboardingModel(controller).Step(), 0);
    EXPECT_FALSE(Config::Read().onboarding_completed);
    EXPECT_TRUE(controller.IsOnboardingVisible());

    Rml::ElementList acceptButtons;
    OnboardingDocument(controller)->QuerySelectorAll(acceptButtons, "[data-action='onboarding-accept-terms']");
    ASSERT_FALSE(acceptButtons.empty());
    Click(controller, acceptButtons.front());
    EXPECT_TRUE(Config::HasCurrentConsent(Config::Read()));
    EXPECT_FALSE(Config::Read().onboarding_completed);
    EXPECT_TRUE(controller.IsOnboardingVisible());
    EXPECT_EQ(OnboardingModel(controller).Step(), 0);
}

TEST_F(RmlUiControllerStateTest, ConsentActionsStayClickableAtSetupSizeAndOnShortDisplays) {
    struct Viewport {
        int width, height;
        float dpi;
        const char* capture;
    };
    for (const auto& size : {Viewport{680, 540, 1.f, "consent-setup.png"}, Viewport{850, 675, 1.25f, "consent-scaled.png"},
                             Viewport{680, 410, 1.f, "consent-short.png"}}) {
        SCOPED_TRACE(size.capture);
        WarpDevice warp;
        ASSERT_TRUE(warp.Create(size.width, size.height));
        Config::Update([](ConfigData& c) {
            c.ui_scale = 1.f;
            c.privacy_policy_accepted_version.clear();
        },
                       false);
        auto state = std::make_shared<UiState>();
        RmlUiController controller(state, nullptr);
        ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), size.width, size.height, size.dpi));
        controller.Update(Config::Read(), false);
        controller.Render();
        auto* doc = OnboardingDocument(controller);
        auto* context = RmlContext(controller);
        auto* body = doc->QuerySelector(".wizard-main > .view-body");
        auto* accept = doc->QuerySelector("[data-action='onboarding-accept-terms']");
        auto* exit = doc->QuerySelector("[data-action='onboarding-exit']");
        ASSERT_TRUE(body && accept && exit);
        if (const char* dir = std::getenv("OMNISTATS_CAPTURE_DIR"); dir && *dir) {
            std::filesystem::create_directories(dir);
            std::string error;
            ASSERT_TRUE(RmlCapture::SaveBoundRenderTargetRegion(warp.context.Get(), 0, 0, size.width, size.height, 0.f,
                                                                (std::filesystem::path(dir) / size.capture).wstring(), error))
                << error;
        }
        const auto center = [](Rml::Element* button) {
            return button->GetAbsoluteOffset() + button->GetBox().GetSize(Rml::BoxArea::Border) * 0.5f;
        };
        for (auto* button : {exit, accept}) {
            EXPECT_LE(button->GetAbsoluteTop() + button->GetOffsetHeight(), size.height);
            EXPECT_EQ(context->GetElementAtPoint(center(button)), button);
        }
        const auto point = center(accept);
        body->SetScrollTop(body->GetScrollHeight());
        controller.Render();
        if (size.height < 540) EXPECT_GT(body->GetScrollTop(), 0.f);
        EXPECT_EQ(center(accept), point);
        EXPECT_EQ(context->GetElementAtPoint(point), accept);
        context->ProcessMouseMove(static_cast<int>(point.x), static_cast<int>(point.y), 0);
        context->ProcessMouseButtonDown(0, 0);
        context->ProcessMouseButtonUp(0, 0);
        EXPECT_TRUE(Config::HasCurrentConsent(Config::Read()));
        EXPECT_FALSE(controller.IsOnboardingVisible());
    }
}

TEST_F(RmlUiControllerStateTest, ReturningUserReacceptsUpdatedTermsWithoutRerunningSetup) {
    WarpDevice warp;
    if (!warp.Create(1280, 800)) GTEST_SKIP() << "WARP not available.";
    Config::Update([](ConfigData& c) { c.terms_accepted_version = "2000-01-01"; }, true);

    auto state = std::make_shared<UiState>();
    RmlUiController controller(state, nullptr);
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1280, 800, 1.0f));
    controller.Update(Config::Read(), false);
    controller.Render();
    ASSERT_TRUE(controller.IsOnboardingVisible());

    Rml::ElementList acceptButtons;
    OnboardingDocument(controller)->QuerySelectorAll(acceptButtons, "[data-action='onboarding-accept-terms']");
    ASSERT_FALSE(acceptButtons.empty());
    Click(controller, acceptButtons.front());
    EXPECT_TRUE(Config::HasCurrentConsent(Config::Read()));
    EXPECT_FALSE(controller.IsOnboardingVisible());
}

TEST_F(RmlUiControllerStateTest, AccountLinkPrompt_EligibleExistingUserShowsMenuAndPersistsPromptSeen) {
    WarpDevice warp;
    if (!warp.Create(1280, 800)) GTEST_SKIP() << "WARP not available.";

    Config::Update([](ConfigData& c) {
        c.onboarding_completed = true;
        c.account_link_prompt_shown = false;
        c.account_refresh_token.clear();
        c.account_signed_in_name.clear();
    },
                   true);

    OmniNet::SetTransportForTesting([](const OmniNet::Request&) { return OmniNet::Response{}; });
    auto state = std::make_shared<UiState>();
    RmlUiController controller(state, nullptr);
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1280, 800, 1.0f));

    EXPECT_TRUE(state->ui.showMenu);
    EXPECT_TRUE(controller.WantsAttention());
    EXPECT_TRUE(controller.WantsInteraction());
    EXPECT_TRUE(Config::Read().account_link_prompt_shown);

    controller.Update(Config::Read(), false);
    controller.Render();

    auto* root = SettingsRoot(controller);
    ASSERT_NE(root, nullptr);
    EXPECT_NE(root->QuerySelector("[data-action='account-sign-in']"), nullptr);
}

TEST_F(RmlUiControllerStateTest, AccountLinkPrompt_AlreadyLinkedUserIsNotPrompted) {
    WarpDevice warp;
    if (!warp.Create(1280, 800)) GTEST_SKIP() << "WARP not available.";

    Config::Update([](ConfigData& c) {
        c.onboarding_completed = true;
        c.account_link_prompt_shown = false;
        c.account_refresh_token = "mock_refresh_token";
        c.account_signed_in_name = "PlayerOne";
    },
                   true);

    auto state = std::make_shared<UiState>();
    RmlUiController controller(state, nullptr);
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1280, 800, 1.0f));

    EXPECT_FALSE(state->ui.showMenu);
    EXPECT_FALSE(controller.WantsAttention());
    EXPECT_FALSE(Config::Read().account_link_prompt_shown);
}

TEST_F(RmlUiControllerStateTest, AccountLinkPrompt_AlreadySeenPromptIsNotPromptedAgain) {
    WarpDevice warp;
    if (!warp.Create(1280, 800)) GTEST_SKIP() << "WARP not available.";

    Config::Update([](ConfigData& c) {
        c.onboarding_completed = true;
        c.account_link_prompt_shown = true;
        c.account_refresh_token.clear();
    },
                   true);

    auto state = std::make_shared<UiState>();
    RmlUiController controller(state, nullptr);
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1280, 800, 1.0f));

    EXPECT_FALSE(state->ui.showMenu);
    EXPECT_FALSE(controller.WantsAttention());
}

TEST_F(RmlUiControllerStateTest, AccountLinkPromptWaitsForMigrationAndOffersRecoveryOnFailure) {
    WarpDevice warp;
    if (!warp.Create(1280, 800)) GTEST_SKIP() << "WARP not available.";
    auto account = std::make_shared<AccountClient>();
    std::promise<void> release;
    bool released = false;
    const auto gate = release.get_future().share();
    struct Cleanup {
        std::shared_ptr<AccountClient> account;
        std::promise<void>& release;
        bool& released;
        ~Cleanup() {
            if (!released) release.set_value();
            OmniNet::SetTransportForTesting({});
        }
    } cleanup{account, release, released};
    OmniNet::SetTransportForTesting([gate](const OmniNet::Request&) {
        gate.wait();
        OmniNet::Response res;
        res.status = 503;
        res.body = "{}";
        return res;
    });
    Config::Update([](ConfigData& c) {
        c.onboarding_completed = true;
        c.account_link_prompt_shown = false;
        c.account_refresh_token.clear();
        c.custom_api_key = "oms_legacy_key";
    });
    account->SyncFromConfig();
    auto state = std::make_shared<UiState>();
    RmlUiController controller(state, nullptr, nullptr, nullptr, nullptr, nullptr, account);
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1280, 800, 1.0f));
    EXPECT_FALSE(state->ui.showMenu);
    EXPECT_FALSE(Config::Read().account_link_prompt_shown);
    state->ui.showMenu = true;
    SetSettingsPage(controller, 4);
    controller.Update(Config::Read(), false);
    controller.Render();
    auto* root = SettingsRoot(controller);
    ASSERT_NE(root, nullptr);
    EXPECT_EQ(root->QuerySelector("[data-action='account-sign-in']"), nullptr);
    state->ui.showMenu = false;
    release.set_value();
    released = true;
    for (int i = 0; i < 700 && !state->ui.showMenu; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        controller.Update(Config::Read(), false);
    }
    EXPECT_TRUE(state->ui.showMenu);
    EXPECT_TRUE(Config::Read().account_link_prompt_shown);
    controller.Render();
    root = SettingsRoot(controller);
    ASSERT_NE(root, nullptr);
    EXPECT_NE(root->QuerySelector("[data-action='account-retry-migration']"), nullptr);
    EXPECT_NE(root->QuerySelector("[data-action='account-sign-in']"), nullptr);
}

TEST_F(RmlUiControllerStateTest, RejectedSessionPromptsUntilUserStartsSignIn) {
    WarpDevice warp;
    if (!warp.Create(1280, 900)) GTEST_SKIP() << "WARP not available.";
    struct Cleanup {
        ~Cleanup() {
            OmniNet::SetTransportForTesting({});
        }
    } cleanup;
    OmniNet::SetTransportForTesting([](const OmniNet::Request& request) {
        OmniNet::Response response;
        if (request.op == OmniNet::Op::AuthRefresh) {
            response.status = 401;
        } else if (request.op == OmniNet::Op::AuthStart) {
            response.status = 200;
            response.body = R"({"device_code":"dev","user_code":"CODE-123","verification_uri":"/device?user_code=CODE-123","expires_in":900,"poll_interval":5})";
        } else {
            response.status = 428;
            response.body = R"({"error":{"code":"authorization_pending","message":"Pending"}})";
        }
        return response;
    });
    Config::Update([](ConfigData& c) {
        c.second_monitor_mode = true;
        c.custom_api_enabled = true;
        c.enable_mmr_tracking = false;
        c.account_refresh_token = "expired-refresh";
        c.account_signed_in_name = "Expired";
    },
                   true);
    auto account = std::make_shared<AccountClient>();
    account->SetOpenUrlForTests([](const std::string&) {});
    auto state = std::make_shared<UiState>();
    RmlUiController controller(state, nullptr, nullptr, nullptr, nullptr, nullptr, account);
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1280, 900, 1.0f));
    controller.Update(Config::Read(), false);
    controller.Render();
    EXPECT_EQ(PromptRoot(controller)->QuerySelector("[data-action='session-sign-in']"), nullptr);

    ASSERT_FALSE(account->Refresh());
    controller.Update(Config::Read(), false);
    controller.Render();
    EXPECT_TRUE(controller.WantsAttention());
    ASSERT_NE(PromptRoot(controller)->QuerySelector("[data-action='session-sign-in']"), nullptr);
    CaptureKickoffView(warp, controller, "session-expired-prompt.png");

    auto* notNow = PromptRoot(controller)->QuerySelector("[data-action='session-prompt-close']");
    ASSERT_NE(notNow, nullptr);
    Click(controller, notNow);
    controller.Update(Config::Read(), false);
    controller.Render();
    EXPECT_EQ(PromptRoot(controller)->QuerySelector(".prompt-card"), nullptr);
    auto* hintSignIn = DashboardRoot(controller)->QuerySelector(".rank-source-hint [data-action='session-sign-in']");
    ASSERT_NE(hintSignIn, nullptr);
    CaptureKickoffView(warp, controller, "session-expired-hint.png");

    Click(controller, hintSignIn);
    EXPECT_TRUE(state->ui.showMenu);
    for (int i = 0; i < 100 && account->GetStatus().state != AccountAuthState::AwaitingApproval; ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    EXPECT_EQ(account->GetStatus().state, AccountAuthState::AwaitingApproval);
    controller.Update(Config::Read(), false);
    controller.Render();
    EXPECT_EQ(DashboardRoot(controller)->GetInnerRML().find("session expired"), std::string::npos);
    account->CancelAuthorization();
    account->Shutdown();
}

TEST_F(RmlUiControllerStateTest, OnboardingWizard_StepsTransitionAndSkip) {
    WarpDevice warp;
    if (!warp.Create(1280, 800)) GTEST_SKIP() << "WARP not available.";

    OmniNet::SetTransportForTesting([](const OmniNet::Request&) { return OmniNet::Response{}; });
    bool browserOpened = false;
    auto account = std::make_shared<AccountClient>();
    account->SetOpenUrlForTests([&](const std::string&) { browserOpened = true; });

    Config::Update([](ConfigData& c) {
        c.onboarding_completed = false;
        c.onboarding_layout_chosen = false;
        c.account_refresh_token.clear();
        c.account_signed_in_name.clear();
        c.custom_api_key.clear();
    },
                   true);

    auto state = std::make_shared<UiState>();
    RmlUiController controller(state, nullptr, nullptr, nullptr, nullptr, nullptr, account);
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1280, 800, 1.0f));
    controller.Update(Config::Read(), false);
    controller.Render();

    auto& onboarding = OnboardingModel(controller);
    EXPECT_EQ(onboarding.Step(), 0);

    Rml::ElementList nextButtons;
    OnboardingDocument(controller)->QuerySelectorAll(nextButtons, "[data-action='onboarding-next']");
    ASSERT_FALSE(nextButtons.empty());
    Click(controller, nextButtons.front());
    EXPECT_EQ(onboarding.Step(), 1);

    nextButtons.clear();
    OnboardingDocument(controller)->QuerySelectorAll(nextButtons, "[data-action='onboarding-next']");
    ASSERT_FALSE(nextButtons.empty());
    Click(controller, nextButtons.front());
    EXPECT_EQ(onboarding.Step(), 2);
    EXPECT_TRUE(Config::Read().onboarding_layout_chosen);

    EXPECT_EQ(account->GetStatus().state, AccountAuthState::SignedOut);
    EXPECT_FALSE(browserOpened);
    nextButtons.clear();
    OnboardingDocument(controller)->QuerySelectorAll(nextButtons, "[data-action='onboarding-next']");
    ASSERT_FALSE(nextButtons.empty());
    Click(controller, nextButtons.front());

    EXPECT_EQ(onboarding.Step(), 3);
    EXPECT_EQ(account->GetStatus().state, AccountAuthState::SignedOut);
    EXPECT_FALSE(browserOpened);

    nextButtons.clear();
    OnboardingDocument(controller)->QuerySelectorAll(nextButtons, "[data-action='onboarding-next']");
    ASSERT_FALSE(nextButtons.empty());
    Click(controller, nextButtons.front());
    EXPECT_EQ(onboarding.Step(), 4);

    Rml::ElementList backButtons;
    OnboardingDocument(controller)->QuerySelectorAll(backButtons, "[data-action='onboarding-back']");
    ASSERT_FALSE(backButtons.empty());
    Click(controller, backButtons.front());
    EXPECT_EQ(onboarding.Step(), 3);

    nextButtons.clear();
    OnboardingDocument(controller)->QuerySelectorAll(nextButtons, "[data-action='onboarding-next']");
    ASSERT_FALSE(nextButtons.empty());
    Click(controller, nextButtons.front());
    EXPECT_EQ(onboarding.Step(), 4);

    Rml::ElementList finishButtons;
    OnboardingDocument(controller)->QuerySelectorAll(finishButtons, "[data-action='onboarding-finish']");
    ASSERT_FALSE(finishButtons.empty());
    Click(controller, finishButtons.front());
    EXPECT_TRUE(Config::Read().onboarding_completed);
    EXPECT_FALSE(Config::Read().onboarding_skipped);
    EXPECT_FALSE(controller.WantsAttention());
    OmniNet::SetTransportForTesting({});
}

TEST_F(RmlUiControllerStateTest, OnboardingWizard_StubBuildHasFourStepsAndSkipsLiveRanks) {
    WarpDevice warp;
    if (!warp.Create(1280, 800)) GTEST_SKIP() << "WARP not available.";

    if (OmniNetBackend::Available()) GTEST_SKIP() << "Covers source builds that link the public stub.";
    OmniNet::SetTransportForTesting({});

    Config::Update([](ConfigData& c) {
        c.onboarding_completed = false;
        c.account_refresh_token.clear();
        c.account_signed_in_name.clear();
        c.custom_api_key.clear();
    },
                   true);

    auto state = std::make_shared<UiState>();
    RmlUiController controller(state, nullptr);
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1280, 800, 1.0f));
    controller.Update(Config::Read(), false);
    controller.Render();

    auto& onboarding = OnboardingModel(controller);
    EXPECT_EQ(onboarding.Step(), 0);
    EXPECT_EQ(OnboardingView::StepCount(), 4);

    Rml::ElementList nextButtons;
    OnboardingDocument(controller)->QuerySelectorAll(nextButtons, "[data-action='onboarding-next']");
    ASSERT_FALSE(nextButtons.empty());
    Click(controller, nextButtons.front());
    EXPECT_EQ(onboarding.Step(), 1);

    nextButtons.clear();
    OnboardingDocument(controller)->QuerySelectorAll(nextButtons, "[data-action='onboarding-next']");
    ASSERT_FALSE(nextButtons.empty());
    Click(controller, nextButtons.front());
    EXPECT_EQ(onboarding.Step(), 2);

    nextButtons.clear();
    OnboardingDocument(controller)->QuerySelectorAll(nextButtons, "[data-action='onboarding-next']");
    ASSERT_FALSE(nextButtons.empty());
    Click(controller, nextButtons.front());
    EXPECT_EQ(onboarding.Step(), 3);

    Rml::ElementList finishButtons;
    OnboardingDocument(controller)->QuerySelectorAll(finishButtons, "[data-action='onboarding-finish']");
    ASSERT_FALSE(finishButtons.empty());
    Click(controller, finishButtons.front());
    EXPECT_TRUE(Config::Read().onboarding_completed);
}

TEST_F(RmlUiControllerStateTest, OnboardingWizard_ConnectLiveRanks_FlowAndFallback) {
    WarpDevice warp;
    if (!warp.Create(1280, 800)) GTEST_SKIP() << "WARP not available.";

    auto account = std::make_shared<AccountClient>();
    account->SetOpenUrlForTests([](const std::string&) {});
    OmniNet::SetTransportForTesting([](const OmniNet::Request& omniReq) {
        OmniNet::Response resp;
        if (omniReq.op == OmniNet::Op::AuthStart) {
            resp.status = 200;
            resp.body = R"({
                "device_code": "dev-code-test",
                "user_code": "FALLBACK-123",
                "verification_uri": "/device?user_code=FALLBACK-123",
                "expires_in": 900,
                "poll_interval": 5
            })";
            return resp;
        }
        resp.status = 428;
        resp.body = R"({"error":{"code":"authorization_pending","message":"Pending"}})";
        return resp;
    });

    Config::Update([](ConfigData& c) {
        c.onboarding_completed = false;
        c.account_refresh_token.clear();
        c.account_signed_in_name.clear();
        c.custom_api_key.clear();
    },
                   true);

    auto state = std::make_shared<UiState>();
    RmlUiController controller(state, nullptr, nullptr, nullptr, nullptr, nullptr, account);
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1280, 800, 1.0f));

    auto& onboarding = OnboardingModel(controller);
    onboarding.SetStep(2);
    controller.Update(Config::Read(), false);
    controller.Render();

    EXPECT_EQ(onboarding.Step(), 2);
    EXPECT_FALSE(onboarding.ShowFallback());

    Rml::ElementList signInButtons;
    OnboardingDocument(controller)->QuerySelectorAll(signInButtons, "[data-action='account-sign-in']");
    ASSERT_FALSE(signInButtons.empty());
    Click(controller, signInButtons.front());

    for (int i = 0; i < 200 && account->GetStatus().state != AccountAuthState::AwaitingApproval; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    EXPECT_EQ(account->GetStatus().state, AccountAuthState::AwaitingApproval);

    controller.Update(Config::Read(), false);
    controller.Render();

    EXPECT_FALSE(onboarding.ShowFallback());

    Rml::ElementList fallbackButtons;
    OnboardingDocument(controller)->QuerySelectorAll(fallbackButtons, "[data-action='account-toggle-fallback']");
    ASSERT_FALSE(fallbackButtons.empty());
    Click(controller, fallbackButtons.front());

    EXPECT_TRUE(onboarding.ShowFallback());

    Rml::ElementList cancelButtons;
    OnboardingDocument(controller)->QuerySelectorAll(cancelButtons, "[data-action='account-cancel']");
    ASSERT_FALSE(cancelButtons.empty());
    Click(controller, cancelButtons.front());

    EXPECT_EQ(account->GetStatus().state, AccountAuthState::SignedOut);
    EXPECT_FALSE(onboarding.ShowFallback());
    OmniNet::SetTransportForTesting({});
}

TEST_F(RmlUiControllerStateTest, OnboardingWizard_ConnectLiveRanks_SuccessAndExplicitContinue) {
    WarpDevice warp;
    if (!warp.Create(1280, 800)) GTEST_SKIP() << "WARP not available.";

    auto account = std::make_shared<AccountClient>();

    Config::Update([](ConfigData& c) {
        c.onboarding_completed = false;
        c.account_refresh_token = "mock_token";
        c.account_signed_in_name = "SpeedyPilot";
        c.custom_api_enabled = true;
    },
                   true);
    account->SyncFromConfig();
    EXPECT_TRUE(account->IsSignedIn());

    auto state = std::make_shared<UiState>();
    RmlUiController controller(state, nullptr, nullptr, nullptr, nullptr, nullptr, account);
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1280, 800, 1.0f));

    auto& onboarding = OnboardingModel(controller);
    onboarding.SetStep(2);
    controller.Update(Config::Read(), false);
    controller.Render();

    EXPECT_EQ(onboarding.Step(), 2);

    Rml::ElementList continueButtons;
    OnboardingDocument(controller)->QuerySelectorAll(continueButtons, "[data-action='onboarding-next']");
    ASSERT_FALSE(continueButtons.empty());
    Click(controller, continueButtons.front());

    EXPECT_EQ(onboarding.Step(), 3);
}

TEST_F(RmlUiControllerStateTest, AccountMenuShowsCapturedNamesAndKeepsIdentityValues) {
    WarpDevice warp;
    if (!warp.Create(1280, 800)) GTEST_SKIP() << "WARP not available.";
    const std::string savedId = "Epic|0123456789abcdef0123456789abcdef|0";
    const std::string liveId = "Steam|76561198000000001|0";
    Config::Update([&](ConfigData& c) {
        c.last_primary_id = savedId;
        c.known_primary_ids = {savedId, liveId};
    },
                   false);
    auto state = std::make_shared<UiState>();
    auto db = std::make_shared<DatabaseManager>();
    ASSERT_TRUE(db->Initialize(":memory:"));
    auto worker = std::make_shared<WorkQueue>();
    auto accounts = std::make_shared<AccountManagerService>(db, nullptr, nullptr, worker);
    accounts->Start();
    worker->Drain();
    accounts->ObserveLocalAccount(savedId, "Saved <Player>");
    accounts->ObserveLocalAccount(liveId, "Old name");
    worker->Drain();
    accounts->Stop();

    worker = std::make_shared<WorkQueue>();
    accounts = std::make_shared<AccountManagerService>(db, nullptr, nullptr, worker);
    accounts->Start();
    worker->Drain();
    LiveMatchStoreTestAccess::Update(*state->liveMatch, [&](MatchState& ms) {
        PlayerData player;
        player.primaryId = liveId;
        player.name = "Current player";
        ms.roster[liveId] = player;
    });
    SessionCoreThread core(state);
    core.Start();
    RmlUiController controller(state, nullptr, accounts);
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1280, 800, 1.0f));
    SetSettingsPage(controller, 4);
    state->ui.showMenu = true;
    controller.Update(Config::Read());
    controller.Render();

    const auto choices = IdentityChoices(controller);
    ASSERT_EQ(choices.size(), 3u);
    EXPECT_EQ(choices[0].label, "Auto-detect");
    EXPECT_EQ(choices[1].value, savedId);
    EXPECT_EQ(choices[1].label, "Saved <Player>");
    EXPECT_EQ(choices[2].value, liveId);
    EXPECT_EQ(choices[2].label, "Current player");
    EXPECT_NE(SettingsRoot(controller)->GetInnerRML().find("Saved &lt;Player&gt;"), std::string::npos);
    auto* choose = SettingsRoot(controller)->QuerySelector("[data-action='accounts-open']");
    ASSERT_NE(choose, nullptr);
    Click(controller, choose);
    controller.Update(Config::Read(), false);
    controller.Render();

    auto* use = AccountsDocument(controller)->QuerySelector("[data-action='accounts-use'][data-id='Steam|76561198000000001']");
    ASSERT_NE(use, nullptr);
    ASSERT_TRUE(use->IsVisible());
    Click(controller, use);
    ASSERT_TRUE(WaitForTestCondition([&] { return Config::Read().last_primary_id == liveId; }));
    controller.Update(Config::Read(), false);
    controller.Render();
    EXPECT_EQ(Config::Read().last_primary_id, liveId);
    EXPECT_EQ(state->liveMatch->GetSnapshot()->myPrimaryId, liveId);
    auto* active = AccountsDocument(controller)->QuerySelector("[data-action='accounts-open-detail'][data-id='Steam|76561198000000001']");
    ASSERT_NE(active, nullptr);
    EXPECT_TRUE(active->QuerySelector(".accounts-active-label")->IsVisible());
    EXPECT_FALSE(active->QuerySelector("[data-action='accounts-use']")->IsVisible());
    EXPECT_NE(SettingsRoot(controller)->GetInnerRML().find("Current player"), std::string::npos);

    accounts->ObserveLocalAccount(savedId, "Renamed player");
    controller.Update(Config::Read(), false);
    EXPECT_EQ(IdentityChoices(controller)[1].label, "Renamed player");
    auto* autoDetect = AccountsDocument(controller)->QuerySelector("[data-action='accounts-auto-detect']");
    ASSERT_NE(autoDetect, nullptr);
    Click(controller, autoDetect);
    ASSERT_TRUE(WaitForTestCondition([&] { return Config::Read().last_primary_id.empty(); }));
    controller.Update(Config::Read(), false);
    EXPECT_TRUE(Config::Read().last_primary_id.empty());
    EXPECT_TRUE(state->liveMatch->GetSnapshot()->myPrimaryId.empty());
    worker->Drain();
}
