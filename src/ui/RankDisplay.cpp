#include "core/config/Config.hpp"
#include "core/game/PlaylistMetadata.hpp"
#include "core/state/LiveMatchSnapshot.hpp"
#include "core/state/SessionState.hpp"

void UIState::UpdateRankCategories(const ConfigData& config, const LiveMatchSnapshot& match) {
    const auto previousGraph = graphMmrCategory;
    if (!m_rankCategoriesInitialized) {
        if (!m_rosterOverride) rosterMmrCategory = StringToMmrCategory(config.mmr_category);
        if (!m_graphOverride) graphMmrCategory = StringToMmrCategory(config.graph_mmr_category);
        rankProgressMmrCategory = StringToMmrCategory(config.rank_progress_mmr_category);
        m_rankCategoriesInitialized = true;
    }

    if (!config.graph_follow_current_playlist) {
        m_graphOverride.reset();
        graphMmrCategory = StringToMmrCategory(config.graph_mmr_category);
    }
    if (!config.rank_progress_follow_current_playlist) {
        rankProgressMmrCategory = StringToMmrCategory(config.rank_progress_mmr_category);
    }

    if (match.inMatch && !match.inReplay && !match.nonLiveReplayActive && !match.spectating) {
        const auto category = PlaylistMetadata::Category(match.playlistId);
        if (category != MmrCategory::Best && (config.show_extra_playlists || !IsExtraMmrCategory(category))) {
            if (config.auto_switch_mmr_category && m_rosterOverride != match.activeMatchGeneration) rosterMmrCategory = category;
            if (config.graph_follow_current_playlist && m_graphOverride != match.activeMatchGeneration) graphMmrCategory = category;
            if (config.rank_progress_follow_current_playlist) rankProgressMmrCategory = category;
        }
    }

    if (!config.show_extra_playlists) {
        if (IsExtraMmrCategory(rosterMmrCategory)) rosterMmrCategory = MmrCategory::Best;
        if (IsExtraMmrCategory(graphMmrCategory)) graphMmrCategory = MmrCategory::TwoVTwo;
        if (IsExtraMmrCategory(rankProgressMmrCategory)) rankProgressMmrCategory = MmrCategory::TwoVTwo;
    }
    if (graphMmrCategory == MmrCategory::Best) graphMmrCategory = MmrCategory::TwoVTwo;
    if (graphMmrCategory != previousGraph) graphOffset.store(0);
}

void UIState::SelectRosterCategory(MmrCategory category, uint64_t matchGeneration) {
    rosterMmrCategory = category;
    m_rosterOverride = matchGeneration;
}

void UIState::SelectGraphCategory(MmrCategory category, uint64_t matchGeneration) {
    graphMmrCategory = category;
    m_graphOverride = matchGeneration;
    graphOffset.store(0);
}
