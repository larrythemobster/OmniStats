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
        long benchmarkStatus = 200;
        std::string benchmarkBody = R"({"playlist":11,"rank_group":"champion","matches":900,"installs":80,"published":true,
            "metrics":{"zero_boost_share":{"p5":0.05,"p10":0.06,"p25":0.08,"p50":0.1,"p75":0.13,"p90":0.16,"p95":0.2}}})";
        FakeServer() {
            OmniNet::SetTransportForTesting([this](const OmniNet::Request& r) {
                requests.push_back(r);
                OmniNet::Response res;
                if (r.op == OmniNet::Op::Benchmarks) {
                    res.status = benchmarkStatus;
                    res.body = benchmarkBody;
                } else {
                    res.status = summaryStatus;
                    res.body = R"({"accepted":1,"duplicates":0})";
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
        EXPECT_EQ((*s)["duration_s"], 320);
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
        EXPECT_DOUBLE_EQ(rates.at("kickoff_first_touch_won_rate"), 4.0 / 5);
        EXPECT_DOUBLE_EQ(rates.at("kickoff_possession_won_rate"), 1.0 / 3);
        EXPECT_EQ(samples.at("kickoff_possession_won_rate"), 3);
        EXPECT_FALSE(SummaryService::Averages({*s}).contains("kickoff_possession_won_rate"));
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
        const auto bare = MatchSummary::Build(Match("bare", 13, false));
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

    TEST(SummaryServiceTest, DeclineRetriesAnonymouslyAcrossRestartWithoutSharingMatches) {
        RestoreConfig restore;
        FakeServer server;
        OptIn(false);
        Config::Update([](ConfigData& c) {
            c.privacy_policy_accepted_version = Config::CurrentPrivacyPolicyVersion;
            c.terms_accepted_version = Config::CurrentTermsVersion;
        },
                       false);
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
        EXPECT_EQ(request.payload.find("wait_for_replay"), std::string::npos);
        EXPECT_DOUBLE_EQ(resumed->Snapshot().yours.at("big_pads"), 4.0);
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
        service.OnReplayAnalyzed("waiting", &*measured.analytics->players.front().car);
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
        service.OnReplayAnalyzed("local", &*measured.analytics->players.front().car);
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
        service.OnReplayAnalyzed("unmatched", nullptr);
        service.TickForTesting(kNow);
        ASSERT_EQ(server.Count(OmniNet::Op::Summaries), 1u);
        const auto batch = nlohmann::json::parse(server.requests.front().payload).at("matches");
        ASSERT_EQ(batch.size(), 3u);
        for (const auto& match : batch)
            for (const char* key : {"big_pads", "small_pads", "stolen_big", "stolen_small"})
                EXPECT_FALSE(match.contains(key));
    }

    TEST(SummaryServiceTest, BacksOffOnServerErrorsAndDropsRejectedBatches) {
        RestoreConfig restore;
        FakeServer server;
        OptIn(true);
        SummaryService service(TempStore("backoff.json"), nullptr, nullptr, nullptr);
        service.SetClockForTesting([] { return kNow; });
        service.OnMatchSaved(Match("a"));
        server.summaryStatus = 503;
        service.TickForTesting(kNow);
        service.TickForTesting(kNow + 10);
        EXPECT_EQ(server.Count(OmniNet::Op::Summaries), 1u);
        EXPECT_EQ(service.PendingForTesting(), 1u);
        server.summaryStatus = 400;
        service.TickForTesting(kNow + 61);
        EXPECT_EQ(server.Count(OmniNet::Op::Summaries), 2u);
        EXPECT_EQ(service.PendingForTesting(), 0u);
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
            ASSERT_FALSE(service->Snapshot().yours.empty());
            std::string error;
            ASSERT_TRUE(db.DeleteLocalMatchHistory(error)) << error;
            EXPECT_TRUE(service->Snapshot().yours.empty());
            EXPECT_EQ(service->PendingForTesting(), 0u);
        }
        const auto sent = server.Count(OmniNet::Op::Summaries);
        server.summaryStatus = 200;
        SummaryService restarted(store, nullptr, nullptr, nullptr);
        restarted.TickForTesting(kNow + 3600);
        EXPECT_TRUE(restarted.Snapshot().yours.empty());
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
        const auto averages = reloaded.Snapshot().yours;
        EXPECT_DOUBLE_EQ(averages.at("zero_boost_share"), 0.1);
        EXPECT_DOUBLE_EQ(averages.at("kickoff_possession_won_rate"), 1.0 / 3.0);
        server.summaryStatus = 503;
        reloaded.TickForTesting(kNow);
        EXPECT_EQ(reloaded.PendingForTesting(), 1u);
        OptIn(false);
        reloaded.TickForTesting(kNow + 5000);
        EXPECT_EQ(reloaded.PendingForTesting(), 0u);
    }

    TEST(SummaryServiceTest, BenchmarksNeedSharingOrProAndReportYourAverages) {
        RestoreConfig restore;
        FakeServer server;
        OptIn(false);
        SummaryService service(TempStore("bench.json"), nullptr, nullptr, nullptr);
        service.SetClockForTesting([] { return kNow; });
        service.OnMatchSaved(Match("b1"));
        service.TickForTesting(kNow);
        EXPECT_EQ(service.Snapshot().state, SummaryService::Benchmarks::State::NeedsSharing);
        EXPECT_EQ(server.Count(OmniNet::Op::Benchmarks), 0u);
        OptIn(true);
        service.TickForTesting(kNow + 1);
        ASSERT_EQ(server.Count(OmniNet::Op::Benchmarks), 1u);
        const auto& request = server.requests.back();
        EXPECT_EQ(request.query.at("playlist"), "11");
        EXPECT_EQ(request.query.at("rank_group"), "champion");
        EXPECT_EQ(request.query.at("install"), std::string(32, 'a'));
        const auto snap = service.Snapshot();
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
        const auto playstyle = service.Snapshot();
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
        EXPECT_EQ(service.Snapshot().state, State::None);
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
        EXPECT_EQ(service.Snapshot().state, SummaryService::Benchmarks::State::Collecting);
    }
}
