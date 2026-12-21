#include "ui/rml/widgets/RecapGraph.hpp"

#include "core/game/PlaylistMetadata.hpp"
#include "core/game/RankTiers.hpp"
#include "core/state/SessionTypes.hpp"
#include "ui/Formatting.hpp"

#include <algorithm>
#include <cmath>
#include <format>
#include <iterator>
#include <limits>
#include <ranges>

namespace RecapGraph {
    namespace {
        using Status = HistoryRatingStatus;
        using Threshold = RankProgress::Threshold;

        bool InPlaylist(const MatchRow& match, std::string_view playlist) {
            if (PlaylistMetadata::HasAuthoritativeId(match.playlistId)) {
                const auto* info = PlaylistMetadata::Find(match.playlistId);
                return info && playlist == info->mmrKey;
            }
            return (match.gamemode.empty() || match.gamemode == playlist) && (match.ranked || playlist == "casual");
        }

        bool Known(std::optional<int> rating, Status status) {
            return rating && *rating > 0 && status != Status::Unknown;
        }

        bool HasDelta(const MatchRow& match) {
            return match.mmrDelta && match.mmrDeltaStatus != Status::Unknown;
        }

        void SetStart(Plot& plot, const MatchRow& first) {
            if (Known(first.mmrBefore, first.mmrBeforeStatus)) {
                plot.start = first.mmrBefore;
                plot.startEstimated = first.mmrBeforeStatus == Status::Estimated;
            } else if (!first.mmrBefore && Known(first.mmrAfter, first.mmrAfterStatus) && HasDelta(first)) {
                const auto before = static_cast<int64_t>(*first.mmrAfter) - *first.mmrDelta;
                if (before <= 0 || before > std::numeric_limits<int>::max()) return;
                plot.start = static_cast<int>(before);
                plot.startEstimated = first.mmrAfterStatus == Status::Estimated || first.mmrDeltaStatus == Status::Estimated;
            }
        }

        // The ledger withholds the delta when the two sides are not comparable, even if both exist.
        bool Connected(const MatchRow& match, int previous) {
            if (!HasDelta(match) || *match.mmrAfter - previous != *match.mmrDelta) return false;
            return !match.mmrBefore || (match.mmrBeforeStatus != Status::Unknown && *match.mmrBefore == previous);
        }

        struct Run {
            size_t first, last; // 0 is the opening rating, games are 1-based.
            int low, high;
        };

        std::string Percent(double position) {
            return std::format("{:.6g}%", 100.0 * position);
        }

        double Y(const Plot& plot, int mmr) {
            return static_cast<double>(plot.high - mmr) / (plot.high - plot.low);
        }

        bool TierStart(const Threshold& threshold) {
            return !threshold.division[0] || std::string_view(threshold.division) == "Div I";
        }

        void AddBoundaries(Plot& plot, std::span<const Run> runs, std::string_view playlist, int latest, bool roman) {
            if (runs.empty()) return;
            std::vector<const Threshold*> crossed;
            const Threshold* finalTier = nullptr;
            for (const auto& entry : RankTiers::RankThresholdsForPlaylist(playlist)) {
                if (TierStart(entry) && entry.minMmr <= latest) finalTier = &entry;
                if (entry.minMmr <= plot.low || entry.minMmr > plot.high) continue;
                if (std::ranges::any_of(runs, [&](const Run& run) { return run.low < entry.minMmr && entry.minMmr <= run.high; }))
                    crossed.push_back(&entry);
            }
            if (crossed.empty()) return;
            std::ranges::sort(crossed, [latest](const Threshold* a, const Threshold* b) {
                if (TierStart(*a) != TierStart(*b)) return TierStart(*a);
                return std::abs(a->minMmr - latest) < std::abs(b->minMmr - latest);
            });

            // Keep the actual extrema unless the main crossing would overlap an axis label.
            const int focus = crossed.front()->minMmr;
            const int margin = static_cast<int>(std::ceil((plot.high - plot.low) / 5.0));
            plot.low = std::min(plot.low, focus - margin);
            plot.high = std::max(plot.high, focus + margin);
            const double span = plot.high - plot.low;
            for (const auto* entry : crossed) {
                const int mmr = entry->minMmr;
                const double y = Y(plot, mmr);
                // A centered two-line rank label needs 32dp on the 160dp minimum plot.
                if (y < 0.16 || y > 0.84) continue;
                if (std::ranges::any_of(plot.boundaries, [&](const Boundary& b) { return std::abs(b.mmr - mmr) < span * 0.21; }))
                    continue;
                auto& boundary = plot.boundaries.emplace_back();
                boundary.mmr = mmr;
                boundary.newTier = entry == finalTier;
                boundary.y = Percent(y);
                boundary.label = Format::RankTier(entry->tier, roman);
                boundary.shortLabel = Format::AbbreviateRank(entry->tier);
                if (entry->division[0]) {
                    const auto division = Format::RankTier(entry->division, roman);
                    boundary.label += ' ';
                    boundary.label += division;
                    if (!TierStart(*entry)) boundary.shortLabel.append(division, 3); // Drop "Div", keep the space.
                }
            }
        }
    } // namespace

