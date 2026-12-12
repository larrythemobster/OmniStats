#include <gtest/gtest.h>

#include "core/pro/EntitlementService.hpp"
#include "network/omninet/OmniNet.hpp"

#include <nlohmann/json.hpp>

namespace {
    using State = EntitlementSnapshot::State;
    using Json = nlohmann::json;

    Json Body() {
        return Json::parse(R"({"pro":{"active":true,"status":"active","source":"stripe","plan":"monthly",
            "expires_at":"2027-01-09T00:00:00Z","cancel_at_period_end":true},
            "offer_enabled":true,"checked_at":"2026-12-09T18:00:00.987654321Z"})");
    }

    EntitlementSnapshot Parse(const Json& json) {
        return ParseEntitlementResponse({.status = 200, .body = json.dump()});
    }

    TEST(EntitlementTest, OnlyActiveUnlocks) {
        for (auto state : {State::Unknown, State::SignedOut, State::Inactive, State::Active, State::Error}) {
            EXPECT_EQ(EntitlementSnapshot{.state = state}.IsPro(), state == State::Active);
        }
        auto body = Body();
        const auto value = Parse(body);
        EXPECT_TRUE(value.IsPro());
        EXPECT_TRUE(value.offerEnabled);
        EXPECT_TRUE(value.cancelAtPeriodEnd);
        EXPECT_EQ(value.checkedAtUnix, 1796839200);
        EXPECT_EQ(value.expiresAtUnix, 1799452800);
        for (const auto* status : {"none", "active", "trialing", "past_due", "canceled", "expired", "refunded", "disputed", "revoked"}) {
            body["pro"]["status"] = status;
            body["pro"]["active"] = false;
            const auto parsed = Parse(body);
            EXPECT_EQ(parsed.status, status);
            EXPECT_EQ(parsed.state, State::Inactive);
        }
        body["pro"]["status"] = "trialing";
        body["pro"]["active"] = true;
        EXPECT_TRUE(Parse(body).IsPro());
    }

    TEST(EntitlementTest, SourcesPlansAndNulls) {
        auto body = Body();
        auto& pro = body["pro"];
        pro["expires_at"] = nullptr;
        for (const auto* source : {"stripe", "founder", "gift", "referral", "kofi", "admin", "beta"}) {
            pro["source"] = source;
            EXPECT_EQ(Parse(body).source, source);
        }
        for (const auto* plan : {"monthly", "yearly", "lifetime", "gift", "referral", "beta", "admin"}) {
            pro["plan"] = plan;
            EXPECT_EQ(Parse(body).plan, plan);
        }
        pro["plan"] = nullptr;
        EXPECT_TRUE(Parse(body).IsPro());
        pro["source"] = nullptr;
        pro["active"] = false;
        pro["status"] = "none";
        const auto none = Parse(body);
        EXPECT_EQ(none.state, State::Inactive);
        EXPECT_TRUE(none.source.empty());
        EXPECT_TRUE(none.plan.empty());
        EXPECT_FALSE(none.expiresAtUnix);
    }

    TEST(EntitlementTest, RejectsMalformedAndIncompleteResponses) {
        for (const auto* key : {"active", "source", "status", "plan", "expires_at", "cancel_at_period_end"}) {
            auto body = Body();
            body["pro"].erase(key);
            EXPECT_EQ(Parse(body).state, State::Error) << key;
            body["pro"][key] = "unsupported";
            EXPECT_EQ(Parse(body).state, State::Error) << key;
        }
        for (const auto* key : {"pro", "checked_at", "offer_enabled"}) {
            auto body = Body();
            body.erase(key);
            EXPECT_EQ(Parse(body).state, State::Error);
            body[key] = 1;
            EXPECT_EQ(Parse(body).state, State::Error);
        }
        auto body = Body();
        body["checked_at"] = "2026-02-29T00:00:00Z";
        EXPECT_EQ(Parse(body).state, State::Error);
        EXPECT_EQ(ParseEntitlementResponse({.status = 200, .body = "{"}).state, State::Error);
    }

    TEST(EntitlementTest, NeverUsesBodyWhenRequestFailed) {
        EXPECT_EQ(ParseEntitlementResponse({.status = 401, .body = Body().dump()}).state, State::SignedOut);
        EXPECT_EQ(ParseEntitlementResponse({.status = 503, .body = Body().dump()}).state, State::Error);
        EXPECT_EQ(ParseEntitlementResponse({.transportError = 7, .status = 200, .body = Body().dump()}).state, State::Error);
    }
}
