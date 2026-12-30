#pragma once

// Data model behind resources/rml/insights.rml: the session recap card, the
// People list, and the Trends breakdown. The controller feeds it raw session
// and database data; this class formats rows and marks bound variables dirty.

#include <RmlUi/Core/DataModelHandle.h>
#include <RmlUi/Core/Types.h>

#include <string>
#include <unordered_set>
#include <vector>

#include "core/game/Insights.hpp"
#include "core/game/PlaystyleInsights.hpp"
#include "core/accounts/TrackedAccounts.hpp"
#include "database/DatabaseTypes.hpp"
#include "ui/rml/views/ProInsightsView.hpp"
#include "ui/rml/views/RecapReview.hpp"

namespace Rml {
    class Context;
}

struct RecapStatRow {
    Rml::String label;
    Rml::String value;
    bool unknown = false;
};

struct RecapModeRow {
    Rml::String name;
    Rml::String record;
    Rml::String mmr;
    Rml::String win_width;
    int tone = 0;
};

struct PersonRow {
    Rml::String name;
    Rml::String platform;
    Rml::String games;
    Rml::String record;
    Rml::String rate, interval;
    Rml::String last_seen;
    int tone = 0;
    // The record in the relationship the active tab does not list, e.g. "4-2".
    Rml::String other_record;
    Rml::String encounter;
    Rml::String primary_id;
    bool can_note = false;
    bool has_note = false;
};

struct TrendRow {
    Rml::String label;
    Rml::String rate;
    Rml::String games;
    Rml::String width;
    int tone = 0;
    Rml::String interval;
};

struct TrendSection {
    Rml::String title;
    Rml::String subtitle;
    Rml::String tooltip;
    std::vector<TrendRow> rows;
};

struct TrendPlaylistOption {
    Rml::String id;
    Rml::String label;
};
struct SessionPlaylistMmr {
    Rml::String playlist;
    Rml::String mmr;
    Rml::String label;
    int tone = 0;
};

struct SessionRow {
    int index = 0;
    Rml::String session_id;
    Rml::String date;
    Rml::String time_range;
    Rml::String games;
    Rml::String record;
    Rml::String rate;
    Rml::String win_width;
    Rml::String mmr;
    Rml::String mmr_tooltip;
    Rml::String mmr_coverage;
    int mmr_tone = 0;
    Rml::String badge;
    Rml::String badge_kind;
    bool is_live = false;
    bool selected = false;
    std::vector<SessionPlaylistMmr> playlist_mmrs;
};

struct RecapCompareRow {
    Rml::String label;
    Rml::String current_val;
    Rml::String previous_val;
    Rml::String delta;
    int tone = 0;
    bool current_unknown = false;
    bool previous_unknown = false;
    Rml::String current_coverage;
    Rml::String previous_coverage;
    Rml::String current_width, previous_width;
    bool diverging = false, current_negative = false, previous_negative = false;
};

struct PlaystyleRecentRow {
    Rml::String label;
    Rml::String recent_val;
    Rml::String previous_val;
    Rml::String delta;
    int tone = 0;
};

struct PlaystyleSplitRow {
    Rml::String sentence;
    Rml::String effect_label;
};

struct PlaystyleMetricRow {
    Rml::String label;
    Rml::String value;
    Rml::String category;
};
struct SeasonPlaylistRow {
    Rml::String name, record, mmr, win_width;
    int games = 0;
    Rml::String mmr_tooltip;
};

struct SeasonPreviousRow {
    int season = 0;
    Rml::String name, dates, games, rate, peak_rank, peak_color, peak_mmr;
};

class InsightsView {
  public:
    enum class Tab { Recap,
                     Sessions,
                     People,
                     Trends,
                     Playstyle,
                     Season,
                     Coach };

    // Must run before insights.rml is loaded.
    bool Create(Rml::Context* context);
    void Reset();

    void SetTab(Tab tab);
    Tab CurrentTab() const {
        return m_tab;
    }
    void SetImperialUnits(bool imperial);
    ProInsightsView& Pro() {
        return m_pro;
    }
    const ProInsightsView& Pro() const {
        return m_pro;
    }
    void SetPeopleFilter(Insights::PeopleFilter filter);
    // Identity keys (PlayerNotes::Identity::Key) that have a stored note.
    void SetNotedPlayers(const std::unordered_set<std::string>& keys, bool loaded);
    void SetTrendPlaylistFilter(const std::string& playlist);
    const std::string& TrendPlaylistFilter() const {
        return m_trendPlaylistFilter;
    }

