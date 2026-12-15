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

#include "core/pro/EntitlementService.hpp"
#include "database/DatabaseManager.hpp"
#include "network/api/RemoteConfig.hpp"
#include "network/telemetry/SummaryService.hpp"
#include "pro/ProInputs.hpp"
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
        if (name == "coach") return InsightsView::Tab::Coach;
        return InsightsView::Tab::Recap;
    }

    constexpr const char* kDefaultPricingUrl = "https://omnistats.org/pro";

    std::string LocalTime(int64_t unix, const char* pattern) {
        const std::time_t t = static_cast<std::time_t>(unix);
        std::tm local{};
        if (localtime_s(&local, &t) != 0) return {};
        char buf[48]{};
        std::strftime(buf, sizeof buf, pattern, &local);
        return buf;
    }
}

struct RmlUiController::ProJobResult {
    std::string key;
    ProEngine::CoachReport coach;
    ProEngine::ProTrendsReport trends;
    ProEngine::DuoReport duo;
    ProEngine::WrappedFull wrapped;
    std::map<int, std::string> playlistNames;
};

void RmlUiController::ApplyProHistory() {
    auto& pro = m_insights.model.Pro();
    if (pro.GetMode() != ProInsightsView::Mode::Pro) return;
    const int64_t previous = pro.SelectedCoachSession();
    std::vector<ProOption> sessions;
    size_t selected = 0;
    if (m_proHistory) {
        std::vector<const SessionRecap*> recaps;
        for (const auto& s : m_proHistory->sessions)
            if (s.id != 0 && s.Games() > 0) recaps.push_back(&s);
        std::sort(recaps.begin(), recaps.end(), [](const auto* a, const auto* b) { return a->endedAtUnix > b->endedAtUnix; });
        for (const auto* s : recaps) {
            if (s->id == previous) selected = sessions.size();
            sessions.push_back({std::to_string(s->id), LocalTime(s->startedAtUnix ? s->startedAtUnix : s->endedAtUnix, "%b %d, %H:%M") +
                                                           " \xC2\xB7 " + std::to_string(s->Games()) + " games"});
        }
    }
    pro.SetCoachSessions(std::move(sessions), selected);

    std::vector<ProOption> playlists;
    if (m_proHistory) {
        const int64_t id = pro.SelectedCoachSession();
        const auto it = std::find_if(m_proHistory->sessions.begin(), m_proHistory->sessions.end(), [id](const auto& s) { return s.id == id; });
        if (it != m_proHistory->sessions.end()) {
            const int64_t start = it->startedAtUnix ? it->startedAtUnix : it->endedAtUnix - 6 * 3600;
            std::map<int, std::pair<std::string, int>> counts;
            for (const auto& row : m_proHistory->analyticsMatches)
                if (row.playlistId >= 0 && row.timestampUnix >= start && row.timestampUnix <= it->endedAtUnix + 60) {
                    auto& c = counts[row.playlistId];
                    c.first = row.playlist;
                    ++c.second;
                }
            std::vector<std::pair<int, std::pair<std::string, int>>> sorted(counts.begin(), counts.end());
            std::stable_sort(sorted.begin(), sorted.end(), [](const auto& a, const auto& b) { return a.second.second > b.second.second; });
            for (const auto& [playlist, c] : sorted)
                playlists.push_back({std::to_string(playlist), c.first});
        }
    }
    const int current = pro.SelectedCoachPlaylist();
    pro.SetCoachPlaylists(std::move(playlists), current >= 0 ? std::to_string(current) : "");
}

void RmlUiController::ApplyProResult(const ProJobResult& result) {
    auto& pro = m_insights.model.Pro();
    pro.SetCoach(result.coach);
    pro.SetTrends(result.trends);
    pro.SetDuo(result.duo, result.playlistNames);
    pro.SetWrapped(result.wrapped, result.playlistNames);
}

void RmlUiController::RefreshComparison(const EntitlementSnapshot& entitlement) {
    if (!m_state || !m_state->summaries || m_insights.model.CurrentTab() != InsightsView::Tab::Playstyle) return;
    const int64_t now = SteadyNowMs();
    if (now - m_proCompareAtMs < 1000) return;
    m_proCompareAtMs = now;
    const auto bench = m_state->summaries->Snapshot();
    ProComparisonInput in;
    in.state = static_cast<ProComparisonInput::State>(bench.state);
    in.playlist = bench.playlist == 10 ? "1v1" : bench.playlist == 11 ? "2v2"
                                             : bench.playlist == 13   ? "3v3"
                                                                      : "";
    in.rankGroup = bench.rankGroup;
    for (const auto& [key, p] : bench.metrics)
        in.percentiles[key] = {p.p5, p.p10, p.p25, p.p50, p.p75, p.p90, p.p95};
    in.yours = bench.yours;
    in.pro = entitlement.IsPro();
    in.offerEnabled = entitlement.offerEnabled;
    in.optedIn = m_config.optin_summaries;
    m_insights.model.Pro().SetComparison(in);
    m_renderDirty = true;
}

