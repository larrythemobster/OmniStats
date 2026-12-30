#include "RmlUiControllerStateFixture.hpp"
#include "../database/TempDirectory.hpp"
#include "core/session/SessionCore.hpp"
#include "core/state/SessionAggregate.hpp"
#include "ui/rml/backend/RecapExport.hpp"
#include <RmlUi/Core/Animation.h>

#include <span>
#include <string_view>

namespace {
    struct Game {
        const char* arena;
        int ours, theirs;
        int goals, assists, saves;
        std::optional<int> after;
    };

    // Ranked doubles crosses the Champion II floor (1195) in game 5.
    constexpr Game latest[] = {
        {"Mannfield", 3, 1, 2, 1, 2, 1182},
        {"Utopia Coliseum", 1, 2, 0, 1, 3, 1173},
        {"Beckwith Park", 4, 2, 1, 2, 1, 1181},
        {"Urban Central", 2, 0, 1, 1, 3, 1190},
        {"Champions Field", 5, 3, 3, 1, 2, 1201},
        {"Neo Tokyo", 2, 4, 1, 0, 4, 1192},
        {"AquaDome", 3, 2, 1, 2, 3, 1202},
        {"Forbidden Temple", 1, 3, 1, 0, 2, 1194},
        {"Deadeye Canyon", 2, 1, 1, 1, 3, 1203},
        {"DFH Stadium", 4, 2, 2, 1, 3, 1212},
    };
    constexpr Game previous[] = {
        {"Farmstead", 1, 3, 1, 0, 2, 1183},
        {"Mannfield", 3, 2, 2, 1, 1, 1192},
        {"Wasteland", 2, 3, 0, 1, 3, 1182},
        {"Salty Shores", 1, 2, 1, 0, 2, 1173},
    };
    constexpr Game unconfirmed[] = {{"Starbase ARC", 3, 1, 2, 1, 1, std::nullopt}};

    database::repository::RatingSide Observed(int mmr, int64_t count, int64_t at) {
        using namespace database::repository;
        return {RatingSideState::Observed, mmr, RatingEvidence{.source = "Tracker", .receivedAtMs = at + 500, .count = count, .scope = "2v2", .effectiveFromMs = at, .effectiveToMs = at + 250}};
    }

