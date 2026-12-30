#pragma once

#include <RmlUi/Core/Types.h>

#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "core/accounts/TrackedAccounts.hpp"
#include "ui/rml/controller/RmlLiveModel.hpp"

namespace Rml {
    class DataModelConstructor;
}

// Bound as `chart` by every document that uses rank_chart.rml.
struct RankChartView {
    struct Tick {
        Rml::String css_class, x, text;
    };
    struct GridLine {
        Rml::String top, label;
    };
    struct Line {
        Rml::String css_class, color, points, fill;
    };
    struct End {
        Rml::String x, y, color;
    };
    struct Mark {
        Rml::String css_class, x, y, icon, text;
    };
    struct Row {
        Rml::String color, label, mmr, rank, rank_color, change, change_class, dot_class, y, earlier;
    };
    // The hover area around one reading, with every account's rating at that time.
    struct Column {
        Rml::String css_class, left, width, at, time;
        std::vector<Row> rows;
    };

    bool has_points = false;
    Rml::String last_reading;
    bool stale = false;
    Rml::String gap;
    std::vector<End> breaks;
    std::vector<MmrGraphView::Band> bands;
    std::vector<MmrGraphView::Boundary> boundaries;
    std::vector<GridLine> grid;
    std::vector<Tick> ticks;
    std::vector<Line> lines;
    std::vector<End> ends;
    std::vector<Column> columns;
    // Only for a chart with one line: its highest reading, and each new best rank.
    bool single = false;
    std::vector<Mark> peaks;
    std::vector<Mark> rank_ups;
};

struct RankChartSeries {
    std::string label;
    std::string color;
    std::span<const TrackedAccounts::RankObservation> observations; // oldest first
};

// The time scale is linear across accounts. Lines stop at the last actual reading.
RankChartView BuildRankChart(std::span<const RankChartSeries> series, const std::string& playlist, int64_t nowUnix,
                             float height, bool romanNumerals);

// "Champion I Div III", or empty for a playlist without ranks.
std::string ObservedRank(const TrackedAccounts::RankObservation& observation);

bool RegisterRankChart(Rml::DataModelConstructor& constructor);
