#include "ui/rml/RmlUiPch.hpp"
#include "utils/DisplayText.hpp"
#include "core/game/PlaylistMetadata.hpp"
#include "core/game/RankTiers.hpp"
#include "ui/Formatting.hpp"
#include "ui/rml/controller/RmlUiController.hpp"

using namespace RmlUiDetail;

RmlLiveModel::LobbyRanksViewModel RmlLiveModel::BuildLobbyRanks(const RmlRenderSnapshot& snap, const ConfigData& config,
                                                                bool ranksOn) {
    LobbyRanksViewModel view;
    std::array<const PlaylistMetadata::RatingMode*, PlaylistMetadata::kRatingModes.size()> columns{};
    size_t columnCount = 0;
    for (const auto& pl : PlaylistMetadata::kRatingModes) {
        if (!config.ShowsLobbyRankColumn(pl)) continue;
        columns[columnCount++] = &pl;
        view.columns.push_back({std::string(pl.lobbyLabel)});
    }
    std::vector<const PlayerData*> players;
    players.reserve(snap.live->roster.size());
    for (const auto& [_, p] : snap.live->roster)
        players.push_back(&p);
    std::sort(players.begin(), players.end(), [](const PlayerData* a, const PlayerData* b) {
        if (a->team != b->team) return a->team < b->team;
        const auto mmr = [](const PlayerData* p) {
            const auto it = p->playlists.find("2v2");
            return it == p->playlists.end() ? p->mmr : it->second;
        };
        const int ma = mmr(a), mb = mmr(b);
        if (ma != mb) return ma > mb;
        return a->name < b->name;
    });
    view.rows.reserve(players.size());
    for (const auto* p : players) {
        auto& row = view.rows.emplace_back();
        row.name = SanitizeRmlText(p->name);
        row.self = p->primaryId == snap.myPrimaryId;
        if (const auto pos = p->primaryId.find('|'); pos != std::string::npos && pos > 0) {
            const auto platform = p->primaryId.substr(0, pos);
            const auto kind = PlatformKindFor(platform);
            row.platform = SanitizeRmlText(PlatformDisplayName(kind, platform));
            row.platform_class = "label " + std::string(PlatformClass(kind));
        }
        row.cells.reserve(columnCount);
        for (size_t index = 0; index < columnCount; ++index) {
            const auto& pl = *columns[index];
            auto& cell = row.cells.emplace_back();
            const auto ratingIt = p->playlists.find(pl.key);
            const int mmr = ratingIt == p->playlists.end() ? 0 : ratingIt->second;
            const auto tierIt = p->playlistTiers.find(pl.key);
            std::string tier = tierIt == p->playlistTiers.end() ? "Unranked" : tierIt->second;
            const bool casual = std::string_view(pl.key) == "casual";
            if (!casual && (tier.empty() || tier == "Unranked") && mmr > 0)
                tier = RankTiers::GetRankTierForPlaylistMmr(pl.key, mmr);
            cell.color = CssColor(Format::RankColor(tier));
            if (mmr <= 0) {
                if (ranksOn) {
                    cell.placeholder = p->fetched ? DisplayText::kNoValue : "...";
                    if (!p->fetched)
                        cell.tooltip = "Fetching rank...";
                    else if (p->fetchFailed)
                        cell.tooltip = "Couldn't load rank";
                }
                continue;
            }
            cell.rating = std::to_string(mmr);
            const bool ranked = !tier.empty() && tier != "Unranked";
            if (!casual && ranked) cell.rank = SanitizeRmlText(Format::AbbreviateRank(tier));
            cell.tooltip = casual ? "Casual" : ranked ? SanitizeRmlText(Format::RankTier(tier, config.use_roman_numerals))
                                                      : "Unranked";
            cell.tooltip += " · MMR " + cell.rating;
            if (const auto matches = p->playlistMatches.find(pl.key); matches != p->playlistMatches.end() && matches->second > 0) {
                const auto count = std::to_string(matches->second);
                cell.matches = "(" + count + ")";
                cell.tooltip += " · " + count + " games this season";
            }
        }
    }

    // Columns stay put while ranks load, then playlists nobody has a rating in drop out.
    if (std::ranges::all_of(players, [](const PlayerData* p) { return p->fetched; })) {
        const auto rated = [&](size_t index) {
            return std::ranges::any_of(view.rows, [&](const auto& row) { return !row.cells[index].rating.empty(); });
        };
        std::vector<size_t> empty;
        for (size_t index = columnCount; index-- > 0;)
            if (!rated(index)) empty.push_back(index);
        if (empty.size() < columnCount) {
            for (const size_t index : empty) {
                view.columns.erase(view.columns.begin() + index);
                for (auto& row : view.rows)
                    row.cells.erase(row.cells.begin() + index);
            }
        }
    }
    return view;
}
