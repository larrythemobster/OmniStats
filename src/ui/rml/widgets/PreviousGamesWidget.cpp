#include "ui/rml/controller/RmlLiveModel.hpp"

#include <algorithm>
#include <utility>

#include "ui/rml/controller/RatingCellFormat.hpp"
#include "ui/rml/controller/RmlRenderSnapshot.hpp"
#include "ui/rml/controller/RmlUiHelpers.hpp"

bool RmlLiveModel::RefreshPreviousGames(const RmlRenderSnapshot& snapshot, int configuredLimit, uint64_t historyVersion) {
    const int limit = std::clamp(configuredLimit, 10, kPreviousGamesMaxLimit);
    const PreviousGamesInput input{snapshot.recentMatchesRevision, historyVersion, limit};
    if (m_lastPreviousGamesInput == input) return false;
    m_lastPreviousGamesInput = input;

    PreviousGamesViewModel next;
    if (!snapshot.recentSavedMatchesLoaded) {
        next.empty_text = "Loading saved match history...";
    } else if (snapshot.recentSavedMatches.empty()) {
        next.empty_text = "No saved games in local history.";
    } else {
        const auto count = std::min(static_cast<size_t>(limit), snapshot.recentSavedMatches.size());
        next.cards.reserve(count);
        for (size_t i = 0; i < count; ++i) {
            const auto& match = snapshot.recentSavedMatches[i];
            auto& card = next.cards.emplace_back();
            card.css_class = "match-row match-data ";
            card.css_class += match.pendingTrackerConfirmation ? "match-pending" : match.win ? "match-win"
                                                                                             : "match-loss";
            card.css_class += i % 2 == 0 ? " match-even" : " match-odd";
            card.action = "history-open";
            if (match.matchId > 0) card.match_id = std::to_string(match.matchId);
            card.guid = RmlUiDetail::SanitizeRmlText(match.matchGuid);
            card.playlist = match.ranked ? "R " : "C ";
            if (match.mode.empty())
                card.playlist += "Unknown";
            else
                card.playlist += RmlUiDetail::SanitizeRmlText(match.mode);
            // The last observed score can precede a confirmed result, including a forfeit.
            const bool scoreMatchesResult = match.win ? match.ourScore > match.theirScore : match.ourScore < match.theirScore;
            if (match.pendingTrackerConfirmation) {
                card.score = "Pending";
                card.last_score = match.hasScore ? "Last score " + std::to_string(match.ourScore) + '-' + std::to_string(match.theirScore)
                                                 : "No score recorded";
            } else if (!match.hasScore || !scoreMatchesResult) {
                card.score = match.win ? "Win" : "Loss";
            } else {
                card.score = match.win ? "W " : "L ";
                card.score += std::to_string(match.ourScore) + '-' + std::to_string(match.theirScore);
            }
            const auto status = match.mmrStatus == HistoryRatingStatus::Legacy ? HistoryRatingStatus::Legacy : match.mmrEstimated ? HistoryRatingStatus::Estimated
                                                                                                                                  : HistoryRatingStatus::Unknown;
            auto rating = RmlUiDetail::FormatRatingCell(RmlUiDetail::RatingCellStyle::Recent,
                                                        match.mmr > 0 ? std::optional{match.mmr} : std::nullopt, status,
                                                        match.mmrDelta, match.mmrDeltaStatus, match.pendingTrackerConfirmation);
            card.rating = std::move(rating.text);
            card.legacy.present = rating.legacy;
            card.time = RmlUiDetail::FormatClock(match.endedAtUnix);
        }
    }
    if (next == m_previousGames) return false;
    if (!m_previousGames.cards.empty() && !m_previousGames.cards.front().guid.empty()) {
        constexpr std::ptrdiff_t kMaxNew = 3;
        const auto old = std::ranges::find(next.cards, m_previousGames.cards.front().guid, &PreviousGameCard::guid);
        const auto added = old - next.cards.begin();
        if (old != next.cards.end() && added > 0) m_newGames = added <= kMaxNew ? static_cast<int>(added) : 0;
    }
    m_previousGames = std::move(next);
    Dirty("previous_games");
    return true;
}
