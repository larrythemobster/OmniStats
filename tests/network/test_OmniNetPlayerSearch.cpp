#include <gtest/gtest.h>

#include "core/config/Config.hpp"
#include "network/api/AccountClient.hpp"
#include "network/mmr/OmniNetPlayerSearch.hpp"
#include "network/omninet/OmniNet.hpp"

#include <nlohmann/json.hpp>

#include <memory>
#include <string>
#include <vector>

namespace {
    using TrackedAccounts::Platform;

    class OmniNetPlayerSearchTest : public testing::Test {
      protected:
        void SetUp() override {
            OmniNet::SetTransportForTesting([this](const OmniNet::Request& request) {
                sent.push_back(request);
                return response;
            });
            Config::Update([](ConfigData& c) {
                c.custom_api_enabled = true;
                c.custom_api_key.clear();
                c.account_refresh_token = "test-refresh";
                c.account_device_public_id = "test-device";
            },
                           false);
            account = std::make_shared<AccountClient>();
            account->SetClockForTests([] { return 1700000000; });
            account->SetCachedAccessTokenForTests("test-access", 1700000900);
        }

        void TearDown() override {
            account.reset();
            OmniNet::SetTransportForTesting({});
            OmniNet::ResetUpdateRequiredForTesting();
            Config::Update([this](ConfigData& c) { c = original; }, false);
        }

        ConfigData original = Config::Read();
        std::shared_ptr<AccountClient> account;
        std::vector<OmniNet::Request> sent;
        OmniNet::Response response{.status = 200, .body = R"({"players":[]})"};
    };

    TEST_F(OmniNetPlayerSearchTest, SendsDeviceCredentialsAndMapsEachPlatformToCanonicalIds) {
        Config::Update([](ConfigData& c) { c.custom_api_enabled = false; }, false);
        OmniNetPlayerSearch search(account);
        const std::string name = "Ren\xc3\xa9 42";
        struct Example {
            Platform platform;
            const char* request;
            const char* response;
            const char* accountId;
            const char* primaryId;
        };
        const Example examples[] = {
            {Platform::Epic, "epic", "Epic", "0123456789ABCDEF0123456789ABCDEF", "Epic|0123456789abcdef0123456789abcdef"},
            {Platform::PlayStation, "psn", "PS4", "12345678901234567890", "PS4|12345678901234567890"},
            {Platform::Xbox, "xbl", "Xbox", "2533274800000000", "XboxOne|2533274800000000"},
        };
        for (const auto& example : examples) {
            SCOPED_TRACE(example.request);
            const nlohmann::json player{{"platform", example.response}, {"account_id", example.accountId}, {"display_name", name}};
            response.body = nlohmann::json{{"players", nlohmann::json::array({player})}}.dump();
            const auto result = search.Search(example.platform, name, [] { return false; });
            ASSERT_TRUE(result.error.empty()) << result.error;
            ASSERT_EQ(result.players.size(), 1u);
            EXPECT_EQ(result.players[0].identity.platform, example.platform);
            EXPECT_EQ(result.players[0].identity.primaryId, example.primaryId);
            EXPECT_EQ(result.players[0].displayName, name);
            ASSERT_EQ(sent.size(), 1u);
            EXPECT_EQ(sent[0].op, OmniNet::Op::PlayerSearch);
            EXPECT_EQ(sent[0].accessToken, "test-access");
            EXPECT_EQ(sent[0].devicePublicId, "test-device");
            EXPECT_TRUE(sent[0].shouldAbort);
            const nlohmann::json expected{{"platform", example.request}, {"name", name}};
            EXPECT_EQ(nlohmann::json::parse(sent[0].payload), expected);
            sent.clear();
        }
    }

