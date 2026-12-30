#include "ui/rml/views/InsightsView.hpp"
#include "utils/DisplayText.hpp"

#include <RmlUi/Core/Context.h>

#include <algorithm>
#include <cmath>
#include <ctime>
#include <format>
#include <iterator>
#include <set>
#include <utility>

#include "core/game/RankTiers.hpp"
#include "ui/Formatting.hpp"
#include "ui/rml/controller/RmlUiHelpers.hpp"

using namespace RmlUiDetail;

namespace {
    constexpr auto kLegacyRatingTooltip = "Recorded by older versions";
    constexpr size_t kPeopleLimit = 40;
    constexpr size_t kSessionsPageSize = 25;
    constexpr size_t kMinSessionsForMmrBadge = 5;
    // Buckets within this many points of the overall rate read as neutral.
    constexpr float kTrendToneMargin = 0.03f;

    std::string Percent(float rate) {
        return std::to_string(static_cast<int>(std::lround(rate * 100.0f))) + "%";
    }

    std::string SignedNumber(int value) {
        return (value > 0 ? "+" : "") + std::to_string(value);
    }

    bool SameArchivedSession(const SessionRecap& a, const SessionRecap& b) {
        if (!a.valid || !b.valid || a.source == "live_active" || b.source == "live_active" || a.account != b.account)
            return false;
        if (!a.ratingGeneration.empty() && !b.ratingGeneration.empty())
            return a.ratingGeneration == b.ratingGeneration;
        if (a.id > 0 && b.id > 0) return a.id == b.id;
        return a.ratingGeneration.empty() && b.ratingGeneration.empty() &&
               a.endedAtUnix == b.endedAtUnix && a.Games() == b.Games();
    }

    bool ComparableMmr(const SessionRecap& session) {
        return session.HasKnownMmrChange() &&
               (!session.totals.rating || session.totals.rating->ranked.status == SessionRating::Status::Complete);
    }

    std::string MmrCoverage(const SessionRecap& session) {
        if (!session.totals.rating) return {};
        const auto& change = session.totals.rating->ranked;
        if (change.verified >= change.expected) return {};
        return std::to_string(change.verified) + "/" + std::to_string(change.expected) + " confirmed";
    }

    std::string PlaylistChange(const SessionTotals& totals, const std::string& key, int delta) {
        auto label = SignedNumber(delta);
        if (totals.rating) {
            const auto& change = totals.rating->byKey.at(key);
            if (change.status == SessionRating::Status::Partial)
                label += " (" + std::to_string(change.verified) + "/" + std::to_string(change.expected) + ")";
        }
        return label;
    }

    void ComparisonBars(RecapCompareRow& row, int current, int previous, bool percentage = false) {
        const double scale = percentage ? 100.0 : std::max({1.0, std::abs(double(current)), std::abs(double(previous))});
        const double factor = (row.diverging ? 50.0 : 100.0) / scale;
        row.current_width = std::format("{:.2f}%", std::abs(double(current)) * factor);
        row.previous_width = std::format("{:.2f}%", std::abs(double(previous)) * factor);
        row.current_negative = current < 0;
        row.previous_negative = previous < 0;
    }

    int Tone(int value) {
        return value > 0 ? 1 : value < 0 ? -1
                                         : 0;
    }

    std::string LocalDate(int64_t unixSeconds) {
        const std::time_t time = static_cast<std::time_t>(unixSeconds);
        std::tm local{};
        if (localtime_s(&local, &time) != 0) return {};
        char buffer[64]{};
        std::strftime(buffer, sizeof(buffer), "%a %d %b %Y, %H:%M", &local);
        return buffer;
    }

    std::string ShortDate(int64_t unixSeconds) {
        if (unixSeconds <= 0) return {};
        const std::time_t time = static_cast<std::time_t>(unixSeconds);
        std::tm local{};
        if (localtime_s(&local, &time) != 0) return {};
        char buffer[64]{};
        std::strftime(buffer, sizeof(buffer), "%a %d %b %Y", &local);
        return buffer;
    }

    std::string LocalTimeHm(int64_t unixSeconds) {
        if (unixSeconds <= 0) return {};
        const std::time_t time = static_cast<std::time_t>(unixSeconds);
        std::tm local{};
        if (localtime_s(&local, &time) != 0) return {};
        char buffer[32]{};
        std::strftime(buffer, sizeof(buffer), "%H:%M", &local);
        return buffer;
    }

    std::string FormatTimeRange(int64_t startedAtUnix, int64_t endedAtUnix) {
        if (startedAtUnix <= 0 && endedAtUnix <= 0) return DisplayText::kNoValue;
        if (startedAtUnix <= 0 || startedAtUnix >= endedAtUnix) {
            return LocalTimeHm(endedAtUnix > 0 ? endedAtUnix : startedAtUnix);
        }
        return LocalTimeHm(startedAtUnix) + " - " + LocalTimeHm(endedAtUnix);
    }

    std::string PlatformFor(const std::string& primaryId) {
        const size_t delimiter = primaryId.find('|');
        if (delimiter == std::string::npos) return {};
        const std::string platform = primaryId.substr(0, delimiter);
        return PlatformDisplayName(PlatformKindFor(platform), platform);
    }

    std::string IntervalLabel(const ConfidenceInterval& ci) {
        return std::format("{:.0f}% to {:.0f}%", ci.low * 100, ci.high * 100);
    }

    template <typename Bucket>
    TrendRow MakeTrendRow(const Bucket& bucket, float overallRate, int minimumGames = 1) {
        TrendRow row;
        row.label = bucket.label;
        row.games = std::to_string(bucket.games) + (bucket.games == 1 ? " game" : " games");
        if (bucket.games < minimumGames) {
            row.rate = DisplayText::kNoValue;
            if (minimumGames > 1) row.interval = std::format("Need {} more", minimumGames - bucket.games);
            return row;
        }
        const float rate = bucket.WinRate();
        row.rate = Percent(rate);
        row.width = row.rate;
        const auto ci = Insights::WilsonInterval(bucket.wins, bucket.games);
        row.interval = IntervalLabel(ci);
        if (ci.Excludes(overallRate) && std::abs(rate - overallRate) > kTrendToneMargin)
            row.tone = rate > overallRate ? 1 : -1;
        return row;
    }

    TrendSection MakeSection(const char* title, const std::vector<TrendBucket>& buckets, float overallRate) {
        TrendSection section;
        section.title = title;
        for (const auto& bucket : buckets)
            section.rows.push_back(MakeTrendRow(bucket, overallRate));
        return section;
    }
}

