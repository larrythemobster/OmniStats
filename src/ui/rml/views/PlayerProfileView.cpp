#include "ui/rml/views/PlayerProfileView.hpp"

#include <RmlUi/Core/Context.h>

#include <algorithm>
#include <ctime>
#include <span>

#include "core/accounts/TrackedAccounts.hpp"
#include "ui/Formatting.hpp"
#include "ui/rml/controller/RmlUiHelpers.hpp"
#include "utils/DisplayText.hpp"

using namespace RmlUiDetail;
using State = AccountManagerService::PlayerHistory::State;
using TrackedAccounts::RankObservation;

namespace {
    constexpr size_t kMaxDays = 60;
    constexpr float kChartHeight = 250.0f;

    std::string LocalTime(int64_t unixSeconds, const char* format) {
        const std::time_t time = static_cast<std::time_t>(unixSeconds);
        std::tm local{};
        char buffer[48]{};
        if (unixSeconds > 0 && localtime_s(&local, &time) == 0) std::strftime(buffer, sizeof(buffer), format, &local);
        return buffer;
    }

    std::string TierIcon(const std::string& rank) {
        return "res://images/Tiers/" + std::to_string(TierResourceIndex(rank)) + ".png";
    }

    std::string Signed(int value) {
        return (value > 0 ? "+" : "") + std::to_string(value);
    }

    struct Period {
        std::span<const RankObservation> readings;
        std::optional<int> change;
    };

    Period Since(const std::vector<RankObservation>& series, int64_t since) {
        const auto first = std::lower_bound(series.begin(), series.end(), since,
                                            [](const auto& reading, int64_t at) { return reading.observedAtUnix < at; });
        if (first == series.end()) return {};
        Period period{{first, series.end()}, std::nullopt};
        // Use the prior rating for the delta, but never move its timestamp into the chart.
        if (series.size() > 1)
            period.change = series.back().mmr - (first == series.begin() ? first : std::prev(first))->mmr;
        return period;
    }

    std::string WithoutDivision(const std::string& rank) {
        return rank.substr(0, rank.find(" Div "));
    }

    const char* ToneClass(int value) {
        return value > 0 ? "mono value win" : value < 0 ? "mono value loss"
                                                        : "mono value";
    }
}

bool PlayerProfileView::Create(Rml::Context* context) {
    Reset();
    if (!context) return false;
    Rml::DataModelConstructor constructor = context->CreateDataModel("player_profile");
    if (!constructor) return false;

    if (auto card = constructor.RegisterStruct<ProfilePlaylistCard>()) {
        card.RegisterMember("key", &ProfilePlaylistCard::key);
        card.RegisterMember("label", &ProfilePlaylistCard::label);
        card.RegisterMember("icon", &ProfilePlaylistCard::icon);
        card.RegisterMember("mmr", &ProfilePlaylistCard::mmr);
        card.RegisterMember("change", &ProfilePlaylistCard::change);
        card.RegisterMember("change_class", &ProfilePlaylistCard::change_class);
        card.RegisterMember("points", &ProfilePlaylistCard::points);
        card.RegisterMember("active", &ProfilePlaylistCard::active);
    }
    constructor.RegisterArray<std::vector<ProfilePlaylistCard>>();
    if (auto row = constructor.RegisterStruct<ProfileChangeRow>()) {
        row.RegisterMember("when", &ProfileChangeRow::when);
        row.RegisterMember("rank", &ProfileChangeRow::rank);
        row.RegisterMember("rank_color", &ProfileChangeRow::rank_color);
        row.RegisterMember("mmr", &ProfileChangeRow::mmr);
        row.RegisterMember("change", &ProfileChangeRow::change);
        row.RegisterMember("change_class", &ProfileChangeRow::change_class);
    }
    constructor.RegisterArray<std::vector<ProfileChangeRow>>();
    if (auto day = constructor.RegisterStruct<ProfileDay>()) {
        day.RegisterMember("key", &ProfileDay::key);
        day.RegisterMember("date", &ProfileDay::date);
        day.RegisterMember("summary", &ProfileDay::summary);
        day.RegisterMember("icon", &ProfileDay::icon);
        day.RegisterMember("rank", &ProfileDay::rank);
        day.RegisterMember("rank_color", &ProfileDay::rank_color);
        day.RegisterMember("moved_from", &ProfileDay::moved_from);
        day.RegisterMember("mmr", &ProfileDay::mmr);
        day.RegisterMember("change", &ProfileDay::change);
        day.RegisterMember("change_class", &ProfileDay::change_class);
        day.RegisterMember("action", &ProfileDay::action);
        day.RegisterMember("can_open", &ProfileDay::can_open);
        day.RegisterMember("rows", &ProfileDay::rows);
    }
    constructor.RegisterArray<std::vector<ProfileDay>>();

    constructor.Bind("open", &m_open);
    constructor.Bind("self", &m_request.self);
    constructor.Bind("can_note", &m_canNote);
    constructor.Bind("primary_id", &m_request.primaryId);
    constructor.Bind("player_name", &m_playerName);
    constructor.Bind("platform_label", &m_platformLabel);
    constructor.Bind("platform_class", &m_platformClass);
    constructor.Bind("account_label", &m_accountLabel);
    constructor.Bind("tracker_url", &m_trackerUrl);
    constructor.Bind("cards", &m_cards);
    constructor.Bind("extra_cards", &m_extraCards);
    constructor.Bind("line_color", &m_request.lineColor);
    constructor.Bind("window", &m_window);
    constructor.Bind("playlist_label", &m_playlistLabel);
    constructor.Bind("rank_icon", &m_rankIcon);
    constructor.Bind("rank", &m_rank);
    constructor.Bind("rank_color", &m_rankColor);
    constructor.Bind("mmr", &m_mmr);
    constructor.Bind("change", &m_change);
    constructor.Bind("change_class", &m_changeClass);
    constructor.Bind("peak", &m_peak);
    constructor.Bind("chart", &m_chart);
    constructor.Bind("note", &m_note);
    constructor.Bind("days", &m_days);
    constructor.Bind("together", &m_together);
    constructor.Bind("scout_with", &m_scoutWith);
    constructor.Bind("scout_against", &m_scoutAgainst);
    constructor.Bind("scout_last", &m_scoutLast);

    m_handle = constructor.GetModelHandle();
    m_bound = true;
    return true;
}

