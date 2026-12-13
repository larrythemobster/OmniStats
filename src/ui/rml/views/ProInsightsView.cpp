#include "ui/rml/views/ProInsightsView.hpp"

#include <RmlUi/Core/DataModelHandle.h>

#include <algorithm>
#include <cmath>
#include <ctime>
#include <format>

namespace {
    struct MetricDef {
        const char* id;
        const char* label;
        bool share;
        std::optional<float> ProEngine::Metrics::* field;
    };

    const std::vector<MetricDef>& MetricDefs() {
        using M = ProEngine::Metrics;
        static const std::vector<MetricDef> defs = {
            {"win_rate", "Win rate", true, &M::winRate},
            {"zero_boost", "Zero boost", true, &M::zeroBoostShare},
            {"possession", "Possession", true, &M::possessionShare},
            {"kickoffs", "Kickoffs won", true, &M::kickoffWinRate},
            {"supersonic", "Supersonic", true, &M::supersonicShare},
            {"aerials", "Aerial touches", true, &M::aerialShare},
            {"demos_taken", "Demos taken", false, &M::demosTaken},
            {"goals_for", "Goals scored", false, &M::goalsFor},
        };
        return defs;
    }

    const MetricDef& Metric(const Rml::String& id) {
        for (const auto& d : MetricDefs())
            if (id == d.id) return d;
        return MetricDefs().front();
    }

    std::string Format(const MetricDef& def, float v) {
        return def.share ? std::format("{:.0f}%", v * 100.0f) : std::format("{:.1f}", v);
    }

    std::string Date(int64_t unix, const char* pattern) {
        const std::time_t t = static_cast<std::time_t>(unix);
        std::tm local{};
        if (localtime_s(&local, &t) != 0) return {};
        char buf[32]{};
        std::strftime(buf, sizeof buf, pattern, &local);
        std::string out = buf;
        if (out.size() > 4 && out[4] == '0') out.erase(4, 1);
        return out;
    }

    std::string StyleLabel(const std::string& key) {
        static const std::map<std::string, std::string> labels = {
            {"pad_thief", "Pad thief"}, {"air_dog", "Air dog"}, {"boost_hoarder", "Boost hoarder"}, {"speed_demon", "Speed demon"}, {"wall_crawler", "Wall crawler"}, {"demo_machine", "Demo machine"}, {"anchor", "Anchor"}, {"ball_chaser", "Ball chaser"}, {"all_rounder", "All-rounder"}};
        const auto it = labels.find(key);
        return it == labels.end() ? key : it->second;
    }

    ProFindingRow Row(const ProEngine::CoachFinding& f) {
        ProFindingRow r;
        r.headline = f.headline;
        r.detail = f.detail;
        r.practice = f.practice;
        r.severity = f.severity;
        r.numbers = std::format("{} game{}", f.sampleMatches, f.sampleMatches == 1 ? "" : "s");
        return r;
    }

    ProPartyRow Party(const ProEngine::PartyResult& p, const std::map<int, std::string>& playlists) {
        ProPartyRow r;
        for (size_t i = 0; i < p.teammates.size(); ++i)
            r.names += (i ? " + " : "") + p.teammates[i].name;
        const auto it = playlists.find(p.playlistId);
        r.playlist = it == playlists.end() ? "" : it->second;
        r.record = std::format("{}-{}", p.wins, p.losses);
        const float delta = p.delta.winRate.value_or(0.0f) * 100.0f;
        r.delta = std::format("{:+.0f} pts", delta);
        r.tone = delta >= 5.0f ? 1 : delta <= -5.0f ? -1
                                                    : 0;
        if (p.together.goalsFor && p.together.goalsAgainst)
            r.goals = std::format("{:.1f} / {:.1f}", *p.together.goalsFor, *p.together.goalsAgainst);
        r.summary = p.summary;
        return r;
    }

    std::string PctOrDash(const std::optional<float>& v) {
        return v ? std::format("{:.0f}%", *v * 100.0f) : "-";
    }

    struct CompareDef {
        const char* key;
        const char* label;
        bool higherIsBetter;
        bool share;
        bool headline;
    };

