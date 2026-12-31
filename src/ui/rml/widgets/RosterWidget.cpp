#include "ui/rml/RmlUiPch.hpp"
#include "utils/DisplayText.hpp"
#include "core/game/PlaylistMetadata.hpp"
#include "core/game/RankProgress.hpp"
#include "core/game/RankTiers.hpp"
#include "ui/Formatting.hpp"
#include "ui/rml/controller/RmlUiController.hpp"

using namespace RmlUiDetail;

namespace {
    int RankOrder(const std::string& tier) {
        return TierResourceIndex(tier) * 5 + DivisionLevel(tier);
    }

    struct BestRank {
        std::string playlist = "best";
        std::string tier = "Unranked";
        int mmr = 0;
        int order = 0;
        bool estimated = false;
    };

    // Playlists reach the same rank at different MMR, so ranks are compared before MMR.
    BestRank FindBestRank(const PlayerData& p, bool extraPlaylists) {
        BestRank best;
        if (p.playlists.empty()) {
            best.mmr = p.mmr;
            best.tier = p.rankTier;
            if (p.mmr > 0 && (best.tier.empty() || best.tier == "Unranked")) {
                best.tier = RankTiers::GetRankTierForPlaylistMmr(best.playlist, p.mmr);
                best.estimated = true;
            }
            best.order = RankOrder(best.tier);
            return best;
        }
        bool bestReported = false;
        for (const auto& mode : PlaylistMetadata::kRatingModes) {
            if (mode.teamSize == 0 || (mode.extra && !extraPlaylists)) continue;
            const auto rating = p.playlists.find(mode.key);
            if (rating == p.playlists.end() || rating->second <= 0) continue;
            const int mmr = rating->second;
            const auto reportedTier = p.playlistTiers.find(mode.key);
            // An unplayed playlist still has a starting MMR, so an implied rank never beats a reported one.
            const bool reported = reportedTier != p.playlistTiers.end() && RankOrder(reportedTier->second) > 0;
            if (bestReported && !reported) continue;
            std::string tier = reported ? reportedTier->second : RankTiers::GetRankTierForPlaylistMmr(mode.key, mmr);
            const int order = RankOrder(tier);
            if (reported == bestReported && std::pair(order, mmr) <= std::pair(best.order, best.mmr)) continue;
            best = {mode.key, std::move(tier), mmr, order, !reported};
            bestReported = reported;
        }
        return best;
    }

    RankProgress::Progress RankProgressFor(const PlayerData* player, const std::string& playlist, int mmr) {
        std::string reportedTier;
        if (player && playlist != "t") {
            const auto mmrIt = player->playlists.find(playlist);
            const auto tierIt = player->playlistTiers.find(playlist);
            if (mmrIt != player->playlists.end() && tierIt != player->playlistTiers.end() && mmrIt->second == mmr) reportedTier = tierIt->second;
        }
        return RankProgress::Compute(RankTiers::RankThresholdsForPlaylist(playlist), mmr, reportedTier);
    }

    std::string PlaylistImageForName(const std::string& playlist) {
        const int index = PlaylistResourceIndex(playlist);
        return index >= 0 ? "res://images/Playlists/" + std::to_string(index) + ".png" : "";
    }
}

std::string RmlUiController::BestRankTier(const PlayerData& p) const {
    auto best = FindBestRank(p, m_config.show_extra_playlists);
    return best.order > 0 ? std::move(best.tier) : std::string{};
}