    // `currentSession` is false for a recap captured when a session ended.
    void SetRecap(const SessionRecap& recap, bool currentSession);
    void SetRecapProgress(double progress);
    void SetLiveAndEndedSession(const SessionRecap& liveRecap, const SessionRecap& endedRecap, bool preferEnded);
    // Full match history for `primaryId`. An empty id means the local account
    // is not known yet.
    void SetHistory(const std::string& primaryId, bool loaded, const std::vector<PersonRecord>& people,
                    const std::vector<MatchOutcome>& outcomes, const std::vector<MatchMmrContext>& mmrContext = {},
                    const std::vector<SessionRecap>& sessions = {},
                    const std::vector<AnalyticsMatchRow>& analyticsMatches = {});
    // selectedSeason 0 shows the season in progress.
    void SetSeason(const std::vector<SeasonSummary>& summaries, const std::optional<TrackedAccounts::SeasonReward>& reward, int64_t now, int selectedSeason = 0);
    int WrappedSeason() const {
        return m_wrappedSeason;
    }
    bool HideSeasonNames() const {
        return m_hideSeasonNames;
    }
    // Match history date filter covering the shown season; empty when none does.
    const Rml::String& SeasonHistoryFilter() const {
        return m_seasonHistoryFilter;
    }
    void SetSessions(const std::vector<SessionRecap>& sessions);
    bool OpenSession(size_t index);
    bool OpenSessionById(int64_t id);
    bool StepSession(int delta);
    void ToggleCompareWithPrevious();
    bool IsComparingWithPrevious() const {
        return m_recapComparing;
    }
    void LoadMoreSessions();
    bool HasMoreSessions() const {
        return m_sessionsHasMore;
    }
    void ClearArchivedSelection();
    bool ViewingArchivedSession() const {
        return m_viewingArchivedSession;
    }

    const SessionRecap& DisplayedRecap() const {
        return m_displayedRecap;
    }
    bool DisplayedIsLive() const {
        return m_displayedIsLive;
    }
    RecapReview& Review() {
        return m_review;
    }
    bool RecapHasGames() const {
        return m_recapHasGames;
    }
    const std::vector<SessionRow>& SessionRows() const {
        return m_sessions;
    }
    const std::vector<RecapCompareRow>& CompareRows() const {
        return m_recapCompareRows;
    }
    const Rml::String& RecapTitle() const {
        return m_recapTitle;
    }
    const Rml::String& RecapDate() const {
        return m_recapDate;
    }
    const Rml::String& RecapMmr() const {
        return m_recapMmr;
    }
    const Rml::String& RecapMmrLabel() const {
        return m_recapMmrLabel;
    }
    size_t SelectedSessionIndex() const {
        return m_selectedSessionIndex;
    }
    static std::vector<TrendSection> BuildTrendSections(const TrendsReport& report, const GapReport& gap = {},
                                                        const Playstyle::AnalyticsTrendsReport& analyticsTrends = {});
    static std::vector<RecapModeRow> BuildRecapModes(const SessionRecap& recap);

  private:
    void RebuildPeople();
    void RebuildTrends();
    void RebuildPlaystyle();
    void RebuildSessions(const SessionRecap* selection = nullptr);
    void RefreshDisplayedSession();
    void RebuildComparison();
    void Dirty(const char* name);

    Rml::DataModelHandle m_handle;
    bool m_bound = false;
    Tab m_tab = Tab::Recap;
    Insights::PeopleFilter m_peopleFilter = Insights::PeopleFilter::Teammates;
    std::vector<PersonRecord> m_peopleSource;
    std::vector<MatchOutcome> m_outcomesSource;
    std::vector<MatchMmrContext> m_mmrContextSource;
    std::vector<SessionRecap> m_sessionsSource;
    std::vector<SessionRecap> m_allSessions;
    SessionRecap m_liveRecap;
    SessionRecap m_endedRecap;
    SessionRecap m_displayedRecap;
    bool m_displayedIsLive = true;
    bool m_viewingArchivedSession = false;
    size_t m_selectedSessionIndex = 0;
    size_t m_sessionsVisibleLimit = 25;
    bool m_historyLoaded = false;
    bool m_hasAccount = false;

