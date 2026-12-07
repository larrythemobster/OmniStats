#include "ScriptedRanks.hpp"
#include "../ui/RmlUiControllerStateFixture.hpp"

#include <algorithm>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace {
    constexpr auto kLocal = "Steam|1001";
    constexpr auto kOther = "Epic|2002";
    constexpr auto kPlaylist = "2v2";

    struct RawPoint {
        std::string guid;
        int mmr;
        size_t slot;
        bool covered;
        bool estimated;
        bool outcomePending;
        std::optional<std::string> segment;
        std::optional<int64_t> ordinal;

        bool operator==(const RawPoint&) const = default;
    };

    struct RawGraph {
        std::vector<float> samples;
        std::vector<RawPoint> matches;
        std::optional<int> opening;
    };

    RawGraph ReadRawGraph(const SessionState& state, const std::string& account = {}) {
        const auto graph = state.liveMatch->GetSnapshot()->sessionGraph;
        const auto* owner = account.empty() ? graph->Owner() : graph->FindAccount(account);
        const auto* playlist = owner ? owner->FindPlaylist(kPlaylist) : nullptr;
        if (!playlist) return {};

        RawGraph raw{.opening = playlist->opening ? std::optional{playlist->opening->mmr} : std::nullopt};
        for (size_t i = 0; i < playlist->raw.size(); ++i) {
            const auto& point = playlist->raw[i];
            raw.samples.push_back(static_cast<float>(point.mmr));
            if (point.matchGuid.empty()) continue;
            raw.matches.push_back({point.matchGuid, point.mmr, i, point.trackerCovered,
                                   point.valueEstimated, point.outcomePending, point.segment, point.ordinal});
        }
        return raw;
    }

    class SessionGraphCharacterization : public RmlUiControllerStateTest {
      protected:
        void SetUp() override {
            RmlUiControllerStateTest::SetUp();
            Select(kLocal);
        }

        void Select(const std::string& account) {
            core.Process({SelectIdentity{account}, SessionTimestamp::Now()});
        }

        void Profile(int mmr, int count, const std::string& account = kLocal) {
            MMRRequest req{.primaryId = account, .reason = MMRRequestReason::Roster, .sessionGeneration = state->liveMatch->GetSnapshot()->sessionGeneration};
            NormalizedProfileResult profile;
            profile.playlistMMRs[kPlaylist] = mmr;
            profile.playlistMatches[kPlaylist] = count;
            profile.counterBuckets[kPlaylist] = TrackerScope(kPlaylist).bucket;
            profile.rankVerificationSource = "Tracker";
            profile.bestMmr = mmr;
            core.Process({ProfileResult{std::move(req), std::move(profile)}, SessionTimestamp::Now()});
        }

        void Enqueue(const std::string& guid, bool won, int pre, int count,
                     bool playlistSpecific = true, bool provisional = false) {
            SideEffects effects;
            effects.postMatchMmrRefresh = PostMatchMmrRefresh{kLocal, "Player", guid, kPlaylist, pre,
                                                              count, playlistSpecific, won, provisional};
            SeedTrackerBoundary(*effects.postMatchMmrRefresh);
            ranks.Prepare(std::move(effects));
        }

        void DestroyTiedMatch(const std::string& guid, int pre, int count) {
            SideEffects effects;
            effects.pendingDestroyedMatch = PendingDestroyedMatchMmrRefresh{
                .primaryId = kLocal, .matchGuid = guid, .playlist = kPlaylist, .localTeam = 0, .score = {1, 1}, .previousMmr = pre, .previousMatches = count, .previousMmrIsPlaylistSpecific = true, .validCompetitiveMatch = true};
            SeedTrackerBoundary(*effects.pendingDestroyedMatch);
            ranks.Prepare(std::move(effects));
        }

        std::string DesktopGraph() {
            controller.Update(Config::Read());
            return RenderGraph(controller);
        }

        std::shared_ptr<UiState> state = std::make_shared<UiState>();
        SessionCore core{*state};
        ScriptedRanks ranks{core, *state};
        RmlUiController controller{state, nullptr};
    };
}

