#include "ui/rml/widgets/RankHistoryChart.hpp"

#include <RmlUi/Core/DataModelHandle.h>

#include <algorithm>
#include <cmath>
#include <ctime>
#include <sstream>

#include "core/accounts/AccountManager.hpp"
#include "core/game/RankTiers.hpp"
#include "ui/Formatting.hpp"
#include "ui/rml/controller/RmlUiHelpers.hpp"
#include "ui/rml/widgets/RankGraphBands.hpp"

using RankGraphBands::Percent;
using RmlUiDetail::CssColor;
using TrackedAccounts::RankObservation;

namespace {
    constexpr size_t kMaxColumns = 72;
    constexpr int64_t kDay = 86400;
    constexpr int64_t kGap = 2 * kDay;

    // Puts each marker above the line, or below it near the top edge or next to the peak label.
    void AddMarks(RankChartView& view, std::span<const RankObservation> line, const auto& xAt, const auto& yAt) {
        constexpr float kTopRoom = 0.16f;
        constexpr float kPeakRoom = 0.12f;
        constexpr float kIconRoom = 0.06f;
        if (line.size() < 2) return;
        const auto peak = std::max_element(line.begin(), line.end(), [](const auto& a, const auto& b) { return a.mmr < b.mmr; });
        const float peakX = xAt(peak->observedAtUnix), peakY = yAt(peak->mmr);
        const bool peakBelow = peakY < kTopRoom;
        view.peaks.push_back({std::string("rank-chart-peak") + (peakBelow ? " below" : "") + (peakX > 0.9f ? " end" : peakX < 0.1f ? " start"
                                                                                                                                   : ""),
                              Percent(peakX * 100.0f),
                              Percent(peakY * 100.0f),
                              {},
                              "Peak " + std::to_string(peak->mmr)});

        int best = 0;
        float lastX = -1.0f;
        for (const auto& step : line) {
            const int tier = RmlUiDetail::TierResourceIndex(ObservedRank(step));
            const bool reached = best > 0 && tier > best;
            best = std::max(best, tier);
            if (!reached) continue;
            const float x = xAt(step.observedAtUnix), y = yAt(step.mmr);
            const bool below = std::abs(x - peakX) < kPeakRoom ? !peakBelow : y < kTopRoom;
            if (lastX >= 0.0f && x - lastX < kIconRoom) view.rank_ups.pop_back();
            lastX = x;
            view.rank_ups.push_back({below ? "rank-chart-up below" : "rank-chart-up", Percent(x * 100.0f), Percent(y * 100.0f), "res://images/Tiers/" + std::to_string(tier) + ".png", {}});
        }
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
    int low = 0, high = 0, current = 0;
    size_t filled = 0;
    std::vector<int64_t> times;
    for (const auto& entry : series) {
        if (entry.observations.empty()) continue;
        if (filled++ == 0) current = entry.observations.back().mmr;
        for (const auto& reading : entry.observations) {
            low = times.empty() ? reading.mmr : std::min(low, reading.mmr);
            high = times.empty() ? reading.mmr : std::max(high, reading.mmr);
            times.push_back(reading.observedAtUnix);
        }
    }
    if (times.empty()) return view;
    view.has_points = true;
    if (filled > 1) std::sort(times.begin(), times.end());
    times.erase(std::unique(times.begin(), times.end()), times.end());
    const int64_t end = times.back();
    const int64_t start = times.front();
    const int64_t span = end - start;
    const auto xAt = [&](int64_t at) { return span == 0 ? 1.0f : static_cast<float>(static_cast<double>(at - start) / span); };
    view.last_reading = LocalTime(end, "%d %b %Y, %H:%M");
    view.stale = nowUnix - end > AccountManagerService::kStaleAfterSeconds;

    // Describe only gaps shared by all series. Each account's own gaps also break its stroke.
    size_t longest = 0;
    for (size_t i = 1; i < times.size(); ++i) {
        const auto duration = times[i] - times[i - 1];
        if (duration >= kGap && (!longest || duration > times[longest] - times[longest - 1])) longest = i;
    }
    if (longest) {
        const auto from = times[longest - 1], to = times[longest];
        view.gap = std::to_string((to - from) / kDay) + " days without readings, " +
                   LocalTime(from, "%d %b %Y") + " to " + LocalTime(to, "%d %b %Y") + ".";
    }

    const float padding = high == low ? 15.0f : static_cast<float>(high - low) * 0.20f;
    float minV = static_cast<float>(low) - padding;
    float maxV = static_cast<float>(high) + padding;
    constexpr float kAxisHeight = 18.0f;
    const float plotHeight = std::max(1.0f, height - 2.0f - kAxisHeight);
    const auto table = RankTiers::RankThresholdsForPlaylist(playlist);
    RankGraphBands::FitRange(table, static_cast<float>(current), plotHeight, minV, maxV);
    const auto yAt = [&](int mmr) { return 1.0f - (static_cast<float>(mmr) - minV) / (maxV - minV); };

    view.bands = RankGraphBands::Bands(table, minV, maxV, plotHeight, romanNumerals);
    view.boundaries = RankGraphBands::Boundaries(table, minV, maxV, static_cast<float>(current), romanNumerals);
    if (view.bands.empty()) {
        for (const float at : {0.12f, 0.5f, 0.88f})
            view.grid.push_back({Percent(at * 100.0f), std::to_string(static_cast<int>(std::lround(maxV - at * (maxV - minV))))});
    }

    const char* tickFormat = span > 0 && span < 120                           ? "%H:%M:%S"
                             : span < 4 * kDay                                ? "%d %b %H:%M"
                             : LocalTime(start, "%Y") != LocalTime(end, "%Y") ? "%d %b %Y"
                                                                              : "%d %b";
    const std::string last = LocalTime(end, tickFormat);
    if (span > 0) {
        view.ticks.push_back({"rank-chart-tick label first", "0%", LocalTime(start, tickFormat)});
        const std::string middle = LocalTime(start + span / 2, tickFormat);
        if (middle != view.ticks.front().text && middle != last)
            view.ticks.push_back({"rank-chart-tick label middle", "50%", middle});
    }
    view.ticks.push_back({"rank-chart-tick label last", "100%", last});

    for (const auto& entry : series) {
        const auto line = entry.observations;
        if (line.empty()) continue;
        const auto dot = [&](const RankObservation& reading) -> RankChartView::End {
            return {Percent(xAt(reading.observedAtUnix) * 100.0f), Percent(yAt(reading.mmr) * 100.0f), entry.color};
        };
        for (size_t begin = 0; begin < line.size();) {
            size_t stop = begin + 1;
            while (stop < line.size() && line[stop].observedAtUnix - line[stop - 1].observedAtUnix < kGap)
                ++stop;
            if (xAt(line[begin].observedAtUnix) < xAt(line[stop - 1].observedAtUnix)) {
                std::ostringstream points;
                points.precision(9);
                for (size_t i = begin; i < stop; ++i) {
                    const float x = xAt(line[i].observedAtUnix);
                    // The curve renderer needs strictly increasing x, including after float conversion.
                    if (i + 1 < stop && x == xAt(line[i + 1].observedAtUnix)) continue;
                    points << x << ',' << yAt(line[i].mmr) << ';';
                }
                view.lines.push_back({"graph-polyline", entry.color, std::move(points).str(), filled == 1 ? "1" : "0"});
                if (begin > 0) view.breaks.push_back(dot(line[begin]));
            }
            if (stop < line.size()) view.breaks.push_back(dot(line[stop - 1]));
            begin = stop;
        }
        view.ends.push_back(dot(line.back()));
    }
    view.single = series.size() == 1;
    if (view.single) AddMarks(view, series.front().observations, xAt, yAt);
    if (times.size() > kMaxColumns) {
        std::vector<int64_t> kept;
        kept.reserve(kMaxColumns);
        for (size_t i = 0; i < kMaxColumns; ++i)
            kept.push_back(times[i * (times.size() - 1) / (kMaxColumns - 1)]);
        times = std::move(kept);
    }
    view.columns.reserve(times.size());
    for (size_t i = 0; i < times.size(); ++i) {
        const float x = xAt(times[i]) * 100.0f;
        const float left = i == 0 ? 0.0f : (xAt(times[i - 1]) * 100.0f + x) / 2.0f;
        const float right = i + 1 < times.size() ? (xAt(times[i + 1]) * 100.0f + x) / 2.0f : 100.0f;
        auto& column = view.columns.emplace_back();
        column.css_class = x > 50.0f ? "rank-chart-column end" : "rank-chart-column";
        column.left = Percent(left);
        column.width = Percent(right - left);
        column.at = Percent(right > left ? (x - left) / (right - left) * 100.0f : 100.0f);
        column.time = LocalTime(times[i], span < 120 ? "%d %b %Y, %H:%M:%S" : "%d %b %Y, %H:%M");
        for (const auto& entry : series) {
            const auto line = entry.observations;
            const auto after = std::upper_bound(line.begin(), line.end(), times[i], [](int64_t at, const auto& reading) { return at < reading.observedAtUnix; });
            if (after == line.begin()) continue;
            const auto reading = std::prev(after);
            const auto& observation = *reading;
            const auto age = times[i] - observation.observedAtUnix;
            const std::string rank = ObservedRank(observation);
            auto& row = column.rows.emplace_back();
            row.color = entry.color;
            row.label = entry.label;
            row.mmr = std::to_string(observation.mmr);
            row.rank = Format::RankTier(rank, romanNumerals);
            row.rank_color = CssColor(Format::RankColor(rank));
            row.y = Percent(yAt(observation.mmr) * 100.0f);
            row.dot_class = age == 0 ? "rank-chart-dot" : "rank-chart-dot off";
            row.change_class = "mono rank-chart-change";
            if (age > 0) {
                row.earlier = age >= kDay   ? std::to_string(age / kDay) + "d earlier"
                              : age >= 3600 ? std::to_string(age / 3600) + "h earlier"
                              : age >= 60   ? std::to_string(age / 60) + "m earlier"
                                            : std::to_string(age) + "s earlier";
            } else if (reading != line.begin() && std::prev(reading)->mmr != observation.mmr) {
                const int change = observation.mmr - std::prev(reading)->mmr;
                row.change = (change > 0 ? "+" : "") + std::to_string(change);
                row.change_class += change > 0 ? " win" : " loss";
            }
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
    auto mark = constructor.RegisterStruct<Chart::Mark>();
    auto row = constructor.RegisterStruct<Chart::Row>();
    auto column = constructor.RegisterStruct<Chart::Column>();
    auto chart = constructor.RegisterStruct<Chart>();
    return tick && grid && line && end && mark && row && column && chart &&
           mark.RegisterMember("css_class", &Chart::Mark::css_class) &&
           mark.RegisterMember("x", &Chart::Mark::x) &&
           mark.RegisterMember("y", &Chart::Mark::y) &&
           mark.RegisterMember("icon", &Chart::Mark::icon) &&
           mark.RegisterMember("text", &Chart::Mark::text) &&
           constructor.RegisterArray<std::vector<Chart::Mark>>() &&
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
           row.RegisterMember("dot_class", &Chart::Row::dot_class) &&
           row.RegisterMember("earlier", &Chart::Row::earlier) &&
           row.RegisterMember("y", &Chart::Row::y) &&
           constructor.RegisterArray<decltype(Chart::Column::rows)>() &&
           column.RegisterMember("css_class", &Chart::Column::css_class) &&
           column.RegisterMember("left", &Chart::Column::left) &&
           column.RegisterMember("width", &Chart::Column::width) &&
           column.RegisterMember("at", &Chart::Column::at) &&
           column.RegisterMember("time", &Chart::Column::time) &&
           column.RegisterMember("rows", &Chart::Column::rows) &&
           constructor.RegisterArray<decltype(Chart::columns)>() &&
           chart.RegisterMember("has_points", &Chart::has_points) &&
           chart.RegisterMember("last_reading", &Chart::last_reading) &&
           chart.RegisterMember("stale", &Chart::stale) &&
           chart.RegisterMember("gap", &Chart::gap) &&
           chart.RegisterMember("breaks", &Chart::breaks) &&
           chart.RegisterMember("single", &Chart::single) &&
           chart.RegisterMember("peaks", &Chart::peaks) &&
           chart.RegisterMember("rank_ups", &Chart::rank_ups) &&
           chart.RegisterMember("bands", &Chart::bands) &&
           chart.RegisterMember("boundaries", &Chart::boundaries) &&
           chart.RegisterMember("grid", &Chart::grid) &&
           chart.RegisterMember("ticks", &Chart::ticks) &&
           chart.RegisterMember("lines", &Chart::lines) &&
           chart.RegisterMember("ends", &Chart::ends) &&
           chart.RegisterMember("columns", &Chart::columns);
}
