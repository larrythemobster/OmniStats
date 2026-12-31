#include "core/accounts/AccountManager.hpp"
#include "../SessionTestState.hpp"
#include "../LiveMatchStoreTestAccess.hpp"
#include "../database/TempDirectory.hpp"
#include <gtest/gtest.h>
#include <nlohmann/json.hpp>
#include <d3d11.h>
#include <wrl/client.h>
#include <algorithm>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <chrono>
#include <memory>
#include <string>
#include <thread>

#include <RmlUi/Core.h>
#include <RmlUi/Core/ComputedValues.h>
#include <RmlUi/Core/Context.h>
#include <RmlUi/Core/ElementDocument.h>

#include "../TestWait.hpp"
#include "core/config/Config.hpp"
#include "core/pro/EntitlementService.hpp"
#include "network/api/AccountClient.hpp"
#include "network/omninet/OmniNet.hpp"
#include "network/telemetry/SummaryService.hpp"
#include "pro/ProEngine.hpp"
#include "ui/UiState.hpp"
#include "ui/config/LayoutPresets.hpp"
#include "core/state/LiveMatchStore.hpp"
#include "database/DatabaseManager.hpp"
#include "database/repository/MatchRatingAttributions.hpp"
#include "database/repository/SessionRepository.hpp"
#include "database/sqlite/Statement.hpp"
#include "ui/rml/backend/RmlCapture.hpp"
#include "ui/rml/controller/RmlUiController.hpp"
#include "utils/Storage.hpp"

namespace {
    struct WarpCaptureDevice {
        Microsoft::WRL::ComPtr<ID3D11Device> device;
        Microsoft::WRL::ComPtr<ID3D11DeviceContext> context;
        Microsoft::WRL::ComPtr<ID3D11RenderTargetView> target;

        bool Create(UINT width, UINT height) {
            D3D_FEATURE_LEVEL level;
            if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &device, &level, &context)))
                return false;
            D3D11_TEXTURE2D_DESC desc{};
            desc.Width = width;
            desc.Height = height;
            desc.MipLevels = 1;
            desc.ArraySize = 1;
            desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
            desc.SampleDesc = {1, 0};
            desc.BindFlags = D3D11_BIND_RENDER_TARGET;
            Microsoft::WRL::ComPtr<ID3D11Texture2D> texture;
            if (FAILED(device->CreateTexture2D(&desc, nullptr, &texture))) return false;
            if (FAILED(device->CreateRenderTargetView(texture.Get(), nullptr, &target))) return false;
            const float clear[4] = {0.0f, 0.0f, 0.0f, 1.0f};
            context->OMSetRenderTargets(1, target.GetAddressOf(), nullptr);
            context->ClearRenderTargetView(target.Get(), clear);
            return true;
        }
    };

    // Lets transitions finish so an image shows the page at rest. Endless motion stops at the time limit.
    void Settle(RmlUiController& controller) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(1500);
        do {
            controller.Render();
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        } while (controller.ShouldRender() && std::chrono::steady_clock::now() < deadline);
    }

    void CheckMetricTiles(Rml::Element& root) {
        Rml::ElementList rows;
        root.QuerySelectorAll(rows, ".glance-metrics .metric-row, .metric-pair .mini-metric");
        int visible = 0;
        for (auto* row : rows) {
            if (!row->IsVisible(true)) continue;
            ++visible;
            auto* label = row->QuerySelector(".metric-label, .label");
            auto* value = row->QuerySelector(".metric-value, .value");
            ASSERT_NE(label, nullptr);
            ASSERT_NE(value, nullptr);
            SCOPED_TRACE(label->GetInnerRML());
            EXPECT_LE(label->GetAbsoluteTop() + label->GetOffsetHeight(), value->GetAbsoluteTop() + 1);
            for (auto* line : {label, value}) {
                EXPECT_NEAR(line->GetAbsoluteLeft() + line->GetOffsetWidth() / 2, row->GetAbsoluteLeft() + row->GetOffsetWidth() / 2, 1);
                EXPECT_EQ(line->GetComputedValues().text_align(), Rml::Style::TextAlign::Center);
                EXPECT_LE(line->GetAbsoluteLeft() + line->GetOffsetWidth(), row->GetAbsoluteLeft() + row->GetOffsetWidth() + 1);
            }
            EXPECT_LE(value->GetAbsoluteTop() + value->GetOffsetHeight(), row->GetAbsoluteTop() + row->GetOffsetHeight() + 1);
        }
        EXPECT_GT(visible, 0);
    }

    void SeedEncounters(MatchState& match) {
        auto& mate = match.roster.at("Epic|mate_01");
        mate.hasLifetimeData = true;
        mate.lifetimeWinsWith = 5;
        mate.lifetimeLossesWith = 3;
        mate.lifetimeWinsAgainst = 1;
        mate.lifetimeLossesAgainst = 2;
        auto& opponent = match.roster.at("PS4|opp_01");
        opponent.hasLifetimeData = true;
        opponent.lifetimeWinsAgainst = 4;
        opponent.lifetimeLossesAgainst = 2;
        match.roster.at("XboxOne|opp_02").hasLifetimeData = true;
    }

    void SeedMatch(MatchState& game) {
        game.myPrimaryId = "Steam|capture_self";
        game.myTeam = 0;
        game.inMatch = true;
        game.playlistId = 11;
        game.currentMatch.kickoffFirstTouchSecondsSelf = 1.87f;
        game.currentMatch.kickoffFirstTouchSecondsOthers = 1.95f;

        PlayerData self;
        self.primaryId = "Steam|capture_self";
        self.name = "Northstar";
        self.playlistMatches["2v2"] = 186;
        self.playlistStreaks["2v2"] = 3;
        self.totalWins = 102;
        self.team = 0;
        self.mmr = 1250;
        self.rankTier = "Champion II Div III";
        self.playlists["2v2"] = self.mmr;
        self.playlistTiers["2v2"] = self.rankTier;
        self.fetched = true;
        game.roster[self.primaryId] = self;

        PlayerData mate;
        mate.primaryId = "Epic|mate_01";
        mate.name = "Kestrel";
        mate.playlistMatches["2v2"] = 324;
        mate.playlistStreaks["2v2"] = -2;
        mate.totalWins = 178;
        mate.team = 0;
        mate.mmr = 1230;
        mate.rankTier = "Champion II Div II";
        mate.playlists["2v2"] = mate.mmr;
        mate.playlistTiers["2v2"] = mate.rankTier;
        mate.fetched = true;
        game.roster[mate.primaryId] = mate;

        PlayerData opp1;
        opp1.primaryId = "PS4|opp_01";
        opp1.name = "Orbit";
        opp1.playlistMatches["2v2"] = 143;
        opp1.playlistStreaks["2v2"] = 1;
        opp1.totalWins = 76;
        opp1.team = 1;
        opp1.mmr = 1260;
        opp1.rankTier = "Champion II Div III";
        opp1.playlists["2v2"] = 1260;
        opp1.playlistTiers["2v2"] = "Champion II Div III";
        opp1.fetched = true;
        game.roster[opp1.primaryId] = opp1;

        PlayerData opp2;
        opp2.primaryId = "XboxOne|opp_02";
        opp2.name = "Drift";
        opp2.playlistMatches["2v2"] = 257;
        opp2.totalWins = 139;
        opp2.team = 1;
        opp2.mmr = 1240;
        opp2.rankTier = "Champion II Div II";
        opp2.playlists["2v2"] = 1240;
        opp2.playlistTiers["2v2"] = "Champion II Div II";
        opp2.fetched = true;
        game.roster[opp2.primaryId] = opp2;

        game.sessionTotals.wins = 5;
        game.sessionTotals.losses = 2;
        game.sessionTotals.goals = 12;
        game.sessionTotals.saves = 8;
        game.sessionTotals.assists = 6;
        game.sessionTotals.demos = 4;
        game.sessionGamemodes["2v2"] = {5, 2, 7};
    }

    void SeedCaptureFixtureState(UiState& state) {
        state.status->statsApiConnection = StatsApiConfig::Connection::Receiving;
        LiveMatchStoreTestAccess::Update(*state.liveMatch, [](MatchState& match) {
            SeedMatch(match);
            match.mmrOwnerPrimaryId = match.myPrimaryId;
            const int deltas[] = {14, 14, -10, 14, -10, 14, 14};
            match.sessionTotals.totalMmrChange = 50;
            int rating = 1200;
            int64_t ordinal = 0;
            for (const int delta : deltas) {
                rating += delta;
                ++ordinal;
                AddGraphFixtureMatch(match, match.myPrimaryId, "2v2", "capture-" + std::to_string(ordinal),
                                     rating, ordinal, delta, 1200, "capture");
            }
        });
    }
}

TEST(UiCapture, EmitOverlayAndDashboardScreenshots) {
    const char* envDir = std::getenv("OMNISTATS_CAPTURE_DIR");
    std::filesystem::path outDir;
    if (envDir && *envDir) {
        outDir = envDir;
    } else {
        outDir = std::filesystem::temp_directory_path() / "OmniStatsUiCaptures";
    }
    std::error_code ec;
    std::filesystem::create_directories(outDir, ec);

    WarpCaptureDevice warp;
    if (!warp.Create(1920, 1080)) {
        GTEST_SKIP() << "WARP not available.";
    }

    Storage::InitializeEnvironment();
    const ConfigData original = Config::Read();
    Config::Update([](ConfigData& c) {
        c.last_primary_id.clear();
        c.graph_mmr_category = "2v2";
        c.enable_mmr_tracking = true;
        c.onboarding_completed = true;
        c.privacy_policy_accepted_version = Config::CurrentPrivacyPolicyVersion;
        c.terms_accepted_version = Config::CurrentTermsVersion;
        c.account_link_prompt_shown = true;
    },
                   true);

    auto state = std::make_shared<UiState>();
    SeedCaptureFixtureState(*state);
    LiveMatchStoreTestAccess::Update(*state->liveMatch, [](MatchState& match) {
        match.currentMatch.goals = 3;
        match.currentMatch.goalsSelf = 1;
        match.currentMatch.saves = 6;
        match.currentMatch.savesSelf = 2;
        match.currentMatch.shots = 10;
        match.currentMatch.shotsSelf = 4;
        match.currentMatch.assists = 3;
        match.currentMatch.demos = 5;
        match.currentMatch.demosSelf = 1;
        match.currentMatch.demoedSelf = 2;
        match.currentMatch.crossbars = 2;
        match.currentMatch.crossbarsSelf = 2;
        match.currentMatch.maxGoalSpeed = 132.0f;
        match.currentMatch.maxGoalSpeedSelf = 95.0f;
        match.lastGoalSpeed = 111.0f;
        match.lastGoalSpeedSelf = 95.0f;
        match.currentMatch.maxBallSpeed = 145.0f;
        match.currentMatch.maxBallSpeedSelf = 128.0f;
        match.currentMatch.fastestGoalTime = 7.2f;
        match.currentMatch.fastestGoalTimeSelf = 11.4f;
    });

    // 1. Capture Overlay view
    {
        ConfigData config = Config::Read();
        config.second_monitor_mode = false;
        config.show_running_indicator = false;
        config.overlay_layout = OverlayLayout::DefaultOverlayLayout();
        state->SetOverlayVisible(true);

        RmlUiController controller(state, nullptr);
        ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1920, 1080, 1.0f));
        controller.Update(config, true);
        controller.Render();

        const float clear[4] = {0.0f, 0.0f, 0.0f, 0.0f};
        const auto capture = [&](const char* filename) {
            warp.context->OMSetRenderTargets(1, warp.target.GetAddressOf(), nullptr);
            Settle(controller);
            warp.context->ClearRenderTargetView(warp.target.Get(), clear);
            controller.Render();
            std::string err;
            EXPECT_TRUE(RmlCapture::SaveBoundRenderTargetRegion(warp.context.Get(), 0, 0, 1920, 1080, 0.0f, (outDir / filename).wstring(), err)) << err;
        };
        capture("overlay.png");

        state->ui.h2hExpanded = true;
        controller.Update(config, true);
        capture("overlay-live-stats.png");
        state->ui.h2hExpanded = false;
        for (const auto& choice : LayoutPresets::kChoices) {
            if (std::string_view(choice.key) == "custom") continue;
            ASSERT_TRUE(LayoutPresets::Apply(config, choice.key, 1920, 1080));
            controller.Update(config, true);
            capture(("overlay-" + std::string(choice.key) + ".png").c_str());
        }
    }

    // 2. Capture Dashboard view
    {
        ConfigData config = Config::Read();
        config.show_account_wins_overlay = true;
        LiveMatchStoreTestAccess::Update(*state->liveMatch, SeedEncounters);
        config.second_monitor_mode = true;
        config.show_running_indicator = false;
        config.second_monitor_show_roster = true;
        config.use_rank_icons = true;
        config.use_roman_numerals = true;
        state->SetOverlayVisible(false);

        RmlUiController controller(state, nullptr);
        ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1920, 1080, 1.0f));
        controller.Update(config, true);
        controller.Render();

        const float clear[4] = {0.0f, 0.0f, 0.0f, 1.0f};
        const auto capture = [&](const char* filename) {
            warp.context->OMSetRenderTargets(1, warp.target.GetAddressOf(), nullptr);
            Settle(controller);
            warp.context->ClearRenderTargetView(warp.target.Get(), clear);
            controller.Render();
            std::string err;
            const auto size = Rml::GetContext("omnistats")->GetDimensions();
            EXPECT_TRUE(RmlCapture::SaveBoundRenderTargetRegion(warp.context.Get(), 0, 0, size.x, size.y, 0.0f, (outDir / filename).wstring(), err)) << err;
        };
        capture("dashboard.png");
        controller.Resize(1280, 720, 1.0f);
        controller.Update(config, true);
        capture("dashboard-720.png");
        controller.Resize(1920, 1080, 1.0f);

        const auto colors = Themes::Read(config);
        for (const auto& preset : Themes::Presets()) {
            Themes::Apply(config, preset.colors);
            controller.Update(config, true);
            capture(("dashboard-theme-" + std::string(preset.id) + ".png").c_str());
        }
        Themes::Apply(config, colors);

        config.use_rank_icons = false;
        controller.Update(config, true);
        capture("dashboard-named-ranks.png");
        config.use_rank_icons = true;
        for (const auto& choice : LayoutPresets::kChoices) {
            if (std::string_view(choice.key) == "custom") continue;
            ASSERT_TRUE(LayoutPresets::Apply(config, choice.key, 1920, 1080));
            controller.Update(config, true);
            capture(("dashboard-" + std::string(choice.key) + ".png").c_str());
        }
    }
    Config::Update([&](ConfigData& c) { c = original; }, true);
}

