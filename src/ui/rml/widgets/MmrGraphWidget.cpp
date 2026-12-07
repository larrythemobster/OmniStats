#include "ui/rml/RmlUiPch.hpp"
#include "core/game/RankTiers.hpp"
#include "ui/rml/controller/RmlUiController.hpp"
#include <shobjidl.h>
#include <commdlg.h>
#include <span>

#include "core/config/AppVersion.hpp"
#include "utils/Storage.hpp"
#include "core/config/StatsApiConfig.hpp"
#include "database/DatabaseManager.hpp"
#include "ui/UiState.hpp"
#include "network/ExternalUpdaterLauncher.hpp"
#include "network/mmr/MmrService.hpp"
#include "ui/Formatting.hpp"
#include "ui/window/KeyNames.hpp"
#include "ui/rml/backend/RmlInputWin32.hpp"
#include "ui/rml/widgets/RmlMmrGraphLines.hpp"

#include "ui/rml/controller/RmlUiHelpers.hpp"

using namespace RmlUiDetail;

namespace {
    constexpr int kVisibleGraphMatches = kVisibleLifetimeGraphMatches;

    struct GraphSeriesData {
        std::string playlist;
        std::span<const float> ratings;
        std::span<const int64_t> times;
        const std::vector<bool>* estimated = nullptr;
        const RmlRenderSnapshot::PlaylistGraph* session = nullptr;
        const LifetimeMmrSeries* lifetime = nullptr;
        float baseline = -1.0f;
    };

    GraphSeriesData ResolveGraphSeries(const RmlRenderSnapshot& snap, const std::shared_ptr<UiState>& state) {
        GraphSeriesData data;
        if (snap.showLifetimeGraph) {
            data.playlist = MmrCategoryToString(state ? state->ui.graphMmrCategory : MmrCategory::TwoVTwo);
            if (const auto& lifetime = snap.lifetimeMmr.value) {
                data.lifetime = lifetime.get();
                data.ratings = lifetime->ratings;
                data.times = lifetime->timestamps;
                data.estimated = &lifetime->estimated;
                if (!data.ratings.empty()) data.baseline = data.ratings.front();
            }
        } else {
            const auto category = state ? state->ui.graphMmrCategory : MmrCategory::TwoVTwo;
            data.playlist = MmrCategoryToString(category);
            if (auto it = snap.playlistGraphs.find(data.playlist); it != snap.playlistGraphs.end()) {
                data.session = &it->second;
                data.ratings = it->second.samples;
                data.estimated = &it->second.estimated;
                data.baseline = it->second.baseline;
            }
        }
        return data;
    }

    std::string RenderGraphPanControlsImpl(const GraphWindow& window) {
        if (window.total <= kVisibleGraphMatches) return {};
        std::ostringstream out;
        out << "<span class='label mono graph-range'>" << (window.firstIndex + 1) << '-' << (window.firstIndex + window.count) << " of " << window.total
            << "</span><div class='graph-zoom'>"
            << Button("graph-pan-older", "\xE2\x86\x90", "ghost zoom-step", !window.canPanOlder)
            << Button("graph-pan-newer", "\xE2\x86\x92", "ghost zoom-step", !window.canPanNewer)
            << "</div>";
        return out.str();
    }
}

