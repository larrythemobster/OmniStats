#include "ui/rml/views/HistoryView.hpp"
#include "utils/DisplayText.hpp"

#include <RmlUi/Core/Context.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <ctime>
#include <sstream>
#include <unordered_set>

#include "core/accounts/TrackedAccounts.hpp"
#include "core/game/MatchAnalytics.hpp"
#include "core/game/MatchStory.hpp"
#include "core/game/PlaylistMetadata.hpp"
#include "core/config/Config.hpp"
#include "core/state/LiveMatchSnapshot.hpp"
#include "ui/Formatting.hpp"
#include "ui/rml/controller/RatingCellFormat.hpp"
#include "ui/rml/controller/RmlUiController.hpp"
#include "ui/rml/controller/RmlUiHelpers.hpp"

using namespace RmlUiDetail;

namespace {
    int DeltaTone(int value) {
        return value > 0 ? 1 : value < 0 ? -1
                                         : 0;
    }

    std::string FormatDateTime(int64_t unixSeconds, Rml::String* separateDate = nullptr) {
        if (unixSeconds <= 0) return DisplayText::kNoValue;
        const std::time_t time = static_cast<std::time_t>(unixSeconds);
        std::tm local{};
        if (localtime_s(&local, &time) != 0) return DisplayText::kNoValue;
        char buffer[64]{};
        if (separateDate) {
            std::strftime(buffer, sizeof(buffer), "%d %b %Y", &local);
            *separateDate = buffer;
        }
        std::strftime(buffer, sizeof(buffer), separateDate ? "%H:%M" : "%a %d %b %Y, %H:%M", &local);
        return buffer;
    }

    std::string FormatMinutesSeconds(float seconds) {
        if (std::isnan(seconds) || seconds <= 0.0f) return "0:00";
        const int totalSec = std::max(0, static_cast<int>(std::lround(seconds)));
        const int mins = totalSec / 60;
        const int secs = totalSec % 60;
        char buf[32]{};
        std::snprintf(buf, sizeof(buf), "%d:%02d", mins, secs);
        return buf;
    }

    std::string FormatDurationAndOvertime(const std::optional<float>& durationSeconds,
                                          const std::optional<float>& overtimeSeconds) {
        std::string out;
        if (durationSeconds.has_value() && *durationSeconds > 0.0f) {
            out = FormatMinutesSeconds(*durationSeconds);
        }
        if (overtimeSeconds.has_value() && *overtimeSeconds > 0.0f) {
            const std::string ot = "+" + FormatMinutesSeconds(*overtimeSeconds) + " OT";
            if (out.empty()) {
                out = ot;
            } else {
                out += " (" + ot + ")";
            }
        }
        return out;
    }

    std::string FormatOptInt(const std::optional<int>& val) {
        return val.has_value() ? std::to_string(*val) : DisplayText::kNoValue;
    }

    std::optional<int> TeamCount(const std::vector<MatchDetailPlayer>& players, std::optional<int> MatchDetailPlayer::* field) {
        if (players.empty()) return std::nullopt;
        int total = 0;
        for (const auto& player : players) {
            const auto& value = player.*field;
            if (!player.hasStats || !value) return std::nullopt;
            total += *value;
        }
        return total;
    }

    std::optional<int> ShootingPercent(const std::vector<MatchDetailPlayer>& players, std::optional<int> shots) {
        if (!shots || *shots <= 0) return std::nullopt;
        const auto goals = TeamCount(players, &MatchDetailPlayer::goals);
        if (!goals || *goals > *shots) return std::nullopt;
        return static_cast<int>(100LL * *goals / *shots);
    }

    std::string ShortPlaylistBadge(const MatchRow& row) {
        if (!row.ranked) return row.playlistId != -1 && !row.playlist.empty() ? row.playlist : "Casual";
        if (row.gamemode == "1v1" || row.gamemode == "2v2" || row.gamemode == "3v3") return row.gamemode;
        if (!row.playlist.empty()) return row.playlist;
        return row.gamemode.empty() ? "Unknown" : row.gamemode;
    }

    std::string PrettifyEventName(const std::string& raw) {
        if (raw == "Shot") return "Shots";
        if (raw == "Save") return "Saves";
        if (raw == "EpicSave") return "Epic Saves";
        if (raw == "Assist") return "Assists";
        if (raw == "Goal") return "Goals";
        if (raw == "Demolish" || raw == "Demolition") return "Demos";
        if (raw == "Clear") return "Clears";
        if (raw == "Center") return "Centers";
        if (raw == "AerialHit") return "Aerial Hits";
        if (raw == "AerialGoal") return "Aerial Goals";
        if (raw == "BicycleHit") return "Bicycle Hits";
        if (raw == "TurtleGoal") return "Turtle Goals";
        if (raw == "HatTrick") return "Hat Tricks";
        if (raw == "Playmaker") return "Playmakers";
        if (raw == "Savior") return "Saviors";
        std::string out;
        for (size_t i = 0; i < raw.size(); ++i) {
            if (i > 0 && std::isupper(static_cast<unsigned char>(raw[i])) &&
                std::islower(static_cast<unsigned char>(raw[i - 1]))) {
                out += ' ';
            }
            out += raw[i];
        }
        return out;
    }

    std::string FormatSecAndPct(float sec, float total) {
        char buf[64]{};
        const float pct = total > 0.0f ? std::clamp(sec / total * 100.0f, 0.0f, 100.0f) : 0.0f;
        std::snprintf(buf, sizeof(buf), "%.1fs (%.1f%%)", sec, pct);
        return buf;
    }

    std::string FormatSec(float sec) {
        char buf[32]{};
        std::snprintf(buf, sizeof(buf), "%.1fs", sec);
        return buf;
    }

    std::string PctStr(float part, float total) {
        if (total <= 0.0f || part <= 0.0f) return "0%";
        const float pct = std::clamp(part / total * 100.0f, 0.0f, 100.0f);
        char buf[32]{};
        std::snprintf(buf, sizeof(buf), "%.1f%%", pct);
        return buf;
    }

    std::string FormatRating(int value, HistoryRatingStatus status) {
        return FormatRatingCell(RatingCellStyle::History, value, status).text;
    }

    template <typename Match>
    std::string FormatRatingSides(const Match& match) {
        const auto before = match.mmrBefore;
        const auto after = match.mmrAfter;
        if (match.mmrAfterStatus == HistoryRatingStatus::Legacy && !match.mmrDelta) {
            return after ? FormatRating(*after, match.mmrAfterStatus) : std::string{};
        }
        if (before && after) {
            return FormatRating(*before, match.mmrBeforeStatus) + " → " + FormatRating(*after, match.mmrAfterStatus);
        }
        if (before) return "Pre: " + FormatRating(*before, match.mmrBeforeStatus);
        if (after) return "Post: " + FormatRating(*after, match.mmrAfterStatus);
        return {};
    }

    template <typename Match>
    std::string FormatRatingDelta(const Match& match) {
        return FormatRatingCell(RatingCellStyle::History, std::nullopt, HistoryRatingStatus::Unknown,
                                match.mmrDelta, match.mmrDeltaStatus)
            .text;
    }

    const PlayerAnalytics* LocalPlayer(const MatchDetail& detail) {
        if (!detail.analytics) return nullptr;
        if (!detail.accountPrimaryId.empty())
            return detail.analytics->FindPlayer(detail.accountPrimaryId);
        for (const auto& p : detail.ourTeam) {
            if (p.isMe && !p.primaryId.empty()) return detail.analytics->FindPlayer(p.primaryId);
        }
        return nullptr;
    }

    bool HasReplayPickups(const PlayerAnalytics& player) {
        return player.replayPickups.has_value() || !player.padsTaken.empty();
    }

    bool HasPadCounts(const CarTelemetry& car) {
        return !car.padsUnavailable && (car.padsFromPickupEvents || car.sampledSeconds > 0.0f);
    }

    std::string PadSource(const PlayerAnalytics& player) {
        if (!HasPadCounts(*player.car)) return "Not measured";
        if (!player.car->padsFromPickupEvents) return "Estimated from live data";
        if (!HasReplayPickups(player)) return "Pickup events";
        if (!player.inferredPickups) return "Replay, estimates possible";
        if (*player.inferredPickups == 0) return "Replay pickup events";
        return "Replay, " + std::to_string(*player.inferredPickups) + " inferred";
    }

    int LocalTeam(const MatchDetail& detail, const PlayerAnalytics* me) {
        if (!detail.ourTeam.empty()) return detail.ourTeam.front().team == 1 ? 1 : 0;
        return me && me->team == 1 ? 1 : 0;
    }

    std::string RosterName(const MatchDetail& detail, const MatchDetailPlayer& player, bool hideNames) {
        if (!hideNames && !player.name.empty() && player.name != player.primaryId) return player.name;
        if (player.isMe) return "You";

        // Use the saved roster order, not a fragment of the account ID or the order of events.
        for (const auto* team : {&detail.ourTeam, &detail.theirTeam}) {
            int number = 0;
            for (const auto& p : *team) {
                if (p.isMe || (!hideNames && !p.name.empty() && p.name != p.primaryId)) continue;
                ++number;
                if (&p == &player)
                    return (team == &detail.ourTeam ? "Teammate " : "Opponent ") + std::to_string(number);
            }
        }
        return "Unknown player";
    }

    HistoryDetailPlayerRow FormatDetailPlayer(const MatchDetail& detail, const MatchDetailPlayer& p,
                                              const std::unordered_set<std::string>* notedKeys = nullptr,
                                              bool notesLoaded = false,
                                              bool imperial = false,
                                              bool hideNames = false) {
        HistoryDetailPlayerRow row;
        row.name = RosterName(detail, p, hideNames);
        if (!hideNames) row.primary_id = p.primaryId;
        if (!hideNames && !p.platform.empty()) {
            const PlatformKind kind = PlatformKindFor(p.platform);
            row.platform = PlatformBadgeLabel(kind, p.platform);
            row.platform_class = std::string("badge ") + PlatformClass(kind);
        }
        row.is_me = p.isMe;
        if (p.mmr > 0) {
            row.mmr = FormatRating(p.mmr, p.mmrStatus);
            row.legacy_mmr = p.mmrStatus == HistoryRatingStatus::Legacy;
        } else {
            row.mmr = DisplayText::kNoValue;
        }
        row.tier = p.tier.empty() ? "Unranked" : p.tier;
        row.tier_color = RmlUiDetail::CssColor(Format::RankColor(p.tier));
        if (p.isMe) {
            row.encounter = "You";
        } else if (p.encounter) {
            row.encounter = EncounterSummary(*p.encounter);
        }
        if (!p.isMe && notesLoaded && notedKeys) {
            if (const auto identity = PlayerNotes::IdentityFromPrimaryId(p.primaryId)) {
                row.can_note = true;
                row.has_note = notedKeys->count(identity->Key()) > 0;
            }
        }
        row.score = p.hasStats ? FormatOptInt(p.score) : DisplayText::kNoValue;
        row.goals = p.hasStats ? FormatOptInt(p.goals) : DisplayText::kNoValue;
        row.assists = p.hasStats ? FormatOptInt(p.assists) : DisplayText::kNoValue;
        row.saves = p.hasStats ? FormatOptInt(p.saves) : DisplayText::kNoValue;
        row.shots = p.hasStats ? FormatOptInt(p.shots) : DisplayText::kNoValue;
        row.demos = p.hasStats ? FormatOptInt(p.demos) : DisplayText::kNoValue;

        const PlayerAnalytics* pa = detail.analytics ? detail.analytics->FindPlayer(p.primaryId) : nullptr;
        if (p.touches.has_value()) {
            row.touches = std::to_string(*p.touches);
        } else if (pa) {
            row.touches = std::to_string(pa->hits);
        } else {
            row.touches = DisplayText::kNoValue;
        }

        if (pa) {
            row.avg_hit_speed = pa->hits > 0
                                    ? DisplayText::Speed(pa->AverageHitSpeed(), imperial)
                                    : DisplayText::kNoValue;
            row.aerial_hits = std::to_string(pa->aerialHits);
            row.first_touches = std::to_string(pa->firstTouches);
            row.demos_inflicted = std::to_string(pa->demosInflicted);
            row.demos_taken = std::to_string(pa->demosTaken);
            row.hits_by_third = std::to_string(pa->hitsByThird[0]) + " / " + std::to_string(pa->hitsByThird[1]) +
                                " / " + std::to_string(pa->hitsByThird[2]);
        } else {
            row.avg_hit_speed = DisplayText::kNoValue;
            row.aerial_hits = DisplayText::kNoValue;
            row.first_touches = DisplayText::kNoValue;
            row.demos_inflicted = p.hasStats ? FormatOptInt(p.demos) : DisplayText::kNoValue;
            row.demos_taken = DisplayText::kNoValue;
            row.hits_by_third = DisplayText::kNoValue;
        }
        return row;
    }
} // namespace

