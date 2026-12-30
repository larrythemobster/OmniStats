#include "ui/rml/views/ProReplayHabitsView.hpp"
#include "utils/DisplayText.hpp"

#include <algorithm>
#include <array>
#include <ctime>
#include <format>
#include <utility>

namespace {
    using Kind = ProEngine::HabitMoment::Kind;
    constexpr std::pair<const char*, Kind> kMomentKinds[] = {{"commits", Kind::DoubleCommit}, {"whiffs", Kind::Whiff}, {"goals", Kind::Conceded}};

    std::string ShortDate(int64_t unixSeconds) {
        const std::time_t time = unixSeconds;
        std::tm local{};
        char buffer[16]{};
        if (localtime_s(&local, &time) == 0) std::strftime(buffer, sizeof(buffer), "%d %b", &local);
        return buffer;
    }

    std::string Clock(const ReplayClock& at) {
        return std::format("{}{}:{:02}", at.overtime ? "+" : "", at.seconds / 60, at.seconds % 60);
    }

    constexpr int kMinKickoffs = 5;

    std::string Count(int n, const char* noun) {
        return std::format("{} {}{}", n, noun, n == 1 ? "" : "s");
    }

    std::vector<ProHabitRow> HabitRows(const std::vector<ProEngine::HabitRow>& rows) {
        std::vector<ProHabitRow> out;
        out.reserve(rows.size());
        for (const auto& row : rows) {
            // Rare plays need the extra decimal; both sides use the same precision.
            const int decimals = std::max(row.wins.value.value_or(0), row.losses.value.value_or(0)) < 1 ? 2 : 1;
            const auto text = [&](const ProEngine::HabitSample& sample) -> std::string {
                if (!sample.value) return DisplayText::kNoValue;
                return row.share ? std::format("{:.0f}%", *sample.value * 100) : std::format("{:.{}f}", *sample.value, decimals);
            };
            const auto sample = [&](const ProEngine::HabitSample& side) {
                if (!side.value) return std::string("Not measured");
                return row.share ? Count(side.contests, "contest") : Count(side.games, "game");
            };
            out.push_back({row.label, text(row.wins), text(row.losses), sample(row.wins), sample(row.losses)});
        }
        return out;
    }

    std::vector<ProKickoffRow> KickoffRows(const std::vector<ProEngine::KickoffRow>& rows) {
        std::vector<ProKickoffRow> out;
        out.reserve(rows.size());
        for (const auto& row : rows) {
            const int total = row.won + row.lost + row.neutral;
            out.push_back({row.label, std::format("{}-{}-{}", row.won, row.lost, row.neutral),
                           total < kMinKickoffs ? std::string(DisplayText::kNoValue) : std::format("{:.0f}%", 100.0 * row.won / total)});
        }
        return out;
    }
}

void ProReplayHabitsView::Bind(Rml::DataModelConstructor& c) {
    if (auto row = c.RegisterStruct<ProHabitRow>()) {
        row.RegisterMember("label", &ProHabitRow::label);
        row.RegisterMember("wins", &ProHabitRow::wins);
        row.RegisterMember("losses", &ProHabitRow::losses);
        row.RegisterMember("win_sample", &ProHabitRow::winSample);
        row.RegisterMember("loss_sample", &ProHabitRow::lossSample);
    }
    c.RegisterArray<std::vector<ProHabitRow>>();
    if (auto row = c.RegisterStruct<ProKickoffRow>()) {
        row.RegisterMember("label", &ProKickoffRow::label);
        row.RegisterMember("record", &ProKickoffRow::record);
        row.RegisterMember("rate", &ProKickoffRow::rate);
    }
    c.RegisterArray<std::vector<ProKickoffRow>>();
    if (auto row = c.RegisterStruct<ProConcededRow>()) {
        row.RegisterMember("label", &ProConcededRow::label);
        row.RegisterMember("value", &ProConcededRow::value);
    }
    c.RegisterArray<std::vector<ProConcededRow>>();
    if (auto play = c.RegisterStruct<ProGoalPlay>()) {
        play.RegisterMember("date", &ProGoalPlay::date);
        play.RegisterMember("clock", &ProGoalPlay::clock);
        play.RegisterMember("position", &ProGoalPlay::position);
        play.RegisterMember("index", &ProGoalPlay::index);
    }
    c.RegisterArray<std::vector<ProGoalPlay>>();
    if (auto spot = c.RegisterStruct<ProConcededSpot>()) {
        spot.RegisterMember("left", &ProConcededSpot::left);
        spot.RegisterMember("top", &ProConcededSpot::top);
        spot.RegisterMember("index", &ProConcededSpot::index);
        spot.RegisterMember("ahead", &ProConcededSpot::ahead);
        spot.RegisterMember("plays", &ProConcededSpot::plays);
    }
    c.RegisterArray<std::vector<ProConcededSpot>>();
    if (auto row = c.RegisterStruct<ProMomentRow>()) {
        row.RegisterMember("date", &ProMomentRow::date);
        row.RegisterMember("result", &ProMomentRow::result);
        row.RegisterMember("clock", &ProMomentRow::clock);
        row.RegisterMember("text", &ProMomentRow::text);
        row.RegisterMember("win", &ProMomentRow::win);
        row.RegisterMember("index", &ProMomentRow::index);
    }
    c.RegisterArray<std::vector<ProMomentRow>>();
    c.Bind("habit_moments", &m_momentRows);
    c.Bind("habit_moment_kind", &m_momentKind);
    c.Bind("habit_commit_moments", &m_commits);
    c.Bind("habit_whiff_moments", &m_whiffs);
    c.Bind("habit_goal_moments", &m_goals);
    c.Bind("habit_matches", &m_matches);
    c.Bind("habit_replays", &m_replays);
    c.Bind("habit_empty_note", &m_emptyNote);
    c.Bind("habit_sample", &m_sample);
    c.Bind("habit_cluster", &m_cluster);
    c.Bind("habit_goal_timing", &m_goalTiming);
    c.Bind("habit_takeaway", &m_takeaway);
    c.Bind("habit_practice", &m_practice);
    c.Bind("habit_decisions", &m_decisions);
    c.Bind("habit_mechanics", &m_mechanics);
    c.Bind("habit_spawns", &m_spawns);
    c.Bind("habit_approaches", &m_approaches);
    c.Bind("habit_goal_sample", &m_goalSample);
    c.Bind("habit_conceded", &m_conceded);
    c.Bind("habit_spots", &m_spots);
}

