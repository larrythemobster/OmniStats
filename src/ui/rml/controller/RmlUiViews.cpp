#include "ui/rml/controller/RmlUiController.hpp"

#include <RmlUi/Core/Context.h>
#include <RmlUi/Core/ElementDocument.h>

#include <utility>

#include "core/state/LiveMatchStore.hpp"
#include "database/DatabaseManager.hpp"
#include "ui/rml/controller/RmlUiHelpers.hpp"

bool RmlUiController::HasExplicitUi() const {
    return (m_insights.IsVisible() && !m_sessionRecapDismissAtMs) || m_proPanel.IsVisible() ||
           m_history.IsVisible() || m_accounts.IsVisible() || m_playerProfile.IsVisible() || m_playerNote.IsVisible() || m_onboarding.IsVisible() ||
           (m_state && (m_state->ui.dashboardLayoutEditMode || (m_state->ui.showMenu && !m_accountOfferOpenedMenu)));
}

bool RmlUiController::WantsAttention() const {
    if (HasExplicitUi()) return true;
    // The host stops calling Update while hidden. Consult the live snapshot for both edges.
    if (!m_state || !m_state->liveMatch) return false;
    const auto live = m_state->liveMatch->GetSnapshot();
    if (live->inMatch) return false;
    return m_insights.IsVisible() || m_accountOfferOpenedMenu || m_accountPromptPending || m_statsApiStartupPending ||
           m_statsApiPrompt != StatsApiPrompt::Hidden || m_sessionExpiredPrompt || m_dejaVuPrompt || m_sharePrompt ||
           DejaVuPromptReady() || live->recapSequence > m_lastRecapSequence;
}

void RmlUiController::OpenSettings() {
    if (!m_state || m_onboarding.IsVisible()) return;
    m_accountOfferOpenedMenu = false;
    if (m_state->ui.dashboardLayoutEditMode) Config::RequestSave();
    m_state->ui.dashboardLayoutEditMode = false;
    m_state->ui.showMenu = true;
    m_interactionUpdatePending = true;
}

void RmlUiController::LoadViewDocuments() {
    if (!m_context) return;
    for (auto* view : ModalDocuments())
        view->Load(*m_context);
    m_toastDocument = m_context->LoadDocument("res://toasts.rml");
    if (m_toastDocument) m_toastDocument->Show(Rml::ModalFlag::None, Rml::FocusFlag::None);
}

void RmlUiController::CloseViewDocuments() {
    for (auto* view : ModalDocuments())
        view->Unload();
    if (auto* document = std::exchange(m_toastDocument, nullptr)) document->Close();
    m_lastOnboardingIdentityRml.clear();
}

void RmlUiController::SnapshotNotes() {
    if (!m_dbManager) return;
    auto snap = m_dbManager->GetPlayerNotesSnapshot();
    if (!snap) return;
    const uint64_t version = snap->version;
    if (version == m_snap.notesVersion) return;
    m_snap.notePreviews.clear();
    m_snap.noteTags.clear();
    for (const auto& [key, note] : snap->byKey)
        m_snap.notePreviews.emplace(key, PlayerNotes::Preview(note.text, 140));
    for (const auto& [key, tags] : snap->tagsByKey) {
        if (tags.empty()) continue;
        std::string list = "Tags: ";
        for (size_t i = 0; i < tags.size(); ++i)
            list += (i ? ", " : "") + tags[i];
        auto& preview = m_snap.notePreviews[key];
        preview = preview.empty() ? list : preview + " \xC2\xB7 " + list;
        m_snap.noteTags.emplace(key, tags);
    }
    m_snap.notesLoaded = snap->loaded;
    m_snap.notesVersion = version;
}

bool RmlUiController::HandleViewAction(const std::string& action, Rml::Element* target) {
    if (action.starts_with("player-profile-")) return HandlePlayerProfileAction(action, target);
    if (action.starts_with("player-note-") || action.starts_with("player-scout-"))
        return HandlePlayerNoteAction(action, target);
    if (action.starts_with("history-")) return HandleHistoryAction(action, target);
    if (action.starts_with("accounts-")) return HandleAccountsAction(action, target);
    if (action.starts_with("onboarding-") || action.starts_with("account-") || action == "open-legal-link")
        return HandleOnboardingAction(action, target);
    if (action.starts_with("statsapi-prompt-") || action.starts_with("session-prompt-") || action.starts_with("dejavu-prompt-") ||
        action.starts_with("share-prompt-") || action.starts_with("whats-new-") ||
        action == "session-sign-in" || action == "open-rank-settings") return HandlePromptsAction(action, target);
    if (action.starts_with("poll-")) return HandlePollAction(action, target);
    if (action == "pro-open") {
        ShowProPanel();
        return true;
    }
    if (action == "pro-close") {
        HideProPanel();
        return true;
    }
    if (action == "pro-page") {
        SelectProPage(RmlUiDetail::Attribute(target, "data-page"));
        return true;
    }
    return HandleInsightsAction(action, target);
}
