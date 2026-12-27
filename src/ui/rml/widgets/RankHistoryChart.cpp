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
        const RankObservation* observation = nullptr;
    };

    // Maps time to 0..1. Each interval between readings keeps its order but is held to 0.5-1.5x the median.
    class TimeAxis {
      public:
        explicit TimeAxis(std::vector<int64_t> times) : m_times(std::move(times)), m_x(m_times.size(), 0.0f) {
            std::vector<int64_t> lengths;
            lengths.reserve(m_times.size() - 1);
            for (size_t i = 1; i < m_times.size(); ++i)
                lengths.push_back(m_times[i] - m_times[i - 1]);
            const auto middle = lengths.begin() + static_cast<std::ptrdiff_t>((lengths.size() - 1) / 2);
            std::nth_element(lengths.begin(), middle, lengths.end());
            const double median = static_cast<double>(*middle);
            double total = 0.0;
            std::vector<double> ends(m_times.size(), 0.0);
            for (size_t i = 1; i < m_times.size(); ++i) {
                const double length = static_cast<double>(m_times[i] - m_times[i - 1]);
                ends[i] = total += std::clamp(length, median * 0.5, median * 1.5);
                m_shortened = m_shortened || length > median * 4.5;
            }
            for (size_t i = 1; i < m_times.size(); ++i)
                m_x[i] = static_cast<float>(ends[i] / total);
        }

        float X(int64_t at) const {
            const size_t i = Segment(std::upper_bound(m_times.begin(), m_times.end(), at) - m_times.begin());
            const double t = static_cast<double>(at - m_times[i - 1]) / static_cast<double>(m_times[i] - m_times[i - 1]);
            return std::lerp(m_x[i - 1], m_x[i], static_cast<float>(t));
        }

        int64_t At(float x) const {
            const size_t i = Segment(std::upper_bound(m_x.begin(), m_x.end(), x) - m_x.begin());
            const double t = static_cast<double>(x - m_x[i - 1]) / static_cast<double>(m_x[i] - m_x[i - 1]);
            return m_times[i - 1] + static_cast<int64_t>(t * static_cast<double>(m_times[i] - m_times[i - 1]));
        }

        bool Shortened() const {
            return m_shortened;
        }

      private:
        size_t Segment(std::ptrdiff_t upper) const {
            return static_cast<size_t>(std::clamp<std::ptrdiff_t>(upper, 1, static_cast<std::ptrdiff_t>(m_times.size()) - 1));
        }

        std::vector<int64_t> m_times;
        std::vector<float> m_x;
        bool m_shortened = false;
    };

    std::vector<Step> Steps(std::span<const RankObservation> observations) {
        std::vector<Step> steps;
        for (const auto& observation : observations) {
            if (steps.empty() || steps.back().observation->mmr != observation.mmr)
                steps.push_back({observation.observedAtUnix, &observation});
        }
        return steps;
    }

    // Puts each marker above the line, or below it near the top edge or next to the peak label.
    void AddMarks(RankChartView& view, std::span<const Step> line, const auto& xAt, const auto& yAt) {
        constexpr float kTopRoom = 0.16f;
        constexpr float kPeakRoom = 0.12f;
        constexpr float kIconRoom = 0.06f;
        if (line.size() < 2) return;
        const auto peak = std::max_element(line.begin(), line.end(), [](const Step& a, const Step& b) { return a.observation->mmr < b.observation->mmr; });
        const float peakX = xAt(peak->at), peakY = yAt(peak->observation->mmr);
        const bool peakBelow = peakY < kTopRoom;
        view.peaks.push_back({std::string("rank-chart-peak") + (peakBelow ? " below" : "") + (peakX > 0.9f ? " end" : peakX < 0.1f ? " start"
                                                                                                                                   : ""),
                              Percent(peakX * 100.0f),
                              Percent(peakY * 100.0f),
                              {},
                              "Peak " + std::to_string(peak->observation->mmr)});

        int best = 0;
        float lastX = -1.0f;
        for (const auto& step : line) {
            const int tier = RmlUiDetail::TierResourceIndex(ObservedRank(*step.observation));
            const bool reached = best > 0 && tier > best;
            best = std::max(best, tier);
            if (!reached) continue;
            const float x = xAt(step.at), y = yAt(step.observation->mmr);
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
    std::vector<std::vector<Step>> steps;
    steps.reserve(series.size());
    int64_t start = nowUnix, end = nowUnix;
    int low = 0, high = 0, current = 0;
    std::vector<int64_t> times;
    for (const auto& entry : series) {
        const auto& line = steps.emplace_back(Steps(entry.observations));
        for (const auto& step : line) {
            const int mmr = step.observation->mmr;
            low = view.has_points ? std::min(low, mmr) : mmr;
            high = view.has_points ? std::max(high, mmr) : mmr;
            start = std::min(start, step.at);
            times.push_back(step.at);
            view.has_points = true;
        }
        if (!line.empty()) end = std::max(end, entry.observations.back().observedAtUnix);
        if (current == 0 && !line.empty()) current = line.back().observation->mmr;
    }
    if (!view.has_points) return view;
    start = std::min(start, end - 3600);
    const int64_t span = end - start;
    std::sort(times.begin(), times.end());
    times.erase(std::unique(times.begin(), times.end()), times.end());
    auto marks = times;
    if (marks.front() != start) marks.insert(marks.begin(), start);
    if (marks.back() != end) marks.push_back(end);
    const TimeAxis axis(std::move(marks));
    view.shortened = axis.Shortened();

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

    const char* tickFormat = span < 36 * 3600     ? "%H:%M"
                             : span < 4 * 86400   ? "%d %b %H:%M"
                             : span < 300 * 86400 ? "%d %b"
                                                  : "%b %Y";
    const std::string endLabel = nowUnix - end < 60 ? "Now" : LocalTime(end, tickFormat);
    view.ticks.push_back({"rank-chart-tick label first", "0%", LocalTime(start, tickFormat)});
    for (size_t i = 1; i + 1 < kTicks; ++i) {
        const float x = static_cast<float>(i) / static_cast<float>(kTicks - 1);
        std::string text = LocalTime(axis.At(x), tickFormat);
        if (text != view.ticks.back().text && text != endLabel) view.ticks.push_back({"rank-chart-tick label", Percent(x * 100.0f), std::move(text)});
    }
    view.ticks.push_back({"rank-chart-tick label last", "100%", endLabel});

    const size_t filled = std::count_if(steps.begin(), steps.end(), [](const auto& line) { return !line.empty(); });
    for (size_t s = 0; s < series.size(); ++s) {
        const auto& line = steps[s];
        if (line.empty()) continue;
        std::ostringstream points;
        for (const auto& step : line)
            points << axis.X(step.at) << ',' << yAt(step.observation->mmr) << ';';
        const float lastY = yAt(line.back().observation->mmr);
        if (line.back().at < end) points << "1," << lastY;
        if (line.size() > 1 || line.back().at < end)
            view.lines.push_back({"graph-polyline", series[s].color, points.str(), filled == 1 ? "1" : "0"});
        view.ends.push_back({"100%", Percent(lastY * 100.0f), series[s].color});
    }
    view.single = series.size() == 1;
    if (view.single) AddMarks(view, steps.front(), [&](int64_t at) { return axis.X(at); }, yAt);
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
        const float x = axis.X(times[i]) * 100.0f;
        const float left = i == 0 ? 0.0f : (axis.X(times[i - 1]) * 100.0f + x) / 2.0f;
        const float right = i + 1 < times.size() ? (axis.X(times[i + 1]) * 100.0f + x) / 2.0f : 100.0f;
        auto& column = view.columns.emplace_back();
        column.css_class = x > 50.0f ? "rank-chart-column end" : "rank-chart-column";
        column.left = Percent(left);
        column.width = Percent(right - left);
        column.at = Percent(right > left ? (x - left) / (right - left) * 100.0f : 100.0f);
        column.time = LocalTime(times[i], "%a %d %b, %H:%M");
        for (size_t s = 0; s < series.size(); ++s) {
            const auto& line = steps[s];
            const auto after = std::upper_bound(line.begin(), line.end(), times[i], [](int64_t at, const Step& step) { return at < step.at; });
            if (after == line.begin()) continue;
            const auto& observation = *std::prev(after)->observation;
            const bool changedHere = std::prev(after)->at == times[i];
            const std::string rank = ObservedRank(observation);
            auto& row = column.rows.emplace_back();
            row.color = series[s].color;
            row.label = series[s].label;
            row.mmr = std::to_string(observation.mmr);
            row.rank = Format::RankTier(rank, romanNumerals);
            row.rank_color = CssColor(Format::RankColor(rank));
            row.y = Percent(yAt(observation.mmr) * 100.0f);
            row.dot_class = changedHere ? "rank-chart-dot" : "rank-chart-dot off";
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
           chart.RegisterMember("shortened", &Chart::shortened) &&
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
