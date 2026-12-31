#include "ui/rml/controller/RmlUiController.hpp"
#include "core/state/LiveMatchStore.hpp"

#include <RmlUi/Core.h>
#include <RmlUi/Core/Context.h>
#include <RmlUi/Core/Element.h>
#include <RmlUi/Core/ElementDocument.h>

#include "database/DatabaseManager.hpp"
#include "network/api/AccountClient.hpp"
#include "ui/Formatting.hpp"
#include "ui/rml/controller/RmlUiHelpers.hpp"
#include "network/telemetry/TelemetryManager.hpp"

using namespace RmlUiDetail;

void RmlUiController::OpenAccounts() {
    ShowAccounts();
}

void RmlUiController::ShowAccounts() {
    if (!m_accounts.Document()) return;
    m_accounts.Show();
    m_accounts.Document()->PullToFront();
    m_onboarding.Raise();
    RefreshAccounts(true);
    m_renderDirty = true;
}

void RmlUiController::HideAccounts() {
    m_accounts.Dismiss();
    m_accountsMotion.Close(nullptr);
    m_accounts.model.CloseDetail();
    m_accounts.model.CloseAdd();
    m_accounts.model.CloseImport();
    m_renderDirty = true;
}

void RmlUiController::RefreshAccounts(bool force) {
    if (!m_accountsService) {
        m_accounts.model.SetUnavailable(true);
        m_renderDirty = true;
        return;
    }
    const uint64_t v = m_accountsService->Version();
    const auto nowSteady = std::chrono::steady_clock::now();
    const bool timeToReRender = (nowSteady - m_lastAccountsRelativeRender) >= std::chrono::seconds(30);
    const std::string effectivePrimary = EffectivePrimaryId();
    std::string canonicalActive = TrackedAccounts::CanonicalPrimaryId(effectivePrimary);
    if (!force && v == m_lastAccountsVersion && !timeToReRender && canonicalActive == m_lastAccountsActive) {
        return;
    }
    m_lastAccountsVersion = v;
    m_lastAccountsRelativeRender = nowSteady;
    m_lastAccountsActive = canonicalActive;

    if (const auto* player = m_accounts.model.FinishSearch()) {
        m_accounts.model.ApplyAddResult(m_accountsService->AddResolved(*player, m_accounts.model.AddNickname()));
        if (!m_accounts.model.IsAddOpen()) ShowToast("Account added.");
    }
    auto snapshot = m_accountsService->GetSnapshot();
    auto candidates = m_accountsService->ImportCandidates();
    m_accounts.model.SetRomanNumerals(m_config.use_roman_numerals);
    m_accounts.model.UpdateSnapshot(snapshot, canonicalActive, candidates.size());
    m_accountsService->RequestHistory(m_accounts.model.HistoryAccountIds(),
                                      m_accounts.model.HistoryPlaylist(), m_accounts.model.HistoryWindow());
    m_renderDirty = true;
}

void RmlUiController::RefreshAccountRow(const std::string& primaryId) {
    if (!m_accountsService) return;
    auto res = m_accountsService->Refresh(primaryId);
    switch (res) {
    case AccountManagerService::RefreshRequest::Queued:
        ShowToast("Rank refresh queued.", Toast::Info);
        break;
    case AccountManagerService::RefreshRequest::AlreadyQueued:
        ShowToast("Rank refresh already in progress.", Toast::Info);
        break;
    case AccountManagerService::RefreshRequest::CoolingDown:
        ShowToast("Refreshed recently. Try again in a minute.", Toast::Info);
        break;
    case AccountManagerService::RefreshRequest::ProviderUnavailable:
        ShowToast("Connect live ranks in Settings > Accounts to refresh ranks.", Toast::Info);
        break;
    case AccountManagerService::RefreshRequest::Unsupported:
        ShowToast("Ranks can't be refreshed for this account.", Toast::Info);
        break;
    case AccountManagerService::RefreshRequest::UnknownAccount:
        ShowToast("This account is no longer tracked.", Toast::Error);
        break;
    }
    RefreshAccounts(true);
}

