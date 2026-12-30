#include "core/game/PlaystyleInsights.hpp"
#include "utils/DisplayText.hpp"

#include <algorithm>
#include <cmath>
#include <format>
#include <iomanip>
#include <map>
#include <sstream>

namespace Playstyle {

    namespace {

        constexpr int kMinSplitGames = 8;
        constexpr int kRecentGames = 10;

        struct Sample {
            bool win = false;
            bool hasCar = false, hasPads = false, hasPlayer = false, hasHits = false, hasPossession = false;
            bool hasTouches = false, hasGoals = false, hasSaves = false, hasShots = false;
            bool hasDemosInflicted = false, hasDemosTaken = false;
            int kickoffs = 0;
            float boostPerMinute = 0.0f;
            float avgBoost = 0.0f;
            float timeAtZeroBoostPct = 0.0f;
            float timeFullBoostPct = 0.0f;
            float bigPads = 0.0f;
            float smallPads = 0.0f;
            float supersonicPct = 0.0f;
            float boostSpeedPct = 0.0f;
            float slowPct = 0.0f;
            float airPct = 0.0f;
            float wallPct = 0.0f;
            float avgSpeed = 0.0f;
            float powerslidesPerMin = 0.0f;
            float hits = 0.0f;
            float avgHitSpeed = 0.0f;
            float aerialHits = 0.0f;
            float firstTouchRate = 0.0f;
            float possessionPct = 0.0f;
            float demosInflicted = 0.0f;
            float demosTaken = 0.0f;
            float touches = 0.0f;
            float goals = 0.0f;
            float saves = 0.0f;
            float shots = 0.0f;
        };

        std::string FormatFloat(float val, int decimals = 1) {
            std::ostringstream ss;
            ss << std::fixed << std::setprecision(decimals) << val;
            return ss.str();
        }

        std::string FormatInt(float val) {
            return std::to_string(static_cast<int>(std::lround(val)));
        }

        std::string FormatPct(float val) {
            return std::to_string(static_cast<int>(std::lround(val))) + "%";
        }

        std::pair<std::string, std::string> FormatDistinctPct(float w, float l) {
            const int iw = static_cast<int>(std::lround(w));
            const int il = static_cast<int>(std::lround(l));
            if (iw != il) return {std::to_string(iw) + "%", std::to_string(il) + "%"};
            return {FormatFloat(w, 1) + "%", FormatFloat(l, 1) + "%"};
        }

        std::pair<std::string, std::string> FormatDistinctInt(float w, float l) {
            const int iw = static_cast<int>(std::lround(w));
            const int il = static_cast<int>(std::lround(l));
            if (iw != il) return {std::to_string(iw), std::to_string(il)};
            return {FormatFloat(w, 1), FormatFloat(l, 1)};
        }

        std::pair<std::string, std::string> FormatDistinctSpeed(float w, float l, bool imperial) {
            auto [win, loss] = FormatDistinctInt(DisplayText::SpeedIn(w, imperial), DisplayText::SpeedIn(l, imperial));
            const std::string unit = std::string(" ") + DisplayText::SpeedUnit(imperial);
            return {win + unit, loss + unit};
        }

        std::pair<std::string, std::string> FormatDistinctFloat(float w, float l, int dec = 1) {
            std::string sw = FormatFloat(w, dec);
            std::string sl = FormatFloat(l, dec);
            if (sw == sl) {
                sw = FormatFloat(w, dec + 1);
                sl = FormatFloat(l, dec + 1);
            }
            return {sw, sl};
        }

        std::string FormatSignedDelta(float delta, const std::string& unit) {
            const int rounded = static_cast<int>(std::lround(delta));
            std::string s;
            if (rounded > 0)
                s = "+" + std::to_string(rounded);
            else
                s = std::to_string(rounded);
            if (!unit.empty()) s += " " + unit;
            return s;
        }

        std::string FormatSignedDelta1Dec(float delta, const std::string& unit) {
            const float rounded = std::lround(delta * 10.0f) / 10.0f;
            std::ostringstream ss;
            if (rounded > 0.0f) ss << "+";
            ss << std::fixed << std::setprecision(1) << rounded;
            if (!unit.empty()) ss << (unit == "%" ? "" : " ") << unit;
            return ss.str();
        }

