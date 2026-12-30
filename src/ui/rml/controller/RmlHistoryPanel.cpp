#include "ui/rml/controller/RmlUiController.hpp"
#include "core/state/LiveMatchStore.hpp"

#include <RmlUi/Core.h>
#include <algorithm>
#include <RmlUi/Core/Context.h>
#include <RmlUi/Core/Element.h>
#include <RmlUi/Core/ElementDocument.h>
#include <shellapi.h>
#include <ctime>

#include "core/pro/EntitlementService.hpp"
#include "database/DatabaseManager.hpp"
#include "pro/ProInputs.hpp"
#include "ui/rml/controller/RmlUiHelpers.hpp"
#include "ui/rml/widgets/TournamentWidget.hpp"
#include "core/state/MatchCardUrl.hpp"
#include "network/telemetry/TelemetryManager.hpp"

using namespace RmlUiDetail;

void RmlUiController::OpenHistory() {
    ShowHistory();
}

void RmlUiController::ShowHistory(int64_t detailMatchId, const std::string& detailMatchGuid) {
    if (!m_history.Document()) return;
    const std::string effectivePrimary = EffectivePrimaryId();
    m_history.model.SetAccount(effectivePrimary);
    RefreshHistorySeasonOptions(true);
    m_history.Show();
    m_history.Document()->PullToFront();
    m_onboarding.Raise();
    TriggerHistoryQuery(false, true);
    if (detailMatchId > 0 || !detailMatchGuid.empty()) {
        OpenHistoryDetail(detailMatchId, detailMatchGuid);
    }
    m_renderDirty = true;
}

void RmlUiController::HideHistory() {
    m_history.Dismiss();
    m_history.model.CloseDetail();
    m_renderDirty = true;
}

void RmlUiController::TriggerHistoryQuery(bool append, bool refreshView, bool animate) {
    auto& view = m_history.model;
    view.SetAccount(EffectivePrimaryId());
    auto& query = m_historyPageKey.query;
    if (append) {
        if (view.IsLoading() || query.limit >= view.TotalCount()) return;
        query.limit += (std::min)(HistoryView::kPageSize, (std::numeric_limits<int>::max)() - query.limit);
        view.SetPageLoading(false);
    } else {
        auto next = view.BuildQuery();
        if (query != next) {
            query = std::move(next);
            const bool keepRows = view.motion.RequestPage(animate && m_history.IsVisible() ? m_history.Document() : nullptr);
            view.SetPageLoading(!keepRows);
        }
    }
    ObserveHistoryPage(refreshView);
    m_renderDirty = true;
}

void RmlUiController::ObserveHistoryPage(bool refreshView) {
    if (m_historyDeleteInProgress) return;
    auto& view = m_history.model;
    if (!m_dbManager || view.Account().empty()) {
        if (view.IsLoading()) {
            view.motion.CancelPage();
            view.SetPage({}, 0);
        }
        return;
    }

    const auto snapshot = m_dbManager->MatchPageModel().Use(m_historyPageKey);
    const bool changed = std::exchange(m_lastHistoryPageRevision, snapshot.revision) != snapshot.revision;
    if (!changed && !refreshView) return;
    if (snapshot.state == database::ReadState::Ready) {
        if (m_history.IsVisible()) view.motion.PageReady(*m_history.Document());
        view.SetPage(snapshot.value->rows, snapshot.value->total);
    } else {
        const bool clearStaleRows = snapshot.state == database::ReadState::Failed && view.motion.CancelPage();
        view.SetPageLoading(clearStaleRows);
    }
    if (changed && snapshot.state == database::ReadState::Failed)
        ShowToast("Couldn't load match history. Retrying.", Toast::Error);
    m_renderDirty = true;
}

