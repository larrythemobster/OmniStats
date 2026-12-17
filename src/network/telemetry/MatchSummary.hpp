#pragma once

#include <nlohmann/json.hpp>

#include <optional>
#include <string>
#include <string_view>

struct CarTelemetry;
struct MatchSaveSnapshot;

// Opt-in match summary (contract v1): aggregate numbers only, no names or other players' IDs.
namespace MatchSummary {
    // Ranked 1v1, 2v2 and 3v3; the server rejects a whole batch that contains an unknown playlist.
    bool SupportedPlaylist(int playlistId);
    std::string RankGroup(std::string_view tier);
    std::string MatchId(std::string_view matchGuid);
    void AddPads(nlohmann::json& summary, const CarTelemetry& car);
    std::optional<nlohmann::json> Build(const MatchSaveSnapshot& match);
}