        struct MetricDef {
            const char* key;
            const char* label;
            const char* category;
            float (*getter)(const Sample&);
            std::string (*formatter)(float, bool imperial);
            std::string (*sentenceBuilder)(float winMean, float lossMean, bool imperial);
            bool Sample::* measured = &Sample::hasCar;
            int Sample::* attempts = nullptr;
        };

        const MetricDef kMetricDefs[] = {
            // Boost
            {"bpm", "Boost per minute", "Boost",
             [](const Sample& s) { return s.boostPerMinute; },
             [](float v, bool) { return FormatInt(v) + " / min"; },
             [](float w, float l, bool) { auto [sw, sl] = FormatDistinctInt(w, l); return "In wins you use " + sw + " boost per minute; in losses " + sl + "."; }},
            {"avg_boost", "Average boost", "Boost",
             [](const Sample& s) { return s.avgBoost; },
             [](float v, bool) { return FormatInt(v); },
             [](float w, float l, bool) { auto [sw, sl] = FormatDistinctInt(w, l); return "In wins your average boost is " + sw + "; in losses " + sl + "."; }},
            {"zero_boost", "Time at 0 boost", "Boost",
             [](const Sample& s) { return s.timeAtZeroBoostPct; },
             [](float v, bool) { return FormatPct(v); },
             [](float w, float l, bool) { auto [sw, sl] = FormatDistinctPct(w, l); return "In wins you spend " + sw + " of the time at zero boost; in losses " + sl + "."; }},
            {"full_boost", "Time full boost", "Boost",
             [](const Sample& s) { return s.timeFullBoostPct; },
             [](float v, bool) { return FormatPct(v); },
             [](float w, float l, bool) { auto [sw, sl] = FormatDistinctPct(w, l); return "In wins you spend " + sw + " of the time with full boost; in losses " + sl + "."; }},
            {"big_pads", "Big pads / game", "Boost",
             [](const Sample& s) { return s.bigPads; },
             [](float v, bool) { return FormatFloat(v, 1); },
             [](float w, float l, bool) { auto [sw, sl] = FormatDistinctFloat(w, l, 1); return "In wins you collect " + sw + " big pads per game; in losses " + sl + "."; }, &Sample::hasPads},
            {"small_pads", "Small pads / game", "Boost",
             [](const Sample& s) { return s.smallPads; },
             [](float v, bool) { return FormatFloat(v, 1); },
             [](float w, float l, bool) { auto [sw, sl] = FormatDistinctFloat(w, l, 1); return "In wins you collect " + sw + " small pads per game; in losses " + sl + "."; }, &Sample::hasPads},

            // Movement
            {"supersonic", "Supersonic", "Movement",
             [](const Sample& s) { return s.supersonicPct; },
             [](float v, bool) { return FormatPct(v); },
             [](float w, float l, bool) { auto [sw, sl] = FormatDistinctPct(w, l); return "In wins you spend " + sw + " of the time supersonic; in losses " + sl + "."; }},
            {"boost_speed", "Boost speed", "Movement",
             [](const Sample& s) { return s.boostSpeedPct; },
             [](float v, bool) { return FormatPct(v); },
             [](float w, float l, bool) { auto [sw, sl] = FormatDistinctPct(w, l); return "In wins you spend " + sw + " of the time at boost speed; in losses " + sl + "."; }},
            {"slow_speed", "Slow speed", "Movement",
             [](const Sample& s) { return s.slowPct; },
             [](float v, bool) { return FormatPct(v); },
             [](float w, float l, bool) { auto [sw, sl] = FormatDistinctPct(w, l); return "In wins you spend " + sw + " of the time slow; in losses " + sl + "."; }},
            {"air_time", "Air time", "Movement",
             [](const Sample& s) { return s.airPct; },
             [](float v, bool) { return FormatPct(v); },
             [](float w, float l, bool) { auto [sw, sl] = FormatDistinctPct(w, l); return "In wins you spend " + sw + " of the time in the air; in losses " + sl + "."; }},
            {"wall_time", "Wall time", "Movement",
             [](const Sample& s) { return s.wallPct; },
             [](float v, bool) { return FormatPct(v); },
             [](float w, float l, bool) { auto [sw, sl] = FormatDistinctPct(w, l); return "In wins you spend " + sw + " of the time on the wall; in losses " + sl + "."; }},
            {"avg_speed", "Average speed", "Movement",
             [](const Sample& s) { return s.avgSpeed; },
             [](float v, bool imperial) { return DisplayText::Speed(v, imperial); },
             [](float w, float l, bool imperial) { auto [sw, sl] = FormatDistinctSpeed(w, l, imperial); return "In wins your average speed is " + sw + "; in losses " + sl + "."; }},
            {"powerslides", "Powerslides / min", "Movement",
             [](const Sample& s) { return s.powerslidesPerMin; },
             [](float v, bool) { return FormatFloat(v, 1) + " / min"; },
             [](float w, float l, bool) { auto [sw, sl] = FormatDistinctFloat(w, l, 1); return "In wins you powerslide " + sw + " times per minute; in losses " + sl + "."; }},

            // Mechanics & Ball
            {"hits", "Hits / game", "Mechanics & Ball",
             [](const Sample& s) { return s.hits; },
             [](float v, bool) { return FormatFloat(v, 1); },
             [](float w, float l, bool) { auto [sw, sl] = FormatDistinctFloat(w, l, 1); return "In wins you average " + sw + " hits; in losses " + sl + "."; }, &Sample::hasPlayer},
            {"avg_hit_speed", "Average hit speed", "Mechanics & Ball",
             [](const Sample& s) { return s.avgHitSpeed; },
             [](float v, bool imperial) { return DisplayText::Speed(v, imperial); },
             [](float w, float l, bool imperial) { auto [sw, sl] = FormatDistinctSpeed(w, l, imperial); return "In wins your average hit speed is " + sw + "; in losses " + sl + "."; }, &Sample::hasHits},
            {"aerial_hits", "Aerial hits / game", "Mechanics & Ball",
             [](const Sample& s) { return s.aerialHits; },
             [](float v, bool) { return FormatFloat(v, 1); },
             [](float w, float l, bool) { auto [sw, sl] = FormatDistinctFloat(w, l, 1); return "In wins you average " + sw + " aerial hits; in losses " + sl + "."; }, &Sample::hasPlayer},
            {"first_touch", "Your first touch", "Mechanics & Ball",
             [](const Sample& s) { return s.firstTouchRate; },
             [](float v, bool) { return FormatPct(v); },
             [](float w, float l, bool) { auto [sw, sl] = FormatDistinctPct(w, l); return "You touch the ball first on " + sw + " of kickoffs in wins and " + sl + " in losses."; }, &Sample::hasPlayer, &Sample::kickoffs},
            {"possession", "Team possession", "Mechanics & Ball",
             [](const Sample& s) { return s.possessionPct; },
             [](float v, bool) { return FormatPct(v); },
             [](float w, float l, bool) { auto [sw, sl] = FormatDistinctPct(w, l); return "In wins your team holds " + sw + " possession; in losses " + sl + "."; }, &Sample::hasPossession},
            {"demos_inflicted", "Demos inflicted / game", "Mechanics & Ball",
             [](const Sample& s) { return s.demosInflicted; },
             [](float v, bool) { return FormatFloat(v, 1); },
             [](float w, float l, bool) { auto [sw, sl] = FormatDistinctFloat(w, l, 1); return "In wins you inflict " + sw + " demos; in losses " + sl + "."; }, &Sample::hasDemosInflicted},
            {"demos_taken", "Demos taken / game", "Mechanics & Ball",
             [](const Sample& s) { return s.demosTaken; },
             [](float v, bool) { return FormatFloat(v, 1); },
             [](float w, float l, bool) { auto [sw, sl] = FormatDistinctFloat(w, l, 1); return "In wins you take " + sw + " demos; in losses " + sl + "."; }, &Sample::hasDemosTaken},

            // Scoreboard
            {"touches", "Touches / game", "Scoreboard",
             [](const Sample& s) { return s.touches; },
             [](float v, bool) { return FormatFloat(v, 1); },
             [](float w, float l, bool) { auto [sw, sl] = FormatDistinctFloat(w, l, 1); return "In wins you average " + sw + " touches; in losses " + sl + "."; }, &Sample::hasTouches},
            {"goals", "Goals / game", "Scoreboard",
             [](const Sample& s) { return s.goals; },
             [](float v, bool) { return FormatFloat(v, 1); },
             [](float w, float l, bool) { auto [sw, sl] = FormatDistinctFloat(w, l, 1); return "In wins you average " + sw + " goals; in losses " + sl + "."; }, &Sample::hasGoals},
            {"saves", "Saves / game", "Scoreboard",
             [](const Sample& s) { return s.saves; },
             [](float v, bool) { return FormatFloat(v, 1); },
             [](float w, float l, bool) { auto [sw, sl] = FormatDistinctFloat(w, l, 1); return "In wins you average " + sw + " saves; in losses " + sl + "."; }, &Sample::hasSaves},
            {"shots", "Shots / game", "Scoreboard",
             [](const Sample& s) { return s.shots; },
             [](float v, bool) { return FormatFloat(v, 1); },
             [](float w, float l, bool) { auto [sw, sl] = FormatDistinctFloat(w, l, 1); return "In wins you average " + sw + " shots; in losses " + sl + "."; }, &Sample::hasShots},
        };

    } // namespace

