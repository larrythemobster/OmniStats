#pragma once

#include "pro/ProEngine.hpp"

#include <RmlUi/Core/DataModelHandle.h>
#include <RmlUi/Core/Types.h>

struct ProHabitRow {
    Rml::String label, wins, losses, winSample, lossSample;
};

struct ProKickoffRow {
    Rml::String label, record, rate;
};

struct ProConcededRow {
    Rml::String label, value;
};

struct ProGoalPlay {
    Rml::String date, clock, position;
    int index = -1;
};

struct ProConcededSpot {
    Rml::String left, top;
    int index = 0, ahead = 0;
    std::vector<ProGoalPlay> plays;
};

struct ProMomentRow {
    Rml::String date, result, clock, text;
    bool win = false;
    int index = 0;
};

class ProReplayHabitsView {
  public:
    struct ReplayFiles {
        bool saved = false;   // at least one game in the range has its replay on this PC
        bool waiting = false; // replays are still queued for analysis
        bool operator==(const ReplayFiles&) const = default;
    };
    struct Setup {
        ReplayFiles files;
        bool analyze = false, autoSave = false;
        std::string saveKey; // empty when no key is set
        bool operator==(const Setup&) const = default;
    };
    // Explains an empty page. Returns true when the text changed.
    bool SetSetup(Setup setup);
    const Rml::String& EmptyNote() const {
        return m_emptyNote;
    }
    void Bind(Rml::DataModelConstructor& constructor);
    void Attach(std::optional<Rml::DataModelHandle> handle) {
        m_handle = handle;
    }
    void Reset(bool preview);
    void SetReport(const ProEngine::ReplayHabitsReport& report);
    // Accepts "commits", "whiffs" or "goals".
    bool SelectMoments(const std::string& kind);
    const ProEngine::HabitMoment* Moment(int index) const;
    bool SelectCluster(int index);
    int SelectedCluster() const {
        return m_cluster;
    }
    const auto& Clusters() const {
        return m_spots;
    }
    const auto& Conceded() const {
        return m_conceded;
    }
    const auto& Decisions() const {
        return m_decisions;
    }
    const auto& Coverage() const {
        return m_sample;
    }
    const auto& GoalTiming() const {
        return m_goalTiming;
    }

  private:
    void RefreshMoments();
    void GroupGoals(const std::vector<ProEngine::ConcededSpot>& spots);
    std::optional<Rml::DataModelHandle> m_handle;
    std::optional<Setup> m_setup;
    Rml::String m_emptyNote;
    int m_matches = 0, m_replays = 0;
    Rml::String m_sample, m_takeaway, m_practice, m_goalSample, m_goalTiming;
    std::vector<ProHabitRow> m_decisions, m_mechanics;
    std::vector<ProKickoffRow> m_spawns, m_approaches;
    std::vector<ProConcededRow> m_conceded;
    std::vector<ProConcededSpot> m_spots;
    int m_cluster = -1;
    std::vector<ProEngine::HabitMoment> m_moments, m_watchGoals;
    Rml::String m_momentKind = "commits";
    int m_commits = 0, m_whiffs = 0, m_goals = 0;
    std::vector<ProMomentRow> m_momentRows;
};
