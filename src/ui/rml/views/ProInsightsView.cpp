#include "ui/rml/views/ProInsightsView.hpp"
#include "utils/DisplayText.hpp"

#include <RmlUi/Core/DataModelHandle.h>

#include "core/game/PlaylistMetadata.hpp"
#include "core/game/RankTiers.hpp"
#include "ui/rml/controller/RmlUiHelpers.hpp"

#include <algorithm>
#include <cmath>
#include <ctime>
#include <format>
#include <utility>

namespace {
    struct MetricDef {
        const char* id;
        const char* label;
        bool share;
        std::optional<float> ProEngine::Metrics::* field;
        int ProEngine::Metrics::* count = nullptr;
        int ProEngine::Metrics::* attempts = nullptr;
    };

    const std::vector<MetricDef>& MetricDefs() {
        using M = ProEngine::Metrics;
        static const std::vector<MetricDef> defs = {
            {"win_rate", "Win rate", true, &M::winRate},
            {"zero_boost", "Zero boost", true, &M::zeroBoostShare, &M::zeroBoostGames},
            {"possession", "Team possession", true, &M::possessionShare, &M::possessionGames},
            {"kickoff_first_touch", "Team first touch", true, &M::kickoffFirstTouchRate, &M::firstTouchGames, &M::firstTouches},
            {"kickoff_possession", "Team possession at 3s", true, &M::kickoffPossessionRate, &M::kickoffPossessionGames, &M::kickoffPossessions},
            {"supersonic", "Supersonic", true, &M::supersonicShare, &M::supersonicGames},
            {"aerials", "Aerial touches", true, &M::aerialShare, &M::aerialGames},
            {"demos_taken", "Demos taken", false, &M::demosTaken, &M::demoGames},
            {"goals_for", "Goals scored", false, &M::goalsFor},
        };
        return defs;
    }

    const MetricDef& Metric(const Rml::String& id) {
        for (const auto& d : MetricDefs())
            if (id == d.id) return d;
        return MetricDefs().front();
    }

    std::string Percent(float rate) {
        return std::to_string(std::lround(rate * 100.0f)) + "%";
    }

    std::string Format(const MetricDef& def, float v) {
        return def.share ? Percent(v) : std::format("{:.1f}", v);
    }

    std::string KickoffSample(int games, int attempts) {
        return std::format("{} game{} · {} kickoff{}", games, games == 1 ? "" : "s", attempts, attempts == 1 ? "" : "s");
    }

    enum class DateZone { Utc,
                          Local };

    // Weekly and monthly periods start at 00:00 UTC. Moments the player lived through use local time.
    std::string Date(int64_t unix, DateZone zone, const char* pattern = "%d %b %Y") {
        const std::time_t t = static_cast<std::time_t>(unix);
        std::tm parts{};
        if ((zone == DateZone::Utc ? gmtime_s(&parts, &t) : localtime_s(&parts, &t)) != 0) return {};
        char buf[32]{};
        std::strftime(buf, sizeof buf, pattern, &parts);
        return buf;
    }

    std::string WeekGap(int64_t earlier, int64_t later, bool metricOnly) {
        const auto skipped = (later - earlier) / ProEngine::WeekSeconds - 1;
        if (skipped <= 0) return {};
        const auto unit = skipped == 1 ? "week" : "weeks";
        if (metricOnly) return std::format("{} {} without a qualifying reading", skipped, unit);
        return std::format("{} {} below the {}-game minimum", skipped, unit, ProEngine::ProTrendsReport::MinPeriodGames);
    }

    void BuildTrendOverview(ProTrendOverview& out, const ProEngine::PlaylistSeries& series) {
        const auto& weeks = series.weekly;
        const auto count = std::min<size_t>(4, weeks.size());
        bool partial = false;
        auto share = [&](std::optional<float> value, int measured, int games) {
            if (!value) return std::string("No data");
            auto text = Percent(*value);
            if (measured > 0 && measured < games) {
                partial = true;
                text += std::format(" ({}/{})", measured, games);
            }
            return text;
        };

        // Periods below the game's sample threshold are absent, not weeks with zero wins.
        if (count > 0) {
            const size_t first = weeks.size() - count;
            int total = 0;
            out.weeks.reserve(count);
            for (size_t i = first; i < weeks.size(); ++i) {
                const auto& point = weeks[i];
                const auto& m = point.metrics;
                auto& row = out.weeks.emplace_back();
                if (i > first) row.gap = WeekGap(weeks[i - 1].startsAtUnix, point.startsAtUnix, false);
                row.date = Date(point.startsAtUnix, DateZone::Utc);
                row.games = point.matches;
                total += point.matches;
                if (m.winRate) {
                    row.rate = Percent(*m.winRate);
                    row.tone = *m.winRate > 0.5f ? 1 : *m.winRate < 0.5f ? -1
                                                                         : 0;
                }
                row.possession = share(m.possessionShare, m.possessionGames, point.matches);
                row.zeroBoost = share(m.zeroBoostShare, m.zeroBoostGames, point.matches);
            }
            if (count == 1) {
                out.period = "Weekly baseline";
                if (const auto rate = weeks.back().metrics.winRate) {
                    const auto wins = std::lround(*rate * total);
                    out.period += std::format(" · {} win{} in {} games", wins, wins == 1 ? "" : "s", total);
                }
            } else {
                out.period = std::format("Latest {} qualifying weeks · {} games", count, total);
            }
        }

        const auto& seasons = series.seasons;
        for (size_t i = seasons.size() - std::min<size_t>(2, seasons.size()); i < seasons.size(); ++i) {
            const auto& point = seasons[i];
            const auto& m = point.metrics;
            if (!out.seasons.empty()) {
                const auto& previous = seasons[i - 1];
                const bool adjacent = previous.season + 1 == point.season;
                out.seasons += adjacent ? " → " : " / ";
                out.winRate += adjacent && previous.metrics.winRate && m.winRate ? " → " : " / ";
                out.zeroBoost += adjacent && previous.metrics.zeroBoostShare && m.zeroBoostShare ? " → " : " / ";
            }
            out.seasons += std::format("Season {} ({} games)", point.season, point.matches);
            out.winRate += m.winRate ? Percent(*m.winRate) : "No data";
            out.zeroBoost += share(m.zeroBoostShare, m.zeroBoostGames, point.matches);
        }
        constexpr auto minimum = ProEngine::ProTrendsReport::MinPeriodGames;
        if (weeks.empty())
            out.sample = std::format("Play {} games in this playlist in one week to see weekly stats.", minimum);
        else if (count == 1)
            out.sample = std::format("Play {} games in this playlist in another week to compare.", minimum);
        else if (!out.weeks.back().gap.empty())
            out.sample = std::format("To compare consecutive weeks, play at least {} games each week.", minimum);
        else
            out.sample = std::format("Only weeks and seasons with at least {} games appear.", minimum);
        out.sample += " Weeks start Monday at 00:00 UTC.";
        if (partial) out.sample += " Counts show measured games out of total games.";
    }

    std::string StyleLabel(const std::string& key) {
        static const std::map<std::string, std::string> labels = {
            {"pad_thief", "Pad thief"}, {"air_dog", "Air dog"}, {"boost_hoarder", "Boost hoarder"}, {"speed_demon", "Speed demon"}, {"wall_crawler", "Wall crawler"}, {"demo_machine", "Demo machine"}, {"anchor", "Anchor"}, {"ball_chaser", "Ball chaser"}, {"all_rounder", "All-rounder"}};
        const auto it = labels.find(key);
        return it == labels.end() ? key : it->second;
    }

    ProFindingRow Row(const ProEngine::CoachFinding& f) {
        ProFindingRow r;
        r.headline = f.headline;
        r.detail = f.detail;
        r.practice = f.practice;
        r.kind = f.kind == ProEngine::FindingKind::Strength ? "Strength" : f.kind == ProEngine::FindingKind::Improvement ? "Improvement"
                                                                                                                         : "Weakness";
        r.id = f.id;
        r.challenge = ProEngine::FindChallengeMetric(f.id).has_value();
        if (f.recurringSessions >= 2)
            r.recurring = std::format("Recurring · {} of {} sessions with enough data", f.recurringSessions, f.checkedSessions);
        return r;
    }

    // Challenge values are in display units: percent for shares, per game otherwise.
    std::string ChallengeValue(bool share, float v) {
        return share ? std::format("{:.0f}%", v) : std::format("{:.1f} per game", v);
    }

    std::string ChallengeAverage(bool share, float average, float target) {
        const auto value = ChallengeValue(share, average);
        if (average != target && value == ChallengeValue(share, target))
            return (average > target ? "just above " : "just below ") + value;
        return value;
    }

    std::string MeasurementRule(std::string_view id) {
        if (id == "zero_boost" || id == "supersonic" || id == "slow")
            return std::format("at least {} seconds of recorded car data", ProEngine::Metrics::MinCarSeconds);
        if (id == "kickoff_possession") return "known team possession 3 seconds after kickoff";
        if (id == "aerial_share" || id == "hard_hits") return "at least one recorded hit";
        if (id == "own_third") return "at least one hit with a recorded location";
        if (id == "possession") return "recorded team possession";
        return "this stat recorded";
    }

