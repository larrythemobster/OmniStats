#include "ui/streaming/StreamingSnapshot.hpp"
#include "core/config/Config.hpp"
#include "core/game/PlaylistMetadata.hpp"
#include "core/game/RankTiers.hpp"
#include "ui/Formatting.hpp"
#include "ui/rml/controller/RmlUiHelpers.hpp"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <unordered_set>

namespace Streaming {
    namespace {
        using Json = nlohmann::json;
        using namespace RmlUiDetail;

        std::string Css(ColorRGBA c) {
            auto channel = [](float v) { return std::isfinite(v) ? static_cast<int>(std::lround(std::clamp(v, 0.0f, 1.0f) * 255)) : 0; };
            char text[10]{};
            std::snprintf(text, sizeof(text), "#%02x%02x%02x%02x", channel(c.r), channel(c.g), channel(c.b), channel(c.a));
            return text;
        }

        Json Theme(const ConfigData& c) {
            return {{"bg", Css(c.themeBg)}, {"card", Css(c.themeStatBox)}, {"text", Css(c.themeText)}, {"muted", Css(c.themeMuted)}, {"accent", Css(c.themeAccent)}, {"win", Css(c.themeWin)}, {"loss", Css(c.themeLoss)}, {"border", Css(c.themeBorder)}, {"graph", Css(c.themeGraphLine)}, {"baseline", Css(c.themeGraphBaseline)}, {"grid", Css(c.themeGraphGrid)}, {"roster", Css(c.themeRosterCard)}, {"roster-self", Css(c.themeRosterCardSelf)}, {"badge", Css(c.themeBadgeBg)}, {"fontUi", c.font_ui}, {"fontMono", c.font_mono}, {"fontDisplay", c.font_display}};
        }

        bool IsLiveMatch(const LiveMatchSnapshot& match) {
            return match.inMatch && !match.nonLiveReplayActive && !match.spectating &&
                   !PlaylistMetadata::IsNonRecordable(match.playlistId);
        }

        std::string Playlist(const ConfigData& c, const LiveMatchSnapshot* match, std::string_view requested) {
            if (const auto* mode = PlaylistMetadata::FindRatingMode(requested); mode && requested != "best") {
                if (!mode->extra || c.show_extra_playlists) return mode->key;
                requested = "follow";
            }
            if (match && (requested == "follow" || (requested.empty() && c.rank_progress_follow_current_playlist))) {
                auto key = PlaylistMetadata::MmrKey(match->playlistId);
                if (const auto* mode = PlaylistMetadata::FindRatingMode(key); mode && key != "best" && (!mode->extra || c.show_extra_playlists)) return key;
            }
            const auto* fallback = PlaylistMetadata::FindRatingMode(c.rank_progress_mmr_category);
            return fallback && fallback->category != MmrCategory::Best && (!fallback->extra || c.show_extra_playlists) ? fallback->key : "2v2";
        }

        struct Rating {
            int mmr = 0;
            std::string tier;
            int matches = 0;
        };
        Rating PlayerRating(const PlayerData& p, const std::string& key) {
            Rating r;
            if (auto it = p.playlists.find(key); it != p.playlists.end()) r.mmr = it->second;
            if (auto it = p.playlistTiers.find(key); it != p.playlistTiers.end()) r.tier = it->second;
            if (auto it = p.playlistMatches.find(key); it != p.playlistMatches.end()) r.matches = it->second;
            if (key != "casual" && r.mmr > 0 && (r.tier.empty() || r.tier == "Unranked"))
                r.tier = RankTiers::GetRankTierForPlaylistMmr(key, r.mmr);
            return r;
        }

        Json RatingJson(const Rating& r, const std::string& key, const ConfigData& c, bool lobby) {
            const int tier = TierResourceIndex(r.tier), div = DivisionLevel(r.tier);
            const std::string label = RankTiers::RankTierName(tier, lobby ? div - 1 : -1);
            static constexpr const char* divisions[]{"", "Division I", "Division II", "Division III", "Division IV"};
            return {{"mmr", r.mmr > 0 ? Json(r.mmr) : Json(nullptr)},
                    {"tier", r.mmr > 0 ? (lobby ? Format::AbbreviateRank(label, c.use_roman_numerals) : Format::RankTier(label, c.use_roman_numerals)) : ""},
                    {"tierIcon", tier},
                    {"division", lobby ? Json(div) : Json(div && !c.use_roman_numerals ? "Division " + std::to_string(div) : divisions[div])},
                    {"playlist", MmrLabel(StringToMmrCategory(key))},
                    {"matches", r.matches}};
        }

