#pragma once

#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

struct MatchRow;

namespace RecapGraph {
    struct Point {
        std::string x, y;
        bool rated = false, tick = true;
    };

    struct Boundary {
        std::string y, label, shortLabel;
        int mmr = 0;
        std::optional<float> promotionX;
        bool newTier = false;
    };

    struct Plot {
        std::vector<Point> points;
        std::vector<std::string> curves;
        std::vector<Boundary> boundaries;
        std::string startY;
        std::optional<int> start, finish;
        bool startEstimated = false, finishEstimated = false;
        int low = 0, high = 0;
        bool hasRatings = false;
    };

    // One chronological rating bucket. Every game keeps its slot, even without a post-match rating.
    // Positions are percentages, except for the normalized mmrgraphlines strings in curves.
    Plot Build(std::span<const MatchRow> rows, std::string_view playlist, bool roman, float widthDp = 600.f, std::span<const int> indices = {});
} // namespace RecapGraph
