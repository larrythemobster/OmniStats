#include "ui/rml/widgets/RankHistoryChart.hpp"

#include <RmlUi/Core/DataModelHandle.h>

#include <algorithm>
#include <cmath>
#include <ctime>
#include <sstream>

#include "core/game/RankTiers.hpp"
#include "ui/Formatting.hpp"
#include "ui/rml/controller/RmlUiHelpers.hpp"
#include "ui/rml/widgets/RankGraphBands.hpp"

using RankGraphBands::Percent;
using RmlUiDetail::CssColor;
using TrackedAccounts::RankObservation;

namespace {
    constexpr size_t kMaxColumns = 72;
    constexpr size_t kTicks = 4;

    struct Step {
        int64_t at = 0;
        int64_t lastSeen = 0;
        const RankObservation* observation = nullptr;
    };

    std::vector<Step> Steps(std::span<const RankObservation> observations) {
        std::vector<Step> steps;
        for (const auto& observation : observations) {
            if (!steps.empty() && steps.back().observation->mmr == observation.mmr)
                steps.back().lastSeen = observation.observedAtUnix;
            else
                steps.push_back({observation.observedAtUnix, observation.observedAtUnix, &observation});
        }
        return steps;
    }

    std::string LocalTime(int64_t unixSeconds, const char* format) {
        const std::time_t time = static_cast<std::time_t>(unixSeconds);
        std::tm local{};
        char buffer[48]{};
        if (localtime_s(&local, &time) == 0) std::strftime(buffer, sizeof(buffer), format, &local);
        return buffer;
    }
}

std::string ObservedRank(const RankObservation& observation) {
    if (!observation.rankTier.empty() && !observation.rankTier.starts_with("Unranked")) return observation.rankTier;
    return RankTiers::GetRankTierForPlaylistMmr(observation.playlistKey, observation.mmr);
}