bool InsightsView::Create(Rml::Context* context) {
    Reset();
    if (!context) return false;
    Rml::DataModelConstructor constructor = context->CreateDataModel("insights");
    if (!constructor) return false;

    if (auto stat = constructor.RegisterStruct<RecapStatRow>()) {
        stat.RegisterMember("label", &RecapStatRow::label);
        stat.RegisterMember("value", &RecapStatRow::value);
        stat.RegisterMember("unknown", &RecapStatRow::unknown);
    }
    constructor.RegisterArray<std::vector<RecapStatRow>>();
    if (auto mode = constructor.RegisterStruct<RecapModeRow>()) {
        mode.RegisterMember("name", &RecapModeRow::name);
        mode.RegisterMember("record", &RecapModeRow::record);
        mode.RegisterMember("mmr", &RecapModeRow::mmr);
        mode.RegisterMember("tone", &RecapModeRow::tone);
        mode.RegisterMember("win_width", &RecapModeRow::win_width);
    }
    constructor.RegisterArray<std::vector<RecapModeRow>>();
    if (auto person = constructor.RegisterStruct<PersonRow>()) {
        person.RegisterMember("name", &PersonRow::name);
        person.RegisterMember("platform", &PersonRow::platform);
        person.RegisterMember("games", &PersonRow::games);
        person.RegisterMember("record", &PersonRow::record);
        person.RegisterMember("rate", &PersonRow::rate);
        person.RegisterMember("interval", &PersonRow::interval);
        person.RegisterMember("last_seen", &PersonRow::last_seen);
        person.RegisterMember("tone", &PersonRow::tone);
        person.RegisterMember("other_record", &PersonRow::other_record);
        person.RegisterMember("encounter", &PersonRow::encounter);
        person.RegisterMember("primary_id", &PersonRow::primary_id);
        person.RegisterMember("can_note", &PersonRow::can_note);
        person.RegisterMember("has_note", &PersonRow::has_note);
    }
    constructor.RegisterArray<std::vector<PersonRow>>();
    if (auto row = constructor.RegisterStruct<TrendRow>()) {
        row.RegisterMember("label", &TrendRow::label);
        row.RegisterMember("rate", &TrendRow::rate);
        row.RegisterMember("games", &TrendRow::games);
        row.RegisterMember("width", &TrendRow::width);
        row.RegisterMember("tone", &TrendRow::tone);
        row.RegisterMember("interval", &TrendRow::interval);
    }
    constructor.RegisterArray<std::vector<TrendRow>>();
    if (auto section = constructor.RegisterStruct<TrendSection>()) {
        section.RegisterMember("title", &TrendSection::title);
        section.RegisterMember("subtitle", &TrendSection::subtitle);
        section.RegisterMember("tooltip", &TrendSection::tooltip);
        section.RegisterMember("rows", &TrendSection::rows);
    }
    constructor.RegisterArray<std::vector<TrendSection>>();
    if (auto playlist = constructor.RegisterStruct<TrendPlaylistOption>()) {
        playlist.RegisterMember("id", &TrendPlaylistOption::id);
        playlist.RegisterMember("label", &TrendPlaylistOption::label);
    }
    constructor.RegisterArray<std::vector<TrendPlaylistOption>>();
    if (auto pm = constructor.RegisterStruct<SessionPlaylistMmr>()) {
        pm.RegisterMember("playlist", &SessionPlaylistMmr::playlist);
        pm.RegisterMember("mmr", &SessionPlaylistMmr::mmr);
        pm.RegisterMember("label", &SessionPlaylistMmr::label);
        pm.RegisterMember("tone", &SessionPlaylistMmr::tone);
    }
    constructor.RegisterArray<std::vector<SessionPlaylistMmr>>();
    if (auto srow = constructor.RegisterStruct<SessionRow>()) {
        srow.RegisterMember("index", &SessionRow::index);
        srow.RegisterMember("session_id", &SessionRow::session_id);
        srow.RegisterMember("date", &SessionRow::date);
        srow.RegisterMember("time_range", &SessionRow::time_range);
        srow.RegisterMember("games", &SessionRow::games);
        srow.RegisterMember("record", &SessionRow::record);
        srow.RegisterMember("rate", &SessionRow::rate);
        srow.RegisterMember("win_width", &SessionRow::win_width);
        srow.RegisterMember("mmr", &SessionRow::mmr);
        srow.RegisterMember("mmr_tooltip", &SessionRow::mmr_tooltip);
        srow.RegisterMember("mmr_coverage", &SessionRow::mmr_coverage);
        srow.RegisterMember("mmr_tone", &SessionRow::mmr_tone);
        srow.RegisterMember("badge", &SessionRow::badge);
        srow.RegisterMember("badge_kind", &SessionRow::badge_kind);
        srow.RegisterMember("is_live", &SessionRow::is_live);
        srow.RegisterMember("selected", &SessionRow::selected);
        srow.RegisterMember("playlist_mmrs", &SessionRow::playlist_mmrs);
    }
    constructor.RegisterArray<std::vector<SessionRow>>();
    if (auto crow = constructor.RegisterStruct<RecapCompareRow>()) {
        crow.RegisterMember("label", &RecapCompareRow::label);
        crow.RegisterMember("current_val", &RecapCompareRow::current_val);
        crow.RegisterMember("previous_val", &RecapCompareRow::previous_val);
        crow.RegisterMember("delta", &RecapCompareRow::delta);
        crow.RegisterMember("tone", &RecapCompareRow::tone);
        crow.RegisterMember("current_unknown", &RecapCompareRow::current_unknown);
        crow.RegisterMember("previous_unknown", &RecapCompareRow::previous_unknown);
        crow.RegisterMember("current_coverage", &RecapCompareRow::current_coverage);
        crow.RegisterMember("previous_coverage", &RecapCompareRow::previous_coverage);
        crow.RegisterMember("current_width", &RecapCompareRow::current_width);
        crow.RegisterMember("previous_width", &RecapCompareRow::previous_width);
        crow.RegisterMember("diverging", &RecapCompareRow::diverging);
        crow.RegisterMember("current_negative", &RecapCompareRow::current_negative);
        crow.RegisterMember("previous_negative", &RecapCompareRow::previous_negative);
    }
    constructor.RegisterArray<std::vector<RecapCompareRow>>();
    if (auto prow = constructor.RegisterStruct<PlaystyleRecentRow>()) {
        prow.RegisterMember("label", &PlaystyleRecentRow::label);
        prow.RegisterMember("recent_val", &PlaystyleRecentRow::recent_val);
        prow.RegisterMember("previous_val", &PlaystyleRecentRow::previous_val);
        prow.RegisterMember("delta", &PlaystyleRecentRow::delta);
        prow.RegisterMember("tone", &PlaystyleRecentRow::tone);
    }
    constructor.RegisterArray<std::vector<PlaystyleRecentRow>>();
    if (auto srow = constructor.RegisterStruct<PlaystyleSplitRow>()) {
        srow.RegisterMember("sentence", &PlaystyleSplitRow::sentence);
        srow.RegisterMember("effect_label", &PlaystyleSplitRow::effect_label);
    }
    constructor.RegisterArray<std::vector<PlaystyleSplitRow>>();
    if (auto mrow = constructor.RegisterStruct<PlaystyleMetricRow>()) {
        mrow.RegisterMember("label", &PlaystyleMetricRow::label);
        mrow.RegisterMember("value", &PlaystyleMetricRow::value);
        mrow.RegisterMember("category", &PlaystyleMetricRow::category);
    }
    constructor.RegisterArray<std::vector<PlaystyleMetricRow>>();
    if (auto row = constructor.RegisterStruct<SeasonPlaylistRow>()) {
        row.RegisterMember("name", &SeasonPlaylistRow::name);
        row.RegisterMember("record", &SeasonPlaylistRow::record);
        row.RegisterMember("mmr", &SeasonPlaylistRow::mmr);
        row.RegisterMember("mmr_tooltip", &SeasonPlaylistRow::mmr_tooltip);
        row.RegisterMember("win_width", &SeasonPlaylistRow::win_width);
    }
    constructor.RegisterArray<std::vector<SeasonPlaylistRow>>();
    if (auto row = constructor.RegisterStruct<SeasonPreviousRow>()) {
        row.RegisterMember("season", &SeasonPreviousRow::season);
        row.RegisterMember("name", &SeasonPreviousRow::name);
        row.RegisterMember("dates", &SeasonPreviousRow::dates);
        row.RegisterMember("games", &SeasonPreviousRow::games);
        row.RegisterMember("rate", &SeasonPreviousRow::rate);
        row.RegisterMember("peak_rank", &SeasonPreviousRow::peak_rank);
        row.RegisterMember("peak_color", &SeasonPreviousRow::peak_color);
        row.RegisterMember("peak_mmr", &SeasonPreviousRow::peak_mmr);
    }
    constructor.RegisterArray<std::vector<SeasonPreviousRow>>();
    constructor.Bind("season_available", &m_seasonAvailable);
    constructor.Bind("season_reward_available", &m_seasonRewardAvailable);
    constructor.Bind("season_reward_earned_available", &m_seasonRewardEarnedAvailable);
    constructor.Bind("season_has_games", &m_seasonHasGames);
    constructor.Bind("wrapped_season", &m_wrappedSeason);
    constructor.Bind("hide_season_names", &m_hideSeasonNames);
    constructor.Bind("hide_recap_names", &m_hideRecapNames);
    constructor.Bind("season_viewing_past", &m_seasonViewingPast);
    constructor.Bind("season_older", &m_seasonOlder);
    constructor.Bind("season_newer", &m_seasonNewer);
    constructor.Bind("season_history_filter", &m_seasonHistoryFilter);
    constructor.Bind("season_title", &m_seasonTitle);
    constructor.Bind("season_dates", &m_seasonDates);
    constructor.Bind("season_countdown", &m_seasonCountdown);
    constructor.Bind("season_source", &m_seasonSource);
    constructor.Bind("season_start", &m_seasonStart);
    constructor.Bind("season_end", &m_seasonEnd);
    constructor.Bind("season_peak_rank", &m_seasonPeakRank);
    constructor.Bind("season_peak_color", &m_seasonPeakColor);
    constructor.Bind("season_progress", &m_seasonProgress);
    constructor.Bind("season_wins", &m_seasonWins);
    constructor.Bind("season_losses", &m_seasonLosses);
    constructor.Bind("season_games", &m_seasonGames);
    constructor.Bind("season_rate", &m_seasonRate);
    constructor.Bind("season_mmr", &m_seasonMmr);
    constructor.Bind("season_mmr_tooltip", &m_seasonMmrTooltip);
    constructor.Bind("season_peak", &m_seasonPeak);
    constructor.Bind("season_reward_next", &m_seasonRewardNext);
    constructor.Bind("season_reward_wins", &m_seasonRewardWins);
    constructor.Bind("season_reward_earned", &m_seasonRewardEarned);
    constructor.Bind("season_reward_width", &m_seasonRewardWidth);
    constructor.Bind("season_playlists", &m_seasonPlaylists);
    constructor.Bind("season_previous", &m_seasonPrevious);
    constructor.Bind("tab", &m_tabName);
    constructor.Bind("subtitle", &m_subtitle);
    constructor.Bind("recap_title", &m_recapTitle);
    constructor.Bind("recap_date", &m_recapDate);
    constructor.Bind("recap_wins", &m_recapWins);
    constructor.Bind("recap_losses", &m_recapLosses);
    constructor.Bind("recap_rate", &m_recapRate);
    constructor.Bind("recap_mmr", &m_recapMmr);
    constructor.Bind("recap_counting", &m_recapCounting);
    constructor.Bind("recap_count_wins", &m_countWins);
    constructor.Bind("recap_count_losses", &m_countLosses);
    constructor.Bind("recap_count_rate", &m_countRate);
    constructor.Bind("recap_count_mmr", &m_countMmr);
    constructor.Bind("recap_mmr_label", &m_recapMmrLabel);
    constructor.Bind("recap_mmr_tooltip", &m_recapMmrTooltip);
    constructor.Bind("recap_mmr_tone", &m_recapMmrTone);
    constructor.Bind("recap_games", &m_recapGames);
    constructor.Bind("recap_has_games", &m_recapHasGames);
    constructor.Bind("recap_is_live", &m_displayedIsLive);
    constructor.Bind("recap_stats", &m_recapStats);
    constructor.Bind("recap_has_telemetry", &m_recapHasTelemetry);
    constructor.Bind("recap_telemetry_sample", &m_recapTelemetrySample);
    constructor.Bind("recap_bpm", &m_recapBpm);
    constructor.Bind("recap_supersonic", &m_recapSupersonic);
    constructor.Bind("recap_hits", &m_recapHits);
    constructor.Bind("recap_modes", &m_recapModes);
    constructor.Bind("recap_can_step", &m_recapCanStep);
    constructor.Bind("recap_can_prev", &m_recapCanPrev);
    constructor.Bind("recap_can_next", &m_recapCanNext);
    constructor.Bind("recap_step_label", &m_recapStepLabel);
    constructor.Bind("recap_can_compare", &m_recapCanCompare);
    constructor.Bind("recap_comparing", &m_recapComparing);
    constructor.Bind("recap_compare_title", &m_recapCompareTitle);
    constructor.Bind("recap_compare_rows", &m_recapCompareRows);
    constructor.Bind("sessions", &m_sessions);
    constructor.Bind("sessions_empty", &m_sessionsEmpty);
    constructor.Bind("sessions_has_more", &m_sessionsHasMore);
    constructor.Bind("people_filter", &m_peopleFilterName);
    constructor.Bind("people", &m_people);
    constructor.Bind("people_empty", &m_peopleEmpty);
    constructor.Bind("people_other_label", &m_peopleOtherLabel);
    constructor.Bind("tilt_message", &m_tiltMessage);
    constructor.Bind("gap_callout", &m_gapCallout);
    constructor.Bind("trend_playlist_filter", &m_trendPlaylistFilter);
    constructor.Bind("trend_playlists", &m_trendPlaylists);
    constructor.Bind("trends_summary", &m_trendsSummary);
    constructor.Bind("trend_sections", &m_trendSections);
    constructor.Bind("trends_empty", &m_trendsEmpty);
    constructor.Bind("playstyle_has_data", &m_playstyleHasData);
    constructor.Bind("playstyle_sample_summary", &m_playstyleSampleSummary);
    constructor.Bind("playstyle_empty", &m_playstyleEmpty);
    constructor.Bind("playstyle_recent_label", &m_playstyleRecentLabel);
    constructor.Bind("playstyle_recent_form", &m_playstyleRecentForm);
    constructor.Bind("playstyle_metrics", &m_playstyleMetrics);
    constructor.Bind("playstyle_splits_empty", &m_playstyleSplitsEmpty);
    constructor.Bind("playstyle_splits", &m_playstyleSplits);
    m_pro.Bind(constructor);
    m_review.Bind(constructor);
    m_handle = constructor.GetModelHandle();
    m_bound = true;
    m_pro.Attach(m_handle);
    return true;
}

