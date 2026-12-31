#include "network/mmr/MmrServiceDetail.hpp"
#include "core/game/PlaylistMetadata.hpp"
#include "core/game/RankTiers.hpp"
#include "network/mmr/MmrTypes.hpp"
#include <nlohmann/json.hpp>
#include <string>
#include <string_view>
#include <vector>

#include <algorithm>
#include <cctype>
#include <climits>
#include <cmath>
namespace MmrServiceDetail {
    bool CaseInsensitiveEquals(std::string_view a, std::string_view b) {
        if (a.size() != b.size()) return false;
        for (size_t i = 0; i < a.size(); ++i) {
            if (std::tolower(static_cast<unsigned char>(a[i])) !=
                std::tolower(static_cast<unsigned char>(b[i]))) {
                return false;
            }
        }
        return true;
    }
    bool TryReadStatValue(const nlohmann::json& stats, std::initializer_list<const char*> keys, int& out) {
        for (const char* key : keys) {
            if (!stats.contains(key) || !stats[key].is_object()) continue;
            const auto& stat = stats[key];
            if (stat.contains("value") && stat["value"].is_number()) {
                out = stat["value"].get<int>();
                return true;
            }
        }
        return false;
    }

    bool ShouldReplacePlaylistBucket(const std::map<std::string, int>& playlistMMRs, const std::string& playlistName, int mmr) {
        auto it = playlistMMRs.find(playlistName);
        return it == playlistMMRs.end() || mmr > it->second;
    }

    std::chrono::milliseconds ForbiddenLockoutForStrike(size_t strike, const MmrTimings& timings) {
        if (strike <= 1) return timings.forbiddenLockoutFirst;
        if (strike == 2) return timings.forbiddenLockoutSecond;
        return timings.forbiddenLockoutMaximum;
    }

    std::vector<int> BuildDirectionalMmrPath(
        int initialMmr,
        int finalMmr,
        const std::vector<bool>& results) {
        if (results.empty() || initialMmr <= 0 || finalMmr <= 0)
            return {};

        const size_t n = results.size();
        size_t wins = 0;
        size_t losses = 0;
        for (bool won : results) {
            if (won)
                ++wins;
            else
                ++losses;
        }
        const int totalDelta = finalMmr - initialMmr;
        if (totalDelta > 0 && wins == 0) return {};
        if (totalDelta < 0 && losses == 0) return {};
        if (totalDelta == 0 && (wins == 0 || losses == 0) && (wins > 0 || losses > 0)) return {};

        double winStep = 9.0;
        double lossStep = 9.0;

        if (totalDelta > 0) {
            lossStep = 9.0;
            winStep = (totalDelta + lossStep * losses) / static_cast<double>(wins);
        } else if (totalDelta < 0) {
            winStep = 9.0;
            lossStep = (winStep * wins - totalDelta) / static_cast<double>(losses);
        } else if (wins > 0 && losses > 0) {
            winStep = 9.0;
            lossStep = (winStep * wins) / static_cast<double>(losses);
        }

        std::vector<int> path;
        path.reserve(n);
        double currentMmr = static_cast<double>(initialMmr);

        for (size_t i = 0; i < n; ++i) {
            if (results[i]) {
                currentMmr += winStep;
            } else {
                currentMmr -= lossStep;
            }
            if (currentMmr <= 0)
                return {};
            if (i == n - 1) {
                path.push_back(finalMmr);
            } else {
                path.push_back(static_cast<int>(std::round(currentMmr)));
            }
        }

        return MmrPathPreservesResults(initialMmr, path, results)
                   ? path
                   : std::vector<int>{};
    }

    bool MmrPathPreservesResults(
        int initialMmr,
        const std::vector<int>& path,
        const std::vector<bool>& results) {
        if (initialMmr <= 0 || path.size() != results.size())
            return false;

        int previousMmr = initialMmr;
        for (size_t i = 0; i < path.size(); ++i) {
            const int currentMmr = path[i];
            if (currentMmr <= 0)
                return false;
            if (results[i] ? currentMmr <= previousMmr
                           : currentMmr >= previousMmr) {
                return false;
            }
            previousMmr = currentMmr;
        }
        return true;
    }