    TEST_F(OmniNetPlayerSearchTest, KeepsAllDistinctMatchesAndRejectsWrongPlatformsAndMalformedFields) {
        OmniNetPlayerSearch search(account);
        response.body = R"({"players":[
            null,7,{},
            {"platform":"Xbox","account_id":"101","display_name":"Other console"},
            {"platform":"PS4","account_id":"0","display_name":"Invalid"},
            {"platform":"PS4","account_id":"103|0","display_name":"Not a raw ID"},
            {"platform":"PS4","account_id":104,"display_name":"Not a string"},
            {"platform":"PS4","account_id":"105","display_name":false},
            {"platform":"PS4","account_id":"106","display_name":"  "},
            {"platform":"PS4","account_id":"107","display_name":"  Alex  "},
            {"platform":"PS4","account_id":"107","display_name":"Alias"},
            {"platform":"PS4","account_id":"108","display_name":"Alex_2"}
        ]})";
        const auto result = search.Search(Platform::PlayStation, "Alex", {});
        ASSERT_TRUE(result.error.empty()) << result.error;
        ASSERT_EQ(result.players.size(), 2u);
        EXPECT_EQ(result.players[0].identity.primaryId, "PS4|107");
        EXPECT_EQ(result.players[0].displayName, "Alex");
        EXPECT_EQ(result.players[1].identity.primaryId, "PS4|108");
        EXPECT_EQ(result.players[1].displayName, "Alex_2");
    }

    TEST_F(OmniNetPlayerSearchTest, DistinguishesNoMatchesFromInvalidReplies) {
        OmniNetPlayerSearch search(account);
        const auto empty = search.Search(Platform::Xbox, "Alex", {});
        EXPECT_TRUE(empty.players.empty());
        EXPECT_TRUE(empty.error.empty());
        for (const char* body : {"not JSON", "[]", "{}", R"({"players":{}})",
                                 R"({"players":[{"platform":"PS4","account_id":"123","display_name":"Alex"}]})"}) {
            response.body = body;
            const auto result = search.Search(Platform::Xbox, "Alex", {});
            EXPECT_TRUE(result.players.empty()) << body;
            EXPECT_FALSE(result.error.empty()) << body;
        }
    }

    TEST_F(OmniNetPlayerSearchTest, DoesNotSendInvalidCanceledOrSignedOutSearches) {
        OmniNetPlayerSearch search(account);
        EXPECT_FALSE(search.Search(Platform::Steam, "Alex", {}).error.empty());
        EXPECT_FALSE(search.Search(Platform::Switch, "Alex", {}).error.empty());
        EXPECT_FALSE(search.Search(Platform::Epic, std::string(33, 'a'), {}).error.empty());
        EXPECT_FALSE(search.Search(Platform::Xbox, "bad\xff", {}).error.empty());
        EXPECT_FALSE(search.Search(Platform::Epic, "Alex", [] { return true; }).error.empty());
        Config::Update([](ConfigData& c) { c.account_refresh_token.clear(); }, false);
        EXPECT_NE(search.Search(Platform::Epic, "Alex", {}).error.find("Sign in"), std::string::npos);
        EXPECT_TRUE(sent.empty());
    }

    TEST_F(OmniNetPlayerSearchTest, ReportsServiceFailuresWithoutReturningPlayersOrSigningOut) {
        OmniNetPlayerSearch search(account);
        response.body = R"({"players":[{"platform":"Xbox","account_id":"123","display_name":"Alex"}]})";
        for (const long code : {400L, 403L, 404L, 429L, 503L, 426L}) {
            response.status = code;
            const auto result = search.Search(Platform::Xbox, "Alex", {});
            EXPECT_TRUE(result.players.empty()) << code;
            EXPECT_FALSE(result.error.empty()) << code;
            if (code == 429) {
                EXPECT_NE(result.error.find("Too many"), std::string::npos);
            }
            if (code == 426) {
                EXPECT_NE(result.error.find("Update"), std::string::npos);
            }
        }
        response.status = 200;
        response.transportError = 1;
        const auto failed = search.Search(Platform::Xbox, "Alex", {});
        EXPECT_TRUE(failed.players.empty());
        EXPECT_FALSE(failed.error.empty());
        EXPECT_TRUE(account->IsSignedIn());
    }
}
