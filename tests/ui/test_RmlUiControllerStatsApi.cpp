#include "RmlUiControllerStateFixture.hpp"
#include "../database/TempDirectory.hpp"

TEST_F(RmlUiControllerStateTest, StatsApiBackgroundStateParticipatesInUiInvalidation) {
    WarpDevice warp;
    if (!warp.Create(1200, 900)) GTEST_SKIP() << "WARP not available.";
    auto state = std::make_shared<UiState>();
    state->ui.showMenu = true;
    RmlUiController controller(state, nullptr);
    const ConfigData config = Config::Read();
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1200, 900, 1.0f));
    controller.Update(config);
    controller.Render();
    auto* troubleshooting = SettingsRoot(controller)->QuerySelector("[data-action='settings-page'][data-page='10']");
    ASSERT_NE(troubleshooting, nullptr);
    troubleshooting->DispatchEvent("click", {});
    controller.Render();
    auto* check = SettingsRoot(controller)->QuerySelector("[data-action='statsapi-check']");
    ASSERT_NE(check, nullptr);
    EXPECT_FALSE(check->HasAttribute("disabled"));
    EXPECT_EQ(SettingsRoot(controller)->QuerySelector("[data-action='statsapi-fix']"), nullptr);
    ASSERT_EQ(SettingsRoot(controller)->GetInnerRML().find("file not found"), std::string::npos);

    {
        std::lock_guard lock(state->status->statsApiMutex);
        state->status->statsApiResult.status = StatsApiConfig::Status::WrongPort;
        state->status->statsApiResult.path = "C:/Users/PrivatePlayer/Games/Rocket League/TAGame/Config/DefaultStatsAPI.ini";
        state->status->statsApiResult.message = "Port does not match OmniStats.";
        state->status->statsApiResult.expectedPort = 49123;
        state->status->statsApiResult.actualPort = 7777;
        state->status->statsApiResult.packetSendRate = 30.0f;
        state->status->statsApiResult.rlRunning = true;
    }
    state->status->statsApiChecked.store(true);
    state->status->statsApiLastEventUnix = 1735689600;

    controller.Update(config);
    controller.Render();
    const auto rendered = SettingsRoot(controller)->GetInnerRML();
    EXPECT_NE(rendered.find("49123"), std::string::npos);
    EXPECT_NE(rendered.find("Restart Rocket League"), std::string::npos);
    EXPECT_NE(rendered.find("DefaultStatsAPI.ini"), std::string::npos);
    EXPECT_EQ(rendered.find("PrivatePlayer"), std::string::npos);
    EXPECT_EQ(rendered.find("Port does not match OmniStats."), std::string::npos);
    ASSERT_NE(SettingsRoot(controller)->QuerySelector("[data-action='statsapi-fix']"), nullptr);
    EXPECT_NE(rendered.find("2025-01-01 00:00 UTC"), std::string::npos);
    EXPECT_NE(rendered.find("Change installation"), std::string::npos);
    auto* expand = SettingsRoot(controller)->QuerySelector("[data-action='settings-group:statsapi']");
    ASSERT_NE(expand, nullptr);
    Click(controller, expand);
    EXPECT_NE(SettingsRoot(controller)->GetInnerRML().find("PrivatePlayer"), std::string::npos);

    {
        std::lock_guard lock(state->status->statsApiMutex);
        state->status->statsApiResult.repair = StatsApiConfig::RepairState::InProgress;
    }
    controller.Update(config);
    controller.Render();
    for (const auto* selector : {"[data-action='statsapi-check']", "[data-action='statsapi-browse']", "[data-action='statsapi-fix']", "[data-setting='statsapi_path']"}) {
        auto* control = SettingsRoot(controller)->QuerySelector(selector);
        ASSERT_NE(control, nullptr);
        EXPECT_TRUE(control->HasAttribute("disabled")) << selector;
    }
}

