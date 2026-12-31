#include "ui/rml/RmlUiPch.hpp"

#include <span>

#include "core/game/RankProgress.hpp"
#include "core/game/RankTiers.hpp"
#include "ui/UiState.hpp"
#include "ui/Formatting.hpp"
#include "ui/config/LayoutPresets.hpp"
#include "ui/rml/controller/RmlUiController.hpp"
#include "ui/window/KeyNames.hpp"
#include "ui/rml/controller/RatingCellFormat.hpp"
#include "ui/rml/controller/RmlUiHelpers.hpp"
#include "ui/rml/widgets/RankGraphBands.hpp"

using namespace RmlUiDetail;
using RankGraphBands::Percent;

namespace {
    constexpr int kVisibleGraphMatches = kVisibleLifetimeGraphMatches;

    struct GraphSeriesData {
        std::string playlist;
        std::span<const float> ratings;
        std::span<const int64_t> times;
        const GraphSeries* session = nullptr;
        const LifetimeMmrSeries* lifetime = nullptr;
        float baseline = -1.0f;

        size_t Count() const {
            return session ? session->visible.size() : ratings.size();
        }
    };

    const GraphSeries* SessionSeries(const SessionGraph& graph, std::string_view account, std::string_view playlist) {
        const auto* selected = graph.SelectAccount(account);
        return selected ? selected->FindPlaylist(playlist) : nullptr;
    }

    bool AppendedMatch(const SessionGraph& before, const SessionGraph& after, std::string_view account, std::string_view playlist) {
        const auto* current = SessionSeries(after, account, playlist);
        if (!current || !current->HasVisibleMatchSamples()) return false;
        const auto* previous = SessionSeries(before, account, playlist);
        // The opening rating can appear or be reclassified without a new match.
        const size_t count = current->visible.size() - current->OpeningInRawSamples();
        if (!previous || !previous->HasVisibleMatchSamples()) return count == 1;
        return count == previous->visible.size() - previous->OpeningInRawSamples() + 1 &&
               current->VisibleAt(current->visible.size() - 2).matchGuid == previous->VisibleAt(previous->visible.size() - 1).matchGuid;
    }

    bool AppendedMatch(const LifetimeMmrSeries& before, const LifetimeMmrSeries& after) {
        const auto& times = after.timestamps;
        if (times.size() != before.timestamps.size() + 1) return false;
        return before.timestamps.empty() ||
               (times[times.size() - 2] == before.timestamps.back() && times.back() > before.timestamps.back());
    }

    GraphSeriesData ResolveGraphSeries(const RmlRenderSnapshot& snap, MmrCategory category) {
        GraphSeriesData data;
        data.playlist = MmrCategoryToString(category);
        if (snap.showLifetimeGraph) {
            data.lifetime = snap.lifetimeMmr.value.get();
            if (data.lifetime) {
                data.ratings = data.lifetime->ratings;
                data.times = data.lifetime->timestamps;
            }
        } else {
            data.session = SessionSeries(*snap.live->sessionGraph, snap.graphAccount, data.playlist);
            if (data.session) data.baseline = static_cast<float>(data.session->OpeningMmr());
        }
        return data;
    }

    constexpr auto kGraphPanRml =
        R"(<span data-for='pan : mmr_graph.pan' data-attr-class="'label mono graph-range'">{{pan.range}}</span>)"
        R"(<div data-for='pan : mmr_graph.pan' data-attr-class="'graph-zoom'">)"
        R"(<button class='ghost zoom-step' data-action='graph-pan-older' data-attrif-disabled='!pan.can_pan_older'>&#x2190;</button>)"
        R"(<button class='ghost zoom-step' data-action='graph-pan-newer' data-attrif-disabled='!pan.can_pan_newer'>&#x2192;</button></div>)";

    constexpr auto kGraphKeyRml =
        R"(<div class='row graph-reading' data-if='mmr_graph.has_points'>)"
        R"(<mmrgraphlines class='graph-baseline' dashed='1'></mmrgraphlines><span class='graph-first'>{{mmr_graph.first_label}}</span></div>)"
        R"(<div class='row graph-reading' data-if="mmr_graph.last_label != ''">)"
        R"(<span class='mono'>&#x2192;</span><span class='graph-last'>{{mmr_graph.last_label}}</span></div>)"
        R"(<span class='graph-change mono' data-if="mmr_graph.latest_delta != ''">{{mmr_graph.latest_delta}}</span>)"
        R"(<div class='row graph-reading muted' data-if="mmr_graph.neutral_label != ''">)"
        R"(<span class='graph-point neutral'></span><span class='graph-neutral-label'>{{mmr_graph.neutral_label}}</span></div>)"
        R"(<span class='label graph-interaction' data-if="mmr_graph.last_label != ''">Hover a point for details</span>)";

