#pragma once

#include <array>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include <nlohmann/json_fwd.hpp>

// Field coordinates follow the Stats API: blue (team 0) defends negative Y.
// Speeds are stored in km/h; distances in Unreal units (uu).
struct FieldPoint {
    float x = 0.0f;
    float y = 0.0f;
    float z = 0.0f;
};

// Car-state aggregates. During live play Rocket League streams car state only for
// players on your team; opponents' cars are visible only during goal replays.
struct CarTelemetry {
    static constexpr int MinSampleSeconds = 60;
    float sampledSeconds = 0.0f;
    float distance = 0.0f;
    float maxSpeed = 0.0f;
    float slowSeconds = 0.0f;
    float boostSpeedSeconds = 0.0f;
    float supersonicSeconds = 0.0f;
    float groundSeconds = 0.0f;
    float airSeconds = 0.0f;
    float wallSeconds = 0.0f;
    float powerslideSeconds = 0.0f;
    int powerslideCount = 0;
    float boostingSeconds = 0.0f;
    float boostIntegral = 0.0f;
    float zeroBoostSeconds = 0.0f;
    float fullBoostSeconds = 0.0f;
    // [0,25), [25,50), [50,75), [75,100]
    std::array<float, 4> boostBandSeconds{};
    int boostUsed = 0;
    int boostCollected = 0;
    int bigPads = 0;
    int smallPads = 0;
    int stolenBigPads = 0;
    int stolenSmallPads = 0;
    // Replay pickup counters can include inferred pickups.
    bool padsFromPickupEvents = false;
    // A prior replay match overwrote the live counts and could not be verified.
    bool padsUnavailable = false;
    float demolishedSeconds = 0.0f;

    float AverageSpeed() const;       // km/h
    float AverageBoost() const;       // 0-100
    float BoostPerMinute() const;     // boost used per minute of sampled play
    float Share(float seconds) const; // fraction of sampled time
};

// Whole-match positioning and rotation for one player, read from a saved replay (subtr-actor
// "positioning" and "rotation" modules). Seconds are active play; distances are uu.
struct ReplayPositioning {
    float trackedSeconds = 0.0f;
    // Absent in 1v1 or when no teammate was tracked.
    std::optional<float> avgTeammateDistance;
    float avgBallDistance = 0.0f;
    float mostBackSeconds = 0.0f;
    float mostForwardSeconds = 0.0f;
    float midRoleSeconds = 0.0f;
    // Thirds relative to the player's own goal.
    std::array<float, 3> thirdSeconds{};
    float behindBallSeconds = 0.0f;
    float levelWithBallSeconds = 0.0f;
    float inFrontOfBallSeconds = 0.0f;
    float shadowDefenseSeconds = 0.0f;
    float closestToBallTeamSeconds = 0.0f;
    float rotationSeconds = 0.0f;
    float firstManSeconds = 0.0f;
    float secondManSeconds = 0.0f;
    float thirdManSeconds = 0.0f;
    float ambiguousRoleSeconds = 0.0f;
    int becameFirstManCount = 0;
};

struct ReplayKickoff {
    // subtr-actor labels, e.g. "diagonal", "speed_flip", "win".
    std::string spawn, approach, outcome;
};

// Where a play sits in its replay. `frame` starts a few seconds before it; the clock is the play itself.
struct ReplayClock {
    int frame = 0, seconds = 0;
    bool overtime = false;
    bool operator==(const ReplayClock&) const = default;
};

struct ReplayMoment {
    // "whiff", "commit_missed", "commit_touched" or "commit_both_missed".
    std::string kind;
    ReplayClock at;
    bool whiff = false;
};

// Raw field uu at the scorer's last touch or the goal. Team 0 defends negative y.
struct ReplayConceded {
    float seconds = 0.0f;
    float x = 0.0f, y = 0.0f, ballX = 0.0f, ballY = 0.0f;
    std::optional<bool> lastBack;
    bool aheadOfBall = false;
    std::optional<bool> teamAhead;
    std::optional<float> boost;
    std::optional<ReplayClock> at;
    // Older analyses did not distinguish the two snapshots.
    std::optional<bool> atGoal;
};

// Plays detected in a saved replay. An empty field was not measured, which differs from zero.
struct ReplayPlays {
    std::optional<int> whiffs, beatenToBall, doubleCommits;
    std::optional<int> fiftyWins, fiftyLosses, fiftyNeutral;
    std::optional<int> speedFlips, halfFlips, wavedashes, flicks, flipResets, airDribbles, ceilingShots;
    std::optional<std::vector<ReplayKickoff>> kickoffs;
    std::optional<std::vector<ReplayConceded>> goalsAgainst;
    std::vector<ReplayMoment> moments;
};