std::string RenderMmrGraphImpl(bool showCategoryBadge, bool showPanControls, const RmlRenderSnapshot& snap, const ConfigData& config, const std::shared_ptr<UiState>& state, float height) {
    const auto category = state ? state->ui.graphMmrCategory : MmrCategory::TwoVTwo;
    const auto series = ResolveGraphSeries(snap, state);
    const int offset = state ? state->ui.graphOffset : 0;
    const auto window = ComputeGraphWindow(static_cast<int>(series.ratings.size()), offset, kVisibleGraphMatches);
    const auto rankTable = RankTiers::RankThresholdsForPlaylist(series.playlist);

    std::ostringstream header;
    if (!snap.graphAccount.empty()) {
        header << "<div class='label'>Viewing " << Escape(snap.graphAccountLabel) << "</div>";
    }
    const std::string pan = showPanControls ? RenderGraphPanControlsImpl(window) : std::string{};
    if (showCategoryBadge || !pan.empty()) {
        header << "<div class='row graph-header'>";
        if (showCategoryBadge) header << "<span class='badge'>" << Escape(MmrLabel(category)) << "</span>";
        header << "<div class='grow'></div>" << pan << "</div>";
    }

    const std::string heightStyle = " style='height:" + std::to_string(static_cast<int>(std::lround(height))) + "dp'";
    if (window.count == 0) {
        std::ostringstream empty;
        empty << header.str();
        if (snap.showLifetimeGraph) {
            empty << "<div class='graph-empty'" << heightStyle << "><div class='muted'>No lifetime MMR history in database yet.</div>"
                  << "<div class='label'>Play matches to populate database records!</div></div>";
        } else {
            empty << "<div class='graph-empty'" << heightStyle << "><div class='muted'>No MMR data for " << Escape(MmrLabel(category))
                  << " this session.</div><div class='label'>Play a match to start plotting!</div></div>";
        }
        return empty.str();
    }

    const auto windowRatings = series.ratings.subspan(window.firstIndex, window.count);
    float baseline = series.baseline;
    if (snap.showLifetimeGraph && !windowRatings.empty()) {
        baseline = windowRatings.front();
    }
    const bool hasBaseline = baseline > 0.0f;
    // A session graph starts at the rating from before the first match, so a
    // single game still draws a line from where the session began.
    const bool openingInSamples = series.session && series.session->openingInSamples;
    const bool sessionStart = !snap.showLifetimeGraph && hasBaseline && window.firstIndex == 0 && !openingInSamples;
    std::array<float, kVisibleGraphMatches + 1> plotStorage;
    const size_t firstMatch = sessionStart ? 1 : 0;
    if (sessionStart) plotStorage[0] = baseline;
    std::copy(windowRatings.begin(), windowRatings.end(), plotStorage.begin() + firstMatch);
    const std::span<const float> plotted(plotStorage.data(), windowRatings.size() + firstMatch);

    float minV = *std::min_element(plotted.begin(), plotted.end());
    float maxV = *std::max_element(plotted.begin(), plotted.end());
    if (maxV == minV) {
        maxV += 15.0f;
        minV -= 15.0f;
    } else {
        const float padding = (maxV - minV) * 0.20f;
        maxV += padding;
        minV -= padding;
    }
    constexpr float kBoundaryReach = 60.0f;
    if (!rankTable.empty()) RankProgress::ExpandRangeForBoundaries(rankTable, plotted.back(), kBoundaryReach, minV, maxV);

    constexpr float xMin = 4.0f;
    constexpr float xMax = 95.0f;
    constexpr float yMin = 0.0f;
    constexpr float yMax = 100.0f;
    const float plotHeight = std::max(1.0f, height - 2.0f);
    constexpr float labelRoom = 17.0f;
    // Give a partially visible upper division enough room for its entry label.
    if (!rankTable.empty() && plotHeight > labelRoom) {
        for (auto it = rankTable.rbegin(); it != rankTable.rend(); ++it) {
            if (it->minMmr > maxV) continue;
            const float needed = (static_cast<float>(it->minMmr) - minV) * labelRoom / (plotHeight - labelRoom);
            maxV = std::max(maxV, static_cast<float>(it->minMmr) + needed);
            break;
        }
    }
    auto yPct = [&](float value) { return yMax - ((value - minV) / (maxV - minV)) * (yMax - yMin); };
    auto xPct = [&](size_t index) { return plotted.size() <= 1 ? xMax : xMin + static_cast<float>(index) / static_cast<float>(plotted.size() - 1) * (xMax - xMin); };

    std::ostringstream out;
    out << header.str() << "<div class='graph-wrap'" << heightStyle << "><div class='graph-plot'>";
    const auto bands = RankProgress::LayoutGraphBands(rankTable, minV, maxV, yMin, yMax);
    struct TierSpan {
        std::string_view tier;
        float topPct = 0.0f;
        float bottomPct = 0.0f;
        size_t lowest = 0;
        bool labelled = false;
    };
    std::vector<TierSpan> tiers;
    const auto fitsLabel = [&](float topPct, float bottomPct) { return (bottomPct - topPct) * plotHeight / 100.0f >= labelRoom - 0.01f; };
    for (const auto& band : bands) {
        ColorRGBA tint = Format::RankColor(band.label);
        tint.a = band.index % 2 == 0 ? 0.10f : 0.17f;
        out << "<div class='graph-band' style='left:0;width:100%;top:" << band.topPct
            << "%;height:" << (band.bottomPct - band.topPct) << "%;background-color:" << CssColor(tint) << "'>";
        const bool fits = fitsLabel(band.topPct, band.bottomPct);
        if (fits) {
            const auto color = CssColor(Format::RankColor(band.label));
            out << "<div class='graph-band-label' data-rank-color='" << color << "'>"
                << Escape(Format::RankTier(band.label, config.use_roman_numerals)) << "</div>";
            const int floor = rankTable[band.index].minMmr;
            if (band.index > 0 && floor >= minV && floor <= maxV)
                out << "<div class='graph-rank-label mono' data-rank-color='" << color << "'>" << floor << "</div>";
        }
        out << "</div>";
        const std::string_view tier = rankTable[band.index].tier;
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
        const auto color = CssColor(Format::RankColor(tier));
        out << "<div class='graph-band' style='left:0;width:100%;top:" << span.topPct << "%;height:" << (span.bottomPct - span.topPct)
            << "%'><div class='graph-band-label' data-rank-color='" << color << "'>" << Escape(Format::RankTier(tier, config.use_roman_numerals))
            << "</div>";
        const auto& lowest = rankTable[span.lowest];
        const bool tierStart = !lowest.division || lowest.division[0] == '\0' || std::string_view(lowest.division) == "Div I";
        if (span.lowest > 0 && tierStart && lowest.minMmr >= minV && lowest.minMmr <= maxV)
            out << "<div class='graph-rank-label mono' data-rank-color='" << color << "'>" << lowest.minMmr << "</div>";
        out << "</div>";
    }
    if (bands.empty()) {
        const float midV = (minV + maxV) * 0.5f;
        out << "<div class='graph-gridline graph-boundary' style='left:0;top:0;width:100%'></div>"
            << "<div class='graph-gridline graph-boundary' style='left:0;bottom:0;width:100%'></div>"
            << "<div class='graph-gridline' style='left:0;top:" << yPct(midV) << "%;width:100%'></div>"
            << "<div class='graph-label' style='right:5dp;top:2dp'>" << static_cast<int>(maxV) << "</div>"
            << "<div class='graph-label' style='right:5dp;top:" << (yPct(midV) + 0.5f) << "%'>" << static_cast<int>(midV) << "</div>"
            << "<div class='graph-label' style='right:5dp;bottom:2dp'>" << static_cast<int>(minV) << "</div>";
    }

    RankProgress::GraphLayoutOptions boundaryLayout;
    boundaryLayout.plotTopPct = yMin;
    boundaryLayout.plotBottomPct = yMax;
    const auto boundaries = RankProgress::LayoutGraphBoundaries(rankTable, minV, maxV, plotted.back(), boundaryLayout);
    for (const auto& b : boundaries) {
        const std::string color = CssColor(Format::RankColor(b.boundary.label));
        out << "<div class='graph-rank-line tooltip-host" << (b.boundary.tierStart ? " tier-start" : "") << "' style='left:0;top:" << b.topPct << "%;width:100%'><div class='graph-rank-rule' style='background-color:" << color
            << "'></div><span class='tooltip-bubble" << (b.topPct < 25.0f ? " below" : "") << "'>"
            << Escape(Format::RankTier(b.boundary.label, config.use_roman_numerals) + " starts at " + std::to_string(b.boundary.mmr) + " MMR")
            << "</span></div>";
    }

    if (hasBaseline && baseline >= minV && baseline <= maxV) {
        out << "<mmrgraphlines class='graph-baseline' dashed='1' style='top:" << yPct(baseline)
            << "%'></mmrgraphlines>";
    }

    const auto breakAt = [&](size_t index) {
        if (series.lifetime) {
            const size_t at = window.firstIndex + index;
            return at < series.lifetime->breakBefore.size() && series.lifetime->breakBefore[at];
        }
        return series.session && index >= firstMatch &&
               series.session->breakBefore.size() > window.firstIndex + index - firstMatch &&
               series.session->breakBefore[window.firstIndex + index - firstMatch];
    };
    for (size_t first = 0; first < plotted.size();) {
        size_t end = first + 1;
        while (end < plotted.size() && !breakAt(end))
            ++end;
        if (end - first > 1 || !series.session) {
            out << "<mmrgraphlines class='graph-polyline' fill-to='" << (yMax / 100.0f) << "' points='";
            for (size_t i = first; i < end; ++i) {
                if (i != first) out << ';';
                out << (xPct(i) / 100.0f) << ',' << (yPct(plotted[i]) / 100.0f);
            }
            out << "'></mmrgraphlines>";
        }
        first = end;
    }

    if (series.lifetime) {
        bool seenLegacy = false;
        for (size_t i = 0; i < series.lifetime->statuses.size(); ++i) {
            if (series.lifetime->statuses[i] == HistoryRatingStatus::Legacy) {
                seenLegacy = true;
            } else if (seenLegacy) {
                if (i >= static_cast<size_t>(window.firstIndex) && i < static_cast<size_t>(window.firstIndex + window.count)) {
                    const size_t local = i - window.firstIndex;
                    const float x = local > 0 ? (xPct(local - 1) + xPct(local)) * 0.5f : xPct(local);
                    out << "<div class='graph-upgrade-divider' style='left:" << x << "%'></div>"
                        << "<span class='graph-upgrade-label' style='left:" << x
                        << "%'>Rating upgrade</span>";
                }
                break;
            }
        }
    }

    for (size_t i = 0; i < plotted.size(); ++i) {
        const int mmr = static_cast<int>(std::lround(plotted[i]));
        const bool isStart = i == 0 && window.firstIndex == 0 && (sessionStart || openingInSamples);
        std::string cls;
        std::string tip;
        if (isStart) {
            cls = " start";
            tip = "Session start \xC2\xB7 " + std::to_string(mmr) + " MMR";
        } else {
            const size_t valueIndex = i - firstMatch;
            const int game = window.firstIndex + static_cast<int>(valueIndex) + (openingInSamples ? 0 : 1);
            tip = (snap.showLifetimeGraph ? "Point " : "Game ") + std::to_string(game);
            const size_t timeIdx = static_cast<size_t>(window.firstIndex) + valueIndex;
            if (snap.showLifetimeGraph && timeIdx < series.times.size())
                tip += " \xC2\xB7 " + FormatClock(static_cast<int64_t>(series.times[timeIdx]));
            tip += " \xC2\xB7 " + std::to_string(mmr) + " MMR";
            const bool legacy = series.lifetime && timeIdx < series.lifetime->statuses.size() &&
                                series.lifetime->statuses[timeIdx] == HistoryRatingStatus::Legacy;
            std::optional<int> delta;
            bool estimatedDelta = false;
            if (series.session) {
                if (timeIdx < series.session->matchDelta.size()) delta = series.session->matchDelta[timeIdx];
                estimatedDelta = timeIdx < series.session->deltaEstimated.size() && series.session->deltaEstimated[timeIdx];
            } else if (series.lifetime && timeIdx < series.lifetime->deltas.size()) {
                delta = series.lifetime->deltas[timeIdx].value;
                estimatedDelta = series.lifetime->deltas[timeIdx].status == HistoryRatingStatus::Estimated;
            }
            if (delta) {
                cls = *delta > 0 ? " win" : *delta < 0 ? " loss"
                                                       : " neutral";
                tip += std::string(" (") + (estimatedDelta ? "~" : "") + (*delta >= 0 ? "+" : "") + std::to_string(*delta) + ")";
            } else {
                cls = " neutral";
            }
            const size_t estIdx = static_cast<size_t>(window.firstIndex) + valueIndex;
            if (legacy) {
                tip += " \xC2\xB7 Recorded by older versions";
            } else if (series.estimated && estIdx < series.estimated->size() && (*series.estimated)[estIdx]) {
                cls += " estimated";
                const bool covered = series.session && estIdx < series.session->covered.size() && series.session->covered[estIdx];
                tip += !series.session || covered ? " \xC2\xB7 estimated MMR" : " \xC2\xB7 estimated MMR, awaiting confirmation";
            }
        }
        const float x = xPct(i);
        const float y = yPct(plotted[i]);
        const bool isCurrent = i + 1 == plotted.size();
        if (isCurrent) {
            out << "<div class='graph-point-halo" << cls << "' style='left:" << x << "%;top:" << y << "%'></div>";
            cls += " current";
        }
        out << "<div class='graph-point" << cls << "' style='left:" << x << "%;top:" << y << "%'></div>"
            << "<div class='graph-hover-row' style='top:" << y << "%'>";
        if (plotted.size() <= 2) {
            out << "<div class='graph-hit' style='left:" << x << "%'></div>";
        } else {
            const float xSpacing = (xMax - xMin) / static_cast<float>(plotted.size() - 1);
            const float hitWidth = xSpacing * 0.96f;
            out << "<div class='graph-hit' style='left:" << x
                << "%;width:" << hitWidth << "%;margin-left:-" << (hitWidth * 0.5f) << "%'></div>";
        }
        const float tooltipLeft = std::clamp(x - 27.0f, 4.0f, 38.0f);
        out << "<span class='tooltip-bubble" << (y < 45.0f ? " below" : "")
            << "' style='left:" << tooltipLeft << "%'>" << Escape(tip)
            << "</span></div>";
    }

    out << "</div></div>";
    return out.str();
}