void InsightsView::SetSeason(const std::vector<SeasonSummary>& summaries,
                             const std::optional<TrackedAccounts::SeasonReward>& reward, int64_t now, int selectedSeason) {
    m_seasonAvailable = false;
    m_seasonHasGames = false;
    m_wrappedSeason = 0;
    m_seasonViewingPast = false;
    m_seasonOlder = 0;
    m_seasonNewer = 0;
    m_seasonHistoryFilter.clear();
    m_seasonRewardAvailable = false;
    m_seasonRewardEarnedAvailable = false;
    m_seasonPlaylists.clear();
    m_seasonMmrTooltip.clear();
    m_seasonPrevious.clear();
    // Summaries are sorted newest first, so the first started season is the current one.
    const auto current = std::find_if(summaries.begin(), summaries.end(), [now](const auto& summary) { return summary.season.startsAt <= now; });
    const auto selected = selectedSeason > 0 ? std::find_if(summaries.begin(), summaries.end(), [selectedSeason](const auto& summary) {
        return summary.season.season == selectedSeason;
    })
                                             : current;
    if (selected != summaries.end()) {
        const auto& season = *selected;
        m_seasonHasGames = season.wins + season.losses > 0;
        if (season.hasMatches) m_wrappedSeason = season.season.season;
        m_seasonViewingPast = current != summaries.end() && selected > current;
        if (std::next(selected) != summaries.end()) m_seasonOlder = std::next(selected)->season.season;
        if (m_seasonViewingPast) m_seasonNewer = std::prev(selected)->season.season;
        if (selected == current)
            m_seasonHistoryFilter = "this_season";
        else if (m_seasonViewingPast && season.season.season == current->season.season - 1)
            m_seasonHistoryFilter = "last_season";
        m_seasonAvailable = true;
        m_seasonTitle = "SEASON " + std::to_string(season.season.season);
        m_seasonStart = ShortDate(season.season.startsAt);
        m_seasonEnd = LocalDate(season.season.endsAt);
        const int64_t duration = std::max<int64_t>(1, season.season.endsAt - season.season.startsAt);
        const int64_t elapsed = std::clamp<int64_t>(now - season.season.startsAt, 0, duration);
        const bool ended = season.season.endsAt > season.season.startsAt && now >= season.season.endsAt;
        const std::string days = std::to_string((duration + 86399) / 86400);
        m_seasonDates = ended ? "Season ran " + days + " days" : "Day " + std::to_string(elapsed / 86400 + 1) + " of " + days;
        const int64_t left = std::max<int64_t>(0, season.season.endsAt - now);
        m_seasonCountdown = left ? std::to_string(left / 86400) + "d " + std::to_string((left % 86400) / 3600) + "h" : "Season ended";
        m_seasonSource = season.season.source == "rocket_league" ? "Rocket League" : season.season.source == "observed" ? "Observed"
                                                                                                                        : "Estimated";
        m_seasonProgress = std::to_string(elapsed * 100 / duration) + "%";
        m_seasonWins = std::to_string(season.wins);
        m_seasonLosses = std::to_string(season.losses);
        const int rankedGames = season.wins + season.losses;
        m_seasonGames = std::to_string(rankedGames) + (rankedGames == 1 ? " ranked game" : " ranked games");
        m_seasonRate = Percent(static_cast<float>(season.winRate));
        m_seasonMmr = season.totalMmrChange ? SignedNumber(*season.totalMmrChange) : DisplayText::kNoValue;
        m_seasonMmrTooltip = season.totalMmrChange && season.ratingIncludesLegacy ? kLegacyRatingTooltip : "";
        m_seasonPeak = season.peakMmr > 0 ? std::to_string(season.peakMmr) : DisplayText::kNoValue;
        m_seasonPeakRank = season.peakRank;
        m_seasonPeakColor = season.peakRank.empty() ? "" : CssColor(Format::RankColor(season.peakRank));
        for (const auto& [name, row] : season.playlists) {
            const int games = row.wins + row.losses;
            const std::string display = name == "1v1" ? "Duel" : name == "2v2" ? "Doubles"
                                                             : name == "3v3"   ? "Standard"
                                                                               : name;
            m_seasonPlaylists.push_back({display, std::to_string(row.wins) + "-" + std::to_string(row.losses),
                                         row.mmrChange ? SignedNumber(*row.mmrChange) : DisplayText::kNoValue,
                                         std::to_string(games ? row.wins * 100 / games : 0) + "%", games,
                                         row.mmrChange && row.ratingIncludesLegacy ? kLegacyRatingTooltip : ""});
        }
        std::stable_sort(m_seasonPlaylists.begin(), m_seasonPlaylists.end(),
                         [](const auto& a, const auto& b) { return a.games > b.games; });
        if (reward && reward->season == season.season.season && reward->level >= 0 && reward->level <= 8) {
            m_seasonRewardAvailable = true;
            m_seasonRewardEarnedAvailable = reward->level > 0;
            const int wins = std::clamp(reward->wins, 0, 10);
            m_seasonRewardNext = RankTiers::SeasonRewardName(std::min(reward->level + 1, 8));
            m_seasonRewardWins = reward->level < 8 ? std::to_string(wins) + " / 10" : "Complete";
            m_seasonRewardEarned = reward->level == 0 ? "No rewards earned" : std::string(RankTiers::SeasonRewardName(reward->level)) + " rewards";
            m_seasonRewardWidth = std::to_string(reward->level == 8 ? 100 : wins * 10) + "%";
        }
        for (auto it = std::next(selected); it != summaries.end(); ++it) {
            const int games = it->wins + it->losses;
            m_seasonPrevious.push_back({it->season.season, "Season " + std::to_string(it->season.season),
                                        ShortDate(it->season.startsAt) + " - " + ShortDate(it->season.endsAt),
                                        std::to_string(games), games ? Percent(static_cast<float>(it->winRate)) : DisplayText::kNoValue,
                                        it->peakMmr > 0 ? it->peakRank : "",
                                        it->peakMmr > 0 && !it->peakRank.empty() ? CssColor(Format::RankColor(it->peakRank)) : "",
                                        it->peakMmr > 0 ? (it->peakRank.empty() ? "" : " · ") + std::to_string(it->peakMmr) : DisplayText::kNoValue});
        }
    }
    for (const char* name : {"wrapped_season", "season_viewing_past", "season_older", "season_newer", "season_history_filter", "season_available", "season_has_games", "season_reward_available", "season_reward_earned_available", "season_title", "season_dates", "season_start", "season_end",
                             "season_countdown", "season_source", "season_progress", "season_wins", "season_losses",
                             "season_games", "season_rate", "season_mmr", "season_mmr_tooltip", "season_peak", "season_peak_rank", "season_peak_color", "season_reward_next",
                             "season_reward_wins", "season_reward_earned", "season_reward_width", "season_playlists",
                             "season_previous"})
        Dirty(name);
}