    constexpr auto kGraphWrapRml =
        R"(<div data-if='!mmr_graph.has_points' data-class-graph-empty='!mmr_graph.has_points' data-style-height='mmr_graph.height'>)"
        R"(<div class='muted'>{{mmr_graph.empty_text}}</div><div class='label' data-if="mmr_graph.alternate_category == ''">{{mmr_graph.empty_hint}}</div>)"
        R"(<button class='ghost compact' data-if="mmr_graph.alternate_category != ''" data-action='graph-other-playlist'>{{mmr_graph.empty_hint}}</button></div>)"
        R"(<div data-if='mmr_graph.has_points' data-class-graph-wrap='mmr_graph.has_points' data-class-numbered='mmr_graph.ticks.size > 0' data-style-height='mmr_graph.height'>)";

    constexpr auto kGraphPlotRml =
        R"(<div data-for='band : mmr_graph.bands' data-attr-class='band.css_class' style='left:0;width:100%' data-style-top='band.top' data-style-height='band.height' data-style-background-color='band.tint'>)"
        R"(<div data-if="band.name != ''" data-class-graph-band-label="band.name != ''" data-attr-data-rank-color='band.color'>{{band.name}}</div>)"
        R"(<mmrgraphlines short-rank='1' data-if="band.name != ''" data-class-graph-band-short="band.name != ''" data-attr-rank='band.name' data-attr-data-rank-color='band.color'></mmrgraphlines>)"
        R"(<div data-if="band.floor != ''" data-class-graph-rank-label="band.floor != ''" data-class-mono="band.floor != ''" data-attr-data-rank-color='band.color'>{{band.floor}}</div></div>)"
        R"(<div data-if="mmr_graph.grid_mid != ''" data-class-graph-gridline="mmr_graph.grid_mid != ''" class='graph-boundary' style='left:0;top:0;width:100%'></div>)"
        R"(<div data-if="mmr_graph.grid_mid != ''" data-class-graph-gridline="mmr_graph.grid_mid != ''" class='graph-boundary' style='left:0;bottom:0;width:100%'></div>)"
        R"(<div data-if="mmr_graph.grid_mid != ''" data-class-graph-gridline="mmr_graph.grid_mid != ''" style='left:0;width:100%' data-style-top='mmr_graph.grid_mid'></div>)"
        R"(<div data-if="mmr_graph.grid_mid != ''" class='graph-label' style='right:5dp;top:2dp'>{{mmr_graph.grid_upper}}</div>)"
        R"(<div data-if="mmr_graph.grid_mid != ''" class='graph-label' style='right:5dp' data-style-top='mmr_graph.grid_mid_label'>{{mmr_graph.grid_center}}</div>)"
        R"(<div data-if="mmr_graph.grid_mid != ''" class='graph-label' style='right:5dp;bottom:2dp'>{{mmr_graph.grid_lower}}</div>)"
        R"(<div data-for='boundary : mmr_graph.boundaries' data-attr-class='boundary.css_class' style='left:0;width:100%' data-style-top='boundary.top'>)"
        R"(<div class='graph-rank-rule' data-style-background-color='boundary.color'></div><span class='tooltip-bubble' data-class-below='boundary.below'>{{boundary.tooltip}}</span></div>)"
        R"(<div class='graph-track'>)"
        R"(<div data-for='tick : mmr_graph.ticks' data-attr-class="'graph-tick label mono'" data-style-left='tick.x'>#{{tick.number}}</div>)"
        R"(<mmrgraphlines data-if="mmr_graph.baseline != ''" data-class-graph-baseline="mmr_graph.baseline != ''" dashed='1' data-style-top='mmr_graph.baseline'></mmrgraphlines>)"
        R"(<mmrgraphlines data-for='segment : mmr_graph.segments' data-attr-class="'graph-polyline'" fill-to='1' data-attr-points='segment.points'></mmrgraphlines>)"
        R"(<div data-if="mmr_graph.upgrade_x != ''" data-class-graph-upgrade-divider="mmr_graph.upgrade_x != ''" data-style-left='mmr_graph.upgrade_x'></div>)"
        R"(<mmrgraphupgradelabel data-if="mmr_graph.upgrade_x != ''" data-class-graph-upgrade-label="mmr_graph.upgrade_x != ''" data-style-left='mmr_graph.upgrade_x'>Rating upgrade</mmrgraphupgradelabel>)"
        R"(<div data-if='mmr_graph.has_points' data-attr-class='mmr_graph.halo_class' data-style-left='mmr_graph.halo_x' data-style-top='mmr_graph.halo_y'></div>)"
        R"(<div data-for='point : mmr_graph.points' data-attr-class='point.css_class' data-style-left='point.x' data-style-top='point.y'></div>)"
        R"(<div data-for='point : mmr_graph.points' data-attr-class="'graph-hover-row'" data-style-top='point.y'>)"
        R"(<div class='graph-hit' data-style-left='point.x' data-style-width='point.hit_width' data-style-margin-left='point.hit_margin'></div>)"
        R"(<span class='tooltip-bubble' data-class-below='point.below' data-style-left='point.tooltip_left'>{{point.tooltip}}</span></div></div></mmrgraphlines></div>)";
}