    SessionRecap RecordGames(DatabaseManager& db, int generation, int opening, std::span<const Game> games) {
        using namespace database::repository;
        SessionRecap session;
        session.valid = true;
        session.account = session.mmrOwnerPrimaryId = kSelfId;
        session.sessionGeneration = generation;
        session.ratingGeneration = "recap-" + std::to_string(generation);
        session.startedAtUnix = 1'770'000'000 + generation * 86400;
        session.endedAtUnix = session.startedAtUnix;
        auto before = Observed(opening, 60 + generation * 10, session.startedAtUnix * 1000);
        for (const auto& game : games) {
            const int order = session.Games() + 1;
            const bool win = game.ours > game.theirs;
            session.endedAtUnix += 420;
            MatchSaveSnapshot match;
            match.matchGuid = session.ratingGeneration + "-" + std::to_string(order);
            match.arenaName = game.arena;
            match.playlistId = 11;
            match.myPrimaryId = kSelfId;
            match.myTeam = 0;
            match.winnerTeam = win ? 0 : 1;
            match.validResult = true;
            match.score[0] = game.ours;
            match.score[1] = game.theirs;
            match.endedAtUnixMs = session.endedAtUnix * 1000;
            match.durationSeconds = 300;
            const int shots = game.goals + 2;
            match.roster[kSelfId] = PlayerData{.primaryId = kSelfId, .name = "Northstar", .team = 0, .mmr = before.mmr.value(), .goals = game.goals, .saves = game.saves, .shots = shots, .assists = game.assists};
            match.roster["Epic|kestrel"] = PlayerData{.primaryId = "Epic|kestrel", .name = "Kestrel", .team = 0, .goals = game.ours - game.goals};
            match.roster[kRivalId] = PlayerData{.primaryId = kRivalId, .name = "Sable", .team = 1, .goals = game.theirs / 2};
            match.roster["Steam|orbit"] = PlayerData{.primaryId = "Steam|orbit", .name = "Orbit", .team = 1, .goals = game.theirs - game.theirs / 2};
            match.localStats = {.goalsSelf = game.goals, .savesSelf = game.saves, .shotsSelf = shots, .assistsSelf = game.assists};
            match.ratingCapture = MatchRatingCapture{session.ratingGeneration, order};
            match.localRating = MatchRatingAttribution{.ratingKey = "2v2", .segment = session.ratingGeneration + ":1", .ordinal = order, .coverage = game.after ? RatingCoverage::Covered : RatingCoverage::ClosedGap, .pre = before};
            if (game.after) {
                before = Observed(*game.after, before.evidence->count.value() + 1, match.endedAtUnixMs);
                match.localRating->post = before;
            }
            db.SaveMatch(match, std::nullopt);
            session.matchGuids.push_back(match.matchGuid);
            session.ratingMembers.push_back({order, kSelfId, match.matchGuid, "2v2", false, match.localRating});
            OrdinaryMatchInput input{.wins = win, .losses = !win, .goals = game.goals, .saves = game.saves, .shots = shots, .assists = game.assists};
            input.SetParticipation("2v2", game.ours);
            SessionAggregate::Add(input, session.totals, session.ordinaryUnknownFields);
        }
        session.gamemodes["2v2"] = {session.totals.wins, session.totals.losses, session.Games()};
        session.totals.SetRating(SessionRating::Fold(session.ratingMembers, session.account, true));
        return session;
    }

    class RecapInteractionTest : public RmlUiControllerStateTest {
      protected:
        TempDirectory directory;
        WarpDevice warp;
        std::shared_ptr<DatabaseManager> db;
        std::shared_ptr<UiState> state;
        std::unique_ptr<RmlUiController> controller;
        Rml::ElementDocument* doc = nullptr;
        int width = 0, height = 0;

        void Open(int w, int h, float scale, bool live = false) {
            width = w;
            height = h;
            ASSERT_TRUE(warp.Create(w, h));
            db = std::make_shared<DatabaseManager>();
            ASSERT_TRUE(db->Initialize((directory.path / "history.db").string()));
            ASSERT_GT(db->SaveSession(RecordGames(*db, 1, 1185, unconfirmed)), 0);
            ASSERT_GT(db->SaveSession(RecordGames(*db, 2, 1192, previous)), 0);
            const auto games = std::span<const Game>(latest).first(live ? 8 : std::size(latest));
            auto recap = RecordGames(*db, 3, 1173, games);
            if (!live) {
                const auto id = db->SaveSession(recap);
                ASSERT_GT(id, 0);
                recap = db->GetSession(id);
                ASSERT_EQ(recap.NetMmrChange(), 39);
            }
            state = std::make_shared<UiState>();
            LiveMatchStoreTestAccess::Update(*state->liveMatch, [&](MatchState& match) {
                match.myPrimaryId = kSelfId;
                if (live) {
                    match.sessionTotals = recap.totals;
                    match.sessionGamemodes = recap.gamemodes;
                    match.sessionMatchGuids = recap.matchGuids;
                    match.sessionStartedAtUnix = recap.startedAtUnix;
                } else {
                    match.lastSessionRecap = recap;
                }
            });
            controller = std::make_unique<RmlUiController>(state, db);
            ASSERT_TRUE(controller->Initialize(nullptr, warp.device.Get(), warp.context.Get(), w, h, scale));
            controller->Update(Config::Read(), false);
            ShowRecap(*controller);
            doc = InsightsDocument(*controller);
            ASSERT_NE(doc, nullptr);
            ASSERT_TRUE(WaitForTestCondition([&] { return db->InsightsModel().Read().state == database::ReadState::Ready; }));
            ASSERT_TRUE(WaitForGame(static_cast<int>(games.size())));
            auto* plot = doc->GetElementById("recap-plot");
            ASSERT_NE(plot, nullptr);
            EXPECT_TRUE(plot->IsVisible());
            const auto size = plot->GetBox().GetSize(Rml::BoxArea::Border);
            EXPECT_GT(size.x, 0);
            EXPECT_GT(size.y, 0);
        }

