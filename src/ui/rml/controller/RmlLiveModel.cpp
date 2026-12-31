#include "ui/rml/controller/RmlLiveModel.hpp"
#include "utils/DisplayText.hpp"

#include <RmlUi/Core/Context.h>
#include <RmlUi/Core/DataModelHandle.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <sstream>

#include "ui/Formatting.hpp"
#include "ui/rml/controller/RmlUiController.hpp"
#include "ui/rml/controller/RatingCellFormat.hpp"
#include "ui/rml/widgets/RankHistoryChart.hpp"

namespace {
    struct StringField {
        const char* name;
        Rml::String LiveValues::* member;
    };

    struct ToneField {
        const char* name;
        int LiveValues::* member;
    };

    struct MatchStatField {
        const char* name;
        LiveMatchStat LiveMatchStats::* member;
    };

    constexpr MatchStatField kMatchStatFields[] = {
        {"goals", &LiveMatchStats::goals},
        {"shots", &LiveMatchStats::shots},
        {"saves", &LiveMatchStats::saves},
        {"assists", &LiveMatchStats::assists},
        {"demos", &LiveMatchStats::demos},
        {"demoed", &LiveMatchStats::demoed},
        {"max_goal_speed", &LiveMatchStats::max_goal_speed},
        {"last_goal_speed", &LiveMatchStats::last_goal_speed},
        {"max_ball_speed", &LiveMatchStats::max_ball_speed},
        {"crossbars", &LiveMatchStats::crossbars},
        {"hardest_crossbar", &LiveMatchStats::hardest_crossbar},
        {"fastest_goal", &LiveMatchStats::fastest_goal},
        {"kickoff_touch", &LiveMatchStats::kickoff_touch},
        {"own_goals", &LiveMatchStats::own_goals},
    };

    constexpr StringField kStringFields[] = {
        {"session_record", &LiveValues::session_record},
        {"session_goals", &LiveValues::session_goals},
        {"session_saves", &LiveValues::session_saves},
        {"session_assists", &LiveValues::session_assists},
        {"session_wins", &LiveValues::session_wins},
        {"session_losses", &LiveValues::session_losses},
        {"session_demos", &LiveValues::session_demos},
        {"session_boost", &LiveValues::session_boost},
        {"session_goal_participation", &LiveValues::session_goal_participation},
        {"session_mmr", &LiveValues::session_mmr},
        {"session_net", &LiveValues::session_net},
        {"demo_game_count", &LiveValues::demo_game_count},
        {"demo_game_kd", &LiveValues::demo_game_kd},
        {"demo_session_count", &LiveValues::demo_session_count},
        {"demo_session_kd", &LiveValues::demo_session_kd},
        {"roster_arena", &LiveValues::roster_arena},
        {"dashboard_status", &LiveValues::dashboard_status},
    };

    constexpr ToneField kToneFields[] = {
        {"session_mmr_tone", &LiveValues::session_mmr_tone},
        {"demo_game_tone", &LiveValues::demo_game_tone},
        {"demo_session_tone", &LiveValues::demo_session_tone},
    };

    int KdTone(int demos, int demoed) {
        const char* cls = RmlUiController::DemoKdClass(demos, demoed);
        if (std::strcmp(cls, "win") == 0) return 1;
        if (std::strcmp(cls, "loss") == 0) return -1;
        return 0;
    }

    std::string Speed(float kph, bool imperial) {
        return kph > 0.0f ? DisplayText::Speed(kph, imperial) : DisplayText::kNoValue;
    }

    std::string Time(float seconds, int precision) {
        return seconds > 0.0f ? RmlUiDetail::FormatNumber(seconds, precision) + " s" : DisplayText::kNoValue;
    }