MmrGraphView RmlLiveModel::BuildMmrGraph(const RmlRenderSnapshot& snap, const MmrGraphInput& input) {
    const auto series = ResolveGraphSeries(snap, input.category);
    const auto window = ComputeGraphWindow(static_cast<int>(series.Count()), input.offset, kVisibleGraphMatches);
    const float height = input.height;

    MmrGraphView view;
    view.category = series.playlist;
    view.category_label = MmrLabel(input.category);
    view.mode = input.lifetime ? "Lifetime" : "Session";
    if (input.lifetime_key > 0) view.mode += " (" + GetKeyDisplayName(input.lifetime_key) + ")";
    view.session_title = (input.lifetime ? "Lifetime MMR \xC2\xB7 " : "Session MMR \xC2\xB7 ") + view.category_label;
    if (!snap.graphAccount.empty()) view.viewing_account = "Viewing " + SanitizeRmlText(snap.graphAccountLabel);
    if (window.total > kVisibleGraphMatches) {
        view.pan.value = {std::to_string(window.firstIndex + 1) + '-' + std::to_string(window.firstIndex + window.count) +
                              " of " + std::to_string(window.total),
                          window.canPanOlder, window.canPanNewer};
    }
    view.height = std::to_string(static_cast<int>(std::lround(height))) + "dp";
    if (window.count == 0) {
        if (input.lifetime) {
            view.empty_text = "No saved MMR for " + view.category_label + " yet.";
            view.empty_hint = "Recorded ratings for this playlist will appear here.";
        } else {
            view.empty_text = "No MMR data for " + view.category_label + " this session.";
            view.empty_hint = "Play a match in this playlist to start your graph.";
            if (const auto* account = input.projection->SelectAccount(snap.graphAccount)) {
                size_t mostGames = 0;
                for (const auto& [playlist, other] : account->playlists) {
                    const auto* mode = PlaylistMetadata::FindRatingMode(playlist);
                    if (!mode || mode->category == MmrCategory::Best || (mode->extra && !input.show_extras) ||
                        !other->HasVisibleMatchSamples()) continue;
                    const auto count = other->visible.size() - other->OpeningInRawSamples();
                    if (count <= mostGames) continue;
                    mostGames = count;
                    view.alternate_category = playlist;
                    view.empty_hint = std::string("View your ") + mode->label + " session";
                }
            }
        }
        return view;
    }
    view.has_points = true;
    const auto rankTable = RankTiers::RankThresholdsForPlaylist(series.playlist);
    const float baseline = series.baseline;
    // A session graph starts at the rating from before the first match, so a
    // single game still draws a line from where the session began.
    const bool openingInSamples = series.session && series.session->OpeningInRawSamples();
    const bool sessionStart = !input.lifetime && baseline > 0.0f && window.firstIndex == 0 && !openingInSamples;
    std::array<float, kVisibleGraphMatches + 1> plotStorage;
    const size_t firstMatch = sessionStart ? 1 : 0;
    std::span<const float> plotted;
    if (series.session) {
        if (sessionStart) plotStorage[0] = baseline;
        for (int i = 0; i < window.count; ++i)
            plotStorage[firstMatch + i] = static_cast<float>(series.session->VisibleAt(window.firstIndex + i).mmr);
        plotted = std::span<const float>(plotStorage.data(), window.count + firstMatch);
    } else {
        plotted = series.ratings.subspan(window.firstIndex, window.count);
    }

    const auto [low, high] = std::minmax_element(plotted.begin(), plotted.end());
    float minV = *low;
    float maxV = *high;
    if (maxV == minV) {
        maxV += 15.0f;
        minV -= 15.0f;
    } else {
        const float padding = (maxV - minV) * 0.20f;
        maxV += padding;
        minV -= padding;
    }
    constexpr float xMax = 100.0f;
    constexpr float yMin = 0.0f;
    constexpr float yMax = 100.0f;
    const bool numbered = plotted.size() >= 10;
    const float plotHeight = std::max(1.0f, height - 2.0f - (numbered ? 18.0f : 0.0f));
    RankGraphBands::FitRange(rankTable, plotted.back(), plotHeight, minV, maxV);
    auto yPct = [&](float value) { return yMax - ((value - minV) / (maxV - minV)) * (yMax - yMin); };
    auto xPct = [&](size_t index) { return plotted.size() <= 1 ? xMax : static_cast<float>(index) / static_cast<float>(plotted.size() - 1) * xMax; };

    view.bands = RankGraphBands::Bands(rankTable, minV, maxV, plotHeight, input.roman_numerals);
    if (view.bands.empty()) {
        const float midV = (minV + maxV) * 0.5f;
        view.grid_mid = Percent(yPct(midV));
        view.grid_mid_label = Percent(yPct(midV) + 0.5f);
        view.grid_upper = static_cast<int>(maxV);
        view.grid_center = static_cast<int>(midV);
        view.grid_lower = static_cast<int>(minV);
    }

    view.boundaries = RankGraphBands::Boundaries(rankTable, minV, maxV, plotted.back(), input.roman_numerals);
    // Anchor the dashed line to the named first point, including after a pan.
    view.baseline = Percent(yPct(plotted.front()));
    const auto breakAt = [&](size_t index) {
        if (series.lifetime) {
            const size_t at = window.firstIndex + index;
            return at < series.lifetime->breakBefore.size() && series.lifetime->breakBefore[at];
        }
        return series.session && index >= firstMatch &&
               series.session->visible[window.firstIndex + index - firstMatch].breakBefore;
    };
    for (size_t first = 0; first < plotted.size();) {
        size_t end = first + 1;
        while (end < plotted.size() && !breakAt(end))
            ++end;
        if (end - first > 1 || !series.session) {
            std::ostringstream points;
            for (size_t i = first; i < end; ++i) {
                if (i != first) points << ';';
                points << (xPct(i) / 100.0f) << ',' << (yPct(plotted[i]) / 100.0f);
            }
            view.segments.push_back({std::move(points).str()});
        }
        first = end;
    }

    if (series.lifetime) {
        bool seenLegacy = false;
        const size_t end = std::min(series.lifetime->legacy.size(), static_cast<size_t>(window.firstIndex + window.count));
        for (size_t i = 0; i < end; ++i) {
            if (series.lifetime->legacy[i]) {
                seenLegacy = true;
            } else if (seenLegacy) {
                if (i >= static_cast<size_t>(window.firstIndex)) {
                    const size_t local = i - window.firstIndex;
                    const float x = local > 0 ? (xPct(local - 1) + xPct(local)) * 0.5f : xPct(local);
                    view.upgrade_x = Percent(x);
                }
                break;
            }
        }
    }

    const float hitWidth = plotted.size() > 2 ? xMax / static_cast<float>(plotted.size() - 1) * 0.96f : 0.0f;
    const auto hitWidthStyle = hitWidth > 0.0f ? Percent(hitWidth) : "20dp";
    const auto hitMarginStyle = hitWidth > 0.0f ? '-' + Percent(hitWidth * 0.5f) : "-10dp";
    bool hasFlat = false;
    bool hasMissingDelta = false;
    view.points.reserve(plotted.size());
    const size_t firstGame = window.firstIndex == 0 && (sessionStart || openingInSamples) ? 1 : 0;
    if (numbered) view.ticks.reserve(3);
    for (size_t i = 0; i < plotted.size(); ++i) {
        const int mmr = static_cast<int>(std::lround(plotted[i]));
        const bool isStart = i == 0 && window.firstIndex == 0 && (sessionStart || openingInSamples);
        const bool current = i + 1 == plotted.size();
        const float x = xPct(i);
        bool estimatedValue = false;
        std::string cls;
        std::string tip;
        if (isStart) {
            cls = "start";
            view.first_label = "Start ";
            tip = "Session start \xC2\xB7 " + FormatRatingCell(RatingCellStyle::Graph, mmr, HistoryRatingStatus::Unknown).text;
        } else {
            const size_t valueIndex = i - firstMatch;
            const int game = window.firstIndex + static_cast<int>(valueIndex) + (openingInSamples ? 0 : 1);
            if (numbered && (i == firstGame || i == (firstGame + plotted.size() - 1) / 2 || current))
                view.ticks.push_back({Percent(x), game});
            tip = (input.lifetime ? "Point " : "Game ") + std::to_string(game);
            if (i == 0)
                view.first_label = tip + ": ";
            else if (current)
                view.last_label = window.canPanNewer ? tip + ": " : "Latest ";
            const size_t timeIdx = static_cast<size_t>(window.firstIndex) + valueIndex;
            if (input.lifetime && timeIdx < series.times.size())
                tip += " \xC2\xB7 " + FormatClock(static_cast<int64_t>(series.times[timeIdx]));
            const bool legacy = series.lifetime && timeIdx < series.lifetime->statuses.size() &&
                                series.lifetime->statuses[timeIdx] == HistoryRatingStatus::Legacy;
            std::optional<int> delta;
            bool estimatedDelta = false;
            const auto* sample = series.session ? &series.session->VisibleAt(timeIdx) : nullptr;
            if (sample) {
                delta = sample->matchDelta;
                estimatedDelta = sample->deltaEstimated;
            } else if (series.lifetime && timeIdx < series.lifetime->deltas.size()) {
                delta = series.lifetime->deltas[timeIdx].value;
                estimatedDelta = series.lifetime->deltas[timeIdx].status == HistoryRatingStatus::Estimated;
            }
            if (current && !window.canPanNewer && delta) {
                if (estimatedDelta) view.latest_delta = "~";
                if (*delta > 0) view.latest_delta += '+';
                view.latest_delta += std::to_string(*delta) + " last game";
            }
            hasFlat |= delta == 0;
            hasMissingDelta |= !delta;
            estimatedValue = sample ? sample->valueEstimated
                                    : series.lifetime && timeIdx < series.lifetime->estimated.size() && series.lifetime->estimated[timeIdx];
            cls = delta && *delta > 0 ? "win" : delta && *delta < 0 ? "loss"
                                                                    : "neutral";
            const auto rating = FormatRatingCell(RatingCellStyle::Graph, mmr, legacy ? HistoryRatingStatus::Legacy : HistoryRatingStatus::Unknown,
                                                 delta, estimatedDelta ? HistoryRatingStatus::Estimated : HistoryRatingStatus::Unknown);
            tip += " \xC2\xB7 ";
            tip += rating.text;
            if (rating.legacy) {
                tip += " \xC2\xB7 ";
                tip += kLegacyRatingTooltip;
            } else if (estimatedValue) {
                cls += " estimated";
                tip += !sample || sample->trackerCovered ? " \xC2\xB7 estimated MMR" : " \xC2\xB7 estimated MMR, awaiting confirmation";
            }
        }
        if (i == 0 || current) {
            auto& label = i == 0 ? view.first_label : view.last_label;
            if (estimatedValue) label += '~';
            label += std::to_string(mmr);
        }
        const float y = yPct(plotted[i]);
        view.points.push_back({"graph-point " + cls, Percent(x), Percent(y), hitWidthStyle, hitMarginStyle,
                               Percent(std::clamp(x - 36.0f, 0.0f, 28.0f)), std::move(tip), y < 50.0f});
        if (current) {
            auto& point = view.points.back();
            view.halo_class = "graph-point-halo " + cls;
            view.halo_x = point.x;
            view.halo_y = point.y;
            point.css_class += " current";
        }
    }
    if (hasMissingDelta)
        view.neutral_label = hasFlat ? "No change or unknown" : "Change unknown";
    else if (hasFlat)
        view.neutral_label = "No change";
    return view;
}

