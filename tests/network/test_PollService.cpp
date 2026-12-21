#include <gtest/gtest.h>

#include "core/config/Config.hpp"
#include "network/api/PollService.hpp"
#include "network/omninet/OmniNet.hpp"
#include "ui/rml/views/PollView.hpp"

#include <nlohmann/json.hpp>

#include <vector>

namespace {
    constexpr int64_t kNow = 1766232000;

    struct RestoreConfig {
        ConfigData original = Config::Read();
        RestoreConfig() {
            Config::Update([](ConfigData& c) {
                c.poll_install_id = std::string(32, 'b');
                c.seen_poll_ids.clear();
            },
                           false);
        }
        ~RestoreConfig() {
            Config::Update([&](ConfigData& c) { c = original; }, false);
        }
    };

    nlohmann::json SinglePoll(const std::string& id) {
        return {{"id", id},
                {"question", "Pick one"},
                {"description", ""},
                {"kind", "single"},
                {"max_choices", 1},
                {"options", {{{"id", "a"}, {"label", "A"}}, {{"id", "b"}, {"label", "B"}}}},
                {"allow_comment", false},
                {"results", "after_vote"},
                {"ends_at", "2030-01-01T00:00:00Z"}};
    }

    struct FakeServer {
        std::vector<OmniNet::Request> requests;
        nlohmann::json pending = nlohmann::json{{"polls", nlohmann::json::array()}};
        long voteStatus = 200;
        int voteTransportError = 0;
        std::string voteBody = R"({"results":{"total":12,"enough":true,"options":[{"id":"a","votes":9,"percent":75},{"id":"b","votes":3,"percent":25}],"average":null,"ends_at":"2030-01-01T00:00:00Z"}})";
        FakeServer() {
            OmniNet::SetTransportForTesting([this](const OmniNet::Request& r) {
                requests.push_back(r);
                OmniNet::Response res;
                if (r.op == OmniNet::Op::PollsPending) {
                    res.status = 200;
                    res.body = pending.dump();
                } else if (r.op == OmniNet::Op::PollSeen) {
                    res.status = 204;
                } else {
                    res.status = voteStatus;
                    res.transportError = voteTransportError;
                    res.body = voteBody;
                }
                return res;
            });
        }
        ~FakeServer() {
            OmniNet::SetTransportForTesting({});
        }
        size_t Count(OmniNet::Op op) const {
            return std::count_if(requests.begin(), requests.end(), [op](const auto& r) { return r.op == op; });
        }
    };
}

TEST(PollService, ParsesEachKindAndRejectsMalformedPolls) {
    const auto single = PollService::ParsePoll(SinglePoll("next-feature"));
    ASSERT_TRUE(single);
    EXPECT_EQ(single->kind, Poll::Kind::Single);
    EXPECT_EQ(single->options.size(), 2u);
    EXPECT_EQ(single->endsAt, 1893456000);

    auto multi = SinglePoll("multi");
    multi["kind"] = "multi";
    multi["max_choices"] = 2;
    ASSERT_TRUE(PollService::ParsePoll(multi));
    multi["max_choices"] = 3;
    EXPECT_FALSE(PollService::ParsePoll(multi)) << "max_choices above the option count";

    nlohmann::json scale = SinglePoll("scale");
    scale["kind"] = "scale";
    scale["options"] = nlohmann::json::array();
    scale["scale"] = {{"min_label", "Bad"}, {"max_label", "Great"}};
    const auto parsedScale = PollService::ParsePoll(scale);
    ASSERT_TRUE(parsedScale);
    EXPECT_EQ(parsedScale->scaleMaxLabel, "Great");
    scale.erase("scale");
    EXPECT_FALSE(PollService::ParsePoll(scale));

    auto unknown = SinglePoll("x");
    unknown["kind"] = "ranked";
    EXPECT_FALSE(PollService::ParsePoll(unknown));
    auto oneOption = SinglePoll("x");
    oneOption["options"] = {{{"id", "a"}, {"label", "A"}}};
    EXPECT_FALSE(PollService::ParsePoll(oneOption));
    auto duplicate = SinglePoll("x");
    duplicate["options"][1]["id"] = "a";
    EXPECT_FALSE(PollService::ParsePoll(duplicate));
    auto badId = SinglePoll("Bad Id");
    EXPECT_FALSE(PollService::ParsePoll(badId));
    auto noEnd = SinglePoll("x");
    noEnd.erase("ends_at");
    EXPECT_FALSE(PollService::ParsePoll(noEnd));

    const auto pending = PollService::ParsePending(nlohmann::json{{"polls", {SinglePoll("ok"), unknown}}}.dump());
    ASSERT_EQ(pending.size(), 1u);
    EXPECT_EQ(pending[0].id, "ok");
    EXPECT_TRUE(PollService::ParsePending("not json").empty());

    EXPECT_EQ(PollService::SplitSeen("a,,b-2,Bad,c"), (std::vector<std::string>{"a", "b-2", "c"}));
}