    LiveMatchStats ComputeMatchStats(const LiveMatchSnapshot& snapshot, const ConfigData& config) {
        const auto& match = snapshot.currentMatch;
        const bool hasMatch = snapshot.inMatch || snapshot.matchFinalized;
        const bool hasPlayer = hasMatch && !snapshot.spectating && (snapshot.myTeam == 0 || snapshot.myTeam == 1);
        const auto count = [&](int you, int lobby) -> LiveMatchStat {
            return {hasPlayer ? std::to_string(you) : DisplayText::kNoValue,
                    hasMatch && lobby >= you ? std::to_string(lobby) : DisplayText::kNoValue};
        };
        const auto speed = [&](float you, float lobby) -> LiveMatchStat {
            return {Speed(you, config.imperial_units), Speed(lobby, config.imperial_units)};
        };
        const auto crossbar = [&](float you, float lobby) -> LiveMatchStat {
            if (config.crossbar_display_mode == "speed") return speed(you * 0.036f, lobby * 0.036f);
            const auto force = [](float value) -> std::string {
                return value > 0.0f ? std::to_string(std::lround(value)) : DisplayText::kNoValue;
            };
            return {force(you), force(lobby)};
        };

        LiveMatchStats stats;
        stats.has_match = hasMatch;
        stats.goals = count(match.goalsSelf, match.goals);
        stats.shots = count(match.shotsSelf, match.shots);
        stats.saves = count(match.savesSelf, match.saves);
        stats.assists = count(match.assistsSelf, match.assists);
        stats.demos = count(match.demosSelf, match.demos);
        stats.demoed = {hasPlayer ? std::to_string(match.demoedSelf) : DisplayText::kNoValue, DisplayText::kNoValue};
        stats.max_goal_speed = speed(match.maxGoalSpeedSelf, match.maxGoalSpeed);
        stats.last_goal_speed = speed(snapshot.lastGoalSpeedSelf, snapshot.lastGoalSpeed);
        stats.max_ball_speed = speed(match.maxBallSpeedSelf, match.maxBallSpeed);
        stats.crossbars = count(match.crossbarsSelf, match.crossbars);
        stats.hardest_crossbar = crossbar(match.maxImpactForceSelf, match.maxImpactForce);
        stats.fastest_goal = {Time(match.fastestGoalTimeSelf, 1), Time(match.fastestGoalTime, 1)};
        stats.kickoff_touch = {Time(match.kickoffFirstTouchSecondsSelf.value_or(0.0f), 2),
                               Time(match.kickoffFirstTouchSecondsOthers.value_or(0.0f), 2)};
        stats.show_own_goals = hasMatch && match.ownGoals > 0;
        if (stats.show_own_goals) stats.own_goals = count(match.ownGoalsSelf, match.ownGoals);
        return stats;
    }
}

bool LiveMatchStat::Measured() {
    return (!you.empty() && you != DisplayText::kNoValue) || (!lobby.empty() && lobby != DisplayText::kNoValue);
}

bool LiveMatchStats::HasStats() {
    if (has_match) return true;
    for (const auto& field : kMatchStatFields)
        if ((this->*field.member).Measured()) return true;
    return false;
}

LiveValues ComputeLiveValues(const LiveMatchSnapshot& snapshot, const ConfigData& config, StatsApiConfig::Connection connection) {
    const auto& match = snapshot.currentMatch;
    const auto& session = snapshot.sessionTotals;
    const int ratingChange = static_cast<int>(std::lround(session.totalMmrChange));
    const float gp = session.teamGoals > 0
                         ? 100.0f * static_cast<float>(session.goalParticipations) / static_cast<float>(session.teamGoals)
                         : 0.0f;
    const auto demos = CalculateSessionDemolitionCounts(session, match, snapshot.matchFinalized);

    LiveValues v;
    v.match_stats = ComputeMatchStats(snapshot, config);

    v.session_record = RmlUiDetail::FormatRecord(session.wins, session.losses);
    v.session_wins = std::to_string(session.wins);
    v.session_losses = std::to_string(session.losses);
    v.session_goals = std::to_string(session.goals);
    v.session_saves = std::to_string(session.saves);
    v.session_assists = std::to_string(session.assists);
    v.session_demos = std::to_string(session.demos);
    v.session_boost = RmlUiDetail::GroupThousands(CalculateSessionBoostPickedUp(session, match, snapshot.matchFinalized));
    v.session_goal_participation = session.teamGoals > 0 ? RmlUiDetail::FormatNumber(gp, 0) + "%" : DisplayText::kNoValue;
    if (session.rating && !session.rating->ranked.value) {
        v.session_mmr = DisplayText::kNoValue;
    } else {
        v.session_mmr = (ratingChange >= 0 ? "+" : "") + std::to_string(ratingChange);
        if (session.rating && session.rating->ranked.status == SessionRating::Status::Partial)
            v.session_mmr += " (partial)";
        v.session_mmr_tone = ratingChange > 0 ? 1 : ratingChange < 0 ? -1
                                                                     : 0;
    }
    v.session_net = std::to_string(session.wins - session.losses);

    v.demo_game_count = std::to_string(match.demosSelf) + "-" + std::to_string(match.demoedSelf);
    v.demo_game_kd = RmlUiController::FormatDemoKd(match.demosSelf, match.demoedSelf);
    v.demo_game_tone = KdTone(match.demosSelf, match.demoedSelf);
    v.demo_session_count = std::to_string(demos.demos) + "-" + std::to_string(demos.demoed);
    v.demo_session_kd = RmlUiController::FormatDemoKd(demos.demos, demos.demoed);
    v.demo_session_tone = KdTone(demos.demos, demos.demoed);

    v.roster_arena = snapshot.arenaName.empty() ? (snapshot.inMatch ? "Active match" : "No active match connected") : snapshot.arenaName;
    v.dashboard_status = connection == StatsApiConfig::Connection::Disconnected     ? "DISCONNECTED"
                         : connection == StatsApiConfig::Connection::WaitingForData ? "WAITING FOR DATA"
                         : !snapshot.inMatch                                        ? "WAITING IN LOBBY"
                         : snapshot.arenaName.empty()                               ? "ACTIVE MATCH"
                                                                                    : "ACTIVE MATCH · " + snapshot.arenaName;
    return v;
}

