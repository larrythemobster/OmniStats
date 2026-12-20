#pragma once

#include "core/game/MatchAnalytics.hpp"

#include <optional>
#include <span>
#include <string>
#include <vector>

// Exact boost pad pickups read from a saved .replay file.
struct ReplayBoostPlayer {
    std::string name;
    int team = -1;
    // Stats API platform name ("Epic", "Steam", "XboxOne", "PS4", "Switch") and account ID.
    std::string platform;
    std::string accountId;
    int bigPads = 0;
    int smallPads = 0;
    int stolenBigPads = 0;
    int stolenSmallPads = 0;
    // Per entry of ReplayBoostReport::pads.
    std::vector<int> padsTaken;
};

struct ReplayBoostReport {
    std::string matchGuid;
    std::vector<BoostPad> pads;
    std::vector<ReplayBoostPlayer> players;
};

// Bumped when replay analysis gains new outputs, so saved replays are analyzed again.
inline constexpr int kReplayAnalysisVersion = 2;

std::optional<ReplayBoostReport> AnalyzeReplayBoost(std::span<const unsigned char> replay, std::string& error);
std::optional<ReplayBoostReport> ParseReplayBoostJson(const std::string& json, std::string& error);
// Reads only the replay header.
std::optional<std::string> ReadReplayMatchGuid(std::span<const unsigned char> replay, std::string& error);

// Replaces estimated pad counts for players with car telemetry and stores the pad map for every
// matched player. Returns how many players changed.
int ApplyReplayBoost(MatchAnalytics& analytics, const ReplayBoostReport& report);