bool HistoryView::Create(Rml::Context* context) {
    Reset();
    if (!context) return false;
    Rml::DataModelConstructor constructor = context->CreateDataModel("history");
    if (!constructor) return false;

    if (auto opt = constructor.RegisterStruct<HistoryFilterOption>()) {
        opt.RegisterMember("id", &HistoryFilterOption::id);
        opt.RegisterMember("label", &HistoryFilterOption::label);
    }
    constructor.RegisterArray<std::vector<HistoryFilterOption>>();

    if (auto badge = constructor.RegisterStruct<HistoryMatchBadge>()) {
        badge.RegisterMember("label", &HistoryMatchBadge::label);
        badge.RegisterMember("badge_class", &HistoryMatchBadge::badge_class);
    }
    constructor.RegisterArray<std::vector<HistoryMatchBadge>>();

    if (auto row = constructor.RegisterStruct<HistoryMatchRow>()) {
        row.RegisterMember("match_id", &HistoryMatchRow::match_id);
        row.RegisterMember("result", &HistoryMatchRow::result);
        row.RegisterMember("win", &HistoryMatchRow::win);
        row.RegisterMember("pending", &HistoryMatchRow::pending);
        row.RegisterMember("playlist", &HistoryMatchRow::playlist);
        row.RegisterMember("score", &HistoryMatchRow::score);
        row.RegisterMember("has_score", &HistoryMatchRow::has_score);
        row.RegisterMember("mmr_delta", &HistoryMatchRow::mmr_delta);
        row.RegisterMember("mmr_tooltip", &HistoryMatchRow::mmr_tooltip);
        row.RegisterMember("upgrade_divider", &HistoryMatchRow::upgrade_divider);
        row.RegisterMember("mmr_tone", &HistoryMatchRow::mmr_tone);
        row.RegisterMember("has_stats", &HistoryMatchRow::has_stats);
        row.RegisterMember("goals", &HistoryMatchRow::goals);
        row.RegisterMember("assists", &HistoryMatchRow::assists);
        row.RegisterMember("saves", &HistoryMatchRow::saves);
        row.RegisterMember("shots", &HistoryMatchRow::shots);
        row.RegisterMember("badges", &HistoryMatchRow::badges);
        row.RegisterMember("arena", &HistoryMatchRow::arena);
        row.RegisterMember("teammates", &HistoryMatchRow::teammates);
        row.RegisterMember("date", &HistoryMatchRow::date);
        row.RegisterMember("time", &HistoryMatchRow::time);
        row.RegisterMember("day", &HistoryMatchRow::day);
        row.RegisterMember("day_record", &HistoryMatchRow::day_record);
        row.RegisterMember("day_mmr", &HistoryMatchRow::day_mmr);
        row.RegisterMember("day_tone", &HistoryMatchRow::day_tone);
        row.RegisterMember("has_replay", &HistoryMatchRow::has_replay);
    }
    constructor.RegisterArray<std::vector<HistoryMatchRow>>();

    if (auto player = constructor.RegisterStruct<HistoryDetailPlayerRow>()) {
        player.RegisterMember("name", &HistoryDetailPlayerRow::name);
        player.RegisterMember("can_open", &HistoryDetailPlayerRow::can_open);
        player.RegisterMember("platform", &HistoryDetailPlayerRow::platform);
        player.RegisterMember("platform_class", &HistoryDetailPlayerRow::platform_class);
        player.RegisterMember("is_me", &HistoryDetailPlayerRow::is_me);
        player.RegisterMember("mmr", &HistoryDetailPlayerRow::mmr);
        player.RegisterMember("legacy_mmr", &HistoryDetailPlayerRow::legacy_mmr);
        player.RegisterMember("tier", &HistoryDetailPlayerRow::tier);
        player.RegisterMember("tier_color", &HistoryDetailPlayerRow::tier_color);
        player.RegisterMember("encounter", &HistoryDetailPlayerRow::encounter);
        player.RegisterMember("primary_id", &HistoryDetailPlayerRow::primary_id);
        player.RegisterMember("can_note", &HistoryDetailPlayerRow::can_note);
        player.RegisterMember("has_note", &HistoryDetailPlayerRow::has_note);
        player.RegisterMember("score", &HistoryDetailPlayerRow::score);
        player.RegisterMember("goals", &HistoryDetailPlayerRow::goals);
        player.RegisterMember("assists", &HistoryDetailPlayerRow::assists);
        player.RegisterMember("saves", &HistoryDetailPlayerRow::saves);
        player.RegisterMember("shots", &HistoryDetailPlayerRow::shots);
        player.RegisterMember("demos", &HistoryDetailPlayerRow::demos);
        player.RegisterMember("touches", &HistoryDetailPlayerRow::touches);
        player.RegisterMember("avg_hit_speed", &HistoryDetailPlayerRow::avg_hit_speed);
        player.RegisterMember("aerial_hits", &HistoryDetailPlayerRow::aerial_hits);
        player.RegisterMember("first_touches", &HistoryDetailPlayerRow::first_touches);
        player.RegisterMember("demos_inflicted", &HistoryDetailPlayerRow::demos_inflicted);
        player.RegisterMember("demos_taken", &HistoryDetailPlayerRow::demos_taken);
        player.RegisterMember("hits_by_third", &HistoryDetailPlayerRow::hits_by_third);
    }
    constructor.RegisterArray<std::vector<HistoryDetailPlayerRow>>();

    if (auto event = constructor.RegisterStruct<HistoryEventRow>()) {
        event.RegisterMember("clock", &HistoryEventRow::clock);
        event.RegisterMember("type", &HistoryEventRow::type);
        event.RegisterMember("player", &HistoryEventRow::player);
        event.RegisterMember("detail", &HistoryEventRow::detail);
        event.RegisterMember("category", &HistoryEventRow::category);
    }
    constructor.RegisterArray<std::vector<HistoryEventRow>>();

    if (auto win = constructor.RegisterStruct<HistoryTimelineWindow>()) {
        win.RegisterMember("our_height", &HistoryTimelineWindow::our_height);
        win.RegisterMember("their_height", &HistoryTimelineWindow::their_height);
    }
    constructor.RegisterArray<std::vector<HistoryTimelineWindow>>();

    if (auto goal = constructor.RegisterStruct<HistoryTimelineGoal>()) {
        goal.RegisterMember("x_pct", &HistoryTimelineGoal::x_pct);
        goal.RegisterMember("score_label", &HistoryTimelineGoal::score_label);
        goal.RegisterMember("scorer", &HistoryTimelineGoal::scorer);
        goal.RegisterMember("is_our_team", &HistoryTimelineGoal::is_our_team);
    }
    constructor.RegisterArray<std::vector<HistoryTimelineGoal>>();

    if (auto stat = constructor.RegisterStruct<HistoryDetailStat>()) {
        stat.RegisterMember("label", &HistoryDetailStat::label);
        stat.RegisterMember("value", &HistoryDetailStat::value);
    }
    constructor.RegisterArray<std::vector<HistoryDetailStat>>();

    if (auto cmp = constructor.RegisterStruct<HistoryTeamCompareRow>()) {
        cmp.RegisterMember("label", &HistoryTeamCompareRow::label);
        cmp.RegisterMember("our_val", &HistoryTeamCompareRow::our_val);
        cmp.RegisterMember("their_val", &HistoryTeamCompareRow::their_val);
        cmp.RegisterMember("tone", &HistoryTeamCompareRow::tone);
        cmp.RegisterMember("has_bars", &HistoryTeamCompareRow::has_bars);
        cmp.RegisterMember("our_width", &HistoryTeamCompareRow::our_width);
        cmp.RegisterMember("their_width", &HistoryTeamCompareRow::their_width);
    }
    constructor.RegisterArray<std::vector<HistoryTeamCompareRow>>();

    if (auto car = constructor.RegisterStruct<HistoryCarRow>()) {
        car.RegisterMember("name", &HistoryCarRow::name);
        car.RegisterMember("is_me", &HistoryCarRow::is_me);
        car.RegisterMember("bpm", &HistoryCarRow::bpm);
        car.RegisterMember("avg_boost", &HistoryCarRow::avg_boost);
        car.RegisterMember("zero_boost", &HistoryCarRow::zero_boost);
        car.RegisterMember("full_boost", &HistoryCarRow::full_boost);
        car.RegisterMember("pads", &HistoryCarRow::pads);
        car.RegisterMember("avg_speed", &HistoryCarRow::avg_speed);
        car.RegisterMember("supersonic", &HistoryCarRow::supersonic);
        car.RegisterMember("air", &HistoryCarRow::air);
        car.RegisterMember("powerslides", &HistoryCarRow::powerslides);
    }
    constructor.RegisterArray<std::vector<HistoryCarRow>>();

    constructor.RegisterArray<std::vector<Rml::String>>();

    if (auto mech = constructor.RegisterStruct<HistoryMechanicsRow>()) {
        mech.RegisterMember("player_name", &HistoryMechanicsRow::player_name);
        mech.RegisterMember("is_me", &HistoryMechanicsRow::is_me);
        mech.RegisterMember("is_total", &HistoryMechanicsRow::is_total);
        mech.RegisterMember("values", &HistoryMechanicsRow::values);
    }
    constructor.RegisterArray<std::vector<HistoryMechanicsRow>>();

    if (auto dot = constructor.RegisterStruct<HistoryFieldDot>()) {
        dot.RegisterMember("x_pct", &HistoryFieldDot::x_pct);
        dot.RegisterMember("y_pct", &HistoryFieldDot::y_pct);
        dot.RegisterMember("dot_class", &HistoryFieldDot::dot_class);
        dot.RegisterMember("tooltip_class", &HistoryFieldDot::tooltip_class);
        dot.RegisterMember("player", &HistoryFieldDot::player);
        dot.RegisterMember("timing", &HistoryFieldDot::timing);
        dot.RegisterMember("speed", &HistoryFieldDot::speed);
        dot.RegisterMember("position", &HistoryFieldDot::position);
    }
    constructor.RegisterArray<std::vector<HistoryFieldDot>>();

    if (auto pad = constructor.RegisterStruct<HistoryBoostPad>()) {
        pad.RegisterMember("x_pct", &HistoryBoostPad::x_pct);
        pad.RegisterMember("y_pct", &HistoryBoostPad::y_pct);
        pad.RegisterMember("pad_class", &HistoryBoostPad::pad_class);
        pad.RegisterMember("tooltip_class", &HistoryBoostPad::tooltip_class);
        pad.RegisterMember("title", &HistoryBoostPad::title);
        pad.RegisterMember("taken", &HistoryBoostPad::taken);
    }
    constructor.RegisterArray<std::vector<HistoryBoostPad>>();

    if (auto fgoal = constructor.RegisterStruct<HistoryFieldGoal>()) {
        fgoal.RegisterMember("x_pct", &HistoryFieldGoal::x_pct);
        fgoal.RegisterMember("y_pct", &HistoryFieldGoal::y_pct);
        fgoal.RegisterMember("marker_class", &HistoryFieldGoal::marker_class);
        fgoal.RegisterMember("scorer", &HistoryFieldGoal::scorer);
        fgoal.RegisterMember("timing", &HistoryFieldGoal::timing);
        fgoal.RegisterMember("speed", &HistoryFieldGoal::speed);
        fgoal.RegisterMember("score", &HistoryFieldGoal::score);
        fgoal.RegisterMember("assist", &HistoryFieldGoal::assist);
        fgoal.RegisterMember("path_points", &HistoryFieldGoal::path_points);
        fgoal.RegisterMember("touch_x_pct", &HistoryFieldGoal::touch_x_pct);
        fgoal.RegisterMember("touch_y_pct", &HistoryFieldGoal::touch_y_pct);
    }
    constructor.RegisterArray<std::vector<HistoryFieldGoal>>();

    constructor.Bind("subtitle", &m_subtitle);
    constructor.Bind("playlist_filter", &m_playlistFilter);
    constructor.Bind("playlist_options", &m_playlistOptions);
    constructor.Bind("result_filter", &m_resultFilter);
    constructor.Bind("date_filter", &m_dateFilter);
    constructor.Bind("show_season_filters", &m_showSeasonFilters);
    constructor.Bind("filters_open", &m_filtersOpen);
    constructor.Bind("sort_filter", &m_sortFilter);
    constructor.Bind("with_player", &m_withPlayer);
    constructor.Bind("lineup_playlist", &m_lineupPlaylist);
    constructor.BindEventCallback("clear_teammate", [this](Rml::DataModelHandle, Rml::Event&, const Rml::VariantList&) {
        SetWithPlayer({});
    });
    constructor.Bind("against_player", &m_againstPlayer);
    constructor.Bind("arena_filter", &m_arenaFilter);
    constructor.Bind("name_search", &m_nameSearch);
    constructor.Bind("rows", &m_rows);
    constructor.Bind("by_day", &m_byDay);
    constructor.Bind("loading", &m_loading);
    constructor.Bind("has_more", &m_hasMore);
    constructor.Bind("has_highlights", &m_hasHighlights);
    constructor.Bind("has_estimates", &m_hasEstimates);
    constructor.Bind("total_count", &m_totalCount);
    constructor.Bind("empty_message", &m_emptyMessage);
    constructor.Bind("detail_open", &m_detailOpen);
    constructor.Bind("detail_loading", &m_detailLoading);
    constructor.Bind("detail_tab", &m_detailTab);
    constructor.Bind("detail_result", &m_detailResult);
    constructor.Bind("detail_win", &m_detailWin);
    constructor.Bind("detail_pending", &m_detailPending);
    constructor.Bind("can_set_result", &m_canSetResult);
    constructor.Bind("pending_account", &m_pendingAccount);
    constructor.Bind("pending_status", &m_pendingStatus);
    constructor.Bind("chosen_result", &m_chosenResult);
    constructor.Bind("detail_score", &m_detailScore);
    constructor.Bind("detail_has_score", &m_detailHasScore);
    constructor.Bind("hide_match_names", &m_hideMatchNames);
    constructor.Bind("detail_position", &m_detailPosition);
    constructor.Bind("previous_match_id", &m_previousMatchId);
    constructor.Bind("next_match_id", &m_nextMatchId);
    constructor.Bind("detail_playlist", &m_detailPlaylist);
    constructor.Bind("detail_arena", &m_detailArena);
    constructor.Bind("detail_time", &m_detailTime);
    constructor.Bind("detail_mmr_change", &m_detailMmrChange);
    constructor.Bind("detail_legacy_mmr", &m_detailLegacyMmr);
    constructor.Bind("detail_mmr_tone", &m_detailMmrTone);
    constructor.Bind("detail_duration", &m_detailDuration);
    constructor.Bind("detail_v1_note", &m_detailV1Note);
    constructor.Bind("has_v1_note", &m_hasV1Note);
    constructor.Bind("detail_our_team", &m_detailOurTeam);
    constructor.Bind("detail_their_team", &m_detailTheirTeam);
    constructor.Bind("detail_ballchasing_url", &m_detailBallchasingUrl);
    constructor.Bind("detail_confirm_delete", &m_detailConfirmDelete);

    if (auto row = constructor.RegisterStruct<HistoryReviewRow>()) {
        row.RegisterMember("clock", &HistoryReviewRow::clock);
        row.RegisterMember("text", &HistoryReviewRow::text);
        row.RegisterMember("negative", &HistoryReviewRow::negative);
    }
    constructor.RegisterArray<std::vector<HistoryReviewRow>>();
    constructor.Bind("review_visible", &m_reviewVisible);
    constructor.Bind("review_preview", &m_reviewPreview);
    constructor.Bind("review_message", &m_reviewMessage);
    constructor.Bind("review_no_analytics", &m_reviewNoAnalytics);
    constructor.Bind("review_rows", &m_reviewRows);
    constructor.Bind("review_replay", &m_hasReviewReplay);

    // Overview
    constructor.Bind("detail_stats", &m_detailStats);
    constructor.Bind("detail_story_lines", &m_detailStoryLines);
    constructor.Bind("timeline_has_data", &m_timelineHasData);
    constructor.Bind("timeline_windows", &m_timelineWindows);
    constructor.Bind("timeline_goals", &m_timelineGoals);
    constructor.Bind("team_compare_rows", &m_teamCompareRows);

    // Boost & movement
    constructor.Bind("has_car_telemetry", &m_hasCarTelemetry);
    constructor.Bind("has_legacy_stats", &m_hasLegacyStats);
    constructor.Bind("telemetry_note", &m_telemetryNote);
    constructor.Bind("car_has_steals", &m_carHasSteals);
    constructor.Bind("car_rows", &m_carRows);
    constructor.Bind("car_bpm", &m_carBpm);
    constructor.Bind("car_avg_boost", &m_carAvgBoost);
    constructor.Bind("car_zero_boost", &m_carZeroBoost);
    constructor.Bind("car_full_boost", &m_carFullBoost);
    constructor.Bind("car_boost_collected", &m_carBoostCollected);
    constructor.Bind("car_boost_used", &m_carBoostUsed);
    constructor.Bind("car_big_pads", &m_carBigPads);
    constructor.Bind("car_small_pads", &m_carSmallPads);
    constructor.Bind("car_pad_source", &m_carPadSource);
    constructor.Bind("car_stolen_pads", &m_carStolenPads);
    constructor.Bind("car_avg_speed", &m_carAvgSpeed);
    constructor.Bind("car_max_speed", &m_carMaxSpeed);
    constructor.Bind("car_powerslides", &m_carPowerslides);
    constructor.Bind("car_demo_time", &m_carDemoTime);
    constructor.Bind("boost_band_0", &m_boostBand0);
    constructor.Bind("boost_band_1", &m_boostBand1);
    constructor.Bind("boost_band_2", &m_boostBand2);
    constructor.Bind("boost_band_3", &m_boostBand3);
    constructor.Bind("speed_slow_pct", &m_speedSlowPct);
    constructor.Bind("speed_boost_pct", &m_speedBoostPct);
    constructor.Bind("speed_supersonic_pct", &m_speedSupersonicPct);
    constructor.Bind("speed_slow_label", &m_speedSlowLabel);
    constructor.Bind("speed_boost_label", &m_speedBoostLabel);
    constructor.Bind("speed_supersonic_label", &m_speedSupersonicLabel);
    constructor.Bind("surface_ground_pct", &m_surfaceGroundPct);
    constructor.Bind("surface_air_pct", &m_surfaceAirPct);
    constructor.Bind("surface_wall_pct", &m_surfaceWallPct);
    constructor.Bind("surface_ground_label", &m_surfaceGroundLabel);
    constructor.Bind("surface_air_label", &m_surfaceAirLabel);
    constructor.Bind("surface_wall_label", &m_surfaceWallLabel);
    constructor.Bind("legacy_boost_collected", &m_legacyBoostCollected);
    constructor.Bind("legacy_demoed", &m_legacyDemoed);
    constructor.Bind("legacy_crossbars", &m_legacyCrossbars);
    constructor.Bind("legacy_hardest_crossbar", &m_legacyHardestCrossbar);
    constructor.Bind("legacy_max_ball_speed", &m_legacyMaxBallSpeed);
    constructor.Bind("legacy_ownGoals", &m_legacyOwnGoals);
    constructor.Bind("boost_map_has_data", &m_boostMapHasData);
    constructor.Bind("boost_map_pads", &m_boostMapPads);
    constructor.Bind("boost_map_taken", &m_boostMapTaken);
    constructor.Bind("boost_map_evidence", &m_boostMapEvidence);
    constructor.Bind("boost_map_top_pad", &m_boostMapTopPad);

    // Mechanics
    constructor.Bind("has_mechanics", &m_hasMechanics);
    constructor.Bind("mechanics_columns", &m_mechanicsColumns);
    constructor.Bind("mechanics_rows", &m_mechanicsRows);

    // Field
    constructor.Bind("field_has_data", &m_fieldHasData);
    constructor.Bind("field_dots", &m_fieldDots);
    constructor.Bind("field_goals", &m_fieldGoals);
    constructor.Bind("field_touches_count", &m_fieldTouchesCount);
    constructor.Bind("field_goals_count", &m_fieldGoalsCount);
    constructor.Bind("pitch_legend_soft", &m_pitchLegendSoft);
    constructor.Bind("pitch_legend_med", &m_pitchLegendMed);
    constructor.Bind("pitch_legend_hard", &m_pitchLegendHard);

    // Events
    constructor.Bind("detail_events", &m_detailEvents);
    constructor.Bind("event_filter", &m_eventFilter);
    constructor.Bind("event_team_filter", &m_eventTeamFilter);
    constructor.Bind("event_team_available", &m_eventTeamAvailable);
    constructor.Bind("event_empty", &m_eventEmpty);

    m_handle = constructor.GetModelHandle();
    m_bound = true;
    return true;
}