void ProReplayHabitsView::Reset(bool preview) {
    SetReport(preview ? ProEngine::Samples::ReplayHabits() : ProEngine::ReplayHabitsReport{});
}

bool ProReplayHabitsView::SetSetup(Setup setup) {
    if (m_setup == setup) return false;
    m_setup = std::move(setup);
    if (!m_setup->analyze)
        m_emptyNote = "None of these games have replay data yet. Turn on Analyze saved replays. Replays never leave your PC unless you upload them.";
    else if (m_setup->files.waiting)
        m_emptyNote = "OmniStats is still reading your saved replays. It does this between matches, so check back in a few minutes.";
    else if (m_setup->files.saved)
        m_emptyNote = "OmniStats couldn't read the saved replays for these games.";
    else if (!m_setup->autoSave)
        m_emptyNote = "This account has no saved replays for these games. Turn on Auto-save replays, or save each replay yourself.";
    else if (m_setup->saveKey.empty())
        m_emptyNote = "This account has no saved replays for these games. Set your save-replay key so OmniStats can save them.";
    else
        m_emptyNote = "This account has no saved replays for these games. Auto-save presses " + m_setup->saveKey +
                      ", so check that Save Replay in Rocket League uses that key on this account too.";
    if (m_handle) m_handle->DirtyVariable("habit_empty_note");
    return true;
}

bool ProReplayHabitsView::SelectMoments(const std::string& kind) {
    if (kind == m_momentKind || std::ranges::find(kMomentKinds, kind, [](const auto& k) { return std::string_view(k.first); }) == std::end(kMomentKinds)) return false;
    m_momentKind = kind;
    RefreshMoments();
    return true;
}

const ProEngine::HabitMoment* ProReplayHabitsView::Moment(int index) const {
    if (index < 0) return nullptr;
    if (index < static_cast<int>(m_moments.size())) return &m_moments[index];
    index -= static_cast<int>(m_moments.size());
    return index < static_cast<int>(m_watchGoals.size()) ? &m_watchGoals[index] : nullptr;
}

bool ProReplayHabitsView::SelectCluster(int index) {
    if (index < -1 || index >= static_cast<int>(m_spots.size())) return false;
    m_cluster = index == m_cluster ? -1 : index;
    if (m_handle) m_handle->DirtyVariable("habit_cluster");
    return true;
}

void ProReplayHabitsView::GroupGoals(const std::vector<ProEngine::ConcededSpot>& spots) {
    // Snap to field zones so even adjacent markers have separate hit areas.
    constexpr int columns = 6, rows = 8;
    std::array<int, columns * rows> cells;
    cells.fill(-1);
    m_spots.clear();
    m_watchGoals.clear();
    m_cluster = -1;
    for (auto it = spots.rbegin(); it != spots.rend(); ++it) {
        const auto& spot = *it;
        const int x = std::clamp(static_cast<int>((spot.x + 4096) * columns / 8192), 0, columns - 1);
        const int y = std::clamp(static_cast<int>((5120 - spot.y) * rows / 10240), 0, rows - 1);
        auto& index = cells[y * columns + x];
        if (index < 0) {
            index = static_cast<int>(m_spots.size());
            m_spots.push_back({std::format("{:.2f}%", (x + 0.5) * 100 / columns), std::format("{:.2f}%", (y + 0.5) * 100 / rows), index});
        }
        auto& cluster = m_spots[index];
        cluster.ahead += spot.aheadOfBall;
        auto& play = cluster.plays.emplace_back();
        play.date = spot.playedAtUnix ? ShortDate(spot.playedAtUnix) : "No date";
        play.clock = spot.at ? Clock(*spot.at) : "No clock";
        play.position = spot.aheadOfBall ? "Ahead" : "Behind";
        play.position += !spot.atGoal ? " · Timing unknown" : *spot.atGoal ? " · At goal"
                                                                           : " · At scorer's last touch";
        if (spot.at && !spot.matchGuid.empty()) {
            play.index = static_cast<int>(m_moments.size() + m_watchGoals.size());
            m_watchGoals.push_back({.kind = Kind::Conceded, .matchGuid = spot.matchGuid, .playedAtUnix = spot.playedAtUnix, .at = *spot.at, .text = play.position});
        }
    }
}

