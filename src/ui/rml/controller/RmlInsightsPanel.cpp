#include "ui/rml/controller/RmlUiController.hpp"
#include "core/state/LiveMatchStore.hpp"

#include <RmlUi/Core.h>
#include <algorithm>
#include <cmath>
#include <RmlUi/Core/Context.h>
#include <RmlUi/Core/Element.h>
#include <RmlUi/Core/ElementDocument.h>
#include <shellapi.h>

#include <ctime>

#include "database/DatabaseManager.hpp"
#include "ui/rml/backend/RmlCapture.hpp"
#include "ui/rml/controller/RmlUiHelpers.hpp"
#include "network/telemetry/TelemetryManager.hpp"

using namespace RmlUiDetail;

namespace {
    InsightsView::Tab TabFromName(const std::string& name) {
        if (name == "sessions") return InsightsView::Tab::Sessions;
        if (name == "people") return InsightsView::Tab::People;
        if (name == "trends") return InsightsView::Tab::Trends;
        if (name == "playstyle") return InsightsView::Tab::Playstyle;
        if (name == "season") return InsightsView::Tab::Season;
        return InsightsView::Tab::Recap;
    }
}

void RmlUiController::OpenInsights() {
    if (m_telemetry) m_telemetry->RecordMilestone(TelemetryManager::Milestone::SessionInsights);
    ShowInsights(m_insights.model.CurrentTab(), false);
}

void RmlUiController::ShowInsights(InsightsView::Tab tab, bool endedSession) {
    if (!m_insights.Document()) return;
    // After a reset the live session is empty; the session that just ended is
    // the useful recap.
    m_insightsShowsEndedSession = endedSession ||
                                  (m_snap.live->sessionTotals.wins + m_snap.live->sessionTotals.losses == 0 && m_snap.live->lastSessionRecap.valid);
    m_sessionRecapDismissAtMs = endedSession ? std::optional<int64_t>(SteadyNowMs() + kSessionRecapIdleTimeoutMs) : std::nullopt;
    m_insights.model.ClearArchivedSelection();
    m_insights.model.SetTab(tab);
    RefreshInsights(true);
    m_insights.Show();
    // Onboarding stays on top if both are open.
    m_onboarding.Raise();
    m_renderDirty = true;
}

void RmlUiController::HideInsights() {
    m_insights.Hide();
    m_seasonRecapSelection = 0;
    m_sessionRecapDismissAtMs.reset();
    m_insightsShowsEndedSession = false;
    m_recapCapturePending = false;
    m_renderDirty = true;
}

void RmlUiController::RefreshInsightsSeason(bool force, int64_t now) {
    const auto season = RefreshSeasonSummaries();
    const auto accountVersion = m_accountsService ? m_accountsService->Version() : 0;
    if (!force && season.revision == m_lastInsightsSeasonRevision &&
        accountVersion == m_lastSeasonAccountsVersion && now / 60 == m_insightsSeasonMinute)
        return;
    m_lastInsightsSeasonRevision = season.revision;
    m_lastSeasonAccountsVersion = accountVersion;
    m_insightsSeasonMinute = now / 60;
    std::optional<TrackedAccounts::SeasonReward> reward;
    if (m_accountsService && season.value) {
        const auto& account = m_snap.myPrimaryId.empty() ? m_config.last_primary_id : m_snap.myPrimaryId;
        const auto accounts = m_accountsService->GetSnapshot();
        m_lastSeasonAccountsVersion = accounts.version;
        for (const auto& entry : accounts.accounts) {
            if (entry.record.primaryId == account) {
                reward = entry.record.seasonRewards;
                break;
            }
        }
    }
    static const std::vector<SeasonSummary> empty;
    m_insights.model.SetSeason(season.value ? *season.value : empty, reward, now, m_seasonRecapSelection);
    m_renderDirty = true;
}

void RmlUiController::RefreshInsights(bool force) {
    if (!m_state) return;
    const std::string account = EffectivePrimaryId();
    const bool accountChanged = m_insightsAccount != account;
    if (accountChanged) {
        m_insightsAccount = account;
        m_insights.model.ClearArchivedSelection();
        if (m_insights.IsVisible()) m_seasonRecapSelection = 0;
    }
    force = force || accountChanged;
    if (m_insights.model.CurrentTab() == InsightsView::Tab::Season)
        RefreshInsightsSeason(force, static_cast<int64_t>(std::time(nullptr)));
    if (force || m_lastRecapGameVersion != m_lastGameVersion) {
        m_lastRecapGameVersion = m_lastGameVersion;
        SessionRecap liveRecap{true, 0, m_snap.live->sessionTotals, m_snap.live->sessionGamemodes};
        m_insights.model.SetLiveAndEndedSession(liveRecap, m_snap.live->lastSessionRecap, m_insightsShowsEndedSession);
        m_renderDirty = true;
    }

    const auto snap = m_dbManager ? m_dbManager->InsightsModel().Use(account) : database::ReadSnapshot<InsightsHistory>{};
    if (!force && snap.revision == m_lastInsightsRevision) return;
    m_lastInsightsRevision = snap.revision;
    if (snap.value && !account.empty()) {
        const auto& history = *snap.value;
        m_insights.model.SetHistory(account, true, history.people, history.outcomes, history.mmrContext, history.sessions, history.analyticsMatches);
    } else {
        m_insights.model.SetHistory(account, false, {}, {}, {}, {}, {});
    }
    m_renderDirty = true;
}

