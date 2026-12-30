#include <gtest/gtest.h>

#include <nlohmann/json.hpp>

#include "core/game/MatchAnalytics.hpp"
#include "core/game/MatchAnalyticsTracker.hpp"
#include "core/config/Constants.hpp"
#include "network/telemetry/TelemetryEvents.hpp"

namespace {
    using nlohmann::json;

    json Car(const char* id, const char* name, int team, int shortcut, int boost, json extra = json::object()) {
        json p{{"PrimaryId", id}, {"Name", name}, {"TeamNum", team}, {"Shortcut", shortcut}, {"Boost", boost}, {"bHasCar", true}, {"bOnGround", true}, {"Speed", 40.0}};
        for (auto& [k, v] : extra.items())
            p[k] = v;
        return p;
    }

    json Remote(const char* id, const char* name, int team, int shortcut) {
        return {{"PrimaryId", id}, {"Name", name}, {"TeamNum", team}, {"Shortcut", shortcut}};
    }

    json State(json players, float clock, int ballTeam = 255, bool replay = false) {
        // A one-element braced list of json copy-constructs the element instead of making an array.
        if (!players.is_array()) players = json::array({players});
        return {{"Players", std::move(players)},
                {"Game", {{"TimeSeconds", clock}, {"bOvertime", false}, {"bReplay", replay}, {"Ball", {{"Speed", 50.0}, {"TeamNum", ballTeam}}}}}};
    }

    json Hit(const char* name, int team, int shortcut, float x, float y, float z, float speed) {
        return {{"Players", json::array({{{"Name", name}, {"TeamNum", team}, {"Shortcut", shortcut}}})},
                {"Ball", {{"PostHitSpeed", speed}, {"Location", {{"X", x}, {"Y", y}, {"Z", z}}}}}};
    }

    json Goal(const char* scorer, int team, int shortcut) {
        return {{"Scorer", {{"Name", scorer}, {"TeamNum", team}, {"Shortcut", shortcut}}}, {"GoalSpeed", 90.0}};
    }

    template <typename Event>
    Event Parse(std::string_view eventName, const json& j) {
        auto ev = TelemetryEvents::ParseEventFromJson(eventName, j.dump());
        return ev ? std::get<Event>(*ev) : Event{};
    }

    // Feeds wire-format JSON through the production parser into the tracker.
    class JsonTracker {
      public:
        void OnUpdateState(const json& j, double now) {
            m_tracker.OnUpdateState(Parse<TelemetryEvents::UpdateStateEvent>(Constants::EVT_UPDATE_STATE, j), now);
        }
        void OnRoundStarted(double now) {
            m_tracker.OnRoundStarted(now);
        }
        void OnCountdownBegin() {
            m_tracker.OnCountdownBegin();
        }
        const KickoffRecord* OnBallHit(const json& j, double now) {
            return m_tracker.OnBallHit(Parse<TelemetryEvents::BallHitEvent>(Constants::EVT_BALL_HIT, j), now);
        }
        void OnGoalScored(const json& j) {
            m_tracker.OnGoalScored(Parse<TelemetryEvents::GoalScoredEvent>(Constants::EVT_GOAL_SCORED, j));
        }
        void OnBoostPickup(const json& j) {
            m_tracker.OnBoostPickup(Parse<TelemetryEvents::BoostPickupEvent>(Constants::EVT_BOOST_PICKUP, j));
        }
        void OnPaused(double now) {
            m_tracker.OnPaused(now);
        }
        void OnUnpaused(double now) {
            m_tracker.OnUnpaused(now);
        }
        void OnStatfeed(const json& j) {
            m_tracker.OnStatfeed(Parse<TelemetryEvents::StatfeedEvent>(Constants::EVT_STATFEED, j));
        }
        void OnPlayerLeft(const json& j) {
            m_tracker.OnPlayerLeft(Parse<TelemetryEvents::PlayerLeftEvent>(Constants::EVT_PLAYER_LEFT, j));
        }
        void OnMatchEnded() {
            m_tracker.OnMatchEnded();
        }
        MatchAnalytics Snapshot() const {
            return m_tracker.Snapshot();
        }

      private:
        MatchAnalyticsTracker m_tracker;
    };

    // Streams `seconds` of 0.1 s UpdateState packets built by `make(clock)`.
    template <typename F>
    double Play(JsonTracker& t, double now, float seconds, float& clock, F make) {
        for (int i = 0; i < static_cast<int>(seconds * 10.0f + 0.5f); ++i) {
            now += 0.1;
            clock -= 0.1f;
            t.OnUpdateState(make(clock), now);
        }
        return now;
    }
}

