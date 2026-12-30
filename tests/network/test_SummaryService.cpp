#include <gtest/gtest.h>

#include "../database/TempDirectory.hpp"
#include "core/config/Config.hpp"
#include "core/pro/EntitlementService.hpp"
#include "core/state/MatchSaveSnapshot.hpp"
#include "database/DatabaseManager.hpp"
#include "network/api/AccountClient.hpp"
#include "network/omninet/OmniNet.hpp"
#include "network/telemetry/MatchSummary.hpp"
#include "network/telemetry/SummaryService.hpp"

#include <algorithm>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <vector>

namespace {
    constexpr int64_t kNow = 1765500000;

    struct RestoreConfig {
        ConfigData original = Config::Read();
        ~RestoreConfig() {
            Config::Update([&](ConfigData& c) { c = original; }, false);
        }
    };

    void OptIn(bool on) {
        Config::Update([&](ConfigData& c) {
            c.privacy_policy_accepted_version = Config::CurrentPrivacyPolicyVersion;
            c.terms_accepted_version = Config::CurrentTermsVersion;
            c.optin_summaries = on;
            c.optin_install_id = on ? std::string(32, 'a') : "";
        },
                       false);
    }

    MatchSaveSnapshot Match(const std::string& guid, int playlist = 11, bool analytics = true) {
        MatchSaveSnapshot m;
        m.matchGuid = guid;
        m.playlistId = playlist;
        m.myPrimaryId = "Epic|me|0";
        m.myTeam = 0;
        m.winnerTeam = 0;
        m.validResult = true;
        m.durationSeconds = 300.4f;
        m.overtimeSeconds = 20.0f;
        PlayerData me{.primaryId = m.myPrimaryId, .name = "Me", .team = 0};
        me.playlistTiers["2v2"] = "Champion II Div III";
        me.goals = 2;
        me.saves = 1;
        me.shots = 4;
        me.assists = 1;
        m.roster[m.myPrimaryId] = me;
        m.roster["Epic|mate|0"] = PlayerData{.primaryId = "Epic|mate|0", .name = "Mate", .team = 0};
        if (!analytics) return m;
        MatchAnalytics a;
        a.possessionSeconds = {180, 120};
        a.kickoffs = {{.firstTouchTeam = 0, .possessionTeam = 0, .goalTeam = 0}, {.firstTouchTeam = 1, .possessionTeam = 1, .goalTeam = 1}, {.firstTouchTeam = 0, .possessionTeam = 1}, {.firstTouchTeam = -1}};
        PlayerAnalytics p;
        p.primaryId = m.myPrimaryId;
        p.name = "Me";
        p.team = 0;
        p.hits = 30;
        p.aerialHits = 5;
        p.hardHits = 7;
        p.firstTouches = 2;
        p.hitsByThird = {10, 12, 8};
        p.demosInflicted = 1;
        p.demosTaken = 2;
        CarTelemetry car;
        car.sampledSeconds = 300;
        car.zeroBoostSeconds = 30;
        car.supersonicSeconds = 45;
        car.slowSeconds = 90;
        car.boostBandSeconds = {90, 90, 60, 60};
        car.padsFromPickupEvents = true;
        car.bigPads = 8;
        car.smallPads = 25;
        car.stolenBigPads = 3;
        car.powerslideCount = 14;
        p.car = car;
        a.players.push_back(p);
        m.analytics = a;
        return m;
    }

    MatchSaveSnapshot EstimatedMatch(const std::string& guid) {
        auto match = Match(guid);
        match.arenaName = "DFH Stadium";
        match.analytics->players.front().car->padsFromPickupEvents = false;
        return match;
    }