void PlayerProfileView::Reset() {
    m_handle = {};
    m_bound = false;
}

void PlayerProfileView::Dirty(const char* name) {
    if (m_bound) m_handle.DirtyVariable(name);
}

void PlayerProfileView::Open(PlayerProfileRequest request) {
    m_request = std::move(request);
    m_history = {m_request.primaryId, State::Loading, {}};
    m_nowUnix = 0;
    m_ratings.clear();
    m_open = true;
    m_canNote = m_request.canNote;
    m_trackerUrl = m_request.trackerUrl;
    m_playlist.clear();
    m_playlistChosen = false;
    m_window = "month";
    m_openDay.clear();
    m_together = false;

    m_platformLabel.clear();
    m_accountLabel.clear();
    if (const auto separator = m_request.primaryId.find('|'); separator != std::string::npos) {
        const auto platform = m_request.primaryId.substr(0, separator);
        const auto kind = PlatformKindFor(platform);
        m_platformLabel = PlatformDisplayName(kind, platform);
        m_platformClass = std::string("badge ") + PlatformClass(kind);
    }
    if (const auto identity = TrackedAccounts::FromPrimaryId(m_request.primaryId))
        m_accountLabel = "Account " + TrackedAccounts::MaskedAccountId(identity->accountId);
    m_playerName = m_request.name.empty() ? "Unknown player" : m_request.name;
    for (const char* name : {"open", "self", "can_note", "primary_id", "player_name", "platform_label", "platform_class",
                             "account_label", "tracker_url", "window", "line_color", "together"})
        Dirty(name);
    Rebuild();
}

void PlayerProfileView::Close() {
    m_open = false;
    m_request = {};
    m_history = {};
    m_ratings.clear();
    Dirty("open");
}

void PlayerProfileView::SetRatings(ProfileRatings ratings, int64_t nowUnix) {
    if (ratings == m_ratings) return;
    m_ratings = std::move(ratings);
    m_nowUnix = nowUnix;
    m_ratingsAtUnix = nowUnix > 0 ? nowUnix : static_cast<int64_t>(std::time(nullptr));
    Rebuild();
}

void PlayerProfileView::SetHistory(AccountManagerService::PlayerHistory history, int64_t nowUnix) {
    m_history = std::move(history);
    m_nowUnix = nowUnix;
    Rebuild();
}

void PlayerProfileView::SelectPlaylist(const std::string& playlist) {
    const auto matches = [&](const auto& card) { return card.key == playlist; };
    if (std::none_of(m_cards.begin(), m_cards.end(), matches) && std::none_of(m_extraCards.begin(), m_extraCards.end(), matches)) return;
    m_playlist = playlist;
    m_playlistChosen = true;
    m_openDay.clear();
    Rebuild();
}