    bool MatchMatchesPlaylist(const AnalyticsMatchRow& row, const std::string& playlistFilter) {
        if (playlistFilter.empty() || playlistFilter == "All" || playlistFilter == "all") {
            return true;
        }
        if (playlistFilter == "1v1") {
            if (row.playlistId == 10) return true;
            if (row.playlist == "Duel" || row.playlist == "duel" || row.playlist == "1v1" ||
                row.playlist == "Ranked Duel 1v1" || row.playlist.find("1v1") != std::string::npos) return true;
        } else if (playlistFilter == "2v2") {
            if (row.playlistId == 11) return true;
            if (row.playlist == "Doubles" || row.playlist == "doubles" || row.playlist == "2v2" ||
                row.playlist == "Ranked Doubles 2v2" || row.playlist.find("2v2") != std::string::npos) return true;
        } else if (playlistFilter == "3v3") {
            if (row.playlistId == 12 || row.playlistId == 13) return true;
            if (row.playlist == "Standard" || row.playlist == "standard" || row.playlist == "3v3" ||
                row.playlist == "Ranked Standard 3v3" || row.playlist.find("3v3") != std::string::npos) return true;
        }
        return row.playlist.find(playlistFilter) != std::string::npos;
    }

    PlaystyleReport ComputePlaystyle(const std::vector<AnalyticsMatchRow>& matches, const std::string& primaryId,
                                     const std::string& playlistFilter, bool imperial) {
        PlaystyleReport report;

        // Collect telemetry samples in original order (newest first)
        std::vector<Sample> samples;
        int totalMatchesInFilter = 0;
        int estimatedPads = 0, carGames = 0;
        for (const auto& match : matches) {
            if (!MatchMatchesPlaylist(match, playlistFilter)) continue;
            ++totalMatchesInFilter;
            const auto* player = match.analytics ? match.analytics->FindPlayer(primaryId) : nullptr;
            if (!player && !match.touches && !match.goals && !match.saves && !match.shots && !match.demos && !match.localStats) continue;
            auto& s = samples.emplace_back();
            s.win = match.win;
            s.hasPlayer = player != nullptr;
            s.hasTouches = player || match.touches;
            s.hasGoals = player || match.goals;
            s.hasSaves = player || match.saves;
            s.hasShots = player || match.shots;
            s.hasDemosInflicted = player || match.demos;
            s.hasDemosTaken = player || match.localStats;
            if (match.touches) s.touches = static_cast<float>(*match.touches);
            if (match.goals) s.goals = static_cast<float>(*match.goals);
            if (match.saves) s.saves = static_cast<float>(*match.saves);
            if (match.shots) s.shots = static_cast<float>(*match.shots);
            if (match.demos) s.demosInflicted = static_cast<float>(*match.demos);
            if (match.localStats) s.demosTaken = static_cast<float>(match.localStats->demoed);
            if (!player) continue;

            s.hits = static_cast<float>(player->hits);
            s.hasHits = player->hits > 0;
            s.avgHitSpeed = player->AverageHitSpeed();
            s.aerialHits = static_cast<float>(player->aerialHits);
            if (!match.demos) s.demosInflicted = static_cast<float>(player->demosInflicted);
            if (!match.localStats) s.demosTaken = static_cast<float>(player->demosTaken);
            if (!match.touches) s.touches = s.hits;
            if (!match.goals) s.goals = static_cast<float>(player->StatEvent("Goal"));
            if (!match.shots) s.shots = static_cast<float>(player->StatEvent("Shot"));
            if (!match.saves) s.saves = static_cast<float>(player->StatEvent("Save") + player->StatEvent("EpicSave") +
                                                           player->StatEvent("Epic Save"));

            const auto& a = *match.analytics;
            int firstTouches = 0;
            for (const auto& ko : a.kickoffs) {
                if (ko.firstTouchId.empty()) continue;
                ++s.kickoffs;
                firstTouches += ko.HasFirstTouchBy(primaryId);
            }
            if (s.kickoffs) s.firstTouchRate = 100.0f * firstTouches / s.kickoffs;
            const int myTeam = player->team >= 0 ? player->team : match.myTeam;
            if ((myTeam == 0 || myTeam == 1) && a.possessionSeconds[0] + a.possessionSeconds[1] > 0) {
                s.hasPossession = true;
                s.possessionPct = a.PossessionShare(myTeam) * 100.0f;
            }

            if (!player->car || player->car->sampledSeconds < CarTelemetry::MinSampleSeconds) continue;
            const auto& car = *player->car;
            ++carGames;
            s.hasCar = true;
            s.hasPads = !car.padsUnavailable;
            if (s.hasPads && !car.padsFromPickupEvents) ++estimatedPads;
            s.boostPerMinute = car.BoostPerMinute();
            s.avgBoost = car.AverageBoost();
            s.timeAtZeroBoostPct = car.Share(car.zeroBoostSeconds) * 100.0f;
            s.timeFullBoostPct = car.Share(car.fullBoostSeconds) * 100.0f;
            s.bigPads = static_cast<float>(car.bigPads);
            s.smallPads = static_cast<float>(car.smallPads);
            s.supersonicPct = car.Share(car.supersonicSeconds) * 100.0f;
            s.boostSpeedPct = car.Share(car.boostSpeedSeconds) * 100.0f;
            s.slowPct = car.Share(car.slowSeconds) * 100.0f;
            s.airPct = car.Share(car.airSeconds) * 100.0f;
            s.wallPct = car.Share(car.wallSeconds) * 100.0f;
            s.avgSpeed = car.AverageSpeed();
            s.powerslidesPerMin = car.powerslideCount * 60.0f / car.sampledSeconds;
        }

        report.totalMatchesWithTelemetry = static_cast<int>(samples.size());
        if (samples.empty()) {
            if (!playlistFilter.empty() && playlistFilter != "All" && playlistFilter != "all") {
                report.emptyMessage = "Play a " + playlistFilter + " match with OmniStats open to see your stats.";
            } else {
                report.emptyMessage = "Play a match with OmniStats open to see your stats.";
            }
            report.splitsEmptyMessage = std::format("Need at least {0} wins and {0} losses with telemetry.", kMinSplitGames);
            return report;
        }

        // Counts
        int wins = 0;
        int losses = 0;
        for (const auto& s : samples) {
            if (s.win)
                ++wins;
            else
                ++losses;
        }
        report.winsWithTelemetry = wins;
        report.lossesWithTelemetry = losses;

        report.sampleSummary = std::format("Stats for {} of {} match{} ({}W, {}L).", report.totalMatchesWithTelemetry,
                                           totalMatchesInFilter, totalMatchesInFilter == 1 ? "" : "es", wins, losses);
        if (carGames != report.totalMatchesWithTelemetry)
            report.sampleSummary += std::format(" Boost and movement use {} game{} with at least {} seconds of car data.",
                                                carGames, carGames == 1 ? "" : "s", CarTelemetry::MinSampleSeconds);
        if (estimatedPads)
            report.sampleSummary += std::format(" Pad counts use estimates from boost changes in {} game{}.", estimatedPads, estimatedPads == 1 ? "" : "s");

        const int recentCount = std::min(kRecentGames, report.totalMatchesWithTelemetry);
        const int previousCount = std::min(40, report.totalMatchesWithTelemetry - recentCount);
        report.recentCount = recentCount;
        report.previousCount = previousCount;
        if (previousCount) {
            report.recentFormSubtitle = std::format("Last {} games vs {} earlier game{} with telemetry.", recentCount, previousCount,
                                                    previousCount == 1 ? "" : "s");
            if (previousCount < recentCount) report.recentFormSubtitle += " The smaller group can change quickly.";
        } else {
            const int need = kRecentGames + 1 - recentCount;
            report.recentFormSubtitle = std::format("Play {} more game{} with telemetry to compare your latest {} with earlier games.",
                                                    need, need == 1 ? "" : "s", kRecentGames);
        }

        auto addRecentFormMetric = [&](const char* label, bool Sample::* measured,
                                       float Sample::* reading,
                                       std::string (*fmt)(float, bool),
                                       bool isInt,
                                       bool isPct,
                                       bool isSpeed) {
            int recent = 0, previous = 0;
            float recentSum = 0, prevSum = 0;
            for (int i = 0; i < recentCount + previousCount; ++i) {
                const auto& sample = samples[i];
                if (!(sample.*measured)) continue;
                if (i < recentCount)
                    recentSum += sample.*reading, ++recent;
                else
                    prevSum += sample.*reading, ++previous;
            }
            if (!recent && !previous) return;
            auto& rfm = report.recentForm.emplace_back();
            rfm.label = label;
            if (recent != recentCount || previous != previousCount)
                rfm.label += std::format(" · {} vs {} games", recent, previous);
            const float recentMean = recent ? recentSum / recent : 0;
            rfm.recentVal = recent ? fmt(recentMean, imperial) : DisplayText::kNoValue;
            if (recent && previous) {
                const float prevMean = prevSum / previous;
                rfm.previousVal = fmt(prevMean, imperial);
                const float delta = recentMean - prevMean;

                if (isPct) {
                    rfm.delta = FormatSignedDelta1Dec(delta, "pp");
                    const float r10 = std::lround(delta * 10.0f) / 10.0f;
                    rfm.tone = r10 > 0.0f ? 1 : (r10 < 0.0f ? -1 : 0);
                } else if (isSpeed) {
                    const float shown = DisplayText::SpeedIn(delta, imperial);
                    rfm.delta = FormatSignedDelta(shown, DisplayText::SpeedUnit(imperial));
                    const int rounded = static_cast<int>(std::lround(shown));
                    rfm.tone = rounded > 0 ? 1 : (rounded < 0 ? -1 : 0);
                } else if (isInt) {
                    rfm.delta = FormatSignedDelta(delta, "");
                    const int rounded = static_cast<int>(std::lround(delta));
                    rfm.tone = rounded > 0 ? 1 : (rounded < 0 ? -1 : 0);
                } else {
                    rfm.delta = FormatSignedDelta1Dec(delta, "");
                    const float r10 = std::lround(delta * 10.0f) / 10.0f;
                    rfm.tone = r10 > 0.0f ? 1 : (r10 < 0.0f ? -1 : 0);
                }
            } else {
                rfm.previousVal = previous ? fmt(prevSum / previous, imperial) : DisplayText::kNoValue;
            }
        };

        addRecentFormMetric("Boost per minute", &Sample::hasCar, &Sample::boostPerMinute, [](float v, bool) { return FormatInt(v); }, true, false, false);
        addRecentFormMetric("Supersonic", &Sample::hasCar, &Sample::supersonicPct, [](float v, bool) { return FormatPct(v); }, false, true, false);
        addRecentFormMetric("Avg hit speed", &Sample::hasHits, &Sample::avgHitSpeed, [](float v, bool imperial) { return DisplayText::Speed(v, imperial); }, false, false, true);
        addRecentFormMetric("Hits / game", &Sample::hasPlayer, &Sample::hits, [](float v, bool) { return FormatFloat(v, 1); }, false, false, false);

        struct Group {
            int games = 0, attempts = 0;
            double mean = 0, squaredError = 0;

            void Add(double x) {
                const double delta = x - mean;
                mean += delta / ++games;
                squaredError += delta * (x - mean);
            }
        };
        for (const auto& def : kMetricDefs) {
            Group w, l;
            for (const auto& sample : samples) {
                if (!(sample.*def.measured)) continue;
                auto& group = sample.win ? w : l;
                if (def.attempts) {
                    if (!(sample.*def.attempts)) continue;
                    group.attempts += sample.*def.attempts;
                }
                group.Add(def.getter(sample));
            }
            const int games = w.games + l.games;
            if (!games) continue;
            const float value = static_cast<float>((w.mean * w.games + l.mean * l.games) / games);
            report.metrics.push_back({def.key, def.label, def.category, value, def.formatter(value, imperial), games});
            if (def.attempts) {
                const int attempts = w.attempts + l.attempts;
                report.metrics.back().label += std::format(" · {} kickoff{}", attempts, attempts == 1 ? "" : "s");
                report.sampleSummary += " First touch averages your rate per game.";
            }
            if (w.games < kMinSplitGames || l.games < kMinSplitGames) continue;

            const double difference = w.mean - l.mean;
            double sd = std::sqrt((w.squaredError + l.squaredError) / (games - 2));
            // Perfectly separated groups have no within-group variation. Use the combined sample deviation.
            if (sd <= 1e-4 && std::abs(difference) > 1e-4) {
                const double between = difference * difference * w.games * l.games / games;
                sd = std::sqrt((w.squaredError + l.squaredError + between) / (games - 1));
            }
            if (sd <= 1e-4) continue;
            const float d = static_cast<float>(difference / sd);
            if (std::abs(d) <= 1e-3f) continue;
            WinSplit split;
            split.metricKey = def.key;
            split.winMean = static_cast<float>(w.mean);
            split.lossMean = static_cast<float>(l.mean);
            split.effectSize = d;
            const float size = std::abs(d);
            split.effectLabel = size >= 0.8f ? "Big difference" : size >= 0.5f ? "Medium difference"
                                                              : size >= 0.2f   ? "Small difference"
                                                                               : "Tiny difference";
            split.sentence = def.sentenceBuilder(split.winMean, split.lossMean, imperial);
            if (def.attempts)
                split.sentence += std::format(" {} kickoffs in {} wins, {} in {} losses.", w.attempts, w.games, l.attempts, l.games);
            else if (games != report.totalMatchesWithTelemetry)
                split.sentence += std::format(" {} wins, {} losses measured.", w.games, l.games);
            report.topSplits.push_back(std::move(split));
        }

        if (wins < kMinSplitGames || losses < kMinSplitGames) {
            report.splitsEmptyMessage = std::format("Each stat needs {0} wins and {0} losses with telemetry. Still needed: ", kMinSplitGames);
            if (wins < kMinSplitGames)
                report.splitsEmptyMessage += std::format("{} win{}", kMinSplitGames - wins, wins + 1 == kMinSplitGames ? "" : "s");
            if (wins < kMinSplitGames && losses < kMinSplitGames) report.splitsEmptyMessage += " and ";
            if (losses < kMinSplitGames)
                report.splitsEmptyMessage += std::format("{} loss{}", kMinSplitGames - losses, losses + 1 == kMinSplitGames ? "" : "es");
            report.splitsEmptyMessage += ".";
        } else if (report.topSplits.empty()) {
            report.splitsEmptyMessage = std::format("No differences to show among stats measured in at least {0} wins and {0} losses.", kMinSplitGames);
        } else {
            std::stable_sort(report.topSplits.begin(), report.topSplits.end(), [](const WinSplit& a, const WinSplit& b) {
                return std::abs(a.effectSize) > std::abs(b.effectSize);
            });
            if (report.topSplits.size() > 5) report.topSplits.resize(5);
        }
        return report;
    }