void RmlUiController::ExportRecapPng() {
    m_recapCapturePending = false;
    const bool season = m_insights.model.CurrentTab() == InsightsView::Tab::Season;
    Rml::Element* card = m_insights.Document() && m_insights.IsVisible() ? m_insights.Document()->GetElementById(season ? "season-card" : "recap-card") : nullptr;
    if (!card || !m_d3dContext) return;
    const Rml::Vector2f offset = card->GetAbsoluteOffset(Rml::BoxArea::Border);
    const Rml::Vector2f size = card->GetBox().GetSize(Rml::BoxArea::Border);
    const std::wstring path = RmlCapture::NewPicturePath(season ? L"OmniStats-season" : L"OmniStats-recap");
    std::string error;
    if (!RmlCapture::SaveBoundRenderTargetRegion(m_d3dContext, static_cast<int>(std::floor(offset.x)), static_cast<int>(std::floor(offset.y)),
                                                 static_cast<int>(std::ceil(size.x)), static_cast<int>(std::ceil(size.y)),
                                                 card->GetComputedValues().border_top_left_radius(), path, error)) {
        ShowToast("Could not save the recap: " + error, true);
        return;
    }
    ShowToast("Saved the recap to Pictures\\OmniStats.");
    const std::wstring args = L"/select,\"" + path + L"\"";
    ShellExecuteW(nullptr, L"open", L"explorer.exe", args.c_str(), nullptr, SW_SHOWNORMAL);
}

void RmlUiController::ShareSeasonWrapped() {
    const int id = m_insights.model.WrappedSeason();
    const std::string account = EffectivePrimaryId();
    if (id <= 0 || account.empty() || !m_dbManager) return;
    auto snapshot = RefreshSeasonSummaries().value;
    if (!snapshot) {
        ShowToast("Season data is still loading.", true);
        return;
    }
    const auto selected = std::find_if(snapshot->begin(), snapshot->end(), [id](const auto& row) { return row.season.season == id; });
    if (selected == snapshot->end() || !selected->hasMatches) return;
    auto season = std::shared_ptr<const SeasonSummary>(std::move(snapshot), &*selected);
    StartBackgroundTask("Preparing Season Wrapped...", [this, db = m_dbManager, account, season = std::move(season)](std::stop_token) -> std::function<void()> {
        auto url = db->GetSeasonWrappedUrl(account, *season);
        return [this, url = std::move(url)] {
            if (url.empty()) {
                ShowToast("Couldn't create a Season Wrapped link.", true);
                return;
            }
            m_systemInterface.SetClipboardText(url);
            const auto result = ShellExecuteA(nullptr, "open", url.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
            if (reinterpret_cast<INT_PTR>(result) > 32)
                ShowToast("Opened Season Wrapped. Link copied.");
            else
                ShowToast("Couldn't open the browser. Check your clipboard for the link.", true);
        };
    });
}

bool RmlUiController::HandleInsightsAction(const std::string& action, Rml::Element* target) {
    if (action == "insights-open") {
        const std::string tab = Attribute(target, "data-tab");
        ShowInsights(tab.empty() ? m_insights.model.CurrentTab() : TabFromName(tab), false);
    } else if (action == "insights-close") {
        HideInsights();
    } else if (action == "insights-tab") {
        m_seasonRecapSelection = 0;
        m_insights.model.SetTab(TabFromName(Attribute(target, "data-tab")));
        if (m_insights.model.CurrentTab() == InsightsView::Tab::Season) RefreshInsights(true);
        m_renderDirty = true;
    } else if (action == "people-filter") {
        m_insights.model.SetPeopleFilter(Attribute(target, "data-filter") == "rivals" ? Insights::PeopleFilter::Rivals
                                                                                      : Insights::PeopleFilter::Teammates);
        m_renderDirty = true;
    } else if (action == "trend-playlist-filter") {
        std::string playlist = Attribute(target, "data-playlist");
        if (playlist.empty() && target) playlist = target->GetInnerRML().c_str();
        m_insights.model.SetTrendPlaylistFilter(playlist);
        m_renderDirty = true;
    } else if (action == "recap-export") {
        m_recapCapturePending = true;
        m_renderDirty = true;
    } else if (action == "season-export") {
        m_recapCapturePending = true;
        m_renderDirty = true;
    } else if (action == "season-share-wrapped") {
        ShareSeasonWrapped();
    } else if (action == "season-history") {
        const bool previousSeason = m_seasonRecapSelection > 0;
        HideInsights();
        ShowHistory();
        m_history.model.SetDateFilter(previousSeason ? "last_season" : "this_season");
        RefreshHistorySeasonOptions(true);
        TriggerHistoryQuery(false);
    } else if (action == "session-open") {
        const int idx = std::atoi(Attribute(target, "data-session-index").c_str());
        if (idx >= 0 && m_insights.model.OpenSession(static_cast<size_t>(idx))) {
            m_insightsShowsEndedSession = m_insights.model.ViewingArchivedSession();
            m_renderDirty = true;
        }
    } else if (action == "recap-prev-session") {
        if (m_insights.model.StepSession(-1)) {
            m_insightsShowsEndedSession = m_insights.model.ViewingArchivedSession();
            m_renderDirty = true;
        }
    } else if (action == "recap-next-session") {
        if (m_insights.model.StepSession(1)) {
            m_insightsShowsEndedSession = m_insights.model.ViewingArchivedSession();
            m_renderDirty = true;
        }
    } else if (action == "recap-compare") {
        m_insights.model.ToggleCompareWithPrevious();
        m_renderDirty = true;
    } else if (action == "sessions-load-more") {
        m_insights.model.LoadMoreSessions();
        m_renderDirty = true;
    } else {
        return false;
    }
    return true;
}