RmlLiveModel::RosterViewModel RmlLiveModel::BuildRoster(const RmlRenderSnapshot& snap, const ConfigData& config,
                                                        MmrCategory selectedCategory, bool ranksOn, int streakPlaylistId) {
    RosterViewModel view;
    const auto streakKey = PlaylistMetadata::MmrKey(streakPlaylistId);
    if (!streakKey.empty()) view.streak_playlist = MmrLabel(PlaylistMetadata::Category(streakPlaylistId));
    view.category = MmrCategoryToString(selectedCategory);
    view.category_label = "MMR · " + MmrLabel(selectedCategory);
    if (config.use_rank_icons) view.playlist_icon = PlaylistImageForName(view.category);
    const auto& category = view.category;
    const bool showsBest = category == "best";
    struct Entry {
        const PlayerData* player;
        BestRank best;
        int mmr;
        int sortMmr;
    };
    std::array<std::vector<Entry>, 2> teams;
    for (const auto& [_, p] : snap.live->roster) {
        if (p.team != 0 && p.team != 1) continue;
        auto& entry = teams[p.team].emplace_back(Entry{.player = &p});
        if (showsBest) {
            entry.best = FindBestRank(p, config.show_extra_playlists);
            entry.mmr = entry.sortMmr = entry.best.mmr;
        } else {
            const auto it = p.playlists.find(category);
            entry.mmr = it != p.playlists.end() ? it->second : 0;
            entry.sortMmr = entry.mmr > 0 ? entry.mmr : p.mmr;
        }
    }

    for (size_t index = 0; index < teams.size(); ++index) {
        auto& players = teams[index];
        std::sort(players.begin(), players.end(), [](const Entry& a, const Entry& b) {
            if (a.best.order != b.best.order) return a.best.order > b.best.order;
            if (a.sortMmr != b.sortMmr) return a.sortMmr > b.sortMmr;
            return a.player->name < b.player->name;
        });
        auto& team = view.teams[index];
        team.label = index == 0 ? "BLUE" : "ORANGE";
        team.css_class = index == 0 ? "team-block blue" : "team-block orange";
        team.players.reserve(players.size());

        for (const auto& entry : players) {
            const auto* p = entry.player;
            auto& row = team.players.emplace_back();
            row.name = SanitizeRmlText(p->name);
            row.self = !snap.myPrimaryId.empty() && p->primaryId == snap.myPrimaryId;
            if (!streakKey.empty()) {
                row.streak = p->StreakFor(streakKey);
                if (row.streak != 0)
                    row.streak_label = (row.streak > 0 ? "W" : "L") + std::to_string(std::abs(static_cast<int64_t>(row.streak)));
            }
            const bool settled = p->fetched || !ranksOn;
            const int mmr = entry.mmr;
            const std::string& rankSource = showsBest ? entry.best.playlist : category;
            std::string tier = entry.best.tier;
            if (!showsBest) {
                if (const auto it = p->playlistTiers.find(category); it != p->playlistTiers.end()) tier = it->second;
                if (category != "casual" && (tier.empty() || tier == "Unranked") && mmr > 0)
                    tier = RankTiers::GetRankTierForPlaylistMmr(category, mmr);
            }

            const bool showRank = ranksOn || p->fetched || mmr > 0;
            const bool showRankName = !config.use_rank_icons && mmr > 0 && rankSource != "casual" &&
                                      !tier.empty() && tier != "Unranked";
            if (showRankName && !config.second_monitor_mode) {
                row.rank_label = SanitizeRmlText(Format::RankTier(tier, config.use_roman_numerals)) + " (" + std::to_string(mmr) + ")";
            } else if (showRank) {
                row.rank_label = mmr > 0 ? std::to_string(mmr) : settled ? DisplayText::kNoValue
                                                                         : "...";
                row.rank_tip = mmr > 0 || (config.use_rank_icons && p->fetched)
                                   ? SanitizeRmlText(Format::RankTier(tier, config.use_roman_numerals))
                               : p->fetchFailed ? "Couldn't load rank"
                               : p->fetched     ? "Unranked"
                                                : "Fetching rank...";
            }
            row.rank_color = CssColor(Format::RankColor(tier));
            if (showRank && config.use_rank_icons) {
                const int tierIndex = (settled || mmr > 0) ? TierResourceIndex(tier) : 23;
                row.rank_icon = "res://images/Tiers/" + std::to_string(tierIndex) + ".png";
                const int division = (settled || mmr > 0) ? DivisionLevel(tier) : 0;
                if (division > 0) {
                    const int filled = DivisionColorResourceIndex(tier);
                    for (int d = 4; d >= 1; --d)
                        row.divisions[4 - d] = "res://images/Divisions/" + std::to_string(d <= division ? filled : 0) + ".png";
                }
            }
            if (mmr > 0) {
                if (showsBest) {
                    row.rank_source = rankSource == "best" ? "Unknown" : MmrLabel(StringToMmrCategory(rankSource));
                    if (entry.best.estimated) row.rank_source += " est.";
                }
                const auto matchesIt = p->playlistMatches.find(rankSource);
                if (matchesIt != p->playlistMatches.end() && matchesIt->second > 0) {
                    const int count = matchesIt->second;
                    row.match_count = std::to_string(count) + (count == 1 ? " match" : " matches");
                }
            }
            if (config.show_account_wins_overlay && p->totalWins >= 0) row.wins = std::to_string(p->totalWins) + " wins";

            if (CanOpenPlayerProfile(p->primaryId, p->name)) {
                row.profile_id = SanitizeRmlText(p->primaryId);
                row.profile_action = "player-profile-open";
            }
            if (const auto pos = p->primaryId.find('|'); pos != std::string::npos && pos > 0) {
                const auto platform = p->primaryId.substr(0, pos);
                const auto kind = PlatformKindFor(platform);
                row.platform = SanitizeRmlText(PlatformBadgeLabel(kind, platform));
                row.platform_class = PlatformClass(kind);
            }

            if (!row.self) {
                if (const auto identity = PlayerNotes::IdentityFromPrimaryId(p->primaryId)) {
                    const auto key = identity->Key();
                    const auto note = snap.notePreviews.find(key);
                    if (note != snap.notePreviews.end()) {
                        row.scout.value = {"note-badge tooltip-host", "SCOUT", SanitizeRmlText(note->second), true};
                    } else if (snap.notesLoaded) {
                        row.scout.value = {"note-add", "Scout", {}};
                    }
                    if (row.scout.size()) row.primary_id = SanitizeRmlText(p->primaryId);
                    if (const auto tags = snap.noteTags.find(key); tags != snap.noteTags.end()) {
                        const auto count = tags->second.size();
                        row.tags.reserve(std::min<size_t>(count, 3));
                        for (size_t i = 0; i < std::min<size_t>(count, 2); ++i)
                            row.tags.push_back({SanitizeRmlText(tags->second[i])});
                        if (count > 2) row.tags.push_back({"+" + std::to_string(count - 2)});
                    }
                }
                if (p->hasLifetimeData) {
                    const int withGames = p->lifetimeWinsWith + p->lifetimeLossesWith;
                    const int againstGames = p->lifetimeWinsAgainst + p->lifetimeLossesAgainst;
                    row.first_encounter = withGames <= 0 && againstGames <= 0 && p->lifetimeUndecided <= 0;
                    if (!row.first_encounter && withGames) {
                        row.with_record = "with " + FormatRecord(p->lifetimeWinsWith, p->lifetimeLossesWith);
                        row.with_tip = "As teammates: " + EncounterDetail(p->lifetimeWinsWith, p->lifetimeLossesWith);
                    }
                    if (!row.first_encounter && againstGames) {
                        row.against_record = "vs " + FormatRecord(p->lifetimeWinsAgainst, p->lifetimeLossesAgainst);
                        row.against_tip = "As opponents: " + EncounterDetail(p->lifetimeWinsAgainst, p->lifetimeLossesAgainst);
                    }
                }
            }
        }
    }
    return view;
}