void RmlUiController::OpenHistoryDetail(int64_t matchId, const std::string& matchGuid) {
    if (m_historyDeleteInProgress) return;
    if (m_telemetry) m_telemetry->RecordMilestone(TelemetryManager::Milestone::MatchHistoryDetail);
    if (matchId > 0)
        m_historyDetailKey.match = matchId;
    else
        m_historyDetailKey.match = matchGuid;
    m_history.model.OpenDetail();
    if (auto* body = m_history.Document()->GetElementById("history-detail-body")) body->SetScrollTop(0.f);
    if (m_dbManager)
        ObserveHistoryDetail(true);
    else
        m_history.model.SetDetail({});
    m_renderDirty = true;
}

void RmlUiController::ObserveHistoryDetail(bool refreshView) {
    auto& view = m_history.model;
    if (!view.IsDetailOpen() || !m_dbManager) return;

    m_historyDetailKey.account = view.Account();
    const auto snapshot = m_dbManager->MatchDetailModel().Use(m_historyDetailKey);
    const bool changed = std::exchange(m_lastHistoryDetailRevision, snapshot.revision) != snapshot.revision;
    if (changed || refreshView) {
        if (snapshot.value) {
            if (view.Detail() != snapshot.value) view.SetDetail(snapshot.value);
        } else {
            view.SetDetail({}, true);
        }
        if (changed && snapshot.state == database::ReadState::Failed)
            ShowToast("Couldn't load match details. Retrying.", Toast::Error);
        m_renderDirty = true;
    }
    if (m_config.onboarding_checklist_pending && m_history.IsVisible() && !m_onboarding.IsVisible() && view.DetailTab() != "review" &&
        view.Detail() && !view.Detail()->pending && view.Detail()->matchId > 0 && view.Detail()->matchId == m_dbManager->FirstRecordedMatchId()) {
        Config::Update([](ConfigData& c) { c.onboarding_checklist_pending = false; });
        m_config.onboarding_checklist_pending = false;
        m_onboarding.model.ShowFirstMatchSaved(false);
    }
    m_renderDirty |= view.UpdatePendingStatus(*m_snap.live);
}

bool RmlUiController::RefreshHistorySeasonOptions(bool force) {
    const auto summaries = RefreshSeasonSummaries();
    const bool filtered = m_history.model.DateFilter() == "this_season" || m_history.model.DateFilter() == "last_season";
    const bool enabled = filtered || (summaries.value && m_config.group_history_by_season);
    const auto now = static_cast<int64_t>(std::time(nullptr));
    const auto* current = summaries.value ? TournamentUi::CurrentSeason(*summaries.value, now) : nullptr;
    const int filterSeason = current ? current->season : 0;
    const bool rollover = filterSeason != m_historyFilterSeason;
    m_historyFilterSeason = filterSeason;
    if (!force && summaries.revision == m_lastHistorySeasonRevision && enabled == m_historySeasonFiltersEnabled)
        return filtered && rollover;
    m_lastHistorySeasonRevision = summaries.revision;
    m_historySeasonFiltersEnabled = enabled;

    const auto before = filtered ? m_history.model.BuildQuery(0, 1, now) : MatchQuery{};
    std::vector<SeasonRecord> seasons;
    if (summaries.value) {
        seasons.reserve(summaries.value->size());
        for (const auto& summary : *summaries.value)
            seasons.push_back(summary.season);
    }
    m_history.model.SetSeasonOptions(enabled, std::move(seasons));
    m_renderDirty = true;
    if (!filtered) return false;
    const auto after = m_history.model.BuildQuery(0, 1, now);
    return rollover || before.fromUnix != after.fromUnix || before.toUnix != after.toUnix;
}

void RmlUiController::RefreshHistory(bool force) {
    if (!m_state) return;
    const std::string effectivePrimary = EffectivePrimaryId();
    if (m_history.model.Account() != effectivePrimary) {
        TriggerHistoryQuery(false);
        force = true;
    }
    if (RefreshHistorySeasonOptions(force)) TriggerHistoryQuery(false);
    ObserveHistoryPage(force);
    ObserveHistoryDetail(force);
    if (m_history.model.IsDetailOpen()) RefreshMatchReview();
}