        std::vector<SessionMatchSummary> Recent(const LiveMatchSnapshot& live, std::span<const SessionMatchSummary> saved,
                                                const std::string& account) {
            std::vector<SessionMatchSummary> result;
            std::unordered_set<std::string> seen;
            auto add = [&](const SessionMatchSummary& match) {
                if (match.pendingTrackerConfirmation || (!match.account.empty() && match.account != account)) return;
                if (!match.matchGuid.empty() && !seen.insert(match.matchGuid).second) return;
                result.push_back(match);
            };
            for (const auto& match : saved)
                add(match);
            if (live.finalizedSessionMatches)
                for (auto it = live.finalizedSessionMatches->rbegin(); it != live.finalizedSessionMatches->rend(); ++it)
                    if (!account.empty() && it->account == account) add(*it);
            std::stable_sort(result.begin(), result.end(), [](const auto& a, const auto& b) { return a.endedAtUnix > b.endedAtUnix; });
            return result;
        }
    }

    void SnapshotBuilder::Observe(std::shared_ptr<const LiveMatchSnapshot> live, const ConfigData& config) {
        if (!live) return;
        const auto& account = live->myPrimaryId.empty() ? config.last_primary_id : live->myPrimaryId;
        if (account != m_account) {
            m_account = account;
            m_lastMatch.reset();
            m_self.reset();
        }
        m_live = std::move(live);
        // A game can end and leave the arena between two service ticks.
        if (IsLiveMatch(*m_live) ||
            (m_live->matchFinalized && m_lastMatch && m_live->activeMatchGeneration == m_lastMatch->activeMatchGeneration &&
             m_live->matchGuid == m_lastMatch->matchGuid && !m_live->spectating && !m_live->nonLiveReplayActive &&
             !PlaylistMetadata::IsNonRecordable(m_live->playlistId)))
            m_lastMatch = m_live;
        if (auto it = m_live->roster.find(m_account); it != m_live->roster.end() && !m_live->nonLiveReplayActive && !m_live->spectating) {
            if (!m_self)
                m_self = it->second;
            else {
                for (const auto& [key, mmr] : it->second.playlists)
                    m_self->playlists[key] = mmr;
                for (const auto& [key, tier] : it->second.playlistTiers)
                    m_self->playlistTiers[key] = tier;
                for (const auto& [key, matches] : it->second.playlistMatches)
                    m_self->playlistMatches[key] = matches;
            }
        }
    }

    void ApplyProPerks(nlohmann::json& payload, const ConfigData& config, bool pro) {
        payload["brand"] = !pro;
        payload["style"] = pro ? config.streaming_style : "default";
    }