TEST(MatchAnalyticsTest, BoostAccountingIgnoresKickoffAndRespawnRefills) {
    JsonTracker t;
    float clock = 300.0f;
    double now = 0.0;
    t.OnUpdateState(State({Car("Steam|1", "Me", 0, 1, 33)}, clock), now);
    t.OnRoundStarted(now);
    int boost = 33;
    now = Play(t, now, 0.1f, clock, [&](float c) { return State({Car("Steam|1", "Me", 0, 1, boost)}, c); });
    boost = 45; // small pad
    now = Play(t, now, 0.1f, clock, [&](float c) { return State({Car("Steam|1", "Me", 0, 1, boost)}, c); });
    boost = 100; // big pad
    now = Play(t, now, 0.1f, clock, [&](float c) { return State({Car("Steam|1", "Me", 0, 1, boost)}, c); });
    boost = 60;
    now = Play(t, now, 0.1f, clock, [&](float c) { return State({Car("Steam|1", "Me", 0, 1, boost)}, c); });
    now = Play(t, now, 0.5f, clock, [&](float c) {
        return State({Car("Steam|1", "Me", 0, 1, 0, {{"bDemolished", true}})}, c);
    });
    boost = 33; // respawn refill
    now = Play(t, now, 0.1f, clock, [&](float c) { return State({Car("Steam|1", "Me", 0, 1, boost)}, c); });
    t.OnGoalScored(Goal("Me", 0, 1));
    t.OnCountdownBegin();
    t.OnRoundStarted(now);
    boost = 33; // kickoff reset after the round ended at 33
    Play(t, now, 0.1f, clock, [&](float c) { return State({Car("Steam|1", "Me", 0, 1, boost)}, c); });

    const MatchAnalytics a = t.Snapshot();
    const auto* me = a.FindPlayer("Steam|1");
    ASSERT_NE(me, nullptr);
    ASSERT_TRUE(me->car.has_value());
    EXPECT_EQ(me->car->boostCollected, 12 + 55);
    EXPECT_EQ(me->car->boostUsed, 40);
    EXPECT_EQ(me->car->smallPads, 1);
    EXPECT_EQ(me->car->bigPads, 1);
    EXPECT_NEAR(me->car->demolishedSeconds, 0.5f, 0.01f);
}

TEST(MatchAnalyticsTest, BoostDeltasCanShareATickWithoutInventingCarCoverage) {
    JsonTracker t;
    t.OnRoundStarted(1.0);
    auto player = Remote("Steam|1", "Me", 0, 1);
    player["Boost"] = 20;
    t.OnUpdateState(State(player, 300), 1.0);
    player.erase("Boost");
    player["bHasCar"] = true;
    t.OnUpdateState(State(player, 300), 1.0);
    player["Boost"] = 12;
    t.OnUpdateState(State(player, 299.9f), 1.1);
    t.OnUpdateState(State({Car("Steam|1", "Me", 0, 1, 0, {{"bHasCar", false}})}, 299.8f), 1.2);
    player["Boost"] = 33;
    t.OnUpdateState(State(player, 299.7f), 1.3);

    const auto match = t.Snapshot();
    const auto* me = match.FindPlayer("Steam|1");
    ASSERT_NE(me, nullptr);
    ASSERT_TRUE(me->car);
    EXPECT_EQ(me->car->boostUsed, 20);
    EXPECT_EQ(me->car->boostCollected, 12);
    EXPECT_NEAR(me->car->sampledSeconds, 0.2f, 0.001f);
    EXPECT_FLOAT_EQ(me->car->zeroBoostSeconds, 0.f);
}

TEST(MatchAnalyticsTest, BoostPickupEventsReplaceDeltaPadHeuristicAndCountSteals) {
    JsonTracker t;
    float clock = 300.0f;
    double now = 0.0;
    t.OnUpdateState(State({Car("Steam|1", "Me", 1, 1, 33)}, clock), now);
    t.OnRoundStarted(now);
    now = Play(t, now, 0.1f, clock, [&](float c) { return State({Car("Steam|1", "Me", 1, 1, 33)}, c); });
    Play(t, now, 0.1f, clock, [&](float c) { return State({Car("Steam|1", "Me", 1, 1, 60)}, c); });
    // Orange attacks toward negative Y, so a pad at Y=-3000 is on the opponent half.
    t.OnBoostPickup({{"Player", {{"Name", "Me"}, {"TeamNum", 1}, {"Shortcut", 1}}},
                     {"Location", {{"X", 0}, {"Y", -3000}, {"Z", 70}}},
                     {"BoostType", "BoostType_Pad"}});
    t.OnBoostPickup({{"Player", {{"Name", "Me"}, {"TeamNum", 1}, {"Shortcut", 1}}},
                     {"Location", {{"X", 3584}, {"Y", 0}, {"Z", 73}}},
                     {"BoostType", "BoostType_Pill"}});

    const MatchAnalytics a = t.Snapshot();
    const auto& c = *a.FindPlayer("Steam|1")->car;
    EXPECT_TRUE(c.padsFromPickupEvents);
    EXPECT_EQ(c.smallPads, 1);
    EXPECT_EQ(c.bigPads, 1);
    EXPECT_EQ(c.stolenSmallPads, 1);
    EXPECT_EQ(c.stolenBigPads, 0);
}