    Rml::String m_tabName = "recap";
    Rml::String m_subtitle;

    Rml::String m_recapTitle;
    Rml::String m_recapDate;
    Rml::String m_recapWins;
    Rml::String m_recapLosses;
    Rml::String m_recapRate;
    Rml::String m_recapMmr;
    Rml::String m_recapMmrLabel;
    Rml::String m_recapMmrTooltip;
    Rml::String m_recapGames;
    RecapReview m_review;
    int m_recapMmrTone = 0;
    int m_recapNet = 0;
    bool m_recapCounting = false;
    int m_countWins = 0, m_countLosses = 0, m_countRate = 0;
    Rml::String m_countMmr;
    bool m_recapHasGames = false;
    std::vector<RecapStatRow> m_recapStats;
    std::vector<RecapModeRow> m_recapModes;
    bool m_recapCanStep = false;
    bool m_recapCanPrev = false;
    bool m_recapCanNext = false;
    Rml::String m_recapStepLabel;
    bool m_recapCanCompare = false;
    bool m_recapComparing = false;
    Rml::String m_recapCompareTitle;
    std::vector<RecapCompareRow> m_recapCompareRows;
    bool m_recapHasTelemetry = false;
    Rml::String m_recapTelemetrySample;
    Rml::String m_recapBpm;
    Rml::String m_recapSupersonic;
    Rml::String m_recapHits;

    std::vector<SessionRow> m_sessions;
    Rml::String m_sessionsEmpty;
    bool m_sessionsHasMore = false;

    Rml::String m_peopleFilterName = "teammates";
    std::vector<PersonRow> m_people;
    Rml::String m_peopleEmpty;
    Rml::String m_peopleOtherLabel = "Vs";
    std::unordered_set<std::string> m_notedKeys;
    bool m_notesLoaded = false;

    Rml::String m_tiltMessage;
    Rml::String m_gapCallout;
    Rml::String m_trendPlaylistFilter = "All";
    std::vector<TrendPlaylistOption> m_trendPlaylists;
    Rml::String m_trendsSummary;
    std::vector<TrendSection> m_trendSections;
    Rml::String m_trendsEmpty;

    std::string m_analyticsPrimaryId;
    bool m_imperialUnits = false;
    std::vector<AnalyticsMatchRow> m_analyticsMatchesSource;
    bool m_playstyleHasData = false;
    Rml::String m_playstyleSampleSummary;
    Rml::String m_playstyleEmpty;
    Rml::String m_playstyleRecentLabel;
    std::vector<PlaystyleRecentRow> m_playstyleRecentForm;
    std::vector<PlaystyleMetricRow> m_playstyleMetrics;
    Rml::String m_playstyleSplitsEmpty;
    bool m_seasonAvailable = false;
    bool m_seasonHasGames = false;
    int m_wrappedSeason = 0;
    bool m_hideSeasonNames = true;
    bool m_hideRecapNames = true;
    bool m_seasonViewingPast = false;
    int m_seasonOlder = 0;
    int m_seasonNewer = 0;
    Rml::String m_seasonHistoryFilter;
    bool m_seasonRewardAvailable = false;
    bool m_seasonRewardEarnedAvailable = false;
    Rml::String m_seasonTitle, m_seasonDates, m_seasonCountdown, m_seasonSource, m_seasonProgress;
    Rml::String m_seasonStart, m_seasonEnd, m_seasonPeakRank, m_seasonPeakColor;
    Rml::String m_seasonWins, m_seasonLosses, m_seasonGames, m_seasonRate, m_seasonMmr, m_seasonPeak, m_seasonMmrTooltip;
    Rml::String m_seasonRewardNext, m_seasonRewardWins, m_seasonRewardEarned, m_seasonRewardWidth;
    std::vector<SeasonPlaylistRow> m_seasonPlaylists;
    std::vector<SeasonPreviousRow> m_seasonPrevious;
    std::vector<PlaystyleSplitRow> m_playstyleSplits;
    ProInsightsView m_pro;
};