bool RmlUiController::HandleAccountsAction(const std::string& action, Rml::Element* target) {
    if (action == "accounts-open") {
        ShowAccounts();
        return true;
    } else if (action == "accounts-close") {
        HideAccounts();
        return true;
    } else if (action == "accounts-auto-detect") {
        SelectIdentity("");
        return true;
    } else if (action == "accounts-refresh-all") {
        if (m_accountsService) {
            size_t count = m_accountsService->RefreshAll();
            if (count > 0) {
                ShowToast("Queued refresh for " + std::to_string(count) + (count == 1 ? " account." : " accounts."), Toast::Info);
            } else {
                ShowToast("Refreshed recently. Try again in a minute.", Toast::Info);
            }
            RefreshAccounts(true);
        }
        return true;
    } else if (action == "accounts-refresh-row") {
        const std::string id = Attribute(target, "data-id");
        if (!id.empty()) RefreshAccountRow(id);
        return true;
    } else if (action == "accounts-use" || action == "accounts-view-graph") {
        const std::string id = Attribute(target, "data-id");
        if (!m_accountsService) return true;
        const auto snapshot = m_accountsService->GetSnapshot();
        const auto account = std::find_if(snapshot.accounts.begin(), snapshot.accounts.end(), [&](const auto& entry) {
            return entry.record.primaryId == id;
        });
        if (account == snapshot.accounts.end()) return true;
        std::string selectedId = id;
        for (const auto& known : m_config.known_primary_ids)
            if (TrackedAccounts::CanonicalPrimaryId(known) == id) {
                selectedId = known;
                break;
            }
        for (const auto& [rosterId, player] : m_snap.live->roster)
            if (TrackedAccounts::CanonicalPrimaryId(rosterId) == id) {
                selectedId = rosterId;
                break;
            }
        if (action == "accounts-view-graph") {
            if (!m_state) return true;
            m_state->ui.graphAccount = selectedId == EffectivePrimaryId() ? "" : selectedId;
            m_state->ui.showLifetimeGraph = true;
            m_state->ui.graphOffset = 0;
            if (!m_config.second_monitor_mode) {
                m_state->ui.showMenu = false;
                m_state->ui.showSessionView = true;
                m_state->SetGraphVisible(true);
            }
            HideAccounts();
            m_deferredSelectRebuild = true;
            ShowToast("Showing the graph for " + TrackedAccounts::DisplayLabel(account->record) + ".", Toast::Info);
        } else {
            SelectIdentity(selectedId);
            ShowToast(TrackedAccounts::DisplayLabel(account->record) + " is now your active account.");
        }
        return true;
    } else if (action == "accounts-column-set") {
        const std::string set = Attribute(target, "data-set");
        if (!set.empty()) {
            m_accounts.model.SetColumnSet(set);
            m_renderDirty = true;
        }
        return true;
    } else if (action == "accounts-sort") {
        const std::string sort = Attribute(target, "data-sort");
        if (!sort.empty()) {
            if (auto* document = m_accounts.Document()) m_accountsMotion.Sort(*document);
            m_accounts.model.SetSort(sort);
            m_renderDirty = true;
        }
        return true;
    } else if (action == "accounts-history-toggle") {
        const std::string id = Attribute(target, "data-id");
        if (m_accounts.model.ToggleHistoryAccount(id))
            RefreshAccounts(true);
        else if (m_accounts.model.HistoryAccountIds().size() >= 5)
            ShowToast("Deselect an account before comparing another. You can compare up to five.", Toast::Info);
        return true;
    } else if (action == "accounts-history-playlist") {
        const std::string playlist = Attribute(target, "data-playlist");
        m_accounts.model.SetHistoryPlaylist(playlist);
        RefreshAccounts(true);
        return true;
    } else if (action == "accounts-history-range") {
        m_accounts.model.SetHistoryWindow(Attribute(target, "data-window"));
        RefreshAccounts(true);
        return true;
    } else if (action == "accounts-open-detail") {
        const std::string id = Attribute(target, "data-id");
        if (!id.empty()) {
            m_accountsMotion.Open(target, id);
            m_accounts.model.OpenDetail(id);
            m_renderDirty = true;
        }
        return true;
    } else if (action == "accounts-close-detail") {
        m_accountsMotion.Close(m_accounts.Document());
        m_accounts.model.CloseDetail();
        m_renderDirty = true;
        return true;
    } else if (action == "accounts-detail-start-rename") {
        m_accounts.model.StartRename();
        m_renderDirty = true;
        return true;
    } else if (action == "accounts-detail-cancel-rename") {
        m_accounts.model.CancelRename();
        m_renderDirty = true;
        return true;
    } else if (action == "accounts-detail-save-rename") {
        if (m_accountsService) {
            m_accountsService->Rename(m_accounts.model.DetailPrimaryId(), m_accounts.model.RenameValue());
            m_accounts.model.FinishRename();
            RefreshAccounts(true);
        }
        return true;
    } else if (action == "accounts-detail-refresh") {
        if (!m_accounts.model.DetailPrimaryId().empty()) {
            RefreshAccountRow(m_accounts.model.DetailPrimaryId());
        }
        return true;
    } else if (action == "accounts-detail-copy-id") {
        CopyText(m_accounts.model.DetailCanonicalId(), "Copied account ID to clipboard.", target);
        return true;
    } else if (action == "accounts-detail-start-remove") {
        m_accounts.model.StartRemoveConfirm();
        m_renderDirty = true;
        return true;
    } else if (action == "accounts-detail-cancel-remove") {
        m_accounts.model.CancelRemoveConfirm();
        m_renderDirty = true;
        return true;
    } else if (action == "accounts-detail-confirm-remove") {
        if (m_accountsService) {
            m_accountsService->Remove(m_accounts.model.DetailPrimaryId());
            m_accountsMotion.Close(nullptr);
            m_accounts.model.CloseDetail();
            ShowToast("Account removed.");
            RefreshAccounts(true);
        }
        return true;
    } else if (action == "accounts-open-add") {
        m_accountsMotion.Rise("accounts-add-modal");
        m_accounts.model.OpenAdd();
        m_renderDirty = true;
        return true;
    } else if (action == "accounts-add-close") {
        m_accounts.model.CloseAdd();
        m_renderDirty = true;
        return true;
    } else if (action == "accounts-add-platform") {
        const std::string plat = Attribute(target, "data-platform");
        if (!plat.empty()) {
            m_accounts.model.SetAddPlatform(plat);
            m_renderDirty = true;
        }
        return true;
    } else if (action == "accounts-add-submit" || action == "accounts-add-match") {
        auto& model = m_accounts.model;
        if (!m_accountsService || !model.IsAddOpen() || model.IsSearching()) return true;
        if (action == "accounts-add-match") {
            const auto* player = model.FindMatch(Attribute(target, "data-id"));
            if (!player) return true;
            model.ApplyAddResult(m_accountsService->AddResolved(*player, model.AddNickname()));
        } else {
            model.ApplyAddResult(m_accountsService->AddManual(model.AddPlatform(), model.AddAccountId(), model.AddNickname()));
        }
        if (!model.IsAddOpen()) {
            ShowToast("Account added.");
            RefreshAccounts(true);
        }
        m_renderDirty = true;
        return true;
    } else if (action == "accounts-add-rename-existing") {
        std::string existingId = Attribute(target, "data-id");
        if (existingId.empty()) existingId = m_accounts.model.AddExistingId();
        m_accounts.model.CloseAdd();
        m_accountsMotion.Rise("accounts-detail-modal");
        m_accounts.model.OpenDetail(existingId, true);
        m_renderDirty = true;
        return true;
    } else if (action == "accounts-open-import") {
        if (m_accountsService) {
            m_accountsMotion.Rise("accounts-import-modal");
            m_accounts.model.OpenImport(m_accountsService->ImportCandidates());
        }
        m_renderDirty = true;
        return true;
    } else if (action == "accounts-import-close") {
        m_accounts.model.CloseImport();
        m_renderDirty = true;
        return true;
    } else if (action == "accounts-import-submit") {
        if (m_accountsService) {
            size_t count = m_accountsService->ImportKnown();
            m_accounts.model.CloseImport();
            ShowToast(count > 0 ? "Imported " + std::to_string(count) + (count == 1 ? " account." : " accounts.") : "No new accounts to import.", count > 0 ? Toast::Success : Toast::Info);
            RefreshAccounts(true);
        }
        return true;
    } else {
        return false;
    }
    return true;
}
