#include "core/game/ReplayBoost.hpp"

#include <nlohmann/json.hpp>

#include <memory>
#include <string_view>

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
        auto& player = report.players.emplace_back(
            p.value("name", ""), p.value("team", -1), p.value("platform", ""), p.value("id", ""),
            p.value("big", 0), p.value("small", 0), p.value("stolen_big", 0), p.value("stolen_small", 0),
            Counts(p, "pad_taken", report.pads.size()), ReplayPositioningFromJson(p), ReplayPlaysFromJson(p));
        if (const auto it = p.find("inferred"); it != p.end() && it->is_number_integer())
            player.inferredPickups = it->get<int>();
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
    bool SameAccount(std::string_view primaryId, const ReplayBoostPlayer& row) {
        if (row.platform.empty() || row.accountId.empty() || !primaryId.starts_with(row.platform)) return false;
        primaryId.remove_prefix(row.platform.size());
        if (!primaryId.starts_with('|')) return false;
        primaryId.remove_prefix(1);
        return primaryId.substr(0, primaryId.find('|')) == row.accountId;
    }

    struct Candidate {
        size_t index = 0;
        int count = 0;
        bool exact = false;
    };

    // Reserve even ambiguous account IDs so a name match cannot claim one of their rows.
    std::vector<Candidate> Candidates(const MatchAnalytics& analytics, const ReplayBoostReport& report) {
        std::vector<Candidate> live(analytics.players.size()), replay(report.players.size());
        for (bool exact : {true, false}) {
            for (size_t i = 0; i < live.size(); ++i) {
                if (!exact && live[i].exact) continue;
                const auto& player = analytics.players[i];
                for (size_t j = 0; j < replay.size(); ++j) {
                    const auto& row = report.players[j];
                    if (exact) {
                        if (!SameAccount(player.primaryId, row)) continue;
                    } else if (replay[j].exact || row.team < 0 || row.team != player.team || row.name.empty() || row.name != player.name) {
                        continue;
                    }
                    live[i] = {j, live[i].count + 1, exact};
                    replay[j] = {i, replay[j].count + 1, exact};
                }
            }
        }
        for (auto& candidate : live)
            if (candidate.count == 1 && replay[candidate.index].count != 1) candidate.count = 0;
        return live;
    }

    bool ClearReplay(PlayerAnalytics& player) {
        if (player.padsTaken.empty() && !player.replayPickups && !player.positioning && !player.plays) return false;
        player.padsTaken.clear();
        player.replayPickups.reset();
        player.inferredPickups.reset();
        player.positioning.reset();
        player.plays.reset();
        if (player.car && player.car->padsFromPickupEvents) {
            auto& car = *player.car;
            car.padsFromPickupEvents = false;
            car.padsUnavailable = true;
            car.bigPads = car.smallPads = car.stolenBigPads = car.stolenSmallPads = 0;
        }
        return true;
    }
}

int ApplyReplayBoost(MatchAnalytics& analytics, const ReplayBoostReport& report) {
    int applied = 0;
    const auto matches = Candidates(analytics, report);
    bool mapped = false;
    for (size_t i = 0; i < matches.size(); ++i) {
        auto& player = analytics.players[i];
        if (matches[i].count != 1) {
            applied += ClearReplay(player);
            continue;
        }
        const auto& row = report.players[matches[i].index];
        if (player.car) {
            auto& car = *player.car;
            car.padsFromPickupEvents = true;
            car.padsUnavailable = false;
            car.bigPads = row.bigPads;
            car.smallPads = row.smallPads;
            car.stolenBigPads = row.stolenBigPads;
            car.stolenSmallPads = row.stolenSmallPads;
        }
        const bool hasMap = !report.pads.empty() && row.padsTaken.size() == report.pads.size();
        if (hasMap) {
            player.padsTaken = row.padsTaken;
            mapped = true;
        } else {
            player.padsTaken.clear();
        }
        const int total = row.bigPads + row.smallPads;
        if (player.car || hasMap || row.inferredPickups || total > 0)
            player.replayPickups = total;
        else
            player.replayPickups.reset();
        player.inferredPickups = row.inferredPickups;
        player.positioning = row.positioning;
        player.plays = row.plays;
        if (player.replayPickups || player.positioning || player.plays) ++applied;
    }
    if (mapped)
        analytics.boostPads = report.pads;
    else
        analytics.boostPads.clear();
    return applied;
}
