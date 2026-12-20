#include <gtest/gtest.h>
#include "../LiveMatchStoreTestAccess.hpp"
#include "../database/TempDirectory.hpp"
#include "network/api/ReplayUploader.hpp"
#include "ui/UiState.hpp"
#include "core/config/Config.hpp"
#include "core/state/LiveMatchStore.hpp"
#include "database/DatabaseManager.hpp"
#include "network/http/IHttpClient.hpp"
#include "core/game/ReplayBoost.hpp"
#include "core/state/MatchSaveSnapshot.hpp"
#include "utils/Env.hpp"
#include <condition_variable>
#include <fstream>
#include <memory>

namespace {
    struct RestoreConfig {
        ConfigData original = Config::Read();
        ~RestoreConfig() {
            Config::Update([&](ConfigData& conf) { conf = original; }, false);
        }
    };
}

class ReplayUploaderTestAccess {
  public:
    static void SetTasks(ReplayUploader& uploader, std::function<void()> upload,
                         std::function<bool(int, int)> saveKey) {
        uploader.SetTasksForTests(std::move(upload), std::move(saveKey));
    }

    static void ProcessPendingUploads(ReplayUploader& uploader, Http::IHttpClient& client) {
        uploader.ProcessPendingUploadsForTests(client);
    }

    static void AnalyzeSavedReplays(ReplayUploader& uploader) {
        uploader.AnalyzeSavedReplaysForTests();
    }

    static void SetScan(ReplayUploader& uploader, std::function<bool()> gameRunning,
                        std::function<void(bool)> scan, std::chrono::milliseconds interval) {
        uploader.SetScanForTests(std::move(gameRunning), std::move(scan), interval);
    }
};

TEST(ReplayUploaderTest, Lifecycle) {
    auto state = std::make_shared<UiState>();
    ReplayUploader uploader(state->liveMatch, state->status);
    ReplayUploaderTestAccess::SetScan(uploader, [] { return false; }, [](bool) {}, std::chrono::seconds(1));

    EXPECT_NO_THROW(uploader.Start());
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    EXPECT_NO_THROW(uploader.Stop());
    EXPECT_NO_THROW(uploader.Start());
    EXPECT_NO_THROW(uploader.Stop());
}

TEST(ReplayUploaderTest, SaveRequestRunsWhileUploadIsBlocked) {
    const ConfigData original = Config::Read();
    Config::Update([](ConfigData& conf) {
        conf.auto_save_replays = true;
        conf.auto_upload_replays = false;
        conf.key_save_replay = VK_F6;
    },
                   false);

    auto state = std::make_shared<UiState>();
    ReplayUploader uploader(state->liveMatch, state->status);
    std::mutex mutex;
    std::condition_variable cv;
    bool uploadEntered = false;
    bool releaseUpload = false;
    bool saveAttempted = false;
    ReplayUploaderTestAccess::SetTasks(
        uploader,
        [&] {
            std::unique_lock lock(mutex);
            uploadEntered = true;
            cv.notify_all();
            cv.wait(lock, [&] { return releaseUpload; });
        },
        [&](int, int) {
            std::lock_guard lock(mutex);
            saveAttempted = true;
            cv.notify_all();
            return false;
        });
    ReplayUploaderTestAccess::SetScan(uploader, [] { return true; }, [](bool) {}, std::chrono::seconds(1));

    uploader.Start();
    bool uploadStarted;
    {
        std::unique_lock lock(mutex);
        uploadStarted = cv.wait_for(lock, std::chrono::seconds(5), [&] { return uploadEntered; });
    }
    if (uploadStarted) {
        LiveMatchStoreTestAccess::Update(*state->liveMatch, [](MatchState& match) {
            match.inMatch = true;
            match.myTeam = 0;
            match.matchGuid = "match-started-during-upload";
        });
        std::unique_lock lock(mutex);
        cv.wait_for(lock, std::chrono::seconds(8), [&] { return saveAttempted; });
    }
    {
        std::lock_guard lock(mutex);
        releaseUpload = true;
    }
    cv.notify_all();
    uploader.Stop();
    Config::Update([&](ConfigData& conf) { conf = original; }, false);

    EXPECT_TRUE(uploadStarted);
    EXPECT_TRUE(saveAttempted);
}