    Plot Build(std::span<const MatchRow> rows, std::string_view playlist, bool roman, float widthDp, std::span<const int> indices) {
        const auto matches = std::views::iota(size_t{0}, indices.empty() ? rows.size() : indices.size()) |
                             std::views::transform([&](size_t i) -> const MatchRow& { return rows[indices.empty() ? i : indices[i]]; });
        Plot plot;
        if (matches.empty()) return plot;
        plot.points.resize(matches.size());
        const bool supported = PlaylistMetadata::FindRatingMode(playlist) && playlist != "best";
        if (supported && InPlaylist(matches.front(), playlist)) SetStart(plot, matches.front());
        int latest = plot.start.value_or(0);
        plot.low = plot.high = latest;
        plot.hasRatings = plot.start.has_value();
        std::vector<Run> runs;
        std::optional<int> previous = plot.start;
        for (size_t i = 0; i < matches.size(); ++i) {
            const auto& match = matches[i];
            if (!supported || !Known(match.mmrAfter, match.mmrAfterStatus) || !InPlaylist(match, playlist)) {
                previous.reset();
                continue;
            }
            plot.points[i].rated = true;
            latest = *match.mmrAfter;
            plot.low = plot.hasRatings ? std::min(plot.low, latest) : latest;
            plot.high = std::max(plot.high, latest);
            plot.hasRatings = true;
            if (previous && Connected(match, *previous) && (i == 0 || matches[i - 1].beforeRatingUpgrade == match.beforeRatingUpgrade)) {
                if (runs.empty() || runs.back().last != i) runs.push_back({i, i, *previous, *previous});
                auto& run = runs.back();
                run.last = i + 1;
                run.low = std::min(run.low, latest);
                run.high = std::max(run.high, latest);
            }
            previous = latest;
        }
        plot.finish = previous;
        plot.finishEstimated = plot.finish && matches.back().mmrAfterStatus == Status::Estimated;
        if (plot.hasRatings && plot.high == plot.low) {
            plot.low -= 15;
            plot.high += 15;
        } else {
            AddBoundaries(plot, runs, playlist, latest, roman);
        }

        const size_t offset = plot.start ? 0 : 1;
        const size_t intervals = matches.size() - offset;
        const auto x = [&](size_t game) { return intervals ? static_cast<double>(game - offset) / static_cast<double>(intervals) : 0.5; };
        // A visible reference line can also be a demotion, an estimate, or part of an older disconnected run.
        for (auto& boundary : plot.boundaries) {
            const auto& run = runs.back();
            if (run.last != matches.size() || latest < boundary.mmr || matches.back().mmrAfterStatus != Status::Observed) continue;
            for (size_t game = run.last; game > run.first; --game) {
                const auto& match = matches[game - 1];
                if (*match.mmrAfter < boundary.mmr) break;
                if (!match.mmrBefore || *match.mmrBefore >= boundary.mmr) continue;
                if (match.mmrBeforeStatus == Status::Observed && match.mmrAfterStatus == Status::Observed &&
                    match.mmrDeltaStatus == Status::Observed && (game == 1 || matches[game - 2].mmrAfterStatus == Status::Observed) &&
                    (PlaylistMetadata::HasAuthoritativeId(match.playlistId) || match.gamemode == playlist || match.playlist == playlist)) {
                    const double fraction = static_cast<double>(boundary.mmr - *match.mmrBefore) / *match.mmrDelta;
                    boundary.promotionX = static_cast<float>(std::lerp(x(game - 1), x(game), fraction));
                }
                break;
            }
        }
        const auto capacity = static_cast<size_t>(std::max(1.f, widthDp / 34.f));
        const size_t stride = std::max<size_t>(1, (intervals + capacity - 1) / capacity);
        if (plot.start) plot.startY = Percent(Y(plot, *plot.start));
        for (size_t i = 0; i < matches.size(); ++i) {
            auto& point = plot.points[i];
            const size_t slot = i + 1 - offset;
            point.x = Percent(x(i + 1));
            point.y = point.rated ? Percent(Y(plot, *matches[i].mmrAfter)) : "100%";
            point.tick = slot == intervals || (slot % stride == 0 && slot + stride <= intervals);
        }
        plot.curves.reserve(runs.size());
        for (const auto& run : runs) {
            auto& curve = plot.curves.emplace_back();
            curve.reserve((run.last - run.first + 1) * 18);
            for (size_t game = run.first; game <= run.last; ++game) {
                if (game != run.first) curve += ';';
                const int rating = game ? *matches[game - 1].mmrAfter : *plot.start;
                std::format_to(std::back_inserter(curve), "{:.6g},{:.6g}", x(game), Y(plot, rating));
            }
        }
        return plot;
    }
} // namespace RecapGraph