bool RmlLiveModel::Create(Rml::Context* context) {
    Reset();
    if (!context) return false;
    Rml::DataModelConstructor constructor = context->CreateDataModel("live");
    if (!constructor) return false;

    for (const auto& field : kStringFields)
        constructor.Bind(field.name, &(m_values.*field.member));
    for (const auto& field : kToneFields)
        constructor.Bind(field.name, &(m_values.*field.member));

    auto stat = constructor.RegisterStruct<LiveMatchStat>();
    auto stats = constructor.RegisterStruct<LiveMatchStats>();
    if (!stat || !stats || !stat.RegisterMember("you", &LiveMatchStat::you) ||
        !stat.RegisterMember("lobby", &LiveMatchStat::lobby) ||
        !stat.RegisterMember("measured", &LiveMatchStat::Measured)) return false;
    for (const auto& field : kMatchStatFields)
        if (!stats.RegisterMember(field.name, field.member)) return false;
    if (!stats.RegisterMember("has_match", &LiveMatchStats::has_match) ||
        !stats.RegisterMember("has_stats", &LiveMatchStats::HasStats) ||
        !stats.RegisterMember("show_own_goals", &LiveMatchStats::show_own_goals) ||
        !constructor.Bind("match_stats", &m_values.match_stats)) return false;

    auto row = constructor.RegisterStruct<GamemodeBreakdownViewModel::Row>();
    auto breakdown = constructor.RegisterStruct<GamemodeBreakdownViewModel>();
    if (!row || !breakdown ||
        !row.RegisterMember("mode", &GamemodeBreakdownViewModel::Row::mode) ||
        !row.RegisterMember("wins", &GamemodeBreakdownViewModel::Row::wins) ||
        !row.RegisterMember("losses", &GamemodeBreakdownViewModel::Row::losses) ||
        !row.RegisterMember("total", &GamemodeBreakdownViewModel::Row::total) ||
        !row.RegisterMember("percent", &GamemodeBreakdownViewModel::Row::Percent) ||
        !constructor.RegisterArray<GamemodeBreakdownViewModel::Rows>() ||
        !breakdown.RegisterMember("rows", &GamemodeBreakdownViewModel::rows) ||
        !breakdown.RegisterMember("scope", &GamemodeBreakdownViewModel::ScopeOption) ||
        !constructor.Bind("gamemodes", &m_gamemodes)) return false;
    if (!BindOverlayCards(constructor) || !BindRankWidgets(constructor) ||
        !BindHistoryWidgets(constructor) || !BindMmrGraph(constructor)) return false;

    m_handle = constructor.GetModelHandle();
    m_bound = true;
    return true;
}

void RmlLiveModel::Reset() {
    m_handle = {};
    m_bound = false;
    m_lastInput.reset();
    m_overlayCards.clear();
    m_overlayExpanded = false;
    m_lastRankWidgetsInput.reset();
    m_rankProfile.reset();
    m_rankSeen = {};
    m_rankNext.reset();
    m_rankLeg.reset();
    m_lastPreviousGamesInput.reset();
    m_lastStreaksStatsInput.reset();
    m_lastMmrGraphInput.reset();
}

void RmlLiveModel::Dirty(const char* name) {
    if (m_bound) m_handle.DirtyVariable(name);
}

