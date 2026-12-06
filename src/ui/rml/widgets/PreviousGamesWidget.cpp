#include "ui/rml/RmlUiPch.hpp"
#include "ui/rml/controller/RmlUiController.hpp"
#include <shobjidl.h>
#include <commdlg.h>

#include "core/config/AppVersion.hpp"
#include "utils/Storage.hpp"
#include "core/config/StatsApiConfig.hpp"
#include "database/DatabaseManager.hpp"
#include "network/ExternalUpdaterLauncher.hpp"
#include "network/mmr/MmrService.hpp"
#include "ui/Formatting.hpp"
#include "ui/window/KeyNames.hpp"
#include "ui/rml/backend/RmlInputWin32.hpp"
#include "ui/rml/widgets/RmlMmrGraphLines.hpp"

#include "ui/rml/controller/RmlUiHelpers.hpp"

using namespace RmlUiDetail;

std::string RenderPreviousGamesImpl(bool includeHeading, const RmlRenderSnapshot& snap, const ConfigData& config) {
    std::ostringstream out;
    const int configuredLimit = std::clamp(config.previous_games_limit, 10, kPreviousGamesMaxLimit);
    out << "<div class='row previous-games-header'>";
    if (includeHeading)
        out << "<div class='card-title grow'>PREVIOUS GAMES</div>";
    else
        out << "<div class='grow'></div>";
    out << "<div class='label'>last " << configuredLimit << " games</div>"
        << "<button class='ghost compact previous-games-view-all' data-action='history-open'>View all</button></div>";
    if (!snap.recentSavedMatchesLoaded) {
        out << "<div class='muted'>Loading saved match history...</div>";
    } else if (snap.recentSavedMatches.empty()) {
        out << "<div class='muted'>No saved games in local history.</div>";
    } else {
        out << "<div class='match-row match-header'>"
            << "<div class='match-mode'>PLAYLIST</div><div class='match-score'>SCORE</div>"
            << "<div class='match-mmr'>MMR</div><div class='match-time'>TIME</div></div>"
            << "<div class='previous-games-list'>";
        const int limit = std::min<int>(configuredLimit, static_cast<int>(snap.recentSavedMatches.size()));
        for (int i = 0; i < limit; ++i) {
            const auto& match = snap.recentSavedMatches[static_cast<size_t>(i)];
            const std::string playlist = std::string(match.ranked ? "R " : "C ") + (match.mode.empty() ? "Unknown" : match.mode);
            out << "<div class='match-row match-data " << (match.pendingTrackerConfirmation ? "match-pending" : match.win ? "match-win"
                                                                                                                          : "match-loss")
                << (i % 2 == 0 ? " match-even" : " match-odd") << "'";
            if (!match.pendingTrackerConfirmation) out << " data-action='history-open'";
            if (!match.pendingTrackerConfirmation && match.matchId > 0) out << " data-match-id='" << match.matchId << "'";
            if (!match.matchGuid.empty()) out << " data-match-guid='" << Escape(match.matchGuid) << "'";
            const bool legacy = !match.pendingTrackerConfirmation && match.mmrStatus == HistoryRatingStatus::Legacy && match.mmr > 0;
            const bool postEstimated = !legacy && match.mmrEstimated && match.mmr > 0;
            out << ">"
                << "<div class='match-mode'>" << Escape(playlist) << "</div>"
                << "<div class='match-score'>" << match.ourScore << '-' << match.theirScore << "</div>"
                << "<div class='match-mmr" << (legacy ? " tooltip-host" : "") << "'>"
                << (match.pendingTrackerConfirmation ? "Pending" : (match.mmr > 0 ? std::string(postEstimated ? "~" : "") + std::to_string(match.mmr) : "--"));
            if (!match.pendingTrackerConfirmation && match.mmrDelta) {
                // An estimated post already marks its delta estimated.
                out << " (" << (!postEstimated && match.mmrDeltaStatus == HistoryRatingStatus::Estimated ? "~" : "")
                    << (*match.mmrDelta >= 0 ? "+" : "") << *match.mmrDelta << ')';
            }
            if (legacy) out << "<span class='tooltip-bubble'>Recorded by older versions</span>";
            out << "</div><div class='match-time'>" << FormatClock(match.endedAtUnix) << "</div></div>";
        }
        out << "</div>";
    }
    out << "<div class='previous-games-footer'><div>Current session: <span class='win'>W:" << snap.live->sessionTotals.wins
        << "</span> <span class='loss'>L:" << snap.live->sessionTotals.losses << "</span></div>"
        << "<div class='dim'>Stored locally</div></div>";
    return out.str();
}

std::string RmlUiController::RenderPreviousGames(bool includeHeading) {
    return RenderPreviousGamesImpl(includeHeading, m_snap, m_config);
}
