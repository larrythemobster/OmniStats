#include "ui/rml/views/RecapReview.hpp"
#include "utils/DisplayText.hpp"

#include "core/game/PlaylistMetadata.hpp"
#include "core/game/RankTiers.hpp"
#include "core/state/SessionAggregate.hpp"
#include "ui/Formatting.hpp"
#include "ui/rml/controller/RatingCellFormat.hpp"
#include "ui/rml/controller/RmlUiHelpers.hpp"
#include "ui/rml/controller/UiMotion.hpp"
#include "ui/rml/widgets/RmlMmrGraphLines.hpp"
#include <algorithm>
#include <cmath>
#include <format>

using namespace RmlUiDetail;

namespace {
    std::string RatingKey(const MatchRow& row) {
        if (PlaylistMetadata::HasAuthoritativeId(row.playlistId)) {
            auto key = PlaylistMetadata::MmrKey(row.playlistId);
            return key.empty() ? "playlist-" + std::to_string(row.playlistId) : key;
        }
        if (!row.ranked) return "casual";
        return row.gamemode.empty() ? row.playlist : row.gamemode;
    }

    std::string Participation(std::optional<int> goals, std::optional<int> contributions) {
        if (!goals) return DisplayText::kNoValue;
        if (*goals <= 0) return DisplayText::kNoValue;
        if (!contributions) return DisplayText::kNoValue;
        return std::to_string(std::lround(100.0 * *contributions / *goals)) + "%";
    }

    std::string Rating(std::optional<int> value, bool estimated) {
        if (!value) return DisplayText::kNoValue;
        return (estimated ? "~" : "") + std::to_string(*value);
    }
}

void RecapReview::Bind(Rml::DataModelConstructor& c) {
    if (auto p = c.RegisterStruct<Point>()) {
        p.RegisterMember("index", &Point::index);
        p.RegisterMember("x", &Point::x);
        p.RegisterMember("y", &Point::y);
        p.RegisterMember("left", &Point::left);
        p.RegisterMember("width", &Point::width);
        p.RegisterMember("rated", &Point::rated);
        p.RegisterMember("tick", &Point::tick);
        p.RegisterMember("win", &Point::win);
        p.RegisterMember("estimated", &Point::estimated);
    }
    c.RegisterArray<decltype(m_points)>();
    if (auto b = c.RegisterStruct<RecapGraph::Boundary>()) {
        b.RegisterMember("y", &RecapGraph::Boundary::y);
        b.RegisterMember("label", &RecapGraph::Boundary::shortLabel);
        b.RegisterMember("mmr", &RecapGraph::Boundary::mmr);
    }
    c.RegisterArray<decltype(m_rules)>();
    if (auto p = c.RegisterStruct<Playlist>()) {
        p.RegisterMember("name", &Playlist::name);
        p.RegisterMember("index", &Playlist::index);
    }
    c.RegisterArray<decltype(m_playlists)>();
    if (auto g = c.RegisterStruct<Game>()) {
        g.RegisterMember("title", &Game::title);
        g.RegisterMember("match_id", &Game::matchId);
        g.RegisterMember("result", &Game::result);
        g.RegisterMember("description", &Game::description);
        g.RegisterMember("teammates", &Game::teammates);
        g.RegisterMember("player", &Game::player);
        g.RegisterMember("rank", &Game::rank);
        g.RegisterMember("icon", &Game::icon);
        g.RegisterMember("rating", &Game::rating);
        g.RegisterMember("delta", &Game::delta);
        g.RegisterMember("tone", &Game::tone);
        g.RegisterMember("win", &Game::win);
        g.RegisterMember("legacy", &Game::legacy);
        g.RegisterMember("cursor_x", &Game::cursorX);
        g.RegisterMember("cursor_y", &Game::cursorY);
        g.RegisterMember("callout", &Game::callout);
        g.RegisterMember("right", &Game::alignRight);
    }
    if (auto s = c.RegisterStruct<Stat>()) {
        s.RegisterMember("label", &Stat::label);
        s.RegisterMember("game", &Stat::game);
        s.RegisterMember("session", &Stat::session);
    }
    c.RegisterArray<decltype(m_stats)>();
    c.Bind("review_available", &m_hasMatches);
    c.Bind("review_rated", &m_hasRatings);
    c.Bind("review_note", &m_note);
    c.Bind("review_playlists", &m_playlists);
    c.Bind("review_playlist", &m_playlist);
    c.Bind("review_label", &m_playlistLabel);
    c.Bind("review_points", &m_points);
    c.Bind("review_rules", &m_rules);
    c.Bind("review_curves", &m_curves);
    c.Bind("review_low", &m_min);
    c.Bind("review_high", &m_max);
    c.Bind("review_first", &m_first);
    c.Bind("review_last", &m_last);
    c.Bind("review_start_y", &m_startY);
    c.Bind("review_threshold", &m_threshold);
    c.Bind("review_active", &m_active);
    c.BindFunc("review_pin", [this](Rml::Variant& value) { value = m_pinned ? m_selected : -1; });
    c.Bind("review_prev", &m_prev);
    c.Bind("review_next", &m_next);
    c.Bind("review_game", &m_game);
    c.Bind("review_stats", &m_stats);
    m_handle = c.GetModelHandle();
}