    AnalyticsTrendsReport ComputeAnalyticsTrends(const std::vector<AnalyticsMatchRow>& matches,
                                                 const std::string& playlistFilter) {
        AnalyticsTrendsReport report;
        report.overtimeGames.label = "Overtime games";
        report.oneGoalGames.label = "One-goal games";
        report.scoredFirst.label = "Scored first";
        report.concededFirst.label = "Conceded first";
        report.comebacks.label = "Comebacks (when trailing)";
        report.blownLeads.label = "Blown leads (when leading)";
        report.regulationGames.label = "Regulation";
        report.overtimeLengthGames.label = "Overtime";
        report.endedEarlyGames.label = "Ended early (forfeit)";

        std::map<std::string, TrendBucket> arenas;

        for (const auto& match : matches) {
            if (!MatchMatchesPlaylist(match, playlistFilter)) continue;

            ++report.overall.games;
            report.overall.wins += match.win;
            // Overtime & one-goal games
            const bool isOt = (match.analytics.has_value() && match.analytics->endedInOvertime) ||
                              (match.overtimeSeconds.has_value() && *match.overtimeSeconds > 0.0f);
            if (isOt) {
                ++report.overtimeGames.games;
                if (match.win) ++report.overtimeGames.wins;
            }
            if (std::abs(match.ourScore - match.theirScore) == 1) {
                ++report.oneGoalGames.games;
                if (match.win) ++report.oneGoalGames.wins;
            }

            // Arenas
            if (!match.arena.empty()) {
                TrendBucket& ab = arenas[match.arena];
                ab.label = match.arena;
                ++ab.games;
                if (match.win) ++ab.wins;
            }

            if (match.analytics.has_value()) {
                const auto& a = *match.analytics;
                const bool teamKnown = match.myTeam == 0 || match.myTeam == 1;

                // Scored first vs conceded first
                if (teamKnown && !a.goals.empty()) {
                    const int firstGoalTeam = a.goals.front().team;
                    if (firstGoalTeam == match.myTeam) {
                        ++report.scoredFirst.games;
                        if (match.win) ++report.scoredFirst.wins;
                    } else if (firstGoalTeam == 1 - match.myTeam) {
                        ++report.concededFirst.games;
                        if (match.win) ++report.concededFirst.wins;
                    }
                }

                // Scoreline summary: comebacks, blown leads, late winners, kickoff goals
                const ScorelineSummary s = AnalyzeScoreline(a, match.myTeam, match.win);
                if (s.maxDeficit > 0) {
                    ++report.comebacks.games;
                    if (s.comeback) ++report.comebacks.wins;
                }
                if (s.maxLead > 0) {
                    ++report.blownLeads.games;
                    if (s.blownLead) ++report.blownLeads.wins;
                }
                if (match.win && s.lateWinner) {
                    ++report.lateRegulationWinners;
                }
                if (teamKnown && !a.kickoffs.empty()) {
                    ++report.kickoffGames;
                    const auto ko = a.KickoffsFor(match.myTeam);
                    report.totalKickoffGoalsFor += ko.goalsFor;
                    report.totalKickoffGoalsAgainst += ko.goalsAgainst;
                    report.totalKickoffs += static_cast<int>(a.kickoffs.size());
                    report.teamFirstTouch.AddGame(ko.firstTouchesWon, ko.firstTouches);
                    report.teamPossession.AddGame(ko.possessionsWon, ko.possessions);
                }

                // Match length
                if (isOt) {
                    ++report.overtimeLengthGames.games;
                    if (match.win) ++report.overtimeLengthGames.wins;
                } else if (a.EndedEarly()) {
                    ++report.endedEarlyGames.games;
                    if (match.win) ++report.endedEarlyGames.wins;
                } else {
                    ++report.regulationGames.games;
                    if (match.win) ++report.regulationGames.wins;
                }
            }
        }

        if (report.kickoffGames > 0) {
            report.goalsAfterKickoffForPerGame = static_cast<float>(report.totalKickoffGoalsFor) / report.kickoffGames;
            report.goalsAfterKickoffAgainstPerGame = static_cast<float>(report.totalKickoffGoalsAgainst) / report.kickoffGames;
        }

        for (auto& [_, ab] : arenas) {
            report.busiestArenaGames = std::max(report.busiestArenaGames, ab.games);
            if (ab.games >= AnalyticsTrendsReport::MinArenaGames) {
                report.byArena.push_back(ab);
            }
        }
        std::stable_sort(report.byArena.begin(), report.byArena.end(),
                         [](const TrendBucket& a, const TrendBucket& b) { return a.games > b.games; });

        return report;
    }

} // namespace Playstyle