TEST_F(RmlUiControllerStateTest, StatsApiWizardOffersBothInstallationsWithoutExposingPathsOrRepairingOnSelection) {
    WarpDevice warp;
    if (!warp.Create(680, 540)) GTEST_SKIP() << "WARP not available.";
    TempDirectory dir;
    const auto epic = dir.path / "TAStatsAPI.ini";
    const std::string disabled = "[TAGame.MatchStatsExporter_TA]\nPacketSendRate=0\nPort=49123\n";
    ASSERT_TRUE(std::ofstream(epic, std::ios::binary) << disabled);
    Config::Update([](ConfigData& c) {
        c.onboarding_completed = false;
        c.rocket_league_stats_api_config_path.clear();
    },
                   false);
    auto state = std::make_shared<UiState>();
    auto& result = state->status->statsApiResult;
    state->status->statsApiChecked = true;
    result.installations = {{"Steam", "D:/PrivateLibrary/SteamApps/common/rocketleague/TAGame/Config/DefaultStatsAPI.ini"},
                            {"Epic Games", epic.string()}};
    RmlUiController controller(state, nullptr);
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 680, 540, 1.f));
    controller.Update(Config::Read(), false);
    controller.Render();
    auto* doc = OnboardingDocument(controller);
    auto* choices = doc->GetElementById("onboarding-installations");
    ASSERT_NE(choices, nullptr);
    const auto collapsed = choices->GetInnerRML();
    EXPECT_NE(collapsed.find("Steam"), std::string::npos);
    EXPECT_NE(collapsed.find("D:"), std::string::npos);
    EXPECT_NE(collapsed.find("Epic Games"), std::string::npos);
    EXPECT_EQ(collapsed.find("PrivateLibrary"), std::string::npos);
    auto* reveal = doc->QuerySelector("[data-action='onboarding-toggle-path']");
    ASSERT_NE(reveal, nullptr);
    Click(controller, reveal);
    EXPECT_NE(choices->GetInnerRML().find("PrivateLibrary"), std::string::npos);
    auto* useEpic = choices->QuerySelector("[data-index='1']");
    ASSERT_NE(useEpic, nullptr);
    Click(controller, useEpic);
    EXPECT_EQ(Config::Read().rocket_league_stats_api_config_path, epic.string());
    ASSERT_TRUE(WaitForTestCondition([&] {
        controller.Update(Config::Read(), false);
        return state->status->statsApiChecked.load() && result.path == epic.string();
    }));
    controller.Render();
    auto* fix = doc->QuerySelector("[data-action='onboarding-statsapi-fix']");
    ASSERT_NE(fix, nullptr);
    EXPECT_TRUE(fix->IsVisible(true));
    std::ifstream file(epic, std::ios::binary);
    EXPECT_EQ(std::string(std::istreambuf_iterator<char>(file), {}), disabled);
}

TEST_F(RmlUiControllerStateTest, StatsApiWizardCanChangeAValidInstallation) {
    WarpDevice warp;
    if (!warp.Create(680, 540)) GTEST_SKIP() << "WARP not available.";
    Config::Update([](ConfigData& c) { c.onboarding_completed = false; }, false);
    auto state = std::make_shared<UiState>();
    state->status->statsApiChecked = true;
    auto& result = state->status->statsApiResult;
    result.status = StatsApiConfig::Status::Valid;
    result.path = "E:/PrivateLibrary/TAGame/Config/TAStatsAPI.ini";
    result.launcher = "Epic Games";
    RmlUiController controller(state, nullptr);
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 680, 540, 1.f));
    controller.Update(Config::Read(), false);
    controller.Render();
    auto* doc = OnboardingDocument(controller);
    auto* browse = doc->QuerySelector("[data-action='onboarding-statsapi-browse']");
    ASSERT_NE(browse, nullptr);
    EXPECT_TRUE(browse->IsVisible(true));
    EXPECT_NE(browse->GetInnerRML().find("Change installation"), std::string::npos);
    auto* label = doc->GetElementById("onboarding-selected-installation");
    ASSERT_NE(label, nullptr);
    EXPECT_NE(label->GetInnerRML().find("Epic Games"), std::string::npos);
    EXPECT_NE(label->GetInnerRML().find("E:"), std::string::npos);
    EXPECT_NE(label->GetInnerRML().find("TAStatsAPI.ini"), std::string::npos);
    EXPECT_EQ(label->GetInnerRML().find("PrivateLibrary"), std::string::npos);
}