    nlohmann::json SnapshotBuilder::Build(const ConfigData& c, std::span<const SessionMatchSummary> saved,
                                          std::string_view widget, std::string_view playlist, bool hideNames) const {
        Json result{{"theme", Theme(c)}, {"motion", c.motion_level > 0}};
        if (!m_live) return result;
        const auto& live = *m_live;
        const auto key = Playlist(c, m_lastMatch.get(), playlist);
        const auto& graph = *live.sessionGraph;
        const auto* account = graph.mmrOwnerPrimaryId.empty() ? graph.Owner() : graph.FindAccount(m_account);
        const auto* series = account ? account->FindPlaylist(key) : nullptr;

        if (widget == "rank" || widget == "mmr") {
            Rating rating = m_self ? PlayerRating(*m_self, key) : Rating{};
            if ((!IsLiveMatch(live) || rating.mmr <= 0) && series && !series->visible.empty()) {
                const int current = series->VisibleAt(series->visible.size() - 1).mmr;
                if (current != rating.mmr) {
                    rating.mmr = current;
                    rating.tier = key == "casual" ? "" : RankTiers::GetRankTierForPlaylistMmr(key, current);
                }
            }
            result["rank"] = RatingJson(rating, key, c, false);
        }
        if (widget == "session") {
            const auto& t = live.sessionTotals;
            const int count = t.wins + t.losses;
            result["session"] = {{"wins", t.wins}, {"losses", t.losses}, {"winRate", count ? Json(100.0 * t.wins / count) : Json(nullptr)}};
        }
        if (widget == "mmr") {
            const auto& totals = live.sessionTotals;
            std::optional<int> change;
            if (totals.rating) {
                if (const auto it = totals.rating->byKey.find(key); it != totals.rating->byKey.end()) change = it->second.value;
            } else if (const auto it = totals.mmrChangeByPlaylist.find(key); it != totals.mmrChangeByPlaylist.end()) {
                change = it->second;
            }
            result["session"] = {{"mmrChange", change ? Json(*change) : Json(nullptr)},
                                 {"startMmr", series && series->opening ? Json(series->opening->mmr) : Json(nullptr)}};
        }
        if (widget == "graph") {
            auto points = Json::array();
            if (series) {
                if (series->opening && series->HasVisibleMatchSamples()) points.push_back(static_cast<float>(series->opening->mmr));
                for (size_t i = 0; i < series->visible.size(); ++i)
                    points.push_back(static_cast<float>(series->VisibleAt(i).mmr));
            }
            result["graph"] = {{"points", std::move(points)},
                               {"baseline", series && series->opening ? Json(series->opening->mmr) : Json(nullptr)}};
        }
        if (widget == "history" || widget == "streak") {

            if (widget == "history") {
                auto list = Json::array();
                for (const auto& m : Recent(live, saved, m_account)) {
                    if (list.size() >= 20) break;
                    uint64_t id = kFnvOffset;
                    HashAppend(id, m.matchGuid);
                    if (m.matchGuid.empty()) HashAppend(id, static_cast<uint64_t>(m.endedAtUnix));
                    list.push_back({{"id", std::to_string(id)}, {"win", m.win}, {"playlist", m.mode}, {"score", std::to_string(m.ourScore) + "-" + std::to_string(m.theirScore)}});
                }
                result["history"] = std::move(list);
            } else {

                int streak = 0;
                if (live.finalizedSessionMatches)
                    for (auto it = live.finalizedSessionMatches->rbegin(); it != live.finalizedSessionMatches->rend(); ++it) {
                        const auto& match = *it;
                        if (m_account.empty() || match.pendingTrackerConfirmation || match.account != m_account) continue;
                        if ((streak > 0 && !match.win) || (streak < 0 && match.win)) break;
                        streak += match.win ? 1 : -1;
                    }
                result["session"] = {{"streak", streak}};
            }
        }
        if (widget == "match") {
            result["match"] = {{"active", false}};
            if (m_lastMatch) {
                const auto& m = *m_lastMatch;
                const int sec = std::isfinite(m.timeSeconds) ? std::max(0, static_cast<int>(m.timeSeconds)) : 0;
                char clock[32]{};
                std::snprintf(clock, sizeof(clock), "%s%d:%02d", m.bOvertime ? "+" : "", sec / 60, sec % 60);
                result["match"] = {{"active", true}, {"retained", live.matchFinalized || !IsLiveMatch(live)}, {"blue", m.score[0]}, {"orange", m.score[1]}, {"clock", clock}, {"goals", m.currentMatch.goalsSelf}, {"assists", m.currentMatch.assistsSelf}, {"saves", m.currentMatch.savesSelf}, {"shots", m.currentMatch.shotsSelf}};
            }
        }
        if (widget == "lobby") {
            auto players = Json::array();
            if (IsLiveMatch(live) && !live.matchFinalized) {
                hideNames = hideNames || c.streaming_hide_names;
                std::vector<const PlayerData*> roster;
                for (const auto& [id, p] : live.roster)
                    if (p.team == 0 || p.team == 1) roster.push_back(&p);
                std::sort(roster.begin(), roster.end(), [&](const auto* a, const auto* b) {
                    if (a->team != b->team) return a->team < b->team;
                    const int am = PlayerRating(*a, key).mmr, bm = PlayerRating(*b, key).mmr;
                    return am != bm ? am > bm : a->name < b->name;
                });
                int anonymousIndex = 0;
                const auto streakKey = c.show_player_streaks ? PlaylistMetadata::MmrKey(live.playlistId) : std::string{};
                for (const auto* p : roster) {
                    const bool self = p->primaryId == m_account;
                    auto player = RatingJson(PlayerRating(*p, key), key, c, true);
                    player["team"] = p->team;
                    player["self"] = self;
                    player["name"] = hideNames ? (self ? "You" : "Player " + std::to_string(++anonymousIndex)) : p->name;
                    if (!p->fetched && PlayerRating(*p, key).mmr <= 0 && (c.enable_mmr_tracking || c.custom_api_enabled))
                        player["tierIcon"] = 23;
                    if (!hideNames) {
                        const auto sep = p->primaryId.find('|');
                        if (sep != std::string::npos) {
                            const auto platform = p->primaryId.substr(0, sep);
                            player["platform"] = PlatformBadgeLabel(PlatformKindFor(platform), platform);
                        }
                    }
                    if (c.show_account_wins_overlay && p->totalWins >= 0) player["wins"] = p->totalWins;
                    if (!streakKey.empty()) {
                        if (const int streak = p->StreakFor(streakKey)) player["streak"] = streak;
                    }
                    players.push_back(std::move(player));
                }
            }
            result["romanDivisions"] = c.use_roman_numerals;
            result["lobby"] = std::move(players);
        }
        return result;
    }
}
