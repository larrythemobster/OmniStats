#include "RmlUiControllerStateFixture.hpp"
#include "../LiveMatchStoreTestAccess.hpp"

#include "network/api/RemoteConfig.hpp"
#include "network/telemetry/SummaryService.hpp"

#include <chrono>
#include <thread>

namespace {
    std::shared_ptr<SummaryService> Summaries(bool serverAccepts) {
        auto remote = std::make_shared<RemoteConfig>(false);
        RemoteConfigData data;
        data.pro.summaries_enabled = serverAccepts;
        remote->SetSnapshotForTests(data);
        const auto store = std::filesystem::temp_directory_path() / "omnistats-share-prompt-summaries.json";
        std::filesystem::remove(store);
        return std::make_shared<SummaryService>(store, nullptr, nullptr, remote);
    }

    void ResetPrompt() {
        Config::Update([](ConfigData& c) {
            c.optin_prompt_shown = false;
            c.optin_summaries = false;
        },
                       true);
    }
}

TEST_F(RmlUiControllerStateTest, SharePromptAsksOnceAndRecordsTheAnswer) {
    WarpDevice warp;
    if (!warp.Create(1280, 900)) GTEST_SKIP() << "WARP not available.";
    for (const bool share : {true, false}) {
        ResetPrompt();
        std::vector<std::string> events;
        OmniNet::SetTransportForTesting([&events](const OmniNet::Request& request) {
            EXPECT_EQ(request.op, OmniNet::Op::SummaryPrompt);
            events.push_back(nlohmann::json::parse(request.payload).at("event").get<std::string>());
            return OmniNet::Response{.status = 200};
        });
        auto state = std::make_shared<UiState>();
        state->summaries = Summaries(true);
        state->summaries->SetClockForTesting([] { return 1000; });
        auto db = std::make_shared<DatabaseManager>();
        ASSERT_TRUE(db->Initialize(":memory:"));
        {
            RmlUiController controller(state, db);
            ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1280, 900, 1.0f));
            controller.Update(Config::Read(), false);
            state->summaries->TickForTesting(1000);
            EXPECT_TRUE(events.empty());
            controller.Render();
            controller.Render();
            state->summaries->TickForTesting(1001);
            EXPECT_EQ(events, std::vector<std::string>{"displayed"});
            auto* answer = PromptRoot(controller)->QuerySelector(share ? "[data-action='share-prompt-accept']" : "[data-action='share-prompt-decline']");
            ASSERT_NE(answer, nullptr);
            EXPECT_TRUE(controller.WantsAttention());
            if (share) {
                // Let the card's 0.3 s entrance animation finish.
                std::this_thread::sleep_for(std::chrono::milliseconds(400));
                controller.Update(Config::Read(), false);
                CaptureKickoffView(warp, controller, "share-summaries-prompt.png");
            }

            Click(controller, answer);
            EXPECT_EQ(PromptRoot(controller)->QuerySelector(".prompt-card"), nullptr);
            const auto config = Config::Read();
            EXPECT_TRUE(config.optin_prompt_shown);
            EXPECT_EQ(config.optin_summaries, share);
        }

        RmlUiController again(state, db);
        ASSERT_TRUE(again.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1280, 900, 1.0f));
        again.Update(Config::Read(), false);
        again.Render();
        EXPECT_EQ(PromptRoot(again)->QuerySelector(".prompt-card"), nullptr);
        state->summaries->TickForTesting(1002);
        EXPECT_EQ(events, (std::vector<std::string>{"displayed", share ? "accepted" : "declined"}));
        OmniNet::SetTransportForTesting({});
    }
}

TEST_F(RmlUiControllerStateTest, SharePromptDefersUntilPlayEndsAndYieldsToTheNextMatch) {
    WarpDevice warp;
    if (!warp.Create(1280, 900)) GTEST_SKIP() << "WARP not available.";
    ResetPrompt();
    auto state = std::make_shared<UiState>();
    state->summaries = Summaries(true);
    const auto playing = [&](bool inMatch) {
        LiveMatchStoreTestAccess::Update(*state->liveMatch, [=](MatchState& match) { match.inMatch = inMatch; });
    };
    playing(true);
    RmlUiController controller(state, nullptr);
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1280, 900, 1.0f));
    const auto check = [&](bool visible) {
        controller.Update(Config::Read(), false);
        EXPECT_EQ(PromptRoot(controller)->QuerySelector("[data-action='share-prompt-accept']") != nullptr, visible);
        EXPECT_EQ(controller.WantsAttention(), visible);
        EXPECT_EQ(controller.WantsInteraction(), visible);
        EXPECT_FALSE(Config::Read().optin_prompt_shown);
    };
    check(false);
    playing(false);
    EXPECT_TRUE(controller.WantsAttention());
    check(true);
    playing(true);
    EXPECT_FALSE(controller.WantsInteraction());
    check(false);
    playing(false);
    check(true);
}

TEST_F(RmlUiControllerStateTest, SharePromptWaitsForTheServerAndForOnboarding) {
    WarpDevice warp;
    if (!warp.Create(1280, 900)) GTEST_SKIP() << "WARP not available.";
    ResetPrompt();
    auto db = std::make_shared<DatabaseManager>();
    ASSERT_TRUE(db->Initialize(":memory:"));
    {
        auto state = std::make_shared<UiState>();
        state->summaries = Summaries(false);
        RmlUiController controller(state, db);
        ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1280, 900, 1.0f));
        controller.Update(Config::Read(), false);
        controller.Render();
        EXPECT_EQ(PromptRoot(controller)->QuerySelector("[data-action='share-prompt-accept']"), nullptr);
    }
    Config::Update([](ConfigData& c) { c.onboarding_completed = false; }, true);
    auto state = std::make_shared<UiState>();
    state->summaries = Summaries(true);
    RmlUiController controller(state, db);
    ASSERT_TRUE(controller.Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1280, 900, 1.0f));
    controller.Update(Config::Read(), false);
    ASSERT_TRUE(controller.IsOnboardingVisible());
    Config::Update([](ConfigData& c) { c.onboarding_completed = true; }, true);
    controller.Update(Config::Read(), true);
    controller.Render();
    EXPECT_EQ(PromptRoot(controller)->QuerySelector("[data-action='share-prompt-accept']"), nullptr);
    EXPECT_FALSE(Config::Read().optin_prompt_shown);
}