TEST(UiCapture, EmitGuideScreenshots) {
    const char* dir = std::getenv("OMNISTATS_CAPTURE_DIR");
    if (!dir || !*dir) GTEST_SKIP() << "Set OMNISTATS_CAPTURE_DIR to export guide images.";
    std::filesystem::create_directories(dir);
    WarpCaptureDevice warp;
    if (!warp.Create(1440, 900)) GTEST_SKIP() << "WARP not available.";

    Storage::InitializeEnvironment();
    const ConfigData original = Config::Read();
    const auto capturePanel = [&](bool wizard, bool prompt) {
        const int width = wizard ? 680 : 1440;
        const int height = wizard ? 540 : 900;
        Config::Update([&](ConfigData& c) {
            c = ConfigData{};
            c.onboarding_completed = !wizard;
            c.account_link_prompt_shown = true;
            c.optin_prompt_shown = true;
            c.privacy_policy_accepted_version = Config::CurrentPrivacyPolicyVersion;
            c.terms_accepted_version = Config::CurrentTermsVersion;
            c.show_running_indicator = false;
        },
                       true);
        auto state = std::make_shared<UiState>();
        state->ui.showMenu = !wizard && !prompt;
        state->status->statsApiChecked = wizard || prompt;
        if (wizard || prompt) {
            auto& result = state->status->statsApiResult;
            result.path = "C:\\Steam\\steamapps\\common\\rocketleague\\TAGame\\Config\\DefaultStatsAPI.ini";
            result.launcher = "Steam";
            result.installations = {{"Steam", result.path}, {"Epic Games", "D:\\Epic Games\\rocketleague\\TAGame\\Config\\DefaultStatsAPI.ini"}};
            result.status = StatsApiConfig::Status::DisabledPacketSendRate;
        }
        std::shared_ptr<DatabaseManager> guideDb;
        if (!wizard && !prompt) {
            guideDb = std::make_shared<DatabaseManager>();
            ASSERT_TRUE(guideDb->Initialize(":memory:"));
        }
        RmlUiController controller(state, guideDb);
        ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), width, height, 1.0f));
        auto* context = Rml::GetContext("omnistats");
        ASSERT_NE(context, nullptr);
        const auto find = [&](const char* selector) -> Rml::Element* {
            controller.Update(Config::Read(), false);
            controller.Render();
            for (int i = 0; i < context->GetNumDocuments(); ++i) {
                auto* element = context->GetDocument(i)->QuerySelector(selector);
                if (element && element->IsVisible()) return element;
            }
            return nullptr;
        };
        const auto capture = [&](const char* file, bool settle = true) {
            const float clear[4] = {};
            warp.context->OMSetRenderTargets(1, warp.target.GetAddressOf(), nullptr);
            if (settle) Settle(controller);
            warp.context->ClearRenderTargetView(warp.target.Get(), clear);
            controller.Render();
            std::string error;
            const auto size = context->GetDimensions();
            EXPECT_TRUE(RmlCapture::SaveBoundRenderTargetRegion(warp.context.Get(), 0, 0, size.x, size.y, 0.0f,
                                                                (std::filesystem::path(dir) / file).wstring(), error))
                << error;
        };
        if (prompt) {
            ASSERT_TRUE(WaitForTestCondition([&] {
                auto* card = find(".prompt-card");
                return card && card->GetProperty<float>("opacity") == 1.0f;
            }));
            capture("stats-api-prompt.png");
        } else if (wizard) {
            ASSERT_TRUE(WaitForTestCondition([&] {
                auto* window = find(".wizard-window");
                return window && window->GetProperty<float>("opacity") == 1.0f;
            }));
            capture("stats-api-wizard.png");
            auto* next = find("[data-action='onboarding-next']");
            ASSERT_NE(next, nullptr);
            next->DispatchEvent("click", {});
            ASSERT_NE(find("[data-action='onboarding-layout']"), nullptr);
            ASSERT_TRUE(WaitForTestCondition([&] {
                auto* window = find(".wizard-window");
                return window && window->GetProperty<float>("opacity") == 1.0f;
            }));
            capture("setup-wizard.png");
        } else {
            const auto settings = [&](int page, const char* control, const char* file) {
                const auto selector = "[data-action='settings-page'][data-page='" + std::to_string(page) + "']";
                auto* button = find(selector.c_str());
                if (!button) {
                    auto* expand = find("[data-action='settings-more']");
                    ASSERT_NE(expand, nullptr);
                    expand->DispatchEvent("click", {});
                    button = find(selector.c_str());
                }
                ASSERT_NE(button, nullptr);
                button->DispatchEvent("click", {});
                ASSERT_NE(find(control), nullptr);
                capture(file);
            };
            Config::Update([](ConfigData& c) {
                c.onboarding_checklist_pending = true;
                c.onboarding_layout_chosen = false;
                c.onboarding_connection_verified = false;
            },
                           false);
            controller.Update(Config::Read(), true);
            const auto checkFirstMatch = [&] {
                auto* help = find(".first-match-instruction");
                auto* action = find(".first-match-checklist button");
                auto* setup = find(".quick-setup");
                ASSERT_NE(help, nullptr);
                ASSERT_NE(action, nullptr);
                ASSERT_NE(setup, nullptr);
                auto* shortcut = find(".layout-options .setting-help");
                auto* footer = find(".settings-footer");
                ASSERT_NE(shortcut, nullptr);
                ASSERT_NE(footer, nullptr);
                EXPECT_NE(shortcut->GetInnerRML().find(SettingsPages::OverlayBindings(Config::Read())), std::string::npos);
                EXPECT_LE(shortcut->GetAbsoluteTop() + shortcut->GetOffsetHeight(), footer->GetAbsoluteTop());
                EXPECT_GE(help->GetClientWidth(), setup->GetClientWidth() * 0.95f);
                EXPECT_LE(help->GetOffsetHeight(), help->GetComputedValues().line_height().value * 2 + 1);
                EXPECT_LE(help->GetAbsoluteTop() + help->GetOffsetHeight(), action->GetAbsoluteTop());
                EXPECT_LE(action->GetAbsoluteTop() + action->GetOffsetHeight(), setup->GetAbsoluteTop());
            };
            checkFirstMatch();
            capture("first-match-checklist.png");
            controller.Resize(800, 600, 1.25f);
            controller.Update(Config::Read(), true);
            checkFirstMatch();
            capture("first-match-compact.png");
            controller.Resize(width, height, 1.0f);
            Config::Update([](ConfigData& c) { c.onboarding_checklist_pending = false; }, false);
            controller.Update(Config::Read(), true);
            settings(0, "[data-setting='display_mode']", "settings-essentials.png");
            const auto checkPreview = [&] {
                auto* map = find(".settings-page .layout-map");
                auto* nav = find(".settings-window .settings-nav");
                ASSERT_NE(map, nullptr);
                ASSERT_NE(nav, nullptr);
                EXPECT_LE(nav->GetScrollHeight(), nav->GetClientHeight() + 1);
                Rml::ElementList stacks;
                map->QuerySelectorAll(stacks, ".layout-stack");
                ASSERT_FALSE(stacks.empty());
                for (auto* stack : stacks) {
                    EXPECT_LE(stack->GetAbsoluteTop() + stack->GetOffsetHeight(), map->GetAbsoluteTop() + map->GetOffsetHeight() + 1);
                    EXPECT_LE(stack->GetAbsoluteLeft() + stack->GetOffsetWidth(), map->GetAbsoluteLeft() + map->GetOffsetWidth() + 1);
                }
            };
            checkPreview();
            const auto identify = [&](const char* name, const char* id, const char* label) {
                auto* card = find((".layout-map [data-card='" + std::string(id) + "']").c_str());
                ASSERT_NE(card, nullptr);
                const auto center = card->GetAbsoluteOffset() + card->GetBox().GetSize() * 0.5f;
                context->ProcessMouseMove(static_cast<int>(center.x), static_cast<int>(center.y), 0);
                controller.Update(Config::Read(), false);
                controller.Render();
                auto* tip = card->QuerySelector(".tooltip-bubble");
                ASSERT_NE(tip, nullptr);
                ASSERT_TRUE(tip->IsVisible(true));
                EXPECT_NE(tip->GetInnerRML().find(label), std::string::npos);
                auto* window = find(".settings-window");
                ASSERT_NE(window, nullptr);
                EXPECT_GE(tip->GetAbsoluteLeft(), window->GetAbsoluteLeft());
                EXPECT_LE(tip->GetAbsoluteLeft() + tip->GetOffsetWidth(), card->GetAbsoluteLeft());
                EXPECT_LE(tip->GetScrollWidth(), tip->GetClientWidth() + 1);
                EXPECT_LE(tip->GetAbsoluteTop() + tip->GetOffsetHeight(), find(".layout-caption")->GetAbsoluteTop());
                capture(name);
                context->ProcessMouseMove(0, 0, 0);
                controller.Render();
                EXPECT_FALSE(tip->IsVisible(true));
            };
            identify("settings-identify-card.png", "live-roster", "Roster");
            identify("settings-identify-edge.png", "previous-games", "Previous Games");
            const auto custom = Config::Read();
            for (const auto& choice : LayoutPresets::kChoices) {
                if (std::string_view(choice.key) == "custom") continue;
                SCOPED_TRACE(choice.key);
                Config::Update([&](ConfigData& c) { EXPECT_TRUE(LayoutPresets::Apply(c, choice.key, static_cast<float>(width), static_cast<float>(height))); }, false);
                controller.Update(Config::Read(), true);
                checkPreview();
                capture(("settings-preset-" + std::string(choice.key) + ".png").c_str());
            }
            Config::Update([&](ConfigData& c) {
                c = custom;
                c.second_monitor_mode = true;
            },
                           false);
            controller.Update(Config::Read(), true);
            auto* desk = find(".settings-page .layout-map.desk");
            ASSERT_NE(desk, nullptr);
            auto* columns = desk->QuerySelector(".layout-columns");
            ASSERT_NE(columns, nullptr);
            EXPECT_GE(columns->GetOffsetWidth(), desk->GetClientWidth() * 0.9f);
            ASSERT_NE(find(".settings-page [data-action='dashboard-edit']"), nullptr);
            checkPreview();
            capture("settings-dashboard-home.png");
            identify("settings-dashboard-identify.png", "live-roster", "Roster");
            auto* dragFrom = find(".desk [data-card='live-roster']");
            auto* dragTo = find(".desk [data-card='session']");
            ASSERT_NE(dragFrom, nullptr);
            ASSERT_NE(dragTo, nullptr);
            const auto pointAt = [&](Rml::Element* element) {
                const auto p = element->GetAbsoluteOffset() + element->GetBox().GetSize() * 0.5f;
                context->ProcessMouseMove(static_cast<int>(p.x), static_cast<int>(p.y), 0);
            };
            pointAt(dragFrom);
            context->ProcessMouseButtonDown(0, 0);
            pointAt(dragTo);
            capture("settings-dashboard-drag.png", false);
            ASSERT_TRUE(controller.ProcessWindowMessage(nullptr, WM_KEYDOWN, VK_ESCAPE, 0));
            context->ProcessMouseButtonUp(0, 0);
            controller.Render();
            EXPECT_EQ(find("[data-action='preview-hide']"), nullptr);
            auto* streaks = find(".layout-map [data-card='streaks']");
            ASSERT_NE(streaks, nullptr);
            pointAt(streaks);
            context->ProcessMouseButtonDown(0, 0);
            context->ProcessMouseButtonUp(0, 0);
            auto* hide = find("[data-action='preview-hide']");
            ASSERT_NE(hide, nullptr);
            capture("settings-dashboard-selection.png");
            hide->DispatchEvent("click", {});
            auto* hidden = find("[data-action='preview-hidden']");
            ASSERT_NE(hidden, nullptr);
            hidden->DispatchEvent("click", {});
            auto* restore = find("[data-action='preview-restore'][data-card='streaks']");
            ASSERT_NE(restore, nullptr);
            EXPECT_LE(restore->GetScrollWidth(), restore->GetClientWidth() + 1);
            EXPECT_GE(restore->GetOffsetWidth(), find(".layout-caption")->GetClientWidth() * 0.9f);
            capture("settings-dashboard-restore.png");
            restore->DispatchEvent("click", {});
            ASSERT_NE(find(".layout-map [data-card='streaks']"), nullptr);
            auto* matchBlock = find(".desk [data-card='live-match']");
            dragFrom = find(".desk [data-card='live-roster']");
            ASSERT_NE(matchBlock, nullptr);
            ASSERT_NE(dragFrom, nullptr);
            const auto savedLayout = Config::Read().dashboard_layout;
            pointAt(dragFrom);
            context->ProcessMouseButtonDown(0, 0);
            context->ProcessMouseMove(static_cast<int>(matchBlock->GetAbsoluteLeft() + matchBlock->GetOffsetWidth() * 0.5f),
                                      static_cast<int>(matchBlock->GetAbsoluteTop() + matchBlock->GetOffsetHeight() * 0.75f), 0);
            context->ProcessMouseButtonUp(0, 0);
            capture("settings-dashboard-land.png", false);
            ASSERT_TRUE(WaitForTestCondition([&] {
                controller.Render();
                return !controller.ShouldRender();
            }));
            capture("settings-dashboard-settled.png");
            Config::Update([&](ConfigData& c) {
                c.dashboard_layout = savedLayout;
                c.second_monitor_mode = false;
            },
                           false);
            controller.Update(Config::Read(), true);
            auto* more = find("[data-action='settings-more']");
            ASSERT_NE(more, nullptr);
            auto* subtitle = more->QuerySelector(".settings-more-hint");
            ASSERT_NE(subtitle, nullptr);
            pointAt(subtitle);
            context->ProcessMouseButtonDown(0, 0);
            context->ProcessMouseButtonUp(0, 0);
            ASSERT_NE(find("[data-setting='run_on_startup']"), nullptr);
            auto* morePage = find(".settings-page");
            ASSERT_NE(morePage, nullptr);
            EXPECT_LE(morePage->GetScrollHeight(), morePage->GetClientHeight() + 1);
            context->ProcessMouseMove(0, 0, 0);
            ASSERT_TRUE(WaitForTestCondition([&] {
                controller.Render();
                return !controller.ShouldRender();
            }));
            capture("settings-more.png");
            settings(2, "[data-setting='ui_scale']", "settings-appearance.png");
            auto* apply = find("[data-action='theme-apply']");
            EXPECT_TRUE(!apply || !apply->IsVisible(true));
            settings(12, "[data-setting='streaming_enabled']", "settings-obs-off.png");
            settings(10, "[data-setting='stats_api_startup_behavior']", "stats-api-settings.png");
            settings(5, "[data-setting='optin_summaries']", "privacy-settings.png");
            auto* review = find("[data-action='delete-history']");
            ASSERT_NE(review, nullptr);
            review->ScrollIntoView(false);
            capture("privacy-delete-review.png");
            review->Click();
            ASSERT_TRUE(WaitForTestCondition([&] { return find("[data-action='confirm-delete-history']") != nullptr; }));
            EXPECT_EQ(context->GetFocusElement(), find("[data-action='cancel-delete-history']"));
            capture("privacy-confirmation.png");
            EXPECT_TRUE(controller.ProcessWindowMessage(nullptr, WM_KEYDOWN, VK_ESCAPE, 0));
            EXPECT_EQ(find("[data-action='confirm-delete-history']"), nullptr);
            EXPECT_TRUE(state->ui.showMenu);
            settings(8, "[data-setting='graph_default_lifetime']", "rank-settings.png");
            settings(9, "[data-setting='auto_save_replays']", "replay-settings.png");
            settings(6, "[data-action='toggle-card-details']", "card-settings.png");
            find("[data-action='toggle-card-details']")->Click();
            ASSERT_NE(find("[data-setting^='widget_enabled:']"), nullptr);
            capture("card-editor.png");
            auto* cardSearch = find(".settings-search");
            ASSERT_NE(cardSearch, nullptr);
            ASSERT_TRUE(cardSearch->Focus());
            for (char ch : std::string("demolition"))
                controller.ProcessWindowMessage(nullptr, WM_CHAR, ch, 0);
            ASSERT_NE(find(".settings-nav [data-card='demos']"), nullptr);
            capture("settings-find-card.png");
            ASSERT_TRUE(controller.ProcessWindowMessage(nullptr, WM_KEYDOWN, VK_RETURN, 0));
            auto* timing = find("[data-setting='widget_vis_mode:demos']");
            ASSERT_NE(timing, nullptr);
            EXPECT_EQ(context->GetFocusElement(), timing);
            capture("settings-edit-card.png");
            settings(3, "[data-action='capture-bind']", "controls.png");
            settings(7, "[data-setting='reset_session_on_close']", "sessions.png");
            settings(0, "[data-setting='display_mode']", "display-mode.png");
            controller.Resize(800, 600, 1.25f);
            controller.Update(Config::Read(), true);
            checkPreview();
            capture("settings-compact.png");
            identify("settings-compact-identify.png", "lobby-ranks", "Lobby Ranks");
            auto* input = find(".settings-search");
            ASSERT_NE(input, nullptr);
            ASSERT_TRUE(input->Focus());
            for (char ch : std::string("font"))
                controller.ProcessWindowMessage(nullptr, WM_CHAR, ch, 0);
            ASSERT_TRUE(controller.ProcessWindowMessage(nullptr, WM_KEYDOWN, VK_DOWN, 0));
            ASSERT_NE(find(".settings-nav button.active"), nullptr);
            capture("settings-search.png");
            ASSERT_TRUE(controller.ProcessWindowMessage(nullptr, WM_KEYDOWN, VK_ESCAPE, 0));
            find("[data-action='settings-more']")->Click();
            ASSERT_NE(find(".settings-directory"), nullptr);
            capture("settings-compact-more.png");
            settings(2, "[data-setting='ui_scale']", "appearance-compact.png");
            auto* light = find("[data-theme-id='light']");
            ASSERT_NE(light, nullptr);
            light->Click();
            ASSERT_NE(find("[data-action='theme-apply']"), nullptr);
            capture("settings-light-preview.png");
            settings(0, "[data-setting='display_mode']", "settings-light.png");
            auto* close = find("[data-action='close-settings']");
            ASSERT_NE(close, nullptr);
            EXPECT_EQ(close->GetInnerRML(), "Discard and close");
            const auto revision = Config::Revision();
            close->Click();
            controller.Update(Config::Read(), false);
            EXPECT_FALSE(state->ui.showMenu);
            EXPECT_EQ(Config::Revision(), revision);
        }
    };
    capturePanel(false, true);
    capturePanel(true, false);
    capturePanel(false, false);
    Config::Update([&](ConfigData& c) { c = original; }, true);
}

// Standard soccar pad layout; blue defends negative Y.
static MatchAnalytics CaptureBoostMapAnalytics(const std::string& primaryId) {
    static constexpr std::array<std::array<int, 3>, 34> kPads{{{0, -4240, 0}, {-1792, -4184, 0}, {1792, -4184, 0}, {-3072, -4096, 1}, {3072, -4096, 1}, {-940, -3308, 0}, {940, -3308, 0}, {0, -2816, 0}, {-3584, -2484, 0}, {3584, -2484, 0}, {-1788, -2300, 0}, {1788, -2300, 0}, {-2048, -1036, 0}, {0, -1024, 0}, {2048, -1036, 0}, {-3584, 0, 1}, {-1024, 0, 0}, {1024, 0, 0}, {3584, 0, 1}, {-2048, 1036, 0}, {0, 1024, 0}, {2048, 1036, 0}, {-1788, 2300, 0}, {1788, 2300, 0}, {-3584, 2484, 0}, {3584, 2484, 0}, {0, 2816, 0}, {-940, 3310, 0}, {940, 3308, 0}, {-3072, 4096, 1}, {3072, 4096, 1}, {-1792, 4184, 0}, {1792, 4184, 0}, {0, 4240, 0}}};
    MatchAnalytics a;
    a.playSeconds = 300.0f;
    PlayerAnalytics me;
    me.primaryId = primaryId;
    me.team = 0;
    auto& car = me.car.emplace();
    car.sampledSeconds = 290.0f;
    car.distance = 290.0f * 1450.0f;
    car.boostIntegral = 290.0f * 41.0f;
    car.boostUsed = 1720;
    car.boostCollected = 1690;
    car.zeroBoostSeconds = 31.0f;
    car.fullBoostSeconds = 18.0f;
    car.boostBandSeconds = {96.0f, 78.0f, 61.0f, 55.0f};
    car.slowSeconds = 88.0f;
    car.boostSpeedSeconds = 150.0f;
    car.supersonicSeconds = 52.0f;
    car.groundSeconds = 210.0f;
    car.airSeconds = 58.0f;
    car.wallSeconds = 22.0f;
    car.padsFromPickupEvents = true;
    for (size_t i = 0; i < kPads.size(); ++i) {
        const auto& [x, y, big] = kPads[i];
        a.boostPads.push_back({static_cast<float>(x), static_cast<float>(y), big != 0});
        const bool ownHalf = y < 0;
        const int taken = big ? (ownHalf ? 6 : 2) : static_cast<int>((i * 7) % 5) + (ownHalf ? 1 : 0);
        me.padsTaken.push_back(taken);
        (big ? car.bigPads : car.smallPads) += taken;
        if (!ownHalf) (big ? car.stolenBigPads : car.stolenSmallPads) += taken;
    }
    a.players.push_back(std::move(me));
    return a;
}

enum class ReviewCapture { Off,
                           Active,
                           Preview,
                           Empty };

static void SaveDoublesCatchup(DatabaseManager& db, const LiveMatchSnapshot& live) {
    using namespace database::repository;
    constexpr int64_t start = 1'700'105'000'000LL;
    const auto observed = [](int mmr, int count, int64_t at) {
        return RatingSide{RatingSideState::Observed, mmr, RatingEvidence{"ServerA", at, count, "11", at, at}};
    };
    const RatingSide boundaries[] = {observed(1222, 71, start), {RatingSideState::Estimated, 1213}, observed(1203, 73, start + 600'000), observed(1194, 74, start + 900'000)};
    std::vector<MatchRatingWrite> span;
    for (int i = 0; i < 3; ++i) {
        MatchSaveSnapshot match;
        match.myPrimaryId = live.myPrimaryId;
        match.roster = live.roster;
        match.matchGuid = "doubles-loss-" + std::to_string(i);
        match.playlistId = 11;
        match.arenaName = "Mannfield";
        match.myTeam = 0;
        match.winnerTeam = 1;
        match.validResult = true;
        match.score[0] = i == 0 ? 3 : i == 1 ? 1
                                             : 0;
        match.score[1] = i == 0 ? 5 : 2;
        match.endedAtUnixMs = start + (i + 1) * 300'000;
        match.ratingCapture = MatchRatingCapture{"doubles", i + 1};
        auto& player = match.roster.at(match.myPrimaryId);
        player.rankVerificationSource = "ServerA";
        player.rankReceivedAtMs = match.endedAtUnixMs - 250'000;
        player.playlists["2v2"] = i == 2 ? 1203 : 1222;
        player.playlistMatches["2v2"] = i == 2 ? 73 : 71;
        db.SaveMatch(match);
        span.push_back({*match.ratingCapture, match.matchGuid, match.myPrimaryId, {.ratingKey = "2v2", .segment = "doubles:1", .ordinal = i + 1, .coverage = RatingCoverage::Covered, .pre = boundaries[i], .post = boundaries[i + 1]}});
    }
    ASSERT_TRUE(db.ApplyRatingSpan(span));
}

enum class CardCapture { None,
                         Dashboard,
                         Overlay,
                         Preview };