bool RmlLiveModel::BindMmrGraph(Rml::DataModelConstructor& constructor) {
    using Graph = MmrGraphView;
    auto pan = constructor.RegisterStruct<Graph::Pan>();
    auto band = constructor.RegisterStruct<Graph::Band>();
    auto boundary = constructor.RegisterStruct<Graph::Boundary>();
    auto segment = constructor.RegisterStruct<Graph::Segment>();
    auto point = constructor.RegisterStruct<Graph::Point>();
    auto tick = constructor.RegisterStruct<Graph::Tick>();
    auto graph = constructor.RegisterStruct<Graph>();
    return pan && band && boundary && segment && point && tick && graph &&
           tick.RegisterMember("x", &Graph::Tick::x) &&
           tick.RegisterMember("number", &Graph::Tick::number) &&
           constructor.RegisterArray<decltype(Graph::ticks)>() &&
           graph.RegisterMember("ticks", &Graph::ticks) &&
           pan.RegisterMember("range", &Graph::Pan::range) &&
           pan.RegisterMember("can_pan_older", &Graph::Pan::can_pan_older) &&
           pan.RegisterMember("can_pan_newer", &Graph::Pan::can_pan_newer) &&
           constructor.RegisterArray<Graph::PanRows>() &&
           band.RegisterMember("top", &Graph::Band::top) &&
           band.RegisterMember("height", &Graph::Band::height) &&
           band.RegisterMember("css_class", &Graph::Band::css_class) &&
           band.RegisterMember("tint", &Graph::Band::tint) &&
           band.RegisterMember("color", &Graph::Band::color) &&
           band.RegisterMember("name", &Graph::Band::name) &&
           band.RegisterMember("floor", &Graph::Band::floor) &&
           constructor.RegisterArray<decltype(Graph::bands)>() &&
           boundary.RegisterMember("css_class", &Graph::Boundary::css_class) &&
           boundary.RegisterMember("top", &Graph::Boundary::top) &&
           boundary.RegisterMember("color", &Graph::Boundary::color) &&
           boundary.RegisterMember("tooltip", &Graph::Boundary::tooltip) &&
           boundary.RegisterMember("below", &Graph::Boundary::below) &&
           constructor.RegisterArray<decltype(Graph::boundaries)>() &&
           segment.RegisterMember("points", &Graph::Segment::points) &&
           constructor.RegisterArray<decltype(Graph::segments)>() &&
           point.RegisterMember("css_class", &Graph::Point::css_class) &&
           point.RegisterMember("x", &Graph::Point::x) &&
           point.RegisterMember("y", &Graph::Point::y) &&
           point.RegisterMember("hit_width", &Graph::Point::hit_width) &&
           point.RegisterMember("hit_margin", &Graph::Point::hit_margin) &&
           point.RegisterMember("tooltip_left", &Graph::Point::tooltip_left) &&
           point.RegisterMember("tooltip", &Graph::Point::tooltip) &&
           point.RegisterMember("below", &Graph::Point::below) &&
           constructor.RegisterArray<decltype(Graph::points)>() &&
           graph.RegisterMember("category", &Graph::category) &&
           graph.RegisterMember("category_label", &Graph::category_label) &&
           graph.RegisterMember("mode", &Graph::mode) &&
           graph.RegisterMember("session_title", &Graph::session_title) &&
           graph.RegisterMember("viewing_account", &Graph::viewing_account) &&
           graph.RegisterMember("height", &Graph::height) &&
           graph.RegisterMember("empty_text", &Graph::empty_text) &&
           graph.RegisterMember("empty_hint", &Graph::empty_hint) &&
           graph.RegisterMember("alternate_category", &Graph::alternate_category) &&
           graph.RegisterMember("latest_delta", &Graph::latest_delta) &&
           graph.RegisterMember("baseline", &Graph::baseline) &&
           graph.RegisterMember("first_label", &Graph::first_label) &&
           graph.RegisterMember("last_label", &Graph::last_label) &&
           graph.RegisterMember("neutral_label", &Graph::neutral_label) &&
           graph.RegisterMember("upgrade_x", &Graph::upgrade_x) &&
           graph.RegisterMember("arrival", &Graph::arrival) &&
           graph.RegisterMember("halo_class", &Graph::halo_class) &&
           graph.RegisterMember("halo_x", &Graph::halo_x) &&
           graph.RegisterMember("halo_y", &Graph::halo_y) &&
           graph.RegisterMember("grid_mid", &Graph::grid_mid) &&
           graph.RegisterMember("grid_mid_label", &Graph::grid_mid_label) &&
           graph.RegisterMember("grid_upper", &Graph::grid_upper) &&
           graph.RegisterMember("grid_center", &Graph::grid_center) &&
           graph.RegisterMember("grid_lower", &Graph::grid_lower) &&
           graph.RegisterMember("has_points", &Graph::has_points) &&
           graph.RegisterMember("pan", &Graph::pan) &&
           graph.RegisterMember("bands", &Graph::bands) &&
           graph.RegisterMember("boundaries", &Graph::boundaries) &&
           graph.RegisterMember("segments", &Graph::segments) &&
           graph.RegisterMember("points", &Graph::points) &&
           // Registered here because the documents that bind a chart share these types.
           RegisterRankChart(constructor) &&
           constructor.Bind("mmr_graph", &m_mmrGraph);
}

bool RmlLiveModel::BindOverlayCards(Rml::DataModelConstructor& constructor) {
    auto widget = constructor.RegisterStruct<OverlayCardView::Widget>();
    if (!widget ||
        !widget.RegisterMember("visible", &OverlayCardView::Widget::visible) ||
        !widget.RegisterMember("first", &OverlayCardView::Widget::first) ||
        !widget.RegisterMember("roster_footer", &OverlayCardView::Widget::roster_footer) ||
        !constructor.RegisterArray<decltype(OverlayCardView::widgets)>()) return false;

    auto card = constructor.RegisterStruct<OverlayCardView>();
    return card &&
           card.RegisterMember("widgets", &OverlayCardView::widgets) &&
           card.RegisterMember("visible", &OverlayCardView::visible) &&
           card.RegisterMember("leaving", &OverlayCardView::leaving) &&
           card.RegisterMember("multiple", &OverlayCardView::multiple) &&
           card.RegisterMember("left", &OverlayCardView::left) &&
           card.RegisterMember("top", &OverlayCardView::top) &&
           card.RegisterMember("width", &OverlayCardView::width) &&
           constructor.RegisterArray<decltype(m_overlayCards)>() &&
           constructor.Bind("overlay_cards", &m_overlayCards) &&
           constructor.Bind("overlay_expanded", &m_overlayExpanded);
}

void RmlLiveModel::DirtyOverlayCards() {
    Dirty("overlay_cards");
}

bool RmlLiveModel::SetOverlayExpanded(bool expanded) {
    if (m_overlayExpanded == expanded) return false;
    m_overlayExpanded = expanded;
    Dirty("overlay_expanded");
    return true;
}

