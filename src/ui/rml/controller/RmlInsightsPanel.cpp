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
#include <iostream>
#include <span>

#include "core/config/StatsApiConfig.hpp"
#include "core/game/ReplayBoost.hpp"
#include "core/pro/EntitlementService.hpp"
#include "core/session/SessionCore.hpp"
#include "database/DatabaseManager.hpp"
#include "network/api/RemoteConfig.hpp"
#include "network/api/ReplayWatcher.hpp"
#include "network/telemetry/MatchSummary.hpp"
#include "network/telemetry/SummaryService.hpp"
#include "platform/KeyPressSimulator.hpp"
#include "pro/ProInputs.hpp"
#include "ui/rml/backend/RmlCapture.hpp"
#include "ui/rml/backend/RecapExport.hpp"
#include "ui/WrappedCardImage.hpp"
#include "ui/window/ForegroundDetector.hpp"
#include "ui/window/KeyNames.hpp"
#include "ui/rml/controller/RmlUiHelpers.hpp"
#include "ui/rml/controller/UiMotion.hpp"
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

}

struct RmlUiController::ProReportCache {
    ProReports displayed;
    // Only the single outstanding report worker touches the match list.
    ProEngine::DuoInput history;
    std::map<int, std::string> playlistNames;
    int mainPlaylist = -1;
    std::atomic<bool> coachingChanged = false;
};

struct RmlUiController::ProJobResult {
    std::string key;
    std::shared_ptr<ProReportCache> cache;
    ProReports work;
    int commandRevision = 0;
    std::optional<ProProgress::CoachingReport> coachingRecord;
    ProEngine::CoachReport coach;
    std::vector<ProOption> coachPlaylists;
    int coachPlaylist = -1;
    ProEngine::ProTrendsReport trends;
    std::optional<ProEngine::FieldMapsReport> fieldMaps;
    ProEngine::ReplayHabitsReport replayHabits;
    ProEngine::DuoReport duo;
    ProReplayHabitsView::ReplayFiles habitFiles;
    ProEngine::WrappedFull wrapped;
    std::optional<ProChallengeState> challenge;
    std::vector<ProChallengeState> pastChallenges;
    std::string challengeMessage;
    ProEngine::RoadmapReport roadmap;
    int roadmapPlaylist = -1;
    uint64_t targetRevision = 0;

    void CompareTarget(const EntitlementSnapshot& entitlement, const std::shared_ptr<SummaryService>& summaries) {
        if (!summaries || roadmap.locked || roadmap.targetTier == 0) return;
        targetRevision = summaries->TargetRevision();
        const auto benchmark = summaries->RequestTarget(roadmapPlaylist, MatchSummary::RankGroup(roadmap.targetRank));
        ProEngine::CompareRoadmap(entitlement, roadmap, *benchmark);
    }
};

struct RmlUiController::ProSetupResult {
    std::string key;
    ReplayCoverage replays;
    std::optional<FreeCoachReport> freeCoach;
};

void RmlUiController::RefreshProSetup(const EntitlementSnapshot& entitlement, bool force) {
    auto& pro = m_insights.model.Pro();
    const auto mode = pro.GetMode();
    const std::string account = EffectivePrimaryId();
    const bool active = mode != ProInsightsView::Mode::Hidden && m_dbManager && !account.empty() && account == m_insightsAccount;
    if (m_proFreeNextAt && std::time(nullptr) >= m_proFreeNextAt) {
        m_proSetupKey.clear();
        m_proFreeNextAt = 0;
        pro.SetFreeCoach({});
        m_renderDirty = true;
    }
    const std::string key = active ? account + "|" + std::to_string(static_cast<int>(mode)) + "|" + std::to_string(entitlement.offerEnabled) + "|" +
                                         std::to_string(m_lastInsightsRevision) + "|" + std::to_string(std::time(nullptr) / 3600)
                                   : "";
    if (m_proSetupJob.valid() && m_proSetupJob.wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
        const auto result = m_proSetupJob.get();
        if (active && result->key == key) {
            m_replayCoverage = result->replays;
            if (result->freeCoach) {
                m_proFreeNextAt = result->freeCoach->nextAtUnix;
                pro.SetFreeCoach(*result->freeCoach);
            }
            m_renderDirty = true;
        } else {
            m_proSetupKey.clear();
        }
    }
    const bool saveKey = IsValidSaveReplayKey(m_config.key_save_replay);
    if (pro.ReplayHabits().SetSetup({m_habitFiles, m_config.analyze_saved_replays, m_config.auto_save_replays,
                                     saveKey ? GetKeyDisplayName(m_config.key_save_replay) : std::string{}}))
        m_renderDirty = true;
    if (pro.Overview().SetReplaySetup({active ? m_replayCoverage : ReplayCoverage{}, m_config.analyze_saved_replays, m_config.auto_save_replays, saveKey}))
        m_renderDirty = true;
    if (!active || m_proHistoryLoading || m_proSetupJob.valid() || key == m_proSetupKey) return;
    if (!force && m_snap.live->inMatch && !m_proPanel.IsVisible() && m_insights.model.CurrentTab() != InsightsView::Tab::Coach) return;
    m_proSetupKey = key;
    const bool free = mode == ProInsightsView::Mode::Preview && ProEngine::Available() && !entitlement.IsPro();
    m_proSetupJob = std::async(std::launch::async, [db = m_dbManager, entitlement, account, key, free] {
        auto out = std::make_shared<ProSetupResult>();
        out->key = key;
        try {
            out->replays = ProInputs::Replays(*db, account);
            if (free) out->freeCoach = ProInputs::FreeCoach(*db, entitlement, account, std::time(nullptr));
        } catch (const std::exception& e) {
            // Free players reach this too, so an unreadable database only hides the cards.
            std::cerr << "[Pro] Couldn't read replay coverage or the free report: " << e.what() << "\n";
        }
        return out;
    });
}

void RmlUiController::ApplyProResult(ProJobResult& result) {
    auto& pro = m_insights.model.Pro();
    auto& displayed = result.cache->displayed;
    const auto& names = result.cache->playlistNames;
    auto& work = result.work;
    if (work.challenges) {
        if (m_telemetry && std::ranges::any_of(result.pastChallenges, [](const auto& past) {
                return past.challenge.status == ProProgress::ChallengeStatus::Completed || past.challenge.status == ProProgress::ChallengeStatus::Failed;
            }))
            m_telemetry->RecordMilestone(TelemetryManager::Milestone::ChallengeFinished);
        pro.SetChallenges(result.challenge, result.pastChallenges, names, result.challengeMessage);
        m_scrollToChallengeError = !result.challengeMessage.empty();
        displayed.challenges = true;
    }
    if (work.coach) {
        pro.SetCoachPlaylists(std::move(result.coachPlaylists), std::to_string(result.coachPlaylist));
        pro.SetCoach(result.coach);
        displayed.coach = work.coach;
        displayed.coach->playlist = result.coachPlaylist;
        m_proCoachToSave = std::move(result.coachingRecord);
    }
    if (work.trends) {
        pro.SetLockedMessage(result.trends.locked ? "Refresh your Pro status in Settings > Accounts to see your reports." : "");
        pro.SetTrends(result.trends);
        displayed.trends = true;
    }
    if (work.duo) {
        pro.SetDuo(result.duo, names);
        displayed.duo = std::move(work.duo);
    }
    if (work.wrapped) {
        pro.SetWrapped(result.wrapped, names);
        displayed.wrapped = work.wrapped;
    }
    if (work.roadmap) {
        m_proTargetRevision = result.targetRevision;
        m_proRoadmap = std::move(result.roadmap);
        pro.SetRoadmap(m_proRoadmap, result.roadmapPlaylist);
        displayed.roadmap = result.roadmapPlaylist;
    }
}