    ProChallengeRow ChallengeRow(const ProChallengeState& state, const std::map<int, std::string>& playlistNames,
                                 std::optional<ProEngine::ChallengeMetric> metric = std::nullopt) {
        const auto& c = state.challenge;
        const auto& p = state.progress;
        if (!metric) metric = ProEngine::FindChallengeMetric(c.metric);
        const bool share = metric && metric->share;
        ProChallengeRow row;
        row.headline = std::format("{}: average {} or {} over {} games", metric ? metric->label : c.metric, ChallengeValue(share, c.target),
                                   c.higherIsBetter ? "more" : "less", c.games);
        const auto name = playlistNames.find(c.playlistId);
        const std::string playlist = name == playlistNames.end() ? "the same playlist" : name->second;
        const std::string average = p.average ? ChallengeAverage(share, *p.average, c.target) : "";
        auto baseline = std::format("30-day average: {} over {} measured games.", ChallengeValue(share, c.baseline), c.baselineMatches);
        if (c.metric == "kickoff_possession") baseline += " Each game counts equally. This measures your team's possession 3 seconds after kickoff.";
        int shown = 0;
        for (const auto& match : state.matches) {
            if (shown == p.played) break;
            if (match.challengeId != c.id) continue;
            row.measurements += shown++ ? " · " : "By game: ";
            row.measurements += share ? std::format("{:.1f}%", match.value) : std::format("{:.1f}", match.value);
        }
        switch (p.status) {
        case ProProgress::ChallengeStatus::Active:
            row.detail = baseline + " The final average decides the result.";
            row.count = std::format("{} of {} games", p.played, c.games);
            if (p.average) row.progress = std::format("Average so far {} · {} of {} games on target. ", average, p.met, p.played);
            row.progress += std::format("Play {} more game{} in {} with {}.", p.remaining, p.remaining == 1 ? "" : "s", playlist, MeasurementRule(c.metric));
            row.width = std::format("{}%", 100 * p.played / std::max(1, c.games));
            break;
        case ProProgress::ChallengeStatus::Completed:
        case ProProgress::ChallengeStatus::Failed:
            row.status = p.status == ProProgress::ChallengeStatus::Completed ? "Completed" : "Missed";
            row.tone = p.status == ProProgress::ChallengeStatus::Completed ? 1 : -1;
            if (p.played == c.games && p.average)
                row.detail = std::format("{} · Final average: {}. {} of {} games on target. {}", playlist, average, p.met, p.played, baseline);
            else
                row.detail = std::format("{} · Only {} of {} readings remain. Final average unavailable.", playlist, p.played, c.games);
            break;
        case ProProgress::ChallengeStatus::Cancelled:
            row.status = "Cancelled";
            row.detail = std::format("{} · Stopped after {} of {} games.", playlist, p.played, c.games);
            if (p.average) row.detail += std::format(" Average: {}. {} of {} games on target.", average, p.met, p.played);
            break;
        }
        return row;
    }

    ProCoachNote Recurring(const ProEngine::RecurringProblem& p) {
        return {p.headline, p.detail, std::format("{} of {} sessions", p.sessions, p.checkedSessions), {}, -1};
    }

    ProCoachNote Practice(const ProEngine::PracticeCheck& c) {
        using T = ProEngine::PracticeTrend;
        ProCoachNote n{c.headline, c.detail, {}, c.practice};
        if (c.givenAtUnix > 0) n.detail = std::format("Goal from {}. {}", Date(c.givenAtUnix, DateZone::Local, "%d %b"), c.detail);
        if (c.completedSessions > 0) {
            n.tone = c.sessionsWithinLimit == c.completedSessions ? 1 : c.sessionsWithinLimit == 0 ? -1
                                                                                                   : 0;
            n.status = n.tone > 0 ? "Goal met" : n.tone < 0 ? "Goal missed"
                                                            : "Mixed results";
            return n;
        }
        switch (c.trend) {
        case T::Pending:
            n.status = c.id == "late_session" ? "Session in progress" : "Collecting games";
            break;
        case T::Improved:
            n.status = "Improving";
            n.tone = 1;
            break;
        case T::Unchanged:
            n.status = "No clear change";
            break;
        case T::Worse:
            n.status = "Slipping";
            n.tone = -1;
            break;
        }
        return n;
    }

    std::string SignedPartyValue(float value, int decimals) {
        auto text = std::format("{:+.{}f}", value, decimals);
        // Check the displayed digits so a tiny difference never renders as +0.0 or -0.0.
        if (text.find_first_not_of("0.", 1) == std::string::npos) text.erase(0, 1);
        return text;
    }

    ProPartyRow Party(const ProEngine::PartyResult& p, const std::map<int, std::string>& playlists) {
        ProPartyRow r;
        for (size_t i = 0; i < p.teammates.size(); ++i)
            r.names += (i ? " + " : "") + p.teammates[i].name;
        const auto it = playlists.find(p.playlistId);
        r.playlist = it == playlists.end() ? "" : it->second;
        r.record = RmlUiDetail::FormatRecord(p.wins, p.losses);
        if (p.together.winRate) r.rate = std::format("{:.0f}%", *p.together.winRate * 100);
        if (p.delta.winRate) {
            const float delta = *p.delta.winRate * 100;
            r.delta = SignedPartyValue(delta, 1) + " pp";
            if (p.together.winRate && p.without.winRate && p.withoutGames > 0) {
                r.togetherRate = std::format("{:.1f}%", *p.together.winRate * 100);
                r.withoutRate = std::format("{:.1f}%", *p.without.winRate * 100);
                const auto together = Insights::WilsonInterval(p.wins, p.wins + p.losses);
                const auto wins = static_cast<int>(std::lround(*p.without.winRate * p.withoutGames));
                const auto without = Insights::WilsonInterval(wins, p.withoutGames);
                const bool overlap = together.low <= without.high && together.high >= without.low;
                if (!overlap)
                    r.tone = delta >= 5 ? 1 : delta <= -5 ? -1
                                                          : 0;
                r.summary = delta == 0.0f             ? "Both groups had the same win rate."
                            : std::abs(delta) < 0.05f ? "The win rates were nearly identical."
                            : overlap                 ? "The win-rate gap could be down to chance."
                                                      : "The lineup alone may not explain the gap.";
                r.intervals = std::format("95% intervals: {:.0f}% to {:.0f}% together, {:.0f}% to {:.0f}% without. {}",
                                          together.low * 100, together.high * 100, without.low * 100, without.high * 100,
                                          overlap ? "The ranges overlap." : "The ranges are separate.");
            }
        }
        r.samples = std::format("{} together, {} without", p.wins + p.losses, p.withoutGames);
        if (p.lastPlayedUnix > 0) r.lastPlayed = "Last played " + Date(p.lastPlayedUnix, DateZone::Local);
        if (r.summary.empty()) r.summary = p.summary;
        r.playlistId = p.playlistId;
        for (const auto& mate : p.teammates)
            r.teammateIds.push_back(mate.primaryId);
        if (p.together.mmrChange)
            r.mmr = std::format("{} MMR ({} game{})", SignedPartyValue(*p.together.mmrChange, 0), p.togetherSamples.changes,
                                p.togetherSamples.changes == 1 ? "" : "s");
        r.focus = p.focus;
        if (p.adjustedWinRate && p.adjustedWithoutWinRate) {
            r.opponentNote = p.opponentNote;
            r.adjustment = std::format("Matched opponents: {:.1f}% together vs {:.1f}% without. The shared rating bands count like {} games per side.",
                                       *p.adjustedWinRate * 100, *p.adjustedWithoutWinRate * 100, p.overlapGames);
            if (!r.opponentNote.empty()) r.opponentNote += " ";
            r.opponentNote += "Adjusted win rate gives both sides the same mix of opponent ratings, grouped by 100 MMR.";
        } else if (p.delta.winRate) {
            r.adjustment = p.opponentNote.empty() ? "Not enough opponent ratings for an adjusted win rate." : p.opponentNote;
        }
        return r;
    }

