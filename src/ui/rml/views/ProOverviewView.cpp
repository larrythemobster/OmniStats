#include "ui/rml/views/ProOverviewView.hpp"
#include "utils/DisplayText.hpp"

#include "core/game/PlaylistMetadata.hpp"
#include "core/game/RankTiers.hpp"
#include "ui/rml/views/ProInsightsView.hpp"

#include <algorithm>
#include <ctime>
#include <format>

void ProOverviewView::Bind(Rml::DataModelConstructor& c) {
    c.Bind("pro_page", &m_page);
    c.Bind("pro_trial", &m_trial);
    c.Bind("pro_signed_out", &m_signedOut);
    c.Bind("replay_setup_title", &m_replayTitle);
    c.Bind("replay_setup_count", &m_replayCount);
    c.Bind("replay_setup_note", &m_replayNote);
    c.Bind("replay_setup_action", &m_replayAction);
    c.Bind("week_playlist", &m_playlist);
    c.Bind("week_rank", &m_rank);
    c.Bind("week_change", &m_mmrChange);
    c.Bind("week_ratings", &m_mmrSample);
    c.Bind("week_tone", &m_tone);
    c.Bind("week_rate", &m_winRate);
    c.Bind("week_matches", &m_matches);
    c.Bind("overview_roadmap_playlist", &m_roadmapPlaylist);
    c.Bind("overview_focus", &m_focus);
    c.Bind("latest_improvement", &m_improvement);
    c.Bind("latest_weakness", &m_weakness);
    c.Bind("latest_teammate", &m_teammate);
}

void ProOverviewView::Dirty(const char* name) {
    if (m_handle) m_handle->DirtyVariable(name);
}

void ProOverviewView::SetPage(const std::string& page) {
    m_page = page;
    Dirty("pro_page");
}

bool ProOverviewView::SetAccount(const EntitlementSnapshot& entitlement, int64_t now) {
    const bool signedOut = entitlement.state == EntitlementSnapshot::State::SignedOut;
    std::string trial;
    if (entitlement.IsPro() && entitlement.status == "trialing") {
        trial = "Free trial";
        if (entitlement.expiresAtUnix) {
            const auto left = *entitlement.expiresAtUnix - now;
            if (left >= 86400)
                trial += std::format(" · {}d {}h left", left / 86400, left / 3600 % 24);
            else if (left >= 3600)
                trial += std::format(" · {}h {}m left", left / 3600, left / 60 % 60);
            else if (left > 0)
                trial += std::format(" · {} min left", (left + 59) / 60);
            else
                trial = "Trial ended";
            const std::time_t expiry = *entitlement.expiresAtUnix;
            std::tm local{};
            char date[24]{};
            if (left > 0 && localtime_s(&local, &expiry) == 0 && std::strftime(date, sizeof(date), "%d %b %Y", &local))
                trial += std::format(" · Ends {}", date);
        }
    }
    if (m_signedOut == signedOut && m_trial == trial) return false;
    m_signedOut = signedOut;
    m_trial = std::move(trial);
    Dirty("pro_signed_out");
    Dirty("pro_trial");
    return true;
}