bool RmlLiveModel::Refresh(std::shared_ptr<const LiveMatchSnapshot> snapshot, const ConfigData& config, StatsApiConfig::Connection connection) {
    const bool crossbarSpeed = config.crossbar_display_mode == "speed";
    const auto& next = *snapshot;
    const bool unchanged = m_lastInput &&
                           m_lastConnection == connection &&
                           m_lastImperial == config.imperial_units &&
                           m_lastCrossbarSpeed == crossbarSpeed &&
                           m_lastInput->currentMatch == next.currentMatch &&
                           m_lastInput->sessionTotals == next.sessionTotals &&
                           m_lastInput->matchFinalized == next.matchFinalized &&
                           m_lastInput->myTeam == next.myTeam &&
                           m_lastInput->spectating == next.spectating &&
                           m_lastInput->lastGoalSpeed == next.lastGoalSpeed &&
                           m_lastInput->lastGoalSpeedSelf == next.lastGoalSpeedSelf &&
                           m_lastInput->arenaName == next.arenaName &&
                           m_lastInput->inMatch == next.inMatch;
    m_lastInput = std::move(snapshot);
    if (unchanged) return false;

    m_lastImperial = config.imperial_units;
    m_lastCrossbarSpeed = crossbarSpeed;
    m_lastConnection = connection;
    return SetValues(ComputeLiveValues(*m_lastInput, config, connection));
}

Rml::String RmlLiveModel::GamemodeBreakdownViewModel::Row::Percent() {
    if (total == 0) return DisplayText::kNoValue;
    const float percent = total > 0 ? 100.0f * wins / static_cast<float>(total) : 0.0f;
    return RmlUiDetail::FormatNumber(percent, 1) + "%";
}

Rml::String RmlLiveModel::GamemodeBreakdownViewModel::ScopeOption() {
    return ToConfigString(scope == GamemodeBreakdownScope::AllTime ? scope : GamemodeBreakdownScope::CurrentSession);
}

bool RmlLiveModel::RefreshGamemodeBreakdown(const RmlRenderSnapshot& snapshot, const ConfigData& config) {
    GamemodeBreakdownViewModel next;
    next.scope = ScopeFromConfigString(config.gamemode_breakdown_scope);
    const auto* stats = snapshot.accountStats.value.get();
    const auto* records = next.scope == GamemodeBreakdownScope::CurrentSession ? &snapshot.live->sessionGamemodes
                          : stats                                              ? &stats->gamemodes
                                                                               : nullptr;
    const std::array<std::pair<const char*, bool>, 3> modes{{{"1v1", config.show_gamemode_record_1v1},
                                                             {"2v2", config.show_gamemode_record_2v2},
                                                             {"3v3", config.show_gamemode_record_3v3}}};
    for (const auto& [mode, enabled] : modes) {
        if (!enabled) continue;
        auto& row = next.rows.values[next.rows.count++];
        row.mode = mode;
        if (records) {
            if (auto it = records->find(mode); it != records->end()) {
                row.wins = it->second.wins;
                row.losses = it->second.losses;
                row.total = it->second.total;
            }
        }
    }
    if (next == m_gamemodes) return false;
    m_gamemodes = std::move(next);
    Dirty("gamemodes");
    return true;
}

bool RmlLiveModel::BindHistoryWidgets(Rml::DataModelConstructor& constructor) {
    if (!constructor.RegisterArray<LegacyRatingCell>()) return false;

    auto card = constructor.RegisterStruct<PreviousGameCard>();
    if (!card ||
        !card.RegisterMember("css_class", &PreviousGameCard::css_class) ||
        !card.RegisterMember("action", &PreviousGameCard::action) ||
        !card.RegisterMember("match_id", &PreviousGameCard::match_id) ||
        !card.RegisterMember("guid", &PreviousGameCard::guid) ||
        !card.RegisterMember("playlist", &PreviousGameCard::playlist) ||
        !card.RegisterMember("score", &PreviousGameCard::score) ||
        !card.RegisterMember("last_score", &PreviousGameCard::last_score) ||
        !card.RegisterMember("rating", &PreviousGameCard::rating) ||
        !card.RegisterMember("time", &PreviousGameCard::time) ||
        !card.RegisterMember("legacy", &PreviousGameCard::legacy) ||
        !constructor.RegisterArray<decltype(PreviousGamesViewModel::cards)>()) return false;

    auto previous = constructor.RegisterStruct<PreviousGamesViewModel>();
    if (!previous ||
        !previous.RegisterMember("heading", &PreviousGamesViewModel::heading) ||
        !previous.RegisterMember("empty_text", &PreviousGamesViewModel::empty_text) ||
        !previous.RegisterMember("cards", &PreviousGamesViewModel::cards) ||
        !constructor.Bind("previous_games", &m_previousGames)) return false;

    auto streaks = constructor.RegisterStruct<StreaksStatsViewModel>();
    if (!streaks ||
        !streaks.RegisterMember("current", &StreaksStatsViewModel::current) ||
        !streaks.RegisterMember("current_tone", &StreaksStatsViewModel::current_tone) ||
        !streaks.RegisterMember("longest_win", &StreaksStatsViewModel::longest_win) ||
        !streaks.RegisterMember("longest_loss", &StreaksStatsViewModel::longest_loss) ||
        !streaks.RegisterMember("show_longest_loss", &StreaksStatsViewModel::show_longest_loss) ||
        !constructor.Bind("streaks_stats", &m_streaksStats)) return false;

    m_legacyRatingTooltip = RmlUiDetail::kLegacyRatingTooltip;
    return constructor.Bind("legacy_rating_tooltip", &m_legacyRatingTooltip);
}