void RmlUiController::RecordShownCoaching() {
    const bool panel = m_proPanel.IsVisible();
    if (!panel && (!m_insights.IsVisible() || m_insights.model.CurrentTab() != InsightsView::Tab::Coach)) return;
    auto& pro = m_insights.model.Pro();
    if ((panel && pro.Overview().Page() != "coach") || m_insightsAccount != EffectivePrimaryId()) return;
    if (m_telemetry && (pro.FreeCoachReady() || (pro.GetMode() == ProInsightsView::Mode::Pro && !pro.CoachFindings().empty()))) {
        const auto milestone = pro.FreeCoachReady() ? TelemetryManager::Milestone::FreeCoachReport : TelemetryManager::Milestone::ProCoachReport;
        if (!m_telemetry->HasMilestone(milestone)) m_telemetry->RecordMilestone(milestone);
    }
    if (!m_proCoachToSave || !m_proReports || m_proHistoryLoading || !m_dbManager || !m_state || !m_state->entitlements) return;
    if (pro.GetMode() != ProInsightsView::Mode::Pro || !m_state->entitlements->Snapshot().IsPro() ||
        m_proCoachToSave->account != EffectivePrimaryId() || m_proCoachToSave->playlistId != pro.SelectedCoachPlaylist()) return;

    const auto& findings = m_proCoachToSave->findings;
    const auto goal = std::ranges::find_if(findings, [](const auto& f) { return !f.practice.empty(); });
    if (goal != findings.end()) {
        auto* doc = panel ? m_proPanel.Document() : m_insights.Document();
        auto* drill = doc->QuerySelector("[data-coach-goal='" + goal->id + "']");
        if (!drill || !drill->IsVisible(true)) return;
        // A bound drill can still be below the scroll viewport or covered by another window.
        auto* hit = m_context->GetElementAtPoint({drill->GetAbsoluteLeft() + drill->GetClientWidth() * 0.5f,
                                                  drill->GetAbsoluteTop() + drill->GetClientHeight() * 0.5f});
        while (hit && hit != drill)
            hit = hit->GetParentNode();
        if (!hit) return;
    }
    m_dbManager->AsyncAfterQueuedSaves([db = m_dbManager.get(), cache = std::weak_ptr(m_proReports),
                                        saved = std::move(*m_proCoachToSave), shown = std::time(nullptr)]() mutable {
        if (ProInputs::SaveShownCoaching(*db, std::move(saved), shown)) {
            if (const auto reports = cache.lock()) reports->coachingChanged = true;
        }
    });
    m_proCoachToSave.reset();
}

void RmlUiController::RefreshComparison(const EntitlementSnapshot& entitlement) {
    if (!m_state || !m_state->summaries || m_insights.model.CurrentTab() != InsightsView::Tab::Playstyle) return;
    const int64_t now = SteadyNowMs();
    if (now - m_proCompareAtMs < 1000) return;
    m_proCompareAtMs = now;
    const auto bench = m_state->summaries->Snapshot(EffectivePrimaryId());
    ProComparisonInput in;
    in.state = static_cast<ProComparisonInput::State>(bench.state);
    in.playlist = bench.playlist == 10 ? "1v1" : bench.playlist == 11 ? "2v2"
                                             : bench.playlist == 13   ? "3v3"
                                                                      : "";
    in.rankGroup = bench.rankGroup;
    for (const auto& [key, p] : bench.metrics)
        in.percentiles[key] = {p.p5, p.p10, p.p25, p.p50, p.p75, p.p90, p.p95};
    in.yours = bench.yours;
    in.samples = bench.samples;
    in.matches = bench.matches;
    in.pro = entitlement.IsPro();
    in.offerEnabled = entitlement.offerEnabled;
    in.optedIn = m_config.optin_summaries;
    m_insights.model.Pro().SetComparison(in);
    if (!m_insights.model.Pro().CompareRows().empty()) m_insightsMotion.Ready(InsightsMotion::Comparison);
    m_renderDirty = true;
}

