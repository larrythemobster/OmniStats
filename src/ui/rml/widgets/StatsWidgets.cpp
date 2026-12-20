#include "ui/rml/RmlUiPch.hpp"
#include "ui/rml/controller/RmlUiController.hpp"
#include <shobjidl.h>
#include <commdlg.h>

#include "core/config/AppVersion.hpp"
#include "utils/Storage.hpp"
#include "core/config/StatsApiConfig.hpp"
#include "database/DatabaseManager.hpp"
#include "network/ExternalUpdaterLauncher.hpp"
#include <string>
#include <string_view>
#include <vector>
#include "ui/Formatting.hpp"
#include "ui/window/KeyNames.hpp"
#include "ui/rml/backend/RmlInputWin32.hpp"
#include "ui/rml/widgets/RmlMmrGraphLines.hpp"

#include "ui/rml/controller/RmlUiHelpers.hpp"

using namespace RmlUiDetail;

namespace {
    // Maps a live-model tone variable (-1, 0, +1) onto the loss/muted/win classes.
    std::string ToneClasses(std::string_view toneVariable, bool mutedWhenNeutral) {
        std::string out = " data-class-win='" + std::string(toneVariable) + " == 1' data-class-loss='" + std::string(toneVariable) + " == -1'";
        if (mutedWhenNeutral) out += " data-class-muted='" + std::string(toneVariable) + " == 0'";
        return out;
    }

    // A metric row whose value is the live-model variable `variable`.
    std::string BoundMetricRow(std::string_view label, std::string_view variable, std::string_view toneVariable = {}, bool featured = false) {
        std::string out = featured ? "<div class='metric-row session-result'>" : "<div class='metric-row'>";
        out += "<div class='metric-label'>" + Escape(label) + "</div><div class='metric-value mono'";
        if (!toneVariable.empty()) out += ToneClasses(toneVariable, false);
        out += ">{{" + std::string(variable) + "}}</div></div>";
        return out;
    }

    std::string MatchStatRow(std::string_view label, std::string_view field, std::string_view condition = {}) {
        std::string row = "<div class='metric-row' data-if='";
        // Keep rows fixed during play. Between matches, a single measurement can still be available.
        if (condition.empty())
            row.append("match_stats.has_match || match_stats.").append(field).append(".measured");
        else
            row.append(condition);
        row += "'><div class='metric-label'>";
        row.append(label).append("</div><div class='match-stat-value match-stat-self mono'>{{match_stats.").append(field).append(".you}}</div><div class='match-stat-value match-stat-lobby mono'>{{match_stats.").append(field).append(".lobby}}</div></div>");
        return row;
    }

    std::string BoundKdMetric(const char* label, const char* countVariable, const char* kdVariable, const char* toneVariable) {
        return std::string("<div class='mini-metric'><div class='label'>") + label + "</div><div class='value mono'><span>{{" + countVariable +
               "}}</span> <span class='demo-kd' style='margin-left:6dp'" + ToneClasses(toneVariable, true) + ">{{" + kdVariable + "}}</span></div></div>";
    }
}

std::string RmlUiController::RenderLiveMatchStats() {
    const bool dashboard = m_config.second_monitor_mode;
    constexpr auto columns = "<div class='match-stat-value'>You</div><div class='match-stat-value'>Lobby</div></div>";
    std::string out = "<div class='metric-list match-stats glance-columns'>"
                      "<div class='label' data-if='!match_stats.has_stats'>Waiting for match stats...</div>";
    if (dashboard) out += "<div class='match-group' data-if='match_stats.has_match'>";
    out += "<div class='metric-row match-stat-header' data-if='match_stats.has_stats'>"
           "<div class='metric-label'>{{match_stats.has_match ? 'Performance' : 'Match highlights'}}</div>";
    out += columns;
    out += MatchStatRow("Goals", "goals");
    out += MatchStatRow("Shots", "shots");
    out += MatchStatRow("Saves", "saves");
    out += MatchStatRow("Assists", "assists");
    out += MatchStatRow("Demos", "demos");
    out += MatchStatRow("Times demoed", "demoed");
    out += MatchStatRow("Own goals", "own_goals", "match_stats.show_own_goals");
    if (dashboard) {
        out += "</div><div class='match-group' data-if='match_stats.has_stats'>"
               "<div class='metric-row match-stat-header'><div class='metric-label'>Match highlights</div>";
        out += columns;
    } else {
        out += "<div class='stat-section-title match-stat-section' data-if='match_stats.has_match'>Match highlights</div>";
    }
    out += MatchStatRow("Max goal speed", "max_goal_speed");
    out += MatchStatRow("Last goal speed (session)", "last_goal_speed");
    out += MatchStatRow("Max ball speed", "max_ball_speed");
    out += MatchStatRow("Crossbars", "crossbars");
    out += MatchStatRow(m_config.crossbar_display_mode == "speed" ? "Hardest crossbar" : "Hardest crossbar (UU/s)", "hardest_crossbar");
    out += MatchStatRow("Quickest goal", "fastest_goal");
    out += MatchStatRow("Quickest kickoff touch", "kickoff_touch");
    if (dashboard) out += "</div>";
    out += "</div>";
    return out;
}

