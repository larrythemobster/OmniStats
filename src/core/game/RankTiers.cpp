#include "core/game/RankTiers.hpp"

#include <iterator>

#include "core/game/MmrCategories.hpp"
#include "core/game/PlaylistRankThresholds.inl"

namespace {
    using RankThreshold = RankProgress::Threshold;

    constexpr std::array<RankThreshold, 85> MakeRankThresholds(const std::array<int, 85>& mmrs) {
        std::array<RankThreshold, 85> result{};
        for (size_t i = 0; i < mmrs.size(); ++i) {
            result[i] = {mmrs[i], kRankTierNames[1 + i / 4], i == 84 ? "" : kRankDivisionNames[i % 4]};
        }
        return result;
    }

    constexpr auto DoublesRankThresholds = MakeRankThresholds(DoublesMmrFloors);
    constexpr auto StandardRankThresholds = MakeRankThresholds(StandardMmrFloors);
    constexpr auto SoloDuelRankThresholds = MakeRankThresholds(SoloDuelMmrFloors);
    constexpr auto TournamentRankThresholds = MakeRankThresholds(TournamentMmrFloors);
    constexpr auto HoopsRankThresholds = MakeRankThresholds(HoopsMmrFloors);
    constexpr auto RumbleRankThresholds = MakeRankThresholds(RumbleMmrFloors);
    constexpr auto DropshotRankThresholds = MakeRankThresholds(DropshotMmrFloors);
    constexpr auto SnowdayRankThresholds = MakeRankThresholds(SnowdayMmrFloors);
    constexpr auto HeatseekerRankThresholds = MakeRankThresholds(HeatseekerMmrFloors);

    std::string LookupTierFromThresholds(std::span<const RankThreshold> table, int mmr) {
        if (mmr <= 0) return "Unranked";
        const RankThreshold* threshold = nullptr;
        for (const auto& entry : table) {
            if (mmr < entry.minMmr) break;
            threshold = &entry;
        }
        if (!threshold) return "Unranked";
        if (threshold->division[0] == '\0') return threshold->tier;
        return std::string(threshold->tier) + " " + threshold->division;
    }
} // namespace

std::string RankTiers::GetTournamentTierForMmr(int mmr) {
    if (mmr <= 0) return "Unranked";
    return LookupTierFromThresholds(TournamentRankThresholds, mmr);
}

std::span<const RankProgress::Threshold> RankTiers::RankThresholdsForPlaylist(std::string_view playlist) {
    switch (StringToMmrCategory(playlist)) {
    case MmrCategory::OneVOne:
        return SoloDuelRankThresholds;
    case MmrCategory::TwoVTwo:
        return DoublesRankThresholds;
    case MmrCategory::ThreeVThree:
        return StandardRankThresholds;
    case MmrCategory::Hoops:
        return HoopsRankThresholds;
    case MmrCategory::Rumble:
        return RumbleRankThresholds;
    case MmrCategory::Dropshot:
        return DropshotRankThresholds;
    case MmrCategory::SnowDay:
        return SnowdayRankThresholds;
    case MmrCategory::Heatseeker:
        return HeatseekerRankThresholds;
    case MmrCategory::Tourny:
        return TournamentRankThresholds;
    default:
        return {};
    }
}

std::string RankTiers::GetRankTierForPlaylistMmr(std::string_view playlist, int mmr) {
    if (mmr <= 0 || playlist == "casual") return "Unranked";
    const auto table = RankThresholdsForPlaylist(playlist);
    return table.empty() ? GetTournamentTierForMmr(mmr) : LookupTierFromThresholds(table, mmr);
}

std::string_view RankTiers::SeasonRewardName(int level) {
    static constexpr std::string_view names[] = {"None", "Bronze", "Silver", "Gold", "Platinum", "Diamond", "Champion", "Grand Champion", "Supersonic Legend"};
    return level >= 0 && level < static_cast<int>(std::size(names)) ? names[level] : names[0];
}

std::string RankTiers::RankTierName(int tier, int division) {
    if (tier < 0 || static_cast<size_t>(tier) >= kRankTierNames.size()) return "Unranked";
    std::string result = kRankTierNames[static_cast<size_t>(tier)];
    if (tier > 0 && tier < 22 && division >= 0 && division < 4) {
        result += ' ';
        result += kRankDivisionNames[static_cast<size_t>(division)];
    }
    return result;
}