void RmlUiController::RefreshPro(bool force) {
    auto& pro = m_insights.model.Pro();
    const auto entitlement = m_state && m_state->entitlements ? m_state->entitlements->Snapshot() : EntitlementSnapshot{};
    RefreshComparison(entitlement);
    const auto mode = ProInsightsView::ModeFor(entitlement, ProEngine::Available());
    if (pro.SetMode(mode)) {
        force = true;
        m_proKey.clear();
        if (mode == ProInsightsView::Mode::Pro) ApplyProHistory();
        m_renderDirty = true;
    }
    if (mode == ProInsightsView::Mode::Hidden && m_insights.model.CurrentTab() == InsightsView::Tab::Coach)
        m_insights.model.SetTab(InsightsView::Tab::Recap);
    if (mode == ProInsightsView::Mode::Preview && entitlement.IsPro())
        pro.SetLockedMessage("This build doesn't include the Pro engine. Install OmniStats from omnistats.org to use Pro.");

    if (m_proJob.valid() && m_proJob.wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
        const auto result = m_proJob.get();
        pro.SetLoading(false);
        if (result && result->key == m_proKey && mode == ProInsightsView::Mode::Pro)
            ApplyProResult(*result);
        else
            force = true;
        m_renderDirty = true;
    }
    if (mode != ProInsightsView::Mode::Pro || !m_dbManager) return;

    const std::string account = EffectivePrimaryId();
    const int64_t session = pro.SelectedCoachSession();
    const int playlist = pro.SelectedCoachPlaylist();
    const int season = m_insights.model.WrappedSeason();
    const std::string key = account + "|" + std::to_string(m_lastInsightsRevision) + "|" + std::to_string(entitlement.checkedAtUnix) + "|" +
                            std::to_string(session) + "|" + std::to_string(playlist) + "|" + std::to_string(season);
    if (account.empty() || (!force && key == m_proKey) || m_proJob.valid()) return;
    m_proKey = key;
    pro.SetLoading(true);
    m_proJob = std::async(std::launch::async, [db = m_dbManager, entitlement, account, session, playlist, season, key] {
        auto out = std::make_shared<ProJobResult>();
        out->key = key;
        auto history = ProInputs::Duo(*db, account);
        for (const auto& m : history.matches)
            out->playlistNames[m.row.playlistId] = m.row.playlist;
        out->trends = ProEngine::BuildTrends(entitlement, {account, history.matches});
        out->duo = ProEngine::BuildDuo(entitlement, history);
        if (session > 0 && playlist >= 0) {
            out->coach = ProEngine::BuildCoachReport(entitlement, ProInputs::Coach(*db, account, session, playlist));
        } else {
            out->coach.locked = false;
            if (session > 0) out->coach.emptyReason = "This session has no saved games the coach can read.";
        }
        if (season > 0)
            out->wrapped = ProEngine::BuildWrappedFull(entitlement, ProInputs::Wrapped(*db, account, season));
        else
            out->wrapped.emptyReason = "Pick a season to see its full Wrapped.";
        return out;
    });
}

void RmlUiController::RefreshProStatus() {
    if (!m_state || !m_state->entitlements) return;
    const auto snapshot = m_state->entitlements->Snapshot();
    const int state = static_cast<int>(snapshot.state);
    if (snapshot.checkedAtUnix == m_proStatusChecked && state == m_proStatusState) return;
    m_proStatusChecked = snapshot.checkedAtUnix;
    m_proStatusState = state;
    if (m_state->ui.showMenu) RebuildSettings();
    if (m_insights.IsVisible()) RefreshPro(true);
}