TEST_F(SessionGraphCharacterization, PlacementKeepsObservedRatingsOnTheirOwnGuids) {
    Enqueue("g1", false, 400, -1, false);
    ranks.Reply("g1", 400, 1);
    const auto first = ReadRawGraph(*state);
    EXPECT_EQ(first.samples, std::vector<float>{400.0f});
    EXPECT_FALSE(first.opening);
    ASSERT_EQ(first.matches.size(), 1u);
    EXPECT_EQ(first.matches[0], (RawPoint{"g1", 400, 0, false, true, false, {}, {}}));

    Enqueue("g2", true, 440, 1);
    ranks.Reply("g2", 452, 2);
    Enqueue("g3", true, 452, 2);
    ranks.Reply("g3", 514, 3);

    const auto raw = ReadRawGraph(*state);
    EXPECT_EQ(raw.samples, (std::vector<float>{400.0f, 452.0f, 514.0f}));
    EXPECT_FALSE(raw.opening);
    ASSERT_EQ(raw.matches.size(), 3u);
    EXPECT_EQ(raw.matches[0], first.matches[0]);
    EXPECT_EQ(raw.matches[1].guid, "g2");
    EXPECT_EQ(raw.matches[1].mmr, 452);
    EXPECT_EQ(raw.matches[1].slot, 1u);
    EXPECT_TRUE(raw.matches[1].covered);
    EXPECT_FALSE(raw.matches[1].estimated);
    EXPECT_EQ(raw.matches[2].guid, "g3");
    EXPECT_EQ(raw.matches[2].mmr, 514);
    EXPECT_EQ(raw.matches[2].slot, 2u);
    EXPECT_TRUE(raw.matches[2].covered);
    EXPECT_FALSE(raw.matches[2].estimated);

    const auto html = DesktopGraph();
    EXPECT_NE(html.find("Game 1 \xC2\xB7 400 MMR \xC2\xB7 estimated MMR, awaiting confirmation"), std::string::npos);
    EXPECT_NE(html.find("Game 2 \xC2\xB7 452 MMR"), std::string::npos);
    EXPECT_NE(html.find("Game 3 \xC2\xB7 514 MMR"), std::string::npos);
    EXPECT_EQ(html.find("Session start"), std::string::npos);
}

TEST_F(SessionGraphCharacterization, TiedDestroyedMatchPublishes1200BeforeConfirmationButIsHiddenOnDesktop) {
    DestroyTiedMatch("tied", 1200, 50);
    EXPECT_FALSE(ranks.Reply("tied", 1200, 50).saveMatch);

    const auto raw = ReadRawGraph(*state);
    EXPECT_EQ(raw.samples, std::vector<float>{1200.0f});
    EXPECT_EQ(raw.opening, 1200);
    ASSERT_EQ(raw.matches.size(), 1u);
    EXPECT_EQ(raw.matches[0], (RawPoint{"tied", 1200, 0, false, true, true, {}, {}}));
    EXPECT_NE(DesktopGraph().find("No MMR data for 2v2 this session."), std::string::npos);
}

TEST_F(SessionGraphCharacterization, HiddenVoidedPointBreaksOtherwiseContiguousDesktopLine) {
    Enqueue("before", true, 1200, 50);
    ranks.Reply("before", 1210, 51);
    DestroyTiedMatch("hidden", 1210, 51);
    SideEffects terminal;
    terminal.resolvedDestroyedMatch = ResolvedDestroyedMatch{.matchGuid = "hidden", .account = kLocal};
    ranks.Prepare(std::move(terminal));
    Enqueue("after", true, 1210, 51);
    ranks.Reply("after", 1221, 52);

    const auto raw = ReadRawGraph(*state);
    EXPECT_EQ(raw.samples, (std::vector<float>{1210.0f, 1201.0f, 1221.0f}));
    EXPECT_EQ(raw.opening, 1200);
    ASSERT_EQ(raw.matches.size(), 3u);
    const auto& before = raw.matches[0];
    const auto& after = raw.matches[2];
    EXPECT_EQ(before.guid, "before");
    EXPECT_EQ(raw.matches[1], (RawPoint{"hidden", 1201, 1, false, true, true, {}, {}}));
    EXPECT_EQ(after.guid, "after");
    ASSERT_TRUE(before.segment);
    EXPECT_EQ(after.segment, before.segment);
    ASSERT_TRUE(before.ordinal);
    EXPECT_EQ(after.ordinal, *before.ordinal + 1);

    const auto html = DesktopGraph();
    EXPECT_NE(html.find("Session start \xC2\xB7 1200 MMR"), std::string::npos);
    EXPECT_NE(html.find("Game 1 \xC2\xB7 1210 MMR (+10)"), std::string::npos);
    EXPECT_NE(html.find("Game 2 \xC2\xB7 1221 MMR (+11)"), std::string::npos);
    EXPECT_EQ(html.find("\xC2\xB7 1201 MMR"), std::string::npos);
    constexpr std::string_view line = "class='graph-polyline'";
    const auto polyline = html.find(line);
    ASSERT_NE(polyline, std::string::npos);
    EXPECT_EQ(html.find(line, polyline + line.size()), std::string::npos);
    const auto points = html.find("points='", polyline);
    ASSERT_NE(points, std::string::npos);
    const auto end = html.find('\'', points + sizeof("points='") - 1);
    ASSERT_NE(end, std::string::npos);
    const auto coordinates = std::string_view(html).substr(points, end - points);
    EXPECT_EQ(std::ranges::count(coordinates, ';'), 1);
}