void InsightsView::Reset() {
    m_handle = {};
    m_bound = false;
    m_pro.Detach();
    m_review = {};
    m_hideSeasonNames = m_hideRecapNames = true;
    m_viewingArchivedSession = false;
    m_selectedSessionIndex = 0;
    m_sessionsVisibleLimit = kSessionsPageSize;
    m_recapComparing = false;
    m_recapCounting = false;
    m_trendPlaylistFilter = "All";
    m_trendPlaylists = {
        {"All", "All"},
        {"1v1", "1v1"},
        {"2v2", "2v2"},
        {"3v3", "3v3"},
    };
}

void InsightsView::Dirty(const char* name) {
    if (m_bound) m_handle.DirtyVariable(name);
}

void InsightsView::SetTab(Tab tab) {
    if (tab != Tab::Recap) m_review.Hover(-1);
    m_tab = tab;
    m_tabName = tab == Tab::Recap       ? "recap"
                : tab == Tab::Sessions  ? "sessions"
                : tab == Tab::People    ? "people"
                : tab == Tab::Trends    ? "trends"
                : tab == Tab::Playstyle ? "playstyle"
                : tab == Tab::Coach     ? "coach"
                                        : "season";
    Dirty("tab");
}

void InsightsView::SetPeopleFilter(Insights::PeopleFilter filter) {
    m_peopleFilter = filter;
    m_peopleFilterName = filter == Insights::PeopleFilter::Teammates ? "teammates" : "rivals";
    Dirty("people_filter");
    RebuildPeople();
}

void InsightsView::SetNotedPlayers(const std::unordered_set<std::string>& keys, bool loaded) {
    if (keys == m_notedKeys && loaded == m_notesLoaded) return;
    m_notedKeys = keys;
    m_notesLoaded = loaded;
    RebuildPeople();
}

void InsightsView::SetTrendPlaylistFilter(const std::string& playlist) {
    const std::string next = (playlist == "1v1" || playlist == "2v2" || playlist == "3v3") ? playlist : "All";
    m_trendPlaylistFilter = next;
    Dirty("trend_playlist_filter");
    RebuildTrends();
    RebuildPlaystyle();
}

std::vector<RecapModeRow> InsightsView::BuildRecapModes(const SessionRecap& recap) {
    std::set<std::string> keys;
    for (const auto& [mode, _] : recap.gamemodes)
        keys.insert(mode);
    for (const auto& [playlist, _] : recap.totals.mmrChangeByPlaylist)
        keys.insert(playlist);

    std::vector<RecapModeRow> rows;
    for (const auto& key : keys) {
        const auto games = recap.gamemodes.find(key);
        const auto change = recap.totals.mmrChangeByPlaylist.find(key);
        const bool played = games != recap.gamemodes.end() && games->second.wins + games->second.losses > 0;
        if (!played && (change == recap.totals.mmrChangeByPlaylist.end() || change->second == 0)) continue;
        RecapModeRow row;
        row.name = MmrLabel(StringToMmrCategory(key));
        if (games != recap.gamemodes.end()) {
            row.record = FormatRecord(games->second.wins, games->second.losses);
            const int gamesPlayed = games->second.wins + games->second.losses;
            if (gamesPlayed > 0) row.win_width = Percent(static_cast<float>(games->second.wins) / static_cast<float>(gamesPlayed));
        } else {
            row.record = DisplayText::kNoValue;
        }
        if (auto it = recap.totals.mmrChangeByPlaylist.find(key); it != recap.totals.mmrChangeByPlaylist.end()) {
            row.mmr = PlaylistChange(recap.totals, key, it->second);
            row.tone = Tone(it->second);
        } else {
            row.mmr = DisplayText::kNoValue;
        }
        rows.push_back(std::move(row));
    }
    return rows;
}