TEST_F(RmlUiControllerStateTest, StatsApiAutoRepairAsksWhenAnotherInstallationIsRunning) {
    WarpDevice warp;
    if (!warp.Create(1280, 800)) GTEST_SKIP() << "WARP not available.";
    Config::Update([](ConfigData& c) { c.stats_api_startup_behavior = "auto_fix"; }, false);
    auto state = std::make_shared<UiState>();
    state->status->statsApiChecked = true;
    auto& result = state->status->statsApiResult;
    result.status = StatsApiConfig::Status::WrongPort;
    result.path = "D:/PrivateLibrary/SteamApps/common/rocketleague/TAGame/Config/DefaultStatsAPI.ini";
    result.runningPath = "E:/Epic Games/rocketleague/TAGame/Config/DefaultStatsAPI.ini";
    result.rlRunning = true;
    result.expectedPort = 49123;
    RmlUiController controller(state, nullptr);
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1280, 800, 1.f));
    EXPECT_FALSE(StatsApiRepairRunning(controller));
    auto* prompt = PromptRoot(controller);
    ASSERT_NE(prompt->QuerySelector("[data-action='statsapi-prompt-troubleshoot']"), nullptr);
    const auto rendered = prompt->GetInnerRML();
    EXPECT_NE(rendered.find("different copy is running"), std::string::npos);
    EXPECT_NE(rendered.find("Steam"), std::string::npos);
    EXPECT_NE(rendered.find("D:"), std::string::npos);
    EXPECT_EQ(rendered.find("PrivateLibrary"), std::string::npos);
}

TEST_F(RmlUiControllerStateTest, ManualStatsApiPathAcceptsOnlyStatsApiIniFiles) {
    std::string normalized;
    std::string error;

    EXPECT_TRUE(ValidateStatsPath("  \t\r\n", normalized, error));
    EXPECT_TRUE(normalized.empty());
    EXPECT_TRUE(error.empty());

    EXPECT_FALSE(ValidateStatsPath("WrongName.ini", normalized, error));
    EXPECT_FALSE(error.empty());

    const auto missingDir = std::filesystem::temp_directory_path() / "definitely-missing-omnistats-path";
    for (const char* name : {"DefaultStatsAPI.ini", "TAStatsAPI.ini"}) {
        EXPECT_FALSE(ValidateStatsPath((missingDir / name).string(), normalized, error));
        EXPECT_EQ(error, "File does not exist.") << name;
    }
}

TEST_F(RmlUiControllerStateTest, LatestStatsApiCheckWinsWhileThePreviousDiscoveryIsPending) {
    TempDirectory dir;
    const auto ini = dir.path / "DefaultStatsAPI.ini";
    ASSERT_TRUE(std::ofstream(ini) << "[TAGame.MatchStatsExporter_TA]\nPacketSendRate=30\nPort=49123\n");
    auto config = Config::Read();
    config.rocket_league_stats_api_config_path = ini.string();
    config.port = 12345;
    auto state = std::make_shared<UiState>();
    RmlUiController controller(state, nullptr);
    controller.Update(config, true);
    RunStatsApiCheck(controller, false);
    EXPECT_FALSE(state->status->statsApiChecked.load());
    config.port = 49123;
    controller.Update(config, true);
    RunStatsApiCheck(controller, false);
    ASSERT_TRUE(WaitForTestCondition([&] {
        controller.Update(config, false);
        return state->status->statsApiChecked.load();
    }));
    EXPECT_EQ(state->status->statsApiResult.status, StatsApiConfig::Status::Valid);
    EXPECT_EQ(state->status->statsApiResult.expectedPort, 49123);
}