    void BuildPartyMetrics(const ProEngine::PartyResult& p, ProPartyRow& party) {
        const auto& together = p.togetherPositioning;
        const auto& without = p.withoutPositioning;
        if (together.games || without.games)
            party.replaySample = std::format("Analyzed replays: {} together, {} without.", together.games, without.games);
        if (!together.offensiveThirdShare) {
            if (!party.replaySample.empty()) party.replaySample += " ";
            party.replaySample += std::format("Save replays until you have {} analyzed games both with and without this lineup.",
                                              ProEngine::PartyResult::MinComparisonGames);
        } else {
            using P = ProEngine::PartyPositioning;
            party.replayMetrics.reserve(4);
            auto replay = [&](const char* label, std::optional<float> P::* field, int P::* samples, bool meters = false) {
                const auto value = [&](const P& side) {
                    const auto v = side.*field;
                    const int games = side.*samples;
                    if (!v) return std::format("{} game{}", games, games == 1 ? "" : "s");
                    auto text = meters ? std::format("{:.1f} m", *v) : std::format("{:.1f}%", *v * 100);
                    if (games != side.games) text += std::format(" ({} games)", games);
                    return text;
                };
                auto& row = party.replayMetrics.emplace_back(ProPartyMetric{label, value(together), value(without)});
                if (together.*field && without.*field) {
                    const float gap = *(together.*field) - *(without.*field);
                    row.difference = meters ? SignedPartyValue(gap, 1) + " m" : SignedPartyValue(gap * 100, 1) + " pp";
                } else {
                    row.difference = std::format("Need {} each", ProEngine::PartyResult::MinComparisonGames);
                }
            };
            replay("Avg. distance to teammates", &P::spacingMeters, &P::spacingGames, true);
            replay("Time as last back", &P::lastBackShare, &P::games);
            replay("Time as first man", &P::firstManShare, &P::rotationGames);
            replay("Time in offensive third", &P::offensiveThirdShare, &P::games);
        }
        using M = ProEngine::Metrics;
        using S = ProEngine::PartySamples;
        auto& rows = party.metrics;
        rows.reserve(15);
        if (p.together.mmrChange || p.without.mmrChange) {
            const auto change = [](std::optional<float> value, int games) {
                return value ? std::format("{} ({} game{})", SignedPartyValue(*value, 0), games, games == 1 ? "" : "s") : std::string(DisplayText::kNoValue);
            };
            const int a = p.togetherSamples.changes, b = p.withoutSamples.changes;
            rows.push_back({"Measured MMR change", change(p.together.mmrChange, a), p.delta.winRate ? change(p.without.mmrChange, b) : ""});
            if (p.delta.winRate && !p.delta.mmrChange)
                rows.back().difference = std::format("Need {} each for per-game MMR", ProEngine::PartyResult::MinComparisonGames);
            if (p.delta.mmrChange)
                rows.push_back({"MMR per measured game", SignedPartyValue(*p.together.mmrChange / a, 2),
                                SignedPartyValue(*p.without.mmrChange / b, 2), SignedPartyValue(*p.delta.mmrChange, 2)});
        }
        if (p.opponentMmr && p.withoutOpponentMmr)
            rows.push_back({"Opponent MMR", std::format("{:.0f} ({} games)", *p.opponentMmr, p.togetherSamples.ratedOpponents),
                            std::format("{:.0f} ({} games)", *p.withoutOpponentMmr, p.withoutSamples.ratedOpponents),
                            SignedPartyValue(*p.opponentMmr - *p.withoutOpponentMmr, 0)});
        if (p.adjustedWinRate && p.adjustedWithoutWinRate)
            rows.push_back({"Adjusted win rate", std::format("{:.1f}% ({} games)", *p.adjustedWinRate * 100, p.adjustedGames),
                            std::format("{:.1f}% ({} games)", *p.adjustedWithoutWinRate * 100, p.adjustedWithoutGames),
                            SignedPartyValue((*p.adjustedWinRate - *p.adjustedWithoutWinRate) * 100, 1) + " pp"});
        auto add = [&](const char* label, std::optional<float> M::* field, bool share, int S::* count = nullptr, int M::* measured = nullptr) {
            const auto value = [&](const M& metrics, const S& samples, int games) {
                const auto v = metrics.*field;
                if (!v) return std::string(DisplayText::kNoValue);
                auto text = share ? std::format("{:.1f}%", *v * 100) : std::format("{:.2f}", *v);
                if (measured)
                    text += " · " + KickoffSample(metrics.*measured, samples.*count);
                else if (count && samples.*count > 0 && samples.*count < games)
                    text += std::format(" ({} game{})", samples.*count, samples.*count == 1 ? "" : "s");
                return text;
            };
            auto& row = rows.emplace_back();
            row.label = label;
            row.together = value(p.together, p.togetherSamples, p.wins + p.losses);
            if (!p.delta.winRate) return;
            row.without = value(p.without, p.withoutSamples, p.withoutGames);
            if (const auto delta = p.delta.*field)
                row.difference = share ? SignedPartyValue(*delta * 100, 1) + " pp" : SignedPartyValue(*delta, 2);
        };
        add("Goals scored per game", &M::goalsFor, false);
        add("Goals conceded per game", &M::goalsAgainst, false);
        add("Team possession", &M::possessionShare, true, &S::possession);
        add("Team possession 3s after kickoff", &M::kickoffPossessionRate, true, &S::kickoffPossessions, &M::kickoffPossessionGames);
        add("Team first touch at kickoff", &M::kickoffFirstTouchRate, true, &S::firstTouches, &M::firstTouchGames);
        add("Time on zero boost", &M::zeroBoostShare, true, &S::zeroBoost);
        add("Demos taken per game", &M::demosTaken, false, &S::demos);
        const auto record = [](int wins, int losses) {
            return wins + losses ? RmlUiDetail::FormatRecord(wins, losses) : std::string(DisplayText::kNoValue);
        };
        rows.push_back({"Overtime record", record(p.overtimeWins, p.overtimeLosses),
                        p.delta.winRate ? record(p.withoutOvertimeWins, p.withoutOvertimeLosses) : ""});
        const auto lead = [](int measured, int hits, int games, const char* when, const char* never) {
            if (measured == 0) return std::string(DisplayText::kNoValue);
            if (games == 0) return std::format("{} ({} games)", never, measured);
            return std::format("{} of {} games {}", hits, games, when);
        };
        const auto& t = p.togetherLeads;
        const auto& w = p.withoutLeads;
        const bool compared = p.delta.winRate.has_value();
        rows.push_back({"Comebacks", lead(t.measured, t.comebacks, t.trailed, "trailing", "Never trailed"),
                        compared ? lead(w.measured, w.comebacks, w.trailed, "trailing", "Never trailed") : ""});
        rows.push_back({"Blown leads", lead(t.measured, t.blownLeads, t.led, "leading", "Never led"),
                        compared ? lead(w.measured, w.blownLeads, w.led, "leading", "Never led") : ""});
        if (p.wins + p.losses > 0) {
            const int streak = p.currentStreak;
            rows.push_back({"Win streaks", std::format("Best {} · Now {}{}", p.bestWinStreak, streak >= 0 ? "W" : "L", std::abs(streak)), ""});
        }
    }

    struct CompareDef {
        const char* key;
        const char* label;
        bool higherIsBetter;
        bool share;
        bool headline;
        const char* kickoffGamesKey = nullptr;
    };

    // Headline metrics are the ones the server shows free users who share summaries.
    const std::vector<CompareDef>& CompareDefs() {
        static const std::vector<CompareDef> defs = {
            {"zero_boost_share", "Time on zero boost", false, true, true},
            {"supersonic_share", "Supersonic time", true, true, true},
            {"kickoff_possession_won_rate", "Team possession 3s after kickoff", true, true, true, "kickoff_possession_won"},
            {"kickoff_first_touch_won_rate", "Team first touch at kickoff", true, true, false, "kickoff_first_touch_won"},
            {"possession_share", "Team possession", true, true, false},
            {"slow_share", "Slow driving", false, true, false},
            {"demos_in", "Demos taken per game", false, false, false},
            {"stolen_big", "Big pads stolen per game", true, false, false},
        };
        return defs;
    }

    std::string RankLabel(const std::string& group) {
        static const std::map<std::string, std::string> labels = {
            {"bronze", "Bronze"}, {"silver", "Silver"}, {"gold", "Gold"}, {"platinum", "Platinum"}, {"diamond", "Diamond"}, {"champion", "Champion"}, {"grand_champion", "Grand Champion"}, {"ssl", "Supersonic Legend"}, {"unranked", "Unranked"}};
        const auto it = labels.find(group);
        return it == labels.end() ? group : it->second;
    }
}

double ProInsightsView::BetterThan(double value, const std::array<double, 7>& p, bool higherIsBetter) {
    static constexpr std::array<double, 7> ranks = {5, 10, 25, 50, 75, 90, 95};
    double below;
    if (value <= p.front()) {
        below = value < p.front() ? 2.5 : 5.0;
    } else if (value >= p.back()) {
        below = value > p.back() ? 97.5 : 95.0;
    } else {
        below = 50.0;
        for (size_t i = 1; i < p.size(); ++i) {
            if (value > p[i]) continue;
            const double span = p[i] - p[i - 1];
            below = span > 0 ? ranks[i - 1] + (value - p[i - 1]) / span * (ranks[i] - ranks[i - 1]) : ranks[i];
            break;
        }
    }
    return higherIsBetter ? below : 100.0 - below;
}

void ProInsightsView::SetChallenges(const std::optional<ProChallengeState>& current, const std::vector<ProChallengeState>& past,
                                    const std::map<int, std::string>& playlistNames, const std::string& message) {
    m_challengeActive = current && current->progress.status == ProProgress::ChallengeStatus::Active;
    m_challenge = m_challengeActive ? ChallengeRow(*current, playlistNames) : ProChallengeRow{};
    m_challengeRows.clear();
    m_pastChallenges.clear();
    for (const auto& state : past) {
        auto& row = m_challengeRows.emplace_back(ChallengeRow(state, playlistNames));
        row.index = static_cast<int>(m_pastChallenges.size());
        m_pastChallenges.push_back(state.challenge);
    }
    m_challengeMessage = message;
    Dirty("challenge_active");
    Dirty("challenge");
    Dirty("challenge_past");
    Dirty("challenge_message");
}