TEST(MatchAnalyticsTest, CarSpeedUnitsAreNormalizedFromObservedRange) {
    auto run = [](float rawSpeed) {
        JsonTracker t;
        float clock = 300.0f;
        double now = 0.0;
        t.OnUpdateState(State({Car("Steam|1", "Me", 0, 1, 50)}, clock), now);
        t.OnRoundStarted(now);
        Play(t, now, 1.0f, clock, [&](float c) {
            return State({Car("Steam|1", "Me", 0, 1, 50, {{"Speed", rawSpeed}, {"bSupersonic", false}})}, c);
        });
        return *t.Snapshot().FindPlayer("Steam|1")->car;
    };
    const CarTelemetry uu = run(1800.0f);
    const CarTelemetry kph = run(64.8f);
    EXPECT_NEAR(uu.AverageSpeed(), 64.8f, 0.5f);
    EXPECT_NEAR(kph.AverageSpeed(), 64.8f, 0.5f);
    EXPECT_NEAR(uu.boostSpeedSeconds, 1.0f, 0.05f);
    EXPECT_NEAR(kph.boostSpeedSeconds, 1.0f, 0.05f);
    EXPECT_NEAR(uu.distance, 1800.0f, 20.0f);
}

TEST(MatchAnalyticsTest, MovementStatesSplitGroundWallAirAndCountPowerslides) {
    JsonTracker t;
    float clock = 300.0f;
    double now = 0.0;
    t.OnUpdateState(State({Car("Steam|1", "Me", 0, 1, 50)}, clock), now);
    t.OnRoundStarted(now);
    auto with = [&](json extra) {
        return [&, extra](float c) { return State({Car("Steam|1", "Me", 0, 1, 50, extra)}, c); };
    };
    now = Play(t, now, 1.0f, clock, with({{"bOnGround", true}, {"bPowersliding", true}}));
    now = Play(t, now, 0.5f, clock, with({{"bOnGround", true}, {"bOnWall", true}}));
    now = Play(t, now, 0.5f, clock, with({{"bOnGround", false}, {"bPowersliding", true}}));
    const auto c = *t.Snapshot().FindPlayer("Steam|1")->car;
    EXPECT_NEAR(c.groundSeconds, 1.0f, 0.05f);
    EXPECT_NEAR(c.wallSeconds, 0.5f, 0.05f);
    EXPECT_NEAR(c.airSeconds, 0.5f, 0.05f);
    EXPECT_EQ(c.powerslideCount, 2);
}

TEST(MatchAnalyticsTest, PausesReplaysAndDeadBallTimeDoNotCountAsPlay) {
    JsonTracker t;
    float clock = 300.0f;
    double now = 0.0;
    auto state = [&](float c) { return State({Remote("Steam|1", "Me", 0, 1)}, c, 0); };
    t.OnUpdateState(state(clock), now);
    t.OnRoundStarted(now);
    now = Play(t, now, 2.0f, clock, state);
    t.OnPaused(now);
    now = Play(t, now, 3.0f, clock, state);
    t.OnUnpaused(now);
    now = Play(t, now, 1.0f, clock, state);
    t.OnGoalScored(Goal("Me", 0, 1));
    now = Play(t, now, 4.0f, clock, [&](float c) { return State({Remote("Steam|1", "Me", 0, 1)}, c, 0, true); });

    const MatchAnalytics a = t.Snapshot();
    EXPECT_NEAR(a.playSeconds, 3.0f, 0.05f);
    EXPECT_NEAR(a.pausedSeconds, 3.0f, 0.05f);
    EXPECT_EQ(a.pauses, 1);
    EXPECT_NEAR(a.possessionSeconds[0], 3.0f, 0.05f);
}