static void CaptureHistory(bool native, CardCapture cardCapture = CardCapture::None, ReviewCapture review = ReviewCapture::Off) {
    const bool captureCards = cardCapture != CardCapture::None;
    const bool captureOverlay = cardCapture == CardCapture::Overlay;
    WarpCaptureDevice warp;
    if (!warp.Create(1920, cardCapture == CardCapture::Preview ? 1568 : 1080)) GTEST_SKIP() << "WARP not available.";

    const char* envDir = std::getenv("OMNISTATS_CAPTURE_DIR");
    const auto outDir = envDir && *envDir ? std::filesystem::path(envDir)
                                          : std::filesystem::temp_directory_path() / "OmniStatsUiCaptures";
    std::filesystem::create_directories(outDir);

    Storage::InitializeEnvironment();
    const ConfigData original = Config::Read();
    struct RestoreConfig {
        const ConfigData& original;
        ~RestoreConfig() {
            Config::Update([&](ConfigData& c) { c = original; }, true);
        }
    } restore{original};
    Config::Update([&](ConfigData& c) {
        c = ConfigData{};
        c.second_monitor_mode = !captureOverlay;
        c.compact_dashboard = cardCapture == CardCapture::Dashboard;
        if (captureOverlay) c.show_running_indicator = false;
        if (captureCards) {
            c.enable_mmr_tracking = true;
            c.show_account_wins_overlay = true;
        }
        if (captureCards && !captureOverlay) c.graph_default_lifetime = true;
        c.onboarding_completed = true;
        c.privacy_policy_accepted_version = Config::CurrentPrivacyPolicyVersion;
        c.terms_accepted_version = Config::CurrentTermsVersion;
        c.account_link_prompt_shown = true;
    },
                   true);
    auto config = Config::Read();

    auto state = std::make_shared<UiState>();
    std::optional<TempDirectory> replayDir;
    if (review != ReviewCapture::Off) {
        const bool preview = review == ReviewCapture::Preview;
        state->entitlements = std::make_shared<EntitlementService>(nullptr, nullptr);
        state->entitlements->SetSnapshotForTesting(EntitlementSnapshot{
            .state = preview ? EntitlementSnapshot::State::Inactive : EntitlementSnapshot::State::Active,
            .offerEnabled = true,
            .checkedAtUnix = std::time(nullptr)});
    }
    if (captureOverlay)
        SeedCaptureFixtureState(*state);
    else
        LiveMatchStoreTestAccess::Update(*state->liveMatch, SeedMatch);
    if (cardCapture == CardCapture::Preview) state->status->statsApiConnection = StatsApiConfig::Connection::Receiving;
    const auto live = state->liveMatch->GetSnapshot();
    auto db = std::make_shared<DatabaseManager>();
    ASSERT_TRUE(db->Initialize(":memory:"));
    for (int i = 0; i < 4; ++i) {
        MatchSaveSnapshot snap;
        snap.matchGuid = "capture-match-" + std::to_string(i);
        snap.arenaName = i % 2 == 0 ? "DFH Stadium" : "Mannfield";
        snap.playlistId = 11;
        snap.myTeam = 0;
        snap.winnerTeam = i % 2;
        snap.validResult = true;
        snap.score[0] = 3;
        snap.score[1] = i % 2 == 0 ? 1 : 4;
        snap.endedAtUnixMs = 1'700'100'000'000LL + i * 600'000LL;
        snap.durationSeconds = 300.0f;
        snap.myPrimaryId = live->myPrimaryId;
        snap.roster = live->roster;
        constexpr int ratings[] = {1258, 1248, 1260, 1250};
        auto& player = snap.roster.at(snap.myPrimaryId);
        player.mmr = player.playlists["2v2"] = ratings[i];
        constexpr int goals[] = {1, 0, 3, 2};
        constexpr int assists[] = {1, 2, 0, 1};
        player.goals = goals[i];
        player.assists = assists[i];
        player.saves = i;
        player.shots = goals[i] + 2;
        snap.roster.at("Epic|mate_01").goals = snap.score[0] - player.goals;
        if (!native && !captureCards && review != ReviewCapture::Empty) snap.analytics = CaptureBoostMapAnalytics(snap.myPrimaryId);
        if (i == 3 && (review == ReviewCapture::Active || review == ReviewCapture::Preview)) {
            auto& a = *snap.analytics;
            a.kickoffs = {{.playSeconds = 0, .firstTouchTeam = 0, .possessionTeam = 1, .goalTeam = 1}};
            a.goals = {{.playSeconds = 7, .clockSeconds = 293.0f, .team = 1, .scoreAfter = {0, 1}},
                       {.playSeconds = 65, .clockSeconds = 235.0f, .team = 0, .scorerId = snap.myPrimaryId, .scoreAfter = {1, 1}},
                       {.playSeconds = 89, .clockSeconds = 211.0f, .team = 0, .assisterId = snap.myPrimaryId, .scoreAfter = {2, 1}},
                       {.playSeconds = 166, .clockSeconds = 134.0f, .team = 1, .scoreAfter = {2, 2}},
                       {.playSeconds = 225, .clockSeconds = 75.0f, .team = 0, .scorerId = snap.myPrimaryId, .scoreAfter = {3, 2}},
                       {.playSeconds = 281, .clockSeconds = 19.0f, .team = 1, .scoreAfter = {3, 3}},
                       {.playSeconds = 314, .clockSeconds = 14.0f, .overtime = true, .team = 1, .scoreAfter = {3, 4}}};
            a.endedInOvertime = true;
            a.playSeconds = snap.durationSeconds = 314;
            a.endClockSeconds = snap.overtimeSeconds = 14;
            snap.events = {{.type = "epic_save", .observedAtUnixMs = snap.endedAtUnixMs - 202000, .matchClockSeconds = 188.0, .actorId = snap.myPrimaryId},
                           {.type = "demolition", .observedAtUnixMs = snap.endedAtUnixMs - 37000, .matchClockSeconds = 23.0, .actorId = "PS4|opp_01", .secondaryId = snap.myPrimaryId}};
            const auto replay = replayDir.emplace().path / "capture.replay";
            ASSERT_TRUE(std::ofstream(replay) << "capture");
            ASSERT_TRUE(db->RecordDiscoveredReplay(replay.string(), "capture.replay", "CAPTURE-MATCH-3", "skipped"));
            ASSERT_TRUE(db->RecordDiscoveredReplay((replay.parent_path() / "deleted.replay").string(), "deleted.replay", snap.matchGuid, "skipped"));
        }
        db->SaveMatch(snap);
    }
    if (native) {
        using namespace database::repository;
        database::sqlite::Connection conn(db->GetRawDb(), false);
        database::sqlite::Statement match(conn, R"(
            INSERT INTO Matches(id, timestamp, arena, win, match_guid, playlist_id, gamemode,
                                rating_generation, rating_owner, rating_order, our_score, their_score)
            VALUES (?1, datetime(?2,'unixepoch'), 'DFH Stadium', 1, ?3, 11, '2v2', 'capture', ?4, ?5,
                    CASE WHEN ?5 > 1 THEN 2 END, CASE WHEN ?5 > 1 THEN 1 END);
        )");
        database::sqlite::Statement player(conn, "INSERT INTO MatchPlayers(id,match_id,primary_id,name,team,mmr) VALUES(?1,?2,?3,'Local',0,0);");
        MatchRatingAttributions ratings(conn);
        const auto observed = [](int mmr, int count) {
            const int64_t at = 1'700'102'400'000LL + (count - 21) * 600'000LL;
            return RatingSide{RatingSideState::Observed, mmr, RatingEvidence{"Tracker", at, count, "2v2", at, at}};
        };
        for (int i = 0; i < 3; ++i) {
            const int id = 101 + i;
            match.Bind(1, id);
            match.Bind(2, 1'700'102'400 + i * 600);
            match.Bind(3, "capture-native-" + std::to_string(i));
            match.Bind(4, live->myPrimaryId);
            match.Bind(5, i + 1);
            match.Execute();
            match.Reset();
            player.Bind(1, id);
            player.Bind(2, id);
            player.Bind(3, live->myPrimaryId);
            player.Execute();
            player.Reset();
            ratings.Insert(id, {.ratingKey = "2v2", .segment = "capture", .ordinal = i + 1, .coverage = i == 0 ? RatingCoverage::Covered : RatingCoverage::Open, .pre = i == 0 ? observed(1260, 20) : i == 1 ? observed(1271, 21)
                                                                                                                                                                                                             : RatingSide{},
                                .post = i == 0 ? observed(1271, 21) : i == 1 ? RatingSide{RatingSideState::Estimated, 1281}
                                                                             : RatingSide{}});
        }
    }

    if (captureCards) {
        using namespace database::repository;
        MatchSaveSnapshot pending;
        pending.matchGuid = "capture-pending";
        pending.arenaName = "DFH Stadium";
        pending.playlistId = 11;
        pending.myTeam = pending.winnerTeam = 0;
        pending.score[0] = pending.score[1] = 2;
        pending.validResult = true;
        pending.resultPending = true;
        pending.endedAtUnixMs = 1'700'104'200'000LL;
        pending.myPrimaryId = live->myPrimaryId;
        pending.roster = live->roster;
        pending.ratingCapture = MatchRatingCapture{"capture", 4};
        pending.localRating = MatchRatingAttribution{.ratingKey = "2v2", .segment = "capture", .ordinal = 4, .coverage = RatingCoverage::Open, .pendingOutcomeJson = R"({"v":1,"disappeared":false})"};
        db->SaveMatch(pending);
        state->ui.showLifetimeGraph = !captureOverlay;
        state->SetOverlayVisible(captureOverlay);
        state->ui.h2hExpanded = captureOverlay;
    }
    RmlUiController controller(state, db);
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1920, 1080, 1.0f));
    controller.Update(config, false);
    if (!captureCards) controller.OpenHistory();
    auto* context = Rml::GetContext("omnistats");
    ASSERT_NE(context, nullptr);
    const auto find = [&](const char* selector) -> Rml::Element* {
        controller.Update(config, false);
        controller.Render();
        for (int i = 0; i < context->GetNumDocuments(); ++i) {
            if (auto* element = context->GetDocument(i)->QuerySelector(selector); element && element->IsVisible())
                return element;
        }
        return nullptr;
    };
    const auto capture = [&](const char* name) {
        const float clear[4] = {0.0f, 0.0f, 0.0f, captureOverlay ? 0.0f : 1.0f};
        warp.context->OMSetRenderTargets(1, warp.target.GetAddressOf(), nullptr);
        Settle(controller);
        warp.context->ClearRenderTargetView(warp.target.Get(), clear);
        controller.Render();
        std::string error;
        const auto size = context->GetDimensions();
        EXPECT_TRUE(RmlCapture::SaveBoundRenderTargetRegion(warp.context.Get(), 0, 0, size.x, size.y, 0.0f,
                                                            (outDir / name).wstring(), error))
            << error;
    };
    if (captureCards) {
        const auto observed = "[data-match-guid='capture-native-0'] .match-mmr";
        const auto estimated = "[data-match-guid='capture-native-1'] .match-mmr";
        const auto unknown = "[data-match-guid='capture-native-2'] .match-mmr";
        const auto pending = "[data-match-guid='capture-pending'] .match-mmr";
        ASSERT_TRUE(WaitForTestCondition([&] { return find(pending) && (captureOverlay || find(".graph-upgrade-divider")); }));
        ASSERT_NE(find(observed), nullptr);
        ASSERT_NE(find(estimated), nullptr);
        ASSERT_NE(find(unknown), nullptr);
        EXPECT_EQ(find(observed)->GetInnerRML(), "1271 (+11)");
        EXPECT_EQ(find(estimated)->GetInnerRML(), "~1281 (+10)");
        EXPECT_EQ(find(unknown)->GetInnerRML(), "–");
        EXPECT_EQ(find(pending)->GetInnerRML(), "–");
        const auto* pendingResult = find("[data-match-guid='capture-pending'] .match-score");
        ASSERT_NE(pendingResult, nullptr);
        EXPECT_EQ(pendingResult->GetInnerRML(), "Pending");
        ASSERT_NE(find("[data-match-guid='capture-pending'] .match-review-action"), nullptr);
        if (captureOverlay) {
            auto* legacy = find("[data-match-guid='capture-match-3'] .match-mmr");
            ASSERT_NE(legacy, nullptr);
            EXPECT_NE(legacy->GetInnerRML().find("1250 (-10)"), std::string::npos);
            EXPECT_NE(legacy->GetInnerRML().find("Recorded by older versions"), std::string::npos);
            LiveMatchStoreTestAccess::Update(*state->liveMatch, [](MatchState& match) {
                SeedEncounters(match);
                match.currentMatch.goals = 3;
                match.currentMatch.goalsSelf = 1;
                match.currentMatch.shots = 10;
                match.currentMatch.shotsSelf = 4;
                match.currentMatch.saves = 6;
                match.currentMatch.savesSelf = 2;
                match.currentMatch.maxGoalSpeed = 132.0f;
                match.currentMatch.maxGoalSpeedSelf = 95.0f;
            });
            struct Screen {
                int width, height;
                float dpi;
                const char* rosterImage;
                const char* detailsImage;
            };
            for (const auto& [width, height, dpi, rosterImage, detailsImage] : {
                     Screen{1920, 1080, 1.f, "overlay-populated.png", "overlay-expanded.png"},
                     Screen{1280, 720, 1.f, "overlay-populated-720.png", "overlay-720.png"},
                     Screen{1366, 768, 1.25f, "overlay-populated-scaled.png", "overlay-expanded-scaled.png"}}) {
                SCOPED_TRACE(width);
                controller.Resize(width, height, dpi);
                state->ui.h2hExpanded = false;
                auto* roster = find(".overlay-card .roster-header");
                ASSERT_NE(roster, nullptr);
                ASSERT_TRUE(roster->IsVisible(true));
                capture(rosterImage);
                for (const auto* selector : {".overlay-card [data-live-widget='demos']", ".overlay-card [data-live-widget='streaks']"}) {
                    auto* widget = find(selector);
                    ASSERT_NE(widget, nullptr);
                    auto* title = widget->GetParentNode()->QuerySelector(".overlay-widget-title");
                    ASSERT_NE(title, nullptr);
                    EXPECT_GT(title->GetOffsetHeight(), 0.f);
                    EXPECT_LE(title->GetAbsoluteTop() + title->GetOffsetHeight(), widget->GetAbsoluteTop() + 1);
                    CheckMetricTiles(*widget);
                }
                Rml::ElementList streaks;
                roster->GetOwnerDocument()->QuerySelectorAll(streaks, ".overlay-card .player-streak");
                EXPECT_EQ(std::ranges::count_if(streaks, [](auto* streak) { return streak->IsVisible(true); }), 3);
                Rml::ElementList ratings;
                roster->GetOwnerDocument()->QuerySelectorAll(ratings, ".overlay-card .chip-mmr");
                int visibleRatings = 0;
                int visibleRecords = 0;
                for (auto* rating : ratings) {
                    if (!rating->IsVisible(true)) continue;
                    auto* row = rating->Closest(".player-row");
                    ASSERT_NE(row, nullptr);
                    auto* division = row->QuerySelector(".division-emblem");
                    auto* name = row->QuerySelector(".player-name-text");
                    ASSERT_NE(division, nullptr);
                    EXPECT_TRUE(division->IsVisible(true));
                    ASSERT_NE(name, nullptr);
                    EXPECT_GE(name->GetAbsoluteLeft() - division->GetAbsoluteLeft() - division->GetOffsetWidth(), 10 * dpi);
                    auto* platform = row->QuerySelector(".platform");
                    ASSERT_NE(platform, nullptr);
                    EXPECT_TRUE(platform->IsVisible(true));
                    EXPECT_EQ(platform->GetProperty<Rml::Colourb>("background-color").alpha, 0);
                    Rml::ElementList records;
                    row->QuerySelectorAll(records, ".encounter");
                    for (auto* record : records) {
                        if (!record->IsVisible(true)) continue;
                        ++visibleRecords;
                        EXPECT_GT(record->GetAbsoluteLeft(), name->GetAbsoluteLeft() + name->GetOffsetWidth());
                        EXPECT_LT(record->GetAbsoluteLeft() + record->GetOffsetWidth(), rating->GetAbsoluteLeft());
                        EXPECT_LE(record->GetAbsoluteTop() + record->GetOffsetHeight(), row->GetAbsoluteTop() + row->GetOffsetHeight() + 1);
                    }
                    EXPECT_NEAR(rating->GetAbsoluteLeft() + rating->GetOffsetWidth(), row->GetAbsoluteLeft() + row->GetOffsetWidth() - 4 * dpi, 1);
                    ++visibleRatings;
                }
                EXPECT_EQ(visibleRatings, 4);
                EXPECT_EQ(visibleRecords, 3);
                state->ui.h2hExpanded = true;
                auto* stats = find(".overlay-card .match-stats");
                ASSERT_NE(stats, nullptr);
                EXPECT_TRUE(stats->IsVisible(true));
                EXPECT_FALSE(roster->IsVisible(true));
                EXPECT_LT(stats->GetOffsetHeight(), 220 * dpi);
                capture(detailsImage);
                auto* lobby = find(".overlay-card .lobby-rank-table");
                ASSERT_NE(lobby, nullptr);
                EXPECT_LE(lobby->GetScrollWidth(), lobby->GetClientWidth() + 1);
                Rml::ElementList cards;
                stats->GetOwnerDocument()->QuerySelectorAll(cards, ".overlay-card");
                std::erase_if(cards, [](auto* card) { return !card->IsVisible(true); });
                EXPECT_EQ(cards.size(), 4u);
                for (size_t i = 0; i < cards.size(); ++i) {
                    auto* a = cards[i];
                    SCOPED_TRACE(a->GetAttribute("data-container", Rml::String{}));
                    const float x = a->GetAbsoluteLeft(), y = a->GetAbsoluteTop();
                    EXPECT_GT(x, 0);
                    EXPECT_GT(y, 0);
                    EXPECT_LT(x + a->GetOffsetWidth(), width);
                    EXPECT_LT(y + a->GetOffsetHeight(), height);
                    EXPECT_TRUE(x + a->GetOffsetWidth() <= width * .32f || x >= width * .68f);
                    if (x > width * .5f) EXPECT_LE(y + a->GetOffsetHeight(), height * .70f);
                    for (size_t j = 0; j < i; ++j) {
                        auto* b = cards[j];
                        EXPECT_TRUE(x + a->GetOffsetWidth() <= b->GetAbsoluteLeft() || b->GetAbsoluteLeft() + b->GetOffsetWidth() <= x ||
                                    y + a->GetOffsetHeight() <= b->GetAbsoluteTop() || b->GetAbsoluteTop() + b->GetOffsetHeight() <= y)
                            << b->GetAttribute("data-container", Rml::String{});
                    }
                }
            }
            controller.Resize(1920, 1080, 1.0f);
            state->ui.showSessionView = true;
            state->ui.showGraphView = false;
            auto* session = find("[data-card='session-view']");
            ASSERT_NE(session, nullptr);
            capture("overlay-session.png");
            CheckMetricTiles(*session);
            state->ui.showSessionView = false;
            state->ui.dashboardLayoutEditMode = true;
            controller.Update(config, true);
            capture("overlay-edit.png");
            return;
        }
        capture("previous-games.png");
        auto* plot = find(".graph-plot");
        ASSERT_NE(plot, nullptr);
        Rml::ElementList hits;
        plot->QuerySelectorAll(hits, ".graph-hit");
        ASSERT_FALSE(hits.empty());
        auto* last = hits.back();
        const auto center = last->GetAbsoluteOffset() + last->GetBox().GetSize() * 0.5f;
        context->ProcessMouseMove(static_cast<int>(center.x), static_cast<int>(center.y), 0);
        auto* tooltip = last->GetParentNode()->QuerySelector(".tooltip-bubble");
        ASSERT_NE(tooltip, nullptr);
        controller.Render();
        EXPECT_TRUE(tooltip->IsVisible());
        EXPECT_NE(tooltip->GetInnerRML().find("1281 MMR (~+10)"), std::string::npos);
        capture("lifetime-graph.png");

        context->ProcessMouseMove(0, 0, 0);
        ASSERT_NO_FATAL_FAILURE(SaveDoublesCatchup(*db, *live));
        LiveMatchStoreTestAccess::Update(*state->liveMatch, [](MatchState& match) {
            match.currentMatch.maxGoalSpeed = 132.0f;
            match.currentMatch.maxGoalSpeedSelf = 95.0f;
            match.currentMatch.maxBallSpeed = 145.0f;
            match.currentMatch.maxBallSpeedSelf = 128.0f;
            match.currentMatch.goals = 3;
            match.currentMatch.goalsSelf = 1;
            match.currentMatch.shots = 10;
            match.currentMatch.shotsSelf = 4;
            match.sessionTotals.teamGoals = 20;
            match.sessionTotals.goalParticipations = 18;
            match.sessionTotals.totalMmrChange = -28;
            auto& player = match.roster.at(match.myPrimaryId);
            player.mmr = player.playlists["2v2"] = 1194;
            SeedEncounters(match);
        });
        controller.Resize(1071, 1032, 1.0f);
        ASSERT_TRUE(WaitForTestCondition([&] {
            auto* dash = find(".dashboard-content");
            return dash && dash->QuerySelector("[data-match-guid='doubles-loss-2']") &&
                   dash->QuerySelector(".graph-plot") && dash->GetInnerRML().find("1194 MMR (-9)") != std::string::npos;
        }));
        auto* dash = find(".dashboard-content");
        ASSERT_NE(dash, nullptr);
        const auto assertLoss = [&](int index, const char* cell, const char* tooltipText) {
            auto* value = dash->QuerySelector("[data-match-guid='doubles-loss-" + std::to_string(index) + "'] .match-mmr");
            ASSERT_NE(value, nullptr);
            EXPECT_EQ(value->GetInnerRML(), cell);
            EXPECT_NE(dash->QuerySelector(".graph-plot")->GetInnerRML().find(tooltipText), std::string::npos) << tooltipText;
        };
        assertLoss(0, "~1213 (-9)", "1213 MMR (~-9)");
        assertLoss(1, "1203 (~-10)", "1203 MMR (~-10)");
        assertLoss(2, "1194 (-9)", "1194 MMR (-9)");
        if (cardCapture == CardCapture::Preview) {
            const auto preview = [&](int width, int height, const char* name, bool expectFit = true) {
                SCOPED_TRACE(name);
                controller.Resize(width, height, 1.0f);
                controller.Update(config, true);
                capture(name);
                auto* body = find(".dashboard-content");
                ASSERT_NE(body, nullptr);
                EXPECT_LE(body->GetScrollWidth(), body->GetClientWidth() + 1);
                if (expectFit) {
                    EXPECT_LE(body->GetScrollHeight(), body->GetClientHeight() + 1);
                    auto* rank = body->QuerySelector(".dashboard-widget[data-widget='rank-progress']");
                    ASSERT_NE(rank, nullptr);
                    EXPECT_NEAR(rank->GetOffsetWidth(), rank->GetParentNode()->GetClientWidth(), 1.f);
                    Rml::ElementList widgets;
                    body->QuerySelectorAll(widgets, ".dashboard-widget");
                    for (auto* card : widgets) {
                        SCOPED_TRACE(card->GetAttribute<Rml::String>("data-widget", ""));
                        EXPECT_NE(card->QuerySelector(".live-widget"), nullptr);
                        EXPECT_GT(card->GetOffsetHeight(), 0.f);
                        EXPECT_LE(card->GetAbsoluteTop() + card->GetOffsetHeight(), body->GetAbsoluteTop() + body->GetClientHeight() + 1);
                    }
                }
                CheckMetricTiles(*body);
            };
            preview(1135, 1568, "dashboard-portrait.png");
            preview(1920, 1080, "dashboard-desktop.png");
            config.raised_cards = false;
            preview(1920, 1080, "dashboard-flat.png");
            config.raised_cards = true;
            preview(1366, 768, "dashboard-768.png");
            preview(1280, 720, "dashboard-720.png");
            preview(800, 600, "dashboard-narrow.png", false);
            using Id = DashboardLayout::WidgetId;
            for (const auto id : {Id::SessionStats, Id::StreaksStats, Id::DemoTracker})
                config.card_text_percent[static_cast<size_t>(id)] = ConfigData::CardTextPercentOptions.back();
            preview(1135, 1568, "dashboard-large-text.png", false);
            config.card_text_percent.fill(100);
            config.dashboard_layout.widgets = {
                {Id::LiveRoster, DashboardLayout::Zone::Left, 0},
                {Id::LiveMatchStats, DashboardLayout::Zone::Left, 1},
                {Id::PreviousGames, DashboardLayout::Zone::Left, 2},
                {Id::DemoTracker, DashboardLayout::Zone::Right, 0},
                {Id::MmrGraph, DashboardLayout::Zone::Right, 1, 203.f},
                {Id::StreaksStats, DashboardLayout::Zone::Right, 2},
                {Id::RankProgress, DashboardLayout::Zone::Right, 3},
                {Id::SessionStats, DashboardLayout::Zone::Right, 4},
                {Id::LobbyRanks, DashboardLayout::Zone::Right, 5},
                {Id::GamemodeBreakdown, DashboardLayout::Zone::Hidden, 0}};
            preview(1280, 720, "dashboard-reordered-720.png");
            preview(1568, 874, "dashboard-reordered.png");
            preview(1920, 1080, "dashboard-reordered-desktop.png");
            const auto order = [&](Id id, int position) {
                for (auto& card : config.dashboard_layout.widgets)
                    if (card.id == id) card.order = position;
            };
            order(Id::SessionStats, 0);
            order(Id::StreaksStats, 1);
            order(Id::DemoTracker, 2);
            order(Id::MmrGraph, 3);
            order(Id::RankProgress, 4);
            preview(984, 1061, "dashboard-doubles-narrow.png");
            LiveMatchStoreTestAccess::Update(*state->liveMatch, [](MatchState& match) {
                auto& blue = match.roster["Steam|mate_02"];
                blue = match.roster.at("Epic|mate_01");
                blue.primaryId = "Steam|mate_02";
                blue.name = "Vector";
                auto& orange = match.roster["Epic|opp_03"];
                orange = match.roster.at("XboxOne|opp_02");
                orange.primaryId = "Epic|opp_03";
                orange.name = "Comet";
                for (auto& [_, player] : match.roster) {
                    for (const auto* key : {"1v1", "3v3", "casual", "t"}) {
                        player.playlists[key] = player.mmr;
                        player.playlistMatches[key] = 123;
                    }
                }
            });
            preview(974, 1052, "dashboard-full-lobby.png");
            auto* fullLobby = find(".dashboard-content .lobby-rank-table");
            ASSERT_NE(fullLobby, nullptr);
            Rml::ElementList players;
            fullLobby->QuerySelectorAll(players, ".lobby-rank-row .player-name > .value");
            EXPECT_EQ(players.size(), 6u);
            EXPECT_LE(fullLobby->GetScrollWidth(), fullLobby->GetClientWidth() + 1);
            LiveMatchStoreTestAccess::Update(*state->liveMatch, [](MatchState& match) {
                std::erase_if(match.roster, [&](const auto& entry) { return entry.first != match.myPrimaryId; });
                auto& player = match.roster.at(match.myPrimaryId);
                player.playlists.erase("3v3");
                player.playlists.erase("t");
                player.playlists["1v1"] = 723;
                player.playlists["casual"] = 1225;
            });
            preview(983, 1065, "dashboard-solo-narrow.png");
            preview(1568, 886, "dashboard-partial-ranks.png");
            return;
        }
        const auto checkFit = [&](const char* name) {
            controller.Update(config, false);
            controller.Render();
            capture(name);
            auto* body = find(".dashboard-content");
            ASSERT_NE(body, nullptr);
            EXPECT_LE(body->GetScrollHeight(), body->GetClientHeight() + 1);
            EXPECT_LE(body->GetScrollWidth(), body->GetClientWidth() + 1);
            auto* stats = body->QuerySelector(".match-stats");
            ASSERT_NE(stats, nullptr);
            EXPECT_LE(stats->GetOffsetHeight(), body->GetClientHeight() * 0.25f);
            Rml::ElementList rows;
            body->QuerySelectorAll(rows, ".glance-metrics .metric-row");
            ASSERT_FALSE(rows.empty());
            const auto* first = rows.front()->QuerySelector(".metric-value");
            ASSERT_NE(first, nullptr);
            for (auto* row : rows) {
                if (!row->IsVisible(true)) continue;
                auto* value = row->QuerySelector(".metric-value");
                ASSERT_NE(value, nullptr);
                EXPECT_FLOAT_EQ(first->GetComputedValues().font_size(), value->GetComputedValues().font_size());
                EXPECT_NEAR(rows.front()->GetOffsetWidth(), row->GetOffsetWidth(), 1.0f);
            }
        };
        checkFit("dashboard-doubles.png");
        {
            auto* graph = find(".dashboard-content .graph-plot");
            ASSERT_NE(graph, nullptr);
            auto* divider = graph->QuerySelector(".graph-upgrade-divider");
            auto* upgrade = graph->QuerySelector(".graph-upgrade-label");
            ASSERT_NE(divider, nullptr);
            ASSERT_NE(upgrade, nullptr);
            const auto dividerLeft = divider->GetProperty("left")->ToString();
            Rml::ElementList labels;
            graph->QuerySelectorAll(labels, ".graph-band-label, .graph-rank-label");
            for (const std::string left : {"3%", "50%", "97%"}) {
                SCOPED_TRACE(left);
                divider->SetProperty("left", left);
                upgrade->SetProperty("left", left);
                controller.Render();
                const float width = upgrade->GetOffsetWidth();
                const float x = upgrade->GetAbsoluteLeft() - (upgrade->IsClassSet("before-divider") ? width : 0.0f);
                const float y = upgrade->GetAbsoluteTop();
                for (auto* label : labels) {
                    if (!label->IsVisible(true)) continue;
                    EXPECT_TRUE(x + width <= label->GetAbsoluteLeft() || label->GetAbsoluteLeft() + label->GetOffsetWidth() <= x ||
                                y + upgrade->GetOffsetHeight() <= label->GetAbsoluteTop() || label->GetAbsoluteTop() + label->GetOffsetHeight() <= y)
                        << label->GetInnerRML();
                }
            }
            divider->SetProperty("left", dividerLeft);
            upgrade->SetProperty("left", dividerLeft);
        }
        LiveMatchStoreTestAccess::Update(*state->liveMatch, [](MatchState& match) {
            std::erase_if(match.roster, [&](const auto& entry) { return entry.first != match.myPrimaryId; });
        });
        checkFit("dashboard-waiting.png");
        return;
    }
    Rml::Element* row = nullptr;
    ASSERT_TRUE(WaitForTestCondition([&] { return (row = find(".history-row.item")) != nullptr; }));
    ASSERT_NE((row = find(".history-row.item")), nullptr);
    if (native) {
        Rml::ElementList dividers;
        row->GetOwnerDocument()->QuerySelectorAll(dividers, ".history-upgrade-divider");
        EXPECT_EQ(std::count_if(dividers.begin(), dividers.end(), [](auto* element) { return element->IsVisible(); }), 1);
        const auto* observed = find("[data-match-id='101'] .history-cell-mmr");
        auto* estimated = find("[data-match-id='102'] .history-cell-mmr");
        const auto* unknown = find("[data-match-id='103'] .history-cell-mmr");
        ASSERT_NE(observed, nullptr);
        ASSERT_NE(estimated, nullptr);
        ASSERT_NE(unknown, nullptr);
        EXPECT_NE(observed->GetInnerRML().find("+11"), std::string::npos);
        EXPECT_NE(estimated->GetInnerRML().find("~+10"), std::string::npos);
        const auto* estimateTooltip = estimated->QuerySelector(".tooltip-bubble");
        ASSERT_NE(estimateTooltip, nullptr);
        EXPECT_EQ(estimateTooltip->GetInnerRML(), "1271 → ~1281");
        EXPECT_TRUE(unknown->GetInnerRML().starts_with("–"));
        auto* legacy = find("[data-match-id='3'] .history-cell-mmr");
        ASSERT_NE(legacy, nullptr);
        EXPECT_FLOAT_EQ(observed->GetParentNode()->GetOffsetHeight(), legacy->GetParentNode()->GetOffsetHeight());
        EXPECT_FLOAT_EQ(estimated->GetParentNode()->GetOffsetHeight(), legacy->GetParentNode()->GetOffsetHeight());
        EXPECT_FLOAT_EQ(unknown->GetParentNode()->GetOffsetHeight(), legacy->GetParentNode()->GetOffsetHeight());
        const auto center = legacy->GetAbsoluteOffset() + legacy->GetBox().GetSize() * 0.5f;
        context->ProcessMouseMove(static_cast<int>(center.x), static_cast<int>(center.y), 0);
        const auto* tooltip = find("[data-match-id='3'] .tooltip-bubble");
        ASSERT_NE(tooltip, nullptr);
        EXPECT_EQ(tooltip->GetInnerRML(), "Recorded by older versions");
        capture("history-native.png");
        controller.Resize(800, 600, 1.25f);
        controller.Update(config, true);
        capture("history-compact.png");
        return;
    }
    if (review == ReviewCapture::Off) {
        capture("history.png");
        auto* filters = find("#history-more-filters");
        ASSERT_NE(filters, nullptr);
        EXPECT_EQ(find("#history-date-filters"), nullptr);
        filters->Click();
        EXPECT_NE(find("#history-date-filters"), nullptr);
        capture("history-filters.png");
        filters->Click();
        EXPECT_EQ(find("#history-date-filters"), nullptr);
        row = find(".history-row.item");
        ASSERT_NE(row, nullptr);
    }
    row->DispatchEvent("click", {});
    ASSERT_TRUE(WaitForTestCondition([&] {
        const auto* result = find(".history-detail-result");
        return result && (result->GetInnerRML() == "WIN" || result->GetInnerRML() == "LOSS");
    }));
    if (review != ReviewCapture::Off) {
        auto* tab = find("button[data-tab='review']");
        ASSERT_NE(tab, nullptr);
        tab->DispatchEvent("click", {});
        const auto* open = "[data-action='history-open-replay']";
        if (review == ReviewCapture::Active) {
            ASSERT_TRUE(WaitForTestCondition([&] { return find(open) != nullptr; }));
            const auto* list = find(".history-event-list");
            ASSERT_NE(list, nullptr);
            const auto html = list->GetInnerRML();
            EXPECT_NE(html.find("4:53"), std::string::npos);
            EXPECT_NE(html.find("4 s after you were demoed"), std::string::npos);
            EXPECT_NE(html.find("OT 0:14"), std::string::npos);
            EXPECT_EQ(find(".history-review-head .pro-preview-label"), nullptr);
            capture("history-review.png");
        } else if (review == ReviewCapture::Preview) {
            auto* label = find(".history-review-head .pro-preview-label");
            ASSERT_NE(label, nullptr);
            EXPECT_EQ(label->GetInnerRML(), "Preview with sample data");
            ASSERT_NE(find(".history-review-row"), nullptr);
            EXPECT_EQ(find(open), nullptr);
            capture("history-review-preview.png");
        } else {
            ASSERT_TRUE(WaitForTestCondition([&] {
                auto* message = find(".history-review-message");
                return message && message->GetInnerRML().find("No analytics") != std::string::npos;
            }));
            EXPECT_EQ(find(".history-review-row"), nullptr);
            EXPECT_EQ(find(open), nullptr);
            capture("history-review-empty.png");
        }
        state->entitlements->SetSnapshotForTesting(EntitlementSnapshot{.state = EntitlementSnapshot::State::Inactive});
        EXPECT_EQ(find("button[data-tab='review']"), nullptr);
        EXPECT_EQ(find(".history-review-row"), nullptr);
        EXPECT_EQ(find(open), nullptr);
        return;
    }
    capture("history-detail.png");
    auto* boostTab = find("button[data-tab='boost']");
    ASSERT_NE(boostTab, nullptr);
    boostTab->DispatchEvent("click", {});
    ASSERT_TRUE(WaitForTestCondition([&] { return find(".boost-pad.big.use-3") != nullptr; }));
    capture("history-boost.png");
    const auto* unused = find(".boost-pad.use-0");
    ASSERT_NE(unused, nullptr);
    EXPECT_NE(unused->GetInnerRML().find("No pickups mapped"), std::string::npos);
    find(".boost-pad")->GetParentNode()->ScrollIntoView();
    capture("history-boost-map.png");

    ASSERT_EQ(sqlite3_exec(db->GetRawDb(), "UPDATE Matches SET result_pending = 1 WHERE id IN (3, 5);", nullptr, nullptr, nullptr), SQLITE_OK);
    find("[data-action='history-close-detail']")->Click();
    find("[data-result='pending']")->Click();
    ASSERT_TRUE(WaitForTestCondition([&] {
        const auto* result = find(".history-row.item .history-cell-result");
        return result && result->GetInnerRML() == "Pending";
    }));
    capture("history-pending.png");
    find(".history-row.item")->DispatchEvent("click", {});
    ASSERT_TRUE(WaitForTestCondition([&] {
        const auto* result = find(".history-detail-result");
        return result && result->GetInnerRML() == "PENDING";
    }));
    capture("history-pending-detail.png");
    find("[data-choice='win']")->Click();
    ASSERT_NE(find("[data-action='history-save-result']"), nullptr);
    capture("history-pending-confirm.png");
}