    // Headline metrics are the ones the server shows free users who share summaries.
    const std::vector<CompareDef>& CompareDefs() {
        static const std::vector<CompareDef> defs = {
            {"zero_boost_share", "Time on zero boost", false, true, true},
            {"supersonic_share", "Supersonic time", true, true, true},
            {"kickoff_possession_won_rate", "Kickoffs won", true, true, true},
            {"kickoff_first_touch_won_rate", "Kickoff first touches", true, true, false},
            {"possession_share", "Team possession", true, true, false},
            {"slow_share", "Slow driving", false, true, false},
            {"demos_in", "Demos taken per game", false, false, false},
            {"stolen_big", "Big pads stolen per game", true, false, false},
        };
        return defs;
    }

    std::string RankLabel(const std::string& group) {
        static const std::map<std::string, std::string> labels = {
            {"bronze", "Bronze"}, {"silver", "Silver"}, {"gold", "Gold"}, {"platinum", "Platinum"}, {"diamond", "Diamond"}, {"champion", "Champion"}, {"grand_champion", "Grand Champion"}, {"ssl", "Supersonic Legend"}, {"unranked", "Unranked"}};
        const auto it = labels.find(group);
        return it == labels.end() ? group : it->second;
    }
}

double ProInsightsView::BetterThan(double value, const std::array<double, 7>& p, bool higherIsBetter) {
    static constexpr std::array<double, 7> ranks = {5, 10, 25, 50, 75, 90, 95};
    double below;
    if (value <= p.front()) {
        below = value < p.front() ? 2.5 : 5.0;
    } else if (value >= p.back()) {
        below = value > p.back() ? 97.5 : 95.0;
    } else {
        below = 50.0;
        for (size_t i = 1; i < p.size(); ++i) {
            if (value > p[i]) continue;
            const double span = p[i] - p[i - 1];
            below = span > 0 ? ranks[i - 1] + (value - p[i - 1]) / span * (ranks[i] - ranks[i - 1]) : ranks[i];
            break;
        }
    }
    return higherIsBetter ? below : 100.0 - below;
}

void ProInsightsView::SetComparison(const ProComparisonInput& in) {
    using State = ProComparisonInput::State;
    std::vector<ProCompareRow> rows;
    if (in.state == State::Ready) {
        for (const auto& def : CompareDefs()) {
            if (!in.pro && !def.headline) continue;
            const auto p = in.percentiles.find(def.key);
            const auto y = in.yours.find(def.key);
            if (p == in.percentiles.end() || y == in.yours.end()) continue;
            const double better = BetterThan(y->second, p->second, def.higherIsBetter);
            rows.push_back({def.label, def.share ? std::format("{:.0f}%", y->second * 100.0) : std::format("{:.1f}", y->second),
                            std::format("Better than {:.0f}% of games", better), std::format("{:.0f}%", better),
                            better >= 60.0 ? 1 : better <= 40.0 ? -1
                                                                : 0});
        }
    }
    std::string mode = "hidden", message;
    const std::string bucket = in.playlist + " at " + RankLabel(in.rankGroup);
    if (!rows.empty()) {
        mode = "ready";
    } else if (in.state == State::Collecting) {
        mode = "message";
        message = "Still collecting data for " + bucket + ". Comparisons appear once enough players share summaries.";
    } else if (in.state == State::NeedsSharing && in.optedIn) {
        mode = "message";
        message = "Your first match summaries upload shortly. Comparisons appear after that.";
    } else if (in.state == State::NeedsSharing && (in.pro || in.offerEnabled)) {
        mode = "share";
        message = "Share match summaries (no names or player IDs) to see how your boost, speed and kickoffs compare with " + bucket + ".";
    }
    const std::string title = "How you compare: " + bucket;
    if (rows != m_compareRows) {
        m_compareRows = std::move(rows);
        Dirty("compare_rows");
    }
    if (mode != m_compareMode || message != m_compareMessage || title != m_compareTitle) {
        m_compareMode = mode;
        m_compareMessage = message;
        m_compareTitle = title;
        Dirty("compare_mode");
        Dirty("compare_message");
        Dirty("compare_title");
    }
}