void HistoryView::Reset() {
    motion = {};
    m_handle = {};
    m_bound = false;
    m_account.clear();
    m_hideMatchNames = true;
    m_totalCount = 0;
    m_detailSource.reset();
    m_detailEvents.clear();
    m_eventFilter = "all";
    m_eventTeamFilter = "all";
    m_eventTeamAvailable = false;
    m_subtitle = "Your saved match history";
    m_playlistFilter = "All";
    m_playlistOptions = {
        {"All", "All"},
        {"1v1", "1v1"},
        {"2v2", "2v2"},
        {"3v3", "3v3"},
        {"Extra", "Extra"},
        {"Ranked", "Ranked"},
        {"Casual", "Casual"},
    };
    m_resultFilter = "all";
    m_dateFilter = "all";
    m_showSeasonFilters = false;
    m_filtersOpen = false;
    m_seasons.clear();
    m_sortFilter = "newest";
    m_withPlayer.clear();
    m_teammateIds.clear();
    m_lineupPlaylistId = -1;
    m_lineupPlaylist.clear();
    m_againstPlayer.clear();
    m_arenaFilter.clear();
    m_nameSearch.clear();
    m_rows.clear();
    m_byDay = false;
    m_loading = false;
    m_hasMore = false;
    m_hasHighlights = false;
    m_hasEstimates = false;
    m_detailHasScore = false;
    m_detailPosition = 0;
    m_previousMatchId.clear();
    m_nextMatchId.clear();
    m_emptyMessage = "Play a match so OmniStats can identify your account.";
    m_detailOpen = false;
    m_detailLoading = false;
    m_detailTab = "overview";
    m_canSetResult = false;
    m_pendingAccount.clear();
    m_pendingStatus.clear();
    m_pendingChecks.reset();
    m_chosenResult.clear();
    SetReviewMode(ProInsightsView::Mode::Hidden, 0);
    m_detailOurTeam.clear();
    m_hasV1Note = false;
    m_detailTheirTeam.clear();
    m_detailStats.clear();
    m_detailStoryLines.clear();
    m_timelineHasData = false;
    m_timelineWindows.clear();
    m_timelineGoals.clear();
    m_teamCompareRows.clear();
    m_hasCarTelemetry = false;
    m_hasLegacyStats = false;
    m_boostMapHasData = false;
    m_boostMapPads.clear();
    m_hasMechanics = false;
    m_mechanicsColumns.clear();
    m_mechanicsRows.clear();
    m_fieldHasData = false;
    m_fieldDots.clear();
    m_fieldGoals.clear();
    m_pitchLegendSoft = "< 70 km/h (Soft)";
    m_pitchLegendMed = "70 - 100 km/h (Medium)";
    m_pitchLegendHard = ">= 100 km/h (Hard)";
}