TEST(MatchAnalyticsTest, JoiningMidRoundStartsTrackingOnceTheClockMoves) {
    JsonTracker t;
    float clock = 200.0f;
    double now = 0.0;
    auto state = [&](float c) { return State({Remote("Steam|1", "Me", 0, 1)}, c, 1); };
    now = Play(t, now, 2.0f, clock, state);
    EXPECT_NEAR(t.Snapshot().playSeconds, 1.9f, 0.05f);
}

TEST(MatchAnalyticsTest, HitsAreAttributedByThirdFromEachTeamsPerspective) {
    JsonTracker t;
    float clock = 300.0f;
    double now = 0.0;
    auto state = [&](float c) { return State({Remote("Steam|1", "Blue", 0, 1), Remote("Epic|2", "Orange", 1, 2)}, c); };
    t.OnUpdateState(state(clock), now);
    t.OnRoundStarted(now);
    t.OnBallHit(Hit("Blue", 0, 1, 0, -4000, 93, 60), now);
    now = Play(t, now, 1.0f, clock, state);
    t.OnBallHit(Hit("Orange", 1, 2, 0, -4000, 900, 120), now);
    now = Play(t, now, 1.0f, clock, state);
    t.OnBallHit(Hit("Blue", 0, 1, 0, 0, 400, 80), now);

    const MatchAnalytics a = t.Snapshot();
    const auto* blue = a.FindPlayer("Steam|1");
    const auto* orange = a.FindPlayer("Epic|2");
    EXPECT_EQ(blue->hits, 2);
    EXPECT_EQ(blue->hitsByThird[0], 1);
    EXPECT_EQ(blue->hitsByThird[1], 1);
    EXPECT_EQ(blue->aerialHits, 1);
    EXPECT_EQ(blue->firstTouches, 1);
    EXPECT_EQ(orange->hitsByThird[2], 1);
    EXPECT_EQ(orange->highAerialHits, 1);
    EXPECT_EQ(orange->hardHits, 1);
    EXPECT_FLOAT_EQ(blue->AverageHitSpeed(), 70.0f);
    EXPECT_EQ(a.kickoffs.front().firstTouchTeam, 0);
}

TEST(MatchAnalyticsTest, KickoffRecordsPossessionAfterThreeSecondsAndQuickGoals) {
    JsonTracker t;
    float clock = 300.0f;
    double now = 0.0;
    int ballTeam = 255;
    auto state = [&](float c) { return State({Remote("Steam|1", "Blue", 0, 1), Remote("Epic|2", "Orange", 1, 2)}, c, ballTeam); };
    t.OnUpdateState(state(clock), now);
    t.OnRoundStarted(now);
    t.OnBallHit(Hit("Blue", 0, 1, 0, 0, 93, 50), now);
    ballTeam = 0;
    now = Play(t, now, 1.0f, clock, state);
    t.OnBallHit(Hit("Orange", 1, 2, 0, 0, 93, 50), now);
    ballTeam = 1;
    now = Play(t, now, 3.0f, clock, state);
    t.OnGoalScored(Goal("Orange", 1, 2));

    const MatchAnalytics a = t.Snapshot();
    ASSERT_EQ(a.kickoffs.size(), 1u);
    EXPECT_EQ(a.kickoffs[0].firstTouchTeam, 0);
    EXPECT_EQ(a.kickoffs[0].possessionTeam, 1);
    EXPECT_EQ(a.kickoffs[0].goalTeam, 1);
    const ScorelineSummary s = AnalyzeScoreline(a, 0, false);
    EXPECT_EQ(s.goalsAfterKickoffAgainst, 1);
    EXPECT_EQ(s.goalsAfterKickoffFor, 0);
}

TEST(MatchAnalyticsTest, KickoffFirstTouchUsesEventTimeAndLatchesAcrossContactFrames) {
    JsonTracker t;
    t.OnUpdateState(State({Remote("Steam|1", "Me", 0, 1), Remote("Epic|2", "Opp", 1, 2)}, 300.0f), 1.0);
    t.OnCountdownBegin();
    t.OnRoundStarted(10.0);
    const auto* kickoff = t.OnBallHit(Hit("Opp", 1, 2, 0, 0, 93, 50), 11.237);
    ASSERT_NE(kickoff, nullptr);
    EXPECT_EQ(kickoff->firstTouchId, "Epic|2");
    ASSERT_TRUE(kickoff->firstTouchSeconds);
    EXPECT_NEAR(*kickoff->firstTouchSeconds, 1.237f, 0.0001f);
    EXPECT_EQ(t.OnBallHit(Hit("Opp", 1, 2, 0, 0, 93, 60), 11.250), nullptr);
    EXPECT_EQ(t.OnBallHit(Hit("Me", 0, 1, 0, 0, 93, 50), 12.0), nullptr);
    const auto a = t.Snapshot();
    ASSERT_EQ(a.kickoffs.size(), 1u);
    ASSERT_TRUE(a.kickoffs[0].firstTouchSeconds);
    EXPECT_NEAR(*a.kickoffs[0].firstTouchSeconds, 1.237f, 0.0001f);
    EXPECT_EQ(a.kickoffs[0].firstTouchId, "Epic|2");
}