    struct FakeServer {
        std::vector<OmniNet::Request> requests;
        long summaryStatus = 200;
        std::string summaryBody;
        std::function<void(const OmniNet::Request&)> onSend;
        long benchmarkStatus = 200;
        std::string benchmarkBody = R"({"playlist":11,"rank_group":"champion","matches":900,"installs":80,"published":true,
            "metrics":{"zero_boost_share":{"p5":0.05,"p10":0.06,"p25":0.08,"p50":0.1,"p75":0.13,"p90":0.16,"p95":0.2}}})";
        FakeServer() {
            OmniNet::SetTransportForTesting([this](const OmniNet::Request& r) {
                requests.push_back(r);
                if (onSend) onSend(r);
                OmniNet::Response res;
                if (r.op == OmniNet::Op::Benchmarks) {
                    res.status = benchmarkStatus;
                    res.body = benchmarkBody;
                } else {
                    res.status = summaryStatus;
                    if (!summaryBody.empty()) {
                        res.body = summaryBody;
                    } else if (r.op == OmniNet::Op::Summaries) {
                        const auto count = nlohmann::json::parse(r.payload).at("matches").size();
                        res.body = nlohmann::json{{"accepted", count}, {"duplicates", 0}}.dump();
                    }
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

    std::filesystem::path TempStore(const char* name) {
        const auto dir = std::filesystem::temp_directory_path() / "omnistats-summary-tests";
        std::filesystem::create_directories(dir);
        const auto path = dir / name;
        std::filesystem::remove(path);
        return path;
    }

    TEST(MatchSummaryTest, MapsTheContractFieldsWithoutIdentities) {
        const auto s = MatchSummary::Build(Match("guid-1"));
        ASSERT_TRUE(s);
        EXPECT_EQ((*s)["mid"], MatchSummary::MatchId("guid-1"));
        EXPECT_EQ((*s)["mid"].get<std::string>().size(), 32u);
        EXPECT_EQ((*s)["playlist"], 11);
        EXPECT_EQ((*s)["rank_group"], "champion");
        EXPECT_EQ((*s)["result"], "W");
        EXPECT_EQ((*s)["duration_s"], 300);
        EXPECT_EQ((*s)["goals"], 2);
        EXPECT_EQ((*s)["kickoffs"], 3);
        EXPECT_EQ((*s)["kickoff_first_touch_won"], 2);
        EXPECT_EQ((*s)["kickoff_possession_won"], 1);
        EXPECT_EQ((*s)["kickoff_goals_for"], 1);
        EXPECT_EQ((*s)["kickoff_goals_against"], 1);
        EXPECT_DOUBLE_EQ((*s)["possession_share"].get<double>(), 0.6);
        EXPECT_EQ((*s)["hits_by_third"], nlohmann::json::array({10, 12, 8}));
        EXPECT_DOUBLE_EQ((*s)["zero_boost_share"].get<double>(), 0.1);
        EXPECT_EQ((*s)["boost_bands"].size(), 4u);
        EXPECT_EQ((*s)["stolen_big"], 3);
        const auto text = s->dump();
        EXPECT_EQ(text.find("Epic|"), std::string::npos);
        EXPECT_EQ(text.find("Mate"), std::string::npos);
        EXPECT_EQ(text.find("guid-1"), std::string::npos);
    }

    TEST(MatchSummaryTest, UnknownKickoffOutcomesAreNotLosses) {
        auto m = Match("incomplete");
        m.analytics->kickoffs = {{.firstTouchTeam = 0}, {.firstTouchTeam = 0, .possessionTeam = 1}};
        const auto s = MatchSummary::Build(m);
        ASSERT_TRUE(s);
        EXPECT_EQ((*s)["kickoff_first_touch_won"], 2);
        EXPECT_FALSE(s->contains("kickoff_possession_won"));
        const auto measured = MatchSummary::Build(Match("complete"));
        ASSERT_TRUE(measured);
        std::map<std::string, int> samples;
        const auto rates = SummaryService::Averages({*s, *measured}, &samples);
        EXPECT_DOUBLE_EQ(rates.at("kickoff_first_touch_won_rate"), (1.0 + 2.0 / 3) / 2);
        EXPECT_EQ(samples.at("kickoff_first_touch_won_rate"), 5);
        EXPECT_EQ(samples.at("kickoff_first_touch_won"), 2);
        EXPECT_DOUBLE_EQ(rates.at("kickoff_possession_won_rate"), 1.0 / 3);
        EXPECT_EQ(samples.at("kickoff_possession_won_rate"), 3);
        EXPECT_FALSE(SummaryService::Averages({*s}).contains("kickoff_possession_won_rate"));
    }

    TEST(MatchSummaryTest, TeamKickoffRatesGiveEveryMeasuredGameTheSameWeight) {
        const nlohmann::json win{{"kickoffs", 1}, {"kickoff_possession_won", 1}};
        const nlohmann::json losses{{"kickoffs", 16}, {"kickoff_possession_won", 0}};
        std::map<std::string, int> samples;
        const auto rates = SummaryService::Averages({win, win, win, win, losses}, &samples);
        EXPECT_DOUBLE_EQ(rates.at("kickoff_possession_won_rate"), 0.8);
        EXPECT_EQ(samples.at("kickoff_possession_won_rate"), 20);
        EXPECT_EQ(samples.at("kickoff_possession_won"), 5);
    }

    TEST(MatchSummaryTest, BoostGainsDoNotCountAsConfirmedPickupsOrSteals) {
        auto m = Match("estimates");
        auto& car = *m.analytics->players.front().car;
        car.padsFromPickupEvents = false;
        const auto estimated = MatchSummary::Build(m);
        ASSERT_TRUE(estimated);
        EXPECT_TRUE(estimated->contains("avg_boost"));
        for (const char* key : {"big_pads", "small_pads", "stolen_big", "stolen_small"})
            EXPECT_FALSE(estimated->contains(key));
        car.padsFromPickupEvents = true;
        const auto confirmed = MatchSummary::Build(m);
        ASSERT_TRUE(confirmed);
        EXPECT_EQ(confirmed->at("big_pads"), 8);
        EXPECT_EQ(confirmed->at("small_pads"), 25);
        EXPECT_EQ(confirmed->at("stolen_big"), 3);
        EXPECT_EQ(confirmed->at("stolen_small"), 0);
    }

    TEST(MatchSummaryTest, SkipsUnsupportedOrUnfinishedMatches) {
        EXPECT_FALSE(MatchSummary::Build(Match("casual", 2)));
        auto pending = Match("pending");
        pending.resultPending = true;
        EXPECT_FALSE(MatchSummary::Build(pending));
        auto invalid = Match("invalid");
        invalid.validResult = false;
        EXPECT_FALSE(MatchSummary::Build(invalid));
        auto missingTier = Match("bare", 13, false);
        missingTier.roster.at(missingTier.myPrimaryId).rankTier = "Champion II Div III";
        const auto bare = MatchSummary::Build(missingTier);
        ASSERT_TRUE(bare);
        EXPECT_FALSE(bare->contains("hits"));
        EXPECT_FALSE(bare->contains("kickoffs"));
        EXPECT_EQ((*bare)["rank_group"], "unranked");
    }

    TEST(MatchSummaryTest, RankGroupsFollowTierNames) {
        EXPECT_EQ(MatchSummary::RankGroup("Supersonic Legend"), "ssl");
        EXPECT_EQ(MatchSummary::RankGroup("Grand Champion I Div IV"), "grand_champion");
        EXPECT_EQ(MatchSummary::RankGroup("Champion III Div I"), "champion");
        EXPECT_EQ(MatchSummary::RankGroup("Bronze I Div I"), "bronze");
        EXPECT_EQ(MatchSummary::RankGroup("Unranked"), "unranked");
        EXPECT_EQ(MatchSummary::RankGroup(""), "unranked");
    }

    TEST(SummaryServiceTest, PartialTeamKickoffsKeepIndependentLocalCountsWithoutChangingTheWireFormat) {
        RestoreConfig restore;
        FakeServer server;
        OptIn(true);
        const auto store = TempStore("local-kickoffs.json");
        {
            SummaryService service(store, nullptr, nullptr, nullptr);
            service.SetClockForTesting([] { return kNow; });
            auto first = Match("more-touches");
            first.analytics->kickoffs = {{.firstTouchTeam = 0}, {.firstTouchTeam = 1, .possessionTeam = 0}};
            auto second = Match("more-possessions");
            second.analytics->kickoffs = {{.possessionTeam = 1}, {.firstTouchTeam = 0, .possessionTeam = 1}};
            service.OnMatchSaved(first);
            service.OnMatchSaved(second);
            service.TickForTesting(kNow);
            ASSERT_EQ(server.Count(OmniNet::Op::Summaries), 1u);
            const auto wire = nlohmann::json::parse(server.requests.front().payload).at("matches");
            ASSERT_EQ(wire.size(), 2u);
            EXPECT_FALSE(wire[0].contains("kickoff_possession_won"));
            EXPECT_FALSE(wire[1].contains("kickoff_first_touch_won"));
            EXPECT_EQ(server.requests.front().payload.find("_attempts"), std::string::npos);
        }
        SummaryService resumed(store, nullptr, nullptr, nullptr);
        const auto snap = resumed.Snapshot("Epic|me|0");
        EXPECT_DOUBLE_EQ(snap.yours.at("kickoff_first_touch_won_rate"), 0.75);
        EXPECT_DOUBLE_EQ(snap.yours.at("kickoff_possession_won_rate"), 0.5);
        EXPECT_EQ(snap.samples.at("kickoff_first_touch_won_rate"), 3);
        EXPECT_EQ(snap.samples.at("kickoff_possession_won_rate"), 3);
        EXPECT_EQ(snap.samples.at("kickoff_possession_won"), 2);
    }

    TEST(SummaryServiceTest, DeclineRetriesAnonymouslyAcrossRestartWithoutSharingMatches) {
        RestoreConfig restore;
        FakeServer server;
        OptIn(false);
        const auto path = TempStore("decline.json");
        using Event = SummaryService::PromptEvent;
        {
            SummaryService service(path, nullptr, nullptr, nullptr);
            service.SetClockForTesting([] { return kNow; });
            service.OnMatchSaved(Match("private"));
            service.RecordPrompt(Event::Displayed);
            server.summaryStatus = 503;
            service.TickForTesting(kNow);
            service.RecordPrompt(Event::Declined);
            service.TickForTesting(kNow + 5);
            ASSERT_EQ(server.requests.size(), 1u);
        }
        server.summaryStatus = 200;
        SummaryService resumed(path, nullptr, nullptr, nullptr);
        resumed.RecordPrompt(Event::Displayed);
        resumed.TickForTesting(kNow + 61);
        resumed.TickForTesting(kNow + 121);
        ASSERT_EQ(server.requests.size(), 3u);
        EXPECT_EQ(server.requests[0].payload, server.requests[1].payload);
        for (const auto& request : server.requests) {
            EXPECT_EQ(request.op, OmniNet::Op::SummaryPrompt);
            EXPECT_TRUE(request.accessToken.empty() && request.devicePublicId.empty());
            EXPECT_TRUE(request.fields.empty() && request.query.empty());
            const auto body = nlohmann::json::parse(request.payload);
            EXPECT_EQ(body.size(), 2u);
            EXPECT_EQ(body.at("nonce").get<std::string>().size(), 32u);
        }
        const auto view = nlohmann::json::parse(server.requests[1].payload);
        const auto decline = nlohmann::json::parse(server.requests[2].payload);
        EXPECT_EQ(view.at("event"), "displayed");
        EXPECT_EQ(decline.at("event"), "declined");
        EXPECT_NE(view.at("nonce"), decline.at("nonce"));
        EXPECT_TRUE(Config::Read().optin_install_id.empty());
    }

    TEST(SummaryServiceTest, PromptReportsRequireCurrentConsentAndExpireAfterSevenDays) {
        RestoreConfig restore;
        FakeServer server;
        OptIn(false);
        Config::Update([](ConfigData& c) {
            c.privacy_policy_accepted_version = "2026-07-12";
            c.terms_accepted_version = Config::CurrentTermsVersion;
        },
                       false);
        SummaryService service(TempStore("prompt-expiry.json"), nullptr, nullptr, nullptr);
        int64_t now = kNow;
        service.SetClockForTesting([&] { return now; });
        service.RecordPrompt(SummaryService::PromptEvent::Displayed);
        service.TickForTesting(now);
        EXPECT_TRUE(server.requests.empty());
        now += SummaryService::kMaxAgeSeconds;
        Config::Update([](ConfigData& c) { c.privacy_policy_accepted_version = Config::CurrentPrivacyPolicyVersion; }, false);
        service.RecordPrompt(SummaryService::PromptEvent::Accepted);
        service.TickForTesting(now);
        ASSERT_EQ(server.requests.size(), 1u);
        EXPECT_EQ(nlohmann::json::parse(server.requests.front().payload).value("event", ""), "accepted");
    }

    TEST(SummaryServiceTest, ExpiredAgreementPausesAllRequestsAndDoesNotQueueNewMatches) {
        RestoreConfig restore;
        FakeServer server;
        OptIn(true);
        SummaryService service(TempStore("agreement.json"), nullptr, nullptr, nullptr);
        service.SetClockForTesting([] { return kNow; });
        service.OnMatchSaved(Match("before"));
        service.RecordPrompt(SummaryService::PromptEvent::Displayed);
        service.RequestTarget(11, "diamond");
        Config::Update([](ConfigData& c) { c.terms_accepted_version.clear(); }, false);
        service.OnMatchSaved(Match("during"));
        service.TickForTesting(kNow);
        EXPECT_TRUE(server.requests.empty());
        EXPECT_EQ(service.PendingForTesting(), 1u);
        EXPECT_EQ(service.Snapshot("Epic|me|0").samples.at("goals"), 2);
        OptIn(true);
        service.TickForTesting(kNow + 1);
        EXPECT_EQ(server.Count(OmniNet::Op::SummaryPrompt), 1u);
        EXPECT_EQ(server.Count(OmniNet::Op::Summaries), 1u);
        EXPECT_EQ(server.Count(OmniNet::Op::Benchmarks), 2u);
        EXPECT_EQ(service.PendingForTesting(), 0u);
    }

    TEST(SummaryServiceTest, TurningOffSharingDuringPromptCancelsQueueBeforeSending) {
        RestoreConfig restore;
        FakeServer server;
        OptIn(true);
        const auto store = TempStore("slow-prompt.json");
        {
            SummaryService service(store, nullptr, nullptr, nullptr);
            service.SetClockForTesting([] { return kNow; });
            service.OnMatchSaved(Match("withdrawn"));
            service.RequestTarget(11, "diamond");
            service.RecordPrompt(SummaryService::PromptEvent::Displayed);
            server.onSend = [](const auto& r) {
                if (r.op == OmniNet::Op::SummaryPrompt) OptIn(false);
            };
            service.TickForTesting(kNow);
            EXPECT_EQ(service.PendingForTesting(), 0u);
        }
        OptIn(true);
        SummaryService restarted(store, nullptr, nullptr, nullptr);
        EXPECT_EQ(restarted.PendingForTesting(), 0u);
        ASSERT_EQ(server.requests.size(), 1u);
        EXPECT_EQ(server.requests.front().op, OmniNet::Op::SummaryPrompt);
    }

    TEST(SummaryServiceTest, AgreementChangeCancelsInFlightPromptAndRemainingWork) {
        RestoreConfig restore;
        FakeServer server;
        OptIn(true);
        SummaryService service(TempStore("withdraw-agreement.json"), nullptr, nullptr, nullptr);
        service.SetClockForTesting([] { return kNow; });
        service.RecordPrompt(SummaryService::PromptEvent::Displayed);
        service.RecordPrompt(SummaryService::PromptEvent::Accepted);
        service.OnMatchSaved(Match("pending"));
        server.onSend = [](const auto& r) {
            Config::Update([](ConfigData& c) { c.privacy_policy_accepted_version.clear(); }, false);
            EXPECT_TRUE(r.shouldAbort());
        };
        service.TickForTesting(kNow);
        ASSERT_EQ(server.requests.size(), 1u);
        EXPECT_EQ(server.requests.front().op, OmniNet::Op::SummaryPrompt);
        EXPECT_EQ(service.PendingForTesting(), 1u);
    }

    TEST(SummaryServiceTest, NewSharingIdentityCannotResumeWithdrawnQueue) {
        RestoreConfig restore;
        FakeServer server;
        OptIn(true);
        SummaryService service(TempStore("withdraw-resume.json"), nullptr, nullptr, nullptr);
        service.SetClockForTesting([] { return kNow; });
        service.OnMatchSaved(Match("old-sharing"));
        server.onSend = [](const auto& r) {
            if (r.op != OmniNet::Op::Summaries) return;
            Config::Update([](ConfigData& c) { c.optin_summaries = false; }, false);
            EXPECT_TRUE(r.shouldAbort());
            Config::Update([](ConfigData& c) {
                c.optin_summaries = true;
                c.optin_install_id = std::string(32, 'b');
            },
                           false);
            EXPECT_TRUE(r.shouldAbort());
        };
        server.summaryStatus = 503;
        service.TickForTesting(kNow);
        EXPECT_EQ(service.PendingForTesting(), 0u);
        server.onSend = {};
        server.summaryStatus = 200;
        service.OnMatchSaved(Match("new-sharing"));
        service.TickForTesting(kNow + 1);
        ASSERT_EQ(server.Count(OmniNet::Op::Summaries), 2u);
        const auto body = nlohmann::json::parse(server.requests.back().payload);
        EXPECT_EQ(body.at("install"), std::string(32, 'b'));
        ASSERT_EQ(body.at("matches").size(), 1u);
        EXPECT_EQ(body.at("matches")[0].at("mid"), MatchSummary::MatchId("new-sharing"));
    }

    TEST(SummaryServiceTest, QueuesOnlyWhenOptedInAndUploadsInBatches) {
        RestoreConfig restore;
        FakeServer server;
        OptIn(false);
        SummaryService service(TempStore("batches.json"), nullptr, nullptr, nullptr);
        service.SetClockForTesting([] { return kNow; });
        service.OnMatchSaved(Match("not-shared"));
        EXPECT_EQ(service.PendingForTesting(), 0u);
        OptIn(true);
        for (int i = 0; i < 60; ++i)
            service.OnMatchSaved(Match("m" + std::to_string(i)));
        EXPECT_EQ(service.PendingForTesting(), 60u);
        service.TickForTesting(kNow);
        ASSERT_EQ(server.Count(OmniNet::Op::Summaries), 1u);
        const auto body = nlohmann::json::parse(server.requests.front().payload);
        EXPECT_EQ(body["v"], 1);
        EXPECT_EQ(body["install"], std::string(32, 'a'));
        EXPECT_EQ(body["matches"].size(), 50u);
        EXPECT_EQ(service.PendingForTesting(), 10u);
        EXPECT_EQ(service.Snapshot("Epic|me|0").samples.at("goals"), static_cast<int>(SummaryService::kRecent));
        service.TickForTesting(kNow);
        EXPECT_EQ(service.PendingForTesting(), 0u);
    }

    TEST(SummaryServiceTest, ReplayReleasesOnlyItsMatchWithExactLocalPickupsAfterRestart) {
        RestoreConfig restore;
        FakeServer server;
        OptIn(true);
        Config::Update([](ConfigData& c) { c.analyze_saved_replays = c.auto_save_replays = true; }, false);
        const auto store = TempStore("replay-ready.json");
        DatabaseManager db;
        ASSERT_TRUE(db.Initialize(":memory:"));
        {
            auto service = std::make_shared<SummaryService>(store, nullptr, nullptr, nullptr);
            db.SetSummaryService(service);
            service->SetClockForTesting([] { return kNow; });
            auto match = EstimatedMatch("AbC123");
            auto mate = match.analytics->players.front();
            mate.primaryId = "Epic|mate|0";
            mate.name = "Mate";
            match.analytics->players.insert(match.analytics->players.begin(), mate);
            db.SaveMatch(match);
            db.SaveMatch(EstimatedMatch("other"));
            service->TickForTesting(kNow);
            ASSERT_EQ(service->PendingForTesting(), 2u);
            EXPECT_EQ(server.Count(OmniNet::Op::Summaries), 0u);
            db.SetSummaryService(nullptr);
        }
        auto resumed = std::make_shared<SummaryService>(store, nullptr, nullptr, nullptr);
        db.SetSummaryService(resumed);
        resumed->TickForTesting(kNow + 10);
        EXPECT_EQ(server.Count(OmniNet::Op::Summaries), 0u);
        ReplayBoostReport report;
        report.matchGuid = "ABC123";
        report.players = {{"Mate", 0, "Epic", "mate", 15, 12, 6, 4}, {"Me", 0, "Epic", "me", 4, 18, 1, 0}};
        ASSERT_EQ(db.ApplyReplayBoost(report), 2);
        resumed->TickForTesting(kNow + 12);
        ASSERT_EQ(server.Count(OmniNet::Op::Summaries), 1u);
        ASSERT_EQ(resumed->PendingForTesting(), 1u);
        const auto& request = server.requests.back();
        ASSERT_EQ(request.op, OmniNet::Op::Summaries);
        const auto batch = nlohmann::json::parse(request.payload).at("matches");
        ASSERT_EQ(batch.size(), 1u);
        EXPECT_EQ(batch[0].at("mid"), MatchSummary::MatchId("AbC123"));
        EXPECT_EQ(batch[0].at("big_pads"), 4);
        EXPECT_EQ(batch[0].at("small_pads"), 18);
        EXPECT_EQ(batch[0].at("stolen_big"), 1);
        EXPECT_EQ(batch[0].at("stolen_small"), 0);
        EXPECT_EQ(request.payload.find("Epic|"), std::string::npos);
        EXPECT_EQ(request.payload.find("replay_owner"), std::string::npos);
        EXPECT_EQ(request.payload.find(AccountClient::Sha256Hex("Epic|me|0")), std::string::npos);
        EXPECT_DOUBLE_EQ(resumed->Snapshot("Epic|me|0").yours.at("big_pads"), 4.0);
    }

    TEST(SummaryServiceTest, ReplayStatsStayWithTheMeasuredPlayerForASharedMatchId) {
        RestoreConfig restore;
        FakeServer server;
        OptIn(true);
        Config::Update([](ConfigData& c) { c.analyze_saved_replays = c.auto_save_replays = true; }, false);
        SummaryService service(TempStore("shared-guid.json"), nullptr, nullptr, nullptr);
        service.SetClockForTesting([] { return kNow; });
        auto match = EstimatedMatch("same-game");
        const auto first = match.myPrimaryId;
        service.OnMatchSaved(match);
        match.myPrimaryId = "Epic|other|0";
        match.roster[match.myPrimaryId] = match.roster.at(first);
        match.roster[match.myPrimaryId].primaryId = match.myPrimaryId;
        match.analytics->players.front().primaryId = match.myPrimaryId;
        service.OnMatchSaved(match);
        const auto measured = Match("same-game");
        const auto& car = *measured.analytics->players.front().car;
        service.OnReplayAnalyzed("same-game", match.myPrimaryId, &car);
        service.TickForTesting(kNow);
        EXPECT_EQ(server.Count(OmniNet::Op::Summaries), 0u);
        EXPECT_EQ(service.PendingForTesting(), 1u);
        EXPECT_FALSE(service.Snapshot(first).yours.contains("big_pads"));
        EXPECT_DOUBLE_EQ(service.Snapshot(match.myPrimaryId).yours.at("big_pads"), 8);
        service.OnReplayAnalyzed("same-game", first, nullptr);
        service.TickForTesting(kNow + 1);
        ASSERT_EQ(server.Count(OmniNet::Op::Summaries), 1u);
        const auto payload = nlohmann::json::parse(server.requests.back().payload);
        EXPECT_FALSE(payload.at("matches")[0].contains("big_pads"));
    }

    TEST(SummaryServiceTest, ReplayTimeoutOmitsEstimatesWithoutHoldingReadyMatchesOrResending) {
        RestoreConfig restore;
        FakeServer server;
        OptIn(true);
        Config::Update([](ConfigData& c) {
            c.analyze_saved_replays = c.auto_upload_replays = c.ballchasing_upload_notice_accepted = true;
        },
                       false);
        SummaryService service(TempStore("replay-timeout.json"), nullptr, nullptr, nullptr);
        service.SetClockForTesting([] { return kNow; });
        service.OnMatchSaved(EstimatedMatch("waiting"));
        service.OnMatchSaved(Match("ready"));
        service.TickForTesting(kNow);
        ASSERT_EQ(server.Count(OmniNet::Op::Summaries), 1u);
        const auto ready = nlohmann::json::parse(server.requests.front().payload).at("matches");
        ASSERT_EQ(ready.size(), 1u);
        EXPECT_EQ(ready[0].at("mid"), MatchSummary::MatchId("ready"));
        const auto deadline = kNow + SummaryService::kReplayWaitSeconds;
        service.TickForTesting(deadline - 1);
        EXPECT_EQ(server.Count(OmniNet::Op::Summaries), 1u);
        service.TickForTesting(deadline);
        ASSERT_EQ(server.Count(OmniNet::Op::Summaries), 2u);
        const auto expired = nlohmann::json::parse(server.requests.back().payload).at("matches");
        ASSERT_EQ(expired.size(), 1u);
        EXPECT_EQ(expired[0].at("mid"), MatchSummary::MatchId("waiting"));
        EXPECT_TRUE(expired[0].contains("avg_boost"));
        for (const char* key : {"big_pads", "small_pads", "stolen_big", "stolen_small"})
            EXPECT_FALSE(expired[0].contains(key));
        const auto measured = Match("waiting");
        service.OnReplayAnalyzed("waiting", measured.myPrimaryId, &*measured.analytics->players.front().car);
        service.TickForTesting(deadline + 1);
        EXPECT_EQ(server.Count(OmniNet::Op::Summaries), 2u);
    }

    TEST(SummaryServiceTest, LocalOnlyAnalysisDoesNotAddReplayDataToPendingSummaries) {
        RestoreConfig restore;
        FakeServer server;
        OptIn(true);
        Config::Update([](ConfigData& c) {
            c.auto_save_replays = c.auto_upload_replays = false;
            c.analyze_saved_replays = true;
        },
                       false);
        SummaryService service(TempStore("local-replay.json"), nullptr, nullptr, nullptr);
        service.SetClockForTesting([] { return kNow; });
        service.OnMatchSaved(EstimatedMatch("local"));
        const auto measured = Match("local");
        service.OnReplayAnalyzed("local", measured.myPrimaryId, &*measured.analytics->players.front().car);
        service.TickForTesting(kNow);
        ASSERT_EQ(server.Count(OmniNet::Op::Summaries), 1u);
        const auto upload = std::find_if(server.requests.begin(), server.requests.end(),
                                         [](const auto& r) { return r.op == OmniNet::Op::Summaries; });
        ASSERT_NE(upload, server.requests.end());
        const auto batch = nlohmann::json::parse(upload->payload).at("matches");
        ASSERT_EQ(batch.size(), 1u);
        EXPECT_EQ(batch[0].at("mid"), MatchSummary::MatchId("local"));
        EXPECT_FALSE(batch[0].contains("big_pads"));
        EXPECT_FALSE(batch[0].contains("small_pads"));
    }

    TEST(SummaryServiceTest, NoReplayOrNoTelemetryUploadsImmediatelyWithoutPads) {
        RestoreConfig restore;
        FakeServer server;
        OptIn(true);
        Config::Update([](ConfigData& c) { c.auto_save_replays = c.auto_upload_replays = false; }, false);
        SummaryService service(TempStore("no-replay.json"), nullptr, nullptr, nullptr);
        service.SetClockForTesting([] { return kNow; });
        service.OnMatchSaved(EstimatedMatch("live-only"));
        Config::Update([](ConfigData& c) { c.analyze_saved_replays = c.auto_save_replays = true; }, false);
        service.OnMatchSaved(Match("no-car", 11, false));
        service.OnMatchSaved(EstimatedMatch("unmatched"));
        service.OnReplayAnalyzed("unmatched", "Epic|me|0", nullptr);
        service.TickForTesting(kNow);
        ASSERT_EQ(server.Count(OmniNet::Op::Summaries), 1u);
        const auto batch = nlohmann::json::parse(server.requests.front().payload).at("matches");
        ASSERT_EQ(batch.size(), 3u);
        for (const auto& match : batch)
            for (const char* key : {"big_pads", "small_pads", "stolen_big", "stolen_small"})
                EXPECT_FALSE(match.contains(key));
    }

    TEST(SummaryServiceTest, KeepsUnacknowledgedGamesAndIsolatesLegacyRejections) {
        RestoreConfig restore;
        FakeServer server;
        OptIn(true);
        SummaryService service(TempStore("backoff.json"), nullptr, nullptr, nullptr);
        service.SetClockForTesting([] { return kNow; });
        service.OnMatchSaved(Match("bad"));
        service.OnMatchSaved(Match("good"));
        server.summaryStatus = 503;
        service.TickForTesting(kNow);
        service.TickForTesting(kNow + 10);
        EXPECT_EQ(server.Count(OmniNet::Op::Summaries), 1u);
        server.summaryStatus = 413;
        service.TickForTesting(kNow + 61);
        ASSERT_EQ(service.PendingForTesting(), 2u);
        server.summaryStatus = 400;
        server.summaryBody = "Bad Request";
        service.TickForTesting(kNow + 122);
        EXPECT_EQ(service.PendingForTesting(), 2u);
        auto matches = nlohmann::json::parse(server.requests.back().payload).at("matches");
        ASSERT_EQ(matches.size(), 1u);
        EXPECT_EQ(matches[0].at("mid"), MatchSummary::MatchId("bad"));
        server.summaryStatus = 200;
        server.summaryBody = R"({"accepted":0,"duplicates":1})";
        service.TickForTesting(kNow + 183);
        EXPECT_EQ(service.PendingForTesting(), 1u);
        matches = nlohmann::json::parse(server.requests.back().payload).at("matches");
        ASSERT_EQ(matches.size(), 1u);
        EXPECT_EQ(matches[0].at("mid"), MatchSummary::MatchId("good"));
        server.summaryStatus = 400;
        server.summaryBody = R"({"accepted":0,"duplicates":0,"rejected":[0]})";
        service.TickForTesting(kNow + 2000);
        EXPECT_EQ(service.PendingForTesting(), 0u);
    }

    TEST(SummaryServiceTest, OnlyACompleteReceiptRetiresTheBatchAcrossRestart) {
        RestoreConfig restore;
        FakeServer server;
        OptIn(true);
        const auto store = TempStore("receipts.json");
        {
            SummaryService service(store, nullptr, nullptr, nullptr);
            service.SetClockForTesting([] { return kNow; });
            for (const auto* guid : {"a", "b", "c", "b"})
                service.OnMatchSaved(Match(guid));
            ASSERT_EQ(service.PendingForTesting(), 3u);
            EXPECT_EQ(service.Snapshot("Epic|me|0").samples.at("goals"), 3);
            int64_t now = kNow;
            for (const auto* body : {"{}", R"({"accepted":1,"duplicates":0})",
                                     R"({"accepted":1,"duplicates":0,"rejected":[1,1]})",
                                     R"({"accepted":1,"duplicates":1,"rejected":[3]})"}) {
                server.summaryBody = body;
                service.TickForTesting(now);
                EXPECT_EQ(service.PendingForTesting(), 3u);
                now += 1801;
            }
            server.summaryStatus = 403;
            server.summaryBody = R"({"accepted":3,"duplicates":0})";
            service.TickForTesting(now);
            EXPECT_EQ(service.PendingForTesting(), 3u);
        }
        SummaryService resumed(store, nullptr, nullptr, nullptr);
        server.summaryStatus = 200;
        server.summaryBody = R"({"accepted":1,"duplicates":1,"rejected":[1]})";
        resumed.TickForTesting(kNow + 9000);
        EXPECT_EQ(resumed.PendingForTesting(), 0u);
        EXPECT_EQ(resumed.Snapshot("Epic|me|0").samples.at("goals"), 3);
    }

    TEST(SummaryServiceTest, HistoryDeletionClearsLocalAveragesAndPendingUploadsAcrossRestart) {
        RestoreConfig restore;
        TempDirectory temp;
        const auto store = temp.path / "summaries.json";
        FakeServer server;
        OptIn(true);
        {
            DatabaseManager db;
            ASSERT_TRUE(db.Initialize(":memory:"));
            auto service = std::make_shared<SummaryService>(store, nullptr, nullptr, nullptr);
            db.SetSummaryService(service);
            service->SetClockForTesting([] { return kNow; });
            db.SaveMatch(EstimatedMatch("erase-me"));
            server.summaryStatus = 503;
            service->TickForTesting(kNow);
            ASSERT_EQ(service->PendingForTesting(), 1u);
            ASSERT_FALSE(service->Snapshot("Epic|me|0").yours.empty());
            std::string error;
            ASSERT_TRUE(db.DeleteLocalMatchHistory(error)) << error;
            EXPECT_TRUE(service->Snapshot("Epic|me|0").yours.empty());
            EXPECT_EQ(service->PendingForTesting(), 0u);
        }
        const auto sent = server.Count(OmniNet::Op::Summaries);
        server.summaryStatus = 200;
        SummaryService restarted(store, nullptr, nullptr, nullptr);
        restarted.TickForTesting(kNow + 3600);
        EXPECT_TRUE(restarted.Snapshot("Epic|me|0").yours.empty());
        EXPECT_EQ(server.Count(OmniNet::Op::Summaries), sent);
        restarted.OnMatchSaved(Match("new-game"));
        restarted.TickForTesting(kNow + 3601);
        EXPECT_EQ(server.Count(OmniNet::Op::Summaries), sent + 1);
    }

    TEST(SummaryServiceTest, HistoryDeletionCancelsAnUploadAndIgnoresItsLateResponse) {
        RestoreConfig restore;
        FakeServer server;
        TempDirectory temp;
        OptIn(true);
        SummaryService service(temp.path / "summaries.json", nullptr, nullptr, nullptr);
        service.SetClockForTesting([] { return kNow; });
        service.OnMatchSaved(Match("same-id"));
        bool cancelled = false;
        OmniNet::SetTransportForTesting([&](const OmniNet::Request& request) {
            if (request.op == OmniNet::Op::Summaries) {
                EXPECT_TRUE(service.ClearMatchHistory());
                cancelled = request.shouldAbort();
                service.OnMatchSaved(Match("same-id"));
            }
            return OmniNet::Response{.status = 200};
        });
        service.TickForTesting(kNow);
        EXPECT_TRUE(cancelled);
        EXPECT_EQ(service.PendingForTesting(), 1u);
    }

    TEST(SummaryServiceTest, HistoryDeletionRollsBackWhenSummaryCacheCannotBeCleared) {
        RestoreConfig restore;
        TempDirectory temp;
        OptIn(true);
        DatabaseManager db;
        ASSERT_TRUE(db.Initialize(":memory:"));
        auto service = std::make_shared<SummaryService>(temp.path / "summaries.json", nullptr, nullptr, nullptr);
        db.SetSummaryService(service);
        db.SaveMatch(EstimatedMatch("keep-me"));
        ASSERT_TRUE(std::filesystem::create_directory(temp.path / "summaries.json.tmp"));
        std::string error;
        EXPECT_FALSE(db.DeleteLocalMatchHistory(error));
        EXPECT_FALSE(error.empty());
        EXPECT_TRUE(db.HasMatchAnalytics("keep-me"));
        EXPECT_EQ(service->PendingForTesting(), 1u);
    }

    TEST(SummaryServiceTest, OptingOutClearsTheQueueAndOldItemsExpire) {
        RestoreConfig restore;
        FakeServer server;
        OptIn(true);
        const auto store = TempStore("optout.json");
        {
            SummaryService service(store, nullptr, nullptr, nullptr);
            int64_t clock = kNow - SummaryService::kMaxAgeSeconds - 10;
            service.SetClockForTesting([&] { return clock; });
            service.OnMatchSaved(Match("old"));
            clock = kNow;
            service.OnMatchSaved(Match("new"));
        }
        SummaryService reloaded(store, nullptr, nullptr, nullptr);
        EXPECT_EQ(reloaded.PendingForTesting(), 2u);
        const auto averages = reloaded.Snapshot("Epic|me|0").yours;
        EXPECT_DOUBLE_EQ(averages.at("zero_boost_share"), 0.1);
        EXPECT_DOUBLE_EQ(averages.at("kickoff_possession_won_rate"), 1.0 / 3.0);
        server.summaryStatus = 503;
        reloaded.TickForTesting(kNow);
        EXPECT_EQ(reloaded.PendingForTesting(), 1u);
        OptIn(false);
        reloaded.TickForTesting(kNow + 5000);
        EXPECT_EQ(reloaded.PendingForTesting(), 0u);
    }

    TEST(SummaryServiceTest, RestartSeparatesPlayersPlaylistsAndPromotionsWithoutSendingLocalKeys) {
        RestoreConfig restore;
        FakeServer server;
        OptIn(true);
        const auto store = TempStore("personal.json");
        const auto game = [](const char* guid, const std::string& player, int goals, int playlist, const char* tier) {
            auto match = Match(guid, playlist, false);
            auto me = match.roster.at(match.myPrimaryId);
            match.roster.clear();
            me.primaryId = match.myPrimaryId = player;
            me.goals = goals;
            me.playlistTiers[playlist == 11 ? "2v2" : "3v3"] = tier;
            match.roster.emplace(player, me);
            return match;
        };
        const std::string first = "Epic|first|0", second = "Epic|second|0";
        {
            SummaryService service(store, nullptr, nullptr, nullptr);
            service.SetClockForTesting([] { return kNow; });
            service.OnMatchSaved(game("promotion", first, 9, 11, "Diamond III"));
            service.OnMatchSaved(game("other-mode", first, 8, 13, "Champion I"));
            service.OnMatchSaved(game("new-rank", first, 1, 11, "Champion I"));
            EXPECT_TRUE(service.Snapshot(second).samples.empty());
            service.OnMatchSaved(game("other-player", second, 6, 11, "Champion II"));
            service.OnMatchSaved(game("second-game", second, 4, 11, "Champion II"));
            service.TickForTesting(kNow);
            const auto& request = server.requests.front();
            ASSERT_EQ(request.op, OmniNet::Op::Summaries);
            EXPECT_EQ(request.payload.find("Epic|"), std::string::npos);
            EXPECT_EQ(request.payload.find(AccountClient::Sha256Hex(first)), std::string::npos);
            EXPECT_EQ(request.payload.find(AccountClient::Sha256Hex(second)), std::string::npos);
            EXPECT_TRUE(request.devicePublicId.empty() && request.accessToken.empty());
        }
        SummaryService resumed(store, nullptr, nullptr, nullptr);
        const auto one = resumed.Snapshot(first);
        EXPECT_EQ(one.playlist, 11);
        EXPECT_EQ(one.rankGroup, "champion");
        EXPECT_EQ(one.samples.at("goals"), 1);
        EXPECT_DOUBLE_EQ(one.yours.at("goals"), 1.0);
        const auto two = resumed.Snapshot(second);
        EXPECT_EQ(two.samples.at("goals"), 2);
        EXPECT_DOUBLE_EQ(two.yours.at("goals"), 5.0);
        EXPECT_TRUE(resumed.Snapshot("").samples.empty());
        auto missing = Match("unknown", 13, false);
        missing.roster.at(missing.myPrimaryId).rankTier = "Champion III";
        resumed.OnMatchSaved(missing);
        EXPECT_TRUE(resumed.Snapshot(missing.myPrimaryId).samples.empty());
        resumed.TickForTesting(kNow + 1);
        EXPECT_EQ(server.Count(OmniNet::Op::Benchmarks), 1u);
    }

    TEST(SummaryServiceTest, LegacyAnonymousCacheKeepsPendingRowsWithoutAssigningThemToAPlayer) {
        RestoreConfig restore;
        FakeServer server;
        OptIn(true);
        const auto store = TempStore("legacy.json");
        const auto row = *MatchSummary::Build(Match("legacy"));
        const nlohmann::json pending{{"m", row}, {"at", kNow}};
        std::ofstream(store) << nlohmann::json{{"queue", {pending, pending}}, {"recent", {{"11", {row}}}}, {"bucket_playlist", 11}, {"bucket_rank", "champion"}};
        SummaryService service(store, nullptr, nullptr, nullptr);
        EXPECT_TRUE(service.Snapshot("Epic|me|0").samples.empty());
        EXPECT_EQ(service.PendingForTesting(), 1u);
        service.TickForTesting(kNow);
        EXPECT_EQ(service.PendingForTesting(), 0u);
        ASSERT_EQ(server.requests.size(), 1u);
        EXPECT_EQ(server.requests.front().op, OmniNet::Op::Summaries);
    }

    TEST(SummaryServiceTest, BenchmarksNeedSharingOrProAndReportYourAverages) {
        RestoreConfig restore;
        FakeServer server;
        OptIn(false);
        SummaryService service(TempStore("bench.json"), nullptr, nullptr, nullptr);
        service.SetClockForTesting([] { return kNow; });
        service.OnMatchSaved(Match("b1"));
        service.TickForTesting(kNow);
        EXPECT_EQ(service.Snapshot("Epic|me|0").state, SummaryService::Benchmarks::State::NeedsSharing);
        EXPECT_EQ(server.Count(OmniNet::Op::Benchmarks), 0u);
        OptIn(true);
        service.TickForTesting(kNow + 1);
        ASSERT_EQ(server.Count(OmniNet::Op::Benchmarks), 1u);
        const auto& request = server.requests.back();
        EXPECT_EQ(request.query.at("playlist"), "11");
        EXPECT_EQ(request.query.at("rank_group"), "champion");
        EXPECT_EQ(request.query.at("install"), std::string(32, 'a'));
        const auto snap = service.Snapshot("Epic|me|0");
        EXPECT_EQ(snap.state, SummaryService::Benchmarks::State::Ready);
        ASSERT_TRUE(snap.metrics.contains("zero_boost_share"));
        EXPECT_DOUBLE_EQ(snap.metrics.at("zero_boost_share").p50, 0.1);
        EXPECT_DOUBLE_EQ(snap.yours.at("zero_boost_share"), 0.1);
        EXPECT_DOUBLE_EQ(snap.yours.at("kickoff_possession_won_rate"), 1.0 / 3.0);
        service.TickForTesting(kNow + 60);
        EXPECT_EQ(server.Count(OmniNet::Op::Benchmarks), 1u);
    }

    TEST(SummaryServiceTest, TargetCacheSeparatesPlaystyleRankAndPlaylist) {
        RestoreConfig restore;
        FakeServer server;
        OptIn(true);
        SummaryService service(TempStore("targets.json"), nullptr, nullptr, nullptr);
        service.SetClockForTesting([] { return kNow; });
        service.OnMatchSaved(Match("playstyle"));
        service.TickForTesting(kNow);
        using State = RankBenchmark::State;
        EXPECT_EQ(service.RequestTarget(11, "grand_champion")->state, State::Loading);
        EXPECT_EQ(server.Count(OmniNet::Op::Benchmarks), 1u);
        server.benchmarkBody = R"({"playlist":11,"rank_group":"grand_champion","matches":400,"published":true,
            "metrics":{"zero_boost_share":{"p25":0.05,"p50":0.08,"p75":0.1},"slow_share":{"p25":0.15,"p75":0.3}}})";
        service.TickForTesting(kNow);
        ASSERT_EQ(server.Count(OmniNet::Op::Benchmarks), 2u);
        EXPECT_EQ(server.requests.back().query.at("rank_group"), "grand_champion");
        EXPECT_EQ(server.requests.back().query.at("install"), std::string(32, 'a'));
        const auto gc = service.RequestTarget(11, "grand_champion");
        ASSERT_EQ(gc->state, State::Ready);
        EXPECT_EQ(gc->matches, 400);
        EXPECT_DOUBLE_EQ(gc->metrics.at("zero_boost_share").p50, 0.08);
        EXPECT_FALSE(gc->metrics.contains("slow_share"));
        EXPECT_EQ(service.RequestTarget(13, "grand_champion")->state, State::Loading);
        server.benchmarkBody = R"({"playlist":13,"rank_group":"grand_champion","published":false,"metrics":{}})";
        service.TickForTesting(kNow + 1);
        EXPECT_EQ(server.requests.back().query.at("playlist"), "13");
        EXPECT_EQ(service.RequestTarget(13, "grand_champion")->state, State::Collecting);
        EXPECT_EQ(service.RequestTarget(11, "ssl")->state, State::Loading);
        server.benchmarkBody = R"({"playlist":11,"rank_group":"ssl","published":false,"metrics":{}})";
        service.TickForTesting(kNow + 2);
        EXPECT_EQ(service.RequestTarget(11, "ssl")->state, State::Collecting);
        EXPECT_EQ(service.RequestTarget(11, "grand_champion")->state, State::Ready);
        service.TickForTesting(kNow + 3);
        EXPECT_EQ(server.Count(OmniNet::Op::Benchmarks), 4u);
        const auto playstyle = service.Snapshot("Epic|me|0");
        EXPECT_EQ(playstyle.rankGroup, "champion");
        EXPECT_EQ(playstyle.matches, 900);
        EXPECT_DOUBLE_EQ(playstyle.metrics.at("zero_boost_share").p50, 0.1);
        EXPECT_DOUBLE_EQ(playstyle.yours.at("zero_boost_share"), 0.1);
    }

    TEST(SummaryServiceTest, TargetRefreshRespectsTtlAndBackoffWithoutAPlaystyleBucket) {
        RestoreConfig restore;
        FakeServer server;
        OptIn(true);
        SummaryService service(TempStore("target-retry.json"), nullptr, nullptr, nullptr);
        service.SetClockForTesting([] { return kNow; });
        using State = RankBenchmark::State;
        EXPECT_EQ(service.RequestTarget(11, "champion")->state, State::Loading);
        service.TickForTesting(kNow);
        EXPECT_EQ(service.RequestTarget(11, "champion")->state, State::Ready);
        const auto revision = service.TargetRevision();
        server.benchmarkStatus = 503;
        constexpr auto expiry = kNow + SummaryService::kBenchmarkTtlSeconds;
        service.TickForTesting(expiry - 1);
        EXPECT_EQ(service.TargetRevision(), revision);
        service.TickForTesting(expiry);
        const auto error = service.RequestTarget(11, "champion");
        EXPECT_EQ(error->state, State::Error);
        EXPECT_TRUE(error->metrics.empty());
        EXPECT_GT(service.TargetRevision(), revision);
        server.benchmarkStatus = 200;
        service.TickForTesting(expiry + 60);
        EXPECT_EQ(server.Count(OmniNet::Op::Benchmarks), 2u);
        service.TickForTesting(expiry + 1800);
        EXPECT_EQ(service.RequestTarget(11, "champion")->state, State::Ready);
        EXPECT_EQ(service.Snapshot("Epic|me|0").state, State::None);
    }

    TEST(SummaryServiceTest, TargetAccessRequiresProOrRecentSharingAndRejectsWrongBucket) {
        RestoreConfig restore;
        FakeServer server;
        OptIn(false);
        SummaryService service(TempStore("target-access.json"), nullptr, nullptr, nullptr);
        service.SetClockForTesting([] { return kNow; });
        using State = RankBenchmark::State;
        EXPECT_EQ(service.RequestTarget(11, "champion")->state, State::NeedsSharing);
        service.TickForTesting(kNow);
        EXPECT_TRUE(server.requests.empty());
        OptIn(true);
        server.benchmarkStatus = 403;
        service.TickForTesting(kNow + 1);
        EXPECT_EQ(service.RequestTarget(11, "champion")->state, State::NeedsSharing);
        server.benchmarkStatus = 200;
        service.TickForTesting(kNow + 2);
        EXPECT_EQ(server.requests.size(), 1u);
        service.OnMatchSaved(Match("target-unlock"));
        service.TickForTesting(kNow + 3);
        EXPECT_EQ(service.RequestTarget(11, "champion")->state, State::Ready);
        service.RequestTarget(11, "diamond");
        service.TickForTesting(kNow + 4);
        EXPECT_EQ(service.RequestTarget(11, "diamond")->state, State::Error);
        OptIn(false);
        EXPECT_EQ(service.RequestTarget(11, "champion")->state, State::NeedsSharing);
        EXPECT_TRUE(service.RequestTarget(11, "champion")->metrics.empty());
    }

    TEST(SummaryServiceTest, SignedInContributorsNeverSendBothCredentialsForEitherComparison) {
        RestoreConfig restore;
        FakeServer server;
        OptIn(true);
        Config::Update([](ConfigData& c) {
            c.account_refresh_token = "refresh";
            c.account_device_public_id = "device";
        },
                       false);
        auto account = std::make_shared<AccountClient>();
        account->SyncFromConfig();
        account->SetClockForTests([] { return kNow; });
        account->SetCachedAccessTokenForTests("access", kNow + 900);
        auto entitlements = std::make_shared<EntitlementService>(nullptr, nullptr);
        entitlements->SetSnapshotForTesting(EntitlementSnapshot{.state = EntitlementSnapshot::State::Inactive});
        SummaryService service(TempStore("credentials.json"), account, entitlements, nullptr);
        service.SetClockForTesting([] { return kNow; });
        service.OnMatchSaved(Match("paid"));
        service.RequestTarget(11, "diamond");
        service.TickForTesting(kNow);
        ASSERT_EQ(server.Count(OmniNet::Op::Benchmarks), 2u);
        for (const auto& request : server.requests) {
            EXPECT_TRUE(request.accessToken.empty());
            EXPECT_TRUE(request.devicePublicId.empty());
            if (request.op == OmniNet::Op::Benchmarks) EXPECT_EQ(request.query.at("install"), std::string(32, 'a'));
        }
        server.requests.clear();
        entitlements->SetSnapshotForTesting(EntitlementSnapshot{.state = EntitlementSnapshot::State::Active, .checkedAtUnix = std::time(nullptr)});
        service.TickForTesting(kNow + 1);
        ASSERT_EQ(server.Count(OmniNet::Op::Benchmarks), 2u);
        for (const auto& request : server.requests) {
            EXPECT_EQ(request.accessToken, "access");
            EXPECT_EQ(request.devicePublicId, "device");
            EXPECT_FALSE(request.query.contains("install"));
        }
    }

    TEST(SummaryServiceTest, ProTargetUsesBearerWithoutSharingOrSendingInstall) {
        RestoreConfig restore;
        FakeServer server;
        OptIn(false);
        Config::Update([](ConfigData& c) {
            c.account_refresh_token = "refresh";
            c.account_device_public_id = "device";
        },
                       false);
        auto account = std::make_shared<AccountClient>();
        account->SyncFromConfig();
        account->SetClockForTests([] { return kNow; });
        account->SetCachedAccessTokenForTests("access", kNow + 900);
        auto entitlements = std::make_shared<EntitlementService>(nullptr, nullptr);
        entitlements->SetSnapshotForTesting(EntitlementSnapshot{.state = EntitlementSnapshot::State::Active, .checkedAtUnix = std::time(nullptr)});
        SummaryService service(TempStore("target-pro.json"), account, entitlements, nullptr);
        service.RequestTarget(11, "champion");
        service.TickForTesting(kNow);
        ASSERT_EQ(server.requests.size(), 1u);
        EXPECT_EQ(server.requests.front().accessToken, "access");
        EXPECT_FALSE(server.requests.front().query.contains("install"));
        EXPECT_EQ(service.RequestTarget(11, "champion")->state, RankBenchmark::State::Ready);
        entitlements->SetSnapshotForTesting(EntitlementSnapshot{.state = EntitlementSnapshot::State::Inactive});
        EXPECT_EQ(service.RequestTarget(11, "champion")->state, RankBenchmark::State::NeedsSharing);
    }

    TEST(SummaryServiceTest, SmallBucketsReportCollecting) {
        RestoreConfig restore;
        FakeServer server;
        OptIn(true);
        server.benchmarkBody = R"({"playlist":11,"rank_group":"champion","matches":10,"installs":3,"published":false,"metrics":{}})";
        SummaryService service(TempStore("collecting.json"), nullptr, nullptr, nullptr);
        service.SetClockForTesting([] { return kNow; });
        service.OnMatchSaved(Match("c1"));
        service.TickForTesting(kNow);
        EXPECT_EQ(service.Snapshot("Epic|me|0").state, SummaryService::Benchmarks::State::Collecting);
    }
}
