#pragma once

#include "core/pro/Entitlement.hpp"
#include "pro/ProEngine.hpp"
#include "pro/ProInputs.hpp"
#include "ui/rml/views/ProFieldMapsView.hpp"
#include "ui/rml/views/ProReplayHabitsView.hpp"
#include "ui/rml/views/ProOverviewView.hpp"

#include <RmlUi/Core/DataModelHandle.h>
#include <RmlUi/Core/Types.h>

#include <array>
#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace Rml {
    class DataModelConstructor;
}

struct ProFindingRow {
    Rml::String headline, detail, practice, kind, recurring, id;
    bool challenge = false;
};

struct ProRoadmapRow {
    Rml::String metric, label, where, split, trend, recurring, practice, comparison;
};

struct ProChallengeRow {
    Rml::String headline, detail, count, progress, status, width, measurements;
    int tone = 0, index = 0;
};

// A recurring problem or the progress on an earlier practice goal.
struct ProCoachNote {
    Rml::String headline, detail, status, practice;
    int tone = 0;
};

struct ProOption {
    Rml::String id, label;
};

struct ProTrendRow {
    Rml::String label, value, width, games, gap;
};

struct ProTrendWeek {
    Rml::String date, rate, possession, zeroBoost, gap;
    int games = 0;
    int tone = 0;
};

struct ProTrendOverview {
    std::vector<ProTrendWeek> weeks;
    Rml::String period, seasons, winRate, zeroBoost, sample;
};

struct ProWeeklyRow {
    Rml::String playlist, current, previous, change, mmr, previousMmr, points;
    int tone = 0;
};

struct ProPartyMetric {
    Rml::String label, together, without, difference;
};

struct ProPartyRow {
    Rml::String names, playlist, record, rate, delta, summary, samples, lastPlayed;
    Rml::String mmr, opponentNote, focus, replaySample;
    Rml::String togetherRate, withoutRate, intervals, adjustment;
    std::vector<std::string> teammateIds;
    int playlistId = -1;
    int tone = 0, index = 0;
    bool expanded = false, methodOpen = false;
    std::vector<ProPartyMetric> metrics, replayMetrics;
};

struct ProPartyGroup {
    Rml::String label;
    std::vector<ProPartyRow> rows;
};

struct ProStatRow {
    Rml::String label, value;
};

struct ProCompareRow {
    Rml::String label, sample, yours, standing, width, median;
    int tone = 0;
    bool operator==(const ProCompareRow&) const = default;
};

struct ProComparisonInput {
    enum class State { None,
                       Loading,
                       Ready,
                       Collecting,
                       NeedsSharing,
                       Error };
    State state = State::None;
    std::string playlist, rankGroup;
    // p5, p10, p25, p50, p75, p90, p95
    std::map<std::string, std::array<double, 7>> percentiles;
    std::map<std::string, double> yours;
    bool pro = false, offerEnabled = false, optedIn = false;
    std::map<std::string, int> samples;
    int matches = 0;
};

// Pro sections of the Insights window. Bound into the "insights" data model.
class ProInsightsView {
  public:
    enum class Mode { Hidden,
                      Preview,
                      Pro };
    static Mode ModeFor(const EntitlementSnapshot& entitlement, bool engineAvailable);

    void Bind(Rml::DataModelConstructor& constructor);
    void Attach(Rml::DataModelHandle handle);
    void Detach();

    // Returns true when the mode changed. Preview loads sample reports.
    bool SetMode(Mode mode);
    Mode GetMode() const {
        return m_mode;
    }
    ProOverviewView& Overview() {
        return m_overview;
    }
    ProFieldMapsView& FieldMaps() {
        return m_fieldMaps;
    }
    ProReplayHabitsView& ReplayHabits() {
        return m_replayHabits;
    }
    void SetLoading(bool loading);
    void SetLockedMessage(const std::string& message);

