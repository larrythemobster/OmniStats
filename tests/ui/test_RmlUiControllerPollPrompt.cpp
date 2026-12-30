#include "RmlUiControllerStateFixture.hpp"

#include "../LiveMatchStoreTestAccess.hpp"
#include "network/api/PollService.hpp"
#include "ui/rml/views/PollView.hpp"

#include <chrono>
#include <ctime>
#include <thread>

namespace {
    constexpr int64_t kNow = 1766232000;

    std::string EndsInFiveDays() {
        const std::time_t end = std::time(nullptr) + 5 * 86400 - 60;
        std::tm utc{};
        gmtime_s(&utc, &end);
        char text[32];
        std::strftime(text, sizeof text, "%Y-%m-%dT%H:%M:%SZ", &utc);
        return text;
    }

    nlohmann::json PollJson(const std::string& id, const std::string& kind, const std::string& results = "after_vote") {
        nlohmann::json poll{{"id", id},
                            {"question", "What should we build next for Pro?"},
                            {"description", "Pick the one you'd use most."},
                            {"kind", kind},
                            {"max_choices", 1},
                            {"options", {{{"id", "review"}, {"label", "Match review with timestamps"}}, {{"id", "weekly"}, {"label", "Weekly progress report"}}, {{"id", "heatmaps"}, {"label", "Position heatmaps"}}, {{"id", "obs"}, {"label", "OBS widgets"}}}},
                            {"allow_comment", false},
                            {"results", results},
                            {"ends_at", EndsInFiveDays()}};
        if (kind == "multi") {
            poll["question"] = "Which overlay stats do you watch during a match?";
            poll["description"] = "Choose up to 3.";
            poll["max_choices"] = 3;
            poll["allow_comment"] = true;
        } else if (kind == "scale") {
            poll["question"] = "How useful are Coach challenges?";
            poll["description"] = "Based on the challenges you've played.";
            poll["options"] = nlohmann::json::array();
            poll["scale"] = {{"min_label", "Not useful"}, {"max_label", "Very useful"}};
        }
        return poll;
    }

    struct PollServer {
        nlohmann::json pending = nlohmann::json{{"polls", nlohmann::json::array()}};
        long voteStatus = 200;
        std::string voteBody = R"({"results":null})";
        std::vector<std::string> seen;
        PollServer() {
            OmniNet::SetTransportForTesting([this](const OmniNet::Request& r) {
                OmniNet::Response res{.status = 200};
                if (r.op == OmniNet::Op::PollsPending) {
                    res.body = pending.dump();
                } else if (r.op == OmniNet::Op::PollSeen) {
                    seen.push_back(nlohmann::json::parse(r.payload).at("poll_id").get<std::string>());
                    res.status = 204;
                } else if (r.op == OmniNet::Op::PollVote) {
                    res.status = voteStatus;
                    res.body = voteBody;
                }
                return res;
            });
        }
        ~PollServer() {
            OmniNet::SetTransportForTesting({});
        }
    };

    struct PollHarness {
        WarpDevice& warp;
        std::shared_ptr<UiState> state = std::make_shared<UiState>();
        std::unique_ptr<RmlUiController> controller;

        explicit PollHarness(WarpDevice& w) : warp(w) {
            state->polls = std::make_shared<PollService>(nullptr);
            state->polls->SetClockForTesting([] { return kNow; });
            state->polls->TickForTesting(kNow);
            state->ui.showMenu = true;
            controller = std::make_unique<RmlUiController>(state, nullptr);
        }

        bool Init() {
            return controller->Initialize(nullptr, warp.device.Get(), warp.context.Get(), 1280, 900, 1.0f);
        }

        void Frame() {
            controller->Update(Config::Read(), false);
            controller->Render();
        }

        void Capture(const char* name) {
            // Rebuilt cards start their 0.3 s entrance animation on the next frame.
            Frame();
            std::this_thread::sleep_for(std::chrono::milliseconds(400));
            controller->Update(Config::Read(), false);
            CaptureKickoffView(warp, *controller, name);
        }
    };