TEST(MatchAnalyticsTest, KickoffFirstTouchResetsAndRequiresRoundStart) {
    JsonTracker t;
    const auto hit = Hit("Me", 0, 1, 0, 0, 93, 50);
    EXPECT_EQ(t.OnBallHit(hit, 2.0), nullptr);
    EXPECT_TRUE(t.Snapshot().kickoffs.empty());
    t.OnRoundStarted(10.0);
    EXPECT_NE(t.OnBallHit(hit, 11.0), nullptr);
    t.OnCountdownBegin();
    EXPECT_EQ(t.OnBallHit(hit, 12.0), nullptr);
    t.OnRoundStarted(20.0);
    EXPECT_NE(t.OnBallHit(hit, 22.5), nullptr);
    const auto a = t.Snapshot();
    ASSERT_EQ(a.kickoffs.size(), 2u);
    ASSERT_TRUE(a.kickoffs[0].firstTouchSeconds);
    ASSERT_TRUE(a.kickoffs[1].firstTouchSeconds);
    EXPECT_FLOAT_EQ(*a.kickoffs[0].firstTouchSeconds, 1.0f);
    EXPECT_FLOAT_EQ(*a.kickoffs[1].firstTouchSeconds, 2.5f);
}

TEST(MatchAnalyticsTest, KickoffFirstTouchDoesNotRequireKnownPlayer) {
    MatchAnalyticsTracker t;
    t.OnRoundStarted(4.0);
    TelemetryEvents::BallHitEvent empty;
    EXPECT_EQ(t.OnBallHit(empty, 4.5), nullptr);
    empty.hitters.emplace_back();
    EXPECT_NE(t.OnBallHit(empty, 5.75), nullptr);
    const auto a = t.Snapshot();
    ASSERT_TRUE(a.kickoffs[0].firstTouchSeconds);
    EXPECT_FLOAT_EQ(*a.kickoffs[0].firstTouchSeconds, 1.75f);
    EXPECT_TRUE(a.kickoffs[0].firstTouchId.empty());
}

TEST(MatchAnalyticsTest, KickoffFirstTouchExcludesPausesAndIgnoresPausedHits) {
    JsonTracker t;
    const auto hit = Hit("Me", 0, 1, 0, 0, 93, 50);
    t.OnRoundStarted(10.0);
    t.OnPaused(11.0);
    EXPECT_EQ(t.OnBallHit(hit, 12.0), nullptr);
    t.OnUnpaused(16.0);
    t.OnPaused(16.5);
    t.OnUnpaused(18.5);
    const auto* kickoff = t.OnBallHit(hit, 19.0);
    ASSERT_NE(kickoff, nullptr);
    ASSERT_TRUE(kickoff->firstTouchSeconds);
    EXPECT_FLOAT_EQ(*kickoff->firstTouchSeconds, 2.0f);
}

TEST(MatchAnalyticsTest, KickoffFirstTouchIsCancelledByGoalAndMatchEnd) {
    JsonTracker t;
    const auto hit = Hit("Me", 0, 1, 0, 0, 93, 50);
    t.OnRoundStarted(1.0);
    t.OnGoalScored(Goal("Me", 0, 1));
    EXPECT_EQ(t.OnBallHit(hit, 2.0), nullptr);
    t.OnRoundStarted(3.0);
    t.OnMatchEnded();
    EXPECT_EQ(t.OnBallHit(hit, 4.0), nullptr);
    const auto a = t.Snapshot();
    ASSERT_EQ(a.kickoffs.size(), 2u);
    EXPECT_FALSE(a.kickoffs[0].firstTouchSeconds);
    EXPECT_FALSE(a.kickoffs[1].firstTouchSeconds);
    t.OnRoundStarted(5.0);
    t.OnCountdownBegin();
    EXPECT_EQ(t.OnBallHit(hit, 6.0), nullptr);
    const auto afterCountdown = t.Snapshot();
    ASSERT_EQ(afterCountdown.kickoffs.size(), 3u);
    EXPECT_FALSE(afterCountdown.kickoffs[2].firstTouchSeconds);
}