    void SetCoachPlaylists(std::vector<ProOption> playlists, const std::string& selected);
    bool SelectCoachPlaylist(const std::string& id);
    int SelectedCoachPlaylist() const;
    void SetCoach(const ProEngine::CoachReport& report);
    // Preview only: replaces the sample Coach report while a free weekly report is available.
    void SetFreeCoach(const FreeCoachReport& free);
    bool FreeCoachReady() const {
        return m_freeReady;
    }
    int64_t FreeCoachSessionId() const {
        return m_freeSessionId;
    }
    int FreeCoachPlaylistId() const {
        return m_freePlaylistId;
    }
    const Rml::String& FreeCoachStatus() const {
        return m_freeStatus;
    }
    const Rml::String& FreeCoachCounts() const {
        return m_freeCounts;
    }
    const std::vector<ProFindingRow>& CoachFindings() const {
        return m_findings;
    }
    const Rml::String& TopFinding() const {
        return m_topFinding;
    }
    const std::vector<ProCoachNote>& CoachRecurring() const {
        return m_recurring;
    }
    const std::vector<ProCoachNote>& CoachPractice() const {
        return m_practice;
    }

    void SetTrends(const ProEngine::ProTrendsReport& report);
    void OpenWeeklyTrends();
    const ProTrendOverview& TrendOverview() const {
        return m_trendOverview;
    }
    void SetTrendMetric(const std::string& id);
    void SetTrendPlaylist(const std::string& id);
    const std::vector<ProTrendRow>& TrendWeeks() const {
        return m_trendWeeks;
    }

    void SetDuo(const ProEngine::DuoReport& report, const std::map<int, std::string>& playlistNames);
    const std::vector<ProPartyRow>& Duos() const {
        return m_partyGroups[0].rows;
    }
    const Rml::String& UnknownLineup() const {
        return m_unknownLineup;
    }
    void ToggleParty(int index, bool method = false);
    const ProPartyRow* PartyRow(int index) const;
    bool SelectPartySeason(const std::string& season);
    const std::string& PartySeason() const {
        return m_partySeason;
    }
    bool SelectPartySort(const std::string& sort);
    bool SelectPartyDays(int days);
    const std::string& PartySort() const {
        return m_partySort;
    }
    int PartyDays() const {
        return m_partyDays;
    }
    void SetImperialUnits(bool imperial);
    void SetWrapped(const ProEngine::WrappedFull& wrapped, const std::map<int, std::string>& playlistNames);
    void SetChallenges(const std::optional<ProChallengeState>& current, const std::vector<ProChallengeState>& past,
                       const std::map<int, std::string>& playlistNames, const std::string& message);
    const ProChallengeRow& ActiveChallenge() const {
        return m_challenge;
    }
    const std::vector<ProChallengeRow>& PastChallengeRows() const {
        return m_challengeRows;
    }
    const ProProgress::Challenge* PastChallenge(int index) const;
    void SetRoadmap(const ProEngine::RoadmapReport& report, int playlistId);
    bool SelectRoadmapPlaylist(const std::string& id);
    // -1 until a roadmap has loaded; the Pro job then picks the most played ranked playlist.
    int SelectedRoadmapPlaylist() const;
    static std::string ChallengeUnavailable(const ProEngine::ChallengePlan& plan, const std::string& finding, int playlistId);
    // Post-match toast text; empty when the sync added no games.
    static std::string ChallengeNote(const ProChallengeState& state);
    void SetComparison(const ProComparisonInput& input);
    const std::vector<ProCompareRow>& CompareRows() const {
        return m_compareRows;
    }
    const Rml::String& CompareMode() const {
        return m_compareMode;
    }
    // Interpolated standing among recorded games, oriented to the metric.
    static double BetterThan(double value, const std::array<double, 7>& percentiles, bool higherIsBetter);
    const std::vector<ProStatRow>& WrappedStats() const {
        return m_wrappedStats;
    }
    int64_t WrappedSpeedMatchId() const {
        return m_mode == Mode::Pro && !m_wrappedSource.locked && m_wrappedSource.fastestGoalKph ? m_wrappedSource.fastestGoalMatchId : 0;
    }