bool RmlLiveModel::RefreshMmrGraph(const RmlRenderSnapshot& snap, const ConfigData& config, MmrCategory category, int offset, float heightScale) {
    float height = DashboardLayout::GraphHeight(0.0f);
    if (config.second_monitor_mode) {
        const auto& widgets = config.dashboard_layout.widgets;
        const auto placement = std::find_if(widgets.begin(), widgets.end(), [](const auto& widget) {
            return widget.id == DashboardLayout::WidgetId::MmrGraph;
        });
        if (placement != widgets.end()) height = DashboardLayout::GraphHeight(placement->height);
    }
    MmrGraphInput input{snap.showLifetimeGraph ? nullptr : snap.live->sessionGraph,
                        snap.showLifetimeGraph ? snap.lifetimeMmr.value : nullptr, category, offset,
                        config.key_lifetime_graph, height * heightScale, snap.showLifetimeGraph, config.use_roman_numerals, config.show_extra_playlists};
    const auto& defaultOwner = input.lifetime ? snap.myPrimaryId : input.projection->mmrOwnerPrimaryId;
    const auto& owner = snap.graphAccount.empty() ? defaultOwner : snap.graphAccount;
    if (m_lastMmrGraphInput == input && m_mmrGraphAccount == owner && m_mmrGraphAccountLabel == snap.graphAccountLabel) return false;

    auto next = BuildMmrGraph(snap, input);
    const auto& previous = m_lastMmrGraphInput;
    if (previous && next.has_points && offset == 0 && previous->offset == 0 && previous->category == category &&
        previous->lifetime == input.lifetime && m_mmrGraphAccount == owner) {
        if (input.lifetime && previous->history)
            next.arrival = m_mmrGraph.arrival + AppendedMatch(*previous->history, *input.history);
        else if (!input.lifetime && previous->projection->sessionGeneration == input.projection->sessionGeneration)
            next.arrival = m_mmrGraph.arrival + AppendedMatch(*previous->projection, *input.projection, snap.graphAccount, next.category);
    }
    m_lastMmrGraphInput = std::move(input);
    m_mmrGraphAccount = owner;
    m_mmrGraphAccountLabel = snap.graphAccountLabel;
    if (next == m_mmrGraph) return false;
    m_mmrGraph = std::move(next);
    Dirty("mmr_graph");
    return true;
}

