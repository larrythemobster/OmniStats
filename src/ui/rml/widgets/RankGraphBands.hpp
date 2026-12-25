#pragma once

#include <span>
#include <string>
#include <vector>

#include "core/game/RankProgress.hpp"
#include "ui/rml/controller/RmlLiveModel.hpp"

// Rank divisions drawn behind a rating line. Positions are percentages of the plot, 0 at the top.
namespace RankGraphBands {
    std::string Percent(float value);

    // Widens the range so the divisions around `current` are visible and labelled.
    void FitRange(std::span<const RankProgress::Threshold> table, float current, float plotHeight, float& minV, float& maxV);

    std::vector<MmrGraphView::Band> Bands(std::span<const RankProgress::Threshold> table, float minV, float maxV,
                                          float plotHeight, bool romanNumerals);
    std::vector<MmrGraphView::Boundary> Boundaries(std::span<const RankProgress::Threshold> table, float minV, float maxV,
                                                   float current, bool romanNumerals);
}