ProInsightsView::Mode ProInsightsView::ModeFor(const EntitlementSnapshot& entitlement, bool engineAvailable) {
    if (entitlement.IsPro() && engineAvailable) return Mode::Pro;
    if (entitlement.IsPro() || entitlement.offerEnabled) return Mode::Preview;
    return Mode::Hidden;
}

void ProInsightsView::Bind(Rml::DataModelConstructor& c) {
    if (auto s = c.RegisterStruct<ProFindingRow>()) {
        s.RegisterMember("headline", &ProFindingRow::headline);
        s.RegisterMember("detail", &ProFindingRow::detail);
        s.RegisterMember("practice", &ProFindingRow::practice);
        s.RegisterMember("numbers", &ProFindingRow::numbers);
        s.RegisterMember("severity", &ProFindingRow::severity);
    }
    c.RegisterArray<std::vector<ProFindingRow>>();
    if (auto s = c.RegisterStruct<ProOption>()) {
        s.RegisterMember("id", &ProOption::id);
        s.RegisterMember("label", &ProOption::label);
    }
    c.RegisterArray<std::vector<ProOption>>();
    if (auto s = c.RegisterStruct<ProTrendRow>()) {
        s.RegisterMember("label", &ProTrendRow::label);
        s.RegisterMember("value", &ProTrendRow::value);
        s.RegisterMember("width", &ProTrendRow::width);
        s.RegisterMember("games", &ProTrendRow::games);
    }
    c.RegisterArray<std::vector<ProTrendRow>>();
    if (auto s = c.RegisterStruct<ProPartyRow>()) {
        s.RegisterMember("names", &ProPartyRow::names);
        s.RegisterMember("playlist", &ProPartyRow::playlist);
        s.RegisterMember("record", &ProPartyRow::record);
        s.RegisterMember("delta", &ProPartyRow::delta);
        s.RegisterMember("goals", &ProPartyRow::goals);
        s.RegisterMember("summary", &ProPartyRow::summary);
        s.RegisterMember("tone", &ProPartyRow::tone);
    }
    c.RegisterArray<std::vector<ProPartyRow>>();
    if (auto s = c.RegisterStruct<ProStatRow>()) {
        s.RegisterMember("label", &ProStatRow::label);
        s.RegisterMember("value", &ProStatRow::value);
    }
    c.RegisterArray<std::vector<ProStatRow>>();
    if (auto s = c.RegisterStruct<ProCompareRow>()) {
        s.RegisterMember("label", &ProCompareRow::label);
        s.RegisterMember("yours", &ProCompareRow::yours);
        s.RegisterMember("standing", &ProCompareRow::standing);
        s.RegisterMember("width", &ProCompareRow::width);
        s.RegisterMember("tone", &ProCompareRow::tone);
    }
    c.RegisterArray<std::vector<ProCompareRow>>();
    c.Bind("compare_mode", &m_compareMode);
    c.Bind("compare_title", &m_compareTitle);
    c.Bind("compare_message", &m_compareMessage);
    c.Bind("compare_rows", &m_compareRows);

    c.Bind("pro_mode", &m_modeName);
    c.Bind("pro_loading", &m_loading);
    c.Bind("pro_locked_message", &m_lockedMessage);
    c.Bind("coach_sessions", &m_coachSessions);
    c.Bind("coach_session_label", &m_coachSessionLabel);
    c.Bind("coach_playlists", &m_coachPlaylists);
    c.Bind("coach_playlist", &m_coachPlaylist);
    c.Bind("coach_meta", &m_coachMeta);
    c.Bind("coach_empty", &m_coachEmpty);
    c.Bind("coach_findings", &m_findings);
    c.Bind("coach_top", &m_topFinding);
    c.BindFunc("coach_can_prev", [this](Rml::Variant& v) { v = m_coachSessionIndex + 1 < m_coachSessions.size(); });
    c.BindFunc("coach_can_next", [this](Rml::Variant& v) { v = m_coachSessionIndex > 0; });
    c.Bind("pro_trend_metrics", &m_trendMetrics);
    c.Bind("pro_trend_metric", &m_trendMetric);
    c.Bind("pro_trend_playlists", &m_trendPlaylists);
    c.Bind("pro_trend_playlist", &m_trendPlaylist);
    c.Bind("pro_trend_weeks", &m_trendWeeks);
    c.Bind("pro_trend_seasons", &m_trendSeasons);
    c.Bind("pro_trends_empty", &m_trendsEmpty);
    c.Bind("pro_duos", &m_duos);
    c.Bind("pro_trios", &m_trios);
    c.Bind("pro_duo_empty", &m_duoEmpty);
    c.Bind("pro_wrapped_stats", &m_wrappedStats);
    c.Bind("pro_wrapped_findings", &m_wrappedFindings);
    c.Bind("pro_wrapped_months", &m_wrappedMonths);
    c.Bind("pro_wrapped_parties", &m_wrappedParties);
    c.Bind("pro_wrapped_empty", &m_wrappedEmpty);

    m_trendMetrics.clear();
    for (const auto& d : MetricDefs())
        m_trendMetrics.push_back({d.id, d.label});
}