std::string ProInsightsView::ChallengeUnavailable(const ProEngine::ChallengePlan& plan, const std::string& finding, int playlistId) {
    std::string label = plan.label;
    if (label.empty()) {
        const auto metric = ProEngine::FindChallengeMetric(finding);
        label = metric ? metric->label : "Challenge";
    }
    const auto* info = PlaylistMetadata::Find(playlistId);
    std::string playlist = info ? info->displayName : std::format("Playlist {}", playlistId);
    if (info && info->playlistClass == PlaylistMetadata::PlaylistClass::Casual && playlist != "Casual") playlist = "Casual " + playlist;
    auto message = std::format("{} · {}: {}", label, playlist,
                               plan.unavailableReason.empty() ? "Refresh your Pro status in Settings > Accounts to start a challenge." : plan.unavailableReason);
    if (plan.needsMoreMeasurements)
        message += std::format(" Play with live stats connected. Each game needs {}.", MeasurementRule(finding));
    return message;
}

std::string ProInsightsView::ChallengeNote(const ProChallengeState& state) {
    if (state.recorded == 0 || !state.progress.average) return {};
    const auto& c = state.challenge;
    const auto& p = state.progress;
    const auto metric = ProEngine::FindChallengeMetric(c.metric);
    const bool share = metric && metric->share;
    const auto target = std::format("target {} or {}", ChallengeValue(share, c.target), c.higherIsBetter ? "more" : "less");
    const auto average = ChallengeAverage(share, *p.average, c.target);
    switch (p.status) {
    case ProProgress::ChallengeStatus::Completed:
        return std::format("Challenge completed: you averaged {} over {} games ({}).", average, p.played, target);
    case ProProgress::ChallengeStatus::Failed:
        return std::format("Challenge missed: you averaged {} over {} games ({}). Try again from Coach.", average, p.played, target);
    default:
        return std::format("Challenge: {} of {} games, averaging {} ({}).", p.played, c.games, average, target);
    }
}

void ProInsightsView::SetRoadmap(const ProEngine::RoadmapReport& report, int playlistId) {
    m_overview.SetRoadmap(report, playlistId);
    m_roadmapPlaylist = playlistId >= 0 ? std::to_string(playlistId) : "";
    m_roadmapTitle.clear();
    m_roadmapStatus.clear();
    m_roadmapCommunity.clear();
    m_roadmapTargets.clear();
    m_roadmapTarget.clear();
    m_roadmapFocus.clear();
    m_roadmapEmpty = report.locked ? "" : report.emptyReason;
    if (!report.locked) {
        m_roadmapTitle = report.targetTier > 0 ? "Road to " + report.targetRank : "Road to your next rank";
        if (!report.mmr) {
            m_roadmapStatus = "No rating saved for this playlist yet.";
        } else {
            m_roadmapStatus = std::format("{} · {} MMR", report.currentRank, *report.mmr);
            if (report.toTarget && *report.toTarget > 0)
                m_roadmapStatus += std::format(" · {} MMR to {} ({})", *report.toTarget, report.targetRank, *report.targetMmr);
            else if (report.toTarget)
                m_roadmapStatus += std::format(" · At or above where {} starts ({})", report.targetRank, *report.targetMmr);
        }
        const auto group = RankLabel(report.rankGroup);
        if (report.targetTier > 0) {
            using State = RankBenchmark::State;
            switch (report.community) {
            case State::Ready:
                m_roadmapCommunity = std::format("{} games at {} in the last 90 days. Some stats cover fewer games.", report.communityMatches, group);
                break;
            case State::Loading:
                m_roadmapCommunity = "Loading the " + group + " comparison...";
                break;
            case State::Collecting:
                m_roadmapCommunity = "Still collecting data for " + group + ". Comparisons appear once enough players share summaries.";
                break;
            case State::NeedsSharing:
                m_roadmapCommunity = "Refresh your Pro status or share a match summary to see the " + group + " comparison.";
                break;
            case State::None:
            case State::Error:
                m_roadmapCommunity = "The rank comparison is unavailable. Your personal report still works.";
                break;
            }
        }
        // Group starts from Silver I up to Supersonic Legend.
        for (int tier = 4; tier <= 22; tier += 3)
            if (tier > report.currentTier) m_roadmapTargets.push_back({std::to_string(tier), RankTiers::RankTierName(tier, -1)});
        if (report.savedTarget) m_roadmapTargets.push_back({"0", "Suggested"});
        m_roadmapTarget = std::to_string(report.targetTier);
        for (const auto& f : report.focus) {
            std::string comparison;
            if (!f.comparison.empty())
                comparison = group + " · " + f.comparison;
            else if (report.community == RankBenchmark::State::Ready)
                comparison = "No " + group + " comparison for this stat.";
            m_roadmapFocus.push_back({f.metric, f.label, f.where, f.split, f.trend, f.recurring, f.practice, std::move(comparison)});
        }
    }
    Dirty("roadmap_playlist");
    Dirty("roadmap_title");
    Dirty("roadmap_status");
    Dirty("roadmap_empty");
    Dirty("roadmap_community");
    Dirty("roadmap_targets");
    Dirty("roadmap_target");
    Dirty("roadmap_focus");
}

bool ProInsightsView::SelectRoadmapPlaylist(const std::string& id) {
    if (id == m_roadmapPlaylist) return false;
    if (std::none_of(m_roadmapPlaylists.begin(), m_roadmapPlaylists.end(), [&](const auto& o) { return o.id == id; })) return false;
    m_roadmapPlaylist = id;
    Dirty("roadmap_playlist");
    return true;
}

int ProInsightsView::SelectedRoadmapPlaylist() const {
    return m_roadmapPlaylist.empty() ? -1 : std::stoi(m_roadmapPlaylist);
}

const ProProgress::Challenge* ProInsightsView::PastChallenge(int index) const {
    return index >= 0 && index < static_cast<int>(m_pastChallenges.size()) ? &m_pastChallenges[index] : nullptr;
}

void ProInsightsView::SetComparison(const ProComparisonInput& in) {
    using State = ProComparisonInput::State;
    std::vector<ProCompareRow> rows;
    constexpr int minimum = ProEngine::PartyResult::MinComparisonGames;
    bool provisional = false;
    if (in.state == State::Ready) {
        for (const auto& def : CompareDefs()) {
            if (!in.pro && !def.headline) continue;
            const auto p = in.percentiles.find(def.key);
            const auto y = in.yours.find(def.key);
            if (p == in.percentiles.end() || y == in.yours.end()) continue;
            const auto& cutoffs = p->second;
            const double value = y->second;
            auto& row = rows.emplace_back();
            row.label = def.label;
            // Both rates average games equally. The rate key also carries the total attempts.
            const auto sample = in.samples.find(def.key);
            const auto games = def.kickoffGamesKey ? in.samples.find(def.kickoffGamesKey) : sample;
            if (def.kickoffGamesKey && sample != in.samples.end())
                row.sample = std::format("{} kickoff{} · ", sample->second, sample->second == 1 ? "" : "s");
            row.sample += games == in.samples.end() ? "Games unknown" : std::format("{} game{}", games->second, games->second == 1 ? "" : "s");
            const auto format = [&](double v) { return def.share ? Percent(static_cast<float>(v)) : std::format("{:.1f}", v); };
            row.yours = format(value);
            if (games == in.samples.end() || games->second < minimum) {
                provisional = true;
                row.standing = "Provisional";
                row.median = "Rank median " + format(cutoffs[3]);
                continue;
            }
            if (std::ranges::count(cutoffs, value) > 1) {
                row.standing = value == cutoffs[3] ? "At the median" : value > cutoffs[3] ? "Above the median"
                                                                                          : "Below the median";
                continue;
            }
            const double better = BetterThan(value, cutoffs, def.higherIsBetter);
            row.standing = better > 95 ? "Above the top 5% cutoff" : better < 5 ? "Below the bottom 5% cutoff"
                                                                                : std::format("Ahead of about {:.0f}%", better);
            row.width = std::format("{:.0f}%", std::clamp(better, 5.0, 95.0));
            row.tone = better >= 60 ? 1 : better <= 40 ? -1
                                                       : 0;
        }
    }
    std::string mode = "hidden", message;
    const std::string bucket = in.playlist + " at " + RankLabel(in.rankGroup);
    if (!rows.empty()) {
        mode = "ready";
        message = "Estimates compare your averages with games at this rank. Each measured game counts equally, including for team kickoff rates.";
        if (provisional) message += std::format(" Each stat stays provisional until you have {} measured games.", minimum);
    } else if (in.state == State::Ready) {
        mode = "message";
        message = "No shared stats to compare yet. Play a tracked game in " + in.playlist + " to record your measurements.";
    } else if (in.state == State::Collecting) {
        mode = "message";
        message = "Still collecting data for " + bucket + ". Comparisons appear once enough players share summaries.";
    } else if (in.state == State::NeedsSharing && in.optedIn) {
        mode = "message";
        message = "Your first match summaries upload shortly. Comparisons appear after that.";
    } else if (in.state == State::NeedsSharing && (in.pro || in.offerEnabled)) {
        mode = "share";
        message = "Share match summaries (no names or player IDs) to see how your boost, speed and kickoffs compare with " + bucket + ".";
    }
    std::string title = "How you compare: " + bucket;
    if (mode == "ready" && in.matches > 0) title += std::format(" ({} games in rank group)", in.matches);
    if (rows != m_compareRows) {
        m_compareRows = std::move(rows);
        Dirty("compare_rows");
    }
    if (mode != m_compareMode || message != m_compareMessage || title != m_compareTitle) {
        m_compareMode = mode;
        m_compareMessage = message;
        m_compareTitle = title;
        Dirty("compare_mode");
        Dirty("compare_message");
        Dirty("compare_title");
    }
}