TEST(UiCapture, HistoryMatchReviewWithReplay) {
    if (!ProEngine::Available()) GTEST_SKIP() << "Built without the Pro engine.";
    CaptureHistory(false, CardCapture::None, ReviewCapture::Active);
}

TEST(UiCapture, HistoryMatchReviewPreview) {
    CaptureHistory(false, CardCapture::None, ReviewCapture::Preview);
}

TEST(UiCapture, HistoryMatchReviewWithoutAnalytics) {
    if (!ProEngine::Available()) GTEST_SKIP() << "Built without the Pro engine.";
    CaptureHistory(false, CardCapture::None, ReviewCapture::Empty);
}

TEST(UiCapture, EmitHistoryAndDetailScreenshots) {
    CaptureHistory(false);
}

TEST(UiCapture, EmitNativeHistoryScreenshot) {
    CaptureHistory(true);
}

TEST(UiCapture, EmitPreviousGamesAndLifetimeGraphScreenshots) {
    CaptureHistory(true, CardCapture::Dashboard);
}

TEST(UiCapture, EmitDashboardPreview) {
    if (!std::getenv("OMNISTATS_CAPTURE_DIR")) GTEST_SKIP() << "Set OMNISTATS_CAPTURE_DIR to preview the dashboard.";
    CaptureHistory(true, CardCapture::Preview);
}

TEST(UiCapture, EmitPopulatedOverlayScreenshot) {
    CaptureHistory(true, CardCapture::Overlay);
}

