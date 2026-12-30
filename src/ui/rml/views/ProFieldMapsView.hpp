#pragma once

#include "pro/ProEngine.hpp"

#include <RmlUi/Core/DataModelHandle.h>
#include <RmlUi/Core/Types.h>

struct ProFieldCell {
    Rml::String left, top, color, share;
};

struct ProFieldPad {
    Rml::String left, top, style, tooltip, rate, sample;
};

struct ProFieldColumn {
    Rml::String title, touchSample, padSample, own, middle, attack, possession;
    bool won = false;
    std::vector<ProFieldCell> cells;
    std::vector<ProFieldPad> pads;
};

struct ProTimeRow {
    Rml::String label, wins, losses;
};

struct ProTimeTable {
    Rml::String title, wins, losses;
    std::vector<ProTimeRow> rows;
};

class ProFieldMapsView {
  public:
    void Bind(Rml::DataModelConstructor& constructor);
    void Attach(std::optional<Rml::DataModelHandle> handle) {
        m_handle = handle;
    }
    void Reset(bool preview);
    bool Select(int playlist, int days);
    int Playlist() const {
        return m_playlist;
    }
    int Days() const {
        return m_days;
    }
    void SetReport(const ProEngine::FieldMapsReport& report);
    const auto& Columns() const {
        return m_columns;
    }

  private:
    std::optional<Rml::DataModelHandle> m_handle;
    int m_playlist = 11, m_days = 30;
    Rml::String m_takeaway, m_positioningTakeaway;
    std::vector<ProTimeTable> m_positioning;
    std::vector<ProFieldColumn> m_columns;
};