void PlayerProfileView::SelectWindow(const std::string& window) {
    if (window != "week" && window != "month" && window != "all") return;
    m_window = window;
    Dirty("window");
    Rebuild();
}

void PlayerProfileView::ToggleDay(const std::string& day) {
    m_openDay = m_openDay == day ? std::string{} : day;
    Rebuild();
}

void PlayerProfileView::SetScout(const std::optional<PlayerScoutProfile>& profile) {
    m_together = profile && profile->record.GamesWith() + profile->record.GamesAgainst() > 0;
    if (m_together) {
        const auto& record = profile->record;
        m_scoutWith = std::to_string(record.winsWith) + "-" + std::to_string(record.lossesWith);
        m_scoutAgainst = std::to_string(record.winsAgainst) + "-" + std::to_string(record.lossesAgainst);
        m_scoutLast = record.lastSeenUnix > 0 ? LocalTime(record.lastSeenUnix, "%d %b %Y") : DisplayText::kNoValue;
    }
    for (const char* name : {"together", "scout_with", "scout_against", "scout_last"})
        Dirty(name);
}

void PlayerProfileView::RebuildDays(const std::vector<RankObservation>& series, int64_t now) {
    m_days.clear();
    const std::string today = LocalTime(now, "%Y-%m-%d");
    const auto deltaAt = [&](size_t i) { return i > 0 ? series[i].mmr - series[i - 1].mmr : 0; };
    for (size_t end = series.size(); end > 0 && m_days.size() < kMaxDays;) {
        const std::string key = LocalTime(series[end - 1].observedAtUnix, "%Y-%m-%d");
        size_t begin = end;
        std::vector<size_t> changes; // newest first
        while (begin > 0 && LocalTime(series[begin - 1].observedAtUnix, "%Y-%m-%d") == key) {
            --begin;
            if (begin == 0 || deltaAt(begin) != 0) changes.push_back(begin);
        }
        const auto& last = series[end - 1];
        const int64_t at = last.observedAtUnix;
        end = begin;
        if (changes.empty()) continue;

        auto& day = m_days.emplace_back();
        const std::string rank = ObservedRank(last);
        const auto& before = series[begin > 0 ? begin - 1 : 0];
        const int change = last.mmr - before.mmr;
        const bool firstOnly = begin == 0 && changes.size() == 1;
        day.key = key;
        day.date = key == today ? "Today" : LocalTime(at, now - at > 300 * 86400 ? "%d %b %Y" : "%d %b");
        day.can_open = changes.size() > 1;
        day.action = day.can_open ? "player-profile-day" : "";
        day.summary = day.can_open ? std::to_string(changes.size()) + " changes" : LocalTime(series[changes.front()].observedAtUnix, "%H:%M");
        day.icon = TierIcon(rank);
        day.rank = Format::RankTier(rank, m_request.romanNumerals);
        day.rank_color = CssColor(Format::RankColor(rank));
        day.mmr = std::to_string(last.mmr);
        day.change = firstOnly ? "First" : Signed(change);
        day.change_class = ToneClass(change);
        const std::string rankBefore = ObservedRank(before);
        const int tier = TierResourceIndex(rank), tierBefore = TierResourceIndex(rankBefore);
        if (tier > 0 && tierBefore > 0 && tier != tierBefore) day.moved_from = "from " + WithoutDivision(rankBefore);
        if (!day.can_open || key != m_openDay) continue;
        for (const size_t i : changes) {
            const std::string at_rank = ObservedRank(series[i]);
            day.rows.push_back({LocalTime(series[i].observedAtUnix, "%H:%M"), Format::RankTier(at_rank, m_request.romanNumerals),
                                CssColor(Format::RankColor(at_rank)), std::to_string(series[i].mmr),
                                i > 0 ? Signed(deltaAt(i)) : "First", ToneClass(deltaAt(i))});
        }
    }
}