RmlLiveModel::RankProgressViewModel RmlLiveModel::BuildRankProgress(const RmlRenderSnapshot& snap, const ConfigData& config,
                                                                    MmrCategory selectedCategory) {
    // Keep the last local profile while a new match rebuilds its roster.
    if (const auto it = snap.live->roster.find(snap.myPrimaryId); it != snap.live->roster.end() && !snap.myPrimaryId.empty()) {
        const auto& player = it->second;
        if (player.fetched || player.fetchFailed || player.mmr > 0 || !player.playlists.empty())
            m_rankProfile = std::shared_ptr<const PlayerData>(snap.live, &player);
    }
    const auto* self = m_rankProfile.get();
    std::string playlist = MmrCategoryToString(selectedCategory);
    int mmr = 0;
    if (self && playlist == "best") {
        auto best = FindBestRank(*self, config.show_extra_playlists);
        mmr = best.mmr;
        playlist = std::move(best.playlist);
    } else if (self) {
        if (auto rating = self->playlists.find(playlist); rating != self->playlists.end()) mmr = rating->second;
    }

    RankProgressViewModel view;
    const auto progress = RankProgressFor(self, playlist, mmr);
    using RankProgress::Status;
    if (progress.status == Status::Unavailable) {
        view.empty_text = "No rank to show for " + MmrLabel(StringToMmrCategory(playlist)) + ".";
        return view;
    }
    view.available = true;
    const auto rankName = [&](const std::string& label) { return Format::RankTier(label, config.use_roman_numerals); };
    view.rank = rankName(progress.rank);
    view.rank_color = CssColor(Format::RankColor(progress.rank));
    if (progress.status == Status::Placement) {
        view.placement = true;
        view.note = "Division progress appears once Rocket League assigns a rank.";
        return view;
    }
    if (progress.next) {
        view.next_rank = rankName(progress.next->label);
        view.next_color = CssColor(Format::RankColor(progress.next->label));
    }
    constexpr auto loss = "rank-progress-delta mono tooltip-host loss";
    constexpr auto neutral = "rank-progress-delta mono tooltip-host neutral";
    constexpr auto win = "rank-progress-delta mono tooltip-host win";
    if (progress.floor && progress.previous) {
        const auto floorName = rankName(progress.floor->label);
        const std::string floorText = floorName + " (starts at " + std::to_string(progress.floor->mmr) + " MMR)";
        if (progress.aboveFloor > 0) {
            const auto amount = std::to_string(progress.aboveFloor);
            view.lower = {"-" + amount, "Lose " + amount + " MMR to reach lower boundary of " + floorText + ". Rocket League's demotion buffer can delay the drop to " + rankName(progress.previous->label) + ".", loss};
        } else if (progress.aboveFloor == 0) {
            view.lower = {"0", "At lower boundary of " + floorText + ". Rocket League's demotion buffer can delay the drop to " + rankName(progress.previous->label) + ".", loss};
        } else {
            view.lower = {"Protected", "Rocket League gives you a grace period before demoting you, so falling below the MMR threshold does not immediately remove your rank.", neutral};
            view.note = std::to_string(-progress.aboveFloor) + " MMR below " + floorName;
        }
    }
    if (progress.floor) {
        view.floor = progress.floor->mmr;
        view.key = playlist + '|' + snap.myPrimaryId;
        view.tier = progress.rank.substr(0, progress.rank.find(" Div"));
        view.top = !progress.next;
    }
    if (progress.floor && progress.next) {
        const float span = static_cast<float>(progress.next->mmr - progress.floor->mmr);
        view.percent = span > 0.0f ? std::clamp(static_cast<float>(progress.mmr - progress.floor->mmr) / span, 0.0f, 1.0f) * 100.0f : 0.0f;
        view.position = RankPosition(view.percent);
        auto tint = Format::RankColor(progress.rank);
        tint.a = 0.18f;
        view.track_color = CssColor(tint);
    }
    if (progress.next) {
        if (progress.toNext <= 0) {
            view.upper = {"Threshold met", "Your rating reached " + std::to_string(progress.next->mmr) + " MMR. The rank source still reports " + view.rank + ".", neutral};
            view.note = "Reported: " + view.rank + " · " + std::to_string(progress.mmr) + " MMR";
        } else {
            const auto amount = std::to_string(progress.toNext);
            view.upper = {"+" + amount, "Gain " + amount + " MMR to reach " + view.next_rank + " (starts at " + std::to_string(progress.next->mmr) + " MMR).", win};
        }
    }
    return view;
}
