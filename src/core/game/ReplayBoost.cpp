#include "core/game/ReplayBoost.hpp"

#include <nlohmann/json.hpp>

#include <memory>

extern "C" {
char* omni_replay_analyze_boost(const unsigned char* data, size_t len);
void omni_replay_free(char* ptr);
}

std::optional<ReplayBoostReport> ParseReplayBoostJson(const std::string& text, std::string& error) {
    const auto j = nlohmann::json::parse(text, nullptr, false);
    if (!j.is_object()) {
        error = "Unreadable replay analysis";
        return std::nullopt;
    }
    if (const auto it = j.find("error"); it != j.end()) {
        error = it->is_string() ? it->get<std::string>() : "Replay analysis failed";
        return std::nullopt;
    }
    ReplayBoostReport report;
    report.matchGuid = j.value("match_guid", "");
    for (const auto& p : j.value("players", nlohmann::json::array())) {
        if (!p.is_object()) continue;
        report.players.push_back({p.value("name", ""), p.value("team", -1), p.value("platform", ""), p.value("id", ""),
                                  p.value("big", 0), p.value("small", 0), p.value("stolen_big", 0), p.value("stolen_small", 0)});
    }
    return report;
}

std::optional<ReplayBoostReport> AnalyzeReplayBoost(std::span<const unsigned char> replay, std::string& error) {
    const std::unique_ptr<char, decltype(&omni_replay_free)> json(omni_replay_analyze_boost(replay.data(), replay.size()), omni_replay_free);
    if (!json) {
        error = "Replay analysis returned nothing";
        return std::nullopt;
    }
    return ParseReplayBoostJson(json.get(), error);
}

namespace {
    const ReplayBoostPlayer* Match(const PlayerAnalytics& player, const ReplayBoostReport& report) {
        for (const auto& r : report.players) {
            if (!r.platform.empty() && !r.accountId.empty() && player.primaryId.starts_with(r.platform + "|" + r.accountId + "|"))
                return &r;
        }
        // Platform IDs can be missing or hashed; the in-game name and team identify the player within one match.
        const ReplayBoostPlayer* found = nullptr;
        for (const auto& r : report.players) {
            if (r.name.empty() || r.name != player.name || r.team != player.team) continue;
            if (found) return nullptr;
            found = &r;
        }
        return found;
    }
}

int ApplyReplayBoost(MatchAnalytics& analytics, const ReplayBoostReport& report) {
    int applied = 0;
    for (auto& player : analytics.players) {
        if (!player.car) continue;
        const auto* r = Match(player, report);
        if (!r) continue;
        auto& car = *player.car;
        car.padsFromPickupEvents = true;
        car.bigPads = r->bigPads;
        car.smallPads = r->smallPads;
        car.stolenBigPads = r->stolenBigPads;
        car.stolenSmallPads = r->stolenSmallPads;
        ++applied;
    }
    return applied;
}