namespace {
    class ReplayUploadQueueTest : public ::testing::Test {
      protected:
        void SetUp() override {
            ASSERT_TRUE(db->Initialize(":memory:"));
            Config::Update([](ConfigData& conf) {
                conf.auto_upload_replays = true;
                conf.ballchasing_token = "test-token";
                conf.ballchasing_filter_ranked_only = false;
                conf.ballchasing_filter_wins_only = false;
            },
                           false);
        }

        void TearDown() override {
            Config::Update([this](ConfigData& conf) { conf = original; }, false);
        }

        std::string QueueReplay(const std::filesystem::path& relativePath) {
            auto path = (dir.path / relativePath).string();
            EXPECT_TRUE(db->RecordDiscoveredReplay(path, relativePath.filename().string(), "", "pending", ""));
            return path;
        }

        struct TestClient : Http::IHttpClient {
            bool IsAvailable() const override {
                return true;
            }
            Http::HttpResponse Request(const Http::HttpRequest& request) override {
                uploadedPaths.push_back(request.multipartFilePath);
                Http::HttpResponse response;
                response.statusCode = 201;
                response.body = R"({"id":"uploaded-replay"})";
                return response;
            }
            std::vector<std::string> uploadedPaths;
        };

        TempDirectory dir;
        const ConfigData original = Config::Read();
        std::shared_ptr<DatabaseManager> db = std::make_shared<DatabaseManager>();
        TestClient client;
    };
}

TEST_F(ReplayUploadQueueTest, ReplayAnalysisRetiresMissingAndUnreadableReplays) {
    QueueReplay("gone.replay");
    const auto junk = QueueReplay("junk.replay");
    ASSERT_TRUE(std::ofstream(junk) << "not a replay");
    ReplayUploader uploader(nullptr, nullptr, db);
    ReplayUploaderTestAccess::AnalyzeSavedReplays(uploader);
    EXPECT_TRUE(db->ListReplaysNeedingAnalysis(kReplayAnalysisVersion, 10).empty());
}