void InsightsView::SetRecap(const SessionRecap& recap, bool currentSession) {
    m_review.SetSession(recap, currentSession);
    m_displayedRecap = recap;
    m_displayedIsLive = currentSession;
    if (currentSession) {
        m_liveRecap = recap;
    }

    const auto& totals = recap.totals;
    const int games = totals.wins + totals.losses;
    const bool unknownMmr = !recap.HasKnownMmrChange() && (totals.rating || totals.totalMmrChange == 0 || (!currentSession && recap.source == "backfill"));
    const int mmr = recap.HasKnownMmrChange() ? recap.NetMmrChange() : static_cast<int>(std::lround(totals.totalMmrChange));

    if (currentSession) {
        m_recapTitle = "Current session";
        m_recapDate = LocalDate(static_cast<int64_t>(std::time(nullptr)));
    } else if (m_viewingArchivedSession && recap.endedAtUnix > 0) {
        m_recapTitle = "Session recap · " + ShortDate(recap.endedAtUnix);
        if (recap.startedAtUnix > 0 && recap.startedAtUnix < recap.endedAtUnix) {
            m_recapDate = FormatTimeRange(recap.startedAtUnix, recap.endedAtUnix) + " · Ended " + LocalDate(recap.endedAtUnix);
        } else {
            m_recapDate = "Ended " + LocalDate(recap.endedAtUnix);
        }
    } else {
        m_recapTitle = !m_endedRecap.valid && recap.id > 0 ? "My last session" : "Session recap";
        m_recapDate = recap.endedAtUnix > 0 ? "Ended " + LocalDate(recap.endedAtUnix) : "Saved session";
    }

    m_recapWins = std::to_string(totals.wins);
    m_recapLosses = std::to_string(totals.losses);
    m_recapRate = games > 0 ? Percent(static_cast<float>(totals.wins) / static_cast<float>(games)) : DisplayText::kNoValue;
    m_recapGames = std::to_string(games) + (games == 1 ? " game" : " games");
    if (recap.gamemodes.size() == 1 && recap.gamemodes.contains("casual")) {
        m_recapMmrLabel = "Casual MMR change";
        const auto change = totals.mmrChangeByPlaylist.find("casual");
        const bool known = change != totals.mmrChangeByPlaylist.end();
        m_recapMmr = known ? PlaylistChange(totals, "casual", change->second) : DisplayText::kNoValue;
        m_recapNet = known ? change->second : 0;
    } else {
        m_recapMmr = unknownMmr ? Rml::String(DisplayText::kNoValue) : Rml::String(SignedNumber(mmr));
        m_recapMmrLabel = recap.gamemodes.size() > 1 ? "Ranked MMR change" : "MMR change";
        if (const auto coverage = MmrCoverage(recap); !coverage.empty()) m_recapMmrLabel += " · " + coverage;
        m_recapNet = unknownMmr ? 0 : mmr;
    }
    m_recapMmrTone = Tone(m_recapNet);
    m_recapMmrTooltip = m_recapMmr != DisplayText::kNoValue && recap.ratingIncludesLegacy ? kLegacyRatingTooltip : "";
    m_recapHasGames = games > 0;
    const auto stat = [&](const char* label, const char* field, int value) {
        const bool unknown = !recap.HasKnownOrdinary(field);
        return RecapStatRow{label, unknown ? DisplayText::kNoValue : std::to_string(value), unknown};
    };
    const bool participationUnknown = !recap.HasKnownOrdinary("teamGoals") || !recap.HasKnownOrdinary("goalParticipations");
    const std::string participation = participationUnknown ? DisplayText::kNoValue : totals.teamGoals > 0 ? Percent(static_cast<float>(totals.goalParticipations) / static_cast<float>(totals.teamGoals))
                                                                                                          : DisplayText::kNoValue;
    m_recapStats = {
        stat("Goals", "goals", totals.goals),
        stat("Assists", "assists", totals.assists),
        stat("Saves", "saves", totals.saves),
        stat("Shots", "shots", totals.shots),
        stat("Demos", "demos", totals.demos),
        {"Goal participation", participation, participationUnknown},
    };
    m_recapModes = BuildRecapModes(recap);

    // Check if session matches have analytics + car telemetry
    float totalBpm = 0.0f;
    float totalSupersonicShare = 0.0f;
    int totalHits = 0;
    int telemetryMatchesCount = 0;
    int sessionGames = 0;

    for (const auto& m : m_analyticsMatchesSource) {
        if (sessionGames == games) break;
        bool inSession = false;
        if (currentSession) {
            inSession = recap.startedAtUnix == 0 || m.timestampUnix >= recap.startedAtUnix - 60;
        } else {
            inSession = (recap.startedAtUnix > 0 && recap.endedAtUnix > 0 &&
                         m.timestampUnix >= recap.startedAtUnix - 60 && m.timestampUnix <= recap.endedAtUnix + 300);
        }
        if (!inSession) continue;
        ++sessionGames;
        if (!m.analytics) continue;
        const auto* player = m.analytics->FindPlayer(m_analyticsPrimaryId);
        if (!player || !player->car || player->car->sampledSeconds <= 0) continue;
        totalBpm += player->car->BoostPerMinute();
        totalSupersonicShare += player->car->Share(player->car->supersonicSeconds);
        totalHits += player->hits;
        ++telemetryMatchesCount;
    }

    m_recapTelemetrySample = telemetryMatchesCount > 0 && telemetryMatchesCount < games
                                 ? std::format("Measured in {} of {} games", telemetryMatchesCount, games)
                                 : "";
    if (telemetryMatchesCount > 0) {
        m_recapHasTelemetry = true;
        m_recapBpm = std::to_string(static_cast<int>(std::lround(totalBpm / static_cast<float>(telemetryMatchesCount))));
        m_recapSupersonic = std::to_string(static_cast<int>(std::lround((totalSupersonicShare / static_cast<float>(telemetryMatchesCount)) * 100.0f))) + "%";
        m_recapHits = std::to_string(totalHits);
    } else {
        m_recapHasTelemetry = false;
        m_recapBpm.clear();
        m_recapSupersonic.clear();
        m_recapHits.clear();
    }

    RebuildComparison();
    for (const char* name : {"recap_title", "recap_date", "recap_wins", "recap_losses", "recap_rate", "recap_mmr",
                             "recap_mmr_label", "recap_mmr_tooltip", "recap_mmr_tone", "recap_has_games", "recap_is_live", "recap_stats", "recap_modes", "recap_games",
                             "recap_has_telemetry", "recap_telemetry_sample", "recap_bpm", "recap_supersonic", "recap_hits"})
        Dirty(name);
}

void InsightsView::SetRecapProgress(double progress) {
    const bool counting = progress < 1.0 && m_recapHasGames;
    if (m_recapCounting != counting) {
        m_recapCounting = counting;
        Dirty("recap_counting");
    }
    if (!counting) return;

    const auto& totals = m_displayedRecap.totals;
    const auto update = [this](int& value, int next, const char* name) {
        if (value == next) return;
        value = next;
        Dirty(name);
    };
    const auto count = [progress](double target) { return static_cast<int>(std::lround(target * progress)); };
    update(m_countWins, count(totals.wins), "recap_count_wins");
    update(m_countLosses, count(totals.losses), "recap_count_losses");
    update(m_countRate, count(100.0 * totals.wins / m_displayedRecap.Games()), "recap_count_rate");

    auto mmr = m_recapNet ? SignedNumber(count(m_recapNet)) : m_recapMmr;
    // A partial casual rating includes its confirmation count in the value.
    if (const auto suffix = m_recapMmr.find(' '); m_recapNet && suffix != Rml::String::npos)
        mmr.append(m_recapMmr, suffix);
    if (m_countMmr != mmr) {
        m_countMmr = std::move(mmr);
        Dirty("recap_count_mmr");
    }
}

void InsightsView::SetLiveAndEndedSession(const SessionRecap& liveRecap, const SessionRecap& endedRecap, bool preferEnded) {
    const bool corrected = SameArchivedSession(m_endedRecap, endedRecap) && m_endedRecap.totals != endedRecap.totals;
    m_liveRecap = liveRecap;
    m_endedRecap = endedRecap;
    if (corrected) {
        for (auto& saved : m_sessionsSource) {
            if (!SameArchivedSession(saved, endedRecap)) continue;
            const auto id = saved.id;
            saved = endedRecap;
            saved.id = id;
            break;
        }
    }
    if (m_viewingArchivedSession) {
        RebuildSessions();
        if (corrected && SameArchivedSession(m_displayedRecap, endedRecap))
            RefreshDisplayedSession();
        else
            RebuildComparison();
        return;
    }

    m_displayedIsLive = !preferEnded || !endedRecap.valid;
    RebuildSessions(m_displayedIsLive ? nullptr : &endedRecap);
    if (m_displayedIsLive)
        RefreshDisplayedSession();
    else if (m_selectedSessionIndex < m_allSessions.size() &&
             SameArchivedSession(endedRecap, m_allSessions[m_selectedSessionIndex]))
        SetRecap(m_allSessions[m_selectedSessionIndex], false);
    else
        SetRecap(endedRecap, false);
}

void InsightsView::ClearArchivedSelection() {
    m_viewingArchivedSession = false;
    m_selectedSessionIndex = 0;
    m_recapComparing = false;
    Dirty("recap_comparing");
}