void RecapReview::Dirty(const char* name) {
    if (m_handle) m_handle->DirtyVariable(name);
}

void RecapReview::StartPlotMotion(Rml::Element& card) {
    ResetPlotMotion();
    if (!m_hasRatings || !UiMotion::Full(card.GetContext())) return;
    m_motionCard = card.GetObserverPtr();
    StartRecapPlotMotion(card, m_rules, m_active == m_points.back().index && !m_game.icon.empty());
}

void RecapReview::ResetPlotMotion() {
    if (m_motionCard) ResetRecapPlotMotion(*m_motionCard.get());
    m_motionCard.reset();
}

void RecapReview::ResetSelection() {
    ResetPlotMotion();
    m_selected = m_active = m_playlist = -1;
    m_pinned = false;
    Dirty("review_pin");
    m_rows.reset();
    m_points.clear();
    m_playlists.clear();
    m_playlistByGame.clear();
    m_curves.clear();
    m_rules.clear();
    m_game = {};
    m_playlistLabel.clear();
    m_hasMatches = m_hasRatings = m_prev = m_next = false;
    for (auto key : {"review_available", "review_game", "review_points", "review_rules", "review_curves", "review_playlists", "review_label", "review_prev", "review_next", "review_active"})
        Dirty(key);
}

void RecapReview::SetSession(const SessionRecap& session, bool live) {
    const auto& account = session.account.empty() ? session.mmrOwnerPrimaryId : session.account;
    const auto id = live ? 0 : session.id;
    const bool changed = live != m_live || m_key.account != account || m_key.sessionId != id ||
                         (!id && (m_start != session.startedAtUnix || (!live && session.matchGuids != m_key.matchGuids)));
    if (changed || !session.Games()) ResetSelection();
    m_live = live;
    m_start = session.startedAtUnix;
    m_key.account = account;
    m_key.sessionId = id;
    if (id > 0)
        m_key.matchGuids.clear();
    else if (m_key.matchGuids != session.matchGuids)
        m_key.matchGuids = session.matchGuids;
    m_totalGames = session.Games();
    if (!m_hasMatches) {
        m_note = HasKey() ? "Loading match details…" : "Individual matches weren't recorded for this session.";
        Dirty("review_note");
    }
    const auto& t = session.totals;
    const auto known = [&](const char* field, int value) { return session.HasKnownOrdinary(field) ? std::to_string(value) : std::string(DisplayText::kNoValue); };
    if (m_stats.empty()) m_stats = {{"Goals"}, {"Assists"}, {"Saves"}, {"Goal participation"}};
    m_stats[0].session = known("goals", t.goals);
    m_stats[1].session = known("assists", t.assists);
    m_stats[2].session = known("saves", t.saves);
    m_stats[3].session = session.HasKnownOrdinary("teamGoals") && session.HasKnownOrdinary("goalParticipations")
                             ? Participation(t.teamGoals, t.goalParticipations)
                             : DisplayText::kNoValue;
    Dirty("review_stats");
}