void PlayerProfileView::Rebuild() {
    const int64_t now = m_nowUnix > 0 ? m_nowUnix : static_cast<int64_t>(std::time(nullptr));
    const int64_t since = m_window == "week" ? now - 7 * 86400 : m_window == "month" ? now - 30 * 86400
                                                                                     : 0;
    m_cards.clear();
    m_extraCards.clear();
    std::map<std::string, std::vector<RankObservation>> readings;
    for (const auto& playlist : TrackedAccounts::SupportedPlaylists()) {
        std::vector<RankObservation> series;
        if (const auto saved = m_history.playlists.find(playlist.key); saved != m_history.playlists.end()) series = saved->second;
        if (const auto live = m_ratings.find(playlist.key);
            live != m_ratings.end() && live->second.mmr > 0 &&
            (series.empty() || (series.back().observedAtUnix <= m_ratingsAtUnix && series.back().mmr != live->second.mmr))) {
            RankObservation observation;
            observation.playlistKey = playlist.key;
            observation.mmr = live->second.mmr;
            observation.rankTier = live->second.tier;
            observation.observedAtUnix = m_ratingsAtUnix;
            series.push_back(std::move(observation));
        }
        if (series.empty()) continue;
        ProfilePlaylistCard card;
        card.key = playlist.key;
        card.label = playlist.shortLabel == "Tournament Match" ? "Tournament" : playlist.shortLabel;
        card.icon = TierIcon(ObservedRank(series.back()));
        card.mmr = std::to_string(series.back().mmr);
        if (playlist.standard) {
            const auto visible = Since(series, since);
            card.change = visible.change ? Signed(*visible.change) : DisplayText::kNoValue;
            card.change_class = ToneClass(visible.change.value_or(0));
            if (visible.readings.size() > 1) {
                std::vector<int> ratings;
                ratings.reserve(visible.readings.size());
                for (const auto& reading : visible.readings)
                    ratings.push_back(reading.mmr);
                card.points = SparklinePoints(ratings);
            }
        }
        (playlist.standard ? m_cards : m_extraCards).push_back(std::move(card));
        readings.emplace(playlist.key, std::move(series));
    }

    if (!m_playlistChosen || !readings.contains(m_playlist)) {
        m_playlist = readings.contains(m_request.playlist) ? m_request.playlist : readings.contains("2v2") ? "2v2"
                                                                              : !m_cards.empty()           ? m_cards.front().key
                                                                              : !m_extraCards.empty()      ? m_extraCards.front().key
                                                                                                           : "";
    }
    m_days.clear();
    m_chart = {};
    m_playlistLabel.clear();
    m_rank.clear();
    m_mmr.clear();
    m_change.clear();
    m_peak.clear();
    if (const auto selected = readings.find(m_playlist); selected != readings.end()) {
        const auto& series = selected->second;
        for (auto* cards : {&m_cards, &m_extraCards})
            for (auto& card : *cards)
                card.active = card.key == m_playlist;
        for (const auto& playlist : TrackedAccounts::SupportedPlaylists())
            if (playlist.key == m_playlist) m_playlistLabel = playlist.label;

        const std::string rank = ObservedRank(series.back());
        m_rank = Format::RankTier(rank, m_request.romanNumerals);
        m_rankIcon = TierIcon(rank);
        m_rankColor = CssColor(Format::RankColor(rank));
        m_mmr = std::to_string(series.back().mmr);
        m_peak = std::to_string(std::max_element(series.begin(), series.end(), [](const auto& a, const auto& b) { return a.mmr < b.mmr; })->mmr);

        const auto visible = Since(series, since);
        m_change = visible.change ? Signed(*visible.change) : DisplayText::kNoValue;
        m_changeClass = ToneClass(visible.change.value_or(0));
        const RankChartSeries line{m_playlistLabel, m_request.lineColor, visible.readings};
        m_chart = BuildRankChart(std::span(&line, 1), m_playlist, now, kChartHeight, m_request.romanNumerals);
        // The header shows the all-time peak, so a lower high in this period gets another name.
        for (auto& peak : m_chart.peaks)
            if (peak.text != "Peak " + m_peak) peak.text.replace(0, 4, "High");
        RebuildDays(series, now);
    }

    switch (m_history.state) {
    case State::Loading:
        m_note = "Loading rank history...";
        break;
    case State::Unavailable:
        m_note = "Sign in to OmniStats in Settings > Accounts to see saved rank history.";
        break;
    case State::Failed:
        m_note = "Couldn't load saved rank history. Close this window and open the player again to retry.";
        break;
    case State::Ready:
        if (readings.empty())
            m_note = "No rank history yet. It starts the next time OmniStats looks this player up.";
        else if (!m_chart.has_points)
            m_note = "No readings in this period. Last reading " + LocalTime(readings.at(m_playlist).back().observedAtUnix, "%d %b %Y, %H:%M") + ". Choose All to see it.";
        else if (m_chart.columns.size() == 1)
            m_note = "Only one rank saved in this period.";
        else
            m_note = "Hover over a reading for details.";
        break;
    }
    for (const char* name : {"cards", "extra_cards", "playlist_label", "rank_icon", "rank", "rank_color", "mmr", "change", "change_class",
                             "peak", "chart", "note", "days"})
        Dirty(name);
}