std::vector<TrendSection> InsightsView::BuildTrendSections(const TrendsReport& report, const GapReport& gap,
                                                           const Playstyle::AnalyticsTrendsReport& analyticsTrends) {
    if (!report.games && !gap.games && !analyticsTrends.overall.games && !analyticsTrends.overtimeGames.games && !analyticsTrends.totalKickoffs) return {};
    std::vector<TrendSection> sections;
    const float overall = report.games > 0 ? report.WinRate() : gap.WinRate();
    if (report.games > 0) {
        sections.push_back(MakeSection("BY PLAYLIST", report.byPlaylist, overall));
        sections.push_back(MakeSection("TIME OF DAY", report.byTimeOfDay, overall));
        sections.push_back(MakeSection("GAMES INTO A SITTING", report.bySessionGame, overall));
        sections.push_back(MakeSection("AFTER THE PREVIOUS GAME", report.afterStreak, overall));
        if (report.afterTwoPlusLosses.games < Insights::kTiltMinimumGames)
            sections.back().subtitle = std::format("Break suggestions need {} games after two or more losses in a row. You have {}.",
                                                   Insights::kTiltMinimumGames, report.afterTwoPlusLosses.games);
    }

    const float gapOverall = gap.games > 0 ? gap.WinRate() : overall;
    TrendSection lobbySection;
    lobbySection.title = "LOBBY STRENGTH";
    lobbySection.subtitle = std::format("Each MMR group needs {} games for a rate and {} for a callout. Callouts require a 95% interval that excludes 50%.",
                                        Insights::kGapMinimumBucketGames, Insights::kGapCalloutMinimumGames);
    if (gap.estimatedGames)
        lobbySection.subtitle += std::format(" Your MMR was an estimate in {} of {} games.", gap.estimatedGames, gap.games);
    lobbySection.tooltip = "Opponent MMR minus team MMR, using complete lobbies. Ratings may come from before or after the match.";
    if (gap.games == 0) {
        lobbySection.rows.push_back({"Need MMR for both full teams", DisplayText::kNoValue, "0 games"});
    } else {
        for (const auto& bucket : gap.buckets)
            lobbySection.rows.push_back(MakeTrendRow(bucket, gapOverall, Insights::kGapMinimumBucketGames));
        if (gap.carryGames > 0)
            lobbySection.rows.push_back(MakeTrendRow(gap.carryHigher, gapOverall, Insights::kGapMinimumBucketGames));
    }
    sections.push_back(std::move(lobbySection));
    const float filteredRate = analyticsTrends.overall.games ? analyticsTrends.overall.WinRate() : overall;

    // Clutch & game state
    const bool hasClutch = analyticsTrends.overtimeGames.games > 0 ||
                           analyticsTrends.oneGoalGames.games > 0 ||
                           analyticsTrends.scoredFirst.games > 0 ||
                           analyticsTrends.concededFirst.games > 0 ||
                           analyticsTrends.comebacks.games > 0 ||
                           analyticsTrends.blownLeads.games > 0 ||
                           analyticsTrends.lateRegulationWinners > 0;
    if (hasClutch) {
        TrendSection clutch;
        clutch.title = "CLUTCH & GAME STATE";
        clutch.subtitle = "Comebacks count wins after trailing. Blown leads count losses after leading.";
        for (const auto* bucket : {&analyticsTrends.overtimeGames, &analyticsTrends.oneGoalGames,
                                   &analyticsTrends.scoredFirst, &analyticsTrends.concededFirst})
            if (bucket->games) clutch.rows.push_back(MakeTrendRow(*bucket, filteredRate));
        for (const auto* bucket : {&analyticsTrends.comebacks, &analyticsTrends.blownLeads}) {
            if (!bucket->games) continue;
            auto& row = clutch.rows.emplace_back(MakeTrendRow(*bucket, filteredRate));
            row.games = std::format("{} of {}", bucket->wins, bucket->games);
            row.tone = 0;
        }
        if (analyticsTrends.lateRegulationWinners)
            clutch.rows.push_back({"Winning goals in the final 30s", std::to_string(analyticsTrends.lateRegulationWinners), "total"});
        sections.push_back(std::move(clutch));
    }

    // Arenas
    if (analyticsTrends.busiestArenaGames || !analyticsTrends.byArena.empty()) {
        TrendSection arenaSection;
        arenaSection.title = "ARENAS";
        arenaSection.subtitle = std::format("Win rates appear after {} games on the same field.", Playstyle::AnalyticsTrendsReport::MinArenaGames);
        if (analyticsTrends.byArena.empty())
            arenaSection.subtitle += std::format(" Most played so far: {}.", analyticsTrends.busiestArenaGames);
        for (const auto& arena : analyticsTrends.byArena)
            arenaSection.rows.push_back(MakeTrendRow(arena, filteredRate));
        sections.push_back(std::move(arenaSection));
    }

    // Kickoffs
    if (analyticsTrends.totalKickoffs > 0) {
        TrendSection kickoffSection;
        kickoffSection.title = "KICKOFFS";
        kickoffSection.subtitle = std::format("{} kickoff{} in {} game{}. Rates weigh each measured game equally.",
                                              analyticsTrends.totalKickoffs, analyticsTrends.totalKickoffs == 1 ? "" : "s",
                                              analyticsTrends.kickoffGames, analyticsTrends.kickoffGames == 1 ? "" : "s");
        kickoffSection.tooltip = "First touch counts anyone on your team. Possession uses the last known touch at 3 seconds. Goals count within 10 seconds.";
        const auto addRate = [&](const char* label, const Playstyle::KickoffRate& data) {
            auto& row = kickoffSection.rows.emplace_back();
            row.label = label;
            if (!data.games) {
                row.rate = DisplayText::kNoValue;
                row.games = "Unknown";
                return;
            }
            row.rate = row.width = Percent(static_cast<float>(data.rate));
            row.interval = std::format("{} kickoff{}", data.attempts, data.attempts == 1 ? "" : "s");
            row.games = std::format("{} game{}", data.games, data.games == 1 ? "" : "s");
        };
        addRate("Team first touch", analyticsTrends.teamFirstTouch);
        addRate("Team possession at 3 s", analyticsTrends.teamPossession);
        const auto addGoals = [&](const char* label, float perGame, int total) {
            kickoffSection.rows.push_back({label, std::format("{:.2f} / game", perGame), std::format("{} total", total)});
        };
        addGoals("Kickoff goals (for)", analyticsTrends.goalsAfterKickoffForPerGame, analyticsTrends.totalKickoffGoalsFor);
        addGoals("Kickoff goals (against)", analyticsTrends.goalsAfterKickoffAgainstPerGame, analyticsTrends.totalKickoffGoalsAgainst);
        sections.push_back(std::move(kickoffSection));
    }

    // Match length
    const bool hasLength = analyticsTrends.regulationGames.games > 0 ||
                           analyticsTrends.overtimeLengthGames.games > 0 ||
                           analyticsTrends.endedEarlyGames.games > 0;
    if (hasLength) {
        TrendSection lengthSection;
        lengthSection.title = "MATCH LENGTH";
        lengthSection.subtitle = "Win rate by game conclusion";
        lengthSection.tooltip = "Outcomes in full regulation games, overtime, or early finishes (forfeits).";
        for (const auto* bucket : {&analyticsTrends.regulationGames, &analyticsTrends.overtimeLengthGames, &analyticsTrends.endedEarlyGames})
            if (bucket->games) lengthSection.rows.push_back(MakeTrendRow(*bucket, filteredRate));
        sections.push_back(std::move(lengthSection));
    }

    return sections;
}

void InsightsView::SetHistory(const std::string& primaryId, bool loaded, const std::vector<PersonRecord>& people,
                              const std::vector<MatchOutcome>& outcomes, const std::vector<MatchMmrContext>& mmrContext,
                              const std::vector<SessionRecap>& sessions,
                              const std::vector<AnalyticsMatchRow>& analyticsMatches) {
    if (primaryId != m_analyticsPrimaryId) {
        m_hideSeasonNames = m_hideRecapNames = true;
        Dirty("hide_season_names");
        Dirty("hide_recap_names");
    }
    m_hasAccount = !primaryId.empty();
    m_historyLoaded = loaded;
    m_peopleSource = people;
    m_outcomesSource = outcomes;
    m_mmrContextSource = mmrContext;
    m_sessionsSource = sessions;
    m_analyticsPrimaryId = primaryId;
    m_analyticsMatchesSource = analyticsMatches;
    RebuildPeople();
    RebuildTrends();
    RebuildPlaystyle();
    RebuildSessions();
    RefreshDisplayedSession();
}

void InsightsView::SetSessions(const std::vector<SessionRecap>& sessions) {
    m_sessionsSource = sessions;
    m_historyLoaded = true;
    m_hasAccount = true;
    RebuildSessions();
    RefreshDisplayedSession();
}

void InsightsView::RefreshDisplayedSession() {
    // An automatic selection follows the first game of the new session; a manual one stays pinned.
    if (!m_viewingArchivedSession && !m_endedRecap.valid && !m_liveRecap.Games() && !m_liveRecap.account.empty() &&
        !m_allSessions.empty() && m_allSessions.front().account == m_liveRecap.account) {
        SetRecap(m_allSessions.front(), false);
    } else if (!m_displayedIsLive && m_selectedSessionIndex < m_allSessions.size() &&
               SameArchivedSession(m_displayedRecap, m_allSessions[m_selectedSessionIndex])) {
        SetRecap(m_allSessions[m_selectedSessionIndex], false);
    } else {
        if (!m_displayedIsLive) ClearArchivedSelection();
        SetRecap(m_liveRecap, true);
    }
}