        void TearDown() override {
            controller.reset();
            state.reset();
            db.reset();
            RmlUiControllerStateTest::TearDown();
        }

        bool WaitForGame(int number) {
            const auto prefix = "Game " + std::to_string(number);
            return WaitForTestCondition([&] {
                controller->Update(Config::Read(), false);
                controller->Render();
                auto* title = doc->GetElementById("recap-game-title");
                if (!title || !title->IsVisible()) return false;
                const auto text = title->GetInnerRML();
                return text.starts_with(prefix) && text.find_first_of("0123456789", prefix.size()) != prefix.size();
            });
        }

        void MoveTo(const char* selector) {
            auto* element = doc->QuerySelector(selector);
            ASSERT_NE(element, nullptr) << selector;
            const auto center = element->GetAbsoluteOffset(Rml::BoxArea::Border) + element->GetBox().GetSize(Rml::BoxArea::Border) * 0.5f;
            RmlContext(*controller)->ProcessMouseMove(static_cast<int>(center.x), static_cast<int>(center.y), 0);
            controller->Render();
        }

        void Press(const char* selector) {
            ASSERT_NO_FATAL_FAILURE(MoveTo(selector));
            auto* context = RmlContext(*controller);
            context->ProcessMouseButtonDown(0, 0);
            context->ProcessMouseButtonUp(0, 0);
            context->ProcessMouseMove(1, 1, 0);
            controller->Render();
        }

        void Arrow(WPARAM key) {
            controller->ProcessWindowMessage(nullptr, WM_KEYDOWN, key, 0);
            controller->ProcessWindowMessage(nullptr, WM_KEYUP, key, 0);
        }

        void Capture(const char* filename) {
            const char* dir = std::getenv("OMNISTATS_CAPTURE_DIR");
            if (!dir || !*dir) return;
            std::filesystem::create_directories(dir);
            const float clear[4] = {0, 0, 0, 1};
            warp.context->ClearRenderTargetView(warp.target.Get(), clear);
            controller->Render();
            std::string error;
            EXPECT_TRUE(RmlCapture::SaveBoundRenderTargetRegion(warp.context.Get(), 0, 0, width, height, 0.0f,
                                                                (std::filesystem::path(dir) / filename).wstring(), error))
                << error;
        }
    };

