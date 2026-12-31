#include "network/mmr/OmniNetPlayerSearch.hpp"

#include "network/api/AccountClient.hpp"
#include "network/omninet/OmniNet.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <string_view>
#include <utility>

namespace {
    using TrackedAccounts::Platform;

    struct WirePlatform {
        const char* request;
        const char* response;
    };

    WirePlatform SearchPlatform(Platform platform) {
        switch (platform) {
        case Platform::Epic:
            return {"epic", "Epic"};
        case Platform::PlayStation:
            return {"psn", "PS4"};
        case Platform::Xbox:
            return {"xbl", "Xbox"};
        default:
            return {};
        }
    }

    std::string_view Text(const nlohmann::json& player, const char* field) {
        const auto it = player.find(field);
        if (it == player.end() || !it->is_string()) return {};
        return it->get_ref<const std::string&>();
    }

    IPlayerSearch::Result ParsePlayers(Platform platform, std::string_view expectedPlatform, const std::string& body) {
        constexpr auto invalid = "OmniStats returned an invalid player search result. Try again later.";
        const auto json = nlohmann::json::parse(body, nullptr, false);
        const auto players = json.find("players");
        if (players == json.end() || !players->is_array()) return {{}, invalid};

        IPlayerSearch::Result result;
        for (const auto& player : *players) {
            if (Text(player, "platform") != expectedPlatform) continue;
            const auto accountId = Text(player, "account_id");
            if (!TrackedAccounts::IsValidAccountId(platform, accountId)) continue;
            auto identity = TrackedAccounts::ParseManualInput(platform, accountId).identity;
            if (!identity || std::ranges::any_of(result.players, [&](const auto& match) {
                    return match.identity == *identity;
                })) continue;
            auto displayName = TrackedAccounts::NormalizeLabel(Text(player, "display_name"), TrackedAccounts::kMaxDisplayNameLength);
            if (displayName.empty()) continue;
            result.players.push_back({std::move(*identity), std::move(displayName)});
        }
        if (!players->empty() && result.players.empty()) result.error = invalid;
        return result;
    }
}

OmniNetPlayerSearch::OmniNetPlayerSearch(std::shared_ptr<AccountClient> accountClient)
    : m_accountClient(std::move(accountClient)) {}

IPlayerSearch::Result OmniNetPlayerSearch::Search(Platform platform, const std::string& name,
                                                  const std::function<bool()>& shouldAbort) {
    constexpr auto signIn = "Sign in to OmniStats in Settings > Accounts to search by name.";
    constexpr auto unavailable = "Player search is unavailable. Try again later or enter an account ID.";
    constexpr auto invalidName = "Enter a player name with 1 to 32 printable characters.";
    const auto wire = SearchPlatform(platform);
    if (!wire.request) return {{}, "Enter an account ID for this platform."};
    if (!TrackedAccounts::IsValidSearchName(name)) return {{}, invalidName};
    if (!m_accountClient || !OmniNet::Available()) return {{}, unavailable};
    if (!m_accountClient->IsSignedIn()) return {{}, signIn};

    OmniNet::Request request;
    request.op = OmniNet::Op::PlayerSearch;
    request.payload = nlohmann::json{{"platform", wire.request}, {"name", name}}.dump();
    request.shouldAbort = shouldAbort;
    const auto auth = m_accountClient->SendAuthenticated(std::move(request), AccountClient::AuthenticatedRequestPolicy::PlayerSearch);
    const auto& response = auth.response;
    if (shouldAbort && shouldAbort()) return {{}, "Player search canceled."};
    if (response.updateRequired) return {{}, "Update OmniStats to search by name."};
    if (auth.signedOut || auth.missingCredentials || auth.refreshFailed)
        return {{}, m_accountClient->IsSignedIn() ? unavailable : signIn};
    if (response.transportError != 0) return {{}, unavailable};
    if (response.status == 401) return {{}, signIn};
    if (response.status == 429) return {{}, "Too many player searches. Wait a moment and try again."};
    if (response.status == 400) return {{}, invalidName};
    if (response.status != 200) return {{}, unavailable};
    return ParsePlayers(platform, wire.response, response.body);
}