bool InsightsView::OpenSession(size_t index) {
    if (index >= m_allSessions.size()) return false;
    m_selectedSessionIndex = index;
    const SessionRecap& selected = m_allSessions[index];
    const bool isLive = (selected.source == "live_active");
    m_viewingArchivedSession = !isLive;
    SetRecap(selected, isLive);
    RebuildSessions();
    SetTab(Tab::Recap);
    return true;
}

bool InsightsView::OpenSessionById(int64_t id) {
    for (size_t i = 0; i < m_allSessions.size(); ++i) {
        if (m_allSessions[i].id == id && m_allSessions[i].source != "live_active") {
            return OpenSession(i);
        }
    }
    return false;
}

bool InsightsView::StepSession(int delta) {
    if (m_allSessions.empty() || delta == 0) return false;
    const int next = static_cast<int>(m_selectedSessionIndex) + delta;
    if (next < 0 || static_cast<size_t>(next) >= m_allSessions.size()) return false;
    return OpenSession(static_cast<size_t>(next));
}

void InsightsView::ToggleCompareWithPrevious() {
    if (!m_recapCanCompare) return;
    m_recapComparing = !m_recapComparing;
    Dirty("recap_comparing");
}

void InsightsView::LoadMoreSessions() {
    m_sessionsVisibleLimit += kSessionsPageSize;
    RebuildSessions();
}

void InsightsView::RebuildSessions(const SessionRecap* selection) {
    m_allSessions.clear();
    if (m_liveRecap.valid && m_liveRecap.Games() > 0) {
        SessionRecap liveCopy = m_liveRecap;
        liveCopy.source = "live_active";
        liveCopy.id = 0;
        m_allSessions.push_back(std::move(liveCopy));
    }
    if (m_endedRecap.valid && m_endedRecap.Games() > 0) {
        const bool alreadyInDb = std::any_of(m_sessionsSource.begin(), m_sessionsSource.end(), [&](const SessionRecap& s) {
            return SameArchivedSession(s, m_endedRecap);
        });
        if (!alreadyInDb) {
            m_allSessions.push_back(m_endedRecap);
        }
    }
    for (const auto& s : m_sessionsSource) {
        if (s.Games() <= 0) continue;
        m_allSessions.push_back(s);
    }

    if (m_viewingArchivedSession || (!m_displayedIsLive && m_endedRecap.valid)) {
        const auto& target = selection ? *selection : m_displayedRecap;
        const auto selected = std::find_if(m_allSessions.begin(), m_allSessions.end(), [&](const SessionRecap& s) {
            return SameArchivedSession(target, s);
        });
        m_selectedSessionIndex = selected == m_allSessions.end() ? 0 : static_cast<size_t>(selected - m_allSessions.begin());
    } else {
        m_selectedSessionIndex = 0;
    }

    std::vector<size_t> mmrRankedIndices;
    for (size_t i = 0; i < m_allSessions.size(); ++i) {
        if (m_allSessions[i].source != "live_active" && ComparableMmr(m_allSessions[i])) {
            mmrRankedIndices.push_back(i);
        }
    }

    std::vector<std::pair<Rml::String, Rml::String>> badges(m_allSessions.size());
    for (size_t i = 0; i < m_allSessions.size(); ++i) {
        if (m_allSessions[i].source == "live_active") {
            badges[i] = {"Live", "live"};
        }
    }
    if (mmrRankedIndices.size() >= kMinSessionsForMmrBadge) {
        std::stable_sort(mmrRankedIndices.begin(), mmrRankedIndices.end(), [&](size_t a, size_t b) {
            const int mmrA = m_allSessions[a].NetMmrChange();
            const int mmrB = m_allSessions[b].NetMmrChange();
            if (mmrA != mmrB) return mmrA > mmrB;
            return m_allSessions[a].Games() > m_allSessions[b].Games();
        });
        const size_t bandCount = std::max<size_t>(1, mmrRankedIndices.size() / 10);
        for (size_t k = 0; k < bandCount && k < mmrRankedIndices.size(); ++k) {
            const size_t topIdx = mmrRankedIndices[k];
            if (m_allSessions[topIdx].NetMmrChange() > 0) {
                badges[topIdx] = {"Best", "best"};
            }
        }
        for (size_t k = 0; k < bandCount && k < mmrRankedIndices.size(); ++k) {
            const size_t botIdx = mmrRankedIndices[mmrRankedIndices.size() - 1 - k];
            if (m_allSessions[botIdx].NetMmrChange() < 0 && badges[botIdx].first.empty()) {
                badges[botIdx] = {"Worst", "worst"};
            }
        }
    }

    m_sessions.clear();
    const size_t visibleCount = std::min(m_allSessions.size(), m_sessionsVisibleLimit);
    m_sessions.reserve(visibleCount);
    for (size_t i = 0; i < visibleCount; ++i) {
        const SessionRecap& s = m_allSessions[i];
        const int games = s.Games();
        SessionRow row;
        row.index = static_cast<int>(i);
        row.is_live = (s.source == "live_active");
        row.selected = (i == m_selectedSessionIndex);
        row.session_id = row.is_live ? Rml::String("live") : Rml::String(std::to_string(s.id));
        if (row.is_live) {
            row.date = "Live";
            row.time_range = s.startedAtUnix > 0 ? ("Started " + LocalTimeHm(s.startedAtUnix)) : "In progress";
        } else {
            const int64_t refTs = s.endedAtUnix > 0 ? s.endedAtUnix : s.startedAtUnix;
            row.date = refTs > 0 ? ShortDate(refTs) : "Saved session";
            row.time_range = FormatTimeRange(s.startedAtUnix, s.endedAtUnix);
        }
        row.games = std::to_string(games) + (games == 1 ? " game" : " games");
        row.record = FormatRecord(s.totals.wins, s.totals.losses);
        const float rate = games > 0 ? static_cast<float>(s.totals.wins) / static_cast<float>(games) : 0.0f;
        row.rate = games > 0 ? Percent(rate) : DisplayText::kNoValue;
        row.win_width = games > 0 ? row.rate : "0%";
        row.badge = badges[i].first;
        row.badge_kind = badges[i].second;

        row.mmr_coverage = MmrCoverage(s);
        if (s.HasKnownMmrChange()) {
            const int net = s.NetMmrChange();
            row.mmr = SignedNumber(net);
            if (s.ratingIncludesLegacy) row.mmr_tooltip = kLegacyRatingTooltip;
            row.mmr_tone = Tone(net);
        } else {
            row.mmr = DisplayText::kNoValue;
            row.mmr_tone = 0;
        }
        if (s.HasKnownMmrChange() || s.totals.rating) {
            for (const auto& [playlist, delta] : s.totals.mmrChangeByPlaylist) {
                SessionPlaylistMmr pm;
                pm.playlist = MmrLabel(StringToMmrCategory(playlist));
                pm.mmr = PlaylistChange(s.totals, playlist, delta);
                pm.label = pm.playlist + " " + pm.mmr;
                pm.tone = Tone(delta);
                row.playlist_mmrs.push_back(std::move(pm));
            }
        }
        m_sessions.push_back(std::move(row));
    }

    m_sessionsHasMore = m_allSessions.size() > m_sessions.size();
    m_sessionsEmpty = !m_hasAccount      ? "Play a match so OmniStats can identify your account."
                      : !m_historyLoaded ? "Loading your session history..."
                                         : "No saved sessions yet. Completed sessions appear here.";
    Dirty("sessions");
    Dirty("sessions_empty");
    Dirty("sessions_has_more");
}