void RmlUiController::RefreshPro(bool force) {
    m_insights.model.SetImperialUnits(m_config.imperial_units);
    auto& pro = m_insights.model.Pro();
    const auto entitlement = m_state && m_state->entitlements ? m_state->entitlements->Snapshot() : EntitlementSnapshot{};
    RefreshComparison(entitlement);
    const auto mode = ProInsightsView::ModeFor(entitlement, ProEngine::Available());
    if (m_proPanel.IsVisible() && pro.Overview().SetAccount(entitlement, std::time(nullptr))) m_renderDirty = true;
    if (pro.SetMode(mode)) {
        m_proRankGoal.reset();
        m_proChallengeCommand.reset();
        force = true;
        m_proKey = {};
        m_proMapsKey.clear();
        m_proSetupKey.clear();
        m_proFreeNextAt = 0;
        m_proReports.reset();
        m_proCoachToSave.reset();
        m_proRoadmap = {};
        m_habitFiles = {};
        m_replayCoverage = {};
        m_renderDirty = true;
    }
    if (mode == ProInsightsView::Mode::Hidden && m_insights.model.CurrentTab() == InsightsView::Tab::Coach)
        m_insights.model.SetTab(InsightsView::Tab::Recap);
    if (mode == ProInsightsView::Mode::Preview)
        pro.SetLockedMessage(entitlement.IsPro() ? "This build doesn't include the Pro engine. Install OmniStats from omnistats.org to use Pro." : "");
    RefreshProSetup(entitlement, force);

    if (mode == ProInsightsView::Mode::Pro && m_insights.model.CurrentTab() == InsightsView::Tab::Coach &&
        !m_insights.model.RecapHasGames() && m_insights.model.OpenSession(0)) {
        m_insightsShowsEndedSession = m_insights.model.ViewingArchivedSession();
        m_insights.model.SetTab(InsightsView::Tab::Coach);
    }
    const auto& session = m_insights.model.DisplayedRecap();
    const auto& account = EffectivePrimaryId();
    const bool active = mode == ProInsightsView::Mode::Pro && m_dbManager && !account.empty() && account == m_insightsAccount;
    if (!active && !m_proJob.valid()) return;
    if (active && m_proKey.Changed(account, m_lastInsightsRevision, entitlement.checkedAtUnix, std::time(nullptr))) {
        m_proReports = std::make_shared<ProReportCache>();
        m_proCoachToSave.reset();
        m_proRoadmap = {};
        m_proMapsKey.clear();
        pro.SetCoach({.locked = false});
    }
    const ProReports::Session coachKey{session.id, session.startedAtUnix, session.endedAtUnix, session.Games(),
                                       pro.SelectedCoachPlaylist(), m_insights.model.DisplayedIsLive()};
    if (m_proReports && m_proReports->displayed.coach && *m_proReports->displayed.coach != coachKey) {
        m_proReports->displayed.coach.reset();
        m_proCoachToSave.reset();
        pro.SetCoach({.locked = false});
        m_renderDirty = true;
    }
    const ProReports::Party duoKey{pro.PartySort(), pro.PartySeason(), pro.PartyDays()};
    const int roadmapPlaylist = pro.SelectedRoadmapPlaylist();
    const int season = m_insights.model.WrappedSeason();
    auto& maps = pro.FieldMaps();
    const bool showMaps = active && pro.Overview().ShowsFieldReports();
    const std::string mapsKey = showMaps ? std::to_string(maps.Playlist()) + "|" + std::to_string(maps.Days()) : "";
    if (m_proJob.valid()) {
        if (m_proJob.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return;
        const auto result = m_proJob.get();
        pro.SetLoading(false);
        m_renderDirty = true;
        if (result && result->fieldMaps) {
            if (showMaps && result->cache == m_proReports && result->key == mapsKey) {
                maps.SetReport(*result->fieldMaps);
                pro.ReplayHabits().SetReport(result->replayHabits);
                m_habitFiles = result->habitFiles;
                m_proMapsKey = mapsKey;
                pro.SetLockedMessage(result->fieldMaps->locked ? "Refresh your Pro status in Settings > Accounts to see your reports." : "");
            }
        } else if (active && result && result->cache == m_proReports && result->commandRevision == m_proChallengeRevision) {
            auto& work = result->work;
            if (work.coach && *work.coach != coachKey) work.coach.reset();
            if (work.duo && *work.duo != duoKey) work.duo.reset();
            if (work.roadmap && *work.roadmap != roadmapPlaylist) work.roadmap.reset();
            if (work.wrapped && *work.wrapped != season) work.wrapped.reset();
            ApplyProResult(*result);
            m_insightsMotion.Ready(InsightsMotion::Report);
            if (!showMaps && work != ProReports{}) return;
        }
    }
    if (!active || m_proHistoryLoading) return;
    if (showMaps && !m_proChallengeCommand && !m_proRankGoal) {
        if (mapsKey == m_proMapsKey) return;
        pro.SetLoading(true);
        m_renderDirty = true;
        m_proJob = std::async(std::launch::async, [db = m_dbManager, cache = m_proReports, entitlement, account, id = maps.Playlist(), days = maps.Days(), mapsKey] {
            auto out = std::make_shared<ProJobResult>();
            out->cache = cache;
            out->key = mapsKey;
            const auto input = ProInputs::FieldMaps(*db, account, id, days);
            out->fieldMaps = ProEngine::BuildFieldMaps(entitlement, input);
            out->replayHabits = ProEngine::BuildReplayHabits(entitlement, input);
            // input.replays covers every account on this PC.
            out->habitFiles.saved = std::ranges::any_of(input.matches, [&](const auto& match) { return input.replays.contains(match.matchId); });
            out->habitFiles.waiting = !db->ListReplaysNeedingAnalysis(kReplayAnalysisVersion, 1).empty();
            return out;
        });
        return;
    }
    using Tab = InsightsView::Tab;
    const auto tab = m_insights.model.CurrentTab();
    const auto& page = pro.Overview().Page();
    const bool overview = page == "overview";
    const bool coach = page.empty() ? tab == Tab::Coach : page == "coach";
    auto& displayed = m_proReports->displayed;
    if (!coach && m_proReports->coachingChanged.exchange(false)) {
        displayed.roadmap.reset();
        displayed.trends = false;
    }
    if (m_proChallengeCommand) displayed.challenges = displayed.trends = false;
    if (m_proRankGoal) displayed.roadmap.reset();

    ProReports wanted;
    if (coach || overview || (tab == Tab::Recap && !m_snap.live->inMatch && session.Games() > 0)) wanted.coach = coachKey;
    if (overview || tab == Tab::People) wanted.duo = duoKey;
    if (tab == Tab::Season) wanted.wrapped = season;
    if (overview || page == "weekly" || page == "roadmap" || (page.empty() && coach) || m_proRankGoal) wanted.roadmap = roadmapPlaylist;
    wanted.challenges = overview || coach || page == "roadmap" || page == "challenges" || m_proChallengeCommand.has_value();
    wanted.trends = overview || page == "weekly" || tab == Tab::Trends;
    const auto work = wanted.Missing(displayed);
    if (work == ProReports{}) {
        if (wanted.roadmap && m_proRoadmap.targetTier > 0 && m_state->summaries && m_proTargetRevision != m_state->summaries->TargetRevision()) {
            m_proJob = std::async(std::launch::async, [cache = m_proReports, entitlement, summaries = m_state->summaries, roadmapPlaylist,
                                                       revision = m_proChallengeRevision, roadmap = m_proRoadmap]() mutable {
                auto out = std::make_shared<ProJobResult>();
                out->cache = std::move(cache);
                out->commandRevision = revision;
                out->work.roadmap = roadmapPlaylist;
                out->roadmapPlaylist = roadmapPlaylist;
                out->roadmap = std::move(roadmap);
                out->CompareTarget(entitlement, summaries);
                return out;
            });
        }
        return;
    }
    pro.SetLoading(true);
    SessionRecap selection;
    if (work.coach) {
        m_proCoachToSave.reset();
        pro.SetCoach({.locked = false});
        selection = {.endedAtUnix = session.endedAtUnix, .id = session.id, .account = session.account, .startedAtUnix = session.startedAtUnix, .matchGuids = session.matchGuids};
    }
    m_renderDirty = true;
    m_proJob = std::async(std::launch::async, [db = m_dbManager, entitlement, account, session = std::move(selection), cache = m_proReports,
                                               work, revision = m_proChallengeRevision, summaries = m_state->summaries,
                                               command = std::exchange(m_proChallengeCommand, std::nullopt),
                                               rankGoal = std::exchange(m_proRankGoal, std::nullopt)] {
        auto out = std::make_shared<ProJobResult>();
        out->cache = cache;
        out->work = work;
        out->commandRevision = revision;
        if (rankGoal) ProInputs::SetRankGoal(*db, account, rankGoal->playlistId, rankGoal->tier);
        if (command && command->cancel) {
            ProInputs::CancelChallenge(*db, account);
        } else if (command) {
            const auto plan = ProInputs::StartChallenge(*db, entitlement, account, command->finding, command->playlistId, command->games);
            if (!plan.challenge)
                out->challengeMessage = ProInsightsView::ChallengeUnavailable(plan, command->finding, command->playlistId);
        }
        if (work.challenges) {
            out->challenge = ProInputs::SyncChallenge(*db, account);
            out->pastChallenges = ProInputs::PastChallenges(*db, account, 5);
        }
        auto& history = cache->history;
        if (history.primaryId.empty()) {
            history = ProInputs::Duo(*db, account);
            for (const auto& m : history.matches)
                cache->playlistNames[m.row.playlistId] = m.row.playlist;
            cache->mainPlaylist = ProInputs::DefaultRoadmapPlaylist(history.matches);
        }
        if (work.duo) {
            const auto& party = *work.duo;
            history.options = {};
            if (party.sort == "rate") history.options.sort = ProEngine::DuoOptions::Sort::WinRate;
            if (party.sort == "recent") history.options.sort = ProEngine::DuoOptions::Sort::Recent;
            if (party.sort == "mmr") history.options.sort = ProEngine::DuoOptions::Sort::Mmr;
            if (party.days) history.options.sinceUnix = std::time(nullptr) - party.days * 86400LL;
            if (!party.season.empty()) history.options.season = history.currentSeason - (party.season == "last_season" ? 1 : 0);
            if (!party.season.empty() && history.options.season <= 0)
                out->duo = {.locked = false, .emptyReason = "Season dates unavailable. Choose a date range instead."};
            else
                out->duo = ProEngine::BuildDuo(entitlement, history);
        }
        if (work.roadmap) {
            out->roadmapPlaylist = *work.roadmap >= 0 ? *work.roadmap : cache->mainPlaylist;
            out->roadmap = ProEngine::BuildRoadmap(entitlement, ProInputs::Roadmap(*db, account, out->roadmapPlaylist, history.matches));
            out->CompareTarget(entitlement, summaries);
        }
        if (work.trends || work.coach) {
            ProEngine::TrendsInput trends{account, std::move(history.matches), cache->mainPlaylist, std::time(nullptr)};
            if (work.trends) {
                ProInputs::LoadWeeklyHistory(*db, trends);
                out->trends = ProEngine::BuildTrends(entitlement, trends);
            }
            if (work.coach) {
                auto input = ProInputs::Coach(trends, session, work.coach->playlist);
                input.sessionInProgress = work.coach->live;
                for (const int id : input.playlists)
                    out->coachPlaylists.push_back({std::to_string(id), cache->playlistNames.at(id)});
                out->coachPlaylist = input.playlists.empty() ? -1 : input.playlistId;
                ProInputs::LoadCoachingHistory(*db, input);
                out->coach = ProEngine::BuildCoachReport(entitlement, input);
                out->coachingRecord = ProInputs::CoachingRecord(input, out->coach);
            }
            history.matches = std::move(trends.matches);
        }
        if (work.wrapped) {
            if (*work.wrapped > 0)
                out->wrapped = ProEngine::BuildWrappedFull(entitlement, ProInputs::Wrapped(*db, history, *work.wrapped));
            else
                out->wrapped.emptyReason = "Pick a season to see its full Wrapped.";
        }
        return out;
    });
}

void RmlUiController::RefreshProStatus() {
    if (!m_state || !m_state->entitlements) return;
    const auto snapshot = m_state->entitlements->Snapshot();
    if (m_proPricingUntil) {
        const auto now = SteadyNowMs();
        if (now >= m_proPricingUntil) {
            m_proPricingUntil = 0;
        } else if (snapshot.IsPro()) {
            m_proPricingUntil = 0;
            if (m_proStatusState != static_cast<int>(EntitlementSnapshot::State::Active))
                ShowToast(snapshot.status == "trialing" ? "Your trial is active." : "Your subscription is active.", Toast::Event, "OmniStats Pro");
        } else if (HWND foreground = GetForegroundWindow()) {
            char name[128]{};
            GetClassNameA(foreground, name, sizeof name);
            const bool back = foreground == m_systemInterface.Window() || IsRocketLeagueWindow(name, {});
            if (back && m_proPricingAway) {
                m_state->entitlements->RefreshAfterCheckout();
                m_proPricingAway = false;
                m_proPricingUntil = now + 60000;
            } else if (!back) {
                m_proPricingAway = true;
            }
        }
    }
    const int state = static_cast<int>(snapshot.state);
    const bool visible = ProInsightsView::ModeFor(snapshot, ProEngine::Available()) != ProInsightsView::Mode::Hidden;
    const bool entryChanged = visible != m_proEntryVisible;
    if (snapshot.checkedAtUnix == m_proStatusChecked && state == m_proStatusState && !entryChanged) return;
    m_proEntryVisible = visible;
    if (!visible && m_proPanel.IsVisible()) HideProPanel();
    m_proStatusChecked = snapshot.checkedAtUnix;
    m_proStatusState = state;
    if (m_state->ui.showMenu && entryChanged) m_deferredSettingsRefresh = true;
}

void RmlUiController::RefreshChallengeNote() {
    const auto& live = *m_snap.live;
    if (!m_challengeNoteSequence) m_challengeNoteSequence = live.summarySequence;
    if (live.summarySequence != *m_challengeNoteSequence && !m_challengeNote.valid()) {
        m_challengeNoteSequence = live.summarySequence;
        const auto entitlement = m_state && m_state->entitlements ? m_state->entitlements->Snapshot() : EntitlementSnapshot{};
        const std::string account = EffectivePrimaryId();
        if (m_dbManager && !account.empty() && ProInsightsView::ModeFor(entitlement, ProEngine::Available()) == ProInsightsView::Mode::Pro) {
            auto promise = std::make_shared<std::promise<std::string>>();
            m_challengeNote = promise->get_future();
            m_dbManager->AsyncAfterQueuedSaves([db = m_dbManager.get(), account, promise] {
                const auto state = ProInputs::SyncChallenge(*db, account);
                promise->set_value(state ? ProInsightsView::ChallengeNote(*state) : std::string{});
            });
        }
    }
    // Held until the player is out of the match.
    if (!m_challengeNote.valid() || live.inMatch || m_challengeNote.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return;
    try {
        if (auto note = m_challengeNote.get(); !note.empty()) ShowToast(std::move(note), Toast::Event, "Coach");
    } catch (const std::future_error&) {
        // The queue dropped the job during shutdown.
    }
}

void RmlUiController::RefreshReplaySaveNote() {
    if (!m_state || m_snap.live->inMatch) return;
    const int missed = m_state->status->replaySaveMissedKey.load(std::memory_order_relaxed);
    if (missed == m_replaySaveNotedKey) return;
    m_replaySaveNotedKey = missed;
    if (missed != 0 && missed == m_config.key_save_replay)
        ShowToast("Rocket League didn't save the replay. Set Save Replay in its controls to " + GetKeyDisplayName(missed) + ", or change the key in Settings > Replays.", Toast::Error);
}

void RmlUiController::WatchPlay(const ProEngine::HabitMoment& moment) {
    if (m_snap.live->inMatch && !m_snap.live->nonLiveReplayActive) {
        ShowToast("Finish your match first, then press Watch.");
        return;
    }
    ReplayWatcher::Target target{.matchGuid = moment.matchGuid, .primaryId = EffectivePrimaryId(), .frame = moment.at.frame};
    StartBackgroundTask("Opening the replay in Rocket League...", [this, db = m_dbManager, target = std::move(target), host = m_config.host, iniPath = m_config.rocket_league_stats_api_config_path](std::stop_token stop) mutable -> std::function<void()> {
        const auto fail = [this](const char* message) {
            return [this, message] { ShowToast(message, Toast::Error); };
        };
        target.file = ProInputs::LocalReplay(*db, target.matchGuid);
        if (target.file.empty()) return fail("That replay is no longer on this PC.");
        if (!StatsApiConfig::IsRocketLeagueRunning()) return fail("Open Rocket League first, then press Watch.");
        const int port = StatsApiConfig::WebPort(iniPath);
        if (port <= 0) return fail("Rocket League's WebPort is turned off. Set WebPort=49124 in TAStatsAPI.ini and restart the game.");
        switch (ReplayWatcher::Watch(target, host, port, stop)) {
        case ReplayWatcher::Result::Unreachable:
            return fail("Couldn't reach Rocket League. Restart the game and try again.");
        case ReplayWatcher::Result::InMatch:
            return fail("Finish your match first, then press Watch.");
        case ReplayWatcher::Result::NotOpened:
            return fail("Rocket League didn't open the replay. Go to the main menu and try again.");
        case ReplayWatcher::Result::SeekFailed:
            return fail("The replay opened, but Rocket League didn't jump to this play. Try Watch again.");
        case ReplayWatcher::Result::CameraFailed:
            return fail("The replay opened, but the camera didn't follow you. Select your player in the replay.");
        case ReplayWatcher::Result::ResumeFailed:
            return fail("Rocket League didn't resume the replay. Press Play in the replay controls.");
        case ReplayWatcher::Result::Cancelled:
            return {};
        case ReplayWatcher::Result::Playing:
            break;
        }
        return [this] {
            if (!m_config.second_monitor_mode) m_state->ui.showMenu = false;
            if (const HWND game = FindRocketLeagueWindow()) {
                if (IsIconic(game)) ShowWindow(game, SW_RESTORE);
                SetForegroundWindow(game);
            }
        };
    });
}

void RmlUiController::OpenProPricing() {
    std::string url = m_remoteConfig ? m_remoteConfig->GetSnapshot().pro.pricing_url : std::string{};
    if (url.empty()) url = kDefaultPricingUrl;
    if (m_state && m_state->entitlements && !m_state->entitlements->Snapshot().IsPro()) {
        m_proPricingAway = false;
        m_proPricingUntil = SteadyNowMs() + 30 * 60 * 1000;
    }
    if (!m_systemInterface.OpenBrowser(url)) {
        if (m_systemInterface.TrySetClipboardText(url))
            ShowToast("Couldn't open the browser. Pro page link copied.", Toast::Error);
        else
            ShowToast("Couldn't open the browser or copy the Pro page link. Try again.", Toast::Error);
    }
}

void RmlUiController::OpenInsights() {
    if (m_telemetry) m_telemetry->RecordMilestone(TelemetryManager::Milestone::SessionInsights);
    ShowInsights(m_insights.model.CurrentTab(), false);
}

void RmlUiController::ShowInsights(InsightsView::Tab tab, bool endedSession) {
    if (!m_insights.Document()) return;
    if (m_proPanel.IsVisible()) HideProPanel(PanelExit::Switch);
    // After a reset the live session is empty; the session that just ended is
    // the useful recap.
    m_insightsShowsEndedSession = endedSession ||
                                  (m_snap.live->sessionTotals.wins + m_snap.live->sessionTotals.losses == 0 && m_snap.live->lastSessionRecap.valid);
    m_sessionRecapDismissAtMs = endedSession ? std::optional<int64_t>(SteadyNowMs() + kSessionRecapIdleTimeoutMs) : std::nullopt;
    m_insights.model.ClearArchivedSelection();
    m_insights.model.SetTab(tab);
    RefreshInsights(true);
    m_insights.Show();
    if (endedSession)
        m_insightsMotion.Reset();
    else
        m_insightsMotion.Open(m_insights.model.CurrentTab());
    if (m_insights.model.CurrentTab() == InsightsView::Tab::Recap)
        m_recapMotion.Enter(m_insights.model);
    else
        m_recapMotion.Reset(m_insights.model);
    // Onboarding stays on top if both are open.
    m_onboarding.Raise();
    m_renderDirty = true;
}

void RmlUiController::HideInsights(PanelExit exit) {
    m_insightsMotion.Reset();
    m_recapMotion.Reset(m_insights.model);
    if (auto* doc = m_insights.Document()) UiMotion::Finish(*doc);
    m_insights.model.Review().Hover(-1);
    if (m_sessionRecapDismissAtMs || exit == PanelExit::Switch)
        m_insights.Hide();
    else
        m_insights.Dismiss();
    m_seasonRecapSelection = 0;
    m_sessionRecapDismissAtMs.reset();
    m_insightsShowsEndedSession = false;
    m_recapCapturePending = false;
    m_proFreeRecapSession = 0;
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
    if (season.value) m_insightsMotion.Ready(InsightsMotion::Season);
    m_renderDirty = true;
}

void RmlUiController::RefreshInsights(bool force) {
    if (!m_state) return;
    const std::string account = EffectivePrimaryId();
    const bool accountChanged = m_insightsAccount != account;
    if (accountChanged) {
        m_insightsAccount = account;
        m_proCompareAtMs = 0;
        m_proKey = {};
        m_proReports.reset();
        m_proCoachToSave.reset();
        m_proFreeRecapSession = 0;
        m_proChallengeCommand.reset();
        m_proRankGoal.reset();
        m_proSetupKey.clear();
        m_proFreeNextAt = 0;
        m_replayCoverage = {};
        m_habitFiles = {};
        m_insights.model.Pro().SetMode(ProInsightsView::Mode::Hidden);
        m_insights.model.ClearArchivedSelection();
        m_insightsShowsEndedSession = m_snap.live->lastSessionRecap.valid &&
                                      m_snap.live->sessionTotals.wins + m_snap.live->sessionTotals.losses == 0;
        if (m_insights.IsVisible() || m_proPanel.IsVisible()) m_seasonRecapSelection = 0;
    }
    force = force || accountChanged;
    if (m_insights.model.CurrentTab() == InsightsView::Tab::Season)
        RefreshInsightsSeason(force, static_cast<int64_t>(std::time(nullptr)));
    if (force || m_lastRecapGameVersion != m_lastGameVersion) {
        m_lastRecapGameVersion = m_lastGameVersion;
        SessionRecap liveRecap{true, m_snap.live->lastMatchEndedAtUnix, m_snap.live->sessionTotals, m_snap.live->sessionGamemodes};
        liveRecap.account = account;
        liveRecap.startedAtUnix = m_snap.live->sessionStartedAtUnix;
        liveRecap.matchGuids = m_snap.live->sessionMatchGuids;
        m_insights.model.SetLiveAndEndedSession(liveRecap, m_snap.live->lastSessionRecap, m_insightsShowsEndedSession);
        m_renderDirty = true;
    }

    const auto snap = m_dbManager ? m_dbManager->InsightsModel().Use(account) : database::ReadSnapshot<InsightsHistory>{};
    m_proHistoryLoading = snap.state == database::ReadState::Loading;
    if (!force && (snap.revision == m_lastInsightsRevision || (snap.state == database::ReadState::Loading && snap.value))) {
        RefreshRecapMatches();
        RefreshPro(false);
        return;
    }
    m_lastInsightsRevision = snap.revision;
    if (snap.value && !account.empty()) {
        const auto& history = *snap.value;
        m_insights.model.SetHistory(account, true, history.people, history.outcomes, history.mmrContext, history.sessions, history.analyticsMatches);
        m_insightsMotion.Ready(InsightsMotion::History);
    } else {
        m_insights.model.SetHistory(account, false, {}, {}, {}, {}, {});
    }
    RefreshRecapMatches();
    RefreshPro(force);
    m_renderDirty = true;
}

void RmlUiController::RefreshRecapMatches() {
    auto& model = m_insights.model;
    if (model.CurrentTab() != InsightsView::Tab::Recap || !model.RecapHasGames()) return;
    auto& review = model.Review();
    database::ReadSnapshot<RecapReview::Rows> result;
    if (m_dbManager && review.HasKey() && review.Key().account == EffectivePrimaryId())
        result = m_dbManager->RecapMatchesModel().Use(review.Key());
    const float available = std::min(1200.f, 0.94f * m_width / m_context->GetDensityIndependentPixelRatio());
    const float plot = std::max(140.f, (available < 730 ? available : std::min(available * 0.70f, available - 284.f)) - 106.f);
    if (review.Refresh(result.value, result.state == database::ReadState::Loading, result.state == database::ReadState::Failed,
                       m_config.use_roman_numerals, plot))
        m_renderDirty = true;
    if (m_proFreeRecapSession > 0) {
        if (review.Key().sessionId != m_proFreeRecapSession || model.Pro().FreeCoachSessionId() != m_proFreeRecapSession) {
            m_proFreeRecapSession = 0;
        } else if (result.state == database::ReadState::Ready && result.value) {
            const auto& rows = *result.value;
            const auto game = std::find_if(rows.rbegin(), rows.rend(), [&](const auto& row) {
                return !row.pending && row.playlistId == model.Pro().FreeCoachPlaylistId();
            });
            if (game != rows.rend() && review.Select(static_cast<int>(game.base() - rows.begin()) - 1)) m_renderDirty = true;
            m_proFreeRecapSession = 0;
        }
    }
}

void RmlUiController::ExportRecapPng() {
    m_recapCapturePending = false;
    if (!m_insights.IsVisible() || !m_insights.Document() || !m_d3dContext) return;
    const std::wstring path = RmlCapture::NewPicturePath(L"OmniStats-recap");
    std::string error;
    if (!RecapExport::Save(*m_context, m_renderInterface, *m_insights.Document(), m_d3dContext, path, error)) {
        ShowToast("Couldn't save the recap: " + error, Toast::Error);
        return;
    }
    m_controlMotion.Confirm(m_insights.Document()->QuerySelector("[data-action='recap-export']"));
    ShowToast("Saved the recap to Pictures\\OmniStats.");
    const std::wstring args = L"/select,\"" + path + L"\"";
    ShellExecuteW(nullptr, L"open", L"explorer.exe", args.c_str(), nullptr, SW_SHOWNORMAL);
}

std::shared_ptr<const SeasonSummary> RmlUiController::SelectedWrappedSeason() {
    const int id = m_insights.model.WrappedSeason();
    if (id <= 0 || !m_dbManager) return nullptr;
    auto snapshot = RefreshSeasonSummaries().value;
    if (!snapshot) {
        ShowToast("Season data is still loading.", Toast::Info);
        return nullptr;
    }
    const auto selected = std::find_if(snapshot->begin(), snapshot->end(), [id](const auto& row) { return row.season.season == id; });
    if (selected == snapshot->end() || !selected->hasMatches) return nullptr;
    return std::shared_ptr<const SeasonSummary>(std::move(snapshot), &*selected);
}

void RmlUiController::CopySeasonCard() {
    const auto& account = EffectivePrimaryId();
    auto season = account.empty() ? nullptr : SelectedWrappedSeason();
    if (!season) return;
    const auto embedded = RmlUiDetail::EmbeddedResource("FONT_DISPLAY_REGULAR");
    auto fontFile = embedded.empty() ? RmlUiDetail::ReadFontFile("RussoOne-Regular.ttf") : std::vector<Rml::byte>{};
    StartBackgroundTask("Preparing season card...", [this, db = m_dbManager, account, season = std::move(season), embedded, imperial = m_config.imperial_units, fontFile = std::move(fontFile), hideNames = m_insights.model.HideSeasonNames()](std::stop_token) mutable -> std::function<void()> {
        const auto font = embedded.empty() ? std::span<const unsigned char>(fontFile) : std::span<const unsigned char>(embedded.data(), embedded.size());
        auto image = std::make_shared<RmlCapture::Image>();
        std::string error = "This season has no games.";
        const auto payload = db->GetSeasonWrappedPayload(account, *season);
        const bool rendered = payload && WrappedCardImage::Render(*payload, font, imperial, *image, error, hideNames);
        return [this, rendered, image = std::move(image), hideNames, account = std::move(account), error = std::move(error)]() mutable {
            if (account != EffectivePrimaryId()) {
                ShowToast("Account changed. Copy the card again.", Toast::Info);
                return;
            }
            if (!hideNames && m_insights.model.HideSeasonNames()) {
                ShowToast("Names are now hidden. Copy the card again.", Toast::Info);
                return;
            }
            if (rendered && RmlCapture::CopyToClipboard(m_systemInterface.Window(), *image, error))
                ShowToast("Copied the season card to the clipboard.");
            else
                ShowToast("Couldn't copy the season card: " + error + " Try again.", Toast::Error);
        };
    });
}

void RmlUiController::ShareSeasonWrapped() {
    const auto& account = EffectivePrimaryId();
    auto season = account.empty() ? nullptr : SelectedWrappedSeason();
    if (!season) return;
    StartBackgroundTask("Preparing Season Wrapped...", [this, db = m_dbManager, account, season = std::move(season), hideNames = m_insights.model.HideSeasonNames()](std::stop_token) mutable -> std::function<void()> {
        const auto payload = db->GetSeasonWrappedPayload(account, *season);
        auto url = payload ? OmniStats::SeasonWrapped::BuildUrl(*payload, hideNames) : std::string{};
        return [this, hideNames, account = std::move(account), url = std::move(url)] {
            if (account != EffectivePrimaryId()) {
                ShowToast("Account changed. Share the season again.", Toast::Info);
                return;
            }
            if (!hideNames && m_insights.model.HideSeasonNames()) {
                ShowToast("Names are now hidden. Share the season again.", Toast::Info);
                return;
            }
            if (url.empty()) {
                ShowToast("Couldn't create a Season Wrapped link.", Toast::Error);
                return;
            }
            ShareLink(url);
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
        const auto before = m_insights.model.CurrentTab();
        const auto tab = TabFromName(Attribute(target, "data-tab"));
        if (before == tab) {
            if (tab == InsightsView::Tab::Season && m_seasonRecapSelection) {
                m_seasonRecapSelection = 0;
                m_insightsMotion.Request(InsightsMotion::Season | InsightsMotion::Report);
                RefreshInsights(true);
            }
            return true;
        }
        m_insightsMotion.Switch(*m_insights.Document(), before, tab);
        if (before == InsightsView::Tab::Recap) m_recapMotion.Reset(m_insights.model);
        m_seasonRecapSelection = 0;
        m_insights.model.SetTab(tab);
        if (tab == InsightsView::Tab::Season) RefreshInsights(true);
        if (tab == InsightsView::Tab::Recap) {
            RefreshRecapMatches();
            m_recapMotion.Enter(m_insights.model);
        }
        if (tab == InsightsView::Tab::Coach) RefreshPro(false);
        m_renderDirty = true;
    } else if (action == "people-filter") {
        if (!target->IsClassSet("active")) m_insightsMotion.Request(InsightsMotion::History);
        m_insights.model.SetPeopleFilter(Attribute(target, "data-filter") == "rivals" ? Insights::PeopleFilter::Rivals
                                                                                      : Insights::PeopleFilter::Teammates);
        m_renderDirty = true;
    } else if (action == "trend-playlist-filter") {
        std::string playlist = Attribute(target, "data-playlist");
        if (playlist.empty() && target) playlist = target->GetInnerRML().c_str();
        if (playlist == m_insights.model.TrendPlaylistFilter()) return true;
        m_insightsMotion.Request(InsightsMotion::History);
        m_insights.model.SetTrendPlaylistFilter(playlist);
        m_renderDirty = true;
    } else if (action == "recap-select-game" || action == "recap-game-prev" || action == "recap-game-next") {
        auto& review = m_insights.model.Review();
        const auto previous = review.Selected();
        const bool changed = action == "recap-select-game" ? review.Select(target->GetAttribute("data-game", -1))
                                                           : review.Step(action == "recap-game-prev" ? -1 : 1);
        if (changed) {
            m_recapMotion.Match(previous, review.Selected());
            m_renderDirty = true;
        }
    } else if (action == "recap-playlist") {
        if (m_insights.model.Review().SelectPlaylist(target->GetAttribute("data-index", -1))) {
            m_recapMotion.Playlist();
            m_renderDirty = true;
        }
    } else if (action == "session-reset") {
        if (!m_state->mailbox->Post(ResetSession{})) return true;
        m_insightsShowsEndedSession = true;
        ShowToast("Started a new session. The last one is saved under Sessions.");
        m_renderDirty = true;
    } else if (action == "recap-export") {
        m_insightsMotion.Reset();
        m_recapMotion.Reset(m_insights.model);
        UiMotion::Finish(*m_insights.Document());
        m_insights.model.Review().Hover(-1);
        m_recapCapturePending = true;
        m_renderDirty = true;
    } else if (action == "season-export") {
        CopySeasonCard();
    } else if (action == "season-share-wrapped") {
        ShareSeasonWrapped();
    } else if (action == "season-select") {
        m_seasonRecapSelection = std::max(0, std::atoi(Attribute(target, "data-season").c_str()));
        m_insightsMotion.Request(InsightsMotion::Season | InsightsMotion::Report);
        RefreshInsights(true);
        auto* doc = m_proPanel.IsVisible() ? m_proPanel.Document() : m_insights.Document();
        if (auto* body = doc->GetElementById(m_proPanel.IsVisible() ? "pro-body" : "season-body")) body->SetScrollTop(0.0f);
        m_renderDirty = true;
    } else if (action == "season-history") {
        const std::string filter = m_insights.model.SeasonHistoryFilter();
        if (filter.empty()) return true;
        HideInsights(PanelExit::Switch);
        ShowHistory();
        m_history.model.SetDateFilter(filter);
        RefreshHistorySeasonOptions(true);
        TriggerHistoryQuery(false);
    } else if (action == "session-open") {
        const int idx = std::atoi(Attribute(target, "data-session-index").c_str());
        const auto before = m_insights.model.CurrentTab();
        if (idx >= 0 && m_insights.model.OpenSession(static_cast<size_t>(idx))) {
            m_insightsMotion.Switch(*m_insights.Document(), before, InsightsView::Tab::Recap);
            m_insightsShowsEndedSession = m_insights.model.ViewingArchivedSession();
            RefreshRecapMatches();
            RefreshPro(false);
            m_recapMotion.Enter(m_insights.model);
            m_renderDirty = true;
        }
    } else if (action == "recap-prev-session" || action == "recap-next-session" ||
               action == "coach-prev-session" || action == "coach-next-session") {
        if (m_insights.model.StepSession(action.ends_with("prev-session") ? -1 : 1)) {
            if (action.starts_with("coach-")) {
                m_insights.model.SetTab(InsightsView::Tab::Coach);
                m_insightsMotion.Request(InsightsMotion::Report);
            }
            m_insightsShowsEndedSession = m_insights.model.ViewingArchivedSession();
            RefreshRecapMatches();
            RefreshPro(false);
            if (action.starts_with("recap-")) m_recapMotion.Enter(m_insights.model, action == "recap-next-session" ? -1 : 1);
            m_renderDirty = true;
        }
    } else if (action == "recap-compare") {
        m_insights.model.ToggleCompareWithPrevious();
        m_recapMotion.Compare(m_insights.model);
        m_renderDirty = true;
    } else if (action == "sessions-load-more") {
        m_insights.model.LoadMoreSessions();
        m_renderDirty = true;
    } else if (action == "open-pro-example") {
        if (m_insights.model.Pro().GetMode() != ProInsightsView::Mode::Preview) return true;
        const auto page = Attribute(target, "data-page");
        if (page != "roadmap" && page != "duo" && page != "season" && page != "challenges" && page != "coach-example") return true;
        ShowProPanel();
        SelectProPage(page);
    } else if (action == "free-coach-games") {
        auto& model = m_insights.model;
        const auto id = model.Pro().FreeCoachSessionId();
        if (model.Pro().GetMode() != ProInsightsView::Mode::Preview || id <= 0 || m_insightsAccount != EffectivePrimaryId()) return true;
        if (m_proPanel.IsVisible()) ShowInsights(InsightsView::Tab::Recap, false);
        const auto before = model.CurrentTab();
        if (!model.OpenSessionById(id)) {
            ShowToast("This session is no longer in your history.", Toast::Info);
            return true;
        }
        if (before != InsightsView::Tab::Recap) m_insightsMotion.Switch(*m_insights.Document(), before, InsightsView::Tab::Recap);
        m_insightsShowsEndedSession = true;
        m_proFreeRecapSession = id;
        RefreshRecapMatches();
        m_recapMotion.Enter(model);
        m_renderDirty = true;
    } else if (action == "pro-speed-match") {
        const auto& pro = m_insights.model.Pro();
        const auto id = pro.WrappedSpeedMatchId();
        if (id <= 0 || pro.GetMode() != ProInsightsView::Mode::Pro || m_insightsAccount != EffectivePrimaryId() ||
            !m_proReports || m_proReports->displayed.wrapped != m_insights.model.WrappedSeason()) return true;
        if (m_proPanel.IsVisible()) HideProPanel(PanelExit::Switch);
        if (m_insights.IsVisible()) HideInsights(PanelExit::Switch);
        ShowHistory(id);
    } else if (action == "pro-open-pricing") {
        OpenProPricing();
    } else if (action == "optin-enable") {
        Config::Update([](ConfigData& c) { c.optin_summaries = true; });
        m_config = Config::Read();
        m_proCompareAtMs = 0;
        ShowToast("Match summary sharing is on. Turn it off any time in Settings > Data.");
    } else if (action == "pro-refresh") {
        if (m_state && m_state->entitlements) m_state->entitlements->RequestRefresh();
        ShowToast("Checking your Pro status...", Toast::Info);
    } else if (action == "pro-open-trends") {
        if (m_proPanel.IsVisible()) {
            SelectProPage("trends");
            return true;
        }
        if (!m_insights.IsVisible()) {
            ShowInsights(InsightsView::Tab::Trends, false);
        } else {
            const auto before = m_insights.model.CurrentTab();
            m_insightsMotion.Switch(*m_insights.Document(), before, InsightsView::Tab::Trends);
            if (before == InsightsView::Tab::Recap) m_recapMotion.Reset(m_insights.model);
            m_insights.model.SetTab(InsightsView::Tab::Trends);
        }
        m_insightsMotion.Request(InsightsMotion::Report);
        m_insights.model.Pro().OpenWeeklyTrends();
        m_scrollToProTrends = true;
        m_renderDirty = true;
    } else if (action == "coach-playlist") {
        if (m_insights.model.Pro().SelectCoachPlaylist(Attribute(target, "data-playlist"))) {
            m_insightsMotion.Request(InsightsMotion::Report);
            RefreshPro(true);
            m_renderDirty = true;
        }
    } else if (action == "field-playlist" || action == "field-days") {
        auto& pro = m_insights.model.Pro();
        if (pro.GetMode() != ProInsightsView::Mode::Pro || !pro.Overview().ShowsFieldReports()) return true;
        auto& maps = pro.FieldMaps();
        const int id = action == "field-playlist" ? std::atoi(Attribute(target, "data-playlist").c_str()) : maps.Playlist();
        const int days = action == "field-days" ? std::atoi(Attribute(target, "data-days").c_str()) : maps.Days();
        if (maps.Select(id, days)) RefreshPro(false);
    } else if (action == "habit-cluster") {
        const int index = std::atoi(Attribute(target, "data-index").c_str());
        if (m_insights.model.Pro().ReplayHabits().SelectCluster(index)) m_renderDirty = true;
    } else if (action == "habit-moments") {
        if (m_insights.model.Pro().ReplayHabits().SelectMoments(Attribute(target, "data-kind"))) m_renderDirty = true;
    } else if (action == "watch-play") {
        auto& pro = m_insights.model.Pro();
        if (pro.GetMode() != ProInsightsView::Mode::Pro || m_insightsAccount != EffectivePrimaryId()) return true;
        if (const auto* moment = pro.ReplayHabits().Moment(std::atoi(Attribute(target, "data-index").c_str()))) WatchPlay(*moment);
    } else if (action == "pro-party-toggle") {
        const int index = std::atoi(Attribute(target, "data-index").c_str());
        const bool method = Attribute(target, "data-section") == "party-method";
        m_insights.model.Pro().ToggleParty(index, method);
        if (!method) m_insightsMotion.ExpandParty(index);
        m_renderDirty = true;
    } else if (action == "pro-party-history") {
        const auto& pro = m_insights.model.Pro();
        if (pro.GetMode() != ProInsightsView::Mode::Pro || m_insightsAccount != EffectivePrimaryId()) return true;
        const auto* row = pro.PartyRow(std::atoi(Attribute(target, "data-index").c_str()));
        if (!row || row->teammateIds.empty()) return true;
        auto& view = m_history.model;
        view.CloseDetail();
        view.ClearFilters();
        view.SetAccount(m_insightsAccount);
        view.SetLineup(row->names, row->teammateIds, row->playlistId);
        if (!pro.PartySeason().empty()) view.SetDateFilter(pro.PartySeason());
        if (pro.PartyDays()) view.SetDateFilter(std::to_string(pro.PartyDays()) + "d");
        if (m_proPanel.IsVisible()) HideProPanel(PanelExit::Switch);
        if (m_insights.IsVisible()) HideInsights(PanelExit::Switch);
        ShowHistory();
    } else if (action == "pro-party-sort" || action == "pro-party-days" || action == "pro-party-season") {
        auto& pro = m_insights.model.Pro();
        const bool changed = action == "pro-party-sort"     ? pro.SelectPartySort(Attribute(target, "data-sort"))
                             : action == "pro-party-season" ? pro.SelectPartySeason(Attribute(target, "data-season"))
                                                            : pro.SelectPartyDays(std::atoi(Attribute(target, "data-days").c_str()));
        if (changed) {
            if (m_proReports) m_proReports->displayed.duo.reset();
            pro.SetDuo({.locked = false}, {});
            m_insightsMotion.Request(InsightsMotion::Report);
            RefreshPro(true);
            m_renderDirty = true;
        }
    } else if (action == "challenge-start" || action == "challenge-retry" || action == "challenge-cancel") {
        auto& pro = m_insights.model.Pro();
        if (pro.GetMode() != ProInsightsView::Mode::Pro || m_insightsAccount != EffectivePrimaryId()) return true;
        if (action == "challenge-cancel") {
            m_proChallengeCommand = ProChallengeCommand{.cancel = true};
        } else if (action == "challenge-start") {
            const std::string playlist = Attribute(target, "data-playlist");
            m_proChallengeCommand = ProChallengeCommand{Attribute(target, "data-finding"),
                                                        playlist.empty() ? pro.SelectedCoachPlaylist() : std::atoi(playlist.c_str()),
                                                        std::atoi(Attribute(target, "data-games").c_str())};
        } else if (const auto* past = pro.PastChallenge(std::atoi(Attribute(target, "data-index").c_str()))) {
            m_proChallengeCommand = ProChallengeCommand{past->sourceFinding, past->playlistId, past->games};
        } else {
            return true;
        }
        ++m_proChallengeRevision;
        RefreshPro(true);
        if (m_proPanel.IsVisible()) SelectProPage("challenges");
        m_renderDirty = true;
    } else if (action == "roadmap-playlist") {
        if (m_insights.model.Pro().SelectRoadmapPlaylist(Attribute(target, "data-playlist"))) {
            m_insightsMotion.Request(InsightsMotion::Report);
            RefreshPro(true);
            m_renderDirty = true;
        }
    } else if (action == "roadmap-target") {
        if (m_insights.model.Pro().GetMode() != ProInsightsView::Mode::Pro || m_insightsAccount != EffectivePrimaryId()) return true;
        m_proRankGoal = ProRankGoalCommand{m_insights.model.Pro().SelectedRoadmapPlaylist(), std::atoi(Attribute(target, "data-tier").c_str())};
        ++m_proChallengeRevision;
        m_insightsMotion.Request(InsightsMotion::Report);
        RefreshPro(true);
        m_renderDirty = true;
    } else if (action == "trend-breakdowns") {
        m_insightsMotion.Request(InsightsMotion::History);
        m_renderDirty = true;
    } else if (action == "trend-details" || action == "pro-trend-metric") {
        if (action == "pro-trend-metric") m_insights.model.Pro().SetTrendMetric(Attribute(target, "data-metric"));
        if (!target->IsClassSet("active")) m_insightsMotion.Request(InsightsMotion::TrendDetails);
        m_renderDirty = true;
    } else if (action == "pro-trend-playlist") {
        m_insights.model.Pro().SetTrendPlaylist(Attribute(target, "data-playlist"));
        if (!target->IsClassSet("active")) m_insightsMotion.Request(InsightsMotion::Report);
        m_renderDirty = true;
    } else {
        return false;
    }
    return true;
}
