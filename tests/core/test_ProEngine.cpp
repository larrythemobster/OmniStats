#include <gtest/gtest.h>

#include "pro/ProEngine.hpp"

#include <ctime>

#ifdef OMNISTATS_PRO_STUB
TEST(ProPublicEngine, StubNeverReturnsPrivateData) {
    const EntitlementSnapshot active{.state = EntitlementSnapshot::State::Active, .checkedAtUnix = std::time(nullptr)};
    EXPECT_FALSE(ProEngine::Available());
    const auto coach = ProEngine::BuildCoachReport(active, {});
    EXPECT_TRUE(coach.locked);
    EXPECT_TRUE(coach.findings.empty());
    const auto trends = ProEngine::BuildTrends(active, {});
    EXPECT_TRUE(trends.locked);
    EXPECT_TRUE(trends.playlists.empty());
    const auto duo = ProEngine::BuildDuo(active, {});
    EXPECT_TRUE(duo.locked);
    EXPECT_TRUE(duo.duos.empty());
    EXPECT_TRUE(duo.trios.empty());
    const auto wrapped = ProEngine::BuildWrappedFull(active, {});
    EXPECT_TRUE(wrapped.locked);
    EXPECT_FALSE(wrapped.summary.hasMatches);
}
#else
TEST(ProPublicEngine, PrivateModuleGatesLocalReports) {
    EXPECT_TRUE(ProEngine::Available());
    EXPECT_TRUE(ProEngine::BuildCoachReport({}, {}).locked);
    const EntitlementSnapshot active{.state = EntitlementSnapshot::State::Active, .checkedAtUnix = std::time(nullptr)};
    EXPECT_FALSE(ProEngine::BuildCoachReport(active, {}).locked);
}
#endif