TEST_F(RmlUiControllerStateTest, InterruptedRepairRechecksTheSelectedInstallationAfterRecovery) {
    TempDirectory dir;
    const auto ini = dir.path / "TAStatsAPI.ini";
    ASSERT_TRUE(std::ofstream(ini) << "[TAGame.MatchStatsExporter_TA]\nPacketSendRate=30\nPort=49123\n");
    auto config = Config::Read();
    config.rocket_league_stats_api_config_path = ini.string();
    config.port = 49123;
    auto state = std::make_shared<UiState>();
    state->status->statsApiChecked = true;
    state->status->statsApiResult.repair = StatsApiConfig::RepairState::InProgress;
    state->status->statsApiResult.path = "stale-installation";
    RmlUiController controller(state, nullptr);
    controller.Update(config, true);
    controller.RecheckInterruptedSetup();
    EXPECT_FALSE(state->status->statsApiChecked.load());
    EXPECT_TRUE(state->status->statsApiResult.path.empty());
    ASSERT_TRUE(WaitForTestCondition([&] {
        controller.Update(config, false);
        return state->status->statsApiChecked.load();
    }));
    EXPECT_EQ(state->status->statsApiResult.path, ini.string());
    EXPECT_EQ(state->status->statsApiResult.status, StatsApiConfig::Status::Valid);
    EXPECT_EQ(state->status->statsApiResult.repair, StatsApiConfig::RepairState::Idle);
}