void RmlUiController::OpenProPricing() {
    std::string url = m_remoteConfig ? m_remoteConfig->GetSnapshot().pro.pricing_url : std::string{};
    if (url.empty()) url = kDefaultPricingUrl;
    const auto result = ShellExecuteA(nullptr, "open", url.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    if (reinterpret_cast<INT_PTR>(result) <= 32) {
        m_systemInterface.SetClipboardText(url);
        ShowToast("Couldn't open the browser. The Pro page link is on your clipboard.", true);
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
    if (std::exchange(m_recapCapturePending, false)) EndCardCapture();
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
    if (!force && snap.revision == m_lastInsightsRevision) {
        RefreshPro(false);
        return;
    }
    m_lastInsightsRevision = snap.revision;
    if (snap.value && !account.empty()) {
        const auto& history = *snap.value;
        m_insights.model.SetHistory(account, true, history.people, history.outcomes, history.mmrContext, history.sessions, history.analyticsMatches);
    } else {
        m_insights.model.SetHistory(account, false, {}, {}, {}, {}, {});
    }
    m_proHistory = !account.empty() ? snap.value : nullptr;
    ApplyProHistory();
    RefreshPro(force);
    m_renderDirty = true;
}

Rml::Element* RmlUiController::CaptureCard() {
    const bool season = m_insights.model.CurrentTab() == InsightsView::Tab::Season;
    return m_insights.Document() && m_insights.IsVisible() ? m_insights.Document()->GetElementById(season ? "season-card" : "recap-card") : nullptr;
}

// The card can be scrolled out of view or taller than the window, so the
// capture frame lays out the card alone in an unclipped window.
void RmlUiController::BeginCardCapture() {
    Rml::Element* node = CaptureCard();
    if (!node) return;
    while (Rml::Element* parent = node->GetParentNode()) {
        if (node->IsClassSet("view-body")) m_cardCaptureScrollTop = node->GetScrollTop();
        if (node->IsClassSet("view-window")) {
            node->SetClass("card-capture", true);
            m_recapCapturePending = true;
            m_renderDirty = true;
            return;
        }
        for (int i = 0; i < parent->GetNumChildren(); ++i) {
            if (Rml::Element* sibling = parent->GetChild(i); sibling != node) sibling->SetClass("capture-hidden", true);
        }
        node = parent;
    }
    EndCardCapture();
}

void RmlUiController::EndCardCapture() {
    auto* document = m_insights.Document();
    if (!document) return;
    Rml::ElementList hidden;
    document->GetElementsByClassName(hidden, "capture-hidden");
    for (auto* element : hidden)
        element->SetClass("capture-hidden", false);
    if (auto* window = document->QuerySelector(".view-window.card-capture")) window->SetClass("card-capture", false);
    if (Rml::Element* card = CaptureCard()) {
        m_context->Update();
        for (Rml::Element* node = card; node; node = node->GetParentNode()) {
            if (!node->IsClassSet("view-body")) continue;
            node->SetScrollTop(m_cardCaptureScrollTop);
            break;
        }
    }
}

void RmlUiController::ExportCard() {
    m_recapCapturePending = false;
    const bool season = m_insights.model.CurrentTab() == InsightsView::Tab::Season;
    Rml::Element* card = CaptureCard();
    RmlCapture::Image image;
    std::string error = "The card isn't open.";
    bool captured = false;
    if (card && m_d3dContext) {
        const Rml::Vector2f offset = card->GetAbsoluteOffset(Rml::BoxArea::Border);
        const Rml::Vector2f size = card->GetBox().GetSize(Rml::BoxArea::Border);
        captured = RmlCapture::ReadBoundRenderTargetRegion(m_d3dContext, static_cast<int>(std::floor(offset.x)), static_cast<int>(std::floor(offset.y)),
                                                           static_cast<int>(std::ceil(size.x)), static_cast<int>(std::ceil(size.y)),
                                                           card->GetComputedValues().border_top_left_radius(), image, error);
    }
    EndCardCapture();
    if (!card || !m_d3dContext) return;
    if (season) {
        if (captured && RmlCapture::CopyToClipboard(m_systemInterface.Window(), image, error))
            ShowToast("Copied the season card to the clipboard.");
        else
            ShowToast("Couldn't copy the season card: " + error, true);
        return;
    }
    const std::wstring path = RmlCapture::NewPicturePath(L"OmniStats-recap");
    if (!captured || !RmlCapture::SavePng(image, path, error)) {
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
    } else if (action == "recap-export" || action == "season-export") {
        BeginCardCapture();
    } else if (action == "season-share-wrapped") {
        ShareSeasonWrapped();
    } else if (action == "season-select") {
        m_seasonRecapSelection = std::max(0, std::atoi(Attribute(target, "data-season").c_str()));
        RefreshInsights(true);
        if (auto* body = m_insights.Document() ? m_insights.Document()->GetElementById("season-body") : nullptr) body->SetScrollTop(0.0f);
        m_renderDirty = true;
    } else if (action == "season-history") {
        const std::string filter = m_insights.model.SeasonHistoryFilter();
        if (filter.empty()) return true;
        HideInsights();
        ShowHistory();
        m_history.model.SetDateFilter(filter);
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
    } else if (action == "pro-open-pricing") {
        OpenProPricing();
    } else if (action == "optin-enable") {
        Config::Update([](ConfigData& c) { c.optin_summaries = true; });
        m_config = Config::Read();
        m_proCompareAtMs = 0;
        ShowToast("Match summary sharing is on. Turn it off any time in Settings > Data.");
    } else if (action == "pro-refresh") {
        if (m_state && m_state->entitlements) m_state->entitlements->RequestRefresh();
        ShowToast("Checking your Pro status...");
    } else if (action == "coach-prev-session" || action == "coach-next-session") {
        if (m_insights.model.Pro().StepCoachSession(action == "coach-prev-session" ? 1 : -1)) {
            ApplyProHistory();
            RefreshPro(true);
            m_renderDirty = true;
        }
    } else if (action == "coach-playlist") {
        if (m_insights.model.Pro().SelectCoachPlaylist(Attribute(target, "data-playlist"))) {
            RefreshPro(true);
            m_renderDirty = true;
        }
    } else if (action == "pro-trend-metric") {
        m_insights.model.Pro().SetTrendMetric(Attribute(target, "data-metric"));
        m_renderDirty = true;
    } else if (action == "pro-trend-playlist") {
        m_insights.model.Pro().SetTrendPlaylist(Attribute(target, "data-playlist"));
        m_renderDirty = true;
    } else {
        return false;
    }
    return true;
}