void ProInsightsView::Attach(Rml::DataModelHandle handle) {
    m_handle = handle;
    m_bound = true;
}

void ProInsightsView::Detach() {
    m_bound = false;
}

void ProInsightsView::Dirty(const char* name) {
    if (m_bound) m_handle.DirtyVariable(name);
}

void ProInsightsView::DirtyAll() {
    if (m_bound) m_handle.DirtyAllVariables();
}

bool ProInsightsView::SetMode(Mode mode) {
    if (mode == m_mode) return false;
    m_mode = mode;
    m_modeName = mode == Mode::Pro ? "pro" : mode == Mode::Preview ? "preview"
                                                                   : "hidden";
    m_lockedMessage.clear();
    if (mode == Mode::Preview) {
        const std::map<int, std::string> names = {{11, "Doubles"}, {13, "Standard"}};
        m_coachSessions = {{"0", "Sample session"}};
        m_coachSessionIndex = 0;
        m_coachSessionLabel = "Sample session";
        m_coachPlaylists = {{"11", "Doubles"}};
        m_coachPlaylist = "11";
        SetCoach(ProEngine::Samples::Coach());
        SetTrends(ProEngine::Samples::Trends());
        SetDuo(ProEngine::Samples::Duo(), names);
        SetWrapped(ProEngine::Samples::Wrapped(), names);
    } else {
        m_findings.clear();
        m_topFinding.clear();
        m_trendsSource = {};
        RebuildTrendRows();
        m_duos.clear();
        m_trios.clear();
        m_wrappedStats.clear();
        m_wrappedFindings.clear();
        m_wrappedMonths.clear();
        m_wrappedParties.clear();
    }
    DirtyAll();
    return true;
}

void ProInsightsView::SetLoading(bool loading) {
    if (m_loading == loading) return;
    m_loading = loading;
    Dirty("pro_loading");
}

void ProInsightsView::SetLockedMessage(const std::string& message) {
    m_lockedMessage = message;
    Dirty("pro_locked_message");
}

void ProInsightsView::SetCoachSessions(std::vector<ProOption> sessions, size_t selected) {
    m_coachSessions = std::move(sessions);
    m_coachSessionIndex = m_coachSessions.empty() ? 0 : std::min(selected, m_coachSessions.size() - 1);
    m_coachSessionLabel = m_coachSessions.empty() ? "" : m_coachSessions[m_coachSessionIndex].label;
    Dirty("coach_sessions");
    Dirty("coach_session_label");
    Dirty("coach_can_prev");
    Dirty("coach_can_next");
}

