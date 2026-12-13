#pragma once

#include "core/pro/Entitlement.hpp"
#include "pro/ProEngine.hpp"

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
    Rml::String headline, detail, practice, numbers;
    int severity = 0;
};

struct ProOption {
    Rml::String id, label;
};

struct ProTrendRow {
    Rml::String label, value, width, games;
};

struct ProPartyRow {
    Rml::String names, playlist, record, delta, goals, summary;
    int tone = 0;
};

struct ProStatRow {
    Rml::String label, value;
};

struct ProCompareRow {
    Rml::String label, yours, standing, width;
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
    void SetLoading(bool loading);
    void SetLockedMessage(const std::string& message);

    void SetCoachSessions(std::vector<ProOption> sessions, size_t selected);
    bool StepCoachSession(int delta);
    int64_t SelectedCoachSession() const;
    void SetCoachPlaylists(std::vector<ProOption> playlists, const std::string& selected);
    bool SelectCoachPlaylist(const std::string& id);
    int SelectedCoachPlaylist() const;
    void SetCoach(const ProEngine::CoachReport& report);
    const std::vector<ProFindingRow>& CoachFindings() const {
        return m_findings;
    }
    const Rml::String& TopFinding() const {
        return m_topFinding;
    }

    void SetTrends(const ProEngine::ProTrendsReport& report);
    void SetTrendMetric(const std::string& id);
    void SetTrendPlaylist(const std::string& id);
    const std::vector<ProTrendRow>& TrendWeeks() const {
        return m_trendWeeks;
    }

    void SetDuo(const ProEngine::DuoReport& report, const std::map<int, std::string>& playlistNames);
    const std::vector<ProPartyRow>& Duos() const {
        return m_duos;
    }
    void SetWrapped(const ProEngine::WrappedFull& wrapped, const std::map<int, std::string>& playlistNames);
    void SetComparison(const ProComparisonInput& input);
    const std::vector<ProCompareRow>& CompareRows() const {
        return m_compareRows;
    }
    const Rml::String& CompareMode() const {
        return m_compareMode;
    }
    // Share of players at the same rank this value beats, 0-100.
    static double BetterThan(double value, const std::array<double, 7>& percentiles, bool higherIsBetter);
    const std::vector<ProStatRow>& WrappedStats() const {
        return m_wrappedStats;
    }

  private:
    void RebuildTrendRows();
    void Dirty(const char* name);
    void DirtyAll();

    Rml::DataModelHandle m_handle;
    bool m_bound = false;
    Mode m_mode = Mode::Hidden;
    Rml::String m_modeName = "hidden";
    bool m_loading = false;
    Rml::String m_lockedMessage;

    std::vector<ProOption> m_coachSessions;
    size_t m_coachSessionIndex = 0;
    Rml::String m_coachSessionLabel;
    std::vector<ProOption> m_coachPlaylists;
    Rml::String m_coachPlaylist;
    Rml::String m_coachMeta, m_coachEmpty;
    std::vector<ProFindingRow> m_findings;
    Rml::String m_topFinding;

    ProEngine::ProTrendsReport m_trendsSource;
    std::vector<ProOption> m_trendMetrics;
    Rml::String m_trendMetric = "win_rate";
    std::vector<ProOption> m_trendPlaylists;
    Rml::String m_trendPlaylist;
    std::vector<ProTrendRow> m_trendWeeks, m_trendSeasons;
    Rml::String m_trendsEmpty;

    std::vector<ProPartyRow> m_duos, m_trios;
    Rml::String m_duoEmpty;

    std::vector<ProStatRow> m_wrappedStats;
    std::vector<ProFindingRow> m_wrappedFindings;
    std::vector<ProTrendRow> m_wrappedMonths;
    std::vector<ProPartyRow> m_wrappedParties;
    Rml::String m_wrappedEmpty;

    Rml::String m_compareMode = "hidden";
    Rml::String m_compareTitle, m_compareMessage;
    std::vector<ProCompareRow> m_compareRows;
};
