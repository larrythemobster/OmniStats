#include "network/mmr/OmniNetRankHistory.hpp"

#include "core/config/Config.hpp"
#include "core/game/PlaylistMetadata.hpp"
#include "core/game/RankTiers.hpp"
#include "network/api/AccountClient.hpp"
#include "network/mmr/MmrServiceDetail.hpp"
#include "network/omninet/OmniNet.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>

using namespace MmrServiceDetail;

namespace {
    int64_t Integer(const nlohmann::json& object, const char* key) {
        const auto it = object.find(key);
        return it != object.end() && it->is_number_integer() ? it->get<int64_t>() : 0;
    }

    std::string Text(const nlohmann::json& object, const char* key) {
        const auto it = object.find(key);
        return it != object.end() && it->is_string() ? it->get<std::string>() : std::string{};
    }

    const nlohmann::json& Array(const nlohmann::json& object, const char* key) {
        static const nlohmann::json empty = nlohmann::json::array();
        if (!object.is_object()) return empty;
        const auto it = object.find(key);
        return it != object.end() && it->is_array() ? *it : empty;
    }
}

OmniNetRankHistory::OmniNetRankHistory(std::shared_ptr<AccountClient> accountClient)
    : m_accountClient(std::move(accountClient)) {}

bool OmniNetRankHistory::Available() const {
    return m_accountClient && OmniNet::Available() && Config::ReadFlag(&ConfigData::custom_api_enabled) &&
           m_accountClient->IsSignedIn();
}

std::optional<IRankHistorySource::Histories> OmniNetRankHistory::Fetch(
    const std::vector<std::string>& primaryIds, const std::function<bool()>& shouldAbort) {
    nlohmann::json players = nlohmann::json::array();
    for (const auto& id : primaryIds) {
        CustomApiPlayerTarget target;
        if (players.size() < kMaxAccounts && TryParseCustomApiTarget(id, target)) {
            players.push_back({{"platform", target.platform}, {"account_id", target.accountId}});
        }
    }
    if (players.empty()) return Histories{};
    OmniNet::Request request;
    request.op = OmniNet::Op::RankHistory;
    request.payload = nlohmann::json{{"players", std::move(players)}}.dump();
    request.shouldAbort = shouldAbort;
    const auto auth = m_accountClient->SendAuthenticated(std::move(request), AccountClient::AuthenticatedRequestPolicy::RankHistory);
    if (auth.missingCredentials || auth.refreshFailed || auth.signedOut || auth.response.updateRequired ||
        auth.response.transportError != 0 || auth.response.status != 200) return std::nullopt;
    return Parse(primaryIds, auth.response.body);
}

std::optional<IRankHistorySource::Histories> OmniNetRankHistory::Parse(
    const std::vector<std::string>& primaryIds, const std::string& body) {
    const auto json = nlohmann::json::parse(body, nullptr, false);
    if (!json.is_object() || !json.contains("players") || !json["players"].is_array()) return std::nullopt;
    Histories out;
    for (const auto& player : json["players"]) {
        if (!player.is_object()) continue;
        const std::string platform = Text(player, "platform");
        const std::string accountId = Text(player, "account_id");
        const auto id = std::find_if(primaryIds.begin(), primaryIds.end(), [&](const std::string& candidate) {
            CustomApiPlayerTarget target;
            return TryParseCustomApiTarget(candidate, target) && target.platform == platform && target.accountId == accountId;
        });
        if (id == primaryIds.end()) continue;
        for (const auto& playlist : Array(player, "playlists")) {
            if (!playlist.is_object()) continue;
            const std::string key = PlaylistMetadata::TrackerKey(static_cast<int>(Integer(playlist, "playlist")));
            if (!TrackedAccounts::IsSupportedPlaylistKey(key)) continue;
            auto& observations = out[*id][key];
            for (const auto& point : Array(playlist, "points")) {
                if (!point.is_object()) continue;
                const int64_t at = Integer(point, "at_ms") / 1000;
                const int64_t mmr = Integer(point, "mmr");
                if (at <= 0 || mmr <= 0 || mmr > 10000) continue;
                TrackedAccounts::RankObservation observation;
                observation.primaryId = *id;
                observation.playlistKey = key;
                observation.mmr = static_cast<int>(mmr);
                // Tournament tiers come from the rating, as they do for live ranks.
                const int64_t tier = Integer(point, "tier");
                observation.rankTier = key == "t" ? RankTiers::GetTournamentTierForMmr(observation.mmr)
                                                  : RankTiers::RankTierName(static_cast<int>(tier), static_cast<int>(Integer(point, "division")));
                observation.source = "OmniStats history";
                observation.observedAtUnix = at;
                observations.push_back(std::move(observation));
            }
        }
    }
    return out;
}