bool ProInsightsView::StepCoachSession(int delta) {
    const auto next = static_cast<int64_t>(m_coachSessionIndex) + delta;
    if (next < 0 || next >= static_cast<int64_t>(m_coachSessions.size())) return false;
    m_coachSessionIndex = static_cast<size_t>(next);
    m_coachSessionLabel = m_coachSessions[m_coachSessionIndex].label;
    Dirty("coach_session_label");
    Dirty("coach_can_prev");
    Dirty("coach_can_next");
    return true;
}

int64_t ProInsightsView::SelectedCoachSession() const {
    return m_coachSessions.empty() ? 0 : std::stoll(m_coachSessions[m_coachSessionIndex].id);
}

void ProInsightsView::SetCoachPlaylists(std::vector<ProOption> playlists, const std::string& selected) {
    m_coachPlaylists = std::move(playlists);
    const bool known = std::any_of(m_coachPlaylists.begin(), m_coachPlaylists.end(), [&](const auto& o) { return o.id == selected; });
    m_coachPlaylist = known ? selected : m_coachPlaylists.empty() ? ""
                                                                  : m_coachPlaylists.front().id;
    Dirty("coach_playlists");
    Dirty("coach_playlist");
}

bool ProInsightsView::SelectCoachPlaylist(const std::string& id) {
    if (id == m_coachPlaylist) return false;
    if (std::none_of(m_coachPlaylists.begin(), m_coachPlaylists.end(), [&](const auto& o) { return o.id == id; })) return false;
    m_coachPlaylist = id;
    Dirty("coach_playlist");
    return true;
}

int ProInsightsView::SelectedCoachPlaylist() const {
    return m_coachPlaylist.empty() ? -1 : std::stoi(m_coachPlaylist);
}

void ProInsightsView::SetCoach(const ProEngine::CoachReport& report) {
    m_findings.clear();
    for (const auto& f : report.findings)
        m_findings.push_back(Row(f));
    m_topFinding = m_findings.empty() ? "" : m_findings.front().headline;
    m_coachMeta = report.sessionMatches > 0
                      ? std::format("{} game{} in {} compared with {} from your last 30 days", report.sessionMatches,
                                    report.sessionMatches == 1 ? "" : "s", report.playlist.empty() ? "this playlist" : report.playlist,
                                    report.baselineMatches)
                      : "";
    m_coachEmpty = report.locked ? "Refresh your Pro status in Settings > Accounts to see this report." : report.emptyReason;
    Dirty("coach_findings");
    Dirty("coach_top");
    Dirty("coach_meta");
    Dirty("coach_empty");
}

void ProInsightsView::SetTrends(const ProEngine::ProTrendsReport& report) {
    m_trendsSource = report;
    m_trendPlaylists.clear();
    for (const auto& p : report.playlists)
        m_trendPlaylists.push_back({std::to_string(p.playlistId), p.playlist});
    const bool known = std::any_of(m_trendPlaylists.begin(), m_trendPlaylists.end(), [&](const auto& o) { return o.id == m_trendPlaylist; });
    if (!known) m_trendPlaylist = m_trendPlaylists.empty() ? "" : m_trendPlaylists.front().id;
    m_trendsEmpty = report.locked ? "Refresh your Pro status in Settings > Accounts to see your trends." : report.emptyReason;
    Dirty("pro_trend_playlists");
    Dirty("pro_trend_playlist");
    Dirty("pro_trends_empty");
    RebuildTrendRows();
}

void ProInsightsView::SetTrendMetric(const std::string& id) {
    m_trendMetric = Metric(id).id;
    Dirty("pro_trend_metric");
    RebuildTrendRows();
}

void ProInsightsView::SetTrendPlaylist(const std::string& id) {
    m_trendPlaylist = id;
    Dirty("pro_trend_playlist");
    RebuildTrendRows();
}