ProInsightsView::Mode ProInsightsView::ModeFor(const EntitlementSnapshot& entitlement, bool engineAvailable) {
    if (entitlement.state == EntitlementSnapshot::State::Error || entitlement.state == EntitlementSnapshot::State::Unknown)
        return Mode::Hidden;
    if (entitlement.IsPro() && engineAvailable) return Mode::Pro;
    if (entitlement.IsPro() || entitlement.offerEnabled) return Mode::Preview;
    return Mode::Hidden;
}

void ProInsightsView::Bind(Rml::DataModelConstructor& c) {
    if (auto s = c.RegisterStruct<ProFindingRow>()) {
        s.RegisterMember("headline", &ProFindingRow::headline);
        s.RegisterMember("detail", &ProFindingRow::detail);
        s.RegisterMember("practice", &ProFindingRow::practice);
        s.RegisterMember("kind", &ProFindingRow::kind);
        s.RegisterMember("recurring", &ProFindingRow::recurring);
        s.RegisterMember("id", &ProFindingRow::id);
        s.RegisterMember("challenge", &ProFindingRow::challenge);
    }
    c.RegisterArray<std::vector<ProFindingRow>>();
    if (auto s = c.RegisterStruct<ProChallengeRow>()) {
        s.RegisterMember("headline", &ProChallengeRow::headline);
        s.RegisterMember("detail", &ProChallengeRow::detail);
        s.RegisterMember("progress", &ProChallengeRow::progress);
        s.RegisterMember("measurements", &ProChallengeRow::measurements);
        s.RegisterMember("count", &ProChallengeRow::count);
        s.RegisterMember("status", &ProChallengeRow::status);
        s.RegisterMember("width", &ProChallengeRow::width);
        s.RegisterMember("tone", &ProChallengeRow::tone);
        s.RegisterMember("index", &ProChallengeRow::index);
    }
    c.RegisterArray<std::vector<ProChallengeRow>>();
    if (auto s = c.RegisterStruct<ProRoadmapRow>()) {
        s.RegisterMember("metric", &ProRoadmapRow::metric);
        s.RegisterMember("label", &ProRoadmapRow::label);
        s.RegisterMember("where", &ProRoadmapRow::where);
        s.RegisterMember("split", &ProRoadmapRow::split);
        s.RegisterMember("trend", &ProRoadmapRow::trend);
        s.RegisterMember("recurring", &ProRoadmapRow::recurring);
        s.RegisterMember("practice", &ProRoadmapRow::practice);
        s.RegisterMember("comparison", &ProRoadmapRow::comparison);
    }
    c.RegisterArray<std::vector<ProRoadmapRow>>();
    if (auto s = c.RegisterStruct<ProCoachNote>()) {
        s.RegisterMember("headline", &ProCoachNote::headline);
        s.RegisterMember("detail", &ProCoachNote::detail);
        s.RegisterMember("status", &ProCoachNote::status);
        s.RegisterMember("practice", &ProCoachNote::practice);
        s.RegisterMember("tone", &ProCoachNote::tone);
    }
    c.RegisterArray<std::vector<ProCoachNote>>();
    if (auto s = c.RegisterStruct<ProOption>()) {
        s.RegisterMember("id", &ProOption::id);
        s.RegisterMember("label", &ProOption::label);
    }
    c.RegisterArray<std::vector<ProOption>>();
    if (auto s = c.RegisterStruct<ProTrendRow>()) {
        s.RegisterMember("label", &ProTrendRow::label);
        s.RegisterMember("value", &ProTrendRow::value);
        s.RegisterMember("width", &ProTrendRow::width);
        s.RegisterMember("games", &ProTrendRow::games);
        s.RegisterMember("gap", &ProTrendRow::gap);
    }
    c.RegisterArray<std::vector<ProTrendRow>>();
    if (auto s = c.RegisterStruct<ProTrendWeek>()) {
        s.RegisterMember("date", &ProTrendWeek::date);
        s.RegisterMember("games", &ProTrendWeek::games);
        s.RegisterMember("rate", &ProTrendWeek::rate);
        s.RegisterMember("tone", &ProTrendWeek::tone);
        s.RegisterMember("gap", &ProTrendWeek::gap);
        s.RegisterMember("possession", &ProTrendWeek::possession);
        s.RegisterMember("zero_boost", &ProTrendWeek::zeroBoost);
    }
    c.RegisterArray<std::vector<ProTrendWeek>>();
    c.RegisterArray<std::vector<std::string>>();
    if (auto s = c.RegisterStruct<ProWeeklyRow>()) {
        s.RegisterMember("playlist", &ProWeeklyRow::playlist);
        s.RegisterMember("current", &ProWeeklyRow::current);
        s.RegisterMember("previous", &ProWeeklyRow::previous);
        s.RegisterMember("change", &ProWeeklyRow::change);
        s.RegisterMember("tone", &ProWeeklyRow::tone);
        s.RegisterMember("mmr", &ProWeeklyRow::mmr);
        s.RegisterMember("previous_mmr", &ProWeeklyRow::previousMmr);
        s.RegisterMember("points", &ProWeeklyRow::points);
    }
    c.RegisterArray<std::vector<ProWeeklyRow>>();
    if (auto s = c.RegisterStruct<ProPartyMetric>()) {
        s.RegisterMember("label", &ProPartyMetric::label);
        s.RegisterMember("together", &ProPartyMetric::together);
        s.RegisterMember("without", &ProPartyMetric::without);
        s.RegisterMember("difference", &ProPartyMetric::difference);
    }
    c.RegisterArray<std::vector<ProPartyMetric>>();
    if (auto s = c.RegisterStruct<ProPartyRow>()) {
        s.RegisterMember("names", &ProPartyRow::names);
        s.RegisterMember("playlist", &ProPartyRow::playlist);
        s.RegisterMember("record", &ProPartyRow::record);
        s.RegisterMember("delta", &ProPartyRow::delta);
        s.RegisterMember("rate", &ProPartyRow::rate);
        s.RegisterMember("samples", &ProPartyRow::samples);
        s.RegisterMember("last_played", &ProPartyRow::lastPlayed);
        s.RegisterMember("index", &ProPartyRow::index);
        s.RegisterMember("expanded", &ProPartyRow::expanded);
        s.RegisterMember("method_open", &ProPartyRow::methodOpen);
        s.RegisterMember("together_rate", &ProPartyRow::togetherRate);
        s.RegisterMember("without_rate", &ProPartyRow::withoutRate);
        s.RegisterMember("intervals", &ProPartyRow::intervals);
        s.RegisterMember("adjustment", &ProPartyRow::adjustment);
        s.RegisterMember("metrics", &ProPartyRow::metrics);
        s.RegisterMember("replay_metrics", &ProPartyRow::replayMetrics);
        s.RegisterMember("summary", &ProPartyRow::summary);
        s.RegisterMember("mmr", &ProPartyRow::mmr);
        s.RegisterMember("opponent_note", &ProPartyRow::opponentNote);
        s.RegisterMember("focus", &ProPartyRow::focus);
        s.RegisterMember("replay_sample", &ProPartyRow::replaySample);
        s.RegisterMember("tone", &ProPartyRow::tone);
    }
    c.RegisterArray<std::vector<ProPartyRow>>();
    if (auto s = c.RegisterStruct<ProPartyGroup>()) {
        s.RegisterMember("label", &ProPartyGroup::label);
        s.RegisterMember("rows", &ProPartyGroup::rows);
    }
    c.RegisterArray<std::vector<ProPartyGroup>>();
    if (auto s = c.RegisterStruct<ProStatRow>()) {
        s.RegisterMember("label", &ProStatRow::label);
        s.RegisterMember("value", &ProStatRow::value);
    }
    c.RegisterArray<std::vector<ProStatRow>>();
    if (auto s = c.RegisterStruct<ProCompareRow>()) {
        s.RegisterMember("label", &ProCompareRow::label);
        s.RegisterMember("sample", &ProCompareRow::sample);
        s.RegisterMember("median", &ProCompareRow::median);
        s.RegisterMember("yours", &ProCompareRow::yours);
        s.RegisterMember("standing", &ProCompareRow::standing);
        s.RegisterMember("width", &ProCompareRow::width);
        s.RegisterMember("tone", &ProCompareRow::tone);
    }
    c.RegisterArray<std::vector<ProCompareRow>>();
    c.Bind("compare_mode", &m_compareMode);
    c.Bind("compare_title", &m_compareTitle);
    c.Bind("compare_message", &m_compareMessage);
    c.Bind("compare_rows", &m_compareRows);

    m_overview.Bind(c);
    m_fieldMaps.Bind(c);
    m_replayHabits.Bind(c);
    c.Bind("pro_mode", &m_modeName);
    c.Bind("pro_loading", &m_loading);
    c.Bind("pro_locked_message", &m_lockedMessage);
    c.Bind("coach_observation", &m_observation);
    c.Bind("coach_playlists", &m_coachPlaylists);
    c.Bind("coach_playlist", &m_coachPlaylist);
    c.Bind("coach_meta", &m_coachMeta);
    c.Bind("free_coach_ready", &m_freeReady);
    c.Bind("free_coach_title", &m_freeTitle);
    c.Bind("free_coach_status", &m_freeStatus);
    c.Bind("free_coach_counts", &m_freeCounts);
    c.Bind("free_coach_games", &m_freeHasGames);
    c.Bind("coach_progress", &m_coachProgress);
    c.Bind("coach_empty", &m_coachEmpty);
    c.Bind("coach_findings", &m_findings);
    c.Bind("coach_recurring", &m_recurring);
    c.Bind("coach_practice", &m_practice);
    c.Bind("coach_top", &m_topFinding);
    c.Bind("challenge_active", &m_challengeActive);
    c.Bind("challenge", &m_challenge);
    c.Bind("challenge_past", &m_challengeRows);
    c.Bind("challenge_message", &m_challengeMessage);
    c.Bind("roadmap_playlists", &m_roadmapPlaylists);
    c.Bind("roadmap_playlist", &m_roadmapPlaylist);
    c.Bind("roadmap_title", &m_roadmapTitle);
    c.Bind("roadmap_status", &m_roadmapStatus);
    c.Bind("roadmap_empty", &m_roadmapEmpty);
    c.Bind("roadmap_community", &m_roadmapCommunity);
    c.Bind("roadmap_targets", &m_roadmapTargets);
    c.Bind("roadmap_target", &m_roadmapTarget);
    c.Bind("roadmap_focus", &m_roadmapFocus);
    c.Bind("pro_weekly_trends", &m_weeklyTrends);
    c.Bind("pro_trend_details", &m_trendDetails);
    c.Bind("pro_recent_weeks", &m_trendOverview.weeks);
    c.Bind("pro_recent_period", &m_trendOverview.period);
    c.Bind("pro_recent_seasons", &m_trendOverview.seasons);
    c.Bind("pro_recent_rate", &m_trendOverview.winRate);
    c.Bind("pro_recent_zero", &m_trendOverview.zeroBoost);
    c.Bind("pro_recent_sample", &m_trendOverview.sample);
    c.Bind("pro_trend_metrics", &m_trendMetrics);
    c.Bind("pro_trend_metric", &m_trendMetric);
    c.Bind("pro_trend_playlists", &m_trendPlaylists);
    c.Bind("pro_trend_playlist", &m_trendPlaylist);
    c.Bind("pro_trend_weeks", &m_trendWeeks);
    c.Bind("pro_trend_seasons", &m_trendSeasons);
    c.Bind("pro_trends_empty", &m_trendsEmpty);
    c.Bind("pro_trends_sample", &m_trendsSample);
    c.Bind("pro_party_groups", &m_partyGroups);
    c.Bind("pro_party_sort", &m_partySort);
    c.Bind("pro_party_days", &m_partyDays);
    c.Bind("pro_party_season", &m_partySeason);
    c.Bind("weekly_rows", &m_weeklyRows);
    c.Bind("weekly_games", &m_weeklyGames);
    c.Bind("weekly_improvements", &m_trendsSource.weekly.improvements);
    c.Bind("weekly_recurring", &m_trendsSource.weekly.recurring);
    c.Bind("weekly_sessions", &m_trendsSource.weekly.savedSessions);
    c.Bind("weekly_challenges", &m_trendsSource.weekly.challenges);
    c.Bind("weekly_focus", &m_trendsSource.weekly.focus);
    c.Bind("weekly_practice", &m_trendsSource.weekly.practice);
    c.Bind("pro_duo_empty", &m_duoEmpty);
    c.Bind("pro_unknown_lineup", &m_unknownLineup);
    c.Bind("pro_speed_match", &m_wrappedSpeedMatch);
    c.Bind("pro_wrapped_stats", &m_wrappedStats);
    c.Bind("pro_wrapped_findings", &m_wrappedFindings);
    c.Bind("pro_wrapped_months", &m_wrappedMonths);
    c.Bind("pro_wrapped_parties", &m_wrappedParties);
    c.Bind("pro_wrapped_empty", &m_wrappedEmpty);

    m_trendMetrics.clear();
    for (const auto& d : MetricDefs())
        m_trendMetrics.push_back({d.id, d.label});
}