void HistoryView::Dirty(const char* name) {
    if (m_bound) m_handle.DirtyVariable(name);
}

void HistoryView::SetAccount(const std::string& account) {
    if (m_account == account) return;
    m_account = account;
    m_hideMatchNames = true;
    Dirty("hide_match_names");
    if (!m_teammateIds.empty() || !m_withPlayer.empty() || !m_againstPlayer.empty() || !m_nameSearch.empty())
        ClearFilters();
    SetPage({}, 0);
    CloseDetail();
}

void HistoryView::SetPlaylistFilter(const std::string& playlist) {
    m_lineupPlaylistId = -1;
    m_lineupPlaylist.clear();
    Dirty("lineup_playlist");
    m_playlistFilter = playlist;
    Dirty("playlist_filter");
}

void HistoryView::SetResultFilter(const std::string& result) {
    m_resultFilter = result;
    Dirty("result_filter");
}

bool HistoryView::SetSeasonOptions(bool enabled, std::vector<SeasonRecord> seasons) {
    m_showSeasonFilters = enabled;
    m_seasons = std::move(seasons);
    Dirty("show_season_filters");
    if (!enabled && (m_dateFilter == "this_season" || m_dateFilter == "last_season")) {
        SetDateFilter("all");
        return true;
    }
    return false;
}

void HistoryView::SetDateFilter(const std::string& dateRange) {
    m_dateFilter = dateRange;
    Dirty("date_filter");
}

void HistoryView::SetSortFilter(const std::string& sort) {
    m_sortFilter = sort;
    Dirty("sort_filter");
}

void HistoryView::SetWithPlayer(const std::string& player) {
    if (player != m_withPlayer && !m_teammateIds.empty()) {
        m_teammateIds.clear();
        if (m_lineupPlaylistId >= 0) SetPlaylistFilter(m_playlistFilter);
    }
    m_withPlayer = player;
    Dirty("with_player");
}

void HistoryView::SetLineup(const std::string& names, const std::vector<std::string>& teammateIds, int playlistId) {
    SetWithPlayer(names.empty() && !teammateIds.empty() ? "Lineup" : names);
    m_teammateIds = teammateIds;
    const auto mode = PlaylistMetadata::StorageMode(playlistId);
    SetPlaylistFilter(PlaylistMetadata::IsCasual(playlistId) ? "Casual" : mode == "2v2" || mode == "3v3" ? mode
                                                                                                         : "Extra");
    m_lineupPlaylistId = playlistId;
    if (playlistId >= 0) m_lineupPlaylist = PlaylistMetadata::DisplayName(playlistId);
    Dirty("lineup_playlist");
}

void HistoryView::SetAgainstPlayer(const std::string& player) {
    m_againstPlayer = player;
    Dirty("against_player");
}

void HistoryView::SetArenaFilter(const std::string& arena) {
    m_arenaFilter = arena;
    Dirty("arena_filter");
}

void HistoryView::SetNameSearch(const std::string& search) {
    m_nameSearch = search;
    Dirty("name_search");
}

void HistoryView::ClearFilters() {
    m_playlistFilter = "All";
    m_resultFilter = "all";
    m_dateFilter = "all";
    m_sortFilter = "newest";
    m_withPlayer.clear();
    m_teammateIds.clear();
    m_lineupPlaylistId = -1;
    m_lineupPlaylist.clear();
    m_againstPlayer.clear();
    m_arenaFilter.clear();
    m_nameSearch.clear();

    for (const char* name : {"playlist_filter", "result_filter", "date_filter", "sort_filter",
                             "with_player", "lineup_playlist", "against_player", "arena_filter", "name_search"}) {
        Dirty(name);
    }
}

MatchQuery HistoryView::BuildQuery(int offset, int limit, int64_t nowUnix) const {
    MatchQuery q;
    q.account = m_account;
    q.offset = offset;
    q.limit = limit;

    if (m_playlistFilter == "1v1" || m_playlistFilter == "2v2" || m_playlistFilter == "3v3" ||
        m_playlistFilter == "Extra") {
        q.playlistLabel = m_playlistFilter;
    } else if (m_playlistFilter == "Ranked") {
        q.ranked = true;
    } else if (m_playlistFilter == "Casual") {
        q.ranked = false;
    }

    if (m_resultFilter == "win") {
        q.win = true;
    } else if (m_resultFilter == "loss") {
        q.win = false;
    } else if (m_resultFilter == "pending") {
        q.pending = true;
    }

    if (nowUnix <= 0) {
        nowUnix = static_cast<int64_t>(std::time(nullptr));
    }

    if (m_dateFilter == "7d") {
        q.fromUnix = nowUnix - 7 * 86400;
    } else if (m_dateFilter == "30d") {
        q.fromUnix = nowUnix - 30 * 86400;
    } else if (m_dateFilter == "90d") {
        q.fromUnix = nowUnix - 90 * 86400;
    } else if (m_showSeasonFilters && (m_dateFilter == "this_season" || m_dateFilter == "last_season")) {
        const SeasonCalendar calendar(m_seasons);
        const auto current = calendar.Current(nowUnix);
        q.fromUnix = 1;
        q.toUnix = 1;
        if (current) {
            const int season = current->season.season - (m_dateFilter == "last_season" ? 1 : 0);
            const auto& seasons = calendar.Seasons();
            for (size_t i = 0; i < seasons.size(); ++i) {
                if (seasons[i].season != season) continue;
                q.fromUnix = seasons[i].startsAt;
                q.toUnix = i > 0 ? seasons[i - 1].startsAt - 1 : seasons[i].endsAt;
                break;
            }
        }
    }

    if (m_sortFilter == "oldest") {
        q.sort = MatchQuery::Oldest;
    } else if (m_sortFilter == "biggest_win") {
        q.sort = MatchQuery::BiggestWin;
    } else if (m_sortFilter == "biggest_loss") {
        q.sort = MatchQuery::BiggestLoss;
    } else if (m_sortFilter == "margin") {
        q.sort = MatchQuery::ScoreMargin;
    } else {
        q.sort = MatchQuery::Newest;
    }

    if (m_teammateIds.empty())
        q.withPlayer = m_withPlayer;
    else
        q.teammateIds = m_teammateIds;
    q.lineupPlaylistId = m_lineupPlaylistId;
    q.againstPlayer = m_againstPlayer;
    q.arena = m_arenaFilter;
    q.nameSearch = m_nameSearch;
    return q;
}

void HistoryView::SetPageLoading(bool clear) {
    m_loading = true;
    if (!clear && !m_rows.empty()) {
        Dirty("loading");
        return;
    }
    if (clear) {
        m_rows.clear();
        m_totalCount = 0;
    }
    UpdatePageBindings();
}

void HistoryView::OpenDetail() {
    if (!m_detailOpen) m_detailTab = "overview";
    m_detailOpen = true;
    m_eventFilter = "all";
    m_eventTeamFilter = "all";
    SetDeleteConfirm(false);
    ChooseResult({});
    Dirty("event_filter");
    Dirty("event_team_filter");
    SetDetail({}, true);
}

bool HistoryView::UpdatePendingStatus(const LiveMatchSnapshot& live) {
    if (!m_canSetResult || (!m_pendingStatus.empty() && m_pendingChecks == live.pendingRankChecks)) return false;
    m_pendingChecks = live.pendingRankChecks;
    const auto check = live.PendingRankStatus(m_account, m_detailSource->matchGuid);
    const char* status = check == PendingRankCheck::Checking  ? "Checking for an updated rank"
                         : check == PendingRankCheck::Waiting ? "Waiting for the next rank update"
                                                              : "Can't confirm automatically";
    if (m_pendingStatus == status) return false;
    m_pendingStatus = status;
    Dirty("pending_status");
    return true;
}

void HistoryView::ChooseResult(const std::string& result) {
    m_chosenResult = CanSetResult() && (result == "win" || result == "loss") ? result : std::string{};
    Dirty("chosen_result");
}

void HistoryView::SetDeleteConfirm(bool confirm) {
    m_detailConfirmDelete = confirm;
    if (confirm) ChooseResult({});
    Dirty("detail_confirm_delete");
}

void HistoryView::SetDetail(std::shared_ptr<const MatchDetail> detail, bool loading) {
    m_detailLoading = loading;
    if (!detail || !detail->found || !detail->pending || !detail->canSetResult || detail->accountPrimaryId != m_account ||
        !m_detailSource || detail->matchId != m_detailSource->matchId || detail->matchGuid != m_detailSource->matchGuid) {
        if (!m_chosenResult.empty()) ChooseResult({});
        m_pendingStatus.clear();
        m_pendingChecks.reset();
    }
    m_detailSource = detail && detail->found ? std::move(detail) : nullptr;
    UpdateDetailNavigation();
    ResetReview();
    RebuildDetail();
}

void HistoryView::CloseDetail(Rml::ElementDocument* document) {
    motion.Close(document);
    m_detailOpen = false;
    m_detailLoading = false;
    m_detailSource.reset();
    m_pendingStatus.clear();
    m_pendingChecks.reset();
    ChooseResult({});
    UpdateDetailNavigation();
    ResetReview();
    m_detailEvents.clear();
    m_eventTeamAvailable = false;
    RebuildDetail();
    Dirty("detail_open");
}

void HistoryView::SetDetailTab(const std::string& tab) {
    if (tab == "overview" || tab == "scoreboard" || tab == "boost" ||
        tab == "mechanics" || tab == "field" || tab == "events" || (m_reviewVisible && tab == "review")) {
        m_detailTab = tab;
    } else {
        m_detailTab = "overview";
    }
    if (m_reviewPreview && m_detailTab == "review") {
        ChooseResult({});
        SetDeleteConfirm(false);
    }
    Dirty("detail_tab");
}

bool HistoryView::SetReviewMode(ProInsightsView::Mode mode, int64_t checkedAtUnix) {
    const bool visible = mode != ProInsightsView::Mode::Hidden;
    const bool preview = mode == ProInsightsView::Mode::Preview;
    if (m_reviewVisible == visible && m_reviewPreview == preview && m_reviewCheckedAt == checkedAtUnix) return false;
    m_reviewVisible = visible;
    m_reviewPreview = preview;
    m_reviewCheckedAt = checkedAtUnix;
    Dirty("review_visible");
    Dirty("review_preview");
    if (m_detailTab == "review") SetDetailTab(visible ? "review" : "overview");
    ResetReview();
    return true;
}

void HistoryView::ResetReview() {
    if (m_reviewPreview && m_detailSource) {
        SetReview(ProEngine::Samples::Review(), {});
        return;
    }
    m_reviewReady = false;
    m_reviewNoAnalytics = false;
    Dirty("review_no_analytics");
    m_reviewRows.clear();
    m_reviewReplay.clear();
    m_hasReviewReplay = false;
    m_reviewMessage = m_detailSource ? "Finding moments to review..." : "";
    Dirty("review_rows");
    Dirty("review_message");
    Dirty("review_replay");
}

void HistoryView::SetReview(ProEngine::MatchReview report, std::wstring replay) {
    using ProEngine::MomentKind;
    m_reviewReady = true;
    m_reviewRows.clear();
    m_reviewRows.reserve(report.moments.size());
    for (auto& moment : report.moments) {
        const bool negative = moment.kind == MomentKind::GoalAgainst || moment.kind == MomentKind::DemoTaken;
        m_reviewRows.push_back({std::move(moment.clock), std::move(moment.text), negative});
    }
    m_reviewNoAnalytics = false;
    if (report.locked) {
        m_reviewMessage = "Refresh your Pro status in Settings to see this review.";
    } else if (!m_reviewPreview && m_detailSource && (m_account.empty() || m_account != m_detailSource->accountPrimaryId)) {
        m_reviewMessage = "Match review needs the account that played this match.";
    } else {
        m_reviewMessage = std::move(report.emptyReason);
        m_reviewNoAnalytics = !m_reviewPreview && m_reviewRows.empty() && m_detailSource &&
                              (!m_detailSource->analytics || m_detailSource->analytics->Empty());
    }
    Dirty("review_no_analytics");
    m_reviewReplay = std::move(replay);
    m_hasReviewReplay = !m_reviewReplay.empty();
    Dirty("review_rows");
    Dirty("review_message");
    Dirty("review_replay");
}

