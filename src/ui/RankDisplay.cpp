#include "core/config/Config.hpp"
#include "core/game/PlaylistMetadata.hpp"
#include "core/state/LiveMatchSnapshot.hpp"
#include "ui/UiState.hpp"

void UiPresentation::UpdateRankCategories(const ConfigData& config, const LiveMatchSnapshot& match) {
    const auto previousGraph = graphMmrCategory;
    if (!m_selectedRoster) m_selectedRoster = StringToMmrCategory(config.mmr_category);
    if (!config.graph_follow_current_playlist) m_graphOverride.reset();
    if (!m_selectedGraph || !config.graph_follow_current_playlist)
        m_selectedGraph = StringToMmrCategory(config.graph_mmr_category);

    const auto matchCategory = PlaylistMetadata::Category(match.playlistId);
    const bool followsMatch = match.inMatch && !match.inReplay && !match.nonLiveReplayActive && !match.spectating &&
                              matchCategory != MmrCategory::Best && (config.show_extra_playlists || !IsExtraMmrCategory(matchCategory));
    if (followsMatch) {
        if (config.auto_switch_mmr_category && m_rosterOverride != match.activeMatchGeneration) m_selectedRoster = matchCategory;
        if (config.graph_follow_current_playlist && m_graphOverride != match.activeMatchGeneration) m_selectedGraph = matchCategory;
        if (!match.inGoalReplay && !match.matchFinalized && !match.lastPodiumMs) m_lastPlayedCategory = matchCategory;
    }
    rosterMmrCategory = config.VisibleMmrCategory(*m_selectedRoster, MmrCategory::Best);
    graphMmrCategory = config.VisibleMmrCategory(*m_selectedGraph, MmrCategory::TwoVTwo);
    const auto progress = config.rank_progress_follow_current_playlist
                              ? config.VisibleMmrCategory(m_lastPlayedCategory.value_or(*m_selectedRoster), *m_selectedRoster)
                              : StringToMmrCategory(config.rank_progress_mmr_category);
    rankProgressMmrCategory = config.VisibleMmrCategory(progress, MmrCategory::TwoVTwo);
    if (graphMmrCategory == MmrCategory::Best) graphMmrCategory = MmrCategory::TwoVTwo;
    if (graphMmrCategory != previousGraph) graphOffset = 0;
}

void UiPresentation::SelectRosterCategory(MmrCategory category, uint64_t matchGeneration) {
    m_selectedRoster = category;
    rosterMmrCategory = category;
    m_rosterOverride = matchGeneration;
    m_lastPlayedCategory.reset();
}

void UiPresentation::SelectGraphCategory(MmrCategory category, uint64_t matchGeneration) {
    m_selectedGraph = category;
    graphMmrCategory = category;
    m_graphOverride = matchGeneration;
    graphOffset = 0;
}