// Uses the version in the notes, so the window can be checked before the version bump.
static void CaptureRankHistory(int width, int height, const std::string& suffix) {
    const char* dir = std::getenv("OMNISTATS_CAPTURE_DIR");
    if (!dir || !*dir) GTEST_SKIP() << "Set OMNISTATS_CAPTURE_DIR to export images.";
    std::filesystem::create_directories(dir);
    WarpCaptureDevice warp;
    if (!warp.Create(width, height)) GTEST_SKIP() << "WARP not available.";
    Storage::InitializeEnvironment();
    const ConfigData original = Config::Read();
    struct RestoreConfig {
        const ConfigData& original;
        ~RestoreConfig() {
            Config::Update([&](ConfigData& c) { c = original; }, true);
        }
    } restore{original};
    Config::Update([](ConfigData& c) {
        c = ConfigData{};
        c.second_monitor_mode = true;
        c.onboarding_completed = true;
        c.privacy_policy_accepted_version = Config::CurrentPrivacyPolicyVersion;
        c.terms_accepted_version = Config::CurrentTermsVersion;
        c.account_link_prompt_shown = true;
    },
                   true);

    class SampleHistory : public IRankHistorySource {
      public:
        bool Available() const override {
            return true;
        }
        std::optional<Histories> Fetch(const std::vector<std::string>& ids, const std::function<bool()>&) override {
            const int64_t now = std::time(nullptr);
            Histories out;
            for (size_t account = 0; account < ids.size(); ++account) {
                int mmr = 1040 + static_cast<int>(account) * 90;
                for (int i = 40; i > 0; --i) {
                    mmr += (i * 7 + static_cast<int>(account) * 3) % 11 - 4;
                    // Two weeks go by without a lookup halfway through.
                    const int64_t at = now - i * 40000 - (i > 12 ? 14 * 86400 : 0);
                    for (const auto& playlist : TrackedAccounts::SupportedPlaylists())
                        out[ids[account]][playlist.key].push_back({ids[account], playlist.key, mmr, {}, {}, "OmniStats history", at});
                }
            }
            return out;
        }
    };
    auto db = std::make_shared<DatabaseManager>();
    ASSERT_TRUE(db->Initialize(":memory:"));
    auto worker = std::make_shared<WorkQueue>();
    auto network = std::make_shared<WorkQueue>();
    auto service = std::make_shared<AccountManagerService>(db, nullptr, nullptr, worker, std::make_shared<SampleHistory>(), network);
    service->Start();
    worker->Drain();
    service->AddManual(TrackedAccounts::Platform::Steam, "76561198000000001", "Main");
    service->AddManual(TrackedAccounts::Platform::Steam, "76561198000000002", "Alt");
    worker->Drain();

    auto state = std::make_shared<UiState>();
    LiveMatchStoreTestAccess::Update(*state->liveMatch, [](MatchState& ms) {
        PlayerData player;
        player.primaryId = "Steam|76561198000000009";
        player.name = "Zylo";
        player.team = 1;
        player.fetched = true;
        player.playlists["2v2"] = 1108;
        ms.roster[player.primaryId] = player;
        ms.myPrimaryId = "Steam|76561198000000001";
    });
    database::sqlite::Connection shared(db->GetRawDb(), false);
    shared.Execute(R"(
        WITH RECURSIVE n(i) AS (SELECT 1 UNION ALL SELECT i+1 FROM n WHERE i<5)
        INSERT INTO Matches(id,timestamp,arena,win,match_guid,playlist_id,gamemode,our_score,their_score)
            SELECT i,datetime('now','-'||i||' days'),'DFH Stadium',i%2,'shared-'||i,11,'2v2',2,1 FROM n;
        INSERT INTO MatchPlayers(match_id,primary_id,name,team) SELECT id,'Steam|76561198000000001','Main',0 FROM Matches;
        INSERT INTO MatchPlayers(match_id,primary_id,name,team) SELECT id,'Steam|76561198000000009','Zylo',id>3 FROM Matches;
    )");
    RmlUiController controller(state, db, service);
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), width, height, 1.0f));
    controller.OpenAccounts();
    for (int i = 0; i < 3; ++i) {
        controller.Update(Config::Read(), false);
        network->Drain();
        worker->Drain();
    }
    const auto capture = [&](const std::string& name) {
        controller.Update(Config::Read(), false);
        controller.RequestRender();
        warp.context->OMSetRenderTargets(1, warp.target.GetAddressOf(), nullptr);
        Settle(controller);
        const float clear[4] = {0.0f, 0.0f, 0.0f, 1.0f};
        warp.context->ClearRenderTargetView(warp.target.Get(), clear);
        controller.Render();
        std::string error;
        EXPECT_TRUE(RmlCapture::SaveBoundRenderTargetRegion(warp.context.Get(), 0, 0, width, height, 0.0f,
                                                            (std::filesystem::path(dir) / (name + suffix + ".png")).wstring(), error))
            << error;
    };
    auto* context = Rml::GetContext("omnistats");
    ASSERT_NE(context, nullptr);
    const auto find = [&](const char* selector) -> Rml::Element* {
        for (int i = 0; i < context->GetNumDocuments(); ++i)
            if (auto* element = context->GetDocument(i)->QuerySelector(selector)) return element;
        return nullptr;
    };
    if (auto* graph = find(".accounts-history-panel")) graph->ScrollIntoView(false);
    capture("accounts-history");
    if (auto* legend = find(".accounts-history-chips.accounts")) legend->ScrollIntoView(false);
    capture("accounts-history-legend");
    auto* add = find("[data-action='accounts-open-add']");
    ASSERT_NE(add, nullptr);
    add->Click();
    capture("accounts-add");
    auto* cancel = find("[data-action='accounts-add-close']");
    ASSERT_NE(cancel, nullptr);
    cancel->Click();

    auto* player = find("[data-action='player-profile-open']");
    ASSERT_NE(player, nullptr);
    player->Click();
    for (int i = 0; i < 3; ++i) {
        controller.Update(Config::Read(), false);
        network->Drain();
        worker->Drain();
    }
    EXPECT_TRUE(WaitForTestCondition([&] {
        controller.Update(Config::Read(), false);
        Settle(controller);
        auto* together = find(".profile-together");
        return together && together->IsVisible();
    }));
    capture("player-profile");
    auto* body = find(".profile-window .view-body");
    ASSERT_NE(body, nullptr);
    const auto bottom = [](Rml::Element* element) { return element->GetAbsoluteTop() + element->GetOffsetHeight(); };
    const auto reveal = [&](Rml::Element* element) {
        const float overflow = bottom(element) - (body->GetAbsoluteTop() + body->GetClientHeight());
        if (overflow <= 0) return;
        body->SetScrollTop(body->GetScrollTop() + overflow + 14.0f);
        controller.RequestRender();
        Settle(controller);
    };
    const auto inView = [&](Rml::Element* element) {
        const auto at = element->GetAbsoluteOffset(Rml::BoxArea::Border);
        const auto viewport = body->GetAbsoluteOffset(Rml::BoxArea::Padding);
        return element->IsVisible() && element->GetOffsetWidth() > 0 && element->GetOffsetHeight() > 0 &&
               at.x >= viewport.x && at.x + element->GetOffsetWidth() <= viewport.x + body->GetClientWidth() &&
               at.y >= viewport.y && bottom(element) <= viewport.y + body->GetClientHeight();
    };
    const auto moveTo = [&](Rml::Element* element) {
        const auto at = element->GetAbsoluteOffset(Rml::BoxArea::Border);
        const auto position = MAKELPARAM(static_cast<int>(at.x + element->GetOffsetWidth() * 0.5f),
                                         static_cast<int>(at.y + element->GetOffsetHeight() * 0.5f));
        controller.ProcessWindowMessage(nullptr, WM_MOUSEMOVE, 0, position);
        return position;
    };

    auto* day = body->QuerySelector("[data-action='player-profile-day']");
    ASSERT_NE(day, nullptr);
    reveal(day);
    ASSERT_TRUE(inView(day));
    const auto position = moveTo(day);
    controller.ProcessWindowMessage(nullptr, WM_LBUTTONDOWN, MK_LBUTTON, position);
    controller.ProcessWindowMessage(nullptr, WM_LBUTTONUP, 0, position);
    controller.Update(Config::Read(), false);
    Settle(controller);
    auto* opened = body->QuerySelector(".profile-day.open");
    ASSERT_NE(opened, nullptr);
    reveal(opened);
    capture("player-profile-day");
    ASSERT_TRUE(inView(opened));
    Rml::ElementList changes;
    opened->QuerySelectorAll(changes, ".profile-change");
    EXPECT_GE(std::ranges::count_if(changes, inView), 2);

    auto* column = body->QuerySelector(".profile-graph .rank-chart-column.end");
    ASSERT_NE(column, nullptr);
    ASSERT_TRUE(inView(column));
    moveTo(column);
    capture("player-profile-hover");
    Rml::ElementList tips;
    column->QuerySelectorAll(tips, ".rank-chart-tip");
    EXPECT_TRUE(std::ranges::any_of(tips, inView));
    service->Stop();
}

TEST(UiCapture, EmitRankHistoryScreenshots) {
    CaptureRankHistory(1280, 900, "");
}

TEST(UiCapture, EmitNarrowRankHistoryScreenshots) {
    CaptureRankHistory(640, 760, "-narrow");
}

TEST(UiCapture, EmitWhatsNewScreenshots) {
    const char* dir = std::getenv("OMNISTATS_CAPTURE_DIR");
    if (!dir || !*dir) GTEST_SKIP() << "Set OMNISTATS_CAPTURE_DIR to export images.";
    std::filesystem::create_directories(dir);
    WarpCaptureDevice warp;
    if (!warp.Create(1280, 800)) GTEST_SKIP() << "WARP not available.";
    Storage::InitializeEnvironment();
    const ConfigData original = Config::Read();
    struct RestoreConfig {
        const ConfigData& original;
        ~RestoreConfig() {
            Config::Update([&](ConfigData& c) { c = original; }, true);
        }
    } restore{original};
    Config::Update([](ConfigData& c) {
        c = ConfigData{};
        c.second_monitor_mode = true;
        c.onboarding_completed = true;
        c.privacy_policy_accepted_version = Config::CurrentPrivacyPolicyVersion;
        c.terms_accepted_version = Config::CurrentTermsVersion;
        c.account_link_prompt_shown = true;
    },
                   true);
    RmlUiController controller(std::make_shared<UiState>(), nullptr);
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1280, 800, 1.0f));
    controller.Update(Config::Read(), true);
    controller.Render();

    const auto bytes = RmlUiDetail::EmbeddedResource("WHATS_NEW");
    const std::string_view notes(reinterpret_cast<const char*>(bytes.data()), bytes.size());
    const auto version = notes.substr(0, notes.find_first_of("\r\n"));
    const auto changes = WhatsNew::For(notes, version);
    ASSERT_FALSE(changes.empty());

    auto* context = Rml::GetContext("omnistats");
    ASSERT_NE(context, nullptr);
    Rml::Element* prompt = nullptr;
    for (int i = 0; i < context->GetNumDocuments() && !prompt; ++i)
        prompt = context->GetDocument(i)->GetElementById("prompt-root");
    ASSERT_NE(prompt, nullptr);
    const auto capture = [&](bool morePage, const char* file) {
        prompt->SetInnerRML(RmlUiController::RenderWhatsNew(changes, version, morePage));
        controller.RequestRender();
        warp.context->OMSetRenderTargets(1, warp.target.GetAddressOf(), nullptr);
        Settle(controller);
        const float clear[4] = {0.0f, 0.0f, 0.0f, 1.0f};
        warp.context->ClearRenderTargetView(warp.target.Get(), clear);
        controller.Render();
        std::string error;
        EXPECT_TRUE(RmlCapture::SaveBoundRenderTargetRegion(warp.context.Get(), 0, 0, 1280, 800, 0.0f,
                                                            (std::filesystem::path(dir) / file).wstring(), error))
            << error;
    };
    capture(false, "whats-new.png");
    if (std::ranges::any_of(changes, [](const auto& change) { return change.kind == WhatsNew::Kind::More; }))
        capture(true, "whats-new-more.png");
}

TEST(UiCapture, EmitInsightsSessionsScreenshot) {
    WarpCaptureDevice warp;
    if (!warp.Create(1920, 1080)) GTEST_SKIP() << "WARP not available.";
    const char* envDir = std::getenv("OMNISTATS_CAPTURE_DIR");
    const auto outDir = envDir && *envDir ? std::filesystem::path(envDir)
                                          : std::filesystem::temp_directory_path() / "OmniStatsUiCaptures";
    std::filesystem::create_directories(outDir);
    Storage::InitializeEnvironment();
    const ConfigData original = Config::Read();
    struct RestoreConfig {
        const ConfigData& original;
        ~RestoreConfig() {
            Config::Update([&](ConfigData& c) { c = original; }, true);
        }
    } restore{original};
    Config::Update([](ConfigData& c) {
        c = ConfigData{};
        c.second_monitor_mode = true;
        c.onboarding_completed = true;
        c.privacy_policy_accepted_version = Config::CurrentPrivacyPolicyVersion;
        c.terms_accepted_version = Config::CurrentTermsVersion;
        c.account_link_prompt_shown = true;
    },
                   true);
    const auto config = Config::Read();
    const std::string account = "Steam|capture_self";
    auto state = std::make_shared<UiState>();
    LiveMatchStoreTestAccess::Update(*state->liveMatch, [&](MatchState& match) { match.myPrimaryId = account; });
    auto db = std::make_shared<DatabaseManager>();
    ASSERT_TRUE(db->Initialize(":memory:"));
    using namespace database::repository;
    database::sqlite::Connection conn(db->GetRawDb(), false);
    conn.Execute(R"(
        INSERT INTO Sessions (id,account,started_at,ended_at,wins,losses,mmr_change_json,totals_json,source,rating_generation)
        VALUES (1,'Steam|capture_self',1700100000,1700100600,2,1,'{"2v2":25}','{}','live',NULL),
               (2,'Steam|capture_self',1700200000,1700200600,0,0,'{}','{}','backfill','mixed'),
               (3,'Steam|capture_self',1700300000,1700300600,0,0,'{}','{}','backfill','native');
        INSERT INTO Matches(id,timestamp,arena,win,match_guid,playlist_id,gamemode,session_id,rating_generation,rating_owner,rating_order)
        VALUES (101,datetime(1700200000,'unixepoch'),'DFH Stadium',1,'legacy-a',11,'2v2',2,NULL,NULL,NULL),
               (102,datetime(1700200300,'unixepoch'),'DFH Stadium',1,'legacy-b',11,'2v2',2,NULL,NULL,NULL),
               (103,datetime(1700200600,'unixepoch'),'DFH Stadium',1,'mixed-native',11,'2v2',2,'mixed','Steam|capture_self',1),
               (104,datetime(1700300600,'unixepoch'),'DFH Stadium',1,'native-a',11,'2v2',3,'native','Steam|capture_self',1);
        INSERT INTO MatchPlayers(id,match_id,primary_id,name,team,mmr)
        VALUES (101,101,'Steam|capture_self','Local',0,1200),
               (102,102,'Steam|capture_self','Local',0,1225),
               (103,103,'Steam|capture_self','Local',0,1225),
               (104,104,'Steam|capture_self','Local',0,1234);
    )");
    MatchRatingAttributions ratings(conn);
    const auto observed = [](int mmr, int count) {
        return RatingSide{RatingSideState::Observed, mmr, RatingEvidence{"Tracker", count, count, "11", count, count}};
    };
    ratings.Insert(103, {.ratingKey = "2v2", .segment = "mixed:1", .ordinal = 1, .coverage = RatingCoverage::Covered, .pre = observed(1225, 50), .post = observed(1234, 51)});
    ratings.Insert(104, {.ratingKey = "2v2", .segment = "native:1", .ordinal = 1, .coverage = RatingCoverage::Covered, .pre = observed(1234, 51), .post = observed(1243, 52)});
    ASSERT_TRUE(SessionRepository::RecomputeBackfillSession(conn, 2, account));
    ASSERT_TRUE(SessionRepository::RecomputeBackfillSession(conn, 3, account));
    RmlUiController controller(state, db);
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1920, 1080, 1.0f));
    controller.Update(config, false);
    controller.OpenInsights();
    auto* context = Rml::GetContext("omnistats");
    ASSERT_NE(context, nullptr);
    const auto find = [&](const char* selector) -> Rml::Element* {
        controller.Update(config, false);
        controller.Render();
        for (int i = 0; i < context->GetNumDocuments(); ++i) {
            if (auto* element = context->GetDocument(i)->QuerySelector(selector); element && element->IsVisible())
                return element;
        }
        return nullptr;
    };
    auto* tab = find("[data-tab='sessions'][data-action='insights-tab']");
    ASSERT_NE(tab, nullptr);
    tab->DispatchEvent("click", {});
    ASSERT_TRUE(WaitForTestCondition([&] { return find("[data-session-index='2'] .session-mmr-value") && !controller.ShouldRender(); }));
    auto* native = find("[data-session-index='0'] .session-mmr-value");
    auto* mixed = find("[data-session-index='1'] .session-mmr-value");
    auto* legacy = find("[data-session-index='2'] .session-mmr-value");
    ASSERT_NE(native, nullptr);
    ASSERT_NE(mixed, nullptr);
    ASSERT_NE(legacy, nullptr);
    EXPECT_TRUE(native->GetInnerRML().starts_with("+9<"));
    EXPECT_TRUE(mixed->GetInnerRML().starts_with("+34<"));
    EXPECT_TRUE(legacy->GetInnerRML().starts_with("+25<"));
    ASSERT_NE(native->QuerySelector(".tooltip-bubble"), nullptr);
    EXPECT_FALSE(native->QuerySelector(".tooltip-bubble")->IsVisible());
    EXPECT_TRUE(native->QuerySelector(".tooltip-bubble")->GetInnerRML().empty());
    EXPECT_FALSE(mixed->QuerySelector(".tooltip-bubble")->IsVisible());
    const auto center = mixed->GetAbsoluteOffset() + mixed->GetBox().GetSize() * 0.5f;
    context->ProcessMouseMove(static_cast<int>(center.x), static_cast<int>(center.y), 0);
    auto* tooltip = find("[data-session-index='1'] .tooltip-bubble");
    ASSERT_NE(tooltip, nullptr);
    EXPECT_EQ(tooltip->GetInnerRML(), "Recorded by older versions");
    const float clear[4] = {0.0f, 0.0f, 0.0f, 1.0f};
    warp.context->OMSetRenderTargets(1, warp.target.GetAddressOf(), nullptr);
    warp.context->ClearRenderTargetView(warp.target.Get(), clear);
    controller.Render();
    std::string error;
    EXPECT_TRUE(RmlCapture::SaveBoundRenderTargetRegion(warp.context.Get(), 0, 0, 1920, 1080, 0.0f,
                                                        (outDir / "insights-sessions.png").wstring(), error))
        << error;
    mixed->GetParentNode()->DispatchEvent("click", {});
    auto* recap = find(".recap-mmr-value");
    ASSERT_NE(recap, nullptr);
    EXPECT_TRUE(recap->GetInnerRML().starts_with("+34<"));
    ASSERT_NE(recap->QuerySelector(".tooltip-bubble"), nullptr);
    EXPECT_EQ(recap->QuerySelector(".tooltip-bubble")->GetInnerRML(), "Recorded by older versions");
}