struct PlayerAnalytics {
    std::string primaryId;
    std::string name;
    int team = -1;
    int hits = 0;
    int aerialHits = 0;
    int highAerialHits = 0;
    int hardHits = 0;
    int firstTouches = 0;
    // Defensive, neutral, offensive third relative to the player's team.
    std::array<int, 3> hitsByThird{};
    float hitSpeedSum = 0.0f;
    float maxHitSpeed = 0.0f;
    int demosInflicted = 0;
    int demosTaken = 0;
    // Every StatfeedEvent EventName the game emitted for this player.
    std::unordered_map<std::string, int> statEvents;
    std::optional<CarTelemetry> car;
    // Per entry of MatchAnalytics::boostPads; empty unless a saved replay was analyzed.
    std::vector<int> padsTaken;
    // Empty unless a saved replay was analyzed.
    std::optional<ReplayPositioning> positioning;
    std::optional<ReplayPlays> plays;
    // Total includes reported pickups without a map location.
    std::optional<int> replayPickups, inferredPickups;

    float AverageHitSpeed() const;
    int StatEvent(const std::string& eventName) const;
};

struct GoalRecord {
    float playSeconds = 0.0f;
    std::optional<float> clockSeconds;
    bool overtime = false;
    int team = -1;
    std::string scorerId;
    std::string scorerName;
    std::string assisterId;
    std::string assisterName;
    std::optional<float> goalSpeed;
    std::optional<float> lastTouchSpeed;
    std::optional<FieldPoint> location;
    // Length of the round the goal ended (Stats API GoalTime).
    std::optional<float> roundSeconds;
    std::array<int, 2> scoreAfter{};
};

struct HitRecord {
    float playSeconds = 0.0f;
    std::string playerId;
    int team = -1;
    FieldPoint location;
    float speed = 0.0f;
};

struct KickoffRecord {
    float playSeconds = 0.0f;
    std::string firstTouchId;
    int firstTouchTeam = -1;
    std::optional<float> firstTouchSeconds;
    // Team with possession (last touch) three seconds of play after kickoff.
    int possessionTeam = -1;
    // Team that scored within ten seconds of play after kickoff, if any.
    int goalTeam = -1;

    struct Toucher {
        std::string id;
        int team;
    };
    std::vector<Toucher> additionalFirstTouches;

    bool HasFirstTouchBy(const std::string& id) const;
    bool HasFirstTouchForTeam(int team) const;
};

struct KickoffStats {
    int firstTouches = 0, firstTouchesWon = 0;
    int possessions = 0, possessionsWon = 0;
    int goalsFor = 0, goalsAgainst = 0, goalsAfterLostPossession = 0;
};

// Possession accumulated over consecutive windows of active play.
struct PossessionWindow {
    float endPlaySeconds = 0.0f;
    std::array<float, 2> seconds{};
};

struct BoostPad {
    float x = 0.0f;
    float y = 0.0f;
    bool big = false;
};

struct PlayerDeparture {
    std::string primaryId;
    std::string name;
    int team = -1;
    float playSeconds = 0.0f;
    std::optional<float> clockSeconds;
};

struct MatchAnalytics {
    static constexpr int kFormatVersion = 1;
    static constexpr size_t kMaxHits = 2500;
    static constexpr float kPossessionWindowSeconds = 15.0f;

    int formatVersion = kFormatVersion;
    float playSeconds = 0.0f;
    std::array<float, 2> possessionSeconds{};
    float ballSpeedIntegral = 0.0f;
    float maxBallSpeed = 0.0f;
    int pauses = 0;
    float pausedSeconds = 0.0f;
    // Regulation clock when the match ended; > 0 without overtime means an early end (forfeit).
    std::optional<float> endClockSeconds;
    bool endedInOvertime = false;
    std::vector<PlayerAnalytics> players;
    std::vector<GoalRecord> goals;
    std::vector<HitRecord> hits;
    std::vector<KickoffRecord> kickoffs;
    std::vector<PossessionWindow> possessionTimeline;
    std::vector<PlayerDeparture> departures;
    // Arena pad layout read from the saved replay.
    std::vector<BoostPad> boostPads;

    bool Empty() const;
    bool EndedEarly() const;
    float AverageBallSpeed() const;
    float PossessionShare(int team) const;
    KickoffStats KickoffsFor(int team) const;
    const PlayerAnalytics* FindPlayer(const std::string& primaryId) const;
};

std::optional<ReplayPositioning> ReplayPositioningFromJson(const nlohmann::json& player);
std::optional<ReplayPlays> ReplayPlaysFromJson(const nlohmann::json& player);
nlohmann::json MatchAnalyticsToJson(const MatchAnalytics& analytics);
std::optional<MatchAnalytics> MatchAnalyticsFromJson(const nlohmann::json& json);

// The game repeats GoalScored with an empty scorer when the goal replay ends; that repeat carries
// the goal's real ImpactLocation and must not be counted as another goal.
bool IsGoalReplayEcho(const nlohmann::json& goalScored);

// Scoreline shape from one team's perspective, derived from GoalRecord order.
struct ScorelineSummary {
    int maxLead = 0;
    int maxDeficit = 0;
    bool comeback = false;  // won after trailing
    bool blownLead = false; // lost after leading
    bool overtime = false;
    bool lateWinner = false;      // decisive goal in the final 30 regulation seconds
    int goalsAfterKickoffFor = 0; // within 10 s of play after a kickoff
    int goalsAfterKickoffAgainst = 0;
    int lastMinuteGoalsFor = 0;
    int lastMinuteGoalsAgainst = 0;
};

ScorelineSummary AnalyzeScoreline(const MatchAnalytics& analytics, int myTeam, bool won);
