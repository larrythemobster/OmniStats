#pragma once

#include "core/game/RankProgress.hpp"

namespace RankTiers {
    std::span<const RankProgress::Threshold> RankThresholdsForPlaylist(std::string_view playlist);
    std::string GetRankTierForPlaylistMmr(std::string_view playlist, int mmr);
    std::string GetTournamentTierForMmr(int mmr);
    std::string RankTierName(int tier, int division);
    // season reward levels run from 0 (none) to 8
    std::string_view SeasonRewardName(int level);
}