TEST_F(SessionGraphCharacterization, ImmediateEstimateStartsFromTheLastVisibleMatch) {
    Enqueue("covered", true, 1200, 50);
    ranks.Reply("covered", 1210, 51);
    DestroyTiedMatch("hidden", 1210, 51);
    Enqueue("next", true, 1210, 51, true, true);

    const auto raw = ReadRawGraph(*state);
    ASSERT_EQ(raw.matches.size(), 3u);
    EXPECT_EQ(raw.matches[1], (RawPoint{"hidden", 1201, 1, false, true, true, {}, {}}));
    EXPECT_EQ(raw.matches[2], (RawPoint{"next", 1219, 2, false, true, false, {}, {}}));
}

TEST_F(SessionGraphCharacterization, ProfileOnlySeedIsOneRawAndDesktopOpening) {
    Profile(1200, 50);
    Profile(1210, 51);

    const auto raw = ReadRawGraph(*state);
    EXPECT_EQ(raw.samples, std::vector<float>{1200.0f});
    EXPECT_EQ(raw.opening, 1200);
    EXPECT_TRUE(raw.matches.empty());

    const auto html = DesktopGraph();
    EXPECT_NE(html.find("Session start \xC2\xB7 1200 MMR"), std::string::npos);
    EXPECT_EQ(html.find("Game 1"), std::string::npos);
}

TEST_F(SessionGraphCharacterization, LatePreviousSessionReplySeedsWithoutCarryingOldGuids) {
    Profile(1200, 50);
    Enqueue("old-covered", true, 1200, 50);
    ranks.Reply("old-covered", 1210, 51);
    Enqueue("old-pending", true, 1210, 51);
    Config::Update([](ConfigData& config) { config.reset_session_on_close = true; }, false);
    core.Process({TelemetryDisconnected{.rlRunning = false}, SessionTimestamp::Now()});

    Profile(1210, 51);
    EXPECT_TRUE(ReadRawGraph(*state).samples.empty());
    ranks.Reply("old-pending", 1220, 52);
    const auto seeded = ReadRawGraph(*state);
    EXPECT_EQ(seeded.samples, std::vector<float>{1220.0f});
    EXPECT_EQ(seeded.opening, 1220);
    EXPECT_TRUE(seeded.matches.empty());
    const auto seededHtml = DesktopGraph();
    EXPECT_NE(seededHtml.find("Session start \xC2\xB7 1220 MMR"), std::string::npos);
    EXPECT_EQ(seededHtml.find("Game 1"), std::string::npos);

    Enqueue("first-new", false, 1220, 52);
    ranks.Reply("first-new", 1211, 53);
    const auto played = ReadRawGraph(*state);
    EXPECT_EQ(played.samples, (std::vector<float>{1220.0f, 1211.0f}));
    ASSERT_EQ(played.matches.size(), 1u);
    EXPECT_EQ(played.matches[0].guid, "first-new");
    EXPECT_EQ(played.matches[0].slot, 1u);
    EXPECT_NE(DesktopGraph().find("Game 1 \xC2\xB7 1211 MMR (-9)"), std::string::npos);
}