RankChartView BuildRankChart(std::span<const RankChartSeries> series, const std::string& playlist, int64_t nowUnix,
                             float height, bool romanNumerals) {
    RankChartView view;
    std::vector<std::vector<Step>> steps;
    steps.reserve(series.size());
    int64_t start = nowUnix, end = nowUnix;
    int low = 0, high = 0, current = 0;
    for (const auto& entry : series) {
        const auto& line = steps.emplace_back(Steps(entry.observations));
        for (const auto& step : line) {
            const int mmr = step.observation->mmr;
            low = view.has_points ? std::min(low, mmr) : mmr;
            high = view.has_points ? std::max(high, mmr) : mmr;
            start = std::min(start, step.at);
            end = std::max(end, step.lastSeen);
            view.has_points = true;
        }
        if (current == 0 && !line.empty()) current = line.back().observation->mmr;
    }
    if (!view.has_points) return view;
    start = std::min(start, end - 3600);
    const int64_t span = end - start;
    const int64_t gap = std::clamp<int64_t>(span / 4, 4 * 3600, 14 * 86400);

    const float padding = high == low ? 15.0f : static_cast<float>(high - low) * 0.20f;
    float minV = static_cast<float>(low) - padding;
    float maxV = static_cast<float>(high) + padding;
    constexpr float kAxisHeight = 18.0f;
    const float plotHeight = std::max(1.0f, height - 2.0f - kAxisHeight);
    const auto table = RankTiers::RankThresholdsForPlaylist(playlist);
    RankGraphBands::FitRange(table, static_cast<float>(current), plotHeight, minV, maxV);
    const auto xAt = [&](int64_t at) { return static_cast<float>(static_cast<double>(at - start) / static_cast<double>(span)); };
    const auto yAt = [&](int mmr) { return 1.0f - (static_cast<float>(mmr) - minV) / (maxV - minV); };

    view.bands = RankGraphBands::Bands(table, minV, maxV, plotHeight, romanNumerals);
    view.boundaries = RankGraphBands::Boundaries(table, minV, maxV, static_cast<float>(current), romanNumerals);
    if (view.bands.empty()) {
        for (const float at : {0.12f, 0.5f, 0.88f})
            view.grid.push_back({Percent(at * 100.0f), std::to_string(static_cast<int>(std::lround(maxV - at * (maxV - minV))))});
    }

    const char* tickFormat = span < 36 * 3600     ? "%H:%M"
                             : span < 4 * 86400   ? "%d %b %H:%M"
                             : span < 300 * 86400 ? "%d %b"
                                                  : "%b %Y";
    for (size_t i = 0; i < kTicks; ++i) {
        const float x = static_cast<float>(i) / static_cast<float>(kTicks - 1);
        view.ticks.push_back({i == 0 ? "rank-chart-tick label first" : i + 1 == kTicks ? "rank-chart-tick label last"
                                                                                       : "rank-chart-tick label",
                              Percent(x * 100.0f),
                              i + 1 == kTicks && nowUnix - end < 60 ? "Now" : LocalTime(start + static_cast<int64_t>(x * static_cast<float>(span)), tickFormat)});
    }

    const size_t filled = std::count_if(steps.begin(), steps.end(), [](const auto& line) { return !line.empty(); });
    std::vector<int64_t> times;
    for (size_t s = 0; s < series.size(); ++s) {
        const auto& line = steps[s];
        if (line.empty()) continue;
        std::ostringstream solid;
        size_t solidPoints = 0;
        const auto add = [&](int64_t at, int mmr) {
            if (solidPoints++) solid << ';';
            solid << xAt(at) << ',' << yAt(mmr);
        };
        const auto flush = [&] {
            if (solidPoints > 1) view.lines.push_back({"graph-polyline", series[s].color, solid.str(), filled == 1 ? "1" : "0"});
            solid.str({});
            solidPoints = 0;
        };
        for (size_t i = 0; i < line.size(); ++i) {
            const auto& step = line[i];
            const int mmr = step.observation->mmr;
            const bool last = i + 1 == line.size();
            const int64_t until = last ? end : line[i + 1].at;
            const int nextMmr = last ? mmr : line[i + 1].observation->mmr;
            times.push_back(step.at);
            add(step.at, mmr);
            if (until - step.lastSeen <= gap) {
                if (last) add(until, mmr);
                continue;
            }
            if (step.lastSeen > step.at) add(step.lastSeen, mmr);
            flush();
            std::ostringstream held;
            held << xAt(step.lastSeen) << ',' << yAt(mmr) << ';' << xAt(until) << ',' << yAt(nextMmr);
            view.lines.push_back({"graph-polyline held", series[s].color, held.str(), "0"});
        }
        flush();
        view.ends.push_back({"100%", Percent(yAt(line.back().observation->mmr) * 100.0f), series[s].color});
    }

    std::sort(times.begin(), times.end());
    times.erase(std::unique(times.begin(), times.end()), times.end());
    if (times.size() > kMaxColumns) {
        std::vector<int64_t> kept;
        kept.reserve(kMaxColumns);
        for (size_t i = 0; i < kMaxColumns; ++i)
            kept.push_back(times[i * (times.size() - 1) / (kMaxColumns - 1)]);
        times = std::move(kept);
    }
    std::vector<int> previous(series.size(), 0);
    view.columns.reserve(times.size());
    for (size_t i = 0; i < times.size(); ++i) {
        const float left = xAt(times[i]) * 100.0f;
        const float right = i + 1 < times.size() ? xAt(times[i + 1]) * 100.0f : 100.0f;
        auto& column = view.columns.emplace_back();
        column.css_class = left > 50.0f ? "rank-chart-column end" : "rank-chart-column";
        column.left = Percent(left);
        column.width = Percent(right - left);
        column.time = LocalTime(times[i], "%a %d %b, %H:%M");
        for (size_t s = 0; s < series.size(); ++s) {
            const auto& line = steps[s];
            const auto after = std::upper_bound(line.begin(), line.end(), times[i], [](int64_t at, const Step& step) { return at < step.at; });
            if (after == line.begin()) continue;
            const auto& observation = *std::prev(after)->observation;
            const std::string rank = ObservedRank(observation);
            auto& row = column.rows.emplace_back();
            row.color = series[s].color;
            row.label = series[s].label;
            row.mmr = std::to_string(observation.mmr);
            row.rank = Format::RankTier(rank, romanNumerals);
            row.rank_color = CssColor(Format::RankColor(rank));
            row.y = Percent(yAt(observation.mmr) * 100.0f);
            row.change_class = "mono rank-chart-change";
            if (previous[s] > 0 && previous[s] != observation.mmr) {
                const int change = observation.mmr - previous[s];
                row.change = (change > 0 ? "+" : "") + std::to_string(change);
                row.change_class += change > 0 ? " win" : " loss";
            }
            previous[s] = observation.mmr;
        }
    }
    return view;
}