TEST(UiCapture, EmitInsightsSeasonScreenshot) {
    WarpCaptureDevice warp;
    if (!warp.Create(1920, 1080)) GTEST_SKIP() << "WARP not available.";
    const char* envDir = std::getenv("OMNISTATS_CAPTURE_DIR");
    const auto outDir = envDir && *envDir ? std::filesystem::path(envDir)
                                          : std::filesystem::temp_directory_path() / "OmniStatsUiCaptures";
    std::filesystem::create_directories(outDir);
    Storage::InitializeEnvironment();
    const ConfigData original = Config::Read();
    struct RestoreConfig {
        const ConfigData& original;
        ~RestoreConfig() {
            Config::Update([&](ConfigData& c) { c = original; }, true);
        }
    } restore{original};
    Config::Update([](ConfigData& c) {
        c = ConfigData{};
        c.second_monitor_mode = true;
        c.onboarding_completed = true;
        c.privacy_policy_accepted_version = Config::CurrentPrivacyPolicyVersion;
        c.terms_accepted_version = Config::CurrentTermsVersion;
        c.account_link_prompt_shown = true;
    },
                   true);
    const auto config = Config::Read();
    const std::string account = "Steam|capture_self";
    auto state = std::make_shared<UiState>();
    LiveMatchStoreTestAccess::Update(*state->liveMatch, [&](MatchState& match) { match.myPrimaryId = account; });
    auto db = std::make_shared<DatabaseManager>();
    ASSERT_TRUE(db->Initialize(":memory:"));
    using namespace database::repository;
    database::sqlite::Connection conn(db->GetRawDb(), false);
    conn.Execute(R"(
        INSERT INTO Seasons(season,starts_at,ends_at,source) VALUES(20,1700000000,1700400000,'official'),(19,1692000000,1699990000,'official');
        INSERT INTO Matches(id,timestamp,arena,win,match_guid,playlist_id,gamemode,rating_generation,rating_owner,rating_order)
        VALUES (100,datetime(1695000000,'unixepoch'),'Mannfield',0,'past-season',11,'2v2',NULL,NULL,NULL),
               (101,datetime(1700200000,'unixepoch'),'DFH Stadium',1,'legacy-a',11,'2v2',NULL,NULL,NULL),
               (102,datetime(1700200300,'unixepoch'),'DFH Stadium',1,'legacy-b',11,'2v2',NULL,NULL,NULL),
               (103,datetime(1700200600,'unixepoch'),'DFH Stadium',1,'mixed-native',11,'2v2','mixed','Steam|capture_self',1),
               (104,datetime(1700300600,'unixepoch'),'DFH Stadium',1,'native-a',10,'1v1','native','Steam|capture_self',1);
        INSERT INTO MatchPlayers(id,match_id,primary_id,name,team,mmr)
        VALUES (100,100,'Steam|capture_self','Local',0,1150),
               (101,101,'Steam|capture_self','Local',0,1200),
               (102,102,'Steam|capture_self','Local',0,1225),
               (103,103,'Steam|capture_self','Local',0,0),
               (104,104,'Steam|capture_self','Local',0,0);
    )");
    MatchRatingAttributions ratings(conn);
    const auto observed = [](int mmr, int count) {
        return RatingSide{RatingSideState::Observed, mmr, RatingEvidence{"Tracker", count, count, "11", count, count}};
    };
    ratings.Insert(103, {.ratingKey = "2v2", .segment = "mixed:1", .ordinal = 1, .coverage = RatingCoverage::Covered, .pre = observed(1225, 50), .post = observed(1234, 51)});
    ratings.Insert(104, {.ratingKey = "1v1", .segment = "native:1", .ordinal = 1, .coverage = RatingCoverage::Covered, .post = {RatingSideState::Estimated, 1243}});
    RmlUiController controller(state, db);
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1920, 1080, 1.0f));
    controller.Update(config, false);
    controller.OpenInsights();
    auto* context = Rml::GetContext("omnistats");
    ASSERT_NE(context, nullptr);
    const auto find = [&](const char* selector) -> Rml::Element* {
        controller.Update(config, false);
        controller.Render();
        for (int i = 0; i < context->GetNumDocuments(); ++i) {
            if (auto* element = context->GetDocument(i)->QuerySelector(selector); element && element->IsVisible())
                return element;
        }
        return nullptr;
    };
    auto* tab = find("[data-tab='season'][data-action='insights-tab']");
    ASSERT_NE(tab, nullptr);
    tab->DispatchEvent("click", {});
    ASSERT_TRUE(WaitForTestCondition([&] { return find(".season-playlist-mmr") != nullptr; }));
    ASSERT_NE(find("[data-action='season-share-wrapped']"), nullptr);
    auto* headline = find(".season-mmr-value");
    ASSERT_NE(headline, nullptr);
    EXPECT_TRUE(headline->GetInnerRML().starts_with("+34<"));
    auto* legacy = find(".season-playlist-mmr");
    ASSERT_NE(legacy, nullptr);
    EXPECT_TRUE(legacy->GetInnerRML().starts_with("+34<"));
    ASSERT_NE(legacy->QuerySelector(".tooltip-bubble"), nullptr);
    EXPECT_EQ(legacy->QuerySelector(".tooltip-bubble")->GetInnerRML(), "Recorded by older versions");
    auto* nativeRow = legacy->GetParentNode()->GetNextSibling();
    ASSERT_NE(nativeRow, nullptr);
    auto* native = nativeRow->QuerySelector(".season-playlist-mmr");
    ASSERT_NE(native, nullptr);
    ASSERT_NE(native->QuerySelector(".tooltip-bubble"), nullptr);
    EXPECT_TRUE(native->QuerySelector(".tooltip-bubble")->GetInnerRML().empty());
    ASSERT_NE(headline->QuerySelector(".tooltip-bubble"), nullptr);
    EXPECT_FALSE(headline->QuerySelector(".tooltip-bubble")->IsVisible());
    const auto center = headline->GetAbsoluteOffset() + headline->GetBox().GetSize() * 0.5f;
    context->ProcessMouseMove(static_cast<int>(center.x), static_cast<int>(center.y), 0);
    auto* tooltip = find(".season-mmr-value .tooltip-bubble");
    ASSERT_NE(tooltip, nullptr);
    EXPECT_EQ(tooltip->GetInnerRML(), "Recorded by older versions");
    const float clear[4] = {0.0f, 0.0f, 0.0f, 1.0f};
    warp.context->OMSetRenderTargets(1, warp.target.GetAddressOf(), nullptr);
    warp.context->ClearRenderTargetView(warp.target.Get(), clear);
    controller.Render();
    std::string error;
    EXPECT_TRUE(RmlCapture::SaveBoundRenderTargetRegion(warp.context.Get(), 0, 0, 1920, 1080, 0.0f,
                                                        (outDir / "insights-season.png").wstring(), error))
        << error;

    auto* pastRow = find(".past-row.item[data-season='19']");
    ASSERT_NE(pastRow, nullptr);
    pastRow->DispatchEvent("click", {});
    ASSERT_TRUE(WaitForTestCondition([&] {
        auto* title = find(".season-number");
        return title && title->GetInnerRML() == "SEASON 19";
    }));
    ASSERT_NE(find("[data-action='season-share-wrapped']"), nullptr);
    warp.context->OMSetRenderTargets(1, warp.target.GetAddressOf(), nullptr);
    warp.context->ClearRenderTargetView(warp.target.Get(), clear);
    controller.Render();
    EXPECT_TRUE(RmlCapture::SaveBoundRenderTargetRegion(warp.context.Get(), 0, 0, 1920, 1080, 0.0f,
                                                        (outDir / "insights-season-past.png").wstring(), error))
        << error;
}