bool RecapReview::Refresh(std::shared_ptr<const Rows> rows, bool loading, bool failed, bool roman, float widthDp) {
    if (rows == m_rows && m_loading == loading && m_failed == failed && m_roman == roman && m_width == widthDp && m_hasMatches) return false;
    m_loading = loading;
    m_failed = failed;
    m_roman = roman;
    m_width = widthDp;
    if (!rows || rows->empty()) {
        const std::string message = failed ? "Couldn't load match details. Retrying…" : loading ? "Loading match details…"
                                                                                                : "Individual matches weren't recorded for this session.";
        if (!m_hasMatches && m_note == message) return false;
        if (m_hasMatches) ResetSelection();
        m_note = message;
        Dirty("review_note");
        return true;
    }
    int selected = static_cast<int>(rows->size()) - 1;
    if (m_pinned && m_selected >= 0) {
        const auto& last = (*m_rows)[m_selected];
        auto it = std::ranges::find_if(*rows, [&](const MatchRow& item) {
            return last.matchId > 0 ? last.matchId == item.matchId : !last.matchGuid.empty() && last.matchGuid == item.matchGuid;
        });
        if (it != rows->end())
            selected = static_cast<int>(it - rows->begin());
        else
            m_pinned = false;
    }
    m_rows = std::move(rows);
    m_hasMatches = true;
    m_playlists.clear();
    m_playlistByGame.clear();
    for (int i = 0; i < Count(); ++i) {
        const auto& row = (*m_rows)[i];
        const auto key = RatingKey(row);
        auto it = std::ranges::find(m_playlists, key, &Playlist::key);
        if (it == m_playlists.end()) {
            const auto* mode = PlaylistMetadata::FindRatingMode(key);
            auto name = mode ? std::string(mode->label) : row.playlist.empty() ? std::string("Other")
                                                                               : SanitizeRmlText(row.playlist);
            m_playlists.push_back({key, std::move(name), static_cast<int>(m_playlists.size()), i});
            it = std::prev(m_playlists.end());
        }
        it->latest = i;
        m_playlistByGame.push_back(it->index);
    }
    m_selected = selected;
    Dirty("review_pin");
    m_active = -1;
    m_playlist = m_playlistByGame[selected];
    Dirty("review_available");
    Dirty("review_playlists");
    BuildPlot();
    ShowGame(selected);
    return true;
}

void RecapReview::BuildPlot() {
    const auto& mode = m_playlists[m_playlist];
    const bool mixed = m_playlists.size() > 1;
    std::vector<int> filtered;
    m_points.clear();
    for (int i = 0; i < Count(); ++i) {
        if (m_playlistByGame[i] != m_playlist) continue;
        const auto& row = (*m_rows)[i];
        if (mixed) filtered.push_back(i);
        auto& p = m_points.emplace_back();
        p.index = i;
        p.win = row.win;
        p.estimated = row.mmrAfterStatus == HistoryRatingStatus::Estimated;
    }
    auto plot = RecapGraph::Build(*m_rows, mode.key, m_roman, m_width, filtered);
    m_hasRatings = plot.hasRatings;
    m_min = std::to_string(plot.low);
    m_max = std::to_string(plot.high);
    m_startY = plot.start ? plot.startY : "";
    m_first = Rating(plot.start, plot.startEstimated);
    m_last = Rating(plot.finish, plot.finishEstimated);
    m_curves = std::move(plot.curves);
    m_rules = std::move(plot.boundaries);
    m_threshold.clear();
    if (!m_rules.empty()) m_threshold = m_rules.front().label + " at " + std::to_string(m_rules.front().mmr);
    m_playlistLabel = mode.name;
    if (mixed) m_playlistLabel += std::format(" · {} game{}", m_points.size(), m_points.size() == 1 ? "" : "s");
    const auto count = m_points.size();
    const float step = 100.f / static_cast<float>(std::max<size_t>(1, count - (plot.start ? 0 : 1)));
    bool gap = false, estimate = plot.startEstimated;
    for (size_t i = 0; i < count; ++i) {
        const auto& src = plot.points[i];
        auto& dst = m_points[i];
        dst.x = src.x;
        dst.y = src.y;
        dst.rated = src.rated;
        dst.tick = src.tick;
        const float center = count == 1 && !plot.start ? 50.f : (i + (plot.start ? 1 : 0)) * step;
        const float edge = std::min(4.f, step * 0.5f);
        const float left = std::max(-edge, center - step * 0.5f);
        dst.left = std::format("{:.4f}%", left);
        dst.width = std::format("{:.4f}%", std::min(100.f + edge, center + step * 0.5f) - left);
        gap |= !dst.rated;
        estimate |= dst.estimated;
    }
    m_note.clear();
    if (Count() != m_totalGames) m_note = std::format("{} of {} games recorded", Count(), m_totalGames);
    const auto add = [&](const char* text) {
        if (!m_note.empty()) m_note += " · ";
        m_note += text;
    };
    if (gap && m_hasRatings) add("Missing ratings");
    if (estimate) add("~ Estimated");
    for (auto key : {"review_playlist", "review_label", "review_points", "review_rated", "review_low", "review_high", "review_first", "review_last", "review_start_y", "review_threshold", "review_curves", "review_rules", "review_note"})
        Dirty(key);
}