bool RmlLiveModel::RefreshStreaksStats(const RmlRenderSnapshot& snapshot, bool showLongestLoss) {
    const StreaksStatsInput input{snapshot.accountStats.revision, showLongestLoss};
    if (m_lastStreaksStatsInput == input) return false;
    m_lastStreaksStatsInput = input;

    StreaksStatsViewModel next;
    next.show_longest_loss = showLongestLoss;
    if (const auto* stats = snapshot.accountStats.value.get()) {
        const int wins = stats->currentWins;
        const int losses = stats->currentLosses;
        next.current = wins ? "+" + std::to_string(wins) : losses ? "-" + std::to_string(losses)
                                                                  : "0";
        next.current_tone = wins ? 1 : losses ? -1
                                              : 0;
        next.longest_win = stats->longestWins;
        if (showLongestLoss) next.longest_loss = stats->longestLosses;
    }
    if (next == m_streaksStats) return false;
    m_streaksStats = std::move(next);
    Dirty("streaks_stats");
    return true;
}

std::string RmlUiController::RenderSessionStats(bool compact, bool includeStreak) {
    const auto& config = m_config;
    if (compact) {
        const bool dashboard = config.second_monitor_mode;
        std::string out = "<div class='metric-list glance-metrics'>";
        if (config.show_session_record) out += BoundMetricRow(dashboard ? "Record (W-L)" : "Record", "session_record", {}, dashboard);
        const auto appendResults = [&] {
            if (config.show_session_mmr_change) out += BoundMetricRow(dashboard ? "Ranked MMR change" : "MMR change", "session_mmr", "session_mmr_tone", dashboard);
            if (includeStreak && config.show_streaks_stats) out += BoundMetricRow("Net wins", "session_net");
        };
        if (dashboard) appendResults();
        if (config.show_session_goals) out += BoundMetricRow("Goals", "session_goals");
        if (config.show_session_saves) out += BoundMetricRow("Saves", "session_saves");
        if (config.show_session_assists) out += BoundMetricRow("Assists", "session_assists");
        if (config.show_session_demos) out += BoundMetricRow("Demos", "session_demos");
        if (config.show_session_boost) out += BoundMetricRow(dashboard ? "Boost collected" : "Boost", "session_boost");
        if (config.show_session_goal_participation) out += BoundMetricRow("Goal participation", "session_goal_participation");
        if (!dashboard) appendResults();
        out += "</div>";
        return out;
    }

    const auto& snap = m_snap;
    const auto& stats = snap.live->sessionTotals;
    const int mmr = static_cast<int>(std::lround(stats.totalMmrChange));
    const std::string mmrText = stats.rating && !stats.rating->ranked.value ? "--" : (mmr >= 0 ? "+" : "") + std::to_string(mmr) + (stats.rating && stats.rating->ranked.status == SessionRating::Status::Partial ? " (partial)" : "");
    const float gp = stats.teamGoals > 0 ? 100.0f * static_cast<float>(stats.goalParticipations) / static_cast<float>(stats.teamGoals) : 0.0f;

    std::vector<std::pair<std::string, std::string>> summary = {
        {"Record", FormatRecord(stats.wins, stats.losses)},
        {"Goals", std::to_string(stats.goals)},
        {"Goal participation", stats.teamGoals > 0 ? std::to_string(stats.goalParticipations) + " / " + std::to_string(stats.teamGoals) + " (" + FormatNumber(gp, 0) + "%)" : "--"},
        {"MMR change", mmrText}};
    if (includeStreak) summary.push_back({"Net wins", std::to_string(stats.wins - stats.losses)});

    std::vector<std::pair<std::string, std::string>> play = {
        {"Saves", Format::PairCount(stats.savesTotal, stats.saves)},
        {"Shots", Format::PairCount(stats.shotsTotal, stats.shots)},
        {"Assists", Format::PairCount(stats.assistsTotal, stats.assists)},
        {"Demos", Format::PairCount(stats.demosTotal, stats.demos)},
        {"Crossbars", Format::PairCount(stats.crossbarsTotal, stats.crossbars)}};

    std::vector<std::pair<std::string, std::string>> fun = {
        {"Max goal speed", Format::PairSpeed(stats.maxGoalSpeed, stats.maxGoalSpeedSelf, true, " kph", config.imperial_units)},
        {"Last goal speed", Format::PairSpeed(snap.live->lastGoalSpeed, snap.live->lastGoalSpeedSelf, true, " kph", config.imperial_units)},
        {"Max ball speed", Format::PairSpeed(stats.maxBallSpeed, stats.maxBallSpeedSelf, true, " kph", config.imperial_units)},
        {"Hardest crossbar hit", config.crossbar_display_mode == "speed"
                                     ? Format::PairSpeed(stats.maxImpactForce * 0.036f, stats.maxImpactForceSelf * 0.036f, true, " kph", config.imperial_units)
                                     : Format::PairSpeed(stats.maxImpactForce, stats.maxImpactForceSelf, true, " UU/s", false)},
        {"Fastest goal", Format::PairFastest(stats.fastestGoalTime, stats.fastestGoalTimeSelf)}};
    if (stats.ownGoals > 0) fun.push_back({"Own goals", Format::PairCount(stats.ownGoals, stats.ownGoalsSelf)});

    std::ostringstream out;
    out << "<div class='stat-grid cols-2 compact-stats'>";
    for (const auto& [name, value] : summary) {
        const char* cls = name != "MMR change" ? "" : mmr > 0 ? "win"
                                                  : mmr < 0   ? "loss"
                                                              : "";
        out << StatCell(name, value, cls);
    }
    out << "</div><div class='setting-help' style='margin-top:8dp'>Left = lobby total · Right = you</div>";
    out << StatGrid("PLAY", play) << StatGrid("FUN", fun);
    return out.str();
}

std::string RmlUiController::RenderDemoTracker() {
    return "<div class='metric-pair'>" + BoundKdMetric("GAME K/D", "demo_game_count", "demo_game_kd", "demo_game_tone") +
           BoundKdMetric("SESSION K/D", "demo_session_count", "demo_session_kd", "demo_session_tone") + "</div>";
}