void ProInsightsView::Attach(Rml::DataModelHandle handle) {
    m_overview.Attach(handle);
    m_fieldMaps.Attach(handle);
    m_replayHabits.Attach(handle);
    m_handle = handle;
    m_bound = true;
}

void ProInsightsView::Detach() {
    m_overview.Attach({});
    m_fieldMaps.Attach({});
    m_replayHabits.Attach({});
    m_bound = false;
}

void ProInsightsView::Dirty(const char* name) {
    if (m_bound) m_handle.DirtyVariable(name);
}

void ProInsightsView::DirtyAll() {
    if (m_bound) m_handle.DirtyAllVariables();
}

bool ProInsightsView::SetMode(Mode mode) {
    if (mode == m_mode) return false;
    m_mode = mode;
    if (m_overview.Page() == "coach-example") m_overview.SetPage("coach");
    m_modeName = mode == Mode::Pro ? "pro" : mode == Mode::Preview ? "preview"
                                                                   : "hidden";
    m_lockedMessage.clear();
    m_freeReady = false;
    m_freeSessionId = 0;
    m_freePlaylistId = -1;
    m_freeHasGames = false;
    m_freeTitle.clear();
    m_freeStatus.clear();
    m_freeCounts.clear();
    m_loading = false;
    m_weeklyTrends = mode == Mode::Pro;
    m_trendDetails = false;
    m_fieldMaps.Reset(mode == Mode::Preview);
    m_replayHabits.Reset(mode == Mode::Preview);
    SetChallenges(std::nullopt, {}, {}, "");
    SetRoadmap({}, -1);
    if (mode == Mode::Preview) {
        const std::map<int, std::string> names = {{11, "Doubles"}, {13, "Standard"}};
        m_coachPlaylists = {{"11", "Doubles"}};
        m_coachPlaylist = "11";
        SetCoach(ProEngine::Samples::Coach());
        SetFreeCoach({});
        SetTrends(ProEngine::Samples::Trends());
        SetDuo(ProEngine::Samples::Duo(), names);
        SetWrapped(ProEngine::Samples::Wrapped(), names);
        SetRoadmap(ProEngine::Samples::Roadmap(), 11);
        m_challengeActive = true;
        m_challenge = ChallengeRow(ProEngine::Samples::Challenge(), names, ProEngine::ChallengeMetric{"zero_boost", "Time on zero boost", true});
    } else {
        SetCoach({.locked = false});
        SetCoachPlaylists({}, "");
        SetTrends({.locked = false});
        SetDuo({.locked = false}, {});
        SetWrapped({.locked = false, .emptyReason = "No season selected."}, {});
    }
    DirtyAll();
    return true;
}

void ProInsightsView::SetLoading(bool loading) {
    if (m_loading == loading) return;
    m_loading = loading;
    Dirty("pro_loading");
}

void ProInsightsView::SetLockedMessage(const std::string& message) {
    if (message == m_lockedMessage) return;
    m_lockedMessage = message;
    Dirty("pro_locked_message");
}

void ProInsightsView::SetCoachPlaylists(std::vector<ProOption> playlists, const std::string& selected) {
    m_coachPlaylists = std::move(playlists);
    const bool known = std::any_of(m_coachPlaylists.begin(), m_coachPlaylists.end(), [&](const auto& o) { return o.id == selected; });
    m_coachPlaylist = known ? selected : m_coachPlaylists.empty() ? ""
                                                                  : m_coachPlaylists.front().id;
    Dirty("coach_playlists");
    Dirty("coach_playlist");
}

bool ProInsightsView::SelectCoachPlaylist(const std::string& id) {
    if (id == m_coachPlaylist) return false;
    if (std::none_of(m_coachPlaylists.begin(), m_coachPlaylists.end(), [&](const auto& o) { return o.id == id; })) return false;
    m_coachPlaylist = id;
    Dirty("coach_playlist");
    return true;
}

int ProInsightsView::SelectedCoachPlaylist() const {
    return m_coachPlaylist.empty() ? -1 : std::stoi(m_coachPlaylist);
}