  private:
    void ShowCoach(const ProEngine::CoachReport& report);
    const ProEngine::PlaylistSeries* SelectedTrendSeries() const;
    void RebuildWrapped();
    void RebuildTrendPlaylist();
    void RebuildTrendRows(const ProEngine::PlaylistSeries* series);
    void Dirty(const char* name);
    void DirtyAll();

    ProOverviewView m_overview;
    ProFieldMapsView m_fieldMaps;
    ProReplayHabitsView m_replayHabits;
    Rml::DataModelHandle m_handle;
    bool m_bound = false;
    Mode m_mode = Mode::Hidden;
    Rml::String m_modeName = "hidden";
    bool m_loading = false;
    Rml::String m_lockedMessage;

    std::vector<ProOption> m_coachPlaylists;
    Rml::String m_coachPlaylist;
    Rml::String m_coachMeta, m_coachEmpty, m_observation;
    std::vector<ProTrendRow> m_coachProgress;
    std::vector<ProFindingRow> m_findings;
    std::vector<ProCoachNote> m_recurring, m_practice;
    Rml::String m_topFinding;
    bool m_freeReady = false;
    int64_t m_freeSessionId = 0;
    int m_freePlaylistId = -1;
    bool m_freeHasGames = false;
    Rml::String m_freeTitle, m_freeStatus, m_freeCounts;

    bool m_challengeActive = false;
    ProChallengeRow m_challenge;
    std::vector<ProChallengeRow> m_challengeRows;
    std::vector<ProProgress::Challenge> m_pastChallenges;
    Rml::String m_challengeMessage;

    std::vector<ProOption> m_roadmapPlaylists{{"10", "1v1"}, {"11", "2v2"}, {"13", "3v3"}};
    Rml::String m_roadmapPlaylist;
    Rml::String m_roadmapTitle, m_roadmapStatus, m_roadmapEmpty, m_roadmapCommunity;
    std::vector<ProOption> m_roadmapTargets;
    Rml::String m_roadmapTarget;
    std::vector<ProRoadmapRow> m_roadmapFocus;

    ProEngine::ProTrendsReport m_trendsSource;
    ProTrendOverview m_trendOverview;
    bool m_weeklyTrends = false;
    bool m_trendDetails = false;
    std::vector<ProWeeklyRow> m_weeklyRows;
    int m_weeklyGames = 0;
    std::vector<ProOption> m_trendMetrics;
    Rml::String m_trendMetric = "win_rate";
    std::vector<ProOption> m_trendPlaylists;
    Rml::String m_trendPlaylist;
    std::vector<ProTrendRow> m_trendWeeks, m_trendSeasons;
    Rml::String m_trendsEmpty, m_trendsSample;

    std::vector<ProPartyGroup> m_partyGroups{{"Teammates"}, {"Exact trios"}};
    Rml::String m_duoEmpty, m_unknownLineup, m_partySort = "games";
    Rml::String m_partySeason;
    int m_partyDays = 0;

    std::vector<ProStatRow> m_wrappedStats;
    std::vector<ProFindingRow> m_wrappedFindings;
    std::vector<ProTrendRow> m_wrappedMonths;
    std::vector<ProPartyRow> m_wrappedParties;
    Rml::String m_wrappedEmpty;
    bool m_wrappedSpeedMatch = false;
    ProEngine::WrappedFull m_wrappedSource;
    std::map<int, std::string> m_wrappedPlaylists;
    bool m_imperialUnits = false;

    Rml::String m_compareMode = "hidden";
    Rml::String m_compareTitle, m_compareMessage;
    std::vector<ProCompareRow> m_compareRows;
};