TEST(PollService, ShowsEachPollOnceEvenWhenTheServerStillReturnsIt) {
    RestoreConfig restore;
    FakeServer server;
    server.pending["polls"] = nlohmann::json::array({SinglePoll("first"), SinglePoll("second")});
    PollService polls(nullptr);
    polls.SetClockForTesting([] { return kNow; });
    polls.TickForTesting(kNow);
    ASSERT_EQ(server.Count(OmniNet::Op::PollsPending), 1u);
    EXPECT_EQ(server.requests[0].query.at("install"), std::string(32, 'b'));

    ASSERT_TRUE(polls.Next());
    EXPECT_EQ(polls.Next()->id, "first");
    polls.MarkSeen("first");
    EXPECT_EQ(Config::Read().seen_poll_ids, "first");
    ASSERT_TRUE(polls.Next());
    EXPECT_EQ(polls.Next()->id, "second");

    polls.Refresh();
    polls.TickForTesting(kNow + 1);
    EXPECT_EQ(server.Count(OmniNet::Op::PollSeen), 1u);
    const auto seen = std::find_if(server.requests.begin(), server.requests.end(), [](const auto& r) { return r.op == OmniNet::Op::PollSeen; });
    EXPECT_EQ(nlohmann::json::parse(seen->payload)["poll_id"], "first");
    EXPECT_EQ(polls.Next()->id, "second");

    PollService restarted(nullptr);
    restarted.SetClockForTesting([] { return kNow; });
    restarted.TickForTesting(kNow);
    ASSERT_TRUE(restarted.Next());
    EXPECT_EQ(restarted.Next()->id, "second") << "seen ids persist across restarts";

    auto expired = SinglePoll("expired");
    expired["ends_at"] = "2000-01-01T00:00:00Z";
    server.pending["polls"] = nlohmann::json::array({expired});
    restarted.Refresh();
    restarted.TickForTesting(kNow + 2);
    EXPECT_FALSE(restarted.Next());
}

TEST(PollService, ScaleVoteSurvivesRefreshAfterBeingMarkedSeen) {
    RestoreConfig restore;
    FakeServer server;
    auto scale = SinglePoll("rating");
    scale["kind"] = "scale";
    scale["options"] = nlohmann::json::array();
    scale["scale"] = {{"min_label", "Bad"}, {"max_label", "Great"}};
    server.pending["polls"] = nlohmann::json::array({scale});
    PollService polls(nullptr);
    polls.SetClockForTesting([] { return kNow; });
    polls.TickForTesting(kNow);
    const auto displayed = polls.Next();
    ASSERT_TRUE(displayed);
    polls.MarkSeen(displayed->id);
    server.pending["polls"].clear();
    polls.Refresh();
    polls.TickForTesting(kNow + 1);
    polls.Vote(displayed->id, {.scale = 4, .comment = "Helpful"});
    polls.TickForTesting(kNow + 2);
    ASSERT_EQ(server.requests.back().op, OmniNet::Op::PollVote);
    const auto body = nlohmann::json::parse(server.requests.back().payload);
    EXPECT_EQ(body.at("scale"), 4);
    EXPECT_EQ(body.at("poll_id"), "rating");
    EXPECT_FALSE(body.contains("choices"));
}

