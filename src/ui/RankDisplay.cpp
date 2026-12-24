#include "core/config/Config.hpp"
#include "core/game/PlaylistMetadata.hpp"
#include "core/state/LiveMatchSnapshot.hpp"
#include "ui/UiState.hpp"

void UiPresentation::UpdateRankCategories(const ConfigData& config, const LiveMatchSnapshot& match) {
    const auto previousGraph = graphMmrCategory;
    if (!m_rankCategoriesInitialized) {
        if (!m_rosterOverride) rosterMmrCategory = StringToMmrCategory(config.mmr_category);
        if (!m_graphOverride) graphMmrCategory = StringToMmrCategory(config.graph_mmr_category);
        m_rankCategoriesInitialized = true;
    }

    if (!config.graph_follow_current_playlist) {
        m_graphOverride.reset();
        graphMmrCategory = StringToMmrCategory(config.graph_mmr_category);
    }

    const auto matchCategory = PlaylistMetadata::Category(match.playlistId);
    const bool followsMatch = match.inMatch && !match.inReplay && !match.nonLiveReplayActive && !match.spectating &&
                              matchCategory != MmrCategory::Best && (config.show_extra_playlists || !IsExtraMmrCategory(matchCategory));
    if (followsMatch) {
        if (config.auto_switch_mmr_category && m_rosterOverride != match.activeMatchGeneration) rosterMmrCategory = matchCategory;
        if (config.graph_follow_current_playlist && m_graphOverride != match.activeMatchGeneration) graphMmrCategory = matchCategory;
        if (!match.inGoalReplay && !match.matchFinalized && !match.lastPodiumMs) m_lastPlayedCategory = matchCategory;
    }
    if (!config.show_extra_playlists && m_lastPlayedCategory && IsExtraMmrCategory(*m_lastPlayedCategory))
        m_lastPlayedCategory.reset();
    rankProgressMmrCategory = config.rank_progress_follow_current_playlist
                                  ? m_lastPlayedCategory.value_or(rosterMmrCategory)
                                  : StringToMmrCategory(config.rank_progress_mmr_category);

    if (!config.show_extra_playlists) {
        if (IsExtraMmrCategory(rosterMmrCategory)) rosterMmrCategory = MmrCategory::Best;
        if (IsExtraMmrCategory(graphMmrCategory)) graphMmrCategory = MmrCategory::TwoVTwo;
        if (IsExtraMmrCategory(rankProgressMmrCategory)) rankProgressMmrCategory = MmrCategory::TwoVTwo;
    }
    if (graphMmrCategory == MmrCategory::Best) graphMmrCategory = MmrCategory::TwoVTwo;
    if (graphMmrCategory != previousGraph) graphOffset = 0;
}

void UiPresentation::SelectRosterCategory(MmrCategory category, uint64_t matchGeneration) {
    rosterMmrCategory = category;
    m_rosterOverride = matchGeneration;
    m_lastPlayedCategory.reset();
}

void UiPresentation::SelectGraphCategory(MmrCategory category, uint64_t matchGeneration) {
    graphMmrCategory = category;
    m_graphOverride = matchGeneration;
    graphOffset = 0;
}
