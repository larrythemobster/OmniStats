#include "ui/rml/views/PlayerProfileView.hpp"

#include <RmlUi/Core/Context.h>

#include <algorithm>
#include <ctime>

#include "core/accounts/TrackedAccounts.hpp"
#include "ui/Formatting.hpp"
#include "ui/rml/controller/RmlUiHelpers.hpp"
#include "utils/DisplayText.hpp"

using namespace RmlUiDetail;
using State = AccountManagerService::PlayerHistory::State;
using TrackedAccounts::RankObservation;

namespace {
    constexpr size_t kMaxChanges = 30;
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
        card.RegisterMember("tooltip", &ProfilePlaylistCard::tooltip);
        card.RegisterMember("active", &ProfilePlaylistCard::active);
    }
    constructor.RegisterArray<std::vector<ProfilePlaylistCard>>();
    if (auto row = constructor.RegisterStruct<ProfileChangeRow>()) {
        row.RegisterMember("when", &ProfileChangeRow::when);
        row.RegisterMember("icon", &ProfileChangeRow::icon);
        row.RegisterMember("rank", &ProfileChangeRow::rank);
        row.RegisterMember("rank_color", &ProfileChangeRow::rank_color);
        row.RegisterMember("mmr", &ProfileChangeRow::mmr);
        row.RegisterMember("change", &ProfileChangeRow::change);
        row.RegisterMember("change_class", &ProfileChangeRow::change_class);
    }
    constructor.RegisterArray<std::vector<ProfileChangeRow>>();

    constructor.Bind("open", &m_open);
    constructor.Bind("self", &m_self);
    constructor.Bind("can_note", &m_canNote);
    constructor.Bind("primary_id", &m_request.primaryId);
    constructor.Bind("player_name", &m_playerName);
    constructor.Bind("platform_label", &m_platformLabel);
    constructor.Bind("platform_class", &m_platformClass);
    constructor.Bind("account_label", &m_accountLabel);
    constructor.Bind("tracker_url", &m_trackerUrl);
    constructor.Bind("cards", &m_cards);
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
    constructor.Bind("changes", &m_changes);
    constructor.Bind("scout_state", &m_scoutState);
    constructor.Bind("scout_games", &m_scoutGames);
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
    m_ratings.clear();
    m_open = true;
    m_self = m_request.self;
    m_canNote = m_request.canNote;
    m_trackerUrl = m_request.trackerUrl;
    m_playlist.clear();
    m_playlistChosen = false;
    m_window = "month";
    m_scoutState = m_self ? "self" : "loading";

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
                             "account_label", "tracker_url", "window", "scout_state"})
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
    Rebuild();
}

void PlayerProfileView::SetHistory(AccountManagerService::PlayerHistory history, int64_t nowUnix) {
    m_history = std::move(history);
    m_nowUnix = nowUnix;
    Rebuild();
}

void PlayerProfileView::SelectPlaylist(const std::string& playlist) {
    if (!std::any_of(m_cards.begin(), m_cards.end(), [&](const auto& card) { return card.key == playlist; })) return;
    m_playlist = playlist;
    m_playlistChosen = true;
    Rebuild();
}

void PlayerProfileView::SelectWindow(const std::string& window) {
    if (window != "week" && window != "month" && window != "all") return;
    m_window = window;
    Dirty("window");
    Rebuild();
}

void PlayerProfileView::SetScout(const std::optional<PlayerScoutProfile>& profile) {
    m_scoutState = profile ? "ready" : "failed";
    if (profile) {
        const auto& record = profile->record;
        m_scoutGames = std::to_string(record.GamesWith() + record.GamesAgainst());
        m_scoutWith = std::to_string(record.winsWith) + "-" + std::to_string(record.lossesWith);
        m_scoutAgainst = std::to_string(record.winsAgainst) + "-" + std::to_string(record.lossesAgainst);
        m_scoutLast = record.lastSeenUnix > 0 ? LocalTime(record.lastSeenUnix, "%d %b %Y") : DisplayText::kNoValue;
    }
    for (const char* name : {"scout_state", "scout_games", "scout_with", "scout_against", "scout_last"})
        Dirty(name);
}