    void ResetSeen() {
        Config::Update([](ConfigData& c) {
            c.seen_poll_ids.clear();
            c.poll_install_id = std::string(32, 'c');
        },
                       true);
    }
}

TEST(PollViewTest, RestrictsBreakdownsToEligibleVoters) {
    PollPrompt prompt;
    prompt.poll.allowComment = true;
    prompt.poll.endsAt = kNow + 3600;
    prompt.poll.results = Poll::Results::Hidden;
    const auto asking = PollView::Render(prompt, kNow);
    EXPECT_NE(asking.find("comment for staff only"), std::string::npos);
    EXPECT_NE(asking.find("Only staff"), std::string::npos);
    EXPECT_EQ(asking.find("Discord"), std::string::npos);

    prompt.stage = PollPrompt::Stage::Done;
    prompt.outcome.emplace();
    prompt.outcome->status = PollVoteOutcome::Status::Voted;
    auto& results = prompt.outcome->results.emplace();
    results.total = 10;
    results.enough = true;
    results.options.push_back({"review", 10, 100});
    EXPECT_EQ(PollView::Render(prompt, kNow).find("100%"), std::string::npos);
    prompt.poll.results = Poll::Results::AfterClose;
    const auto delayed = PollView::Render(prompt, kNow);
    EXPECT_EQ(delayed.find("100%"), std::string::npos);
    EXPECT_NE(delayed.find("10 responses"), std::string::npos);
    EXPECT_NE(delayed.find("may share"), std::string::npos);

    prompt.poll.results = Poll::Results::AfterVote;
    EXPECT_NE(PollView::Render(prompt, kNow).find("100%"), std::string::npos);
    results.total = 9;
    const auto belowThreshold = PollView::Render(prompt, kNow);
    EXPECT_EQ(belowThreshold.find("100%"), std::string::npos);
    EXPECT_NE(belowThreshold.find("won't refresh"), std::string::npos);
}

TEST_F(RmlUiControllerStateTest, PollPromptAnimatesOnlyWhenItOpensClosesOrShowsResults) {
    WarpDevice warp;
    if (!warp.Create(1280, 900)) GTEST_SKIP() << "WARP not available.";
    ResetSeen();
    PollServer server;
    server.pending["polls"] = nlohmann::json::array({PollJson("motion", "single")});
    server.voteBody = R"({"results":{"total":20,"enough":true,"options":[{"id":"review","votes":12,"percent":60},{"id":"weekly","votes":8,"percent":40}],"average":null,"ends_at":"2030-01-01T00:00:00Z"}})";
    PollHarness h(warp);
    ASSERT_TRUE(h.Init());
    auto* context = RmlContext(*h.controller);
    context->ActivateTheme("motion", true);
    context->ActivateTheme("full-motion", true);
    const auto find = [&](const char* selector) { return PromptRoot(*h.controller)->QuerySelector(selector); };
    h.Frame();
    ASSERT_NE(find(".poll-card"), nullptr);
    EXPECT_TRUE(find(".poll-card")->GetComputedValues().has_local_transform());
    ASSERT_TRUE(Settle(*h.controller));

    Click(*h.controller, find("[data-action='poll-choice'][data-value='weekly']"));
    h.Frame();
    EXPECT_FALSE(find(".poll-card")->GetComputedValues().has_local_transform()) << "choosing an answer must not replay the entrance";
    Click(*h.controller, find("[data-action='poll-vote']"));
    h.state->polls->TickForTesting(kNow);
    h.Frame();
    ASSERT_NE(find(".poll-bar-fill"), nullptr);
    EXPECT_TRUE(find(".poll-bar-fill")->GetComputedValues().has_local_transform());
    ASSERT_TRUE(Settle(*h.controller));

    Click(*h.controller, find("[data-action='poll-close']"));
    h.Frame();
    EXPECT_FALSE(PromptRoot(*h.controller)->HasChildNodes());
    auto* layer = Document(*h.controller)->GetElementById("departing-root");
    ASSERT_TRUE(layer->HasChildNodes());
    auto* hit = context->GetElementAtPoint({640.f, 450.f});
    EXPECT_FALSE(hit && (hit->IsClassSet("prompt-backdrop") || hit->Closest(".prompt-backdrop"))) << "a closing prompt must not take clicks";
    ASSERT_TRUE(Settle(*h.controller));
    EXPECT_FALSE(layer->HasChildNodes());
}