bool RmlLiveModel::BindRankWidgets(Rml::DataModelConstructor& constructor) {
    if (!constructor.RegisterArray<decltype(RosterPlayer::divisions)>()) return false;

    auto label = constructor.RegisterStruct<DisplayLabel>();
    if (!label ||
        !label.RegisterMember("text", &DisplayLabel::text)) return false;
    if (!constructor.RegisterArray<std::vector<DisplayLabel>>()) return false;

    auto scout = constructor.RegisterStruct<Scout>();
    if (!scout ||
        !scout.RegisterMember("css_class", &Scout::css_class) ||
        !scout.RegisterMember("label", &Scout::label) ||
        !scout.RegisterMember("preview", &Scout::preview) ||
        !scout.RegisterMember("has_preview", &Scout::has_preview)) return false;
    if (!constructor.RegisterArray<ScoutAction>()) return false;

    auto player = constructor.RegisterStruct<RosterPlayer>();
    if (!player ||
        !player.RegisterMember("name", &RosterPlayer::name) ||
        !player.RegisterMember("primary_id", &RosterPlayer::primary_id) ||
        !player.RegisterMember("profile_id", &RosterPlayer::profile_id) ||
        !player.RegisterMember("profile_action", &RosterPlayer::profile_action) ||
        !player.RegisterMember("platform", &RosterPlayer::platform) ||
        !player.RegisterMember("platform_class", &RosterPlayer::platform_class) ||
        !player.RegisterMember("rank_label", &RosterPlayer::rank_label) ||
        !player.RegisterMember("rank_color", &RosterPlayer::rank_color) ||
        !player.RegisterMember("rank_tip", &RosterPlayer::rank_tip) ||
        !player.RegisterMember("rank_icon", &RosterPlayer::rank_icon) ||
        !player.RegisterMember("rank_source", &RosterPlayer::rank_source) ||
        !player.RegisterMember("divisions", &RosterPlayer::divisions) ||
        !player.RegisterMember("match_count", &RosterPlayer::match_count) ||
        !player.RegisterMember("wins", &RosterPlayer::wins) ||
        !player.RegisterMember("streak", &RosterPlayer::streak) ||
        !player.RegisterMember("streak_label", &RosterPlayer::streak_label) ||
        !player.RegisterMember("scout", &RosterPlayer::scout) ||
        !player.RegisterMember("tags", &RosterPlayer::tags) ||
        !player.RegisterMember("with_record", &RosterPlayer::with_record) ||
        !player.RegisterMember("with_tip", &RosterPlayer::with_tip) ||
        !player.RegisterMember("against_record", &RosterPlayer::against_record) ||
        !player.RegisterMember("against_tip", &RosterPlayer::against_tip) ||
        !player.RegisterMember("self", &RosterPlayer::self) ||
        !player.RegisterMember("first_encounter", &RosterPlayer::first_encounter)) return false;
    if (!constructor.RegisterArray<std::vector<RosterPlayer>>()) return false;

    auto team = constructor.RegisterStruct<RosterTeam>();
    if (!team ||
        !team.RegisterMember("label", &RosterTeam::label) ||
        !team.RegisterMember("css_class", &RosterTeam::css_class) ||
        !team.RegisterMember("players", &RosterTeam::players)) return false;
    if (!constructor.RegisterArray<decltype(RosterViewModel::teams)>()) return false;

    auto roster = constructor.RegisterStruct<RosterViewModel>();
    if (!roster ||
        !roster.RegisterMember("category", &RosterViewModel::category) ||
        !roster.RegisterMember("category_label", &RosterViewModel::category_label) ||
        !roster.RegisterMember("playlist_icon", &RosterViewModel::playlist_icon) ||
        !roster.RegisterMember("streak_playlist", &RosterViewModel::streak_playlist) ||
        !roster.RegisterMember("has_players", &RosterViewModel::HasPlayers) ||
        !roster.RegisterMember("teams", &RosterViewModel::teams)) return false;

    auto hint = constructor.RegisterStruct<RankSourceHint>();
    if (!hint ||
        !hint.RegisterMember("message", &RankSourceHint::message) ||
        !hint.RegisterMember("action", &RankSourceHint::action) ||
        !hint.RegisterMember("button", &RankSourceHint::button)) return false;

    auto cell = constructor.RegisterStruct<LobbyCell>();
    if (!cell ||
        !cell.RegisterMember("rank", &LobbyCell::rank) ||
        !cell.RegisterMember("rating", &LobbyCell::rating) ||
        !cell.RegisterMember("matches", &LobbyCell::matches) ||
        !cell.RegisterMember("tooltip", &LobbyCell::tooltip) ||
        !cell.RegisterMember("color", &LobbyCell::color) ||
        !cell.RegisterMember("placeholder", &LobbyCell::placeholder)) return false;
    if (!constructor.RegisterArray<std::vector<LobbyCell>>()) return false;

    auto lobbyRow = constructor.RegisterStruct<LobbyRow>();
    if (!lobbyRow ||
        !lobbyRow.RegisterMember("name", &LobbyRow::name) ||
        !lobbyRow.RegisterMember("platform", &LobbyRow::platform) ||
        !lobbyRow.RegisterMember("platform_class", &LobbyRow::platform_class) ||
        !lobbyRow.RegisterMember("cells", &LobbyRow::cells) ||
        !lobbyRow.RegisterMember("self", &LobbyRow::self)) return false;
    if (!constructor.RegisterArray<std::vector<LobbyRow>>()) return false;

    auto lobby = constructor.RegisterStruct<LobbyRanksViewModel>();
    if (!lobby ||
        !lobby.RegisterMember("columns", &LobbyRanksViewModel::columns) ||
        !lobby.RegisterMember("rows", &LobbyRanksViewModel::rows)) return false;

    auto delta = constructor.RegisterStruct<RankDelta>();
    if (!delta ||
        !delta.RegisterMember("value", &RankDelta::value) ||
        !delta.RegisterMember("tooltip", &RankDelta::tooltip) ||
        !delta.RegisterMember("css_class", &RankDelta::css_class)) return false;

    auto progress = constructor.RegisterStruct<RankProgressViewModel>();
    if (!progress ||
        !progress.RegisterMember("empty_text", &RankProgressViewModel::empty_text) ||
        !progress.RegisterMember("rank", &RankProgressViewModel::rank) ||
        !progress.RegisterMember("rank_color", &RankProgressViewModel::rank_color) ||
        !progress.RegisterMember("next_rank", &RankProgressViewModel::next_rank) ||
        !progress.RegisterMember("next_color", &RankProgressViewModel::next_color) ||
        !progress.RegisterMember("note", &RankProgressViewModel::note) ||
        !progress.RegisterMember("position", &RankProgressViewModel::position) ||
        !progress.RegisterMember("track_color", &RankProgressViewModel::track_color) ||
        !progress.RegisterMember("lower", &RankProgressViewModel::lower) ||
        !progress.RegisterMember("upper", &RankProgressViewModel::upper) ||
        !progress.RegisterMember("available", &RankProgressViewModel::available) ||
        !progress.RegisterMember("placement", &RankProgressViewModel::placement)) return false;

    return constructor.Bind("roster", &m_roster) &&
           constructor.Bind("rank_source_hint", &m_rankSourceHint) &&
           constructor.Bind("lobby_ranks", &m_lobbyRanks) &&
           constructor.Bind("rank_progress", &m_rankProgress);
}