void HistoryView::SetEventFilter(const std::string& filter) {
    m_eventFilter = filter;
    RebuildDetail();
    Dirty("event_filter");
}

void HistoryView::SetEventTeamFilter(const std::string& filter) {
    m_eventTeamFilter = filter;
    RebuildDetail();
    Dirty("event_team_filter");
}

void HistoryView::SetNotedPlayers(const std::unordered_set<std::string>& keys, bool loaded) {
    m_notedKeys = keys;
    m_notesLoaded = loaded;
    if (m_detailOpen && m_detailSource) {
        RebuildDetail();
    }
}

void HistoryView::SetPage(std::span<const MatchRow> rows, int totalCount) {
    m_loading = false;
    m_totalCount = totalCount;
    m_rows.clear();
    m_rows.reserve(rows.size());
    m_hasHighlights = false;
    m_hasEstimates = false;
    bool previousBeforeUpgrade = !rows.empty() && rows.front().beforeRatingUpgrade;
    for (const auto& src : rows) {
        HistoryMatchRow row;
        row.match_id = std::to_string(src.matchId);
        row.result = src.pending ? "Pending" : src.win ? "Win"
                                                       : "Loss";
        row.win = src.win && !src.pending;
        row.pending = src.pending;
        row.playlist = ShortPlaylistBadge(src);
        row.has_score = src.hasScore;
        row.score = src.hasScore ? std::to_string(src.ourScore) + "-" + std::to_string(src.theirScore) : "No score";
        if (src.pending) {
            row.mmr_delta = DisplayText::kNoValue;
        } else {
            row.mmr_delta = FormatRatingDelta(src);
            if (src.mmrDelta && src.mmrDeltaStatus == HistoryRatingStatus::Estimated) m_hasEstimates = true;
            if (src.mmrDelta) row.mmr_tone = DeltaTone(*src.mmrDelta);
            const bool legacy = src.mmrAfterStatus == HistoryRatingStatus::Legacy;
            if (legacy && src.mmrAfter) row.mmr_tooltip = kLegacyRatingTooltip;
            if (!legacy && (src.mmrBefore || src.mmrAfter)) {
                row.mmr_tooltip = FormatRatingSides(src);
            }
        }
        row.upgrade_divider = previousBeforeUpgrade != src.beforeRatingUpgrade;
        previousBeforeUpgrade = src.beforeRatingUpgrade;

        row.has_stats = src.myGoals || src.myAssists || src.mySaves || src.myShots;
        if (row.has_stats) {
            row.goals = FormatOptInt(src.myGoals);
            row.assists = FormatOptInt(src.myAssists);
            row.saves = FormatOptInt(src.mySaves);
            row.shots = FormatOptInt(src.myShots);
        }

        if (src.mvp) {
            row.badges.push_back({"MVP", "badge badge-mvp"});
        }
        if (src.overtime || (src.scoreline && src.scoreline->overtime)) {
            row.badges.push_back({"OT", "badge badge-ot"});
        }
        if (!src.pending && src.scoreline && src.scoreline->comeback) {
            row.badges.push_back({"Comeback", "badge badge-comeback"});
        }
        if (!src.pending && src.scoreline && src.scoreline->blownLead) {
            row.badges.push_back({"Blown lead", "badge badge-blown"});
        }
        if (row.win && src.scoreline && src.scoreline->lateWinner) {
            row.badges.push_back({"Late win", "badge badge-late"});
        }
        if (src.endedEarly) {
            row.badges.push_back({"Early end", "badge badge-early"});
        }

        row.arena = src.arena.empty() ? "Unknown Arena" : src.arena;
        if (!src.teammates.empty()) {
            std::string joined;
            for (size_t i = 0; i < src.teammates.size(); ++i) {
                if (i > 0) joined += ", ";
                joined += src.teammates[i];
            }
            row.teammates = std::move(joined);
        } else {
            row.teammates = src.gamemode == "1v1" ? "Solo" : DisplayText::kNoValue;
        }
        row.time = FormatDateTime(src.timestampUnix, &row.date);
        row.has_replay = src.hasBallchasing;
        if (!row.badges.empty() || row.has_replay) m_hasHighlights = true;
        m_rows.push_back(std::move(row));
    }

    m_byDay = m_sortFilter == "newest" || m_sortFilter == "oldest";
    if (m_byDay) {
        const int64_t now = std::time(nullptr);
        Rml::String today, yesterday;
        FormatDateTime(now, &today);
        FormatDateTime(now - 86400, &yesterday);
        for (size_t begin = 0; begin < rows.size();) {
            auto& first = m_rows[begin];
            int wins = 0, losses = 0, change = 0;
            bool rated = false, estimated = false;
            size_t end = begin;
            for (; end < rows.size() && m_rows[end].date == first.date; ++end) {
                const auto& match = rows[end];
                if (match.pending) continue;
                ++(match.win ? wins : losses);
                if (!match.mmrDelta) continue;
                rated = true;
                change += *match.mmrDelta;
                estimated |= match.mmrDeltaStatus == HistoryRatingStatus::Estimated;
            }
            first.day = first.date.empty() ? "Unknown date" : first.date == today   ? "Today"
                                                          : first.date == yesterday ? "Yesterday"
                                                                                    : first.date;
            // The next page can hold more of the last day, so its totals wait until every match is loaded.
            if (end < rows.size() || totalCount <= static_cast<int>(rows.size())) {
                if (wins + losses > 0) first.day_record = std::to_string(wins) + "W " + std::to_string(losses) + "L";
                if (rated) {
                    first.day_mmr = std::string(estimated ? "~" : "") + (change > 0 ? "+" : "") + std::to_string(change) + " MMR";
                    first.day_tone = DeltaTone(change);
                }
            }
            begin = end;
        }
    }
    UpdatePageBindings();
}

void HistoryView::UpdatePageBindings() {
    UpdateDetailNavigation();
    m_hasMore = static_cast<int>(m_rows.size()) < m_totalCount;
    m_subtitle = m_totalCount > 0 ? Rml::String(std::to_string(m_totalCount) + (m_totalCount == 1 ? " match" : " matches"))
                                  : Rml::String("Your saved match history");

    if (m_account.empty()) {
        m_emptyMessage = "Play a match so OmniStats can identify your account.";
    } else if (m_loading) {
        m_emptyMessage = "Loading match history...";
    } else if (m_resultFilter == "pending") {
        m_emptyMessage = "No pending matches here.";
    } else {
        m_emptyMessage = m_playlistFilter != "All" || m_resultFilter != "all" || m_dateFilter != "all" ||
                                 !m_withPlayer.empty() || !m_againstPlayer.empty() || !m_arenaFilter.empty() || !m_nameSearch.empty()
                             ? "No matches fit these filters."
                             : "No confirmed results yet. Check Pending for games without a result.";
    }

    for (const char* name : {"rows", "by_day", "loading", "has_more", "has_highlights", "has_estimates",
                             "total_count", "subtitle", "empty_message"}) {
        Dirty(name);
    }
}

void HistoryView::UpdateDetailNavigation() {
    // A detail opened from the dashboard may not be in the current filtered page.
    m_detailPosition = 0;
    m_previousMatchId.clear();
    m_nextMatchId.clear();
    if (m_detailSource) {
        const auto id = std::to_string(m_detailSource->matchId);
        const auto it = std::find_if(m_rows.begin(), m_rows.end(), [&](const auto& row) { return row.match_id == id; });
        if (it != m_rows.end()) {
            m_detailPosition = static_cast<int>(it - m_rows.begin()) + 1;
            if (it != m_rows.begin()) m_previousMatchId = (it - 1)->match_id;
            if (it + 1 != m_rows.end()) m_nextMatchId = (it + 1)->match_id;
        }
    }
    Dirty("detail_position");
    Dirty("previous_match_id");
    Dirty("next_match_id");
}