void RecapReview::ShowGame(int index) {
    if (index < 0 || index >= Count()) return;
    ResetPlotMotion();
    if (m_playlist != m_playlistByGame[index]) {
        m_playlist = m_playlistByGame[index];
        BuildPlot();
    }
    m_active = index;
    m_prev = m_selected > 0;
    m_next = m_selected + 1 < Count();
    const auto& row = (*m_rows)[index];
    const auto& key = m_playlists[m_playlist].key;
    const auto& point = *std::ranges::lower_bound(m_points, index, {}, &Point::index);
    auto& game = m_game;
    game = {};
    game.title = "Game " + std::to_string(index + 1);
    if (row.matchId > 0) game.matchId = std::to_string(row.matchId);
    game.win = row.win;
    game.result = row.win ? "Win" : "Loss";
    if (row.hasScore) game.result += std::format(" {}-{}", row.ourScore, row.theirScore);
    game.description = row.arena.empty() ? "Unknown arena" : SanitizeRmlText(row.arena);
    for (size_t i = 0; i < row.teammates.size(); ++i) {
        game.teammates += i ? ", " : " · with ";
        game.teammates += SanitizeRmlText(row.teammates[i]);
    }
    game.player = row.localPlayerName.empty() ? "You" : SanitizeRmlText(row.localPlayerName);
    game.cursorX = point.x;
    game.cursorY = point.y;
    game.alignRight = point.index == m_points.back().index && (m_points.size() > 1 || !m_startY.empty());
    if (point.rated) {
        game.callout = Rating(row.mmrAfter, point.estimated);
        game.rating = game.callout + " MMR";
        game.legacy = row.mmrAfterStatus == HistoryRatingStatus::Legacy;
        if (!RankTiers::RankThresholdsForPlaylist(key).empty()) {
            const auto tier = RankTiers::GetRankTierForPlaylistMmr(key, *row.mmrAfter);
            game.rank = Format::RankTier(tier, m_roman);
            game.icon = "res://images/Tiers/" + std::to_string(TierResourceIndex(tier)) + ".png";
        }
    } else {
        game.rating = "MMR unavailable";
    }
    if (key == "casual") game.rank = "Casual · Unranked";
    if (row.mmrDelta && row.mmrDeltaStatus != HistoryRatingStatus::Unknown) {
        game.delta = FormatRatingCell(RatingCellStyle::History, {}, HistoryRatingStatus::Unknown, row.mmrDelta, row.mmrDeltaStatus).text;
        game.delta = "(" + game.delta + ")";
        game.tone = (*row.mmrDelta > 0) - (*row.mmrDelta < 0);
    }
    const auto stat = [](std::optional<int> value) { return value ? std::to_string(*value) : std::string(DisplayText::kNoValue); };
    m_stats[0].game = stat(row.myGoals);
    m_stats[1].game = stat(row.myAssists);
    m_stats[2].game = stat(row.mySaves);
    OrdinaryMatchInput input;
    input.goals = row.myGoals;
    input.assists = row.myAssists;
    input.SetParticipation(key, row.hasScore ? std::optional<int>(row.ourScore) : std::nullopt);
    m_stats[3].game = Participation(input.teamGoals, input.goalParticipations);
    for (auto name : {"review_game", "review_stats", "review_active", "review_prev", "review_next"})
        Dirty(name);
}

bool RecapReview::Hover(int index) {
    if (index < 0) index = m_selected;
    if (index < 0 || index == m_active || index >= Count() || m_playlistByGame[index] != m_playlist) return false;
    ShowGame(index);
    return true;
}

bool RecapReview::Select(int index) {
    if (index < 0 || index >= Count()) return false;
    m_pinned = true;
    m_selected = index;
    Dirty("review_pin");
    ShowGame(index);
    return true;
}

bool RecapReview::Step(int direction) {
    return Select(m_selected + direction);
}

bool RecapReview::SelectPlaylist(int index) {
    return index >= 0 && index < static_cast<int>(m_playlists.size()) && Select(m_playlists[index].latest);
}