TEST_F(SessionGraphCharacterization, CoveredCorrectionReplacesANonTerminalSlot) {
    Enqueue("corrected", true, 1200, 50);
    ranks.Reply("corrected", 1200, 50);
    Enqueue("newer", false, 1218, 51, true, true);
    const auto before = ReadRawGraph(*state);
    EXPECT_EQ(before.samples, (std::vector<float>{1209.0f, 1200.0f}));
    EXPECT_EQ(before.opening, 1200);
    ASSERT_EQ(before.matches.size(), 2u);
    EXPECT_EQ(before.matches[0], (RawPoint{"corrected", 1209, 0, false, true, false, {}, {}}));
    EXPECT_EQ(before.matches[1], (RawPoint{"newer", 1200, 1, false, true, false, {}, {}}));

    ranks.Reply("corrected", 1218, 51);
    const auto after = ReadRawGraph(*state);
    EXPECT_EQ(after.samples, (std::vector<float>{1218.0f, 1200.0f}));
    EXPECT_EQ(after.opening, before.opening);
    ASSERT_EQ(after.matches.size(), 2u);
    EXPECT_EQ(after.matches[0].guid, "corrected");
    EXPECT_EQ(after.matches[0].slot, 0u);
    EXPECT_EQ(after.matches[0].mmr, 1218);
    EXPECT_TRUE(after.matches[0].covered);
    EXPECT_FALSE(after.matches[0].estimated);
    EXPECT_EQ(after.matches[1], before.matches[1]);

    const auto html = DesktopGraph();
    EXPECT_NE(html.find("Session start \xC2\xB7 1200 MMR"), std::string::npos);
    EXPECT_NE(html.find("Game 1 \xC2\xB7 1218 MMR (+18)"), std::string::npos);
    EXPECT_NE(html.find("Game 2 \xC2\xB7 1200 MMR \xC2\xB7 estimated MMR, awaiting confirmation"), std::string::npos);
}

TEST_F(SessionGraphCharacterization, InactiveReplyUpdatesOnlyItsOwnAccountAndSurvivesSwitchBack) {
    Profile(1200, 50);
    Enqueue("local-pending", true, 1200, 50);
    ranks.Reply("local-pending", 1200, 50);
    const auto local = ReadRawGraph(*state);
    EXPECT_EQ(local.samples, (std::vector<float>{1200.0f, 1209.0f}));
    ASSERT_EQ(local.matches.size(), 1u);
    EXPECT_EQ(local.matches[0], (RawPoint{"local-pending", 1209, 1, false, true, false, {}, {}}));

    Select(kOther);
    Profile(1500, 20, kOther);
    EXPECT_EQ(ReadRawGraph(*state).samples, std::vector<float>{1500.0f});
    ranks.Reply("local-pending", 1212, 51);
    const auto active = ReadRawGraph(*state);
    EXPECT_EQ(active.samples, std::vector<float>{1500.0f});
    EXPECT_EQ(active.opening, 1500);
    EXPECT_TRUE(active.matches.empty());
    const auto inactive = ReadRawGraph(*state, kLocal);
    EXPECT_EQ(inactive.samples, (std::vector<float>{1200.0f, 1212.0f}));
    EXPECT_EQ(inactive.opening, 1200);
    ASSERT_EQ(inactive.matches.size(), 1u);
    EXPECT_EQ(inactive.matches[0].guid, "local-pending");
    EXPECT_EQ(inactive.matches[0].slot, 1u);
    EXPECT_EQ(inactive.matches[0].mmr, 1212);
    EXPECT_TRUE(inactive.matches[0].covered);

    const auto otherHtml = DesktopGraph();
    EXPECT_NE(otherHtml.find("Session start \xC2\xB7 1500 MMR"), std::string::npos);
    EXPECT_EQ(otherHtml.find("\xC2\xB7 1212 MMR"), std::string::npos);
    state->ui.graphAccount = kLocal;
    EXPECT_NE(DesktopGraph().find("Game 1 \xC2\xB7 1212 MMR (+12)"), std::string::npos);
    EXPECT_EQ(state->liveMatch->GetSnapshot()->myPrimaryId, kOther);

    state->ui.graphAccount.clear();
    Select(kLocal);
    const auto restored = ReadRawGraph(*state);
    EXPECT_EQ(restored.samples, inactive.samples);
    EXPECT_EQ(restored.opening, inactive.opening);
    EXPECT_EQ(restored.matches, inactive.matches);
    EXPECT_NE(DesktopGraph().find("Game 1 \xC2\xB7 1212 MMR (+12)"), std::string::npos);
}