void ProInsightsView::RebuildTrendRows() {
    m_trendWeeks.clear();
    m_trendSeasons.clear();
    const auto& def = Metric(m_trendMetric);
    const ProEngine::PlaylistSeries* series = nullptr;
    for (const auto& p : m_trendsSource.playlists)
        if (std::to_string(p.playlistId) == m_trendPlaylist) series = &p;
    auto build = [&](const std::vector<ProEngine::TrendPoint>& points, bool weekly, std::vector<ProTrendRow>& out) {
        float max = 0;
        for (const auto& p : points)
            if (const auto v = p.metrics.*def.field) max = std::max(max, *v);
        // Latest first, capped so the section stays short.
        for (auto it = points.rbegin(); it != points.rend() && out.size() < 12; ++it) {
            const auto v = it->metrics.*def.field;
            if (!v) continue;
            const float width = def.share ? *v : max > 0 ? *v / max
                                                         : 0.0f;
            out.push_back({weekly ? "Week of " + Date(it->startsAtUnix, "%b %d") : std::format("Season {}", it->season),
                           Format(def, *v), std::format("{:.0f}%", std::clamp(width, 0.0f, 1.0f) * 100.0f),
                           std::format("{} games", it->matches)});
        }
    };
    if (series) {
        build(series->weekly, true, m_trendWeeks);
        build(series->seasons, false, m_trendSeasons);
    }
    Dirty("pro_trend_weeks");
    Dirty("pro_trend_seasons");
}

void ProInsightsView::SetDuo(const ProEngine::DuoReport& report, const std::map<int, std::string>& playlistNames) {
    m_duos.clear();
    m_trios.clear();
    for (const auto& p : report.duos)
        m_duos.push_back(Party(p, playlistNames));
    for (const auto& p : report.trios)
        m_trios.push_back(Party(p, playlistNames));
    m_duoEmpty = report.locked ? "Refresh your Pro status in Settings > Accounts to see duo and trio reports." : report.emptyReason;
    Dirty("pro_duos");
    Dirty("pro_trios");
    Dirty("pro_duo_empty");
}

void ProInsightsView::SetWrapped(const ProEngine::WrappedFull& w, const std::map<int, std::string>& playlistNames) {
    m_wrappedStats.clear();
    m_wrappedFindings.clear();
    m_wrappedMonths.clear();
    m_wrappedParties.clear();
    m_wrappedEmpty = w.locked ? "Refresh your Pro status in Settings > Accounts to see your full Wrapped." : w.emptyReason;
    if (!w.locked && w.emptyReason.empty()) {
        auto add = [&](const char* label, std::string value) {
            if (!value.empty() && value != "-") m_wrappedStats.push_back({label, std::move(value)});
        };
        add("Hours played", std::format("{:.1f}", w.hours));
        add("Best win streak", std::to_string(w.bestWinStreak));
        add("Goals / assists / saves", std::format("{} / {} / {}", w.goals, w.assists, w.saves));
        if (w.fastestGoalKph) add("Fastest goal", std::format("{:.0f} km/h", *w.fastestGoalKph));
        add("Playstyle", StyleLabel(w.playstyle));
        if (!w.playstyleEarly.empty() && w.playstyleEarly != w.playstyleLate)
            add("Style shift", StyleLabel(w.playstyleEarly) + " to " + StyleLabel(w.playstyleLate));
        add("Kickoffs won", PctOrDash(w.metrics.kickoffWinRate));
        add("One-goal games won", PctOrDash(w.metrics.lateWinRate));
        add("Overtimes won", PctOrDash(w.metrics.overtimeWinRate));
        add("Best arena", w.bestArena);
        add("Worst arena", w.worstArena);
        for (const auto& f : w.findings)
            m_wrappedFindings.push_back(Row(f));
        for (const auto& m : w.months)
            if (m.metrics.winRate)
                m_wrappedMonths.push_back({Date(m.startsAtUnix, "%b %Y"), std::format("{:.0f}%", *m.metrics.winRate * 100.0f),
                                           std::format("{:.0f}%", *m.metrics.winRate * 100.0f), std::format("{} games", m.matches)});
        for (size_t i = 0; i < w.parties.duos.size() && i < 3; ++i)
            m_wrappedParties.push_back(Party(w.parties.duos[i], playlistNames));
    }
    Dirty("pro_wrapped_stats");
    Dirty("pro_wrapped_findings");
    Dirty("pro_wrapped_months");
    Dirty("pro_wrapped_parties");
    Dirty("pro_wrapped_empty");
}
