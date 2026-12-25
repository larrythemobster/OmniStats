#include "ui/rml/widgets/RankGraphBands.hpp"

#include <algorithm>
#include <charconv>
#include <string_view>

#include "ui/Formatting.hpp"
#include "ui/rml/controller/RmlUiHelpers.hpp"

using RmlUiDetail::CssColor;

namespace {
    constexpr float kLabelRoom = 17.0f;
}

namespace RankGraphBands {
    std::string Percent(float value) {
        char buffer[32];
        const auto result = std::to_chars(buffer, buffer + sizeof(buffer) - 1, value, std::chars_format::general, 6);
        *result.ptr = '%';
        return std::string(buffer, result.ptr + 1);
    }

    void FitRange(std::span<const RankProgress::Threshold> table, float current, float plotHeight, float& minV, float& maxV) {
        if (table.empty()) return;
        constexpr float kBoundaryReach = 60.0f;
        RankProgress::ExpandRangeForBoundaries(table, current, kBoundaryReach, minV, maxV);
        if (plotHeight <= kLabelRoom) return;
        // Give a partially visible upper division enough room for its entry label.
        for (auto it = table.rbegin(); it != table.rend(); ++it) {
            if (it->minMmr > maxV) continue;
            const float needed = (static_cast<float>(it->minMmr) - minV) * kLabelRoom / (plotHeight - kLabelRoom);
            maxV = std::max(maxV, static_cast<float>(it->minMmr) + needed);
            break;
        }
    }

    std::vector<MmrGraphView::Band> Bands(std::span<const RankProgress::Threshold> table, float minV, float maxV,
                                          float plotHeight, bool romanNumerals) {
        std::vector<MmrGraphView::Band> views;
        const auto bands = RankProgress::LayoutGraphBands(table, minV, maxV, 0.0f, 100.0f);
        struct TierSpan {
            std::string_view tier;
            float topPct = 0.0f;
            float bottomPct = 0.0f;
            size_t lowest = 0;
            bool labelled = false;
        };
        std::vector<TierSpan> tiers;
        const auto fitsLabel = [&](float topPct, float bottomPct) { return (bottomPct - topPct) * plotHeight / 100.0f >= kLabelRoom - 0.01f; };
        views.reserve(bands.size());
        for (const auto& band : bands) {
            ColorRGBA tint = Format::RankColor(band.label);
            tint.a = band.index % 2 == 0 ? 0.10f : 0.17f;
            auto& view = views.emplace_back();
            if (&band == &bands.front()) view.css_class += " top";
            if (&band == &bands.back()) view.css_class += " bottom";
            view.top = Percent(band.topPct);
            view.height = Percent(band.bottomPct - band.topPct);
            view.tint = CssColor(tint);
            const bool fits = fitsLabel(band.topPct, band.bottomPct);
            if (fits) {
                view.color = CssColor(Format::RankColor(band.label));
                view.name = Format::RankTier(band.label, romanNumerals);
                const int floor = table[band.index].minMmr;
                if (band.index > 0 && floor >= minV && floor <= maxV) view.floor = std::to_string(floor);
            }
            const std::string_view tier = table[band.index].tier;
            if (tiers.empty() || tiers.back().tier != tier) tiers.push_back({tier, band.topPct, band.bottomPct, band.index, fits});
            auto& span = tiers.back();
            span.bottomPct = band.bottomPct;
            span.lowest = band.index;
            span.labelled = span.labelled || fits;
        }
        // Divisions too thin to name get one label for their whole tier instead.
        for (const auto& span : tiers) {
            if (span.labelled || !fitsLabel(span.topPct, span.bottomPct)) continue;
            const std::string tier(span.tier);
            auto& view = views.emplace_back();
            view.top = Percent(span.topPct);
            view.height = Percent(span.bottomPct - span.topPct);
            view.color = CssColor(Format::RankColor(tier));
            view.name = Format::RankTier(tier, romanNumerals);
            const auto& lowest = table[span.lowest];
            const bool tierStart = !lowest.division || lowest.division[0] == '\0' || std::string_view(lowest.division) == "Div I";
            if (span.lowest > 0 && tierStart && lowest.minMmr >= minV && lowest.minMmr <= maxV)
                view.floor = std::to_string(lowest.minMmr);
        }
        return views;
    }

    std::vector<MmrGraphView::Boundary> Boundaries(std::span<const RankProgress::Threshold> table, float minV, float maxV,
                                                   float current, bool romanNumerals) {
        RankProgress::GraphLayoutOptions layout;
        layout.plotTopPct = 0.0f;
        layout.plotBottomPct = 100.0f;
        std::vector<MmrGraphView::Boundary> views;
        const auto boundaries = RankProgress::LayoutGraphBoundaries(table, minV, maxV, current, layout);
        views.reserve(boundaries.size());
        for (const auto& b : boundaries) {
            views.push_back({
                b.boundary.tierStart ? "graph-rank-line tooltip-host tier-start" : "graph-rank-line tooltip-host",
                Percent(b.topPct),
                CssColor(Format::RankColor(b.boundary.label)),
                Format::RankTier(b.boundary.label, romanNumerals) + " starts at " + std::to_string(b.boundary.mmr) + " MMR",
                b.topPct < 25.0f,
            });
        }
        return views;
    }
}