bool RegisterRankChart(Rml::DataModelConstructor& constructor) {
    using Chart = RankChartView;
    auto tick = constructor.RegisterStruct<Chart::Tick>();
    auto grid = constructor.RegisterStruct<Chart::GridLine>();
    auto line = constructor.RegisterStruct<Chart::Line>();
    auto end = constructor.RegisterStruct<Chart::End>();
    auto row = constructor.RegisterStruct<Chart::Row>();
    auto column = constructor.RegisterStruct<Chart::Column>();
    auto chart = constructor.RegisterStruct<Chart>();
    return tick && grid && line && end && row && column && chart &&
           tick.RegisterMember("css_class", &Chart::Tick::css_class) &&
           tick.RegisterMember("x", &Chart::Tick::x) &&
           tick.RegisterMember("text", &Chart::Tick::text) &&
           constructor.RegisterArray<decltype(Chart::ticks)>() &&
           grid.RegisterMember("top", &Chart::GridLine::top) &&
           grid.RegisterMember("label", &Chart::GridLine::label) &&
           constructor.RegisterArray<decltype(Chart::grid)>() &&
           line.RegisterMember("css_class", &Chart::Line::css_class) &&
           line.RegisterMember("color", &Chart::Line::color) &&
           line.RegisterMember("points", &Chart::Line::points) &&
           line.RegisterMember("fill", &Chart::Line::fill) &&
           constructor.RegisterArray<decltype(Chart::lines)>() &&
           end.RegisterMember("x", &Chart::End::x) &&
           end.RegisterMember("y", &Chart::End::y) &&
           end.RegisterMember("color", &Chart::End::color) &&
           constructor.RegisterArray<decltype(Chart::ends)>() &&
           row.RegisterMember("color", &Chart::Row::color) &&
           row.RegisterMember("label", &Chart::Row::label) &&
           row.RegisterMember("mmr", &Chart::Row::mmr) &&
           row.RegisterMember("rank", &Chart::Row::rank) &&
           row.RegisterMember("rank_color", &Chart::Row::rank_color) &&
           row.RegisterMember("change", &Chart::Row::change) &&
           row.RegisterMember("change_class", &Chart::Row::change_class) &&
           row.RegisterMember("y", &Chart::Row::y) &&
           constructor.RegisterArray<decltype(Chart::Column::rows)>() &&
           column.RegisterMember("css_class", &Chart::Column::css_class) &&
           column.RegisterMember("left", &Chart::Column::left) &&
           column.RegisterMember("width", &Chart::Column::width) &&
           column.RegisterMember("time", &Chart::Column::time) &&
           column.RegisterMember("rows", &Chart::Column::rows) &&
           constructor.RegisterArray<decltype(Chart::columns)>() &&
           chart.RegisterMember("has_points", &Chart::has_points) &&
           chart.RegisterMember("bands", &Chart::bands) &&
           chart.RegisterMember("boundaries", &Chart::boundaries) &&
           chart.RegisterMember("grid", &Chart::grid) &&
           chart.RegisterMember("ticks", &Chart::ticks) &&
           chart.RegisterMember("lines", &Chart::lines) &&
           chart.RegisterMember("ends", &Chart::ends) &&
           chart.RegisterMember("columns", &Chart::columns);
}
