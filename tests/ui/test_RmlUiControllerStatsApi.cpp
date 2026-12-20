#include "RmlUiControllerStateFixture.hpp"

TEST_F(RmlUiControllerStateTest, StatsApiBackgroundStateParticipatesInUiInvalidation) {
    WarpDevice warp;
    if (!warp.Create(1200, 900)) GTEST_SKIP() << "WARP not available.";
    auto state = std::make_shared<UiState>();
    RmlUiController controller(state, nullptr);
    const ConfigData config = Config::Read();

    state->ui.showMenu = true;
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1200, 900, 1.0f));
    controller.Update(config);
    controller.Render();
    auto* troubleshooting = SettingsRoot(controller)->QuerySelector("[data-action='settings-page'][data-page='10']");
    ASSERT_NE(troubleshooting, nullptr);
    troubleshooting->DispatchEvent("click", {});
    controller.Render();
    ASSERT_EQ(SettingsRoot(controller)->GetInnerRML().find("Port does not match OmniStats."), std::string::npos);

    {
        std::lock_guard lock(state->status->statsApiMutex);
        state->status->statsApiResult.status = StatsApiConfig::Status::WrongPort;
        state->status->statsApiResult.path = "C:/Games/Rocket League/TAGame/Config/DefaultStatsAPI.ini";
        state->status->statsApiResult.message = "Port does not match OmniStats.";
        state->status->statsApiResult.expectedPort = 49123;
        state->status->statsApiResult.actualPort = 7777;
        state->status->statsApiResult.packetSendRate = 30.0f;
        state->status->statsApiResult.rlRunning = true;
    }
    state->status->statsApiChecked.store(true);

    controller.Update(config);
    controller.Render();
    EXPECT_NE(SettingsRoot(controller)->GetInnerRML().find("Port does not match OmniStats."), std::string::npos);
    EXPECT_NE(SettingsRoot(controller)->GetInnerRML().find("DefaultStatsAPI.ini"), std::string::npos);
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
        EXPECT_EQ(state->status->statsApiResult.message.rfind("Repairing the Stats API config", 0), 0u);
    }
    for (int i = 0; i < 200 && StatsApiRepairRunning(controller); ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    ASSERT_FALSE(StatsApiRepairRunning(controller));
    controller.Update(Config::Read(), false);
    {
        std::lock_guard lock(state->status->statsApiMutex);
        EXPECT_EQ(state->status->statsApiResult.status, StatsApiConfig::Status::Valid);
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

    auto* remember = PromptRoot(controller)->QuerySelector("[data-setting='remember_stats_api_repair']");
    ASSERT_NE(remember, nullptr);
    EXPECT_TRUE(remember->HasAttribute("checked"));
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
    for (const std::string scenario : {"never", "later", "unchecked", "wizard", "failure", "automatic", "missing", "valid"}) {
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
            c.onboarding_completed = scenario != "wizard";
        });
        auto state = std::make_shared<UiState>();
        state->status->statsApiResult = StatsApiConfig::VerifyConfig(ini.string(), 49123);
        state->status->statsApiChecked = true;
        RmlUiController controller(state, nullptr);
        ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1280, 800, 1.0f));
        controller.Update(Config::Read(), false);
        controller.Render();
        if (mode == "ask") {
            const bool wizard = scenario == "wizard";
            Rml::Element* root = wizard ? OnboardingDocument(controller) : PromptRoot(controller);
            auto* toggle = root->QuerySelector("[data-setting='remember_stats_api_repair']");
            ASSERT_NE(toggle, nullptr);
            EXPECT_TRUE(toggle->HasAttribute("checked"));
            if (scenario == "unchecked") {
                toggle->RemoveAttribute("checked");
                toggle->DispatchEvent("change", {});
            }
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
        const bool repaired = scenario == "automatic" || scenario == "wizard" || scenario == "unchecked";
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