void InsightsView::RebuildComparison() {
    m_recapCanStep = m_allSessions.size() > 1;
    m_recapCanPrev = m_recapCanStep && m_selectedSessionIndex > 0;
    m_recapCanNext = m_recapCanStep && (m_selectedSessionIndex + 1 < m_allSessions.size());
    m_recapStepLabel = m_recapCanStep
                           ? (std::to_string(m_selectedSessionIndex + 1) + " / " + std::to_string(m_allSessions.size()))
                           : "";

    m_recapCompareRows.clear();
    m_recapCompareTitle.clear();
    const size_t prevIndex = m_selectedSessionIndex + 1;
    m_recapCanCompare = prevIndex < m_allSessions.size() && m_displayedRecap.Games() > 0;
    if (!m_recapCanCompare) {
        m_recapComparing = false;
    } else {
        const SessionRecap& cur = m_displayedRecap;
        const SessionRecap& prev = m_allSessions[prevIndex];
        const int64_t prevTs = prev.endedAtUnix > 0 ? prev.endedAtUnix : prev.startedAtUnix;
        m_recapCompareTitle = prevTs > 0 ? ("Compared with " + ShortDate(prevTs)) : "Compared with previous session";

        const int curGames = cur.Games();
        const int prevGames = prev.Games();
        const int curRatePct = curGames > 0 ? static_cast<int>(std::lround(100.0f * cur.totals.wins / curGames)) : 0;
        const int prevRatePct = prevGames > 0 ? static_cast<int>(std::lround(100.0f * prev.totals.wins / prevGames)) : 0;
        const auto compare = [&](const char* label, int a, int b, bool aKnown, bool bKnown, const char* suffix = "") {
            const bool known = aKnown && bKnown;
            m_recapCompareRows.push_back({
                label,
                aKnown ? std::to_string(a) + suffix : DisplayText::kNoValue,
                bKnown ? std::to_string(b) + suffix : DisplayText::kNoValue,
                known ? SignedNumber(a - b) + suffix : DisplayText::kNoValue,
                known ? Tone(a - b) : 0,
                !aKnown,
                !bKnown,
            });
            if (known) ComparisonBars(m_recapCompareRows.back(), a, b, *suffix == '%');
        };
        compare("Games", curGames, prevGames, true, true);
        compare("Wins", cur.totals.wins, prev.totals.wins, true, true);
        compare("Win rate", curRatePct, prevRatePct, true, true, "%");
        const bool comparable = ComparableMmr(cur) && ComparableMmr(prev);
        const int mmrDelta = comparable ? cur.NetMmrChange() - prev.NetMmrChange() : 0;
        m_recapCompareRows.push_back({
            .label = "Net MMR",
            .current_val = cur.HasKnownMmrChange() ? SignedNumber(cur.NetMmrChange()) : DisplayText::kNoValue,
            .previous_val = prev.HasKnownMmrChange() ? SignedNumber(prev.NetMmrChange()) : DisplayText::kNoValue,
            .delta = comparable ? SignedNumber(mmrDelta) : DisplayText::kNoValue,
            .tone = Tone(mmrDelta),
            .current_coverage = MmrCoverage(cur),
            .previous_coverage = MmrCoverage(prev),
            .diverging = comparable,
        });
        if (comparable) ComparisonBars(m_recapCompareRows.back(), cur.NetMmrChange(), prev.NetMmrChange());
        compare("Goals", cur.totals.goals, prev.totals.goals, cur.HasKnownOrdinary("goals"), prev.HasKnownOrdinary("goals"));
        compare("Saves", cur.totals.saves, prev.totals.saves, cur.HasKnownOrdinary("saves"), prev.HasKnownOrdinary("saves"));
    }

    for (const char* name : {"recap_can_step", "recap_can_prev", "recap_can_next", "recap_step_label",
                             "recap_can_compare", "recap_comparing", "recap_compare_title", "recap_compare_rows"})
        Dirty(name);
}

void InsightsView::RebuildTrends() {
    const TrendsReport report = Insights::ComputeTrends(m_outcomesSource);
    const GapReport gap = Insights::ComputeGapTrends(m_mmrContextSource, m_trendPlaylistFilter);
    const Playstyle::AnalyticsTrendsReport analyticsTrends =
        Playstyle::ComputeAnalyticsTrends(m_analyticsMatchesSource, m_trendPlaylistFilter);
    m_trendSections = BuildTrendSections(report, gap, analyticsTrends);
    m_tiltMessage = report.tiltWarning;
    m_gapCallout = gap.callout;
    m_subtitle.clear();
    if (report.games > 0)
        m_subtitle = std::format("{} game{} over {} sitting{} · {} won overall", report.games, report.games == 1 ? "" : "s",
                                 report.sessions, report.sessions == 1 ? "" : "s", Percent(report.WinRate()));
    m_trendsSummary = report.games > 0 ? "Filters Lobby strength and the sections below it." : "";
    m_trendsEmpty = !m_hasAccount      ? "Play a match so OmniStats can identify your account."
                    : !m_historyLoaded ? "Loading your match history..."
                                       : "No saved matches yet. Trends show up once you have played a few games.";
    for (const char* name : {"trend_sections", "tilt_message", "gap_callout", "trends_summary", "trends_empty", "subtitle"})
        Dirty(name);
}

void InsightsView::SetImperialUnits(bool imperial) {
    if (std::exchange(m_imperialUnits, imperial) == imperial) return;
    RebuildPlaystyle();
    m_pro.SetImperialUnits(imperial);
}

void InsightsView::RebuildPlaystyle() {
    const Playstyle::PlaystyleReport report =
        Playstyle::ComputePlaystyle(m_analyticsMatchesSource, m_analyticsPrimaryId, m_trendPlaylistFilter, m_imperialUnits);

    m_playstyleHasData = report.totalMatchesWithTelemetry > 0;
    m_playstyleSampleSummary = report.sampleSummary;
    m_playstyleEmpty = !m_hasAccount      ? "Play a match so OmniStats can identify your account."
                       : !m_historyLoaded ? "Loading your match history..."
                                          : report.emptyMessage;
    m_playstyleRecentLabel = report.recentFormSubtitle;

    m_playstyleRecentForm.clear();
    for (const auto& r : report.recentForm) {
        m_playstyleRecentForm.push_back({r.label, r.recentVal, r.previousVal, r.delta, r.tone});
    }

    m_playstyleMetrics.clear();
    for (const auto& m : report.metrics) {
        auto& row = m_playstyleMetrics.emplace_back(PlaystyleMetricRow{m.label, m.formattedValue, m.category});
        if (m.games < report.totalMatchesWithTelemetry)
            row.label += std::format(" · {} game{}", m.games, m.games == 1 ? "" : "s");
    }

    m_playstyleSplitsEmpty = report.splitsEmptyMessage;
    m_playstyleSplits.clear();
    for (const auto& s : report.topSplits) {
        m_playstyleSplits.push_back({s.sentence, s.effectLabel});
    }

    for (const char* name : {"playstyle_has_data", "playstyle_sample_summary", "playstyle_empty",
                             "playstyle_recent_label", "playstyle_recent_form", "playstyle_metrics",
                             "playstyle_splits_empty", "playstyle_splits"})
        Dirty(name);
}

void InsightsView::RebuildPeople() {
    m_people.clear();
    const bool teammates = m_peopleFilter == Insights::PeopleFilter::Teammates;
    for (const auto& person : Insights::RankPeople(m_peopleSource, m_peopleFilter, kPeopleLimit)) {
        const int wins = teammates ? person.winsWith : person.winsAgainst;
        const int losses = teammates ? person.lossesWith : person.lossesAgainst;
        const int games = wins + losses;
        PersonRow row;
        row.name = person.name.empty() ? person.primaryId : person.name;
        row.platform = PlatformFor(person.primaryId);
        row.games = std::to_string(games);
        row.record = FormatRecord(wins, losses);
        const float rate = static_cast<float>(wins) / static_cast<float>(games);
        row.rate = Percent(rate);
        const auto ci = Insights::WilsonInterval(wins, games);
        row.interval = IntervalLabel(ci);
        row.tone = ci.low > 0.5 ? 1 : ci.high < 0.5 ? -1
                                                    : 0;
        row.last_seen = FormatClock(person.lastSeenUnix);
        const int otherWins = teammates ? person.winsAgainst : person.winsWith;
        const int otherLosses = teammates ? person.lossesAgainst : person.lossesWith;
        row.other_record = otherWins + otherLosses > 0 ? FormatRecord(otherWins, otherLosses) : DisplayText::kNoValue;
        row.encounter = EncounterSummary(person);
        row.primary_id = person.primaryId;
        if (m_notesLoaded) {
            if (const auto identity = PlayerNotes::IdentityFromPrimaryId(person.primaryId)) {
                row.can_note = true;
                row.has_note = m_notedKeys.count(identity->Key()) > 0;
            }
        }
        m_people.push_back(std::move(row));
    }
    m_peopleOtherLabel = teammates ? "Vs" : "With";
    m_peopleEmpty = !m_hasAccount      ? "Play a match so OmniStats can identify your account."
                    : !m_historyLoaded ? "Loading your match history..."
                    : teammates        ? "No saved games with teammates yet."
                                       : "No saved games against opponents yet.";
    Dirty("people");
    Dirty("people_empty");
    Dirty("people_other_label");
}
