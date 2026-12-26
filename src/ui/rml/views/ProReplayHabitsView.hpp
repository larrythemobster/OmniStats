#pragma once

#include "pro/ProEngine.hpp"

#include <RmlUi/Core/DataModelHandle.h>
#include <RmlUi/Core/Types.h>

struct ProHabitRow {
    Rml::String label, wins, losses;
};

struct ProKickoffRow {
    Rml::String label, record, rate;
};

struct ProConcededRow {
    Rml::String label, value;
};

struct ProConcededSpot {
    Rml::String left, top, style;
};

class ProReplayHabitsView {
  public:
    void Bind(Rml::DataModelConstructor& constructor);
    void Attach(std::optional<Rml::DataModelHandle> handle) {
        m_handle = handle;
    }
    void Reset(bool preview);
    void SetReport(const ProEngine::ReplayHabitsReport& report);

  private:
    std::optional<Rml::DataModelHandle> m_handle;
    int m_matches = 0, m_replays = 0;
    Rml::String m_sample, m_wins, m_losses, m_takeaway, m_practice, m_goalSample;
    std::vector<ProHabitRow> m_decisions, m_mechanics;
    std::vector<ProKickoffRow> m_spawns, m_approaches;
    std::vector<ProConcededRow> m_conceded;
    std::vector<ProConcededSpot> m_spots;
};