void ProInsightsView::SetFreeCoach(const FreeCoachReport& free) {
    if (m_mode != Mode::Preview) return;
    using Report = ProEngine::CoachReport;
    const bool ready = !free.report.findings.empty();
    const bool unavailable = !ready && free.nextAtUnix > 0;
    if (ready && m_overview.Page() == "coach-example") m_overview.SetPage("coach");
    m_freeSessionId = unavailable ? 0 : free.sessionId;
    m_freePlaylistId = unavailable ? -1 : free.playlistId;
    m_freeHasGames = m_freeSessionId > 0;
    m_freeTitle.clear();
    m_freeStatus.clear();
    m_freeCounts.clear();
    if (ready || unavailable) {
        const auto next = Date(free.nextAtUnix, DateZone::Local, "%d %b %Y at %H:%M");
        if (ready) {
            m_freeTitle = std::format("{} session from {} · Next free report from {}", free.report.playlist, Date(free.sessionAtUnix, DateZone::Local), next);
        } else {
            m_freeStatus = "This week's report is no longer available. Your next free report can start on " + next + ".";
        }
    } else if (!free.hasSession) {
        m_freeStatus = std::format("Finish a session this week with at least {} games in one playlist. Coach needs {} earlier games there in the previous 30 days.",
                                   Report::MinSessionGames, Report::MinBaselineGames);
    } else {
        const auto* info = PlaylistMetadata::Find(m_freePlaylistId);
        const std::string playlist = !info ? "This playlist" : info->playlistClass == PlaylistMetadata::PlaylistClass::Casual ? std::format("Casual {}", info->displayName)
                                                                                                                              : std::string(info->displayName);
        const auto count = [](int games, int minimum) {
            return games >= minimum ? std::format("{} games, minimum met", games) : std::format("{} of {} games", games, minimum);
        };
        m_freeCounts = std::format("{} · Last session: {} · Previous 30 days: {}", playlist, count(free.sessionMatches, Report::MinSessionGames),
                                   count(free.baselineMatches, Report::MinBaselineGames));
        if (free.sessionMatches >= Report::MinSessionGames && free.baselineMatches >= Report::MinBaselineGames)
            m_freeStatus = "No finding yet. Coach needs enough readings of the same stat and a clear change. Your free report is still available this week.";
        else
            m_freeStatus = "Coach needs enough games in both periods for the same playlist. Finish another session to check again.";
    }
    if (ready)
        ShowCoach(free.report);
    else if (m_freeReady)
        ShowCoach(ProEngine::Samples::Coach());
    m_freeReady = ready;
    Dirty("free_coach_ready");
    Dirty("free_coach_title");
    Dirty("free_coach_status");
    Dirty("free_coach_counts");
    Dirty("free_coach_games");
}

void ProInsightsView::SetCoach(const ProEngine::CoachReport& report) {
    m_overview.SetCoach(report);
    ShowCoach(report);
}

void ProInsightsView::ShowCoach(const ProEngine::CoachReport& report) {
    m_findings.clear();
    for (const auto& f : report.findings)
        m_findings.push_back(Row(f));
    m_recurring.clear();
    for (const auto& p : report.recurring)
        m_recurring.push_back(Recurring(p));
    m_practice.clear();
    for (const auto& c : report.practice)
        m_practice.push_back(Practice(c));
    m_observation = report.observation;
    m_topFinding = m_findings.empty() ? m_observation : m_findings.front().headline;
    m_coachMeta.clear();
    m_coachProgress.clear();
    if (report.sessionMatches > 0) {
        m_coachMeta = report.playlist.empty() ? "This playlist" : report.playlist;
        if (report.progress.empty() || !report.coverage.empty()) {
            m_coachMeta += std::format(" · {} games this session vs {} in the previous 30 days.", report.sessionMatches, report.baselineMatches);
            if (!report.coverage.empty()) m_coachMeta += " " + report.coverage;
        } else {
            const auto addProgress = [&](const char* label, int count, int target) {
                const auto width = std::format("{}%", 100 * std::min(count, target) / target);
                const auto value = count >= target ? std::format("{} games · Ready", count) : std::format("{} of {} games", count, target);
                m_coachProgress.push_back({label, value, width, {}, {}});
            };
            addProgress("This session", report.sessionMatches, ProEngine::CoachReport::MinSessionGames);
            addProgress("Previous 30 days", report.baselineMatches, ProEngine::CoachReport::MinBaselineGames);
        }
    }
    m_coachEmpty = report.locked             ? "Refresh your Pro status in Settings > Accounts to see this report."
                   : report.progress.empty() ? report.emptyReason
                                             : report.progress;
    Dirty("coach_progress");
    Dirty("coach_observation");
    Dirty("coach_findings");
    Dirty("coach_recurring");
    Dirty("coach_practice");
    Dirty("coach_top");
    Dirty("coach_meta");
    Dirty("coach_empty");
}

void ProInsightsView::SetTrends(const ProEngine::ProTrendsReport& report) {
    m_overview.SetWeek(report.week);
    m_trendsSource = report;
    const auto record = [](const ProEngine::WeekSummary& w) {
        if (!w.winRate) return std::string("No games");
        return std::format("{}W {}L · {:.1f}% of {} game{}", w.wins, w.matches - w.wins, *w.winRate * 100, w.matches, w.matches == 1 ? "" : "s");
    };
    const auto rating = [](const ProEngine::WeekSummary& w) {
        if (!w.mmr) return std::string{};
        if (!w.mmrChange) return std::format("{} MMR · 1 rating", *w.mmr);
        return std::format("{} to {} MMR ({:+}) · {} ratings", *w.startMmr, *w.mmr, *w.mmrChange, w.ratings);
    };
    m_weeklyRows.clear();
    m_weeklyGames = 0;
    for (const auto& p : report.weekly.playlists) {
        m_weeklyGames += p.current.matches;
        auto& row = m_weeklyRows.emplace_back();
        row.playlist = p.playlist;
        row.current = record(p.current);
        row.previous = record(p.previous);
        row.mmr = rating(p.current);
        row.previousMmr = rating(p.previous);
        if (p.current.mmrPoints.size() > 1) row.points = RmlUiDetail::SparklinePoints(p.current.mmrPoints);
        if (p.current.winRate && p.previous.winRate) {
            const float change = (*p.current.winRate - *p.previous.winRate) * 100;
            row.change = std::format("{:+.1f} pp", change);
            const auto now = Insights::WilsonInterval(p.current.wins, p.current.matches);
            const auto before = Insights::WilsonInterval(p.previous.wins, p.previous.matches);
            row.tone = now.low > before.high ? 1 : now.high < before.low ? -1
                                                                         : 0;
        }
    }
    for (const char* name : {"weekly_rows", "weekly_games", "weekly_improvements", "weekly_recurring", "weekly_sessions",
                             "weekly_challenges", "weekly_focus", "weekly_practice"})
        Dirty(name);
    m_trendPlaylists.clear();
    for (const auto& p : report.playlists)
        m_trendPlaylists.push_back({std::to_string(p.playlistId), p.playlist});
    const bool known = std::any_of(m_trendPlaylists.begin(), m_trendPlaylists.end(), [&](const auto& o) { return o.id == m_trendPlaylist; });
    if (!known) m_trendPlaylist = m_trendPlaylists.empty() ? "" : m_trendPlaylists.front().id;
    m_trendsEmpty = report.locked ? "Refresh your Pro status in Settings > Accounts to see your trends." : report.emptyReason;
    Dirty("pro_trend_playlists");
    Dirty("pro_trend_playlist");
    Dirty("pro_trends_empty");
    RebuildTrendPlaylist();
}

void ProInsightsView::OpenWeeklyTrends() {
    if (m_mode == Mode::Hidden) return;
    m_weeklyTrends = true;
    m_trendDetails = false;
    Dirty("pro_weekly_trends");
    Dirty("pro_trend_details");
}

void ProInsightsView::SetTrendMetric(const std::string& id) {
    m_trendMetric = Metric(id).id;
    Dirty("pro_trend_metric");
    RebuildTrendRows(SelectedTrendSeries());
}

void ProInsightsView::SetTrendPlaylist(const std::string& id) {
    if (id == m_trendPlaylist) return;
    m_trendPlaylist = id;
    Dirty("pro_trend_playlist");
    RebuildTrendPlaylist();
}

const ProEngine::PlaylistSeries* ProInsightsView::SelectedTrendSeries() const {
    for (const auto& p : m_trendsSource.playlists)
        if (std::to_string(p.playlistId) == m_trendPlaylist) return &p;
    return nullptr;
}

void ProInsightsView::RebuildTrendPlaylist() {
    const auto* series = SelectedTrendSeries();
    m_trendOverview = {};
    if (series) BuildTrendOverview(m_trendOverview, *series);
    for (const char* name : {"pro_recent_weeks", "pro_recent_period", "pro_recent_seasons", "pro_recent_rate",
                             "pro_recent_zero", "pro_recent_sample"})
        Dirty(name);
    RebuildTrendRows(series);
}