void HistoryView::RebuildDetail() {
    m_detailOurTeam.clear();
    m_detailTheirTeam.clear();
    m_detailEvents.clear();
    m_eventTeamAvailable = false;
    m_detailStats.clear();
    m_detailStoryLines.clear();
    m_timelineHasData = false;
    m_timelineWindows.clear();
    m_timelineGoals.clear();
    m_teamCompareRows.clear();
    m_hasCarTelemetry = false;
    m_hasLegacyStats = false;
    m_telemetryNote.clear();
    m_carHasSteals = false;
    m_carRows.clear();
    m_boostMapHasData = false;
    m_boostMapPads.clear();
    m_boostMapTaken.clear();
    m_boostMapEvidence.clear();
    m_boostMapTopPad.clear();
    m_hasMechanics = false;
    m_mechanicsColumns.clear();
    m_mechanicsRows.clear();
    m_fieldHasData = false;
    m_fieldDots.clear();
    m_fieldGoals.clear();

    m_canSetResult = false;
    m_pendingAccount.clear();
    if (!m_detailSource) {
        m_detailResult.clear();
        m_detailWin = false;
        m_detailPending = false;
        m_detailScore.clear();
        m_detailHasScore = false;
        m_detailPlaylist.clear();
        m_detailArena.clear();
        m_detailTime.clear();
        m_detailMmrChange.clear();
        m_detailLegacyMmr = false;
        m_detailMmrTone = 0;
        m_detailDuration.clear();
        m_detailV1Note.clear();
        m_hasV1Note = false;
        m_detailBallchasingUrl.clear();
    } else {
        const MatchDetail& d = *m_detailSource;
        m_detailResult = d.pending ? "PENDING" : d.win ? "WIN"
                                                       : "LOSS";
        m_detailWin = d.win && !d.pending;
        m_detailPending = d.pending;
        m_canSetResult = d.pending && d.canSetResult && d.matchId > 0 && !m_account.empty() && d.accountPrimaryId == m_account;
        if (m_canSetResult) {
            const auto self = std::ranges::find(d.ourTeam, m_account, &MatchDetailPlayer::primaryId);
            if (self != d.ourTeam.end() && !self->name.empty() && self->name != m_account)
                m_pendingAccount = TrackedAccounts::NormalizeLabel(self->name, TrackedAccounts::kMaxDisplayNameLength);
            if (m_pendingAccount.empty()) {
                const auto identity = TrackedAccounts::FromPrimaryId(m_account);
                m_pendingAccount = identity ? std::string(TrackedAccounts::PlatformLabel(identity->platform)) + " " +
                                                  TrackedAccounts::MaskedAccountId(identity->accountId)
                                            : "this account";
            }
        }
        m_detailHasScore = d.hasScore;
        m_detailScore = d.hasScore ? std::to_string(d.ourScore) + " - " + std::to_string(d.theirScore) : "No score";
        m_detailPlaylist = (d.ranked ? "Ranked " : "") + (d.playlist.empty() ? std::string("Match") : d.playlist);
        if (!d.ranked && d.playlist == "Casual") m_detailPlaylist = "Casual";
        m_detailArena = d.arena.empty() ? "Unknown Arena" : d.arena;
        m_detailTime = FormatDateTime(d.timestampUnix);

        m_detailMmrChange = d.pending ? std::string{} : FormatRatingSides(d);
        if (d.mmrDelta && !d.pending) m_detailMmrChange += " (" + FormatRatingDelta(d) + ")";
        m_detailMmrTone = d.mmrDelta && !d.pending ? DeltaTone(*d.mmrDelta) : 0;
        m_detailLegacyMmr = !m_detailMmrChange.empty() && d.mmrAfterStatus == HistoryRatingStatus::Legacy;

        m_detailDuration = FormatDurationAndOvertime(d.durationSeconds, d.overtimeSeconds);
        m_hasV1Note = !d.hasPlayerStats;
        m_detailV1Note = d.hasPlayerStats ? "" : "Per-player scoreboard stats were not recorded for this match.";
        m_detailBallchasingUrl = d.ballchasingUrl;

        // 1. Match Story
        if (!d.pending) {
            for (const auto& line : MatchStory::BuildMatchStory(d))
                m_detailStoryLines.push_back(line);
        }

        const bool imperial = Config::ReadFlag(&ConfigData::imperial_units);
        const auto* me = LocalPlayer(d);
        const int ourTeam = LocalTeam(d, me);
        const int theirTeam = (ourTeam == 0) ? 1 : 0;

        // 2. Scoreboard players
        const auto addTeam = [&](const std::vector<MatchDetailPlayer>& players, std::vector<HistoryDetailPlayerRow>& rows) {
            rows.reserve(players.size());
            for (const auto& p : players) {
                auto row = FormatDetailPlayer(d, p, &m_notedKeys, m_notesLoaded, imperial);
                if (!p.name.empty() && p.name != p.primaryId) row.can_open = CanOpenPlayerProfile(p.primaryId, p.name);
                rows.push_back(std::move(row));
            }
        };
        addTeam(d.ourTeam, m_detailOurTeam);
        addTeam(d.theirTeam, m_detailTheirTeam);
        const auto participantName = [&](const std::string& id, const std::string& name) -> std::string {
            if (!id.empty()) {
                for (const auto* team : {&m_detailOurTeam, &m_detailTheirTeam})
                    for (const auto& row : *team)
                        if (row.primary_id == id) return row.name;
                if (id == d.accountPrimaryId) return "You";
            }
            if (!name.empty() && name != id) return name;
            if (d.analytics && !id.empty()) {
                const auto& players = d.analytics->players;
                for (size_t i = 0; i < players.size(); ++i)
                    if (players[i].primaryId == id) return "Player " + std::to_string(i + 1);
            }
            return "Unknown player";
        };

        // 3. Own stats and team comparison
        const auto self = std::ranges::find_if(d.ourTeam, [](const auto& p) { return p.isMe && p.hasStats; });
        if (self != d.ourTeam.end()) {
            const auto addStat = [&](const char* label, const std::optional<int>& value) {
                if (value) m_detailStats.push_back({label, std::to_string(*value)});
            };
            addStat("Score", self->score);
            addStat("Goals", self->goals);
            addStat("Assists", self->assists);
            addStat("Saves", self->saves);
            addStat("Shots", self->shots);
            addStat("Touches", self->touches);
            addStat("Demos", self->demos);
        }

        const auto addCompare = [&](const char* label, std::optional<float> ours, std::optional<float> theirs, const auto& format, bool lowerIsBetter = false) {
            if (!ours && !theirs) return;
            auto& row = m_teamCompareRows.emplace_back();
            row.label = label;
            row.our_val = ours ? format(*ours) : DisplayText::kNoValue;
            row.their_val = theirs ? format(*theirs) : DisplayText::kNoValue;
            if (!ours || !theirs) return;
            row.tone = (*ours > *theirs) - (*ours < *theirs);
            if (lowerIsBetter) {
                row.tone = -row.tone;
                return;
            }
            const float total = *ours + *theirs;
            row.has_bars = total > 0.0f;
            row.our_width = PctStr(*ours, total);
            row.their_width = PctStr(*theirs, total);
        };

        const auto addCount = [&](const char* label, std::optional<int> ours, std::optional<int> theirs, const char* suffix = "") {
            const auto number = [](std::optional<int> value) { return value ? std::optional{static_cast<float>(*value)} : std::nullopt; };
            addCompare(label, number(ours), number(theirs), [&](float value) { return std::to_string(static_cast<int>(value)) + suffix; });
        };

        const auto ourShots = TeamCount(d.ourTeam, &MatchDetailPlayer::shots);
        const auto theirShots = TeamCount(d.theirTeam, &MatchDetailPlayer::shots);
        if (d.hasScore) addCount("Goals", d.ourScore, d.theirScore);
        addCount("Shots", ourShots, theirShots);
        addCount("Shooting %", ShootingPercent(d.ourTeam, ourShots), ShootingPercent(d.theirTeam, theirShots), "%");
        addCount("Assists", TeamCount(d.ourTeam, &MatchDetailPlayer::assists), TeamCount(d.theirTeam, &MatchDetailPlayer::assists));
        addCount("Saves", TeamCount(d.ourTeam, &MatchDetailPlayer::saves), TeamCount(d.theirTeam, &MatchDetailPlayer::saves));

        if (d.analytics.has_value() && !d.analytics->Empty()) {
            const auto& a = *d.analytics;
            if (a.possessionSeconds[0] + a.possessionSeconds[1] > 0.0f) {
                const auto possession = [&](int team) {
                    return std::clamp(static_cast<int>(std::lround(a.PossessionShare(team) * 100.0f)), 0, 100);
                };
                addCount("Possession %", possession(ourTeam), possession(theirTeam), "%");
            }

            bool hasOurPlayers = false, hasTheirPlayers = false;
            int ourHits = 0, theirHits = 0;
            int ourAerials = 0, theirAerials = 0;
            int ourDemos = 0, theirDemos = 0;
            float ourSpeedSum = 0.0f, theirSpeedSum = 0.0f;
            int ourFirstTouches = 0, theirFirstTouches = 0;

            for (const auto& p : a.players) {
                if (p.team == ourTeam) {
                    hasOurPlayers = true;
                    ourHits += p.hits;
                    ourAerials += p.aerialHits;
                    ourDemos += p.demosInflicted;
                    ourSpeedSum += p.hitSpeedSum;
                    ourFirstTouches += p.firstTouches;
                } else if (p.team == theirTeam) {
                    hasTheirPlayers = true;
                    theirHits += p.hits;
                    theirAerials += p.aerialHits;
                    theirDemos += p.demosInflicted;
                    theirSpeedSum += p.hitSpeedSum;
                    theirFirstTouches += p.firstTouches;
                }
            }

            const auto ourTouches = TeamCount(d.ourTeam, &MatchDetailPlayer::touches);
            const auto theirTouches = TeamCount(d.theirTeam, &MatchDetailPlayer::touches);
            if (ourTouches || theirTouches) addCount("Touches", ourTouches, theirTouches);
            const auto playerCount = [&](const char* label, int ours, int theirs) {
                addCount(label, hasOurPlayers ? std::optional{ours} : std::nullopt,
                         hasTheirPlayers ? std::optional{theirs} : std::nullopt);
            };
            playerCount("Aerial hits", ourAerials, theirAerials);
            playerCount("Demos inflicted", ourDemos, theirDemos);

            const auto average = [](float sum, int count) { return count > 0 ? std::optional{sum / static_cast<float>(count)} : std::nullopt; };
            addCompare("Avg hit speed", average(ourSpeedSum, ourHits), average(theirSpeedSum, theirHits),
                       [&](float value) { return DisplayText::Speed(value, imperial); });

            playerCount("Kickoff first touches", ourFirstTouches, theirFirstTouches);

            float ourFirstHitSum = 0.0f, theirFirstHitSum = 0.0f;
            int ourFirstHitCount = 0, theirFirstHitCount = 0;
            for (const auto& k : a.kickoffs) {
                if (!k.firstTouchSeconds) continue;
                if (k.HasFirstTouchForTeam(ourTeam)) {
                    ourFirstHitSum += *k.firstTouchSeconds;
                    ++ourFirstHitCount;
                }
                if (k.HasFirstTouchForTeam(theirTeam)) {
                    theirFirstHitSum += *k.firstTouchSeconds;
                    ++theirFirstHitCount;
                }
            }
            addCompare("Avg kickoff first hit", average(ourFirstHitSum, ourFirstHitCount), average(theirFirstHitSum, theirFirstHitCount), [](float value) { return FormatNumber(value, 2) + " s"; }, true);

            int ourKoGoals = 0, theirKoGoals = 0;
            for (const auto& k : a.kickoffs) {
                if (k.goalTeam == ourTeam) ourKoGoals++;
                if (k.goalTeam == theirTeam) theirKoGoals++;
            }
            if (!a.kickoffs.empty()) addCount("Kickoff goals", ourKoGoals, theirKoGoals);
        }

        // 4. Timeline
        if (d.analytics.has_value() && !d.analytics->Empty()) {
            const auto& a = *d.analytics;
            const float totalDuration = a.playSeconds > 0.0f ? a.playSeconds : (d.durationSeconds.value_or(300.0f));

            for (const auto& w : a.possessionTimeline) {
                const float totalSec = w.seconds[0] + w.seconds[1];
                const float ourSec = (ourTeam == 0) ? w.seconds[0] : w.seconds[1];
                const int ourPct = totalSec > 0.0f ? std::clamp(static_cast<int>(std::lround(ourSec / totalSec * 100.0f)), 0, 100) : 0;
                const int theirPct = totalSec > 0.0f ? 100 - ourPct : 0;
                m_timelineWindows.push_back({std::to_string(ourPct) + "%", std::to_string(theirPct) + "%"});
            }

            for (const auto& g : a.goals) {
                if (totalDuration <= 0.0f) continue;
                const float pct = std::clamp(g.playSeconds / totalDuration * 100.0f, 2.0f, 98.0f);
                char pctBuf[32]{};
                std::snprintf(pctBuf, sizeof(pctBuf), "%.1f%%", pct);

                const int ourG = (ourTeam == 0) ? g.scoreAfter[0] : g.scoreAfter[1];
                const int theirG = (ourTeam == 0) ? g.scoreAfter[1] : g.scoreAfter[0];
                const std::string scoreLabel = std::to_string(ourG) + "-" + std::to_string(theirG);
                const bool isOurs = (g.team == ourTeam);
                m_timelineGoals.push_back({pctBuf, scoreLabel, g.scorerName, isOurs});
            }
            m_timelineHasData = (!m_timelineWindows.empty() || !m_timelineGoals.empty());
        }

        // 5. Boost & movement
        const auto project = [ourTeam](float px, float py) {
            const float direction = ourTeam == 1 ? -1.0f : 1.0f;
            return std::pair{std::clamp((px * direction + 4096.0f) / 8192.0f, 0.02f, 0.98f),
                             std::clamp((5120.0f - py * direction) / 10240.0f, 0.02f, 0.98f)};
        };
        const auto percent = [](float value) {
            char buf[24]{};
            std::snprintf(buf, sizeof(buf), "%.2f%%", value * 100.0f);
            return std::string(buf);
        };
        const auto tooltipClass = [](float x, float y) {
            std::string cls = "tooltip-bubble pitch-tooltip";
            if (x > 0.5f) cls += " align-right";
            if (y < 0.45f) cls += " below";
            return cls;
        };

        int mapped = 0, mappedOnTheirHalf = 0;
        if (me && !d.analytics->boostPads.empty() && me->padsTaken.size() == d.analytics->boostPads.size()) {
            const auto& pads = d.analytics->boostPads;
            const auto top = std::max_element(me->padsTaken.begin(), me->padsTaken.end());
            const int mostTaken = std::max(1, *top);
            const auto describe = [&](size_t i) {
                const auto [x, y] = project(pads[i].x, pads[i].y);
                return std::string(pads[i].big ? "Big pad, " : "Small pad, ") + (y < 0.5f ? "their half, " : "your half, ") +
                       (x < 0.42f ? "left" : x > 0.58f ? "right"
                                                       : "center");
            };
            for (size_t i = 0; i < pads.size(); ++i) {
                const int t = me->padsTaken[i];
                const auto [x, y] = project(pads[i].x, pads[i].y);
                mapped += t;
                if (y < 0.5f) mappedOnTheirHalf += t;

                HistoryBoostPad pad;
                pad.x_pct = percent(x);
                pad.y_pct = percent(y);
                const int level = t == 0 ? 0 : t * 3 <= mostTaken   ? 1
                                           : t * 3 <= mostTaken * 2 ? 2
                                                                    : 3;
                pad.pad_class = std::string("boost-pad ") + (pads[i].big ? "big" : "small") + " use-" + std::to_string(level);
                pad.tooltip_class = tooltipClass(x, y);
                pad.title = describe(i);
                pad.taken = t == 0 ? "No pickups mapped" : t == 1 ? "1 pickup mapped"
                                                                  : std::to_string(t) + " pickups mapped";
                m_boostMapPads.push_back(std::move(pad));
            }
            m_boostMapHasData = true;
            if (*top > 0)
                m_boostMapTopPad = "Most used: " + describe(static_cast<size_t>(top - me->padsTaken.begin())) + " (" +
                                   std::to_string(*top) + ")";
        }

        if (me && HasReplayPickups(*me)) {
            auto total = me->replayPickups;
            if (!total && me->car && me->car->padsFromPickupEvents)
                total = me->car->bigPads + me->car->smallPads;
            if (total) m_boostMapTaken = std::to_string(*total) + (*total == 1 ? " pickup, " : " pickups, ");
            m_boostMapTaken += std::to_string(mapped) + " shown on the map";
            if (me->inferredPickups)
                m_boostMapEvidence = std::to_string(*me->inferredPickups) + " inferred from boost changes.";
            else
                m_boostMapEvidence = "This replay doesn't distinguish inferred pickups.";
            if (total && *total > mapped)
                m_boostMapEvidence += " " + std::to_string(*total - mapped) + " unmapped.";
            if (mapped > 0)
                m_boostMapEvidence += " " + std::to_string(mappedOnTheirHalf) + " mapped on their half.";
        }

        if (me && me->car.has_value()) {
            m_hasCarTelemetry = true;
            m_telemetryNote = "Rocket League sends boost and movement data for you and your teammates, not for opponents.";
            const auto& c = *me->car;
            m_carBpm = std::to_string(static_cast<int>(std::lround(c.BoostPerMinute())));
            m_carAvgBoost = std::to_string(static_cast<int>(std::lround(c.AverageBoost())));
            m_carZeroBoost = FormatSecAndPct(c.zeroBoostSeconds, c.sampledSeconds);
            m_carFullBoost = FormatSecAndPct(c.fullBoostSeconds, c.sampledSeconds);
            m_carBoostCollected = std::to_string(c.boostCollected);
            m_carBoostUsed = std::to_string(c.boostUsed);
            const bool hasPads = HasPadCounts(c);
            m_carBigPads = hasPads ? std::to_string(c.bigPads) : DisplayText::kNoValue;
            m_carSmallPads = hasPads ? std::to_string(c.smallPads) : DisplayText::kNoValue;
            m_carPadSource = PadSource(*me);
            m_carHasSteals = hasPads && c.padsFromPickupEvents;
            m_carStolenPads = std::to_string(c.stolenBigPads) + " big / " + std::to_string(c.stolenSmallPads) + " small";
            m_carAvgSpeed = DisplayText::Speed(c.AverageSpeed(), imperial);
            m_carMaxSpeed = DisplayText::Speed(c.maxSpeed, imperial);
            m_carPowerslides = std::to_string(c.powerslideCount) + " (" + FormatSec(c.powerslideSeconds) + ")";
            m_carDemoTime = FormatSec(c.demolishedSeconds);

            const float totalBands = c.boostBandSeconds[0] + c.boostBandSeconds[1] +
                                     c.boostBandSeconds[2] + c.boostBandSeconds[3];
            m_boostBand0 = PctStr(c.boostBandSeconds[0], totalBands);
            m_boostBand1 = PctStr(c.boostBandSeconds[1], totalBands);
            m_boostBand2 = PctStr(c.boostBandSeconds[2], totalBands);
            m_boostBand3 = PctStr(c.boostBandSeconds[3], totalBands);

            const float totalSpeed = c.slowSeconds + c.boostSpeedSeconds + c.supersonicSeconds;
            m_speedSlowPct = PctStr(c.slowSeconds, totalSpeed);
            m_speedBoostPct = PctStr(c.boostSpeedSeconds, totalSpeed);
            m_speedSupersonicPct = PctStr(c.supersonicSeconds, totalSpeed);
            m_speedSlowLabel = FormatSecAndPct(c.slowSeconds, c.sampledSeconds);
            m_speedBoostLabel = FormatSecAndPct(c.boostSpeedSeconds, c.sampledSeconds);
            m_speedSupersonicLabel = FormatSecAndPct(c.supersonicSeconds, c.sampledSeconds);

            const float totalSurface = c.groundSeconds + c.airSeconds + c.wallSeconds;
            m_surfaceGroundPct = PctStr(c.groundSeconds, totalSurface);
            m_surfaceAirPct = PctStr(c.airSeconds, totalSurface);
            m_surfaceWallPct = PctStr(c.wallSeconds, totalSurface);
            m_surfaceGroundLabel = FormatSecAndPct(c.groundSeconds, c.sampledSeconds);
            m_surfaceAirLabel = FormatSecAndPct(c.airSeconds, c.sampledSeconds);
            m_surfaceWallLabel = FormatSecAndPct(c.wallSeconds, c.sampledSeconds);

            for (const auto& p : d.analytics->players) {
                if (!p.car || p.car->sampledSeconds <= 0.0f || p.team != me->team) continue;
                const auto& t = *p.car;
                const auto pct = [&](float seconds) {
                    return std::to_string(std::clamp(static_cast<int>(std::lround(t.Share(seconds) * 100.0f)), 0, 100)) + "%";
                };
                HistoryCarRow row;
                row.name = participantName(p.primaryId, p.name);
                row.is_me = &p == me;
                row.bpm = std::to_string(static_cast<int>(std::lround(t.BoostPerMinute())));
                row.avg_boost = std::to_string(static_cast<int>(std::lround(t.AverageBoost())));
                row.zero_boost = pct(t.zeroBoostSeconds);
                row.full_boost = pct(t.fullBoostSeconds);
                if (HasPadCounts(t)) {
                    const bool estimated = !t.padsFromPickupEvents || (HasReplayPickups(p) && p.inferredPickups != 0);
                    row.pads = (estimated ? "~" : "") + std::to_string(t.bigPads) + " / " + std::to_string(t.smallPads);
                } else {
                    row.pads = DisplayText::kNoValue;
                }
                row.avg_speed = DisplayText::Speed(t.AverageSpeed(), imperial);
                row.supersonic = pct(t.supersonicSeconds);
                row.air = pct(t.airSeconds);
                row.powerslides = std::to_string(t.powerslideCount);
                if (row.is_me) {
                    m_carRows.insert(m_carRows.begin(), std::move(row));
                } else {
                    m_carRows.push_back(std::move(row));
                }
            }
            if (m_carRows.size() < 2) m_carRows.clear();
        } else if (d.localStats.has_value()) {
            m_hasLegacyStats = true;
            m_telemetryNote = "Detailed tracking applies to matches played from this version on.";
            m_legacyBoostCollected = std::to_string(d.localStats->boostCollected);
            m_legacyDemoed = std::to_string(d.localStats->demoed);
            m_legacyCrossbars = std::to_string(d.localStats->crossbars);
            m_legacyHardestCrossbar = d.localStats->hardestCrossbar
                                          ? DisplayText::Speed(*d.localStats->hardestCrossbar, imperial)
                                          : DisplayText::kNoValue;
            m_legacyMaxBallSpeed = d.localStats->maxBallSpeed
                                       ? DisplayText::Speed(*d.localStats->maxBallSpeed, imperial)
                                       : DisplayText::kNoValue;
            m_legacyOwnGoals = std::to_string(d.localStats->ownGoals);
        }

        // 6. Mechanics matrix
        if (d.analytics.has_value() && !d.analytics->Empty()) {
            const auto& a = *d.analytics;
            std::unordered_set<std::string> activeEvents;
            for (const auto& p : a.players) {
                for (const auto& [name, count] : p.statEvents) {
                    if (count > 0) activeEvents.insert(name);
                }
            }

            const std::vector<std::string> priorityOrder = {
                "Shot", "Save", "EpicSave", "Assist", "Goal", "Clear", "Center",
                "Demolish", "AerialHit", "AerialGoal", "BicycleHit", "TurtleGoal",
                "HatTrick", "Playmaker", "Savior"};

            std::vector<std::string> orderedEvents;
            for (const auto& ev : priorityOrder) {
                if (activeEvents.count(ev)) {
                    orderedEvents.push_back(ev);
                    activeEvents.erase(ev);
                }
            }
            std::vector<std::string> remaining(activeEvents.begin(), activeEvents.end());
            std::sort(remaining.begin(), remaining.end());
            orderedEvents.insert(orderedEvents.end(), remaining.begin(), remaining.end());

            for (const auto& ev : orderedEvents) {
                m_mechanicsColumns.push_back(PrettifyEventName(ev));
            }

            auto buildTeamRows = [&](int teamNum, const std::string& teamTitle) {
                std::vector<int> teamTotals(orderedEvents.size(), 0);
                for (const auto& p : a.players) {
                    if (p.team != teamNum) continue;
                    HistoryMechanicsRow row;
                    row.player_name = participantName(p.primaryId, p.name);
                    row.is_me = (me && p.primaryId == me->primaryId);
                    row.is_total = false;
                    for (size_t i = 0; i < orderedEvents.size(); ++i) {
                        const int count = p.StatEvent(orderedEvents[i]);
                        teamTotals[i] += count;
                        row.values.push_back(count > 0 ? std::to_string(count) : DisplayText::kNoValue);
                    }
                    m_mechanicsRows.push_back(std::move(row));
                }
                HistoryMechanicsRow totalRow;
                totalRow.player_name = teamTitle + " Total";
                totalRow.is_total = true;
                for (int t : teamTotals) {
                    totalRow.values.push_back(std::to_string(t));
                }
                m_mechanicsRows.push_back(std::move(totalRow));
            };

            buildTeamRows(ourTeam, "Our Team");
            buildTeamRows(theirTeam, "Opponents");
            m_hasMechanics = !m_mechanicsColumns.empty();
        }

        // 7. Field top-down pitch
        if (d.analytics.has_value() && !d.analytics->Empty()) {
            const auto& a = *d.analytics;
            const std::string myPid = me ? me->primaryId : d.accountPrimaryId;
            constexpr size_t touchLimit = 150;
            size_t touchCount = 0;
            for (const auto& h : a.hits) {
                if (myPid.empty() || h.playerId != myPid) continue;
                ++touchCount;
                if (m_fieldDots.size() >= touchLimit) continue;
                const auto [x, y] = project(h.location.x, h.location.y);
                HistoryFieldDot dot;
                dot.x_pct = percent(x);
                dot.y_pct = percent(y);
                dot.dot_class = h.speed >= 100.0f  ? "pitch-dot pitch-dot-hard"
                                : h.speed >= 70.0f ? "pitch-dot pitch-dot-medium"
                                                   : "pitch-dot pitch-dot-soft";
                dot.tooltip_class = tooltipClass(x, y);
                dot.player = me && !me->name.empty() ? me->name : "You";
                dot.timing = FormatMinutesSeconds(h.playSeconds) + " elapsed";
                dot.speed = DisplayText::Speed(h.speed, imperial) + " after touch";
                const float relativeY = ourTeam == 1 ? -h.location.y : h.location.y;
                const char* third = relativeY < -1707.0f  ? "Defensive third"
                                    : relativeY > 1707.0f ? "Attacking third"
                                                          : "Middle third";
                dot.position = std::string(third) + " / " +
                               std::to_string(static_cast<int>(std::lround(h.location.z))) + " uu high";
                m_fieldDots.push_back(std::move(dot));
            }

            float previousGoalTime = -1.0f;
            for (const auto& g : a.goals) {
                const float roundStart = previousGoalTime;
                previousGoalTime = g.playSeconds;
                if (!g.location) continue;
                const auto [x, y] = project(g.location->x, g.location->y);
                HistoryFieldGoal goal;
                goal.x_pct = percent(x);
                goal.y_pct = percent(y);
                goal.marker_class = g.team == ourTeam ? "pitch-goal-event our" : "pitch-goal-event their";
                goal.scorer = participantName(g.scorerId, g.scorerName);
                goal.timing = g.clockSeconds ? (g.overtime ? "+" : "") + FormatMinutesSeconds(*g.clockSeconds) +
                                                   (g.overtime ? " OT" : " remaining")
                                             : FormatMinutesSeconds(g.playSeconds) + " elapsed";
                goal.speed = g.goalSpeed        ? DisplayText::Speed(*g.goalSpeed, imperial) + " goal speed"
                             : g.lastTouchSpeed ? DisplayText::Speed(*g.lastTouchSpeed, imperial) + " last touch"
                                                : "Speed not recorded";
                goal.score = std::to_string(g.scoreAfter[ourTeam]) + " - " +
                             std::to_string(g.scoreAfter[theirTeam]) + " / " +
                             (g.team == ourTeam ? "Our team" : "Opponents");
                if (!g.assisterName.empty() || !g.assisterId.empty())
                    goal.assist = "Assist: " + participantName(g.assisterId, g.assisterName);

                const HitRecord* scoringTouch = nullptr;
                for (const auto& h : a.hits) {
                    if (g.scorerId.empty() || h.playerId != g.scorerId ||
                        h.playSeconds <= roundStart || h.playSeconds > g.playSeconds) continue;
                    if (!scoringTouch || h.playSeconds >= scoringTouch->playSeconds) scoringTouch = &h;
                }
                if (scoringTouch) {
                    const auto [tx, ty] = project(scoringTouch->location.x, scoringTouch->location.y);
                    goal.touch_x_pct = percent(tx);
                    goal.touch_y_pct = percent(ty);
                    char points[96]{};
                    std::snprintf(points, sizeof(points), "%.4f,%.4f;%.4f,%.4f", tx, ty, x, y);
                    goal.path_points = points;
                }
                m_fieldGoals.push_back(std::move(goal));
            }

            m_fieldHasData = (!m_fieldDots.empty() || !m_fieldGoals.empty());
            m_fieldTouchesCount = std::to_string(m_fieldDots.size()) +
                                  (touchCount > touchLimit ? " of " + std::to_string(touchCount) : "") +
                                  " touches shown";
            m_fieldGoalsCount = std::to_string(m_fieldGoals.size()) + " of " +
                                std::to_string(a.goals.size()) + " goals mapped";
            if (imperial) {
                m_pitchLegendSoft = "< 43 mph (Soft)";
                m_pitchLegendMed = "43 - 62 mph (Medium)";
                m_pitchLegendHard = ">= 62 mph (Hard)";
            } else {
                m_pitchLegendSoft = "< 70 km/h (Soft)";
                m_pitchLegendMed = "70 - 100 km/h (Medium)";
                m_pitchLegendHard = ">= 100 km/h (Hard)";
            }
        }

        // 8. Event log
        auto labelForType = [](const std::string& type) -> std::string {
            if (type == "goal") return "Goal";
            if (type == "save") return "Save";
            if (type == "epic_save") return "Epic Save";
            if (type == "assist") return "Assist";
            if (type == "shot") return "Shot";
            if (type == "demolition") return "Demolition";
            if (type == "own_goal") return "Own Goal";
            if (type == "crossbar") return "Crossbar";
            return "Event";
        };

        const std::optional<int> teamFilterValue = d.ourTeam.empty() ? std::nullopt : std::optional<int>(ourTeam);
        for (const auto& e : d.events) {
            if (teamFilterValue && e.team && (*e.team == 0 || *e.team == 1)) {
                m_eventTeamAvailable = true;
            }
            std::string category = "other";
            if (e.type == "goal" || e.type == "own_goal") {
                category = "goals";
            } else if (e.type == "save" || e.type == "epic_save") {
                category = "saves";
            } else if (e.type == "shot") {
                category = "shots";
            } else if (e.type == "demolition") {
                category = "demolitions";
            }

            if (m_eventFilter != "all" && m_eventFilter != category) continue;
            if (m_eventTeamFilter != "all") {
                if (!teamFilterValue || !e.team || (*e.team != 0 && *e.team != 1)) continue;
                const bool ours = *teamFilterValue == *e.team;
                if ((m_eventTeamFilter == "ours") != ours) continue;
            }

            HistoryEventRow row;
            row.category = category;
            row.type = labelForType(e.type);
            std::string playerName = participantName(e.actorId, e.actorName);
            if (e.type == "goal" && (!e.secondaryName.empty() || !e.secondaryId.empty())) {
                playerName += " (assist " + participantName(e.secondaryId, e.secondaryName) + ")";
            }
            row.player = std::move(playerName);
            row.clock = e.matchClockSeconds ? FormatMinutesSeconds(static_cast<float>(*e.matchClockSeconds)) : "--:--";

            if (e.type == "demolition" && (!e.secondaryName.empty() || !e.secondaryId.empty())) {
                row.detail = "→ " + participantName(e.secondaryId, e.secondaryName);
            } else if (e.type == "crossbar" && e.value.has_value()) {
                row.detail = std::to_string(static_cast<int>(std::lround(*e.value))) + " force";
            }

            if (e.ballSpeed.has_value()) {
                const std::string speed = DisplayText::Speed(static_cast<float>(*e.ballSpeed), imperial);
                if (row.detail.empty()) {
                    row.detail = speed;
                } else {
                    row.detail += " · " + speed;
                }
            }
            m_detailEvents.push_back(std::move(row));
        }
        m_eventEmpty = d.events.empty() ? "No detailed events were recorded for this match." : "No events match this filter.";
    }

    for (const char* name : {
             "boost_map_has_data", "boost_map_pads", "boost_map_taken", "boost_map_evidence", "boost_map_top_pad",
             "can_set_result", "pending_account",
             "detail_open", "detail_loading", "detail_tab", "detail_result", "detail_win", "detail_pending", "detail_score", "detail_has_score",
             "detail_playlist", "detail_arena", "detail_time", "detail_mmr_change", "detail_mmr_tone", "detail_legacy_mmr",
             "detail_duration", "detail_v1_note", "detail_our_team", "detail_their_team",
             "has_v1_note",
             "detail_ballchasing_url", "detail_story_lines", "timeline_has_data", "timeline_windows",
             "timeline_goals", "detail_stats", "team_compare_rows", "has_car_telemetry", "has_legacy_stats",
             "telemetry_note", "car_has_steals", "car_rows", "car_bpm", "car_avg_boost", "car_zero_boost", "car_full_boost",
             "car_boost_collected", "car_boost_used", "car_big_pads", "car_small_pads", "car_pad_source",
             "car_stolen_pads", "car_avg_speed", "car_max_speed", "car_powerslides", "car_demo_time",
             "boost_band_0", "boost_band_1", "boost_band_2", "boost_band_3", "speed_slow_pct",
             "speed_boost_pct", "speed_supersonic_pct", "speed_slow_label", "speed_boost_label",
             "speed_supersonic_label", "surface_ground_pct", "surface_air_pct", "surface_wall_pct",
             "surface_ground_label", "surface_air_label", "surface_wall_label", "legacy_boost_collected",
             "legacy_demoed", "legacy_crossbars", "legacy_hardest_crossbar", "legacy_max_ball_speed",
             "legacy_ownGoals", "has_mechanics", "mechanics_columns", "mechanics_rows",
             "field_has_data", "field_dots", "field_goals", "field_touches_count", "field_goals_count", "detail_events",
             "event_empty", "event_team_available", "pitch_legend_soft", "pitch_legend_med",
             "pitch_legend_hard"}) {
        Dirty(name);
    }
}