void RmlUiController::RefreshMatchReview() {
    auto& view = m_history.model;
    const auto entitlement = m_state->entitlements ? m_state->entitlements->Snapshot() : EntitlementSnapshot{};
    const auto mode = ProInsightsView::ModeFor(entitlement, ProEngine::Available());
    if (view.SetReviewMode(mode, entitlement.checkedAtUnix)) m_renderDirty = true;
    if (!m_dbManager || !view.NeedsReview()) return;
    if (m_reviewJob.valid()) {
        if (m_reviewJob.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return;
        auto result = m_reviewJob.get();
        if (result.detail == view.Detail() && result.account == view.Account() && result.checkedAtUnix == entitlement.checkedAtUnix) {
            view.SetReview(std::move(result.report), std::move(result.replay));
            if (result.replayLookupFailed) ShowToast("Couldn't check for a saved replay.", Toast::Error);
            m_renderDirty = true;
            return;
        }
    }
    m_reviewJob = std::async(std::launch::async, [db = m_dbManager, detail = view.Detail(), account = view.Account(), entitlement] {
        ReviewJobResult result{detail, account, entitlement.checkedAtUnix};
        result.report = ProEngine::BuildMatchReview(entitlement, ProInputs::Review(*detail, account));
        if (!result.report.locked && !account.empty() && detail->accountPrimaryId == account) {
            try {
                result.replay = ProInputs::LocalReplay(*db, detail->matchGuid);
            } catch (const std::runtime_error&) {
                result.replayLookupFailed = true;
            }
        }
        return result;
    });
}

bool RmlUiController::HandleHistoryAction(const std::string& action, Rml::Element* target) {
    if (action == "history-open") {
        const std::string idAttr = Attribute(target, "data-match-id");
        std::string guidAttr = Attribute(target, "data-match-guid");
        const std::string sourceAttr = Attribute(target, "data-source");
        int64_t matchId = 0;
        if (!idAttr.empty()) {
            matchId = std::strtoll(idAttr.c_str(), nullptr, 10);
        }
        if (matchId <= 0 && sourceAttr == "match-summary") {
            if (guidAttr.empty()) guidAttr = m_snap.live->matchGuid;
            if (!guidAttr.empty()) {
                for (const auto& m : m_snap.recentSavedMatches) {
                    if (m.matchGuid == guidAttr && m.matchId > 0) {
                        matchId = m.matchId;
                        break;
                    }
                }
            }
            if (matchId <= 0 && guidAttr.empty() && !m_snap.recentSavedMatches.empty()) {
                matchId = m_snap.recentSavedMatches.front().matchId;
                guidAttr = m_snap.recentSavedMatches.front().matchGuid;
            }
        }
        if (m_history.IsVisible() && (matchId > 0 || !guidAttr.empty())) {
            if (target && !m_historyDeleteInProgress) m_history.model.motion.Open(*target, idAttr);
            OpenHistoryDetail(matchId, guidAttr);
        } else {
            ShowHistory(matchId, guidAttr);
        }
    } else if (action == "history-close") {
        HideHistory();
    } else if (action == "history-close-detail") {
        m_history.model.CloseDetail(m_history.Document());
        m_renderDirty = true;
    } else if (action == "history-toggle-filters") {
        m_history.model.motion.ToggleFilters(*target);
        m_renderDirty = true;
    } else if (action == "history-detail-tab") {
        const std::string tab = Attribute(target, "data-tab");
        if (!tab.empty()) {
            if (tab != m_history.model.DetailTab()) m_history.model.motion.SwitchTab(*target);
            m_history.model.SetDetailTab(tab);
            if (m_history.Document()) {
                if (auto* body = m_history.Document()->GetElementById("history-detail-body")) {
                    body->SetScrollTop(0.0f);
                }
            }
        }
        m_renderDirty = true;
    } else if (action == "history-filter") {
        const std::string playlist = Attribute(target, "data-playlist");
        const std::string result = Attribute(target, "data-result");
        const std::string date = Attribute(target, "data-date");
        const std::string sort = Attribute(target, "data-sort");
        if (!playlist.empty()) m_history.model.SetPlaylistFilter(playlist);
        if (!result.empty()) m_history.model.SetResultFilter(result);
        if (!date.empty()) m_history.model.SetDateFilter(date);
        if (!sort.empty()) m_history.model.SetSortFilter(sort);
        TriggerHistoryQuery(false, false, true);
    } else if (action == "history-event-team") {
        m_history.model.SetEventTeamFilter(Attribute(target, "data-team-filter"));
        m_renderDirty = true;
    } else if (action == "history-event-filter") {
        m_history.model.SetEventFilter(Attribute(target, "data-event-filter"));
        m_renderDirty = true;
    } else if (action == "history-clear-filters") {
        m_history.model.ClearFilters();
        TriggerHistoryQuery(false, false, true);
    } else if (action == "history-more") {
        TriggerHistoryQuery(true);
    } else if (action == "history-copy") {
        const std::string text = m_history.model.FormatScoreboardText();
        if (!text.empty()) {
            m_systemInterface.SetClipboardText(text);
            m_controlMotion.Confirm(target);
            ShowToast("Copied match summary to clipboard.");
        }
    } else if (action == "history-connection-settings") {
        HideHistory();
        FinishBindCapture();
        m_showBallchasingToken = false;
        m_settingsSearch.clear();
        m_settingsPage = SettingsPage::Troubleshooting;
        OpenSettings();
        RebuildSettings();
        if (auto* page = Root("settings-root")->QuerySelector(".settings-page")) page->SetScrollTop(0);
        RebuildOverlay();
        if (m_config.second_monitor_mode) RebuildDashboard();
    } else if (action == "history-open-replay") {
        const auto& view = m_history.model;
        const auto& replay = view.ReviewReplay();
        if (view.IsDetailOpen() && view.DetailTab() == "review" && !replay.empty()) {
            const std::wstring args = L"/select,\"" + replay + L"\"";
            if (reinterpret_cast<INT_PTR>(ShellExecuteW(nullptr, L"open", L"explorer.exe", args.c_str(), nullptr, SW_SHOWNORMAL)) <= 32)
                ShowToast("Couldn't show this replay in Explorer.", Toast::Error);
        }
    } else if (action == "history-delete-match") {
        const auto& detail = m_history.model.Detail();
        if (detail && std::ranges::any_of(m_snap.live->sessionMatchGuids, [&](const auto& guid) { return _stricmp(guid.c_str(), detail->matchGuid.c_str()) == 0; }))
            ShowToast("This match is part of your current session. You can delete it once the session ends.", Toast::Info);
        else if (detail && detail->pending && detail->ratingTracked)
            ShowToast("You can't delete this match until it has a result. Leave it pending if you're unsure.", Toast::Info);
        else
            m_history.model.SetDeleteConfirm(true);
        m_renderDirty = true;
    } else if (action == "history-cancel-delete") {
        m_history.model.SetDeleteConfirm(false);
        m_renderDirty = true;
    } else if (action == "history-confirm-delete") {
        DeleteHistoryMatch();
    } else if (action == "history-choose-result") {
        m_history.model.ChooseResult(Attribute(target, "data-choice"));
        m_renderDirty = true;
    } else if (action == "history-save-result") {
        if (m_history.model.CanSetResult() && m_history.model.Account() == EffectivePrimaryId())
            SaveMatchResult();
    } else if (action == "history-share-card") {
        const auto& detailOpt = m_history.model.Detail();
        if (detailOpt) {
            const std::string url = OmniStats::MatchCard::BuildMatchCardUrl(*detailOpt);
            if (url.empty()) {
                ShowToast("This match has no recorded score. Use Copy summary instead.", Toast::Error);
                return true;
            }
            m_systemInterface.SetClipboardText(url);
            ShellExecuteA(nullptr, "open", url.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
            ShowToast("Opened the match card in your browser. Link copied.");
            if (m_telemetry) m_telemetry->RecordMilestone(TelemetryManager::Milestone::MatchCardShared);
        } else {
            ShowToast("Match details not loaded.", Toast::Error);
        }
    } else {
        return false;
    }
    return true;
}