TEST_F(RmlUiControllerStateTest, PollPromptShowsOnceVotesAndShowsResults) {
    WarpDevice warp;
    if (!warp.Create(1280, 900)) GTEST_SKIP() << "WARP not available.";
    const auto find = [&](PollHarness& h, const std::string& selector) { return PromptRoot(*h.controller)->QuerySelector(selector); };
    ResetSeen();
    PollServer server;
    server.pending["polls"] = nlohmann::json::array({PollJson("next-pro", "single")});
    server.voteBody = R"({"results":{"total":412,"enough":true,"options":[{"id":"review","votes":157,"percent":38},{"id":"weekly","votes":111,"percent":27},{"id":"heatmaps","votes":99,"percent":24},{"id":"obs","votes":45,"percent":11}],"average":null,"ends_at":"2030-01-01T00:00:00Z"}})";
    {
        PollHarness h(warp);
        ASSERT_TRUE(h.Init());
        h.Frame();
        h.Frame();
        ASSERT_NE(find(h, "[data-poll-id='next-pro']"), nullptr);
        EXPECT_EQ(Config::Read().seen_poll_ids, "next-pro") << "a displayed poll counts as seen right away";
        EXPECT_TRUE(find(h, "[data-action='poll-vote']")->HasAttribute("disabled"));
        if (std::getenv("OMNISTATS_CAPTURE_DIR")) h.Capture("poll-open.png");

        Click(*h.controller, find(h, "[data-action='poll-choice'][data-value='weekly']"));
        EXPECT_FALSE(find(h, "[data-action='poll-vote']")->HasAttribute("disabled"));
        h.Capture("poll-single.png");

        Click(*h.controller, find(h, "[data-action='poll-vote']"));
        EXPECT_NE(find(h, "[data-action='poll-vote'][disabled]"), nullptr) << "voting disables the button while sending";
        h.state->polls->TickForTesting(kNow);
        h.Frame();
        ASSERT_NE(find(h, ".poll-result.mine"), nullptr);
        EXPECT_NE(find(h, ".poll-thanks"), nullptr);
        h.Capture("poll-results.png");
        EXPECT_EQ(server.seen, std::vector<std::string>{"next-pro"});

        Click(*h.controller, find(h, "[data-action='poll-close']"));
        EXPECT_EQ(find(h, ".poll-card"), nullptr);
    }

    PollHarness again(warp);
    ASSERT_TRUE(again.Init());
    again.Frame();
    again.Frame();
    EXPECT_EQ(find(again, ".poll-card"), nullptr) << "the server still lists it, but this install already saw it";
}

TEST_F(RmlUiControllerStateTest, PollPromptWaitsForTheDashboardOutsideMatches) {
    WarpDevice warp;
    if (!warp.Create(1280, 900)) GTEST_SKIP() << "WARP not available.";
    const auto find = [&](PollHarness& h, const std::string& selector) { return PromptRoot(*h.controller)->QuerySelector(selector); };
    ResetSeen();
    PollServer server;
    server.pending["polls"] = nlohmann::json::array({PollJson("later", "single")});
    PollHarness h(warp);
    ASSERT_TRUE(h.Init());
    h.state->ui.showMenu = false;
    h.Frame();
    EXPECT_EQ(find(h, ".poll-card"), nullptr);
    h.state->ui.showMenu = true;
    LiveMatchStoreTestAccess::Update(*h.state->liveMatch, [](MatchState& match) { match.inMatch = true; });
    h.Frame();
    EXPECT_EQ(find(h, ".poll-card"), nullptr);
    EXPECT_TRUE(Config::Read().seen_poll_ids.empty());
    LiveMatchStoreTestAccess::Update(*h.state->liveMatch, [](MatchState& match) { match.inMatch = false; });
    h.Frame();
    h.Frame();
    ASSERT_NE(find(h, ".poll-card"), nullptr);
    h.state->ui.showMenu = false;
    h.Frame();
    EXPECT_EQ(find(h, ".poll-card"), nullptr);
    EXPECT_FALSE(h.controller->WantsInteraction());
    h.state->ui.showMenu = true;
    h.Frame();
    ASSERT_NE(find(h, ".poll-card"), nullptr);
    LiveMatchStoreTestAccess::Update(*h.state->liveMatch, [](MatchState& match) { match.inMatch = true; });
    h.Frame();
    EXPECT_EQ(find(h, ".poll-card"), nullptr);
    LiveMatchStoreTestAccess::Update(*h.state->liveMatch, [](MatchState& match) { match.inMatch = false; });
    h.Frame();
    ASSERT_NE(find(h, ".poll-card"), nullptr);
    Click(*h.controller, find(h, "[data-action='poll-skip']"));
    EXPECT_EQ(find(h, ".poll-card"), nullptr);
    EXPECT_EQ(Config::Read().seen_poll_ids, "later");
}