bool ProOverviewView::SetReplaySetup(const ReplaySetup& setup) {
    if (setup == m_replaySetup) return false;
    m_replaySetup = setup;
    m_replayCount.clear();
    m_replayNote.clear();
    m_replayAction = true;
    const auto& [games, analyzed] = setup.coverage;
    if (games == 0) {
        m_replayTitle = "Field maps and replay habits";
        m_replayCount = "No ranked 1v1, 2v2 or 3v3 games in the last 30 days.";
        m_replayNote = "Play a ranked game to map touches. Save and analyze its replay for positioning and habits.";
    } else {
        if (!setup.analyze && !setup.autoSave)
            m_replayNote = "Turn on Analyze saved replays and Auto-save replays.";
        else if (!setup.analyze)
            m_replayNote = "Turn on Analyze saved replays.";
        else if (setup.autoSave && !setup.saveKey)
            m_replayNote = "Auto-save is on, but it needs your save-replay key.";
        else if (!setup.autoSave && analyzed * 2 < games)
            m_replayNote = "Turn on Auto-save replays, or save the replay yourself after each match.";
        else if (setup.autoSave && analyzed == 0) {
            m_replayNote = "Save a replay of your next ranked game. Analysis runs between matches.";
            m_replayAction = false;
        }
        m_replayTitle = analyzed ? "Replay data available" : "Analyze replays to see your habits";
        if (analyzed >= games) {
            m_replayCount = std::format("{} from the last 30 days {} replay data for Field maps and Replay habits.",
                                        games == 1 ? "Your ranked game" : std::format("All {} of your ranked games", games), games == 1 ? "has" : "have");
        } else {
            m_replayCount = std::format("{} of your {} ranked game{} from the last 30 days {} replay data. Touch maps use tracked hits.",
                                        analyzed, games, games == 1 ? "" : "s", analyzed == 1 ? "has" : "have");
        }
    }
    Dirty("replay_setup_title");
    Dirty("replay_setup_count");
    Dirty("replay_setup_note");
    Dirty("replay_setup_action");
    return true;
}

void ProOverviewView::SetWeek(const ProEngine::WeekSummary& week) {
    m_playlist = PlaylistMetadata::MmrKey(week.playlistId);
    m_matches = week.matches;
    m_rank = week.mmr ? RankTiers::GetRankTierForPlaylistMmr(m_playlist, *week.mmr) : "Not recorded";
    m_mmrChange = week.mmrChange ? std::format("{:+}", *week.mmrChange) : DisplayText::kNoValue;
    m_mmrSample = week.ratings == 1 ? "1 rating" : std::format("{} ratings", week.ratings);
    m_tone = week.mmrChange.value_or(0);
    m_winRate = week.winRate ? std::format("{:.0f}%", *week.winRate * 100) : DisplayText::kNoValue;
    for (const auto* name : {"week_playlist", "week_matches", "week_rank", "week_change", "week_ratings", "week_tone", "week_rate"})
        Dirty(name);
}

void ProOverviewView::SetRoadmap(const ProEngine::RoadmapReport& roadmap, int playlistId) {
    m_roadmapPlaylist = PlaylistMetadata::MmrKey(playlistId);
    m_focus.clear();
    if (!roadmap.focus.empty()) {
        const auto& focus = roadmap.focus.front();
        m_focus = focus.label;
        if (!focus.practice.empty()) m_focus += ". " + focus.practice;
    }
    Dirty("overview_roadmap_playlist");
    Dirty("overview_focus");
}

void ProOverviewView::SetCoach(const ProEngine::CoachReport& report) {
    m_improvement.clear();
    m_weakness.clear();
    for (const auto& f : report.findings) {
        if (f.kind == ProEngine::FindingKind::Improvement && m_improvement.empty()) m_improvement = f.headline + " · " + f.detail;
        if (f.kind == ProEngine::FindingKind::Weakness && m_weakness.empty()) m_weakness = f.headline + " · " + f.detail;
    }
    Dirty("latest_improvement");
    Dirty("latest_weakness");
}

void ProOverviewView::SetTeammate(const std::vector<ProEngine::PartyResult>& duos, const std::vector<ProPartyRow>& rows) {
    m_teammate.clear();
    const auto latest = std::ranges::max_element(duos, {}, &ProEngine::PartyResult::lastPlayedUnix);
    if (latest != duos.end()) {
        const auto& row = rows[latest - duos.begin()];
        m_teammate = std::format("{} · {} · {}", row.names, row.playlist, row.record);
        if (!row.delta.empty()) m_teammate += std::format(" · {} win rate ({}).", row.delta, row.samples);
    }
    Dirty("latest_teammate");
}