bool RmlLiveModel::RefreshRankWidgets(const RmlRenderSnapshot& snapshot, const ConfigData& config,
                                      MmrCategory rosterCategory, MmrCategory progressCategory, bool sessionExpired, bool animateProgress) {
    const bool ranksOn = RmlUiDetail::RankSourceAvailable(config, snapshot.accountSignedIn);
    const RankWidgetsInput input{
        snapshot.live->rosterMetadataVersion,
        snapshot.notesVersion,
        config.show_player_streaks && snapshot.live->inMatch && !snapshot.live->nonLiveReplayActive ? snapshot.live->playlistId : -1,
        rosterCategory,
        progressCategory,
        config.lobby_rank_columns,
        config.show_extra_playlists,
        config.use_rank_icons,
        config.use_roman_numerals,
        config.show_account_wins_overlay,
        ranksOn,
        !ranksOn && OmniNet::Available(),
        !ranksOn && sessionExpired,
        config.second_monitor_mode,
    };
    const bool sameAccount = m_lastRankWidgetsPrimaryId == snapshot.myPrimaryId;
    if (sameAccount && m_lastRankWidgetsInput == input) return false;
    if (!sameAccount || (m_lastRankWidgetsInput && m_lastRankWidgetsInput->ranks_on != ranksOn)) m_rankProfile.reset();
    m_lastRankWidgetsInput = input;
    m_lastRankWidgetsPrimaryId = snapshot.myPrimaryId;

    RankSourceHint hint;
    if (input.session_expired) {
        hint = {"Your OmniStats session expired. Sign in again to load player ranks.", "session-sign-in", "Sign in"};
    } else if (!ranksOn) {
        hint = input.network_available
                   ? RankSourceHint{"Live updates are off. Connect live ranks in Accounts.", "open-rank-settings", "Connect"}
                   : RankSourceHint{"Live updates are off. Enable Tracker Network in Accounts.", "open-rank-settings", "Configure"};
    }

    bool changed = false;
    const auto update = [&]<class T>(const char* name, T& current, T next) {
        if (next == current) return;
        current = std::move(next);
        Dirty(name);
        changed = true;
    };
    update("roster", m_roster, BuildRoster(snapshot, config, rosterCategory, ranksOn, input.streak_playlist_id));
    update("rank_source_hint", m_rankSourceHint, std::move(hint));
    update("lobby_ranks", m_lobbyRanks, BuildLobbyRanks(snapshot, config, ranksOn));
    auto progress = BuildRankProgress(snapshot, config, progressCategory);
    if (progress != (m_rankNext ? *m_rankNext : m_rankProgress)) {
        SetRankProgress(std::move(progress), animateProgress);
        changed = true;
    }
    return changed;
}