TEST_F(ReplayUploadQueueTest, ReplayAnalysisWaitsOutMatchesAndFillsThePadMap) {
    const auto source = Env::Get("OMNISTATS_TEST_REPLAY");
    if (!source || source->empty()) GTEST_SKIP() << "Set OMNISTATS_TEST_REPLAY to a .replay file.";
    const auto path = (dir.path / "real.replay").string();
    std::filesystem::copy_file(*source, path);
    std::filesystem::last_write_time(path, std::filesystem::file_time_type::clock::now());
    std::ifstream in(path, std::ios::binary);
    const std::vector<unsigned char> bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    std::string error;
    const auto report = AnalyzeReplayBoost(bytes, error);
    ASSERT_TRUE(report) << error;
    const auto& replayPlayer = report->players.front();
    ASSERT_FALSE(replayPlayer.platform.empty());
    const std::string pid = replayPlayer.platform + "|" + replayPlayer.accountId + "|0";
    ASSERT_TRUE(db->RecordDiscoveredReplay(path, "real.replay", "", "skipped", ""));

    auto state = std::make_shared<UiState>();
    LiveMatchStoreTestAccess::Update(*state->liveMatch, [](MatchState& match) { match.inMatch = true; });
    ReplayUploader uploader(state->liveMatch, state->status, db);
    ReplayUploaderTestAccess::AnalyzeSavedReplays(uploader);
    EXPECT_EQ(db->ListReplaysNeedingAnalysis(kReplayAnalysisVersion, 10).size(), 1u) << "never parses during a match";

    LiveMatchStoreTestAccess::Update(*state->liveMatch, [](MatchState& match) { match.inMatch = false; });
    ReplayUploaderTestAccess::AnalyzeSavedReplays(uploader);
    const auto queue = db->ListReplaysNeedingAnalysis(kReplayAnalysisVersion, 10);
    ASSERT_EQ(queue.size(), 1u) << "a fresh replay waits for its match";
    ASSERT_TRUE(db->MarkReplayAnalyzed(queue.front().id, 1, ""));
    ReplayUploader legacy(state->liveMatch, state->status, db);
    ReplayUploaderTestAccess::AnalyzeSavedReplays(legacy);
    EXPECT_EQ(db->ListReplaysNeedingAnalysis(kReplayAnalysisVersion, 10).size(), 1u) << "v1 still needs positioning";
    ASSERT_TRUE(db->MarkReplayAnalyzed(queue.front().id, 2, ""));

    MatchSaveSnapshot snap;
    snap.arenaName = "Mannfield";
    snap.matchGuid = report->matchGuid;
    snap.playlistId = 11;
    snap.myTeam = replayPlayer.team;
    snap.winnerTeam = 0;
    snap.validResult = true;
    snap.myPrimaryId = pid;
    snap.roster[pid] = PlayerData{.primaryId = pid, .name = replayPlayer.name, .team = replayPlayer.team, .mmr = 1000};
    MatchAnalytics analytics;
    analytics.playSeconds = 300.0f;
    PlayerAnalytics me;
    me.primaryId = pid;
    me.name = replayPlayer.name;
    me.team = replayPlayer.team;
    me.car.emplace();
    analytics.players.push_back(me);
    snap.analytics = analytics;
    db->SaveMatch(snap);

    ReplayUploader retry(state->liveMatch, state->status, db);
    ReplayUploaderTestAccess::AnalyzeSavedReplays(retry);
    EXPECT_TRUE(db->ListReplaysNeedingAnalysis(kReplayAnalysisVersion, 10).empty());
    const auto linked = db->GetReplayUploadByPath(path);
    ASSERT_TRUE(linked);
    EXPECT_EQ(linked->matchGuid, report->matchGuid);
    MatchDetail detail;
    ASSERT_TRUE(db->GetMatchDetailByGuid(report->matchGuid, detail, pid));
    ASSERT_TRUE(detail.analytics && detail.analytics->players.size() == 1u);
    const auto& stored = detail.analytics->players.front();
    EXPECT_EQ(detail.analytics->boostPads.size(), 34u);
    EXPECT_EQ(stored.padsTaken, replayPlayer.padsTaken);
    ASSERT_TRUE(replayPlayer.positioning);
    ASSERT_TRUE(stored.positioning);
    EXPECT_FLOAT_EQ(stored.positioning->trackedSeconds, replayPlayer.positioning->trackedSeconds);
    EXPECT_EQ(stored.positioning->avgTeammateDistance, replayPlayer.positioning->avgTeammateDistance);
    EXPECT_EQ(stored.positioning->thirdSeconds, replayPlayer.positioning->thirdSeconds);
    EXPECT_FLOAT_EQ(stored.positioning->firstManSeconds, replayPlayer.positioning->firstManSeconds);
    ASSERT_TRUE(stored.car);
    EXPECT_TRUE(stored.car->padsFromPickupEvents);
    EXPECT_EQ(stored.car->bigPads, replayPlayer.bigPads);
}

TEST_F(ReplayUploadQueueTest, RetiresMissingFilesSoNextBatchCanUpload) {
    const std::vector<std::string> missing{
        QueueReplay("missing1.replay"), QueueReplay("missing2.replay"), QueueReplay("missing3.replay"),
        QueueReplay("missing4.replay"), QueueReplay("missing-directory/missing5.replay")};
    const std::string ready = QueueReplay("ready.replay");
    ASSERT_TRUE(std::ofstream(ready) << "replay");
    ReplayUploader uploader(nullptr, nullptr, db);

    ReplayUploaderTestAccess::ProcessPendingUploads(uploader, client);
    for (const auto& path : missing) {
        const auto record = db->GetReplayUploadByPath(path);
        ASSERT_TRUE(record);
        EXPECT_EQ(record->state, "failed");
        EXPECT_EQ(record->lastError, "Replay file no longer exists");
    }
    ReplayUploaderTestAccess::ProcessPendingUploads(uploader, client);

    EXPECT_EQ(client.uploadedPaths, std::vector<std::string>{ready});
    const auto record = db->GetReplayUploadByPath(ready);
    ASSERT_TRUE(record);
    EXPECT_EQ(record->state, "done");
    EXPECT_EQ(record->ballchasingUrl, "https://ballchasing.com/replay/uploaded-replay");
}