std::string RmlUiController::RenderGraphPanControls() const {
    return kGraphPanRml;
}

std::string RmlUiController::RenderMmrGraph(bool showCategoryBadge, bool showPanControls) {
    std::string rml;
    if (LayoutPresets::Active(m_config, m_config.second_monitor_mode) != LayoutPresets::Mode::Streamer)
        rml = R"(<div class='label' data-if="mmr_graph.viewing_account != ''">{{mmr_graph.viewing_account}}</div>)";
    rml += showCategoryBadge ? R"(<div class='row wrap graph-header'><span class='badge'>{{mmr_graph.category_label}}</span>)"
                             : R"(<div class='row wrap graph-header' data-if='mmr_graph.has_points'>)";
    rml += kGraphKeyRml;
    if (showPanControls) {
        rml += R"(<div class='row graph-navigation' data-if='mmr_graph.pan.size != 0'>)";
        rml += kGraphPanRml;
        rml += "</div>";
    }
    rml += "</div>";
    rml += kGraphWrapRml;
    // The match summary can remount the floating plot before the same frame publishes the result.
    rml += "<mmrgraphlines class='graph-plot' plot='1' arrival='";
    rml += std::to_string(m_liveModel.MmrGraph().arrival);
    rml += "' data-attr-arrival='mmr_graph.arrival'>";
    rml += kGraphPlotRml;
    return rml;
}

void RmlUiController::PanGraph(int direction) {
    if (!m_state || direction == 0) return;
    const auto sampleCount = ResolveGraphSeries(m_snap, m_state->ui.graphMmrCategory).Count();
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
