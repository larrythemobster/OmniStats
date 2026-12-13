#include "network/telemetry/MatchSummary.hpp"

#include "core/state/MatchSaveSnapshot.hpp"
#include "network/api/DeviceIdentity.hpp"

#include <algorithm>
#include <cmath>

namespace MatchSummary {
    namespace {
        constexpr float kMinCarSeconds = 60.0f;

        const char* PlaylistKey(int playlistId) {
            switch (playlistId) {
            case 10:
                return "1v1";
            case 11:
                return "2v2";
            case 13:
                return "3v3";
            default:
                return nullptr;
            }
        }

        int Count(int value, int limit) {
            return std::clamp(value, 0, limit);
        }

        double Rounded(double value, double limit) {
            return std::round(std::clamp(value, 0.0, limit) * 10000.0) / 10000.0;
        }

        double Share(float value) {
            return Rounded(value, 1);
        }
    }

    bool SupportedPlaylist(int playlistId) {
        return PlaylistKey(playlistId) != nullptr;
    }

    std::string RankGroup(std::string_view tier) {
        if (tier.starts_with("Supersonic Legend")) return "ssl";
        if (tier.starts_with("Grand Champion")) return "grand_champion";
        if (tier.starts_with("Champion")) return "champion";
        if (tier.starts_with("Diamond")) return "diamond";
        if (tier.starts_with("Platinum")) return "platinum";
        if (tier.starts_with("Gold")) return "gold";
        if (tier.starts_with("Silver")) return "silver";
        if (tier.starts_with("Bronze")) return "bronze";
        return "unranked";
    }

    std::string MatchId(std::string_view matchGuid) {
        return DeviceIdentity::Sha256Hex(matchGuid).substr(0, 32);
    }

    std::optional<nlohmann::json> Build(const MatchSaveSnapshot& m) {
        const char* key = PlaylistKey(m.playlistId);
        if (!key || !m.validResult || m.resultPending || m.matchGuid.empty() || (m.myTeam != 0 && m.myTeam != 1) ||
            m.winnerTeam < 0 || !(m.durationSeconds > 0.0f))
            return std::nullopt;
        const auto self = m.roster.find(m.myPrimaryId);
        if (self == m.roster.end()) return std::nullopt;
        const auto& me = self->second;
        const auto tier = me.playlistTiers.find(key);

        nlohmann::json out;
        out["mid"] = MatchId(m.matchGuid);
        out["playlist"] = m.playlistId;
        out["rank_group"] = RankGroup(tier != me.playlistTiers.end() ? tier->second : me.rankTier);
        out["result"] = m.winnerTeam == m.myTeam ? "W" : "L";
        out["duration_s"] = std::clamp(static_cast<int>(std::lround(m.durationSeconds + m.overtimeSeconds)), 1, 7200);
        out["goals"] = Count(me.goals, 1000);
        out["saves"] = Count(me.saves, 1000);
        out["shots"] = Count(me.shots, 1000);
        out["assists"] = Count(me.assists, 1000);
        if (!m.analytics) return out;

        const auto& a = *m.analytics;
        if (a.possessionSeconds[0] + a.possessionSeconds[1] > 0.0f) out["possession_share"] = Rounded(a.PossessionShare(m.myTeam), 1);
        int kickoffs = 0, firstTouch = 0, possession = 0, goalsFor = 0, goalsAgainst = 0;
        for (const auto& k : a.kickoffs) {
            if (k.firstTouchTeam != 0 && k.firstTouchTeam != 1) continue;
            ++kickoffs;
            firstTouch += k.firstTouchTeam == m.myTeam;
            possession += k.possessionTeam == m.myTeam;
            goalsFor += k.goalTeam == m.myTeam;
            goalsAgainst += k.goalTeam == 1 - m.myTeam;
        }
        if (kickoffs > 0) {
            out["kickoffs"] = Count(kickoffs, 1000);
            out["kickoff_first_touch_won"] = Count(firstTouch, kickoffs);
            out["kickoff_possession_won"] = Count(possession, kickoffs);
            out["kickoff_goals_for"] = Count(goalsFor, kickoffs);
            out["kickoff_goals_against"] = Count(goalsAgainst, kickoffs);
        }

        const auto* p = a.FindPlayer(m.myPrimaryId);
        if (!p) return out;
        out["hits"] = Count(p->hits, 10000);
        out["aerial_hits"] = Count(p->aerialHits, 10000);
        out["hard_hits"] = Count(p->hardHits, 10000);
        out["first_touches"] = Count(p->firstTouches, 10000);
        out["hits_by_third"] = {Count(p->hitsByThird[0], 10000), Count(p->hitsByThird[1], 10000), Count(p->hitsByThird[2], 10000)};
        out["demos_out"] = Count(p->demosInflicted, 1000);
        out["demos_in"] = Count(p->demosTaken, 1000);
        if (!p->car || p->car->sampledSeconds < kMinCarSeconds) return out;

        const auto& c = *p->car;
        out["avg_speed"] = Rounded(c.AverageSpeed(), 100);
        out["avg_boost"] = Rounded(c.AverageBoost(), 100);
        out["boost_per_min"] = Rounded(c.BoostPerMinute(), 5000);
        out["supersonic_share"] = Share(c.Share(c.supersonicSeconds));
        out["slow_share"] = Share(c.Share(c.slowSeconds));
        out["ground_share"] = Share(c.Share(c.groundSeconds));
        out["air_share"] = Share(c.Share(c.airSeconds));
        out["wall_share"] = Share(c.Share(c.wallSeconds));
        out["zero_boost_share"] = Share(c.Share(c.zeroBoostSeconds));
        out["full_boost_share"] = Share(c.Share(c.fullBoostSeconds));
        out["boost_bands"] = {Share(c.Share(c.boostBandSeconds[0])), Share(c.Share(c.boostBandSeconds[1])),
                              Share(c.Share(c.boostBandSeconds[2])), Share(c.Share(c.boostBandSeconds[3]))};
        out["powerslides"] = Count(c.powerslideCount, 10000);
        if (c.padsFromPickupEvents && c.bigPads + c.smallPads > 0) {
            out["big_pads"] = Count(c.bigPads, 10000);
            out["small_pads"] = Count(c.smallPads, 10000);
            out["stolen_big"] = Count(c.stolenBigPads, 10000);
            out["stolen_small"] = Count(c.stolenSmallPads, 10000);
        }
        return out;
    }
}
