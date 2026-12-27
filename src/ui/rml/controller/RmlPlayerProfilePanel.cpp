#include "ui/rml/controller/RmlUiController.hpp"

#include <RmlUi/Core/Element.h>
#include <RmlUi/Core/ElementDocument.h>

#include "core/accounts/PlayerNotes.hpp"
#include "core/state/LiveMatchStore.hpp"
#include "database/DatabaseManager.hpp"
#include "network/telemetry/TelemetryManager.hpp"
#include "ui/UiState.hpp"
#include "ui/rml/controller/RmlUiHelpers.hpp"

using namespace RmlUiDetail;

namespace {
    ProfileRatings RatingsOf(const PlayerData& player) {
        ProfileRatings ratings;
        for (const auto& [playlist, mmr] : player.playlists) {
            if (mmr <= 0 || !TrackedAccounts::IsSupportedPlaylistKey(playlist)) continue;
            const auto tier = player.playlistTiers.find(playlist);
            ratings[playlist] = {mmr, tier == player.playlistTiers.end() ? std::string{} : tier->second};
        }
        return ratings;
    }
}

void RmlUiController::ShowPlayerProfile(const std::string& primaryId, const std::string& name) {
    if (!m_playerProfile.Document() || !CanOpenPlayerProfile(primaryId, name)) return;
    if (m_telemetry) m_telemetry->RecordMilestone(TelemetryManager::Milestone::PlayerLookup);

    PlayerProfileRequest request;
    request.primaryId = primaryId;
    request.name = name;
    request.trackerUrl = TrackerUrlForPlayer(primaryId, name);
    request.playlist = m_state ? MmrCategoryToString(m_state->ui.rosterMmrCategory) : std::string{};
    request.lineColor = m_chartLineColor;
    request.self = TrackedAccounts::CanonicalPrimaryId(primaryId) == TrackedAccounts::CanonicalPrimaryId(EffectivePrimaryId());
    request.canNote = !request.self && PlayerNotes::IdentityFromPrimaryId(primaryId).has_value();
    request.romanNumerals = m_config.use_roman_numerals;
    const bool scout = request.canNote && m_dbManager;
    m_playerProfile.model.Open(std::move(request));

    m_lastProfileRoster.reset();
    m_lastProfileVersion = 0;
    m_lastProfileScout = std::numeric_limits<uint64_t>::max();
    if (m_accountsService) m_accountsService->RequestPlayerHistory(primaryId);
    if (scout) {
        auto& model = m_dbManager->PlayerScoutModel();
        const PlayerScoutKey key{EffectivePrimaryId(), primaryId};
        model.Invalidate(key);
        model.Use(key);
    } else if (!m_playerProfile.model.IsSelf()) {
        m_playerProfile.model.SetScout(std::nullopt);
    }
    RefreshPlayerProfile();
    m_playerProfile.Show();
    m_playerProfile.Document()->PullToFront();
    m_onboarding.Raise();
    m_renderDirty = true;
}

void RmlUiController::HidePlayerProfile() {
    m_playerProfile.Dismiss();
    m_renderDirty = true;
}

void RmlUiController::RefreshPlayerProfile() {
    auto& model = m_playerProfile.model;
    const std::string& primaryId = model.PrimaryId();
    if (m_snap.live && m_snap.live != m_lastProfileRoster) {
        m_lastProfileRoster = m_snap.live;
        // A player who leaves the lobby keeps the ratings already shown.
        if (const auto player = m_snap.live->roster.find(primaryId); player != m_snap.live->roster.end()) {
            model.SetRatings(RatingsOf(player->second));
            m_renderDirty = true;
        }
    }
    if (m_accountsService) {
        if (const uint64_t version = m_accountsService->Version(); version != m_lastProfileVersion) {
            m_lastProfileVersion = version;
            model.SetHistory(m_accountsService->GetPlayerHistory());
            m_renderDirty = true;
        }
    } else if (m_lastProfileVersion == 0) {
        m_lastProfileVersion = 1;
        model.SetHistory({primaryId, AccountManagerService::PlayerHistory::State::Unavailable, {}});
        m_renderDirty = true;
    }
    if (m_dbManager && !model.IsSelf()) {
        const auto scout = m_dbManager->PlayerScoutModel().Read();
        if (scout.revision != m_lastProfileScout &&
            (scout.state == database::ReadState::Ready || scout.state == database::ReadState::Failed)) {
            m_lastProfileScout = scout.revision;
            model.SetScout(scout.state == database::ReadState::Ready ? *scout.value : std::nullopt);
            m_renderDirty = true;
        }
    }
}

bool RmlUiController::HandlePlayerProfileAction(const std::string& action, Rml::Element* target) {
    if (action == "player-profile-open")
        ShowPlayerProfile(Attribute(target, "data-pid"), Attribute(target, "data-name"));
    else if (action == "player-profile-close")
        HidePlayerProfile();
    else if (action == "player-profile-playlist")
        m_playerProfile.model.SelectPlaylist(Attribute(target, "data-playlist"));
    else if (action == "player-profile-range")
        m_playerProfile.model.SelectWindow(Attribute(target, "data-window"));
    else if (action == "player-profile-day")
        m_playerProfile.model.ToggleDay(Attribute(target, "data-day"));
    else
        return false;
    m_renderDirty = true;
    return true;
}