std::string HistoryView::BuildScoreboardSummary(const MatchDetail& detail, bool hideNames) {
    if (!detail.found) return {};
    std::ostringstream out;
    out << (detail.pending ? "PENDING " : detail.win ? "WIN "
                                                     : "LOSS ");
    if (detail.hasScore)
        out << detail.ourScore << "-" << detail.theirScore;
    else
        out << "No score";
    out << " | " << (detail.playlist.empty() ? "Match" : detail.playlist)
        << " | " << (detail.arena.empty() ? "Unknown Arena" : detail.arena)
        << " | " << FormatDateTime(detail.timestampUnix) << "\n";

    if (const auto sides = FormatRatingSides(detail); !sides.empty()) {
        out << "MMR: " << sides;
        if (detail.mmrDelta) out << " (" << FormatRatingDelta(detail) << ")";
        out << "\n";
    }

    const std::string dur = FormatDurationAndOvertime(detail.durationSeconds, detail.overtimeSeconds);
    if (!dur.empty()) {
        out << "Duration: " << dur << "\n";
    }

    const auto story = MatchStory::BuildMatchStory(detail, hideNames);
    if (!story.empty()) {
        out << "\nStory:\n";
        for (const auto& line : story) {
            out << "- " << line << "\n";
        }
    }

    if (detail.analytics.has_value() && !detail.analytics->Empty()) {
        const bool imperial = Config::ReadFlag(&ConfigData::imperial_units);
        const auto& a = *detail.analytics;
        const auto* me = LocalPlayer(detail);
        const int ourTeam = LocalTeam(detail, me);
        if (a.possessionSeconds[0] + a.possessionSeconds[1] > 0.0f) {
            out << "\nPossession: " << std::clamp(static_cast<int>(std::lround(a.PossessionShare(ourTeam) * 100.0f)), 0, 100) << "% - "
                << std::clamp(static_cast<int>(std::lround(a.PossessionShare(1 - ourTeam) * 100.0f)), 0, 100) << "%\n";
        }
        out << "Ball Speed: Avg " << DisplayText::Speed(a.AverageBallSpeed(), imperial) << " | Max "
            << DisplayText::Speed(a.maxBallSpeed, imperial) << "\n";

        if (me && me->car && me->car->sampledSeconds > 0.0f) {
            const auto& c = *me->car;
            out << "\nYour Telemetry: " << static_cast<int>(std::lround(c.BoostPerMinute())) << " BPM | Avg Boost "
                << static_cast<int>(std::lround(c.AverageBoost())) << " | Zero Boost "
                << std::clamp(static_cast<int>(std::lround(c.Share(c.zeroBoostSeconds) * 100.0f)), 0, 100) << "% | Supersonic "
                << std::clamp(static_cast<int>(std::lround(c.Share(c.supersonicSeconds) * 100.0f)), 0, 100) << "%\n";
        }
    } else if (detail.localStats.has_value()) {
        const auto& ls = *detail.localStats;
        out << "\nStats: Boost Collected " << ls.boostCollected << " | Demos Taken " << ls.demoed
            << " | Crossbars " << ls.crossbars << "\n";
    }

    const bool summaryImperial = Config::ReadFlag(&ConfigData::imperial_units);
    auto writeTeam = [&](const char* heading, const std::vector<MatchDetailPlayer>& team) {
        out << "\n"
            << heading << " (Name | Tier | MMR | Score | G | A | Sv | Sh | Dem | Touches | Met)\n";
        for (const auto& p : team) {
            const HistoryDetailPlayerRow r = FormatDetailPlayer(detail, p, nullptr, false, summaryImperial, hideNames);
            out << "- " << r.name;
            if (!r.platform.empty()) out << " (" << r.platform << ")";
            out << " | ";
            if (p.mmr > 0) out << r.tier;
            out << " | ";
            if (p.mmr > 0) out << r.mmr;
            out << " | " << r.score << " | " << r.goals << " | " << r.assists
                << " | " << r.saves << " | " << r.shots << " | " << r.demos
                << " | " << r.touches
                << " | " << r.encounter << "\n";
        }
    };

    writeTeam("OUR TEAM", detail.ourTeam);
    writeTeam("OPPONENTS", detail.theirTeam);
    return out.str();
}

std::string HistoryView::FormatScoreboardText() const {
    if (!m_detailSource) return {};
    return BuildScoreboardSummary(*m_detailSource, m_hideMatchNames);
}