TEST(MatchAnalyticsTest, KickoffFirstTouchJsonPreservesHundredthsAndMissingValues) {
    MatchAnalytics a;
    a.kickoffs.emplace_back();
    a.kickoffs.back().firstTouchSeconds = 1.237f;
    a.kickoffs.emplace_back();
    const auto j = MatchAnalyticsToJson(a);
    EXPECT_NEAR(j["kickoffs"][0]["firstTouchSeconds"].get<float>(), 1.24f, 0.0001f);
    EXPECT_FALSE(j["kickoffs"][1].contains("firstTouchSeconds"));
    const auto parsed = MatchAnalyticsFromJson(json::parse(j.dump()));
    ASSERT_TRUE(parsed);
    ASSERT_EQ(parsed->kickoffs.size(), 2u);
    ASSERT_TRUE(parsed->kickoffs[0].firstTouchSeconds);
    EXPECT_NEAR(*parsed->kickoffs[0].firstTouchSeconds, 1.24f, 0.0001f);
    EXPECT_FALSE(parsed->kickoffs[1].firstTouchSeconds);
}

TEST(MatchAnalyticsTest, StatfeedCountsEveryEventAndTracksDemoVictims) {
    JsonTracker t;
    t.OnUpdateState(State({Remote("Steam|1", "Blue", 0, 1), Remote("Epic|2", "Orange", 1, 2)}, 300.0f), 0.0);
    t.OnStatfeed({{"EventName", "Demolish"},
                  {"MainTarget", {{"Name", "Blue"}, {"TeamNum", 0}, {"Shortcut", 1}}},
                  {"SecondaryTarget", {{"Name", "Orange"}, {"TeamNum", 1}, {"Shortcut", 2}}}});
    t.OnStatfeed({{"EventName", "AerialGoal"}, {"MainTarget", {{"Name", "Blue"}, {"TeamNum", 0}, {"Shortcut", 1}}}});

    const MatchAnalytics a = t.Snapshot();
    EXPECT_EQ(a.FindPlayer("Steam|1")->demosInflicted, 1);
    EXPECT_EQ(a.FindPlayer("Epic|2")->demosTaken, 1);
    EXPECT_EQ(a.FindPlayer("Steam|1")->StatEvent("AerialGoal"), 1);
    EXPECT_EQ(a.FindPlayer("Steam|1")->StatEvent("Demolish"), 1);
}

TEST(MatchAnalyticsTest, ScorelineDetectsComebacksBlownLeadsAndLateWinners) {
    MatchAnalytics a;
    auto goal = [&](int team, float clock, bool ot = false) {
        GoalRecord g;
        g.team = team;
        g.clockSeconds = clock;
        g.overtime = ot;
        a.goals.push_back(g);
    };
    goal(1, 250);
    goal(1, 200);
    goal(0, 120);
    goal(0, 50);
    goal(0, 20);

    const ScorelineSummary won = AnalyzeScoreline(a, 0, true);
    EXPECT_TRUE(won.comeback);
    EXPECT_EQ(won.maxDeficit, 2);
    EXPECT_TRUE(won.lateWinner);
    EXPECT_EQ(won.lastMinuteGoalsFor, 2);

    const ScorelineSummary lost = AnalyzeScoreline(a, 1, false);
    EXPECT_TRUE(lost.blownLead);
    EXPECT_FALSE(lost.comeback);
    EXPECT_EQ(lost.maxLead, 2);

    MatchAnalytics ot;
    GoalRecord g;
    g.team = 0;
    g.clockSeconds = 12.0f;
    g.overtime = true;
    ot.goals.push_back(g);
    const ScorelineSummary otWin = AnalyzeScoreline(ot, 0, true);
    EXPECT_TRUE(otWin.overtime);
    EXPECT_FALSE(otWin.lateWinner);
}

TEST(MatchAnalyticsTest, EndingWithRegulationTimeLeftIsAnEarlyEnd) {
    JsonTracker t;
    float clock = 300.0f;
    double now = 0.0;
    auto state = [&](float c) { return State({Remote("Steam|1", "Me", 0, 1)}, c, 0); };
    t.OnUpdateState(state(clock), now);
    t.OnRoundStarted(now);
    Play(t, now, 1.0f, clock, state);
    t.OnMatchEnded();
    EXPECT_TRUE(t.Snapshot().EndedEarly());
}