TEST_F(RmlUiControllerStateTest, StatsApiRepairRunsOffRenderThreadAndPublishesResult) {
    const std::filesystem::path dir = std::filesystem::temp_directory_path() / "OmniStatsRepairUiTest";
    std::filesystem::create_directories(dir);
    const std::filesystem::path ini = dir / "DefaultStatsAPI.ini";
    {
        std::ofstream file(ini, std::ios::binary);
        file << "[StatsAPI]\r\nPacketSendRate=0\r\nPort=12345\r\n";
    }
    Config::Update([&](ConfigData& c) {
        c.rocket_league_stats_api_config_path = ini.string();
        c.port = 49123;
    },
                   true);
    auto state = std::make_shared<UiState>();
    RmlUiController controller(state, nullptr);
    controller.Update(Config::Read(), true);

    RunStatsApiCheck(controller, true);
    {
        std::lock_guard lock(state->status->statsApiMutex);
        EXPECT_EQ(state->status->statsApiResult.repair, StatsApiConfig::RepairState::InProgress);
    }
    for (int i = 0; i < 200 && StatsApiRepairRunning(controller); ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    ASSERT_FALSE(StatsApiRepairRunning(controller));
    controller.Update(Config::Read(), false);
    {
        std::lock_guard lock(state->status->statsApiMutex);
        EXPECT_EQ(state->status->statsApiResult.status, StatsApiConfig::Status::Valid);
        EXPECT_EQ(state->status->statsApiResult.repair, StatsApiConfig::RepairState::Idle);
    }
    EXPECT_TRUE(state->status->statsApiChecked.load());
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

TEST_F(RmlUiControllerStateTest, StartupStatsApiPromptAsksBeforeRepairingAndReportsResult) {
    WarpDevice warp;
    if (!warp.Create(1280, 800)) GTEST_SKIP() << "WARP not available.";
    const std::filesystem::path dir = std::filesystem::temp_directory_path() / "OmniStatsStartupPromptTest";
    std::filesystem::create_directories(dir);
    const std::filesystem::path ini = dir / "DefaultStatsAPI.ini";
    {
        std::ofstream file(ini, std::ios::binary);
        file << "[StatsAPI]\r\nPacketSendRate=0\r\nPort=12345\r\n";
    }
    Config::Update([&](ConfigData& c) {
        c.rocket_league_stats_api_config_path = ini.string();
        c.port = 49123;
        c.stats_api_startup_behavior = "ask";
    },
                   true);
    auto state = std::make_shared<UiState>();
    {
        std::lock_guard lock(state->status->statsApiMutex);
        state->status->statsApiResult = StatsApiConfig::VerifyConfig(ini.string(), 49123);
    }
    state->status->statsApiChecked.store(true);

    RmlUiController controller(state, nullptr);
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1280, 800, 1.0f));
    controller.Update(Config::Read(), false);
    controller.Render();
    EXPECT_FALSE(state->ui.showMenu);
    EXPECT_TRUE(controller.WantsAttention());

    auto* path = PromptRoot(controller)->QuerySelector("[data-action='statsapi-prompt-path']");
    ASSERT_NE(path, nullptr);
    ASSERT_NE(PromptRoot(controller)->QuerySelector("[data-action='statsapi-prompt-troubleshoot']"), nullptr);
    EXPECT_EQ(PromptRoot(controller)->GetInnerRML().find("OmniStatsStartupPromptTest"), std::string::npos);
    Click(controller, path);
    EXPECT_NE(PromptRoot(controller)->GetInnerRML().find("OmniStatsStartupPromptTest"), std::string::npos);
    Click(controller, path);
    EXPECT_EQ(PromptRoot(controller)->GetInnerRML().find("OmniStatsStartupPromptTest"), std::string::npos);
    auto* remember = PromptRoot(controller)->QuerySelector("[data-setting='remember_stats_api_repair']");
    ASSERT_NE(remember, nullptr);
    EXPECT_FALSE(remember->HasAttribute("checked"));
    remember->Click();
    ASSERT_TRUE(remember->HasAttribute("checked"));
    EXPECT_EQ(PromptRoot(controller)->QuerySelector("[data-action='statsapi-prompt-never']"), nullptr);
    auto* fix = PromptRoot(controller)->QuerySelector("[data-action='statsapi-prompt-fix']");
    ASSERT_NE(fix, nullptr);
    {
        std::ifstream file(ini, std::ios::binary);
        const std::string before((std::istreambuf_iterator<char>(file)), {});
        EXPECT_NE(before.find("PacketSendRate=0"), std::string::npos);
    }
    Click(controller, fix);
    EXPECT_EQ(PromptRoot(controller)->QuerySelector("[data-action='statsapi-prompt-fix']"), nullptr);
    for (int i = 0; i < 200 && StatsApiRepairRunning(controller); ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    ASSERT_FALSE(StatsApiRepairRunning(controller));
    controller.Update(Config::Read(), false);
    controller.Render();

    EXPECT_EQ(Config::Read().stats_api_startup_behavior, "auto_fix");
    auto* done = PromptRoot(controller)->QuerySelector("[data-action='statsapi-prompt-close']");
    ASSERT_NE(done, nullptr);
    Click(controller, done);
    EXPECT_FALSE(PromptRoot(controller)->HasChildNodes());
    EXPECT_FALSE(controller.WantsAttention());
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

TEST_F(RmlUiControllerStateTest, StatsApiStartupModesAndSetupConsent) {
    WarpDevice warp;
    if (!warp.Create(1280, 800)) GTEST_SKIP() << "WARP not available.";
    const auto dir = std::filesystem::temp_directory_path() / ("OmniStatsModes-" + std::to_string(GetCurrentProcessId()));
    std::filesystem::create_directories(dir);
    const auto ini = dir / "DefaultStatsAPI.ini";
    using Status = StatsApiConfig::Status;
    for (const std::string scenario : {"never", "later", "unchecked", "wizard", "wizard-once", "failure", "automatic", "missing", "valid"}) {
        SCOPED_TRACE(scenario);
        const bool automatic = scenario == "automatic" || scenario == "missing" || scenario == "valid";
        const std::string mode = automatic ? "auto_fix" : scenario == "never" ? "never"
                                                                              : "ask";
        std::filesystem::remove(ini.string() + ".omnistats.bak");
        if (scenario == "missing")
            std::filesystem::remove(ini);
        else
            std::ofstream(ini) << "[TAGame.MatchStatsExporter_TA]\nPacketSendRate=" << (scenario == "valid" ? 30 : 0) << "\nPort=49123\n";
        Config::Update([&](ConfigData& c) {
            c.rocket_league_stats_api_config_path = ini.string();
            c.port = 49123;
            c.stats_api_startup_behavior = mode;
            c.onboarding_completed = !scenario.starts_with("wizard");
        });
        auto state = std::make_shared<UiState>();
        state->status->statsApiResult = StatsApiConfig::VerifyConfig(ini.string(), 49123);
        state->status->statsApiChecked = true;
        RmlUiController controller(state, nullptr);
        ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1280, 800, 1.0f));
        controller.Update(Config::Read(), false);
        controller.Render();
        if (mode == "ask") {
            const bool wizard = scenario.starts_with("wizard");
            Rml::Element* root = wizard ? OnboardingDocument(controller) : PromptRoot(controller);
            auto* toggle = root->QuerySelector("[data-setting='remember_stats_api_repair']");
            ASSERT_NE(toggle, nullptr);
            EXPECT_FALSE(toggle->HasAttribute("checked"));
            if (scenario != "wizard-once") toggle->Click();
            if (scenario == "unchecked") toggle->Click();
            if (scenario == "failure") std::filesystem::remove(ini);
            auto* button = root->QuerySelector(wizard ? "[data-action='onboarding-statsapi-fix']" : scenario == "later" ? "[data-action='statsapi-prompt-close']"
                                                                                                                        : "[data-action='statsapi-prompt-fix']");
            ASSERT_NE(button, nullptr);
            Click(controller, button);
        }
        for (int i = 0; i < 200 && StatsApiRepairRunning(controller); ++i)
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        ASSERT_FALSE(StatsApiRepairRunning(controller));
        controller.Update(Config::Read(), false);
        controller.Render();
        EXPECT_EQ(Config::Read().stats_api_startup_behavior, scenario == "wizard" ? "auto_fix" : mode);
        if (automatic || scenario == "never" || scenario == "later") EXPECT_FALSE(PromptRoot(controller)->HasChildNodes());
        if (scenario == "failure") {
            EXPECT_EQ(PromptRoot(controller)->QuerySelector("[data-action='statsapi-prompt-fix']"), nullptr);
            EXPECT_NE(PromptRoot(controller)->QuerySelector("[data-action='statsapi-prompt-troubleshoot']"), nullptr);
        }
        const bool repaired = scenario == "automatic" || scenario.starts_with("wizard") || scenario == "unchecked";
        EXPECT_EQ(std::filesystem::exists(ini.string() + ".omnistats.bak"), repaired);
        const auto expected = repaired || scenario == "valid" ? Status::Valid : scenario == "missing" || scenario == "failure" ? Status::NotFound
                                                                                                                               : Status::DisabledPacketSendRate;
        EXPECT_EQ(StatsApiConfig::VerifyConfig(ini.string(), 49123).status, expected);
        if (scenario == "missing") {
            std::ofstream(ini) << "[TAGame.MatchStatsExporter_TA]\nPacketSendRate=0\nPort=49123\n";
            controller.Shutdown();
            RmlUiController recreated(state, nullptr);
            ASSERT_TRUE(recreated.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1280, 800, 1.0f));
            EXPECT_FALSE(StatsApiRepairRunning(recreated));
            EXPECT_FALSE(std::filesystem::exists(ini.string() + ".omnistats.bak"));
        }
    }
    std::filesystem::remove_all(dir);
}