void ProReplayHabitsView::RefreshMoments() {
    m_momentRows.clear();
    for (size_t i = 0; i < m_moments.size(); ++i) {
        const auto& m = m_moments[i];
        if (std::ranges::find(kMomentKinds, m.kind, &std::pair<const char*, Kind>::second)->first != m_momentKind) continue;
        std::string result = m.win ? "Win" : "Loss";
        // A forfeit can leave the loser ahead.
        if (m.win == (m.ourScore > m.theirScore)) result += std::format(" {}-{}", m.ourScore, m.theirScore);
        m_momentRows.push_back({ShortDate(m.playedAtUnix), std::move(result), Clock(m.at), m.text, m.win, static_cast<int>(i)});
    }
    if (!m_handle) return;
    for (const char* name : {"habit_moments", "habit_moment_kind", "habit_commit_moments", "habit_whiff_moments", "habit_goal_moments"})
        m_handle->DirtyVariable(name);
}

void ProReplayHabitsView::SetReport(const ProEngine::ReplayHabitsReport& report) {
    m_matches = report.matches;
    m_replays = report.winGames + report.lossGames;
    const auto coverage = [](int measured, int total, const char* one, const char* many) {
        return total ? std::format("{} of {} {}", measured, total, total == 1 ? one : many) : std::format("No {}", many);
    };
    m_sample = std::format("Replay coverage: {} · {}", coverage(report.winGames, report.totalWins, "win", "wins"),
                           coverage(report.lossGames, report.totalLosses, "loss", "losses"));
    m_takeaway = report.takeaway;
    m_practice = report.practice;
    m_decisions = HabitRows(report.decisions);
    m_mechanics = HabitRows(report.mechanics);
    m_spawns = KickoffRows(report.spawns);
    m_approaches = KickoffRows(report.approaches);
    m_moments = report.moments;
    const auto count = [&](Kind kind) { return static_cast<int>(std::ranges::count(m_moments, kind, &ProEngine::HabitMoment::kind)); };
    m_commits = count(Kind::DoubleCommit);
    m_whiffs = count(Kind::Whiff);
    m_goals = count(Kind::Conceded);
    if (!(m_momentKind == "commits" ? m_commits : m_momentKind == "whiffs" ? m_whiffs
                                                                           : m_goals))
        m_momentKind = m_commits ? "commits" : m_whiffs ? "whiffs"
                                                        : "goals";
    RefreshMoments();

    const auto& conceded = report.conceded;
    m_conceded.clear();
    GroupGoals(conceded.spots);
    m_goalSample = std::format("{} in {}", Count(conceded.goals, "goal"), Count(conceded.games, "game"));
    m_goalTiming.clear();
    if (conceded.goals) {
        const auto add = [&](std::string label, int count, int total) {
            std::string value = total ? std::format("{} of {} · {:.0f}%", count, total, 100.0 * count / total) : "Unknown";
            if (total && total < conceded.goals) value += std::format(" · {} unknown", conceded.goals - total);
            m_conceded.push_back({std::move(label), std::move(value)});
        };
        if (!report.duel) add("You were last back", conceded.lastBack, conceded.lastBackGoals);
        add("You were ahead of the ball", conceded.aheadOfBall, conceded.goals);
        if (!report.duel) add("Your whole team was ahead of the ball", conceded.teamAhead, conceded.teamAheadGoals);
        add(std::format("You had {} boost or less", ProEngine::ConcededReport::LowBoost), conceded.lowBoost, conceded.boostGoals);
        m_goalSample += static_cast<int>(conceded.spots.size()) < conceded.goals ? std::format(" · Latest {} on map", conceded.spots.size())
                                                                                 : std::format(" · {} on map", conceded.spots.size());
        m_goalTiming = std::format("Positions at the scorer's last touch: {} · At goal: {}", conceded.atLastTouch, conceded.atGoal);
        const int unknown = conceded.goals - conceded.atLastTouch - conceded.atGoal;
        if (unknown) m_goalTiming += std::format(" · Timing unknown: {}", unknown);
    }
    if (m_handle) {
        for (const char* name : {"habit_matches", "habit_replays", "habit_sample", "habit_cluster", "habit_goal_timing", "habit_takeaway", "habit_practice",
                                 "habit_decisions", "habit_mechanics", "habit_spawns", "habit_approaches", "habit_goal_sample", "habit_conceded", "habit_spots"})
            m_handle->DirtyVariable(name);
    }
}