TEST(MatchAnalyticsTest, JsonRoundTripPreservesStoredAnalytics) {
    JsonTracker t;
    float clock = 300.0f;
    double now = 0.0;
    auto state = [&](float c) {
        return State({Car("Steam|1", "Me", 0, 1, 50), Remote("Epic|2", "Opp", 1, 2)}, c, 0);
    };
    t.OnUpdateState(state(clock), now);
    t.OnRoundStarted(now);
    t.OnBallHit(Hit("Me", 0, 1, 10, 20, 300, 77), now);
    now = Play(t, now, 20.0f, clock, state);
    json goal = Goal("Me", 0, 1);
    goal["Assister"] = {{"Name", "Opp"}, {"TeamNum", 1}, {"Shortcut", 2}};
    goal["ImpactLocation"] = {{"X", 0}, {"Y", 0}, {"Z", 0}};
    t.OnGoalScored(goal);
    t.OnGoalScored({{"Scorer", {{"Name", ""}, {"Shortcut", 0}, {"TeamNum", 0}}},
                    {"GoalSpeed", 0.0},
                    {"ImpactLocation", {{"X", 1}, {"Y", 5100}, {"Z", 200}}}});
    t.OnStatfeed({{"EventName", "Shot"}, {"MainTarget", {{"Name", "Me"}, {"TeamNum", 0}, {"Shortcut", 1}}}});
    t.OnPlayerLeft({{"PlayerName", "Opp"}, {"PrimaryId", "Epic|2"}});

    const MatchAnalytics original = t.Snapshot();
    const auto parsed = MatchAnalyticsFromJson(json::parse(MatchAnalyticsToJson(original).dump()));
    ASSERT_TRUE(parsed.has_value());
    EXPECT_NEAR(parsed->playSeconds, original.playSeconds, 0.05f);
    ASSERT_EQ(parsed->players.size(), original.players.size());
    const auto* me = parsed->FindPlayer("Steam|1");
    ASSERT_NE(me, nullptr);
    EXPECT_EQ(me->StatEvent("Shot"), 1);
    ASSERT_TRUE(me->car.has_value());
    EXPECT_NEAR(me->car->AverageBoost(), 50.0f, 0.1f);
    ASSERT_EQ(parsed->hits.size(), 1u);
    EXPECT_EQ(parsed->hits[0].playerId, "Steam|1");
    ASSERT_EQ(parsed->goals.size(), 1u);
    EXPECT_EQ(parsed->goals[0].assisterName, "Opp");
    ASSERT_TRUE(parsed->goals[0].location.has_value());
    EXPECT_FLOAT_EQ(parsed->goals[0].location->y, 5100.0f);
    EXPECT_EQ(parsed->goals[0].scoreAfter[0], 1);
    EXPECT_EQ(parsed->possessionTimeline.size(), original.possessionTimeline.size());
    ASSERT_EQ(parsed->departures.size(), 1u);
    EXPECT_EQ(parsed->departures[0].team, 1);
}

TEST(MatchAnalyticsTest, UnknownFormatVersionIsRejected) {
    EXPECT_FALSE(MatchAnalyticsFromJson(json{{"v", MatchAnalytics::kFormatVersion + 1}}).has_value());
}

TEST(MatchAnalyticsTest, OmittedCarFieldsMeanZeroAndOpponentsWithoutCarStateAreNotTracked) {
    JsonTracker t;
    float clock = 300.0f;
    double now = 0.0;
    // Live payloads drop zero and false values; opponents never carry bHasCar outside replays.
    auto state = [&](float c) {
        return State({{{"PrimaryId", "Steam|1"}, {"Name", "Me"}, {"TeamNum", 0}, {"Shortcut", 1}, {"bHasCar", true}},
                      {{"PrimaryId", "Epic|2"}, {"Name", "Opp"}, {"TeamNum", 1}, {"Shortcut", 2}}},
                     c, 0);
    };
    t.OnUpdateState(state(clock), now);
    t.OnRoundStarted(now);
    Play(t, now, 1.0f, clock, state);

    const MatchAnalytics a = t.Snapshot();
    const auto& me = *a.FindPlayer("Steam|1")->car;
    EXPECT_NEAR(me.zeroBoostSeconds, 1.0f, 0.05f);
    EXPECT_NEAR(me.airSeconds, 1.0f, 0.05f);
    EXPECT_NEAR(me.slowSeconds, 1.0f, 0.05f);
    EXPECT_FALSE(a.FindPlayer("Epic|2")->car.has_value());
}

