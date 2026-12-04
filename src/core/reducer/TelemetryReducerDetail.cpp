#include "core/reducer/TelemetryReducerDetail.hpp"

#include <algorithm>
#include <cctype>
#include <iostream>
#include <optional>
#include <utility>

#include "core/config/Config.hpp"
#include "core/config/Constants.hpp"
#include "core/game/PlaylistMetadata.hpp"
#include "utils/PrivacyLog.hpp"

namespace TelemetryReducerDetail {

    std::string FormatPendingMatchHistoryMode(const std::string& mode) {
        if (PlaylistMetadata::IsRankedMode(mode)) return PlaylistMetadata::FindRatingMode(mode)->historyLabel;
        return mode.empty() ? "Unknown" : mode;
    }

    std::string Lowercase(std::string value) {
        std::transform(value.begin(), value.end(), value.begin(), [](unsigned char c) {
            return static_cast<char>(std::tolower(c));
        });
        return value;
    }

    bool AcceptsAnalyticsEvent(const MatchState& state, const std::string& eventMatchGuid, bool duringReplay) {
        if (!state.inMatch || state.matchFinalized || (state.inReplay && !duringReplay) || state.nonLiveReplayActive ||
            PlaylistMetadata::IsNonRecordable(state.playlistId)) {
            return false;
        }
        if (eventMatchGuid.empty()) {
            return !(state.missingGuidAssociationBlockedByReconnect && state.matchGuid.empty());
        }
        if (!state.matchGuid.empty() && eventMatchGuid != state.matchGuid) return false;
        return state.finalizedMatchGuids.count(eventMatchGuid) == 0 &&
               state.pendingDestroyedMatches.count(eventMatchGuid) == 0;
    }

    void PublishUiTimestamps(MatchState& state, SideEffects& effects) {
        UiStateUpdate& ui = effects.uiUpdate ? *effects.uiUpdate : effects.uiUpdate.emplace();
        if (state.hideOverlayRequested) {
            ui.matchReset = true;
            state.hideOverlayRequested = false;
        }
        ui.lastMatchStartMs = state.lastMatchStartMs;
        ui.firstCountdownOfMatchMs = state.firstCountdownOfMatchMs;
        ui.lastCountdownMs = state.lastCountdownMs;
        ui.lastGoalMs = state.lastGoalMs;
        ui.lastMatchEndMs = state.lastMatchEndMs;
        ui.lastPodiumMs = state.lastPodiumMs;
        ui.inGoalReplay = state.inGoalReplay;
        ui.matchSummaryStartMs = state.matchSummaryStartMs;
    }

} // namespace TelemetryReducerDetail