    std::vector<int> ReconcileEstimatedPath(
        int initialMmr,
        int finalMmr,
        const std::vector<int>& estimatedPath,
        const std::vector<bool>& results) {
        if (estimatedPath.empty() ||
            estimatedPath.size() != results.size() ||
            initialMmr <= 0 ||
            finalMmr <= 0) {
            return {};
        }

        std::vector<int> path = estimatedPath;
        path.back() = finalMmr;
        if (MmrPathPreservesResults(initialMmr, path, results))
            return path;

        const int estimatedFinal = estimatedPath.back();
        const int error = finalMmr - estimatedFinal;
        const int pathLength = static_cast<int>(path.size());

        for (int i = 0; i < pathLength; ++i) {
            const int correction =
                static_cast<int>(std::round(
                    static_cast<double>(error) * (i + 1) /
                    pathLength));
            path[i] = estimatedPath[i] + correction;
        }
        path.back() = finalMmr;

        if (MmrPathPreservesResults(initialMmr, path, results))
            return path;

        return BuildDirectionalMmrPath(
            initialMmr, finalMmr, results);
    }
    bool TryParseCustomApiTarget(const std::string& primaryId, CustomApiPlayerTarget& outTarget) {
        const size_t delim = primaryId.find('|');
        if (delim == std::string::npos) return false;

        std::string rawPlat = primaryId.substr(0, delim);
        rawPlat.erase(0, rawPlat.find_first_not_of(" \t\r\n"));
        rawPlat.erase(rawPlat.find_last_not_of(" \t\r\n") + 1);
        std::string platLower = rawPlat;
        std::transform(platLower.begin(), platLower.end(), platLower.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });

        std::string platform;
        if (platLower == "epic" || platLower == "epicgames")
            platform = "Epic";
        else if (platLower == "steam")
            platform = "Steam";
        else if (platLower == "ps4" || platLower == "ps5" || platLower == "psn" || platLower == "playstation")
            platform = "PS4";
        else if (platLower == "xbox" || platLower == "xboxone" || platLower == "xbl")
            platform = "Xbox";
        else if (platLower == "switch" || platLower == "nintendo")
            platform = "Switch";
        else
            return false;

        std::string accountId = primaryId.substr(delim + 1);
        const size_t secondDelim = accountId.find('|');
        if (secondDelim != std::string::npos) {
            accountId = accountId.substr(0, secondDelim);
        }
        accountId.erase(0, accountId.find_first_not_of(" \t\r\n"));
        accountId.erase(accountId.find_last_not_of(" \t\r\n") + 1);
        if (accountId.empty()) return false;