std::string RmlLiveModel::RankPosition(float percent) {
    std::ostringstream length;
    length << percent << '%';
    return std::move(length).str();
}

void RmlLiveModel::SetRankProgress(RankProgressViewModel next, bool animate) {
    m_rankNext.reset();
    const bool positioned = next.percent >= 0.f || next.top;
    const bool moves = animate && positioned && m_rankSeen.percent >= 0.f && m_rankSeen.key == next.key;
    const auto seen = positioned ? std::exchange(m_rankSeen, next) : m_rankSeen;
    if (!moves) {
        ShowRankProgress(std::move(next));
        return;
    }
    const auto promoted = PromotionBetween(seen, next);
    if (next.top) {
        if (promoted == Promotion::None || seen.percent == 100.f)
            ShowRankProgress(std::move(next), {.promoted = promoted});
        else
            StartRankLeg(seen, seen.percent, 100.f, std::move(next));
        return;
    }
    const float to = next.percent;
    if (seen.floor == next.floor) {
        StartRankLeg(std::move(next), seen.percent, to);
        return;
    }
    const float edge = next.floor > seen.floor ? 100.f : 0.f;
    if (seen.percent == edge)
        StartRankLeg(std::move(next), 100.f - edge, to, {}, promoted);
    else
        StartRankLeg(seen, seen.percent, edge, std::move(next));
}

RmlLiveModel::Promotion RmlLiveModel::PromotionBetween(const RankProgressViewModel& before, const RankProgressViewModel& after) {
    if (after.floor <= before.floor || after.rank == before.rank) return Promotion::None;
    return after.tier == before.tier ? Promotion::Division : Promotion::Tier;
}

void RmlLiveModel::StartRankLeg(RankProgressViewModel view, float from, float to, std::optional<RankProgressViewModel> after, Promotion promoted) {
    m_rankNext = std::move(after);
    const auto ahead = m_rankNext ? PromotionBetween(view, *m_rankNext) : Promotion::None;
    const float hold = ahead == Promotion::Tier ? 0.38f : ahead == Promotion::Division ? 0.24f
                                                                                       : 0.f;
    const float seconds = m_rankNext || std::max(from, to) == 100.f ? 0.25f : 0.35f;
    if (to < from) {
        if (!m_rankNext) m_rankNext = view;
        view.position = RankPosition(from);
    } else {
        view.position = RankPosition(to);
    }
    ShowRankProgress(std::move(view), {from, to, seconds, hold, promoted});
}

void RmlLiveModel::ShowRankProgress(RankProgressViewModel view, RankLeg leg) {
    m_rankProgress = std::move(view);
    m_rankLeg = leg;
    Dirty("rank_progress");
}

void RmlLiveModel::FinishRankLeg() {
    auto next = std::exchange(m_rankNext, {});
    if (!next) return;
    if (next->floor == m_rankProgress.floor) {
        ShowRankProgress(std::move(*next));
        return;
    }
    const auto promoted = PromotionBetween(m_rankProgress, *next);
    if (next->top) {
        ShowRankProgress(std::move(*next), {.promoted = promoted});
        return;
    }
    const float start = next->floor > m_rankProgress.floor ? 0.f : 100.f;
    const float to = next->percent;
    StartRankLeg(std::move(*next), start, to, {}, promoted);
}

bool RmlLiveModel::SetValues(LiveValues values) {
    bool changed = false;
    if (m_values.match_stats != values.match_stats) {
        m_values.match_stats = std::move(values.match_stats);
        Dirty("match_stats");
        changed = true;
    }
    for (const auto& field : kStringFields) {
        Rml::String& current = m_values.*field.member;
        Rml::String& next = values.*field.member;
        if (current == next) continue;
        if (std::string_view(field.name).starts_with("session_")) {
            const auto pending = std::ranges::find(m_numberChanges, field.name, &NumberMotion::Change::field);
            if (pending == m_numberChanges.end()) m_numberChanges.push_back({field.name, current});
        }
        current = std::move(next);
        Dirty(field.name);
        changed = true;
    }
    for (const auto& field : kToneFields) {
        if (m_values.*field.member == values.*field.member) continue;
        m_values.*field.member = values.*field.member;
        Dirty(field.name);
        changed = true;
    }
    return changed;
}