static void CaptureProInsights(const EntitlementSnapshot& entitlement, const std::string& prefix, bool expectVisible, bool panel = false) {
    WarpCaptureDevice warp;
    if (!warp.Create(1920, 1080)) GTEST_SKIP() << "WARP not available.";
    const char* envDir = std::getenv("OMNISTATS_CAPTURE_DIR");
    const auto outDir = envDir && *envDir ? std::filesystem::path(envDir)
                                          : std::filesystem::temp_directory_path() / "OmniStatsUiCaptures";
    std::filesystem::create_directories(outDir);
    Storage::InitializeEnvironment();
    const ConfigData original = Config::Read();
    struct RestoreConfig {
        const ConfigData& original;
        ~RestoreConfig() {
            Config::Update([&](ConfigData& c) { c = original; }, true);
        }
    } restore{original};
    Config::Update([&](ConfigData& c) {
        c = ConfigData{};
        c.second_monitor_mode = true;
        c.onboarding_completed = true;
        c.privacy_policy_accepted_version = Config::CurrentPrivacyPolicyVersion;
        c.terms_accepted_version = Config::CurrentTermsVersion;
        c.account_link_prompt_shown = true;
        if (entitlement.IsPro()) {
            c.account_refresh_token = "refresh";
            c.account_device_public_id = "device";
        }
    },
                   false);
    const auto config = Config::Read();
    const std::string account = "Steam|capture_self";
    struct ClearTransport {
        ~ClearTransport() {
            OmniNet::SetTransportForTesting({});
        }
    } clearTransport;
    OmniNet::SetTransportForTesting([](const OmniNet::Request& request) {
        OmniNet::Response res;
        res.status = 200;
        if (request.op == OmniNet::Op::Benchmarks && request.query.at("rank_group") == "grand_champion") {
            res.body = R"({"playlist":11,"rank_group":"grand_champion","matches":34,"installs":6,"published":false,"metrics":{}})";
            return res;
        }
        if (request.op == OmniNet::Op::Benchmarks && request.query.at("rank_group") == "ssl") {
            res.body = R"({"playlist":11,"rank_group":"ssl","matches":645,"installs":59,"published":true,"metrics":{
                "zero_boost_share":{"p5":0.03,"p10":0.04,"p25":0.06,"p50":0.09,"p75":0.12,"p90":0.15,"p95":0.18}}})";
            return res;
        }
        res.body = R"({"playlist":11,"rank_group":"champion","matches":4200,"installs":310,"published":true,"metrics":{
            "zero_boost_share":{"p5":0.04,"p10":0.05,"p25":0.07,"p50":0.1,"p75":0.13,"p90":0.17,"p95":0.2},
            "supersonic_share":{"p5":0.06,"p10":0.08,"p25":0.11,"p50":0.14,"p75":0.18,"p90":0.22,"p95":0.25},
            "kickoff_possession_won_rate":{"p5":0.1,"p10":0.2,"p25":0.33,"p50":0.5,"p75":0.67,"p90":0.8,"p95":0.9},
            "kickoff_first_touch_won_rate":{"p5":0.2,"p10":0.25,"p25":0.38,"p50":0.5,"p75":0.62,"p90":0.75,"p95":0.8},
            "possession_share":{"p5":0.3,"p10":0.35,"p25":0.42,"p50":0.5,"p75":0.58,"p90":0.65,"p95":0.7},
            "slow_share":{"p5":0.2,"p10":0.23,"p25":0.27,"p50":0.32,"p75":0.37,"p90":0.42,"p95":0.46},
            "demos_in":{"p5":0,"p10":0,"p25":0,"p50":1,"p75":2,"p90":3,"p95":4},
            "stolen_big":{"p5":0,"p10":0,"p25":1,"p50":2,"p75":3,"p90":4,"p95":5}}})";
        return res;
    });
    std::shared_ptr<AccountClient> client;
    if (entitlement.IsPro()) {
        client = std::make_shared<AccountClient>();
        client->SyncFromConfig();
        client->SetCachedAccessTokenForTests("access", std::time(nullptr) + 900);
    }
    auto state = std::make_shared<UiState>();
    state->entitlements = std::make_shared<EntitlementService>(nullptr, nullptr);
    state->entitlements->SetSnapshotForTesting(entitlement);
    LiveMatchStoreTestAccess::Update(*state->liveMatch, [&](MatchState& match) { match.myPrimaryId = account; });
    const auto summaryStore = std::filesystem::temp_directory_path() / "omnistats-capture-summaries.json";
    std::filesystem::remove(summaryStore);
    state->summaries = std::make_shared<SummaryService>(summaryStore, client, state->entitlements, nullptr);
    {
        MatchSaveSnapshot m;
        m.matchGuid = "capture-summary";
        m.playlistId = 11;
        m.myPrimaryId = account;
        m.myTeam = 0;
        m.winnerTeam = 0;
        m.validResult = true;
        m.durationSeconds = 300.0f;
        PlayerData me{.primaryId = account, .name = "Local", .team = 0};
        me.playlistTiers["2v2"] = "Champion II Div III";
        m.roster[account] = me;
        MatchAnalytics a;
        a.possessionSeconds = {170, 130};
        a.kickoffs = {{.firstTouchTeam = 0, .possessionTeam = 0}, {.firstTouchTeam = 0, .possessionTeam = 0}, {.firstTouchTeam = 1, .possessionTeam = 1}};
        PlayerAnalytics p{.primaryId = account, .name = "Local", .team = 0, .demosTaken = 3};
        CarTelemetry car;
        car.sampledSeconds = 300;
        car.zeroBoostSeconds = 45;
        car.supersonicSeconds = 54;
        car.slowSeconds = 75;
        car.padsFromPickupEvents = true;
        car.bigPads = 6;
        car.smallPads = 20;
        car.stolenBigPads = 3;
        p.car = car;
        a.players.push_back(p);
        m.analytics = a;
        state->summaries->OnMatchSaved(m);
        state->summaries->TickForTesting(static_cast<int64_t>(std::time(nullptr)));
    }
    auto db = std::make_shared<DatabaseManager>();
    ASSERT_TRUE(db->Initialize(":memory:"));
    database::sqlite::Connection conn(db->GetRawDb(), false);
    conn.Execute(R"(
        INSERT INTO Seasons(season,starts_at,ends_at,source) VALUES(20,1700000000,1700400000,'official');
        INSERT INTO Matches(id,timestamp,arena,win,match_guid,playlist_id,gamemode,our_score,their_score)
        VALUES (101,datetime(1700200000,'unixepoch'),'DFH Stadium',1,'pro-a',11,'2v2',3,1),
               (102,datetime(1700200300,'unixepoch'),'DFH Stadium',0,'pro-b',11,'2v2',1,3);
        INSERT INTO MatchPlayers(id,match_id,primary_id,name,team,mmr)
        VALUES (101,101,'Steam|capture_self','Local',0,1200),
               (102,102,'Steam|capture_self','Local',0,1190);
    )");
    if (entitlement.IsPro()) {
        conn.Execute(R"(
            WITH RECURSIVE n(i) AS (SELECT 1 UNION ALL SELECT i+1 FROM n WHERE i<20)
            INSERT INTO Matches(id,timestamp,arena,win,match_guid,playlist_id,gamemode,our_score,their_score)
                SELECT 200+i,datetime(1700200300+i*300,'unixepoch'),'DFH Stadium',i%3<>0,'party-'||i,11,'2v2',
                       CASE WHEN i%3<>0 THEN 3 ELSE 1 END,2 FROM n;
            INSERT INTO MatchPlayers(match_id,primary_id,name,team)
                SELECT id,'Steam|capture_self','Local',0 FROM Matches WHERE id>200;
            INSERT INTO MatchPlayers(match_id,primary_id,name,team)
                SELECT id,CASE WHEN id<212 THEN 'Steam|sam' ELSE 'Steam|pine' END,
                       CASE WHEN id<212 THEN 'Sam' ELSE 'Pine' END,0 FROM Matches WHERE id>200;
            INSERT INTO MatchAnalytics(match_id,format_version,data)
                SELECT id,1,CASE WHEN id<212 THEN
                    '{"v":1,"playSeconds":300,"possession":[160,140],"kickoffs":[{"firstTouchTeam":1,"possessionTeam":0},{"firstTouchTeam":0,"possessionTeam":0}],
                      "players":[{"id":"Steam|capture_self","team":0,"demosTaken":1,"car":{"sampledSeconds":300,"zeroBoostSeconds":36}}]}'
                ELSE
                    '{"v":1,"playSeconds":300,"possession":[135,165],"kickoffs":[{"firstTouchTeam":0,"possessionTeam":1},{"firstTouchTeam":0,"possessionTeam":0}],
                      "players":[{"id":"Steam|capture_self","team":0,"demosTaken":2,"car":{"sampledSeconds":300,"zeroBoostSeconds":42}}]}'
                END FROM Matches WHERE id>200;
            INSERT INTO ProChallenges(id,account,playlist_id,metric,target,baseline,baseline_matches,higher_is_better,game_count,status,source_finding,started_at,ended_at)
            VALUES (1,'Steam|capture_self',11,'possession',55,50,30,1,5,1,'possession',1700200000,1700202000),
                   (2,'Steam|capture_self',11,'zero_boost',12,13,32,0,10,0,'zero_boost',1700205000,NULL);
            INSERT INTO ProChallengeMatches(challenge_id,match_id,value,met,recorded_at)
                SELECT 1,id,CASE WHEN id<204 THEN 53 ELSE 60 END,id>=204,1700202000 FROM Matches WHERE id BETWEEN 201 AND 205;
        )");
        if (panel) {
            conn.Execute(R"(
                UPDATE Matches SET timestamp=datetime('now','-'||(241-id)||' hours'), win=id%2 WHERE id>200;
                UPDATE MatchPlayers SET primary_id='Steam|pine', name='Pine' WHERE match_id=201 AND primary_id='Steam|sam';
                UPDATE MatchPlayers SET mmr=1010+match_id WHERE match_id>200 AND primary_id='Steam|capture_self';
                UPDATE MatchAnalytics SET data=replace(data,'"zeroBoostSeconds":42','"zeroBoostSeconds":36') WHERE match_id>200;
                UPDATE MatchAnalytics SET data=replace(data,'"zeroBoostSeconds":36','"zeroBoostSeconds":54') WHERE match_id%2=0;
                UPDATE ProChallenges SET started_at=unixepoch('now')-26*3600-1800 WHERE id=2;
                UPDATE ProChallenges SET started_at=unixepoch('now')-42*3600, ended_at=unixepoch('now')-36*3600 WHERE id=1;
                INSERT INTO ProCoachingReports(account,playlist_id,first_match_id,last_match_at,session_matches,baseline_matches,saved_at)
                    SELECT 'Steam|capture_self',11,id,unixepoch(timestamp)+4*3600,5,24,unixepoch(timestamp)+4*3600 FROM Matches WHERE id IN (201,206);
                INSERT INTO ProCoachingFindings(account,playlist_id,first_match_id,finding_id,kind,severity,value,baseline,sample_matches,baseline_matches)
                    SELECT account,playlist_id,first_match_id,'own_third',1,2,48,35,5,24 FROM ProCoachingReports;
                INSERT INTO ProCoachingFindings(account,playlist_id,first_match_id,finding_id,kind,severity,value,baseline,sample_matches,baseline_matches)
                    VALUES ('Steam|capture_self',11,206,'zero_boost',2,2,12,17,5,24);
                INSERT INTO MatchPlayers(match_id,primary_id,name,team,mmr,is_opponent)
                    SELECT id,'Steam|opponent1','Alex',1,CASE WHEN id BETWEEN 201 AND 211 THEN 1270 ELSE 1210 END,1 FROM Matches;
                INSERT INTO MatchPlayers(match_id,primary_id,name,team,mmr,is_opponent)
                    SELECT id,'Steam|opponent2','Cam',1,CASE WHEN id BETWEEN 201 AND 211 THEN 1290 ELSE 1230 END,1 FROM Matches;
            )");
            for (int win : {0, 1}) {
                auto field = CaptureBoostMapAnalytics(account);
                for (int i = 0; i < 24; ++i) {
                    const float x = static_cast<float>(((i * 5) % 7 - 3) * 1000);
                    const float y = static_cast<float>((i % 11 - 5) * 800 + (win ? 1000 : 0));
                    field.hits.push_back({static_cast<float>(i * 10), account, 0, {x, y}});
                }
                if (win) std::reverse(field.players.front().padsTaken.begin(), field.players.front().padsTaken.end());
                database::sqlite::Statement addMaps(conn, R"(
                    UPDATE MatchAnalytics SET data=json_set(data,
                        '$.hits',json_extract(?1,'$.hits'),'$.hitPlayers',json_extract(?1,'$.hitPlayers'),
                        '$.boostPads',json_extract(?1,'$.boostPads'),'$.players[0].padsTaken',json_extract(?1,'$.players[0].padsTaken'))
                    WHERE match_id BETWEEN 201 AND 218 AND match_id%2=?2;
                )");
                addMaps.Bind(1, MatchAnalyticsToJson(field).dump());
                addMaps.Bind(2, win);
                addMaps.Execute();
                for (const bool sam : {false, true}) {
                    MatchAnalytics replay;
                    ReplayPositioning pos{.trackedSeconds = 300, .avgTeammateDistance = sam ? 2200.0f : 2700.0f, .mostBackSeconds = sam ? 126.0f : 150.0f, .thirdSeconds = win ? std::array{96.0f, 99.0f, 105.0f} : std::array{126.0f, 99.0f, 75.0f}, .rotationSeconds = 300, .firstManSeconds = win ? 144.0f : 126.0f, .secondManSeconds = win ? 132.0f : 150.0f, .ambiguousRoleSeconds = 24};
                    ReplayPlays plays{.whiffs = win ? 2 : 4, .beatenToBall = 3, .doubleCommits = win ? 0 : 2, .fiftyWins = win ? 6 : 4, .fiftyLosses = 5, .fiftyNeutral = 1, .speedFlips = 3, .halfFlips = 2, .wavedashes = 1, .flicks = win, .flipResets = 0, .airDribbles = 0, .ceilingShots = 0};
                    plays.kickoffs = {{"diagonal", "speed_flip", win ? "win" : "loss"}, {"center", "front_flip", "neutral"}};
                    plays.goalsAgainst = {{.seconds = 60, .x = sam ? 700.0f : -900.0f, .y = win ? -4300.0f : 1200.0f, .ballY = -2500, .lastBack = win == 1, .aheadOfBall = win == 0, .boost = 15.0f, .at = ReplayClock{1500, 240}}};
                    if (!win) plays.moments = {{"commit_missed", {2806, 220}}, {"commit_both_missed", {9000, 14, true}}, {"whiff", {4000, 180}}};
                    replay.players.push_back({.primaryId = account, .team = 0, .positioning = pos, .plays = std::move(plays)});
                    std::swap(pos.firstManSeconds, pos.secondManSeconds);
                    pos.mostBackSeconds = 300 - pos.mostBackSeconds;
                    replay.players.push_back({.primaryId = sam ? "Steam|sam" : "Steam|pine", .team = 0, .positioning = pos});
                    database::sqlite::Statement positions(conn, R"(
                        UPDATE MatchAnalytics SET data=json_set(data,
                            '$.players[0].positioning',json_extract(?1,'$.players[0].positioning'),
                            '$.players[0].plays',json_extract(?1,'$.players[0].plays'),
                            '$.players[1]',json_extract(?1,'$.players[1]'))
                        WHERE match_id>200 AND match_id%2=?2 AND (match_id BETWEEN 202 AND 211)=?3;
                    )");
                    positions.Bind(1, MatchAnalyticsToJson(replay).dump());
                    positions.Bind(2, win);
                    positions.Bind(3, static_cast<int>(sam));
                    positions.Execute();
                }
            }
            const auto replayDir = std::filesystem::temp_directory_path() / "omnistats-capture-replays";
            std::filesystem::create_directories(replayDir);
            database::sqlite::Statement recent(conn, "SELECT match_guid FROM Matches WHERE id BETWEEN 201 AND 220 AND match_guid<>'';");
            while (recent.Step()) {
                const auto guid = recent.Get<std::string>(0);
                const auto file = replayDir / (guid + ".replay");
                std::ofstream(file) << "replay";
                database::sqlite::Statement saved(conn, "INSERT INTO ReplayUploads(file_path,file_name,match_guid,created_at,updated_at) VALUES (?1,?2,?2,0,0);");
                saved.Bind(1, file.string());
                saved.Bind(2, guid);
                saved.Execute();
            }
            LiveMatchStoreTestAccess::Update(*state->liveMatch, [](MatchState& match) {
                match.sessionTotals.wins = 2;
                match.sessionTotals.losses = 3;
                match.sessionMatchGuids = {"party-16", "party-17", "party-18", "party-19", "party-20"};
                match.sessionStartedAtUnix = std::time(nullptr) - 26 * 3600;
                match.lastMatchEndedAtUnix = std::time(nullptr) - 21 * 3600;
            });
        }
    }
    state->summaries->Start();
    RmlUiController controller(state, db);
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1920, 1080, 1.0f));
    controller.Update(config, false);
    auto* context = Rml::GetContext("omnistats");
    ASSERT_NE(context, nullptr);
    const auto find = [&](const char* selector) -> Rml::Element* {
        controller.Update(config, false);
        controller.Render();
        for (int i = 0; i < context->GetNumDocuments(); ++i) {
            Rml::ElementList elements;
            context->GetDocument(i)->QuerySelectorAll(elements, selector);
            for (auto* element : elements)
                if (element->IsVisible(true)) return element;
        }
        return nullptr;
    };
    const auto capture = [&](const std::string& name) {
        const float clear[4] = {0.0f, 0.0f, 0.0f, 1.0f};
        warp.context->OMSetRenderTargets(1, warp.target.GetAddressOf(), nullptr);
        Settle(controller);
        warp.context->ClearRenderTargetView(warp.target.Get(), clear);
        controller.Render();
        std::string error;
        const auto size = context->GetDimensions();
        EXPECT_TRUE(RmlCapture::SaveBoundRenderTargetRegion(warp.context.Get(), 0, 0, size.x, size.y, 0.0f,
                                                            (outDir / (prefix + name + ".png")).wstring(), error))
            << error;
    };
    const auto openTab = [&](const char* tab) {
        const std::string selector = std::string("[data-tab='") + tab + "'][data-action='insights-tab']";
        auto* button = find(selector.c_str());
        ASSERT_NE(button, nullptr) << tab;
        button->DispatchEvent("click", {});
    };
    const auto showSection = [&](const char* selector) {
        auto* section = find(selector);
        ASSERT_NE(section, nullptr) << selector;
        auto* body = section->GetParentNode();
        while (body && !body->IsClassSet("view-body"))
            body = body->GetParentNode();
        ASSERT_NE(body, nullptr);
        body->SetScrollTop(body->GetScrollTop() + section->GetAbsoluteTop() - body->GetAbsoluteTop() - 8.0f);
        find(selector);
    };

    if (panel) {
        const auto click = [&](const char* selector) {
            auto* button = find(selector);
            ASSERT_NE(button, nullptr) << selector;
            button->DispatchEvent("click", {});
        };
        ASSERT_NE(find(".topbar-actions [data-action='pro-open']"), nullptr);
        capture("topbar");
        click(".topbar-actions [data-action='open-settings']");
        ASSERT_NE(find(".settings-footer [data-action='pro-open']"), nullptr);
        click("[data-action='close-settings']");
        ASSERT_TRUE(WaitForTestCondition([&] { return find(".settings-footer") == nullptr; }));
        click(".topbar-actions [data-action='pro-open']");
        ASSERT_TRUE(WaitForTestCondition([&] {
            auto* overview = find(".pro-overview");
            return overview && overview->GetInnerRML().find(entitlement.IsPro() ? "+19" : "Example reports") != std::string::npos;
        }));
        const auto content = find(".pro-overview")->GetInnerRML();
        if (entitlement.IsPro()) {
            EXPECT_NE(content.find("50%"), std::string::npos);
            EXPECT_NE(content.find("6 of 10 games"), std::string::npos);
            EXPECT_NE(content.find("Pine"), std::string::npos);
            EXPECT_NE(content.find("All 20 of your ranked games"), std::string::npos);
            EXPECT_NE(find(".pro-window .pro-trial"), nullptr);
        } else {
            EXPECT_EQ(find(".pro-overview .pro-week"), nullptr);
            EXPECT_EQ(find(".pro-overview .coach-progress"), nullptr);
            EXPECT_EQ(find(".pro-window .pro-preview-label"), nullptr);
            ASSERT_NE(find(".pro-overview .free-coach-status"), nullptr);
        }
        capture("overview");
        click(".pro-overview [data-page='weekly']");
        ASSERT_TRUE(WaitForTestCondition([&] { return find("#pro-body .weekly-row") != nullptr; }));
        const auto weekly = find("#pro-body .weekly-report")->GetInnerRML();
        EXPECT_NE(weekly.find(entitlement.IsPro() ? "1211 to 1230" : "1230 to 1262"), std::string::npos);
        EXPECT_NE(weekly.find("saved sessions"), std::string::npos);
        EXPECT_NE(weekly.find("Met the target"), std::string::npos);
        auto* heading = find(".weekly-header .weekly-delta");
        auto* delta = find(".weekly-row .weekly-delta");
        ASSERT_NE(heading, nullptr);
        ASSERT_NE(delta, nullptr);
        EXPECT_NEAR(heading->GetAbsoluteOffset(Rml::BoxArea::Border).x, delta->GetAbsoluteOffset(Rml::BoxArea::Border).x, 1.0f);
        if (!entitlement.IsPro()) ASSERT_NE(find(".pro-window .pro-preview-label"), nullptr);
        std::this_thread::sleep_for(std::chrono::milliseconds(400));
        controller.Update(config, false);
        capture("weekly");
        click(".pro-window [data-page='overview']");
        click(".pro-overview [data-action='pro-open-trends']");
        ASSERT_TRUE(WaitForTestCondition([&] { return find("#pro-body .trend-week-table") != nullptr; }));
        capture("trends");
        controller.Resize(800, 600, 1.25f);
        controller.Update(Config::Read(), true);
        auto* track = find("#pro-body .trend-week-rate .trend-track");
        ASSERT_NE(track, nullptr);
        EXPECT_GT(track->GetClientWidth(), 100.0f);
        capture("trends-compact");
        auto* weeklyPicker = find(".pro-picker [data-page='weekly']");
        ASSERT_NE(weeklyPicker, nullptr);
        ASSERT_TRUE(weeklyPicker->Focus());
        context->ProcessKeyDown(Rml::Input::KI_RETURN, 0);
        context->ProcessKeyUp(Rml::Input::KI_RETURN, 0);
        ASSERT_TRUE(WaitForTestCondition([&] { return find(".pro-picker [data-page='weekly'].active") && find("#pro-body .weekly-report"); }));
        click(".pro-picker [data-page='trends']");
        ASSERT_TRUE(WaitForTestCondition([&] { return find(".pro-picker [data-page='trends'].active") && find("#pro-body #trend-details-toggle"); }));
        controller.Resize(1920, 1080, 1.0f);
        controller.Update(Config::Read(), true);
        click("#pro-body #trend-details-toggle");
        ASSERT_NE(find("#pro-body [data-action='pro-trend-metric']"), nullptr);
        click(".pro-window [data-page='challenges']");
        ASSERT_NE(find("#pro-body .coach-challenge"), nullptr);
        EXPECT_EQ(find("#pro-body [data-action='challenge-cancel']") != nullptr, entitlement.IsPro());
        capture("challenges");
        click(".pro-window [data-page='coach']");
        ASSERT_TRUE(WaitForTestCondition([&] { return find(entitlement.IsPro() ? "#pro-body .coach-observation" : "#pro-body .free-coach-status") != nullptr; }));
        if (!entitlement.IsPro()) {
            EXPECT_EQ(find("#pro-body .coach-finding"), nullptr);
            click("#pro-body [data-page='coach-example']");
            ASSERT_NE(find("#pro-body .coach-finding"), nullptr);
            ASSERT_NE(find(".pro-window .pro-preview-label"), nullptr);
            EXPECT_EQ(find("#pro-body .coach-challenge"), nullptr);
            EXPECT_EQ(find("#pro-body [data-action='challenge-start']"), nullptr);
            capture("coach-example");
        }
        click(".pro-window [data-page='roadmap']");
        ASSERT_NE(find("#pro-body .roadmap"), nullptr);
        EXPECT_EQ(find("#pro-body [data-action='roadmap-target']") != nullptr, entitlement.IsPro());
        if (entitlement.IsPro()) {
            ASSERT_TRUE(WaitForTestCondition([&] {
                auto* community = find("#pro-body .roadmap-community");
                return community && community->GetInnerRML().find("collecting data for Grand Champion") != std::string::npos;
            }));
        } else {
            ASSERT_NE(find("#pro-body .roadmap-comparison"), nullptr);
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(400));
        controller.Update(config, false);
        capture("roadmap");
        click(".pro-window [data-page='duo']");
        click(entitlement.IsPro() ? "#pro-body [data-action='pro-party-toggle'][data-index='1']" : "#pro-body [data-action='pro-party-toggle']");
        ASSERT_NE(find("#pro-body .party-details"), nullptr);
        EXPECT_EQ(find("#pro-body [data-action='pro-party-history']") != nullptr, entitlement.IsPro());
        EXPECT_NE(find("#pro-body .party-details")->GetInnerRML().find("Opponent MMR"), std::string::npos);
        const auto details = find("#pro-body .party-details")->GetInnerRML();
        EXPECT_NE(details.find(entitlement.IsPro() ? "10 together, 10 without" : "32 together, 79 without"), std::string::npos);
        EXPECT_NE(details.find(entitlement.IsPro() ? "-5.0 m" : "+2.3 m"), std::string::npos);
        if (entitlement.IsPro()) {
            EXPECT_NE(details.find("5.0 m closer together"), std::string::npos);
            EXPECT_NE(details.find("Both groups had the same win rate"), std::string::npos);
            EXPECT_EQ(details.find("treat the gap"), std::string::npos);
        } else {
            EXPECT_EQ(details.find("+0.0 pp"), std::string::npos);
            EXPECT_EQ(details.find("+0.00"), std::string::npos);
        }
        EXPECT_NE(details.find("Time as first man"), std::string::npos);
        std::this_thread::sleep_for(std::chrono::milliseconds(400));
        controller.Update(config, false);
        EXPECT_EQ(find("#pro-body .party-method"), nullptr);
        capture("duo-expanded");
        click("#pro-body [data-section='party-method']");
        auto* method = find("#pro-body .party-method");
        ASSERT_NE(method, nullptr);
        EXPECT_NE(method->GetInnerRML().find("95% intervals"), std::string::npos);
        EXPECT_NE(method->GetInnerRML().find("100 MMR"), std::string::npos);
        capture("duo-method");
        click("#pro-body [data-section='party-method']");
        EXPECT_EQ(find("#pro-body .party-method"), nullptr);
        if (entitlement.IsPro()) {
            click("#pro-body [data-action='pro-party-history']");
            ASSERT_TRUE(WaitForTestCondition([&] { return find(".history-row[data-match-id='211']") != nullptr; }));
            EXPECT_EQ(find(".history-row[data-match-id='212']"), nullptr);
            click("[data-action='history-close']");
            click("[data-action='pro-open']");
            ASSERT_TRUE(WaitForTestCondition([&] { return find(".pro-overview") != nullptr; }));
        }
        click(".pro-window [data-page='season']");
        ASSERT_TRUE(WaitForTestCondition([&] { return find("#pro-body .pro-stat") != nullptr; }));
        click(".pro-window [data-page='maps']");
        ASSERT_TRUE(WaitForTestCondition([&] { return find("#pro-body .field-cell") && find("#pro-body .boost-pad"); }));
        EXPECT_EQ(find("#pro-body [data-action='field-playlist']") != nullptr, entitlement.IsPro());
        EXPECT_EQ(find("#pro-body [data-action='field-days']") != nullptr, entitlement.IsPro());
        if (!entitlement.IsPro()) ASSERT_NE(find(".pro-window .pro-preview-label"), nullptr);
        std::this_thread::sleep_for(std::chrono::milliseconds(400));
        controller.Update(config, false);
        capture("field-maps");
        auto* positioning = find("#pro-body .field-positioning");
        ASSERT_NE(positioning, nullptr);
        const auto times = positioning->GetInnerRML();
        EXPECT_NE(times.find("First man"), std::string::npos);
        EXPECT_NE(times.find(entitlement.IsPro() ? "48.0%" : "47.0%"), std::string::npos);
        EXPECT_NE(times.find(entitlement.IsPro() ? "42.0%" : "41.0%"), std::string::npos);
        auto* mapsBody = find("#pro-body");
        ASSERT_NE(mapsBody, nullptr);
        mapsBody->SetScrollTop(mapsBody->GetScrollHeight());
        controller.Update(config, false);
        capture("field-positioning");
        mapsBody->SetScrollTop(0);
        controller.Update(config, false);
        click(".pro-window [data-page='replays']");
        ASSERT_TRUE(WaitForTestCondition([&] { return find("#pro-body .habit-goals .pitch-dot") != nullptr; }));
        const auto habits = find("#pro-body")->GetInnerRML();
        EXPECT_NE(habits.find("Possible double commits"), std::string::npos);
        EXPECT_NE(habits.find("contests"), std::string::npos);
        EXPECT_NE(habits.find("Speed flip"), std::string::npos);
        EXPECT_NE(habits.find(entitlement.IsPro() ? "2.0" : "2.1"), std::string::npos);
        std::this_thread::sleep_for(std::chrono::milliseconds(400));
        controller.Update(config, false);
        capture("replay-habits");
        auto* watch = find("#pro-body .habit-moments");
        ASSERT_NE(watch, nullptr);
        EXPECT_EQ(find("#pro-body [data-action='watch-play']") != nullptr, entitlement.IsPro());
        watch->ScrollIntoView(true);
        controller.Update(config, false);
        capture("replay-habits-watch");
        click("#pro-body [data-kind='goals']");
        EXPECT_NE(find("#pro-body .habit-moments")->GetInnerRML().find("ahead of the ball"), std::string::npos);
        mapsBody->SetScrollTop(mapsBody->GetScrollHeight());
        controller.Update(config, false);
        capture("replay-habits-goals");
        Rml::ElementList markers;
        mapsBody->QuerySelectorAll(markers, ".habit-goals button.goal-cluster");
        int total = 0;
        for (auto* marker : markers)
            if (marker->IsVisible(true)) total += std::atoi(marker->GetInnerRML().c_str());
        EXPECT_EQ(total, 20);
        click("#pro-body button.goal-cluster");
        auto* plays = find("#pro-body .goal-plays");
        ASSERT_NE(plays, nullptr);
        Rml::ElementList listed;
        plays->QuerySelectorAll(listed, ".party-row");
        EXPECT_EQ(std::ranges::count_if(listed, [](auto* play) { return play->IsVisible(true); }), 5);
        EXPECT_EQ(find("#pro-body .goal-plays [data-action='watch-play']") != nullptr, entitlement.IsPro());
        capture("replay-habits-cluster");
        click("#pro-body .goal-plays [data-action='habit-cluster']");
        EXPECT_EQ(find("#pro-body .goal-plays"), nullptr);
        click(".pro-window [data-page='maps']");
        ASSERT_TRUE(WaitForTestCondition([&] { return find("#pro-body .field-cell") != nullptr; }));
        if (entitlement.IsPro()) {
            const auto maps = find("#pro-body .field-results")->GetInnerRML();
            EXPECT_NE(maps.find("9 of 10 with pad data"), std::string::npos);
            EXPECT_NE(maps.find("216 touches"), std::string::npos);
            auto* pad = find("#pro-body .boost-pad.big");
            ASSERT_NE(pad, nullptr);
            const auto center = pad->GetAbsoluteOffset() + pad->GetBox().GetSize() * 0.5f;
            EXPECT_TRUE(pad->GetParentNode()->IsPointWithinElement(center));
            context->ProcessMouseMove(static_cast<int>(center.x), static_cast<int>(center.y), 0);
            ASSERT_NE(find("#pro-body .pitch-tooltip"), nullptr);
            capture("field-maps-pad");
            context->ProcessMouseMove(0, 0, 0);
            click("#pro-body [data-action='field-days'][data-days='90']");
            ASSERT_TRUE(WaitForTestCondition([&] { return find("#pro-body [data-days='90'].active") && find("#pro-body .field-cell"); }));
            click("#pro-body [data-action='field-playlist'][data-playlist='10']");
            ASSERT_TRUE(WaitForTestCondition([&] { return find("#pro-body .field-empty") != nullptr; }));
            EXPECT_EQ(find("#pro-body .boost-pad"), nullptr);
        }
        if (!entitlement.IsPro()) {
            click(".pro-window [data-page='overview']");
            ASSERT_TRUE(WaitForTestCondition([&] { return find(".pro-overview .replay-setup") != nullptr; }));
            EXPECT_NE(find(".pro-overview .replay-setup")->GetInnerRML().find("No ranked"), std::string::npos);
            conn.Execute(R"(
                WITH RECURSIVE n(i) AS (SELECT 1 UNION ALL SELECT i+1 FROM n WHERE i<20)
                INSERT INTO Matches(id,timestamp,arena,win,match_guid,playlist_id,gamemode,our_score,their_score)
                    SELECT 450+i,datetime('now','-'||(48+i)||' hours'),'DFH Stadium',i%2,'earlier-'||i,11,'2v2',i%2*2,1 FROM n;
                INSERT INTO MatchPlayers(match_id,primary_id,name,team) SELECT id,'Steam|capture_self','Local',0 FROM Matches WHERE id>450;
                INSERT INTO MatchAnalytics(match_id,format_version,data)
                    SELECT id,1,'{"v":1,"playSeconds":300,"players":[{"id":"Steam|capture_self","team":0,"car":{"sampledSeconds":300,"zeroBoostSeconds":'||(30+id%5)||'}'||
                                CASE WHEN id<454 THEN ',"plays":{"whiffs":1}' ELSE '' END||'}]}' FROM Matches WHERE id>450;
            )");
            // Direct fixture writes bypass the invalidation performed by match saves.
            db->InsightsModel().Invalidate(account);
            click("[data-action='pro-close']");
            click(".topbar-actions [data-action='pro-open']");
            ASSERT_TRUE(WaitForTestCondition([&] {
                auto* setup = find(".pro-overview .replay-setup");
                return setup && setup->GetInnerRML().find("3 of your 20 ranked games") != std::string::npos;
            }));
            EXPECT_NE(find(".pro-overview .replay-setup [data-action='open-replay-settings']"), nullptr);
            capture("replay-setup");
            if (ProEngine::Available()) {
                click(".pro-window [data-page='coach']");
                ASSERT_NE(find("#pro-body .free-coach-status"), nullptr);
                EXPECT_EQ(find("#pro-body .coach-challenge"), nullptr);
                EXPECT_EQ(find("#pro-body .coach-finding"), nullptr);
                capture("free-coach-waiting");
                conn.Execute(R"(
                    INSERT INTO Sessions(id,account,started_at,ended_at) VALUES (90,'Steam|capture_self',unixepoch('now')-7200,unixepoch('now')-600);
                    WITH RECURSIVE n(i) AS (SELECT 1 UNION ALL SELECT i+1 FROM n WHERE i<5)
                    INSERT INTO Matches(id,timestamp,arena,win,match_guid,playlist_id,gamemode,our_score,their_score,session_id)
                        SELECT 500+i,datetime('now','-'||(100-i*10)||' minutes'),'DFH Stadium',0,'free-'||i,11,'2v2',1,2,90 FROM n;
                    INSERT INTO MatchPlayers(match_id,primary_id,name,team) SELECT id,'Steam|capture_self','Local',0 FROM Matches WHERE id>500;
                    INSERT INTO MatchAnalytics(match_id,format_version,data)
                        SELECT id,1,'{"v":1,"playSeconds":300,"players":[{"id":"Steam|capture_self","team":0,"car":{"sampledSeconds":300,"zeroBoostSeconds":120}}]}'
                        FROM Matches WHERE id>500;
                )");
                db->InsightsModel().Invalidate(account);
                click("[data-action='pro-close']");
                click(".topbar-actions [data-action='pro-open']");
                ASSERT_TRUE(WaitForTestCondition([&] { return find(".pro-overview .free-coach") != nullptr; }));
                EXPECT_EQ(find(".pro-overview .pro-week"), nullptr);
                EXPECT_EQ(find(".pro-overview .coach-progress"), nullptr);
                capture("free-coach-ready");
                click(".pro-overview .free-coach [data-page='coach']");
                ASSERT_NE(find("#pro-body .free-coach-more"), nullptr);
                ASSERT_NE(find("#pro-body [data-action='free-coach-games']"), nullptr);
                EXPECT_EQ(find("#pro-body .free-coach-status"), nullptr);
                EXPECT_EQ(find("#pro-body .coach-challenge"), nullptr);
                EXPECT_EQ(find("#pro-body .coach-status"), nullptr);
                EXPECT_EQ(find(".pro-window .pro-preview-label"), nullptr);
                std::this_thread::sleep_for(std::chrono::milliseconds(400));
                controller.Update(config, false);
                capture("free-coach");
                click(".pro-window [data-page='overview']");
                EXPECT_EQ(find(".pro-window .pro-preview-label"), nullptr);
                EXPECT_EQ(find(".pro-overview .pro-week"), nullptr);
            }
            state->entitlements->SetSnapshotForTesting(EntitlementSnapshot{.state = EntitlementSnapshot::State::SignedOut, .offerEnabled = true});
            ASSERT_NE(find(".pro-window [data-action='account-sign-in']"), nullptr);
            capture("signed-out");
            state->entitlements->SetSnapshotForTesting(EntitlementSnapshot{.state = EntitlementSnapshot::State::SignedOut});
            EXPECT_EQ(find(".topbar-actions [data-action='pro-open']"), nullptr);
            EXPECT_EQ(find(".pro-window"), nullptr);
            capture("hidden");
        } else {
            click(".pro-window [data-page='overview']");
            LiveMatchStoreTestAccess::Update(*state->liveMatch, [](MatchState& match) {
                match.myPrimaryId = "Steam|new_account";
                match.sessionTotals = {};
                match.sessionMatchGuids.clear();
            });
            ASSERT_TRUE(WaitForTestCondition([&] {
                auto* overview = find(".pro-overview");
                return overview && overview->GetInnerRML().find("No rating saved") != std::string::npos;
            }));
            const auto empty = find(".pro-overview")->GetInnerRML();
            EXPECT_EQ(empty.find("Pine"), std::string::npos);
            EXPECT_EQ(empty.find("6 of 10 games"), std::string::npos);
            EXPECT_NE(empty.find("No 2v2 games in the last 7 days."), std::string::npos);
            capture("empty");
            click(".pro-window [data-page='weekly']");
            ASSERT_TRUE(WaitForTestCondition([&] { return find(".weekly-report .pro-empty") != nullptr; }));
            EXPECT_EQ(find(".weekly-report .weekly-row"), nullptr);
            EXPECT_EQ(find(".weekly-report")->GetInnerRML().find("1211"), std::string::npos);
            std::this_thread::sleep_for(std::chrono::milliseconds(400));
            controller.Update(config, false);
            capture("weekly-empty");
            conn.Execute(R"(
                UPDATE ReplayUploads SET analysis_version=1000;
                INSERT INTO Matches(id,timestamp,arena,win,match_guid,playlist_id,gamemode,our_score,their_score)
                    VALUES (900,datetime('now','-1 hour'),'DFH Stadium',1,'no-replay',11,'2v2',2,1);
                INSERT INTO MatchPlayers(match_id,primary_id,name,team) VALUES (900,'Steam|new_account','Local',0);
                INSERT INTO MatchAnalytics(match_id,format_version,data) VALUES (900,1,'{"v":1,"playSeconds":300,"players":[{"id":"Steam|new_account","team":0}]}');
            )");
            db->InsightsModel().Invalidate("Steam|new_account");
            auto saving = config;
            saving.analyze_saved_replays = saving.auto_save_replays = true;
            saving.key_save_replay = VK_BACK;
            controller.Update(saving, true);
            click(".pro-window [data-page='replays']");
            state->status->replaySaveMissedKey.store(VK_BACK);
            const bool explained = WaitForTestCondition([&] {
                controller.Update(saving, false);
                auto* note = find(".habit-empty .pro-note");
                return note && note->GetInnerRML().find("Auto-save presses") != std::string::npos;
            });
            capture("replay-habits-empty");
            ASSERT_TRUE(explained);
            controller.Update(config, true);
            click("[data-action='pro-close']");
            ASSERT_TRUE(WaitForTestCondition([&] { return find(".pro-window") == nullptr; }));
            click("[data-action='insights-open']");
            EXPECT_NE(find("[data-action='insights-tab'][data-tab='coach']"), nullptr);
        }
        return;
    }
    controller.OpenInsights();
    if (!expectVisible) {
        EXPECT_EQ(find("[data-tab='coach'][data-action='insights-tab']"), nullptr);
        openTab("people");
        EXPECT_EQ(find(".pro-section"), nullptr);
        capture("people");
        return;
    }
    openTab("coach");
    if (entitlement.IsPro()) {
        ASSERT_TRUE(WaitForTestCondition([&] { return find(".coach-empty") != nullptr; }));
        capture("coach-empty");
        LiveMatchStoreTestAccess::Update(*state->liveMatch, [&](MatchState& match) {
            match.sessionTotals.wins = 1;
            match.sessionMatchGuids = {"party-20"};
            match.sessionStartedAtUnix = 1700206200;
            match.lastMatchEndedAtUnix = 1700206300;
            match.lastSessionRecap = {.valid = true, .endedAtUnix = 1700200300, .account = account, .startedAtUnix = 1700199900, .matchGuids = {"pro-a", "pro-b"}};
            match.lastSessionRecap.totals.wins = match.lastSessionRecap.totals.losses = 1;
        });
        const auto shows = [&](const char* record) {
            auto* observation = find(".coach-observation");
            return observation && observation->GetInnerRML().find(record) != std::string::npos;
        };
        ASSERT_TRUE(WaitForTestCondition([&] { return shows("1 win · Time on zero boost: 14%"); }));
        openTab("recap");
        showSection(".coach-top");
        capture("recap-coach");
        auto* older = find("[data-action='recap-next-session']");
        ASSERT_NE(older, nullptr);
        older->DispatchEvent("click", {});
        openTab("coach");
        ASSERT_TRUE(WaitForTestCondition([&] { return shows("1W 1L"); }));
        capture("coach-previous");
        auto* newer = find("[data-action='coach-prev-session']");
        ASSERT_NE(newer, nullptr);
        newer->DispatchEvent("click", {});
        ASSERT_TRUE(WaitForTestCondition([&] { return shows("1 win · Time on zero boost: 14%"); }));
    } else {
        ASSERT_TRUE(WaitForTestCondition([&] { return find(".free-coach-status") != nullptr; }));
        EXPECT_EQ(find(".coach-finding"), nullptr);
        EXPECT_EQ(find(".roadmap"), nullptr);
        ASSERT_NE(find("[data-action='open-pro-example'][data-page='roadmap']"), nullptr);
        ASSERT_NE(find("[data-action='open-pro-example'][data-page='coach-example']"), nullptr);
    }
    capture("coach");
    if (entitlement.IsPro()) {
        ASSERT_TRUE(WaitForTestCondition([&] {
            auto* active = find(".coach-challenge");
            return active && active->GetInnerRML().find("Average so far 14% · 0 of 5 games on target") != std::string::npos;
        }));
        showSection(".challenge-past");
        capture("coach-challenges");
        conn.Execute(R"(
            INSERT INTO Matches(id,timestamp,arena,win,match_guid,playlist_id,gamemode,our_score,their_score)
            VALUES (300,datetime(1700206400,'unixepoch'),'DFH Stadium',1,'challenge-next',11,'2v2',2,1);
            INSERT INTO MatchPlayers(match_id,primary_id,name,team) VALUES (300,'Steam|capture_self','Local',0);
            INSERT INTO MatchAnalytics(match_id,format_version,data) VALUES (300,1,
                '{"v":1,"playSeconds":300,"players":[{"id":"Steam|capture_self","team":0,"car":{"sampledSeconds":300,"zeroBoostSeconds":30}}]}');
        )");
        const auto toast = [&] {
            auto* element = find(".toast");
            return element ? std::string(element->GetInnerRML().c_str()) : std::string{};
        };
        LiveMatchStoreTestAccess::Update(*state->liveMatch, [](MatchState& match) {
            match.inMatch = true;
            ++match.summarySequence;
        });
        for (int i = 0; i < 10; ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
            EXPECT_EQ(toast().find("Challenge"), std::string::npos);
        }
        LiveMatchStoreTestAccess::Update(*state->liveMatch, [](MatchState& match) { match.inMatch = false; });
        ASSERT_TRUE(WaitForTestCondition([&] { return toast().find("Challenge: 6 of 10 games, averaging 13% (target 12% or less).") != std::string::npos; }))
            << toast();
        capture("challenge-note");
        find("[data-action='challenge-cancel']")->DispatchEvent("click", {});
        ASSERT_TRUE(WaitForTestCondition([&] { return find(".coach-challenge") == nullptr && find("[data-action='challenge-retry']") != nullptr; }));
        find("[data-action='challenge-retry']")->DispatchEvent("click", {});
        ASSERT_TRUE(WaitForTestCondition([&] {
            auto* message = find(".challenge-message");
            return message && message->GetInnerRML().find("Time on zero boost · Doubles: You have 0 of 20 measured games in the last 30 days.") != std::string::npos;
        }));
        auto* message = find(".challenge-message");
        ASSERT_NE(message, nullptr);
        auto* body = message->GetParentNode();
        while (body && !body->IsClassSet("view-body"))
            body = body->GetParentNode();
        ASSERT_NE(body, nullptr);
        EXPECT_GE(message->GetAbsoluteTop(), body->GetAbsoluteTop());
        EXPECT_LE(message->GetAbsoluteTop() + message->GetOffsetHeight(), body->GetAbsoluteTop() + body->GetClientHeight());
        auto* retry = find("[data-action='challenge-retry']");
        ASSERT_NE(retry, nullptr);
        EXPECT_GT(retry->GetAbsoluteTop(), message->GetAbsoluteTop() + message->GetOffsetHeight());
        EXPECT_LE(retry->GetAbsoluteTop() + retry->GetOffsetHeight(), body->GetAbsoluteTop() + body->GetClientHeight());
        capture("coach-challenge-unavailable");

        ASSERT_TRUE(WaitForTestCondition([&] {
            auto* roadmap = find(".roadmap");
            return roadmap && roadmap->GetInnerRML().find("Road to Grand Champion I") != std::string::npos &&
                   roadmap->GetInnerRML().find("Champion I Div IV · 1190 MMR") != std::string::npos &&
                   roadmap->GetInnerRML().find("collecting data for Grand Champion") != std::string::npos;
        }));
        showSection(".roadmap");
        std::this_thread::sleep_for(std::chrono::milliseconds(400));
        controller.Update(config, false);
        capture("roadmap-collecting");
        conn.Execute(R"(
            WITH RECURSIVE n(i) AS (SELECT 0 UNION ALL SELECT i+1 FROM n WHERE i<39)
            INSERT INTO Matches(id,timestamp,arena,win,match_guid,playlist_id,gamemode,our_score,their_score)
                SELECT 400+i,datetime('now','-'||(i+1)||' hours'),'DFH Stadium',i%2,'roadmap-'||i,11,'2v2',
                       CASE WHEN i%2 THEN 3 ELSE 1 END,2 FROM n;
            INSERT INTO MatchPlayers(match_id,primary_id,name,team) SELECT id,'Steam|capture_self','Local',0 FROM Matches WHERE id>=400;
            INSERT INTO MatchAnalytics(match_id,format_version,data)
                SELECT id,1,'{"v":1,"playSeconds":300,"players":[{"id":"Steam|capture_self","team":0,"car":{"sampledSeconds":300,"zeroBoostSeconds":'||
                       CASE WHEN win THEN 24 + id%3 ELSE 54 + id%3 END||'}}]}' FROM Matches WHERE id>=400;
        )");
        db->InsightsModel().Invalidate(account);
        auto* legend = find("[data-action='roadmap-target'][data-tier='22']");
        ASSERT_NE(legend, nullptr);
        legend->DispatchEvent("click", {});
        ASSERT_TRUE(WaitForTestCondition([&] {
            auto* roadmap = find(".roadmap");
            return roadmap && roadmap->GetInnerRML().find("Road to Supersonic Legend") != std::string::npos &&
                   roadmap->GetInnerRML().find("Time on zero boost") != std::string::npos &&
                   roadmap->GetInnerRML().find("Supersonic Legend · Median: 9%") != std::string::npos &&
                   roadmap->GetInnerRML().find("645 games at Supersonic Legend") != std::string::npos &&
                   roadmap->GetInnerRML().find("over 40 games") != std::string::npos &&
                   find("[data-action='roadmap-target'][data-tier='0']") != nullptr;
        }));
        showSection(".roadmap");
        std::this_thread::sleep_for(std::chrono::milliseconds(400));
        controller.Update(config, false);
        capture("roadmap-focus");
        find("[data-action='roadmap-target'][data-tier='0']")->DispatchEvent("click", {});
        ASSERT_TRUE(WaitForTestCondition([&] {
            auto* roadmap = find(".roadmap");
            return roadmap && roadmap->GetInnerRML().find("Road to Grand Champion I") != std::string::npos &&
                   roadmap->GetInnerRML().find("collecting data for Grand Champion") != std::string::npos &&
                   roadmap->GetInnerRML().find("Median: 9%") == std::string::npos &&
                   find("[data-action='roadmap-target'][data-tier='0']") == nullptr;
        }));
    }
    auto* trends = find("[data-action='pro-open-trends']");
    ASSERT_NE(trends, nullptr);
    trends->DispatchEvent("click", {});
    auto* longRange = find("#pro-trends");
    ASSERT_NE(longRange, nullptr);
    EXPECT_LT(longRange->GetAbsoluteTop(), longRange->GetParentNode()->GetAbsoluteTop() + longRange->GetParentNode()->GetClientHeight());
    capture("trends");
    controller.Resize(800, 600, 1.25f);
    controller.Update(config, true);
    capture("trends-compact");
    controller.Resize(1920, 1080, 1.0f);
    controller.Update(config, true);
    openTab("people");
    ASSERT_TRUE(WaitForTestCondition([&] { return find(".pro-section") != nullptr; }));
    showSection(".pro-section");
    capture("people");
    if (!entitlement.IsPro()) {
        ASSERT_NE(find("[data-action='open-pro-example'][data-page='duo']"), nullptr);
        EXPECT_EQ(find("[data-action='pro-party-toggle']"), nullptr);
    } else {
        ASSERT_TRUE(WaitForTestCondition([&] { return find("[data-action='pro-party-toggle']") != nullptr; }));
        find("[data-action='pro-party-toggle']")->DispatchEvent("click", {});
        showSection(".party-details");
        capture("party-expanded");
        auto* recent = find("[data-action='pro-party-sort'][data-sort='recent']");
        ASSERT_NE(recent, nullptr);
        recent->DispatchEvent("click", {});
        ASSERT_TRUE(WaitForTestCondition([&] { return find("[data-action='pro-party-toggle']") != nullptr; }));
        find("[data-action='pro-party-toggle']")->DispatchEvent("click", {});
        showSection(".party-details");
        capture("party-small-sample");
        auto* month = find("[data-action='pro-party-days'][data-days='30']");
        ASSERT_NE(month, nullptr);
        month->DispatchEvent("click", {});
        ASSERT_TRUE(WaitForTestCondition([&] { return find(".party-empty") != nullptr; }));
        capture("party-empty");
    }
    openTab("season");
    ASSERT_TRUE(WaitForTestCondition([&] { return find(".pro-section") != nullptr; }));
    if (entitlement.IsPro()) {
        ASSERT_TRUE(WaitForTestCondition([&] { return find("#season-body .pro-stat") != nullptr; }));
    } else {
        EXPECT_EQ(find("#season-body .pro-stat"), nullptr);
        ASSERT_NE(find("#season-body [data-action='open-pro-example'][data-page='season']"), nullptr);
    }
    showSection("#season-body .pro-section");
    capture("season-full-wrapped");
    openTab("playstyle");
    ASSERT_TRUE(WaitForTestCondition([&] {
        return find(entitlement.IsPro() ? ".compare-block .compare-sample.label" : ".compare-block .compare-share") != nullptr;
    }));
    capture("playstyle-compare");
}

