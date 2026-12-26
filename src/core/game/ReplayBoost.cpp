#include "core/game/ReplayBoost.hpp"

#include <nlohmann/json.hpp>

#include <memory>

extern "C" {
char* omni_replay_analyze_boost(const unsigned char* data, size_t len);
char* omni_replay_match_guid(const unsigned char* data, size_t len);
void omni_replay_free(char* ptr);
}

namespace {
    using RustJson = std::unique_ptr<char, decltype(&omni_replay_free)>;

    std::optional<nlohmann::json> ParseResult(const char* text, std::string& error) {
        if (!text) {
            error = "Replay analysis returned nothing";
            return std::nullopt;
        }
        auto j = nlohmann::json::parse(text, nullptr, false);
        if (!j.is_object()) {
            error = "Unreadable replay analysis";
            return std::nullopt;
        }
        if (const auto it = j.find("error"); it != j.end()) {
            error = it->is_string() ? it->get<std::string>() : "Replay analysis failed";
            return std::nullopt;
        }
        return j;
    }

    std::vector<int> Counts(const nlohmann::json& player, const char* key, size_t size) {
        const auto it = player.find(key);
        if (it == player.end() || !it->is_array() || it->size() != size) return {};
        std::vector<int> out;
        out.reserve(size);
        for (const auto& n : *it) {
            if (!n.is_number_integer()) return {};
            out.push_back(n.get<int>());
        }
        return out;
    }
}

std::optional<ReplayBoostReport> ParseReplayBoostJson(const std::string& text, std::string& error) {
    const auto j = ParseResult(text.c_str(), error);
    if (!j) return std::nullopt;
    ReplayBoostReport report;
    report.matchGuid = j->value("match_guid", "");
    for (const auto& row : j->value("pads", nlohmann::json::array())) {
        if (!row.is_array() || row.size() != 3 || !row[0].is_number() || !row[1].is_number() || !row[2].is_number()) {
            report.pads.clear();
            break;
        }
        report.pads.push_back({row[0].get<float>(), row[1].get<float>(), row[2].get<int>() != 0});
    }
    for (const auto& p : j->value("players", nlohmann::json::array())) {
        if (!p.is_object()) continue;
        report.players.push_back({p.value("name", ""), p.value("team", -1), p.value("platform", ""), p.value("id", ""),
                                  p.value("big", 0), p.value("small", 0), p.value("stolen_big", 0), p.value("stolen_small", 0),
                                  Counts(p, "pad_taken", report.pads.size()), ReplayPositioningFromJson(p), ReplayPlaysFromJson(p)});
    }
    if (report.players.empty()) {
        error = "Replay has no player data";
        return std::nullopt;
    }
    return report;
}

std::optional<ReplayBoostReport> AnalyzeReplayBoost(std::span<const unsigned char> replay, std::string& error) {
    const RustJson json(omni_replay_analyze_boost(replay.data(), replay.size()), omni_replay_free);
    if (!json) {
        error = "Replay analysis returned nothing";
        return std::nullopt;
    }
    return ParseReplayBoostJson(json.get(), error);
}

std::optional<std::string> ReadReplayMatchGuid(std::span<const unsigned char> replay, std::string& error) {
    const RustJson json(omni_replay_match_guid(replay.data(), replay.size()), omni_replay_free);
    const auto j = ParseResult(json.get(), error);
    if (!j) return std::nullopt;
    return j->value("match_guid", "");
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
    const bool hasMap = !report.pads.empty();
    for (auto& player : analytics.players) {
        const auto* r = Match(player, report);
        if (!r) continue;
        bool changed = false;
        if (player.car) {
            auto& car = *player.car;
            car.padsFromPickupEvents = true;
            car.bigPads = r->bigPads;
            car.smallPads = r->smallPads;
            car.stolenBigPads = r->stolenBigPads;
            car.stolenSmallPads = r->stolenSmallPads;
            changed = true;
        }
        if (hasMap && !r->padsTaken.empty()) {
            player.padsTaken = r->padsTaken;
            changed = true;
        }
        if (r->positioning) {
            player.positioning = r->positioning;
            changed = true;
        }
        if (r->plays) {
            player.plays = r->plays;
            changed = true;
        }
        applied += changed;
    }
    if (hasMap && applied > 0) analytics.boostPads = report.pads;
    return applied;
}