std::string RmlUiController::RenderGraphPanControls() const {
    const auto series = ResolveGraphSeries(m_snap, m_state);
    const int offset = m_state ? m_state->ui.graphOffset : 0;
    return RenderGraphPanControlsImpl(ComputeGraphWindow(static_cast<int>(series.ratings.size()), offset, kVisibleGraphMatches));
}

std::string RmlUiController::RenderMmrGraph(bool showCategoryBadge, bool showPanControls, float height) {
    return RenderMmrGraphImpl(showCategoryBadge, showPanControls, m_snap, m_config, m_state, height);
}

void RmlUiController::PanGraph(int direction) {
    if (!m_state || direction == 0) return;
    size_t sampleCount = m_snap.showLifetimeGraph && m_snap.lifetimeMmr.value ? m_snap.lifetimeMmr.value->ratings.size() : 0;
    if (!m_snap.showLifetimeGraph) {
        const auto playlist = MmrCategoryToString(m_state->ui.graphMmrCategory);
        if (const auto it = m_snap.playlistGraphs.find(playlist); it != m_snap.playlistGraphs.end()) sampleCount = it->second.samples.size();
    }
    const int total = static_cast<int>(sampleCount);
    if (total <= kVisibleGraphMatches) return;
    constexpr int step = 5;
    const int maxOffset = total - kVisibleGraphMatches;
    const int currentOffset = m_state->ui.graphOffset;
    const int newOffset = std::clamp(currentOffset - direction * step, 0, maxOffset);
    if (newOffset == currentOffset) return;
    m_state->ui.graphOffset = newOffset;
    RebuildVisibleUi(false);
}