TEST(PollService, VoteOutcomesCoverResultsConflictsClosedPollsAndNetworkErrors) {
    RestoreConfig restore;
    FakeServer server;
    server.pending["polls"] = nlohmann::json::array({SinglePoll("p")});
    PollService polls(nullptr);
    polls.SetClockForTesting([] { return kNow; });
    polls.TickForTesting(kNow);

    const auto vote = [&](long status, int transportError) {
        server.voteStatus = status;
        server.voteTransportError = transportError;
        polls.Vote("p", PollAnswer{.choices = {"a"}, .comment = "nice"});
        polls.TickForTesting(kNow);
        return polls.TakeVoteOutcome();
    };

    auto failed = vote(0, 7);
    ASSERT_TRUE(failed);
    EXPECT_EQ(failed->status, PollVoteOutcome::Status::Failed);
    EXPECT_TRUE(polls.Next()) << "a failed vote keeps the poll answerable";

    const auto body = nlohmann::json::parse(server.requests.back().payload);
    EXPECT_EQ(body["choices"], nlohmann::json::array({"a"}));
    EXPECT_EQ(body["comment"], "nice");
    EXPECT_FALSE(body.contains("scale"));

    auto voted = vote(200, 0);
    ASSERT_TRUE(voted && voted->results);
    EXPECT_EQ(voted->status, PollVoteOutcome::Status::Voted);
    EXPECT_EQ(voted->results->total, 12);
    EXPECT_DOUBLE_EQ(voted->results->options[0].percent, 75);
    EXPECT_FALSE(polls.Next());

    EXPECT_EQ(vote(409, 0)->status, PollVoteOutcome::Status::AlreadyVoted);
    EXPECT_EQ(vote(404, 0)->status, PollVoteOutcome::Status::Closed);
    EXPECT_FALSE(polls.TakeVoteOutcome());
}

TEST(PollView, ChoicesRespectKindAndLimits) {
    auto multiJson = SinglePoll("m");
    multiJson["kind"] = "multi";
    multiJson["max_choices"] = 1;
    multiJson["options"].push_back({{"id", "c"}, {"label", "C"}});
    multiJson["max_choices"] = 2;
    const auto multi = *PollService::ParsePoll(multiJson);
    PollAnswer answer;
    EXPECT_FALSE(PollView::AnswerReady(multi, answer));
    PollView::Choose(multi, answer, "a");
    PollView::Choose(multi, answer, "b");
    PollView::Choose(multi, answer, "c");
    EXPECT_EQ(answer.choices, (std::vector<std::string>{"a", "b"})) << "a third pick is ignored at max_choices";
    PollView::Choose(multi, answer, "a");
    EXPECT_EQ(answer.choices, (std::vector<std::string>{"b"}));
    PollView::Choose(multi, answer, "zzz");
    EXPECT_EQ(answer.choices.size(), 1u);
    EXPECT_TRUE(PollView::AnswerReady(multi, answer));

    const auto single = *PollService::ParsePoll(SinglePoll("s"));
    PollAnswer pick;
    PollView::Choose(single, pick, "a");
    PollView::Choose(single, pick, "b");
    EXPECT_EQ(pick.choices, (std::vector<std::string>{"b"}));

    EXPECT_EQ(PollView::ClosesIn(kNow + 5 * 86400 - 60, kNow), "Closes in 5 days");
    EXPECT_EQ(PollView::ClosesIn(kNow + 2 * 3600, kNow), "Closes in 2 hours");
    EXPECT_EQ(PollView::ClosesIn(kNow + 600, kNow), "Closes soon");
}