void PlayerProfileView::Rebuild() {
    const int64_t now = m_nowUnix > 0 ? m_nowUnix : static_cast<int64_t>(std::time(nullptr));
    m_cards.clear();
    std::map<std::string, std::vector<RankObservation>> readings;
    for (const auto& playlist : TrackedAccounts::SupportedPlaylists()) {
        std::vector<RankObservation> series;
        if (const auto saved = m_history.playlists.find(playlist.key); saved != m_history.playlists.end()) series = saved->second;
        if (const auto live = m_ratings.find(playlist.key);
            live != m_ratings.end() && live->second.mmr > 0 && (series.empty() || series.back().mmr != live->second.mmr)) {
            RankObservation observation;
            observation.playlistKey = playlist.key;
            observation.mmr = live->second.mmr;
            observation.rankTier = live->second.tier;
            observation.observedAtUnix = now;
            series.push_back(std::move(observation));
        }
        if (series.empty()) continue;
        const std::string rank = ObservedRank(series.back());
        m_cards.push_back({playlist.key, playlist.shortLabel, TierIcon(rank), std::to_string(series.back().mmr),
                           Format::RankTier(rank, m_request.romanNumerals), false});
        readings.emplace(playlist.key, std::move(series));
    }

    if (!m_playlistChosen || !readings.contains(m_playlist)) {
        m_playlist = readings.contains(m_request.playlist) ? m_request.playlist : readings.contains("2v2") ? "2v2"
                                                                              : m_cards.empty()            ? ""
                                                                                                           : m_cards.front().key;
    }
    m_changes.clear();
    m_chart = {};
    m_playlistLabel.clear();
    m_rank.clear();
    m_mmr.clear();
    m_change.clear();
    m_peak.clear();
    bool grows = false;
    if (const auto selected = readings.find(m_playlist); selected != readings.end()) {
        const auto& series = selected->second;
        for (auto& card : m_cards)
            card.active = card.key == m_playlist;
        for (const auto& playlist : TrackedAccounts::SupportedPlaylists())
            if (playlist.key == m_playlist) m_playlistLabel = playlist.label;

        const std::string rank = ObservedRank(series.back());
        m_rank = Format::RankTier(rank, m_request.romanNumerals);
        m_rankIcon = TierIcon(rank);
        m_rankColor = CssColor(Format::RankColor(rank));
        m_mmr = std::to_string(series.back().mmr);
        m_peak = std::to_string(std::max_element(series.begin(), series.end(), [](const auto& a, const auto& b) { return a.mmr < b.mmr; })->mmr);

        const int64_t since = m_window == "week" ? now - 7 * 86400 : m_window == "month" ? now - 30 * 86400
                                                                                         : 0;
        std::vector<RankObservation> visible;
        auto first = std::find_if(series.begin(), series.end(), [&](const auto& reading) { return reading.observedAtUnix >= since; });
        // The rating the player already had when this period began.
        if (first != series.begin()) {
            visible.push_back(*std::prev(first));
            visible.back().observedAtUnix = since;
        }
        visible.insert(visible.end(), first, series.end());
        grows = series.size() > 1;
        const int change = visible.back().mmr - visible.front().mmr;
        m_change = grows ? Signed(change) : DisplayText::kNoValue;
        m_changeClass = ToneClass(change);
        const RankChartSeries line{m_playlistLabel, m_request.lineColor, visible};
        m_chart = BuildRankChart(std::span(&line, 1), m_playlist, now, kChartHeight, m_request.romanNumerals);
        // The header shows the all-time peak, so a lower high in this period gets another name.
        for (auto& peak : m_chart.peaks)
            if (peak.text != "Peak " + m_peak) peak.text.replace(0, 4, "High");

        for (size_t i = series.size(); i-- > 0 && m_changes.size() < kMaxChanges;) {
            const auto& reading = series[i];
            const int delta = i > 0 ? reading.mmr - series[i - 1].mmr : 0;
            if (i > 0 && delta == 0) continue;
            const std::string tier = ObservedRank(reading);
            m_changes.push_back({LocalTime(reading.observedAtUnix, "%d %b, %H:%M"), TierIcon(tier),
                                 Format::RankTier(tier, m_request.romanNumerals), CssColor(Format::RankColor(tier)),
                                 std::to_string(reading.mmr), i > 0 ? Signed(delta) : "First", ToneClass(delta)});
        }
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
        m_note = readings.empty()    ? "No rank history yet. It starts the next time OmniStats looks this player up."
                 : !grows            ? "Only one rank saved so far. The line will grow as their MMR changes."
                 : m_chart.shortened ? "Rank changes OmniStats has seen. Long stretches without a reading are shortened."
                                     : "Rank changes OmniStats has seen. Hover the graph for details.";
        break;
    }
    for (const char* name : {"cards", "playlist_label", "rank_icon", "rank", "rank_color", "mmr", "change", "change_class",
                             "peak", "chart", "note", "changes"})
        Dirty(name);
}