    TEST_F(RecapInteractionTest, RapidNavigationKeepsThePinThroughHoverAndSettles) {
        ASSERT_NO_FATAL_FAILURE(Open(1600, 900, 1.0f));
        auto* context = RmlContext(*controller);
        const auto settle = [&] {
            return WaitForTestCondition([&] {
                controller->Render();
                return !controller->ShouldRender();
            });
        };
        for (bool motion : {true, false}) {
            SCOPED_TRACE(motion);
            context->ActivateTheme("motion", motion);
            ASSERT_TRUE(settle());
            ASSERT_NO_FATAL_FAILURE(Press(".view-tabs [data-tab='sessions']"));
            EXPECT_EQ(InsightsModel(*controller).CurrentTab(), InsightsView::Tab::Sessions);
            ASSERT_NO_FATAL_FAILURE(Press(".view-tabs [data-tab='recap']"));
            ASSERT_EQ(InsightsModel(*controller).CurrentTab(), InsightsView::Tab::Recap);
            ASSERT_TRUE(settle());
            auto* ink = doc->QuerySelector(".view-tabs .active .tab-ink");
            ASSERT_NE(ink, nullptr);
            EXPECT_EQ(ink->IsVisible(true), motion);
            if (motion) EXPECT_FLOAT_EQ(ink->GetComputedValues().opacity(), 1.f);

            Arrow(VK_HOME);
            controller->Render();
            Arrow(VK_RIGHT);
            controller->Render();
            ASSERT_NO_FATAL_FAILURE(Press(".recap-point-hit[data-game='4']"));
            auto* pin = doc->QuerySelector(".review-mark.pinned");
            ASSERT_NE(pin, nullptr);
            EXPECT_EQ(pin->QuerySelector(".review-tick")->GetInnerRML(), "5");
            auto* halo = pin->QuerySelector(".review-halo");
            ASSERT_NE(halo, nullptr);
            const auto* animation = halo->GetComputedValues().animation();
            EXPECT_EQ(animation && !animation->empty(), motion);
            ASSERT_NO_FATAL_FAILURE(MoveTo(".recap-point-hit[data-game='6']"));
            EXPECT_EQ(doc->GetElementById("recap-game-title")->GetInnerRML(), "Game 7");
            EXPECT_EQ(doc->QuerySelector(".review-mark.pinned"), pin);
            context->ProcessMouseMove(1, 1, 0);
            ASSERT_TRUE(settle());
            EXPECT_EQ(doc->GetElementById("recap-game-title")->GetInnerRML(), "Game 5");
            EXPECT_FLOAT_EQ(halo->GetComputedValues().opacity(), 0.f);
            if (motion) Capture("recap-pin-settled.png");
            Arrow(VK_RIGHT);
            controller->Render();
            EXPECT_EQ(doc->GetElementById("recap-game-title")->GetInnerRML(), "Game 6");
            if (motion && std::getenv("OMNISTATS_CAPTURE_DIR")) {
                const auto start = std::chrono::steady_clock::now();
                for (int frame = 0; frame < 20; ++frame) {
                    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start);
                    Capture(("recap-pin-frame-" + std::to_string(ms.count()) + ".png").c_str());
                    if (!controller->ShouldRender()) break;
                }
            }
            ASSERT_TRUE(settle());
        }
    }

    TEST_F(RecapInteractionTest, ExportCardOmitsThePlayerUntilNamesAreEnabled) {
        ASSERT_NO_FATAL_FAILURE(Open(1280, 800, 1.0f));
        auto* player = doc->QuerySelector("#recap-card .review-table-head .grow");
        ASSERT_NE(player, nullptr);
        auto* location = doc->QuerySelector("#recap-card .review-location");
        ASSERT_NE(location, nullptr);
        EXPECT_EQ(player->GetInnerRML(), "You");
        EXPECT_EQ(location->GetInnerRML(), "DFH Stadium");
        ASSERT_NO_FATAL_FAILURE(Press("#hide-recap-names"));
        EXPECT_EQ(player->GetInnerRML(), "Northstar");
        EXPECT_NE(location->GetInnerRML().find("Kestrel"), std::string::npos);
        ASSERT_NO_FATAL_FAILURE(Press("#hide-recap-names"));
        EXPECT_EQ(player->GetInnerRML(), "You");
        EXPECT_EQ(location->GetInnerRML(), "DFH Stadium");
    }

    TEST_F(RecapInteractionTest, LiveRecapLoadsUnarchivedMatchesFromDisk) {
        ASSERT_NO_FATAL_FAILURE(Open(1600, 900, 1.0f, true));
        auto* details = doc->QuerySelector(".review-details");
        ASSERT_NE(details, nullptr);
        EXPECT_NE(details->GetInnerRML().find("Forbidden Temple"), std::string::npos);
        EXPECT_NE(details->GetInnerRML().find("1194 MMR"), std::string::npos);
        Capture("recap-live.png");
        Arrow(VK_LEFT);
        ASSERT_TRUE(WaitForGame(7));
        EXPECT_NE(details->GetInnerRML().find("AquaDome"), std::string::npos);
    }
    TEST_F(RecapInteractionTest, ReviewGameOpensTheSelectedResultInsteadOfTheMostRecentMatch) {
        ASSERT_NO_FATAL_FAILURE(Open(1600, 900, 1.0f));
        Arrow(VK_LEFT);
        ASSERT_TRUE(WaitForGame(9));
        ASSERT_NO_FATAL_FAILURE(Press("[data-source='recap']"));
        ASSERT_TRUE(WaitForTestCondition([&] {
            controller->Update(Config::Read(), false);
            return IsHistoryVisible(*controller) && HistoryModel(*controller).Detail();
        }));
        EXPECT_EQ(HistoryModel(*controller).Detail()->matchGuid, "recap-3-9");
        EXPECT_FALSE(doc->IsVisible());
    }

    TEST_F(RecapInteractionTest, ResetSessionButtonArchivesTheLiveSession) {
        ASSERT_NO_FATAL_FAILURE(Open(1600, 900, 1.0f, true));
        const auto version = state->liveMatch->GetSnapshot()->version;
        SessionCoreThread session(state, db, nullptr, nullptr, nullptr);
        session.Start();
        ASSERT_TRUE(WaitForTestCondition([&] { return state->liveMatch->GetSnapshot()->version != version; }));
        // Saving links matches by the generation the session core just assigned.
        std::string generation;
        LiveMatchStoreTestAccess::Update(*state->liveMatch, [&](MatchState& match) { generation = match.RatingGeneration(kSelfId); });
        const auto relink = "UPDATE Matches SET rating_generation = '" + generation + "' WHERE rating_generation = 'recap-3';";
        ASSERT_EQ(sqlite3_exec(db->GetRawDb(), relink.c_str(), nullptr, nullptr, nullptr), SQLITE_OK);
        const auto resetVisible = [&] {
            const auto* button = doc->QuerySelector("[data-action='session-reset']");
            return button && button->IsVisible();
        };
        ASSERT_TRUE(resetVisible());
        ASSERT_NO_FATAL_FAILURE(Press("[data-action='session-reset']"));
        ASSERT_TRUE(WaitForTestCondition([&] {
            controller->Update(Config::Read(), false);
            controller->Render();
            return !resetVisible();
        }));
        EXPECT_EQ(state->liveMatch->GetSnapshot()->sessionTotals.wins, 0);
        ASSERT_TRUE(WaitForGame(8));
        const auto& model = InsightsModel(*controller);
        EXPECT_FALSE(model.DisplayedIsLive());
        EXPECT_EQ(model.DisplayedRecap().Games(), 8);
        EXPECT_EQ(model.SelectedSessionIndex(), 0u);
        Capture("recap-reset.png");
        session.Stop();
        db->StopAndDrain();
        const auto saved = db->ListSessions(kSelfId);
        EXPECT_EQ(std::ranges::count_if(saved, [](const auto& s) { return s.Games() == 8; }), 1);
    }
    TEST_F(RecapInteractionTest, SelectsAndPreviewsGamesAndResetsWhenSteppingSessions) {
        ASSERT_NO_FATAL_FAILURE(Open(1600, 900, 1.0f));
        auto* card = doc->GetElementById("recap-card");
        ASSERT_NE(card, nullptr);
        EXPECT_NE(card->GetInnerRML().find("DFH Stadium"), std::string::npos);
        EXPECT_EQ(card->GetInnerRML().find("Kestrel"), std::string::npos);
        if (std::getenv("OMNISTATS_CAPTURE_DIR")) {
            const auto start = std::chrono::steady_clock::now();
            for (int frame = 0; frame < 20 && controller->ShouldRender(); ++frame) {
                const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start);
                Capture(("recap-enter-" + std::to_string(ms.count()) + ".png").c_str());
            }
            ASSERT_TRUE(WaitForTestCondition([&] {
                controller->Render();
                return !controller->ShouldRender();
            }));
        }
        Capture("recap-wide.png");

        ASSERT_NO_FATAL_FAILURE(Press(".recap-point-hit[data-game='4'][data-action='recap-select-game']"));
        ASSERT_TRUE(WaitForGame(5));
        EXPECT_NE(card->GetInnerRML().find("Champions Field"), std::string::npos);
        Capture("recap-selected.png");
        ASSERT_NO_FATAL_FAILURE(MoveTo(".recap-point-hit[data-game='0']"));
        ASSERT_TRUE(WaitForGame(1));
        RmlContext(*controller)->ProcessMouseMove(1, 1, 0);
        ASSERT_TRUE(WaitForGame(5));

        Arrow(VK_LEFT);
        ASSERT_TRUE(WaitForGame(4));
        Arrow(VK_RIGHT);
        ASSERT_TRUE(WaitForGame(5));
        ASSERT_NO_FATAL_FAILURE(Press("[data-action='recap-game-next']"));
        ASSERT_TRUE(WaitForGame(6));
        ASSERT_NO_FATAL_FAILURE(Press("[data-action='recap-game-prev']"));
        ASSERT_TRUE(WaitForGame(5));

        ASSERT_NO_FATAL_FAILURE(Press("[data-action='recap-compare']"));
        ASSERT_TRUE(WaitForGame(5));
        EXPECT_NE(card->GetInnerRML().find("Compared with"), std::string::npos);
        Capture("recap-compare.png");
        if (const char* dir = std::getenv("OMNISTATS_CAPTURE_DIR"); dir && *dir) {
            std::string error;
            auto* renderer = static_cast<RmlRenderInterfaceD3D11*>(Rml::GetRenderInterface());
            const auto path = std::filesystem::path(dir) / "recap-export.png";
            ASSERT_TRUE(RecapExport::Save(*RmlContext(*controller), *renderer, *doc, warp.context.Get(), path.wstring(), error)) << error;
        }
        ASSERT_NO_FATAL_FAILURE(Press("[data-action='recap-compare']"));
        ASSERT_NO_FATAL_FAILURE(Press("[data-action='recap-next-session']"));
        ASSERT_TRUE(WaitForGame(4));
        EXPECT_NE(card->GetInnerRML().find("Salty Shores"), std::string::npos);
        ASSERT_NO_FATAL_FAILURE(Press("[data-action='recap-next-session']"));
        ASSERT_TRUE(WaitForGame(1));
        EXPECT_NE(card->GetInnerRML().find("Starbase ARC"), std::string::npos);
        Capture("recap-single.png");
        EXPECT_EQ(doc->QuerySelector(".recap-point-hit[data-game='1']"), nullptr);
        Arrow(VK_RIGHT);
        EXPECT_TRUE(WaitForGame(1));
        ASSERT_NO_FATAL_FAILURE(Press("[data-action='recap-prev-session']"));
        ASSERT_TRUE(WaitForGame(4));
        ASSERT_NO_FATAL_FAILURE(Press("[data-action='recap-prev-session']"));
        ASSERT_TRUE(WaitForGame(10));
    }

    TEST_F(RecapInteractionTest, MixedPlaylistsKeepTheirOwnScalesAndMatchNumbers) {
        ASSERT_NO_FATAL_FAILURE(Open(1600, 900, 1.0f));
        auto& model = InsightsModel(*controller);
        SessionRecap session;
        session.valid = true;
        session.account = kSelfId;
        session.id = 80;
        session.totals.wins = 2;
        session.totals.losses = 1;
        session.ordinaryUnknownFields.insert("saves");
        model.SetRecap(session, false);
        auto rows = std::make_shared<RecapReview::Rows>(3);
        auto& first = rows->front();
        first.playlistId = 11;
        first.hasScore = false;
        first.mmrAfter = 1023;
        first.mmrAfterStatus = HistoryRatingStatus::Estimated;
        first.win = true;
        first.mySaves = 0;
        first.arena = "Aquarium";
        auto& middle = (*rows)[1];
        middle.playlistId = 2;
        middle.hasScore = false;
        middle.mmrAfter = 1560;
        middle.mmrAfterStatus = HistoryRatingStatus::Legacy;
        middle.arena = "Arena B";
        auto& last = rows->back();
        last.playlistId = 11;
        last.hasScore = false;
        last.win = true;
        last.arena = "Arena C";
        auto& review = model.Review();
        ASSERT_TRUE(review.Refresh(rows, false, false, true, 700));
        controller->Render();
        const auto detail = [&] { return doc->QuerySelector(".review-details")->GetInnerRML(); };
        EXPECT_NE(detail().find("Arena C"), std::string::npos);
        EXPECT_NE(detail().find("MMR unavailable"), std::string::npos);
        EXPECT_NE(doc->QuerySelector(".recap-point-hit[data-game='0']"), nullptr);
        EXPECT_EQ(doc->QuerySelector(".recap-point-hit[data-game='1']"), nullptr);
        EXPECT_NE(doc->QuerySelector(".recap-point-hit[data-game='2']"), nullptr);
        ASSERT_NO_FATAL_FAILURE(Press("[data-action='recap-playlist'][data-index='1']"));
        EXPECT_NE(detail().find("Casual"), std::string::npos);
        EXPECT_NE(detail().find("1560 MMR"), std::string::npos);
        EXPECT_EQ(doc->QuerySelector(".recap-point-hit[data-game='0']"), nullptr);
        EXPECT_NE(doc->QuerySelector(".recap-point-hit[data-game='1']"), nullptr);
        Arrow(VK_LEFT);
        controller->Render();
        EXPECT_NE(detail().find("~1023 MMR"), std::string::npos);
        EXPECT_NE(detail().find("Aquarium"), std::string::npos);
        EXPECT_EQ(detail().find("Win 0-0"), std::string::npos);
        EXPECT_EQ(doc->GetElementById("recap-game-title")->GetInnerRML(), "Game 1");
        Capture("recap-mixed.png");
        session.id = 81;
        session.gamemodes["casual"] = {0, 1, 1};
        session.totals.wins = 0;
        session.totals.mmrChangeByPlaylist["casual"] = -6;
        model.SetRecap(session, false);
        EXPECT_EQ(model.RecapMmr(), "-6");
        EXPECT_EQ(model.RecapMmrLabel(), "Casual MMR change");
    }
    TEST_F(RecapInteractionTest, CompactRecapOpensOnLatestGame) {
        ASSERT_NO_FATAL_FAILURE(Open(800, 600, 1.0f));
        Capture("recap-compact.png");
    }

    TEST_F(RecapInteractionTest, NarrowRecapStacksTheBreakdownWithoutHorizontalScrolling) {
        ASSERT_NO_FATAL_FAILURE(Open(960, 900, 1.5f));
        auto* graph = doc->QuerySelector(".review-graph");
        auto* details = doc->QuerySelector(".review-details");
        ASSERT_NE(graph, nullptr);
        ASSERT_NE(details, nullptr);
        EXPECT_GE(details->GetAbsoluteOffset(Rml::BoxArea::Border).y, graph->GetAbsoluteOffset(Rml::BoxArea::Border).y + graph->GetBox().GetSize(Rml::BoxArea::Border).y - 1.f);
        EXPECT_LE(details->GetAbsoluteOffset(Rml::BoxArea::Border).x + details->GetBox().GetSize(Rml::BoxArea::Border).x, width);
        Capture("recap-narrow.png");
    }

    TEST_F(RecapInteractionTest, HighDpiPlotUsesPhysicalPointerCoordinates) {
        ASSERT_NO_FATAL_FAILURE(Open(1920, 1080, 1.5f));
        Capture("recap-dpi.png");
        ASSERT_NO_FATAL_FAILURE(Press(".recap-point-hit[data-game='2']"));
        ASSERT_TRUE(WaitForGame(3));
    }
}