void ProInsightsView::RebuildTrendRows(const ProEngine::PlaylistSeries* series) {
    m_trendWeeks.clear();
    m_trendSeasons.clear();
    m_trendsSample.clear();
    const auto& def = Metric(m_trendMetric);
    auto build = [&](const std::vector<ProEngine::TrendPoint>& points, bool weekly, std::vector<ProTrendRow>& out) {
        float max = 0;
        if (!def.share) {
            for (const auto& p : points)
                if (const auto v = p.metrics.*def.field) max = std::max(max, *v);
        }
        int64_t newer = 0;
        for (auto it = points.rbegin(); it != points.rend(); ++it) {
            const auto v = it->metrics.*def.field;
            if (!v) continue;
            const float width = def.share ? *v : max > 0 ? *v / max
                                                         : 0.0f;
            const int n = def.count ? it->metrics.*def.count : it->matches;
            std::string sample;
            if (n > 0) {
                if (def.attempts)
                    sample = KickoffSample(n, it->metrics.*def.attempts);
                else if (n < it->matches)
                    sample = std::format("{} of {} games", n, it->matches);
                else
                    sample = std::format("{} game{}", n, n == 1 ? "" : "s");
            }
            auto& row = out.emplace_back();
            row.label = weekly ? Date(it->startsAtUnix, DateZone::Utc) : std::format("Season {}", it->season);
            row.value = Format(def, *v);
            row.width = std::format("{:.0f}%", std::clamp(width, 0.0f, 1.0f) * 100.0f);
            row.games = std::move(sample);
            if (weekly && out.size() > 1) row.gap = WeekGap(it->startsAtUnix, newer, true);
            newer = it->startsAtUnix;
        }
    };
    if (series) {
        build(series->weekly, true, m_trendWeeks);
        build(series->seasons, false, m_trendSeasons);
        m_trendsSample = std::format("{} · Only weeks and seasons with at least {} games qualify.", series->playlist, ProEngine::ProTrendsReport::MinPeriodGames);
        if (def.attempts)
            m_trendsSample += " Each measured game counts equally. First touch means your team touched the ball first. Possession is the last known team in control 3 seconds after kickoff.";
        else if (def.count)
            m_trendsSample += " Each game needs " + MeasurementRule(def.id == std::string_view("aerials") ? "aerial_share" : def.id) + " to count.";
        if (m_trendWeeks.empty() && !series->weekly.empty() && !m_trendSeasons.empty())
            m_trendsSample += " No weekly readings for this stat.";
        if (series->weekly.empty() && !m_trendSeasons.empty())
            m_trendsSample += " No single week qualifies yet.";
    }
    Dirty("pro_trends_sample");
    Dirty("pro_trend_weeks");
    Dirty("pro_trend_seasons");
}

void ProInsightsView::SetDuo(const ProEngine::DuoReport& report, const std::map<int, std::string>& playlistNames) {
    int index = 0;
    auto fill = [&](ProPartyGroup& group, const std::vector<ProEngine::PartyResult>& parties) {
        group.rows.clear();
        group.rows.reserve(parties.size());
        for (const auto& party : parties) {
            auto& row = group.rows.emplace_back(Party(party, playlistNames));
            row.index = index++;
            BuildPartyMetrics(party, row);
        }
    };
    fill(m_partyGroups[0], report.duos);
    m_overview.SetTeammate(report.duos, m_partyGroups[0].rows);
    fill(m_partyGroups[1], report.trios);
    m_duoEmpty = report.locked ? "Refresh your Pro status in Settings > Accounts to see duo and trio reports." : report.emptyReason;
    m_unknownLineup.clear();
    if (!report.locked && (report.unknownLineupWins || report.unknownLineupLosses))
        m_unknownLineup = std::format("Unknown lineup · {}W {}L. Missing teammate IDs exclude these games from both groups.",
                                      report.unknownLineupWins, report.unknownLineupLosses);
    Dirty("pro_unknown_lineup");
    Dirty("pro_party_groups");
    Dirty("pro_duo_empty");
}

void ProInsightsView::ToggleParty(int index, bool method) {
    for (auto& group : m_partyGroups) {
        for (auto& row : group.rows) {
            if (row.index != index) continue;
            if (method) {
                row.methodOpen = !row.methodOpen;
            } else {
                row.expanded = !row.expanded;
                row.methodOpen = false;
            }
            Dirty("pro_party_groups");
            return;
        }
    }
}

const ProPartyRow* ProInsightsView::PartyRow(int index) const {
    for (const auto& group : m_partyGroups)
        for (const auto& row : group.rows)
            if (row.index == index) return &row;
    return nullptr;
}

bool ProInsightsView::SelectPartySeason(const std::string& season) {
    if (season == m_partySeason || (season != "this_season" && season != "last_season")) return false;
    m_partySeason = season;
    m_partyDays = 0;
    Dirty("pro_party_days");
    Dirty("pro_party_season");
    return true;
}

bool ProInsightsView::SelectPartySort(const std::string& sort) {
    if (sort == m_partySort || (sort != "games" && sort != "rate" && sort != "recent" && sort != "mmr")) return false;
    m_partySort = sort;
    Dirty("pro_party_sort");
    return true;
}

bool ProInsightsView::SelectPartyDays(int days) {
    if ((days == m_partyDays && m_partySeason.empty()) || (days != 0 && days != 30 && days != 90)) return false;
    m_partySeason.clear();
    Dirty("pro_party_season");
    m_partyDays = days;
    Dirty("pro_party_days");
    return true;
}

void ProInsightsView::SetImperialUnits(bool imperial) {
    if (std::exchange(m_imperialUnits, imperial) != imperial) RebuildWrapped();
}

void ProInsightsView::SetWrapped(const ProEngine::WrappedFull& wrapped, const std::map<int, std::string>& playlistNames) {
    m_wrappedSource = wrapped;
    m_wrappedPlaylists = playlistNames;
    RebuildWrapped();
}

void ProInsightsView::RebuildWrapped() {
    const auto& w = m_wrappedSource;
    m_wrappedStats.clear();
    m_wrappedFindings.clear();
    m_wrappedMonths.clear();
    m_wrappedParties.clear();
    m_wrappedEmpty = w.locked ? "Refresh your Pro status in Settings > Accounts to see your full Wrapped." : w.emptyReason;
    m_wrappedSpeedMatch = WrappedSpeedMatchId() > 0;
    Dirty("pro_speed_match");
    if (!w.locked && w.emptyReason.empty()) {
        auto add = [&](const char* label, std::string value) {
            if (!value.empty() && value != DisplayText::kNoValue) m_wrappedStats.push_back({label, std::move(value)});
        };
        if (w.hours) add("Hours played", std::format("{:.1f}", *w.hours));
        add("Best win streak", std::to_string(w.bestWinStreak));
        const auto total = [](std::optional<int> n) { return n ? std::to_string(*n) : DisplayText::kNoValue; };
        if (w.goals || w.assists || w.saves)
            add("Goals / assists / saves", std::format("{} / {} / {}", total(w.goals), total(w.assists), total(w.saves)));
        if (w.fastestGoalKph) add("Highest goal speed", DisplayText::Speed(*w.fastestGoalKph, m_imperialUnits));
        const auto measured = [](const std::string& value, int games) {
            return games ? std::format("{} · {} game{}", value, games, games == 1 ? "" : "s") : value;
        };
        add("Playstyle", measured(StyleLabel(w.playstyle), w.styleGames));
        if (!w.playstyleEarly.empty() && !w.playstyleLate.empty() && w.playstyleEarly != w.playstyleLate)
            add("Style shift", measured(StyleLabel(w.playstyleEarly), w.earlyStyleGames) + " to " + measured(StyleLabel(w.playstyleLate), w.lateStyleGames));
        if (w.metrics.kickoffFirstTouchRate)
            add("Team first touch at kickoff", Percent(*w.metrics.kickoffFirstTouchRate) + " · " + KickoffSample(w.metrics.firstTouchGames, w.metrics.firstTouches));
        if (w.metrics.kickoffPossessionRate)
            add("Team possession 3s after kickoff", Percent(*w.metrics.kickoffPossessionRate) + " · " + KickoffSample(w.metrics.kickoffPossessionGames, w.metrics.kickoffPossessions));
        const auto rate = [&](const char* label, std::optional<float> value, int games) {
            if (value)
                add(label, measured(Percent(*value), games));
            else if (games)
                add(label, std::format("{} of {} needed", games, ProEngine::Metrics::MinSituationalGames));
        };
        rate("One-goal wins outside OT", w.metrics.lateWinRate, w.metrics.oneGoalGames);
        rate("Overtimes won", w.metrics.overtimeWinRate, w.metrics.overtimeGames);
        add("Best arena", measured(w.bestArena, w.bestArenaGames));
        add("Worst arena", measured(w.worstArena, w.worstArenaGames));
        for (const auto& f : w.findings)
            m_wrappedFindings.push_back(Row(f));
        for (const auto& m : w.months)
            if (m.metrics.winRate)
                m_wrappedMonths.push_back({Date(m.startsAtUnix, DateZone::Utc, "%b %Y"), Percent(*m.metrics.winRate), std::format("{:.0f}%", *m.metrics.winRate * 100.0f), std::format("{} games", m.matches), {}});
        for (size_t i = 0; i < w.parties.duos.size() && i < 3; ++i)
            m_wrappedParties.push_back(Party(w.parties.duos[i], m_wrappedPlaylists));
    }
    Dirty("pro_wrapped_stats");
    Dirty("pro_wrapped_findings");
    Dirty("pro_wrapped_months");
    Dirty("pro_wrapped_parties");
    Dirty("pro_wrapped_empty");
}