        outTarget.platform = std::move(platform);
        outTarget.accountId = std::move(accountId);
        return true;
    }

    AssembledBatch AssembleCustomApiBatch(
        const std::vector<MMRRequest>& candidates,
        std::chrono::steady_clock::time_point now,
        size_t maxBatchSize) {
        AssembledBatch batch;
        if (candidates.empty() || maxBatchSize == 0) return batch;

        MMRRequestReason targetReason = MMRRequestReason::Roster;
        const bool rosterReady = std::any_of(candidates.begin(), candidates.end(), [&](const MMRRequest& req) {
            return req.reason == MMRRequestReason::Roster && req.notBefore <= now;
        });
        if (!rosterReady) targetReason = MMRRequestReason::TrackedAccount;

        std::string targetPlaylist;
        bool foundFirst = false;

        for (const auto& req : candidates) {
            if (req.reason != targetReason) continue;
            if (req.notBefore > now) continue;

            if (!foundFirst) {
                targetPlaylist = req.playlist;
                batch.playlist = targetPlaylist;
                batch.playlistId = PlaylistMetadata::ApiPlaylistId(targetPlaylist);
                foundFirst = true;
            }

            if (req.playlist == targetPlaylist) {
                batch.requests.push_back(req);
                if (batch.requests.size() >= maxBatchSize) {
                    break;
                }
            }
        }
        return batch;
    }

    nlohmann::json BuildCustomApiBatchJson(const AssembledBatch& batch) {
        nlohmann::json playersArray = nlohmann::json::array();
        for (const auto& req : batch.requests) {
            CustomApiPlayerTarget target;
            if (!TryParseCustomApiTarget(req.primaryId, target)) continue;
            // Splitscreen guests share the host's account ID, and the rank API rejects repeated players.
            const bool repeated = std::any_of(playersArray.begin(), playersArray.end(), [&](const nlohmann::json& sent) {
                return sent["platform"].get_ref<const std::string&>() == target.platform &&
                       CaseInsensitiveEquals(sent["account_id"].get_ref<const std::string&>(), target.accountId);
            });
            if (repeated) continue;
            playersArray.push_back({{"platform", std::move(target.platform)},
                                    {"account_id", std::move(target.accountId)}});
        }
        nlohmann::json reqBody = {{"players", std::move(playersArray)}};
        if (!batch.requests.empty() &&
            std::all_of(batch.requests.begin(), batch.requests.end(), [](const MMRRequest& req) {
                return req.reason == MMRRequestReason::TrackedAccount;
            })) {
            reqBody["include_rewards"] = true;
        }
        if (batch.playlistId > 0) {
            reqBody["playlist"] = batch.playlistId;
        }
        return reqBody;
    }

    static int ReadWinStreak(const nlohmann::json& skill) {
        const auto streak = skill.find("win_streak");
        if (streak == skill.end() || !streak->is_number_integer()) return 0;
        if (streak->is_number_unsigned() && streak->get<uint64_t>() > INT_MAX) return 0;
        const auto value = streak->get<int64_t>();
        return value >= -INT_MAX && value <= INT_MAX ? static_cast<int>(value) : 0;
    }

    bool TryParseCustomApiPlayerProfile(
        const nlohmann::json& playerJson,
        NormalizedProfileResult& outProfile) {
        if (!playerJson.is_object()) return false;
        if (playerJson.contains("error") && !playerJson["error"].is_null()) {
            return false;
        }
        if (!playerJson.contains("skills") || !playerJson["skills"].is_array()) return false;
        std::optional<SeasonRewards> seasonRewards;
        if (const auto rewards = playerJson.find("season_rewards");
            rewards != playerJson.end() && rewards->is_object()) {
            const auto level = rewards->find("level");
            const auto wins = rewards->find("wins");
            if (level != rewards->end() && wins != rewards->end() &&
                level->is_number_integer() && wins->is_number_integer()) {
                const auto levelValue = level->get<int64_t>();
                const auto winsValue = wins->get<int64_t>();
                if (levelValue >= 0 && levelValue <= 8 && winsValue >= 0 && winsValue <= 10)
                    seasonRewards = SeasonRewards{static_cast<int>(levelValue), static_cast<int>(winsValue)};
            }
        }

        int bestMmr = 0;
        std::string bestTier = "Unranked";
        std::string bestPlaylistName = "best";
        std::map<std::string, int> playlistMMRs;
        std::map<std::string, std::string> playlistTiers;
        std::map<std::string, int> playlistMatches;
        std::map<std::string, int> playlistStreaks;
        std::map<std::string, int> counterBuckets;

        for (const auto& skill : playerJson["skills"]) {
            if (!skill.is_object()) continue;
            if (!skill.contains("playlist") || !skill["playlist"].is_number_integer()) {
                continue;
            }
            int pid = skill["playlist"].get<int>();
            std::string plName = PlaylistMetadata::TrackerKey(pid);
            if (plName.empty()) {
                continue;
            }
            const auto [bucket, inserted] = counterBuckets.try_emplace(plName, pid);
            if (!inserted) bucket->second = -1;
            const int matches = skill.value("matches_played", -1);
            if (matches >= 0) playlistMatches[plName] += matches;

            if (!skill.contains("mmr") || !skill["mmr"].is_number()) {
                continue;
            }
            double mmrDouble = skill["mmr"].get<double>();
            int mmrInt = static_cast<int>(std::lround(mmrDouble));
            if (mmrInt <= 0) {
                continue;
            }

            int tier = skill.value("tier", 0);
            int div = skill.value("division", 0);

            std::string tierName = (plName == "t")
                                       ? RankTiers::GetTournamentTierForMmr(mmrInt)
                                       : RankTiers::RankTierName(tier, div);

            if (ShouldReplacePlaylistBucket(playlistMMRs, plName, mmrInt)) {
                playlistMMRs[plName] = mmrInt;
                playlistTiers[plName] = tierName;
                // Shared keys use the streak of the displayed rank, never a sum across skills.
                if (const int streak = ReadWinStreak(skill))
                    playlistStreaks[plName] = streak;
                else if (!inserted)
                    playlistStreaks.erase(plName);
            }

            if (plName != "casual" && plName != "t" && mmrInt > bestMmr) {
                bestMmr = mmrInt;
                bestTier = tierName;
                bestPlaylistName = plName;
            }
        }

        if (playlistMMRs.empty() && !seasonRewards) {
            return false;
        }

        playlistMMRs["best"] = bestMmr;
        playlistTiers["best"] = bestTier;
        if (playlistMatches.count(bestPlaylistName)) {
            playlistMatches["best"] = playlistMatches[bestPlaylistName];
        }

        outProfile.bestMmr = bestMmr;
        outProfile.bestTier = std::move(bestTier);
        outProfile.bestPlaylistName = std::move(bestPlaylistName);
        outProfile.playlistMMRs = std::move(playlistMMRs);
        outProfile.playlistTiers = std::move(playlistTiers);
        outProfile.playlistMatches = std::move(playlistMatches);
        outProfile.playlistStreaks = std::move(playlistStreaks);
        outProfile.counterBuckets = std::move(counterBuckets);
        int totalWins = -1;
        if (playerJson.contains("wins") && playerJson["wins"].is_number_integer()) {
            totalWins = playerJson["wins"].get<int>();
        } else if (playerJson.contains("total_wins") && playerJson["total_wins"].is_number_integer()) {
            totalWins = playerJson["total_wins"].get<int>();
        }
        outProfile.totalWins = totalWins;
        outProfile.seasonRewards = seasonRewards;
        outProfile.rankVerificationSource = "ServerA";
        outProfile.observedAtUnixMs = 0;
        if (const auto observed = playerJson.find("observed_at_unix_ms"); observed != playerJson.end()) {
            const auto ms = observed->is_number_integer() ? observed->get<int64_t>() : 0;
            outProfile.observedAtUnixMs = ms > 0 ? ms : -1;
        }
        return true;
    }

    std::vector<BatchPlayerResult> ParseCustomApiBatchResponse(
        const std::vector<MMRRequest>& batchRequests,
        const nlohmann::json& jsonResp) {
        std::vector<BatchPlayerResult> results;
        results.reserve(batchRequests.size());

        if (jsonResp.is_object() && jsonResp.contains("error") && jsonResp["error"].is_object()) {
            std::string code = jsonResp["error"].value("code", "unknown");
            std::string msg = jsonResp["error"].value("message", "");
            for (const auto& req : batchRequests) {
                BatchPlayerResult res;
                res.request = req;
                res.status = (code == "not_found") ? BatchPlayerStatus::NotFound : BatchPlayerStatus::Error;
                res.errorCode = code;
                res.errorMessage = msg;
                results.push_back(std::move(res));
            }
            return results;
        }

        const bool hasPlayersArray = jsonResp.is_object() &&
                                     jsonResp.contains("players") &&
                                     jsonResp["players"].is_array();

        for (const auto& req : batchRequests) {
            BatchPlayerResult res;
            res.request = req;

            CustomApiPlayerTarget target;
            if (!TryParseCustomApiTarget(req.primaryId, target)) {
                res.status = BatchPlayerStatus::UnusableData;
                res.errorCode = "invalid_primary_id";
                res.errorMessage = "Invalid primaryId format or unsupported platform";
                results.push_back(std::move(res));
                continue;
            }

            if (!hasPlayersArray) {
                res.status = BatchPlayerStatus::UnusableData;
                res.errorCode = "missing_players";
                res.errorMessage = "Response does not contain players array";
                results.push_back(std::move(res));
                continue;
            }

            const auto responsePlatform = [](const nlohmann::json& player) -> std::optional<std::string> {
                if (!player.contains("platform") || !player["platform"].is_string()) return std::nullopt;
                CustomApiPlayerTarget parsed;
                if (!TryParseCustomApiTarget(player["platform"].get<std::string>() + "|id", parsed)) return std::string();
                return parsed.platform;
            };
            const bool accountIdShared = std::any_of(batchRequests.begin(), batchRequests.end(), [&](const MMRRequest& other) {
                CustomApiPlayerTarget otherTarget;
                return TryParseCustomApiTarget(other.primaryId, otherTarget) &&
                       otherTarget.platform != target.platform &&
                       CaseInsensitiveEquals(otherTarget.accountId, target.accountId);
            });

            const nlohmann::json* matched = nullptr;
            for (const auto& p : jsonResp["players"]) {
                if (!p.is_object()) continue;
                if (!p.contains("account_id") || !p["account_id"].is_string()) continue;
                if (!CaseInsensitiveEquals(p["account_id"].get<std::string>(), target.accountId)) continue;
                const auto platform = responsePlatform(p);
                if (platform ? *platform != target.platform : accountIdShared) continue;
                matched = &p;
                break;
            }

            if (!matched && batchRequests.size() == 1 && jsonResp["players"].size() == 1) {
                const auto& firstP = jsonResp["players"][0];
                const auto firstPlatform = firstP.is_object() ? responsePlatform(firstP) : std::nullopt;
                if (firstP.is_object() && (!firstPlatform || *firstPlatform == target.platform)) {
                    if (!firstP.contains("account_id") || !firstP["account_id"].is_string() ||
                        firstP["account_id"].get<std::string>().empty() ||
                        CaseInsensitiveEquals(firstP["account_id"].get<std::string>(), target.accountId)) {
                        matched = &firstP;
                    }
                }
            }

            if (!matched) {
                res.status = BatchPlayerStatus::NotFound;
                res.errorCode = "not_found";
                res.errorMessage = "Player missing from response";
                results.push_back(std::move(res));
                continue;
            }

            if (matched->contains("error") && !(*matched)["error"].is_null()) {
                std::string errCode = "player_error";
                std::string errMsg;
                if ((*matched)["error"].is_object()) {
                    errCode = (*matched)["error"].value("code", "player_error");
                    errMsg = (*matched)["error"].value("message", "");
                } else if ((*matched)["error"].is_string()) {
                    errMsg = (*matched)["error"].get<std::string>();
                }
                res.status = (errCode == "not_found") ? BatchPlayerStatus::NotFound : BatchPlayerStatus::Error;
                res.errorCode = std::move(errCode);
                res.errorMessage = std::move(errMsg);
                results.push_back(std::move(res));
                continue;
            }

            if (matched->contains("skills") && (*matched)["skills"].is_array() && (*matched)["skills"].empty() &&
                !matched->contains("season_rewards")) {
                res.status = BatchPlayerStatus::UnusableData;
                res.errorCode = "no_ranked_skills";
                res.errorMessage = "The rank source has no ranked playlists for this account.";
                results.push_back(std::move(res));
                continue;
            }

            NormalizedProfileResult profile;
            if (TryParseCustomApiPlayerProfile(*matched, profile)) {
                res.status = BatchPlayerStatus::Success;
                res.profile = std::move(profile);
            } else {
                res.status = BatchPlayerStatus::UnusableData;
                res.errorCode = "unusable_skills";
                res.errorMessage = "Player skills missing or invalid";
            }
            results.push_back(std::move(res));
        }

        return results;
    }
}