TEST_F(ReplayUploadQueueTest, LeavesLockedFilesPendingUntilTheyCanUpload) {
    const std::string path = QueueReplay("locked.replay");
    ReplayUploader uploader(nullptr, nullptr, db);
    {
        HANDLE handle = CreateFileA(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
        ASSERT_NE(handle, INVALID_HANDLE_VALUE);
        const std::unique_ptr<void, decltype(&CloseHandle)> lock(handle, CloseHandle);

        ReplayUploaderTestAccess::ProcessPendingUploads(uploader, client);

        EXPECT_TRUE(client.uploadedPaths.empty());
        const auto record = db->GetReplayUploadByPath(path);
        ASSERT_TRUE(record);
        EXPECT_EQ(record->state, "pending");
    }
    ReplayUploaderTestAccess::ProcessPendingUploads(uploader, client);

    EXPECT_EQ(client.uploadedPaths, std::vector<std::string>{path});
    const auto record = db->GetReplayUploadByPath(path);
    ASSERT_TRUE(record);
    EXPECT_EQ(record->state, "done");
}

TEST(ReplayUploaderTest, ScansWhileGameRunsAndOnceAfterExit) {
    using namespace std::chrono_literals;
    RestoreConfig restore;
    Config::Update([](ConfigData& conf) {
        conf.auto_save_replays = true;
        conf.auto_upload_replays = false;
    },
                   false);
    std::mutex mutex;
    std::condition_variable cv;
    bool gameRunning = false, observedRunning = false;
    int checks = 0, runningScans = 0, closedScans = 0;
    ReplayUploader uploader;
    ReplayUploaderTestAccess::SetScan(
        uploader,
        [&] {
            std::lock_guard lock(mutex);
            ++checks;
            observedRunning = gameRunning;
            cv.notify_all();
            return observedRunning;
        },
        [&](bool) {
            std::lock_guard lock(mutex);
            ++(observedRunning ? runningScans : closedScans);
            cv.notify_all();
        },
        10ms);
    uploader.Start();

    {
        std::unique_lock lock(mutex);
        ASSERT_TRUE(cv.wait_for(lock, 1s, [&] { return checks >= 3; }));
        EXPECT_EQ(closedScans, 0);
        gameRunning = true;
        ASSERT_TRUE(cv.wait_for(lock, 1s, [&] { return runningScans >= 3; }));
        gameRunning = false;
        const int checksBeforeClose = checks;
        ASSERT_TRUE(cv.wait_for(lock, 1s, [&] { return checks >= checksBeforeClose + 4; }));
        EXPECT_EQ(closedScans, 1);
    }
}

TEST(ReplayUploaderTest, DisabledReplayFeaturesWaitForConfigWithoutScanning) {
    using namespace std::chrono_literals;
    RestoreConfig restore;
    Config::Update([](ConfigData& conf) {
        conf.auto_save_replays = false;
        conf.auto_upload_replays = false;
    },
                   false);
    std::mutex mutex;
    std::condition_variable cv;
    int checks = 0, scans = 0;
    ReplayUploader uploader;
    ReplayUploaderTestAccess::SetScan(
        uploader,
        [&] {
            std::lock_guard lock(mutex);
            ++checks;
            cv.notify_all();
            return true;
        },
        [&](bool) {
            std::lock_guard lock(mutex);
            ++scans;
            cv.notify_all();
        },
        10ms);
    uploader.Start();
    {
        std::unique_lock lock(mutex);
        EXPECT_FALSE(cv.wait_for(lock, 100ms, [&] { return checks > 0 || scans > 0; }));
    }
    Config::Update([](ConfigData& conf) { conf.auto_save_replays = true; }, false);
    {
        std::unique_lock lock(mutex);
        EXPECT_TRUE(cv.wait_for(lock, 1s, [&] { return scans > 0; }));
    }
}

TEST(ReplayUploaderTest, EvaluateUploadResponse201Done) {
    const std::string body = R"({"id":"abc-123","location":"https://ballchasing.com/replay/abc-123"})";
    auto decision = EvaluateUploadResponse(201, body, 0, 5, -1, 0);
    EXPECT_EQ(decision.newState, "done");
    EXPECT_FALSE(decision.tokenInvalid);
    EXPECT_EQ(decision.ballchasingId, "abc-123");
    EXPECT_EQ(decision.ballchasingUrl, "https://ballchasing.com/replay/abc-123");

    const std::string bodyNoLoc = R"({"id":"xyz-789"})";
    auto decision2 = EvaluateUploadResponse(201, bodyNoLoc, 0, 5, -1, 0);
    EXPECT_EQ(decision2.newState, "done");
    EXPECT_EQ(decision2.ballchasingId, "xyz-789");
    EXPECT_EQ(decision2.ballchasingUrl, "https://ballchasing.com/replay/xyz-789");
}

TEST(ReplayUploaderTest, EvaluateUploadResponse409Duplicate) {
    const std::string body = R"({"error":"duplicate","id":"dup-456","location":"https://ballchasing.com/replay/dup-456"})";
    auto decision = EvaluateUploadResponse(409, body, 0, 5, -1, 0);
    EXPECT_EQ(decision.newState, "duplicate");
    EXPECT_FALSE(decision.tokenInvalid);
    EXPECT_EQ(decision.ballchasingId, "dup-456");
    EXPECT_EQ(decision.ballchasingUrl, "https://ballchasing.com/replay/dup-456");
}

TEST(ReplayUploaderTest, EvaluateUploadResponse401And403InvalidToken) {
    auto d401 = EvaluateUploadResponse(401, "{}", 0, 5, -1, 0);
    EXPECT_EQ(d401.newState, "pending");
    EXPECT_TRUE(d401.tokenInvalid);

    auto d403 = EvaluateUploadResponse(403, "{}", 0, 5, -1, 0);
    EXPECT_EQ(d403.newState, "pending");
    EXPECT_TRUE(d403.tokenInvalid);
}

TEST(ReplayUploaderTest, EvaluateUploadResponse400Failed) {
    auto d400 = EvaluateUploadResponse(400, "Bad request", 0, 5, -1, 0);
    EXPECT_EQ(d400.newState, "failed");
    EXPECT_FALSE(d400.tokenInvalid);
}

TEST(ReplayUploaderTest, EvaluateUploadResponse429AndRetryAfter) {
    auto dWithRetryAfter = EvaluateUploadResponse(429, "Rate limited", 0, 5, 25, 0);
    EXPECT_EQ(dWithRetryAfter.newState, "pending");
    EXPECT_GE(dWithRetryAfter.nextAttemptDelaySeconds, 25);

    // Backoff = 5 * 2^attempts + jitter.
    auto dAttempt0 = EvaluateUploadResponse(429, "", 0, 5, -1, 0);
    EXPECT_EQ(dAttempt0.newState, "pending");
    EXPECT_EQ(dAttempt0.nextAttemptDelaySeconds, 5);

    auto dAttempt1 = EvaluateUploadResponse(429, "", 1, 5, -1, 0);
    EXPECT_EQ(dAttempt1.newState, "pending");
    EXPECT_EQ(dAttempt1.nextAttemptDelaySeconds, 10);

    auto dAttempt2 = EvaluateUploadResponse(429, "", 2, 5, -1, 2);
    EXPECT_EQ(dAttempt2.newState, "pending");
    EXPECT_EQ(dAttempt2.nextAttemptDelaySeconds, 22);
}

TEST(ReplayUploaderTest, EvaluateUploadResponse5xxAndNetworkError) {
    auto d500 = EvaluateUploadResponse(500, "Internal error", 0, 5, -1, 0);
    EXPECT_EQ(d500.newState, "pending");
    EXPECT_EQ(d500.nextAttemptDelaySeconds, 5);

    auto d503 = EvaluateUploadResponse(503, "Unavailable", 1, 5, -1, 0);
    EXPECT_EQ(d503.newState, "pending");
    EXPECT_EQ(d503.nextAttemptDelaySeconds, 10);

    auto dNet = EvaluateUploadResponse(0, "", 0, 5, -1, 0);
    EXPECT_EQ(dNet.newState, "pending");
}

TEST(ReplayUploaderTest, EvaluateUploadResponseCappedAttemptsFails) {
    auto dMax = EvaluateUploadResponse(500, "Internal error", 4, 5, -1, 0);
    EXPECT_EQ(dMax.newState, "failed");
    EXPECT_NE(dMax.errorMessage.find("Exceeded retry limit"), std::string::npos);
}

TEST(ReplayUploaderTest, EvaluateReplayFilterDecisions) {
    ReplayFilterContext ctxDefault;
    ctxDefault.filterRankedOnly = false;
    ctxDefault.filterWinsOnly = false;
    ctxDefault.isAttributed = false;
    EXPECT_EQ(EvaluateReplayFilter(ctxDefault), ReplayFilterResult::Upload);

    ctxDefault.isAttributed = true;
    EXPECT_EQ(EvaluateReplayFilter(ctxDefault), ReplayFilterResult::Upload);

    ReplayFilterContext ctxRanked;
    ctxRanked.filterRankedOnly = true;

    ctxRanked.isAttributed = false;
    EXPECT_EQ(EvaluateReplayFilter(ctxRanked), ReplayFilterResult::Skip);

    ctxRanked.isAttributed = true;
    ctxRanked.hasMatchRecord = false;
    EXPECT_EQ(EvaluateReplayFilter(ctxRanked), ReplayFilterResult::WaitForMatchResult);

    ctxRanked.hasMatchRecord = true;
    ctxRanked.isResultPending = true;
    EXPECT_EQ(EvaluateReplayFilter(ctxRanked), ReplayFilterResult::WaitForMatchResult);

    ctxRanked.isResultPending = false;
    ctxRanked.isRanked = false;
    EXPECT_EQ(EvaluateReplayFilter(ctxRanked), ReplayFilterResult::Skip);

    ctxRanked.isRanked = true;
    EXPECT_EQ(EvaluateReplayFilter(ctxRanked), ReplayFilterResult::Upload);

    ReplayFilterContext ctxWins;
    ctxWins.filterWinsOnly = true;

    ctxWins.isAttributed = false;
    EXPECT_EQ(EvaluateReplayFilter(ctxWins), ReplayFilterResult::Skip);

    ctxWins.isAttributed = true;
    ctxWins.hasMatchRecord = true;
    ctxWins.isResultPending = false;
    ctxWins.isWin = false;
    EXPECT_EQ(EvaluateReplayFilter(ctxWins), ReplayFilterResult::Skip);

    ctxWins.isWin = true;
    EXPECT_EQ(EvaluateReplayFilter(ctxWins), ReplayFilterResult::Upload);

    ReplayFilterContext ctxBoth;
    ctxBoth.filterRankedOnly = true;
    ctxBoth.filterWinsOnly = true;
    ctxBoth.isAttributed = true;
    ctxBoth.hasMatchRecord = true;
    ctxBoth.isResultPending = false;

    ctxBoth.isRanked = true;
    ctxBoth.isWin = true;
    EXPECT_EQ(EvaluateReplayFilter(ctxBoth), ReplayFilterResult::Upload);

    ctxBoth.isRanked = true;
    ctxBoth.isWin = false;
    EXPECT_EQ(EvaluateReplayFilter(ctxBoth), ReplayFilterResult::Skip);

    ctxBoth.isRanked = false;
    ctxBoth.isWin = true;
    EXPECT_EQ(EvaluateReplayFilter(ctxBoth), ReplayFilterResult::Skip);
}