TEST(UiCapture, EmitProPanelTrialScreenshots) {
    if (!ProEngine::Available()) GTEST_SKIP() << "Built without the Pro engine.";
    const auto now = static_cast<int64_t>(std::time(nullptr));
    CaptureProInsights({.state = EntitlementSnapshot::State::Active, .status = "trialing", .expiresAtUnix = now + 4 * 86400 + 1800, .checkedAtUnix = now},
                       "pro-trial-", true, true);
}

TEST(UiCapture, EmitProPanelPreviewScreenshots) {
    CaptureProInsights({.state = EntitlementSnapshot::State::Inactive, .offerEnabled = true}, "pro-preview-", true, true);
}

TEST(UiCapture, EmitInsightsProPreviewScreenshots) {
    CaptureProInsights({.state = EntitlementSnapshot::State::Inactive, .offerEnabled = true, .checkedAtUnix = static_cast<int64_t>(std::time(nullptr))},
                       "insights-pro-preview-", true);
}

TEST(UiCapture, EmitInsightsProActiveScreenshots) {
    if (!ProEngine::Available()) GTEST_SKIP() << "Built without the Pro engine.";
    CaptureProInsights({.state = EntitlementSnapshot::State::Active, .status = "active", .source = "beta", .plan = "beta", .offerEnabled = true, .checkedAtUnix = static_cast<int64_t>(std::time(nullptr))},
                       "insights-pro-active-", true);
}

TEST(UiCapture, ProSectionsStayHiddenWithoutOfferOrPlan) {
    CaptureProInsights({.state = EntitlementSnapshot::State::Inactive, .checkedAtUnix = static_cast<int64_t>(std::time(nullptr))},
                       "insights-pro-hidden-", false);
}