TEST(MatchAnalyticsTest, GoalReplayEchoSuppliesLocationWithoutAddingAGoal) {
    JsonTracker t;
    t.OnUpdateState(State({Remote("Steam|1", "Me", 1, 6)}, 300.0f), 0.0);
    t.OnRoundStarted(0.0);
    json live = Goal("Me", 1, 6);
    live["ImpactLocation"] = {{"X", 0.0}, {"Y", 0.0}, {"Z", 0.0}};
    t.OnGoalScored(live);
    t.OnGoalScored({{"Scorer", {{"Name", ""}, {"Shortcut", 0}, {"TeamNum", 0}}},
                    {"GoalSpeed", 0.0},
                    {"GoalTime", 0},
                    {"ImpactLocation", {{"X", -536.0}, {"Y", -5247.8}, {"Z", 121.4}}}});

    const MatchAnalytics a = t.Snapshot();
    ASSERT_EQ(a.goals.size(), 1u);
    EXPECT_EQ(a.goals[0].team, 1);
    EXPECT_EQ(a.goals[0].scoreAfter[1], 1);
    EXPECT_EQ(a.goals[0].scoreAfter[0], 0);
    ASSERT_TRUE(a.goals[0].location.has_value());
    EXPECT_FLOAT_EQ(a.goals[0].location->y, -5247.8f);
}

TEST(MatchAnalyticsTest, ReusedShortcutAfterBotReplacementResolvesByName) {
    JsonTracker t;
    t.OnUpdateState(State({Remote("Unknown|0|0", "Middy", 1, 6)}, 300.0f), 0.0);
    t.OnUpdateState(State({Remote("Epic|me", "Me", 1, 6)}, 299.0f), 1.0);
    t.OnBallHit(Hit("Middy", 1, 6, 0, 0, 93, 50), 1.0);
    t.OnBallHit(Hit("Me", 1, 6, 0, 0, 93, 50), 1.0);

    const MatchAnalytics a = t.Snapshot();
    EXPECT_EQ(a.FindPlayer("Unknown|Middy")->hits, 1);
    EXPECT_EQ(a.FindPlayer("Epic|me")->hits, 1);
}

TEST(MatchAnalyticsTest, ConsecutiveContactFramesCountAsOneTouchWithTheHardestSpeed) {
    JsonTracker t;
    t.OnUpdateState(State({Remote("Steam|1", "Me", 0, 1)}, 300.0f), 0.0);
    t.OnRoundStarted(0.0);
    // One push as recorded: a hit message per physics frame, 10-20 ms apart.
    t.OnBallHit(Hit("Me", 0, 1, 0, 0, 93, 40), 1.000);
    t.OnBallHit(Hit("Me", 0, 1, 0, 0, 93, 110), 1.015);
    t.OnBallHit(Hit("Me", 0, 1, 0, 0, 93, 70), 1.040);
    // A separate dribble touch 0.2 s later is a new touch in the game's count.
    t.OnBallHit(Hit("Me", 0, 1, 0, 0, 93, 60), 1.240);

    const MatchAnalytics a = t.Snapshot();
    const PlayerAnalytics& p = *a.FindPlayer("Steam|1");
    EXPECT_EQ(p.hits, 2);
    EXPECT_EQ(p.hardHits, 1);
    EXPECT_FLOAT_EQ(p.AverageHitSpeed(), 85.0f);
}

TEST(MatchAnalyticsTest, ReplayEndLocationIsKeptAfterInstantSkipAndRejectedOnTheWrongSide) {
    JsonTracker t;
    t.OnUpdateState(State({Remote("Steam|1", "Me", 1, 6), Remote("Epic|2", "Opp", 0, 1)}, 300.0f), 0.0);
    t.OnRoundStarted(0.0);
    const json echoScorer = {{"Name", ""}, {"Shortcut", 0}, {"TeamNum", 0}};
    // Recorded online: a replay skipped after 1.4 s still echoed, repeating this goal's own location.
    json first = Goal("Me", 1, 6);
    first["ImpactLocation"] = {{"X", -806.2}, {"Y", -5412.6}, {"Z", 102.7}};
    t.OnGoalScored(first);
    t.OnGoalScored({{"Scorer", echoScorer}, {"ImpactLocation", {{"X", -806.2}, {"Y", -5412.6}, {"Z", 102.7}}}});
    t.OnRoundStarted(1.0);
    // An echo at the wrong end of the field for the scoring team is not used.
    t.OnGoalScored(Goal("Opp", 0, 1));
    t.OnGoalScored({{"Scorer", echoScorer}, {"ImpactLocation", {{"X", 100.0}, {"Y", -5200.0}, {"Z", 100.0}}}});

    const MatchAnalytics a = t.Snapshot();
    ASSERT_EQ(a.goals.size(), 2u);
    ASSERT_TRUE(a.goals[0].location.has_value());
    EXPECT_FLOAT_EQ(a.goals[0].location->y, -5412.6f);
    EXPECT_FALSE(a.goals[1].location.has_value());
    EXPECT_EQ(a.goals[1].team, 0);
}