TEST_F(RmlUiControllerStateTest, PollPromptCapturesEveryState) {
    WarpDevice warp;
    if (!warp.Create(1280, 900)) GTEST_SKIP() << "WARP not available.";

    const auto find = [&](PollHarness& h, const std::string& selector) { return PromptRoot(*h.controller)->QuerySelector(selector); };
    const auto show = [&](PollHarness& h) {
        EXPECT_TRUE(h.Init());
        h.Frame();
        h.Frame();
    };
    {
        ResetSeen();
        PollServer server;
        server.pending["polls"] = nlohmann::json::array({PollJson("multi", "multi")});
        PollHarness h(warp);
        show(h);
        Click(*h.controller, find(h, "[data-value='review']"));
        Click(*h.controller, find(h, "[data-value='heatmaps']"));
        ASSERT_NE(find(h, "textarea.poll-comment"), nullptr);
        h.Capture("poll-multi.png");
    }
    {
        ResetSeen();
        PollServer server;
        server.pending["polls"] = nlohmann::json::array({PollJson("scale", "scale", "after_close")});
        PollHarness h(warp);
        show(h);
        Click(*h.controller, find(h, "[data-action='poll-scale'][data-value='4']"));
        h.Capture("poll-scale.png");
        Click(*h.controller, find(h, "[data-action='poll-vote']"));
        h.state->polls->TickForTesting(kNow);
        h.Frame();
        ASSERT_NE(find(h, ".poll-note"), nullptr);
        EXPECT_EQ(find(h, ".poll-result"), nullptr);
        h.Capture("poll-results-withheld.png");
    }
    {
        ResetSeen();
        PollServer server;
        server.pending["polls"] = nlohmann::json::array({PollJson("small", "single")});
        server.voteBody = R"({"results":{"total":4,"enough":false,"options":[{"id":"review","votes":0,"percent":0}],"average":null,"ends_at":"2030-01-01T00:00:00Z"}})";
        PollHarness h(warp);
        show(h);
        Click(*h.controller, find(h, "[data-value='obs']"));
        Click(*h.controller, find(h, "[data-action='poll-vote']"));
        h.state->polls->TickForTesting(kNow);
        h.Frame();
        EXPECT_EQ(find(h, ".poll-result"), nullptr);
        h.Capture("poll-results-few-votes.png");
    }
    {
        ResetSeen();
        PollServer server;
        server.pending["polls"] = nlohmann::json::array({PollJson("offline", "single")});
        PollHarness h(warp);
        show(h);
        server.voteStatus = 503;
        Click(*h.controller, find(h, "[data-value='obs']"));
        Click(*h.controller, find(h, "[data-action='poll-vote']"));
        h.state->polls->TickForTesting(kNow);
        h.Frame();
        ASSERT_NE(find(h, ".poll-error"), nullptr);
        EXPECT_FALSE(find(h, "[data-action='poll-vote']")->HasAttribute("disabled")) << "a failed vote can be retried";
        h.Capture("poll-failed.png");
    }
}
