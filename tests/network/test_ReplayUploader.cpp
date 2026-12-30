#include <gtest/gtest.h>
#include "../LiveMatchStoreTestAccess.hpp"
#include "../TestWait.hpp"
#include "../database/TempDirectory.hpp"
#include "network/api/ReplayUploader.hpp"
#include "ui/UiState.hpp"
#include "core/config/Config.hpp"
#include "core/config/ConfigSchema.hpp"
#include "core/config/SecretStore.hpp"
#include "core/state/LiveMatchStore.hpp"
#include "database/DatabaseManager.hpp"
#include "network/http/IHttpClient.hpp"
#include "core/game/ReplayBoost.hpp"
#include "core/state/MatchSaveSnapshot.hpp"
#include "utils/Env.hpp"
#include <condition_variable>
#include <fstream>
#include <memory>
#include <nlohmann/json.hpp>

namespace {
    // A Rocket League replay header and ten empty body sections, with no network frames.
    void WriteReplay(const std::filesystem::path& path, std::string_view guid) {
        std::string data;
        const auto word = [&](uint32_t n) { data.append(reinterpret_cast<const char*>(&n), sizeof(n)); };
        const auto text = [&](std::string_view value) {
            word(static_cast<uint32_t>(value.size() + 1));
            data.append(value);
            data.push_back('\0');
        };
        word(865);
        word(17);
        text("TAGame.Replay_Soccar_TA");
        text("MatchGUID");
        text("StrProperty");
        word(static_cast<uint32_t>(guid.size() + 5));
        word(0);
        text(guid);
        text("None");
        const uint32_t headerSize = static_cast<uint32_t>(data.size());
        std::ofstream out(path, std::ios::binary);
        out.write(reinterpret_cast<const char*>(&headerSize), sizeof(headerSize));
        out << std::string(4, '\0') << data;
        data.clear();
        word(40);
        out << data << std::string(44, '\0');
        ASSERT_TRUE(out);
    }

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

    static void Scan(ReplayUploader& uploader, bool initial = false) {
        uploader.ScanReplayDirectoriesForTests(initial);
    }

    static void AnalyzeSavedReplays(ReplayUploader& uploader, std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now()) {
        uploader.AnalyzeSavedReplaysForTests(now);
    }

    static void SaveReplayTick(ReplayUploader& uploader, std::chrono::steady_clock::time_point now) {
        uploader.SaveReplayTickForTests(now);
    }

    static void SetDirectory(ReplayUploader& uploader, const TempDirectory& dir) {
        uploader.SetReplayDirectoryForTests(dir.path.string());
    }

    static void SetScan(ReplayUploader& uploader, std::function<bool()> gameRunning,
                        std::function<void(bool)> scan, std::chrono::milliseconds interval) {
        uploader.SetScanForTests(std::move(gameRunning), std::move(scan), interval);
    }
};

TEST(ReplayUploaderTest, LocalAnalysisIsIndependentAndPreservesExistingPreferences) {
    SecretStore secrets;
    const auto decode = [&](const nlohmann::json& json) {
        ConfigData config;
        bool save = false, migrate = false;
        ConfigSchema::Decode(json, config, secrets, save, migrate);
        return config;
    };
    auto local = decode(nlohmann::json::object());
    EXPECT_FALSE(local.analyze_saved_replays);
    ASSERT_TRUE(Config::ApplyControl(local, "analyze_saved_replays", "", true));
    const auto saved = decode(ConfigSchema::Encode(local, secrets));
    EXPECT_TRUE(saved.analyze_saved_replays);
    EXPECT_FALSE(saved.auto_save_replays);
    EXPECT_FALSE(saved.auto_upload_replays);
    EXPECT_FALSE(saved.ballchasing_upload_notice_accepted);
    EXPECT_TRUE(decode({{"auto_save_replays", true}}).analyze_saved_replays);
    EXPECT_TRUE(decode({{"auto_upload_replays", true}, {"ballchasing_upload_notice_accepted", true}}).analyze_saved_replays);
    EXPECT_FALSE(decode({{"auto_upload_replays", true}, {"ballchasing_upload_notice_accepted", false}}).analyze_saved_replays);
    EXPECT_FALSE(decode({{"auto_save_replays", true}, {"analyze_saved_replays", false}}).analyze_saved_replays);
}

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
                conf.privacy_policy_accepted_version = Config::CurrentPrivacyPolicyVersion;
                conf.terms_accepted_version = Config::CurrentTermsVersion;
                conf.auto_upload_replays = true;
                conf.ballchasing_upload_notice_accepted = true;
                conf.ballchasing_visibility = "private";
                conf.auto_save_replays = false;
                conf.analyze_saved_replays = false;
                conf.ballchasing_token = "test-token";
                conf.ballchasing_filter_ranked_only = false;
                conf.ballchasing_filter_wins_only = false;
            },
                           false);
        }

        void TearDown() override {
            Config::Update([this](ConfigData& conf) { conf = original; }, false);
        }

        std::string QueueReplay(const std::filesystem::path& relativePath, const std::string& attributed = "") {
            auto path = (dir.path / relativePath).string();
            const auto conf = Config::Read();
            EXPECT_TRUE(db->RecordDiscoveredReplay(path, relativePath.filename().string(), attributed, "pending", "",
                                                   ReplayDestinationFingerprint(conf.ballchasing_token), conf.ballchasing_visibility));
            return path;
        }

        void SaveMatch(const std::string& guid, bool won, int playlist = 11) {
            MatchSaveSnapshot match;
            match.arenaName = "Mannfield";
            match.matchGuid = guid;
            match.playlistId = playlist;
            match.myTeam = 0;
            match.winnerTeam = won ? 0 : 1;
            match.validResult = true;
            match.score[match.winnerTeam] = 2;
            match.myPrimaryId = "Epic|local|0";
            match.roster[match.myPrimaryId] = PlayerData{.primaryId = match.myPrimaryId, .name = "Me", .team = 0};
            db->SaveMatch(match);
        }

        void OpenFileDb() {
            db.reset();
            db = std::make_shared<DatabaseManager>();
            ASSERT_TRUE(db->Initialize((dir.path / "queue.db").string())) << db->InitializationError();
        }

        void RetryFailed() {
            const auto revision = db->ReplayQueueRevision();
            db->AsyncRetryFailedReplayUploads();
            ASSERT_TRUE(WaitForTestCondition([&] { return db->ReplayQueueRevision() != revision; }));
        }

        void MakeDue(const std::string& path) {
            const auto rec = db->GetReplayUploadByPath(path);
            ASSERT_TRUE(rec);
            ASSERT_EQ(rec->state, "pending");
            EXPECT_EQ(rec->attempts, 0);
            EXPECT_GT(rec->nextAttemptAt, 0);
            ASSERT_TRUE(db->UpdateReplayUploadState(rec->id, "pending", 0, 0, 0, ""));
        }

        struct TestClient : Http::IHttpClient {
            bool IsAvailable() const override {
                return true;
            }
            Http::HttpResponse Request(const Http::HttpRequest& request) override {
                std::string error;
                const auto guid = ReadReplayMatchGuid(request.multipartFile, error);
                EXPECT_TRUE(guid) << error;
                uploadedGuids.push_back(guid.value_or(""));
                if (onUpload) onUpload(request);
                Http::HttpResponse response;
                if (request.shouldAbort()) {
                    response.cancelled = true;
                    return response;
                }
                if (overrideResponse) return *overrideResponse;
                response.statusCode = 201;
                response.body = R"({"id":"uploaded-replay"})";
                return response;
            }
            std::optional<Http::HttpResponse> overrideResponse;
            std::vector<std::string> uploadedGuids;
            std::function<void(const Http::HttpRequest&)> onUpload;
        };

        TempDirectory dir;
        const ConfigData original = Config::Read();
        std::shared_ptr<DatabaseManager> db = std::make_shared<DatabaseManager>();
        TestClient client;
    };
}

TEST_F(ReplayUploadQueueTest, WinsOnlyUsesFileInsteadOfExpectedSaveAndLinksManualReplay) {
    Config::Update([](ConfigData& c) { c.ballchasing_filter_wins_only = true; }, false);
    SaveMatch("WIN", true);
    SaveMatch("LOSS", false);
    const auto wrong = QueueReplay("unrelated.replay", "WIN");
    const auto manual = QueueReplay("manual.replay");
    WriteReplay(wrong, "loss");
    WriteReplay(manual, "win");
    auto status = std::make_shared<UiStatus>();
    ReplayUploader uploader(nullptr, status, db);
    ReplayUploaderTestAccess::SetDirectory(uploader, dir);
    ReplayUploaderTestAccess::ProcessPendingUploads(uploader, client);
    EXPECT_EQ(client.uploadedGuids, std::vector<std::string>{"win"});
    EXPECT_EQ(db->GetReplayUploadByPath(wrong)->state, "skipped");
    EXPECT_EQ(db->GetReplayUploadByPath(wrong)->matchGuid, "LOSS");
    EXPECT_EQ(db->GetReplayUploadByPath(manual)->state, "done");
    EXPECT_EQ(db->GetReplayUploadByPath(manual)->matchGuid, "WIN");
    EXPECT_EQ(status->lastBallchasingMatchGuid, "WIN");
    EXPECT_EQ(db->ListReplaysNeedingAnalysis(kReplayAnalysisVersion, 10).size(), 2u);
}

TEST_F(ReplayUploadQueueTest, ReportsASaveKeyRocketLeagueIgnored) {
    using namespace std::chrono_literals;
    Config::Update([](ConfigData& c) {
        c.auto_save_replays = true;
        c.key_save_replay = VK_F6;
    },
                   false);
    auto state = std::make_shared<UiState>();
    ReplayUploader uploader(state->liveMatch, state->status, db);
    ReplayUploaderTestAccess::SetDirectory(uploader, dir);
    int presses = 0;
    ReplayUploaderTestAccess::SetTasks(uploader, {}, [&](int, int) { ++presses; return true; });
    const auto old = dir.path / "old.replay";
    WriteReplay(old, "old");
    std::filesystem::last_write_time(old, std::filesystem::file_time_type::clock::now() - 1h);

    auto now = std::chrono::steady_clock::now();
    const auto tick = [&](std::chrono::seconds later) { ReplayUploaderTestAccess::SaveReplayTick(uploader, now += later); };
    const auto play = [&](const std::string& guid, bool finished) {
        LiveMatchStoreTestAccess::Update(*state->liveMatch, [&](MatchState& match) {
            match.inMatch = true;
            match.myTeam = 0;
            match.matchGuid = guid;
        });
        tick(0s);
        tick(kSaveReplayDelay);
        if (finished) SaveMatch(guid, true);
        LiveMatchStoreTestAccess::Update(*state->liveMatch, [](MatchState& match) { match.inMatch = false; });
        tick(1s);
    };

    play("left-early", false);
    tick(kSavedReplayWait);
    EXPECT_EQ(presses, 1);
    EXPECT_EQ(state->status->replaySaveMissedKey.load(), 0);

    play("not-saved", true);
    tick(kSavedReplayWait - 1s);
    EXPECT_EQ(state->status->replaySaveMissedKey.load(), 0);
    tick(1s);
    EXPECT_EQ(state->status->replaySaveMissedKey.load(), VK_F6);

    play("saved", true);
    const auto written = dir.path / "new.replay";
    WriteReplay(written, "saved");
    std::filesystem::last_write_time(written, std::filesystem::file_time_type::clock::now() + 1s);
    tick(kSavedReplayWait);
    EXPECT_EQ(presses, 3);
    EXPECT_EQ(state->status->replaySaveMissedKey.load(), 0);
}

TEST_F(ReplayUploadQueueTest, RankedOnlyRejectsCasualReplayEvenWhenQueuePointsAtRankedMatch) {
    Config::Update([](ConfigData& c) { c.ballchasing_filter_ranked_only = true; }, false);
    SaveMatch("ranked", true);
    SaveMatch("casual", true, 2);
    const auto casual = QueueReplay("casual.replay", "ranked");
    WriteReplay(casual, "casual");
    ReplayUploader uploader(nullptr, nullptr, db);
    ReplayUploaderTestAccess::SetDirectory(uploader, dir);
    ReplayUploaderTestAccess::ProcessPendingUploads(uploader, client);
    EXPECT_TRUE(client.uploadedGuids.empty());
    EXPECT_EQ(db->GetReplayUploadByPath(casual)->state, "skipped");
    EXPECT_EQ(db->GetReplayUploadByPath(casual)->matchGuid, "casual");
}

TEST_F(ReplayUploadQueueTest, UnresolvedFilesYieldToLaterBatchesAndRetryWithoutSpendingAttempts) {
    Config::Update([](ConfigData& c) { c.ballchasing_filter_ranked_only = true; }, false);
    SaveMatch("ranked", true);
    const auto partial = QueueReplay("partial.replay", "ranked");
    ASSERT_TRUE(std::ofstream(partial) << "partial header");
    const auto manual = QueueReplay("no-id.replay", "ranked");
    WriteReplay(manual, "");
    std::vector<std::string> waiting;
    for (int i = 0; i < 3; ++i) {
        waiting.push_back(QueueReplay(std::to_string(i) + ".replay"));
        WriteReplay(waiting.back(), "later" + std::to_string(i));
    }
    WriteReplay(QueueReplay("ready.replay"), "ranked");
    ReplayUploader uploader(nullptr, nullptr, db);
    ReplayUploaderTestAccess::SetDirectory(uploader, dir);
    ReplayUploaderTestAccess::ProcessPendingUploads(uploader, client);
    EXPECT_TRUE(client.uploadedGuids.empty());
    EXPECT_EQ(db->GetReplayUploadStatus().retrying, 5);
    EXPECT_TRUE(db->GetReplayUploadByPath(manual)->matchGuid.empty());
    ReplayUploaderTestAccess::ProcessPendingUploads(uploader, client);
    EXPECT_EQ(client.uploadedGuids, std::vector<std::string>{"ranked"});
    SaveMatch("later1", false);
    WriteReplay(partial, "ranked");
    MakeDue(waiting[1]);
    MakeDue(partial);
    ReplayUploaderTestAccess::ProcessPendingUploads(uploader, client);
    EXPECT_EQ(client.uploadedGuids, (std::vector<std::string>{"ranked", "ranked", "later1"}));
}

TEST_F(ReplayUploadQueueTest, UploadConsentAndChangesAreEnforcedForEachRequest) {
    Config::Update([](ConfigData& c) { c.ballchasing_upload_notice_accepted = false; }, false);
    const auto first = QueueReplay("one.replay");
    WriteReplay(first, "one");
    const auto second = QueueReplay("two.replay");
    WriteReplay(second, "two");
    ReplayUploader uploader(nullptr, nullptr, db);
    ReplayUploaderTestAccess::SetDirectory(uploader, dir);
    ReplayUploaderTestAccess::ProcessPendingUploads(uploader, client);
    EXPECT_TRUE(client.uploadedGuids.empty());
    Config::Update([](ConfigData& c) { c.ballchasing_upload_notice_accepted = true; }, false);
    client.onUpload = [](const Http::HttpRequest& request) {
        EXPECT_FALSE(request.shouldAbort());
        Config::Update([](ConfigData& c) { c.auto_upload_replays = false; }, false);
        EXPECT_TRUE(request.shouldAbort());
    };
    ReplayUploaderTestAccess::ProcessPendingUploads(uploader, client);
    EXPECT_EQ(client.uploadedGuids, std::vector<std::string>{"one"});
    EXPECT_EQ(db->GetReplayUploadByPath(first)->state, "pending");
    EXPECT_EQ(db->GetReplayUploadByPath(first)->attempts, 0);
    EXPECT_EQ(db->GetReplayUploadByPath(second)->state, "pending");
}

TEST_F(ReplayUploadQueueTest, CurrentAgreementIsRequiredAtStartAndDuringTransfer) {
    const auto path = QueueReplay("waiting.replay");
    WriteReplay(path, "waiting");
    ReplayUploader uploader(nullptr, nullptr, db);
    ReplayUploaderTestAccess::SetDirectory(uploader, dir);
    Config::Update([](ConfigData& c) { c.terms_accepted_version.clear(); }, false);
    ReplayUploaderTestAccess::ProcessPendingUploads(uploader, client);
    EXPECT_TRUE(client.uploadedGuids.empty());
    Config::Update([](ConfigData& c) { c.terms_accepted_version = Config::CurrentTermsVersion; }, false);
    client.onUpload = [](const Http::HttpRequest& request) {
        Config::Update([](ConfigData& c) { c.privacy_policy_accepted_version.clear(); }, false);
        EXPECT_TRUE(request.shouldAbort());
    };
    ReplayUploaderTestAccess::ProcessPendingUploads(uploader, client);
    ReplayUploaderTestAccess::ProcessPendingUploads(uploader, client);
    EXPECT_EQ(client.uploadedGuids, std::vector<std::string>{"waiting"});
    EXPECT_EQ(db->GetReplayUploadByPath(path)->state, "pending");
}

TEST_F(ReplayUploadQueueTest, DiscoveryPinsAudienceAndPrivateApprovalSurvivesRestart) {
    OpenFileDb();
    const auto path = (dir.path / "offline.replay").string();
    const auto destination = ReplayDestinationFingerprint("test-token");
    {
        auto status = std::make_shared<UiStatus>();
        ReplayUploader uploader(nullptr, status, db);
        ReplayUploaderTestAccess::SetDirectory(uploader, dir);
        ReplayUploaderTestAccess::Scan(uploader, true);
        WriteReplay(path, "offline");
        ReplayUploaderTestAccess::Scan(uploader);
        const auto queued = db->GetReplayUploadByPath(path);
        ASSERT_TRUE(queued);
        EXPECT_EQ(queued->visibility, "private");
        EXPECT_EQ(queued->destinationFingerprint, destination);
        EXPECT_EQ(queued->destinationFingerprint.find("test-token"), std::string::npos);
        Config::Update([](ConfigData& c) { c.ballchasing_visibility = "unlisted"; }, false);
        ReplayUploaderTestAccess::ProcessPendingUploads(uploader, client);
        EXPECT_TRUE(client.uploadedGuids.empty());
        EXPECT_EQ(status->replayUploadStatus.review, 1);
        EXPECT_EQ(status->replayUploadStatus.reviewFileName, "offline.replay");
        EXPECT_EQ(status->replayUploadStatus.reviewVisibility, "private");
        EXPECT_FALSE(db->SetReplayUploading(*queued));
    }
    OpenFileDb();
    const auto status = db->GetReplayUploadStatus();
    ASSERT_EQ(status.review, 1);
    ASSERT_TRUE(db->ResolveReplayReview(status.reviewId, destination));
    EXPECT_FALSE(db->ResolveReplayReview(status.reviewId, ""));
    OpenFileDb();
    Config::Update([](ConfigData& c) { c.ballchasing_visibility = "public"; }, false);
    ReplayUploader uploader(nullptr, nullptr, db);
    ReplayUploaderTestAccess::SetDirectory(uploader, dir);
    client.onUpload = [](const Http::HttpRequest& request) {
        EXPECT_EQ(request.url, "https://ballchasing.com/api/v2/upload?visibility=private");
    };
    ReplayUploaderTestAccess::ProcessPendingUploads(uploader, client);
    EXPECT_EQ(client.uploadedGuids, std::vector<std::string>{"offline"});
    EXPECT_EQ(db->GetReplayUploadByPath(path)->state, "done");
}

TEST_F(ReplayUploadQueueTest, AccountSwitchCancelsBatchAndDoesNotCarryPrivateApprovalToAnotherToken) {
    const auto first = QueueReplay("one.replay");
    const auto second = QueueReplay("two.replay");
    WriteReplay(first, "one");
    WriteReplay(second, "two");
    ReplayUploader uploader(nullptr, nullptr, db);
    ReplayUploaderTestAccess::SetDirectory(uploader, dir);
    client.onUpload = [](const Http::HttpRequest& request) {
        Config::Update([](ConfigData& c) { c.ballchasing_token = "other"; }, false);
        EXPECT_TRUE(request.shouldAbort());
    };
    ReplayUploaderTestAccess::ProcessPendingUploads(uploader, client);
    client.onUpload = {};
    ASSERT_EQ(db->GetReplayUploadStatus().review, 2);
    const auto paused = db->GetReplayUploadByPath(first);
    ASSERT_TRUE(paused);
    EXPECT_EQ(paused->attempts, 0);
    EXPECT_EQ(paused->destinationFingerprint, ReplayDestinationFingerprint("test-token"));
    ASSERT_TRUE(db->ResolveReplayReview(paused->id, ReplayDestinationFingerprint("other")));
    const auto approved = db->GetReplayUploadByPath(first);
    ASSERT_TRUE(approved);
    ASSERT_TRUE(approved->keepPrivate);
    Config::Update([](ConfigData& c) { c.ballchasing_token = "third"; }, false);
    ReplayUploaderTestAccess::ProcessPendingUploads(uploader, client);
    EXPECT_EQ(db->GetReplayUploadStatus().review, 2);
    EXPECT_FALSE(db->SetReplayUploading(*approved));
    EXPECT_EQ(client.uploadedGuids, std::vector<std::string>{"one"});
}

TEST_F(ReplayUploadQueueTest, RetrySkipsUnboundReplaysAndDiscardDoesNotDeleteOrRediscoverTheFile) {
    const auto path = (dir.path / "unbound.replay").string();
    WriteReplay(path, "unbound");
    ASSERT_TRUE(db->RecordDiscoveredReplay(path, "unbound.replay", "", "failed", "Old failure"));
    ASSERT_TRUE(db->RecordDiscoveredReplay("legacy", "legacy.replay"));
    RetryFailed();
    ReplayUploader uploader(nullptr, nullptr, db);
    ReplayUploaderTestAccess::SetDirectory(uploader, dir);
    ReplayUploaderTestAccess::ProcessPendingUploads(uploader, client);
    const auto status = db->GetReplayUploadStatus();
    ASSERT_EQ(status.review, 2);
    EXPECT_EQ(status.failed, 0);
    EXPECT_TRUE(status.reviewVisibility.empty());
    EXPECT_FALSE(db->ResolveReplayReview(status.reviewId, "not-a-fingerprint"));
    ASSERT_TRUE(db->ResolveReplayReview(status.reviewId, ""));
    ReplayUploaderTestAccess::Scan(uploader);
    ReplayUploaderTestAccess::ProcessPendingUploads(uploader, client);
    EXPECT_EQ(db->GetReplayUploadByPath(path)->state, "skipped");
    EXPECT_TRUE(std::filesystem::exists(path));
    EXPECT_EQ(db->GetReplayUploadStatus().reviewFileName, "legacy.replay");
    EXPECT_TRUE(client.uploadedGuids.empty());
}

TEST_F(ReplayUploadQueueTest, NarrowerAudienceAppliesWithoutReassigningDestination) {
    Config::Update([](ConfigData& c) { c.ballchasing_visibility = "public"; }, false);
    WriteReplay(QueueReplay("narrow.replay"), "narrow");
    Config::Update([](ConfigData& c) { c.ballchasing_visibility = "private"; }, false);
    ReplayUploader uploader(nullptr, nullptr, db);
    ReplayUploaderTestAccess::SetDirectory(uploader, dir);
    client.onUpload = [](const Http::HttpRequest& request) {
        EXPECT_EQ(request.url, "https://ballchasing.com/api/v2/upload?visibility=private");
    };
    ReplayUploaderTestAccess::ProcessPendingUploads(uploader, client);
    EXPECT_EQ(client.uploadedGuids, std::vector<std::string>{"narrow"});
}

TEST_F(ReplayUploadQueueTest, RetryCannotReopenTheAudienceAfterAnInterruptedPrivateAttempt) {
    Config::Update([](ConfigData& c) { c.ballchasing_visibility = "public"; }, false);
    const auto path = QueueReplay("narrowed.replay");
    WriteReplay(path, "narrowed");
    Config::Update([](ConfigData& c) { c.ballchasing_visibility = "private"; }, false);
    ReplayUploader uploader(nullptr, nullptr, db);
    ReplayUploaderTestAccess::SetDirectory(uploader, dir);
    client.onUpload = [](const Http::HttpRequest& request) {
        EXPECT_EQ(request.url, "https://ballchasing.com/api/v2/upload?visibility=private");
        Config::Update([](ConfigData& c) { c.ballchasing_visibility = "public"; }, false);
    };
    ReplayUploaderTestAccess::ProcessPendingUploads(uploader, client);
    RetryFailed();
    ReplayUploaderTestAccess::ProcessPendingUploads(uploader, client);
    EXPECT_EQ(client.uploadedGuids, std::vector<std::string>{"narrowed"});
    EXPECT_EQ(db->GetReplayUploadStatus().reviewVisibility, "private");
}

TEST_F(ReplayUploadQueueTest, ManualRetryStartsANewAllowanceWithoutLosingLifetimeAttempts) {
    const auto path = QueueReplay("retry.replay");
    WriteReplay(path, "retry");
    ReplayUploader uploader(nullptr, nullptr, db);
    ReplayUploaderTestAccess::SetDirectory(uploader, dir);
    client.overrideResponse.emplace().statusCode = 503;
    for (int attempt = 1; attempt <= 5; ++attempt) {
        ReplayUploaderTestAccess::ProcessPendingUploads(uploader, client);
        const auto result = db->GetReplayUploadByPath(path);
        ASSERT_TRUE(result);
        ASSERT_EQ(result->attempts, attempt);
        ASSERT_EQ(result->lifetimeAttempts, attempt);
        if (attempt < 5) {
            ASSERT_EQ(result->state, "pending");
            ASSERT_TRUE(db->UpdateReplayUploadState(result->id, "pending", attempt, 0, 503, result->lastError));
        } else {
            ASSERT_EQ(result->state, "failed");
        }
    }
    RetryFailed();
    ReplayUploaderTestAccess::ProcessPendingUploads(uploader, client);
    const auto next = db->GetReplayUploadByPath(path);
    ASSERT_TRUE(next);
    EXPECT_EQ(next->state, "pending");
    EXPECT_EQ(next->attempts, 1);
    EXPECT_EQ(next->lifetimeAttempts, 6);
}

TEST_F(ReplayUploadQueueTest, ProviderWaitSurvivesManualRetryAndBlocksOtherFilesInBatch) {
    const auto first = QueueReplay("failed.replay");
    WriteReplay(first, "failed");
    const auto item = db->GetReplayUploadByPath(first);
    ASSERT_TRUE(item);
    ASSERT_TRUE(db->UpdateReplayUploadState(item->id, "pending", 4, 0, 503, "Unavailable"));
    WriteReplay(QueueReplay("next.replay"), "next");
    ReplayUploader uploader(nullptr, nullptr, db);
    ReplayUploaderTestAccess::SetDirectory(uploader, dir);
    auto& limit = client.overrideResponse.emplace();
    limit.statusCode = 503;
    limit.retryAfterSeconds = 7200;
    ReplayUploaderTestAccess::ProcessPendingUploads(uploader, client);
    const auto failed = db->GetReplayUploadByPath(first);
    ASSERT_TRUE(failed);
    ASSERT_EQ(failed->state, "failed");
    ASSERT_GT(failed->nextAttemptAt, 0);
    RetryFailed();
    ReplayUploaderTestAccess::ProcessPendingUploads(uploader, client);
    EXPECT_EQ(db->GetReplayUploadByPath(first)->attempts, 0);
    EXPECT_EQ(db->GetReplayUploadByPath(first)->nextAttemptAt, failed->nextAttemptAt);
    EXPECT_TRUE(db->GetPendingReplayUploads().empty());
    EXPECT_EQ(client.uploadedGuids, std::vector<std::string>{"failed"});
}

TEST_F(ReplayUploadQueueTest, RetryAfterHttpDateStopsTheWholeBatch) {
    WriteReplay(QueueReplay("one.replay"), "one");
    WriteReplay(QueueReplay("two.replay"), "two");
    ReplayUploader uploader(nullptr, nullptr, db);
    ReplayUploaderTestAccess::SetDirectory(uploader, dir);
    auto& limit = client.overrideResponse.emplace();
    limit.statusCode = 429;
    limit.headers["retry-after"] = "Sat, 01 Jan 2050 00:00:00 GMT";
    ReplayUploaderTestAccess::ProcessPendingUploads(uploader, client);
    EXPECT_EQ(client.uploadedGuids, std::vector<std::string>{"one"});
    EXPECT_EQ(db->GetReplayUploadStatus(ReplayDestinationFingerprint("test-token")).retryAt, 2524608000LL);
}

TEST_F(ReplayUploadQueueTest, DailyQuotaPausesOnlyThatAccountAcrossRestart) {
    OpenFileDb();
    const auto path = QueueReplay("limited.replay");
    WriteReplay(path, "limited");
    WriteReplay(QueueReplay("second.replay"), "second");
    {
        auto status = std::make_shared<UiStatus>();
        ReplayUploader uploader(nullptr, status, db);
        ReplayUploaderTestAccess::SetDirectory(uploader, dir);
        auto& limit = client.overrideResponse.emplace();
        limit.statusCode = 403;
        limit.body = R"({"error":"DAILY_UPLOAD_QUOTA_EXCEEDED"})";
        limit.retryAfterSeconds = 3600;
        ReplayUploaderTestAccess::ProcessPendingUploads(uploader, client);
        EXPECT_FALSE(status->ballchasingTokenRejected.load());
        const auto item = db->GetReplayUploadByPath(path);
        ASSERT_TRUE(item);
        EXPECT_EQ(item->state, "pending");
        EXPECT_EQ(item->attempts, 0);
        EXPECT_EQ(item->lifetimeAttempts, 1);
        EXPECT_EQ(status->replayUploadStatus.retryAt, item->nextAttemptAt);
        EXPECT_NE(status->replayUploadStatus.retryReason.find("daily"), std::string::npos);
    }
    OpenFileDb();
    client.overrideResponse.reset();
    WriteReplay(QueueReplay("after.replay"), "after");
    ReplayUploader uploader(nullptr, nullptr, db);
    ReplayUploaderTestAccess::SetDirectory(uploader, dir);
    ReplayUploaderTestAccess::ProcessPendingUploads(uploader, client);
    EXPECT_EQ(client.uploadedGuids, std::vector<std::string>{"limited"});
    Config::Update([](ConfigData& c) { c.ballchasing_token = "different-account"; }, false);
    WriteReplay(QueueReplay("other.replay"), "other");
    ReplayUploaderTestAccess::ProcessPendingUploads(uploader, client);
    EXPECT_EQ(client.uploadedGuids, (std::vector<std::string>{"limited", "other"}));
    EXPECT_EQ(db->GetReplayUploadStatus().review, 3);
}

TEST_F(ReplayUploadQueueTest, LocalOnlyFindsExistingReplaysWithoutRunningGameOrQueuingAnUpload) {
    using namespace std::chrono_literals;
    Config::Update([](ConfigData& c) {
        c.auto_upload_replays = false;
        c.analyze_saved_replays = true;
    },
                   false);
    const auto replay = dir.path / "manual.replay";
    WriteReplay(replay, "manual");
    std::filesystem::last_write_time(replay, std::filesystem::file_time_type::clock::now() - 1h);
    std::mutex mutex;
    std::condition_variable cv;
    int checks = 0;
    ReplayUploader uploader(nullptr, nullptr, db);
    ReplayUploaderTestAccess::SetDirectory(uploader, dir);
    ReplayUploaderTestAccess::SetScan(uploader, [&] {
        std::lock_guard lock(mutex);
        ++checks;
        cv.notify_all();
        return false; }, {}, 10ms);
    uploader.Start();
    {
        std::unique_lock lock(mutex);
        ASSERT_TRUE(cv.wait_for(lock, 2s, [&] { return checks >= 2; }));
    }
    uploader.Stop();
    const auto record = db->GetReplayUploadByPath(replay.string());
    ASSERT_TRUE(record);
    EXPECT_EQ(record->state, "skipped");
    EXPECT_EQ(record->matchGuid, "manual");
    EXPECT_TRUE(db->ListReplaysNeedingAnalysis(kReplayAnalysisVersion, 10).empty());
    Config::Update([](ConfigData& c) { c.auto_upload_replays = true; }, false);
    ReplayUploaderTestAccess::ProcessPendingUploads(uploader, client);
    EXPECT_TRUE(client.uploadedGuids.empty());
}

TEST_F(ReplayUploadQueueTest, FreshReplaysWaitingForMatchesDoNotBlockOlderAnalysis) {
    Config::Update([](ConfigData& c) { c.analyze_saved_replays = true; }, false);
    const auto older = QueueReplay("older.replay");
    WriteReplay(older, "older");
    std::filesystem::last_write_time(older, std::filesystem::file_time_type::clock::now() - std::chrono::hours(1));
    for (int i = 0; i < 10; ++i)
        WriteReplay(QueueReplay(std::to_string(i) + ".replay"), "waiting");
    ReplayUploader uploader(nullptr, nullptr, db);
    ReplayUploaderTestAccess::SetDirectory(uploader, dir);
    ReplayUploaderTestAccess::AnalyzeSavedReplays(uploader);
    ReplayUploaderTestAccess::AnalyzeSavedReplays(uploader);
    EXPECT_EQ(db->GetReplayUploadByPath(older)->matchGuid, "older");
    EXPECT_EQ(db->ListReplaysNeedingAnalysis(kReplayAnalysisVersion, 20).size(), 10u);
}

TEST_F(ReplayUploadQueueTest, ReplayAnalysisRetiresMissingAndUnreadableReplays) {
    QueueReplay("gone.replay");
    const auto empty = QueueReplay("empty.replay");
    std::ofstream(empty).close();
    std::filesystem::last_write_time(empty, std::filesystem::file_time_type::clock::now() - std::chrono::hours(1));
    const auto junk = QueueReplay("junk.replay");
    ASSERT_TRUE(std::ofstream(junk) << "not a replay");
    std::filesystem::last_write_time(junk, std::filesystem::file_time_type::clock::now() - std::chrono::hours(1));
    Config::Update([](ConfigData& c) { c.analyze_saved_replays = true; }, false);
    ReplayUploader uploader(nullptr, nullptr, db);
    ReplayUploaderTestAccess::SetDirectory(uploader, dir);
    ReplayUploaderTestAccess::AnalyzeSavedReplays(uploader);
    EXPECT_TRUE(db->ListReplaysNeedingAnalysis(kReplayAnalysisVersion, 10).empty());
}

TEST_F(ReplayUploadQueueTest, ReplayBodyFailuresBackOffAndRetireOnlyAfterRepeatedErrors) {
    using namespace std::chrono_literals;
    Config::Update([](ConfigData& c) { c.analyze_saved_replays = true; }, false);
    const auto path = QueueReplay("incomplete.replay");
    WriteReplay(path, "incomplete");
    SaveMatch("incomplete", true);
    ASSERT_EQ(sqlite3_exec(db->GetRawDb(),
                           "INSERT OR REPLACE INTO MatchAnalytics(match_id, format_version, data) SELECT id,1,'{}' FROM Matches;",
                           nullptr, nullptr, nullptr),
              SQLITE_OK);
    ReplayUploader uploader(nullptr, nullptr, db);
    ReplayUploaderTestAccess::SetDirectory(uploader, dir);
    const auto now = std::chrono::steady_clock::now();
    for (auto elapsed : {0s, 1s, 30s, 59s}) {
        ReplayUploaderTestAccess::AnalyzeSavedReplays(uploader, now + elapsed);
        ASSERT_EQ(db->ListReplaysNeedingAnalysis(kReplayAnalysisVersion, 10).size(), 1u);
    }
    ReplayUploaderTestAccess::AnalyzeSavedReplays(uploader, now + 60s);
    EXPECT_TRUE(db->ListReplaysNeedingAnalysis(kReplayAnalysisVersion, 10).empty());
    EXPECT_EQ(db->GetReplayUploadByPath(path)->matchGuid, "incomplete");
    EXPECT_EQ(db->GetReplayUploadByPath(path)->state, "pending");
}

TEST_F(ReplayUploadQueueTest, ReplayAnalysisWaitsOutMatchesAndFillsThePadMap) {
    Config::Update([](ConfigData& c) {
        c.auto_upload_replays = false;
        c.analyze_saved_replays = true;
    },
                   false);
    const auto source = Env::Get("OMNISTATS_TEST_REPLAY");
    if (!source || source->empty()) GTEST_SKIP() << "Set OMNISTATS_TEST_REPLAY to a .replay file.";
    const auto path = (dir.path / "real.replay").string();
    std::filesystem::copy_file(*source, path);
    std::filesystem::last_write_time(path, std::filesystem::file_time_type::clock::now());
    std::ifstream in(path, std::ios::binary);
    const std::vector<unsigned char> bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    in.close();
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
    ReplayUploaderTestAccess::SetDirectory(uploader, dir);
    ReplayUploaderTestAccess::AnalyzeSavedReplays(uploader);
    EXPECT_EQ(db->ListReplaysNeedingAnalysis(kReplayAnalysisVersion, 10).size(), 1u) << "never parses during a match";

    LiveMatchStoreTestAccess::Update(*state->liveMatch, [](MatchState& match) { match.inMatch = false; });
    ReplayUploaderTestAccess::AnalyzeSavedReplays(uploader);
    const auto queue = db->ListReplaysNeedingAnalysis(kReplayAnalysisVersion, 10);
    ASSERT_EQ(queue.size(), 1u) << "a fresh replay waits for its match";
    ASSERT_TRUE(db->MarkReplayAnalyzed(queue.front().id, 1, ""));
    ReplayUploader legacy(state->liveMatch, state->status, db);
    ReplayUploaderTestAccess::SetDirectory(legacy, dir);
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
    ReplayUploaderTestAccess::SetDirectory(retry, dir);
    const auto start = std::chrono::steady_clock::now();
    WriteReplay(path, report->matchGuid);
    ReplayUploaderTestAccess::AnalyzeSavedReplays(retry, start);
    ASSERT_EQ(db->ListReplaysNeedingAnalysis(kReplayAnalysisVersion, 10).size(), 1u);
    std::filesystem::copy_file(*source, path, std::filesystem::copy_options::overwrite_existing);
    ASSERT_EQ(sqlite3_exec(db->GetRawDb(), "CREATE TRIGGER busy BEFORE UPDATE ON MatchAnalytics BEGIN SELECT RAISE(ABORT, 'busy'); END;",
                           nullptr, nullptr, nullptr),
              SQLITE_OK);
    ReplayUploaderTestAccess::AnalyzeSavedReplays(retry, start + std::chrono::seconds(30));
    ASSERT_EQ(db->ListReplaysNeedingAnalysis(kReplayAnalysisVersion, 10).size(), 1u);
    ASSERT_EQ(sqlite3_exec(db->GetRawDb(), "DROP TRIGGER busy;", nullptr, nullptr, nullptr), SQLITE_OK);
    ReplayUploaderTestAccess::AnalyzeSavedReplays(retry, start + std::chrono::seconds(60));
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
    WriteReplay(ready, "ready");
    ReplayUploader uploader(nullptr, nullptr, db);
    ReplayUploaderTestAccess::SetDirectory(uploader, dir);

    ReplayUploaderTestAccess::ProcessPendingUploads(uploader, client);
    for (const auto& path : missing) {
        const auto record = db->GetReplayUploadByPath(path);
        ASSERT_TRUE(record);
        EXPECT_EQ(record->state, "failed");
        EXPECT_EQ(record->lastError, "Replay file no longer exists");
    }
    ReplayUploaderTestAccess::ProcessPendingUploads(uploader, client);

    EXPECT_EQ(client.uploadedGuids, std::vector<std::string>{"ready"});
    const auto record = db->GetReplayUploadByPath(ready);
    ASSERT_TRUE(record);
    EXPECT_EQ(record->state, "done");
    EXPECT_EQ(record->ballchasingUrl, "https://ballchasing.com/replay/uploaded-replay");
}

TEST_F(ReplayUploadQueueTest, LeavesLockedFilesPendingUntilTheyCanUpload) {
    const std::string path = QueueReplay("locked.replay");
    ReplayUploader uploader(nullptr, nullptr, db);
    ReplayUploaderTestAccess::SetDirectory(uploader, dir);
    {
        HANDLE handle = CreateFileA(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
        ASSERT_NE(handle, INVALID_HANDLE_VALUE);
        const std::unique_ptr<void, decltype(&CloseHandle)> lock(handle, CloseHandle);

        ReplayUploaderTestAccess::ProcessPendingUploads(uploader, client);

        EXPECT_TRUE(client.uploadedGuids.empty());
        const auto record = db->GetReplayUploadByPath(path);
        ASSERT_TRUE(record);
        EXPECT_EQ(record->state, "pending");
    }
    WriteReplay(path, "unlocked");
    MakeDue(path);
    ReplayUploaderTestAccess::ProcessPendingUploads(uploader, client);

    EXPECT_EQ(client.uploadedGuids, std::vector<std::string>{"unlocked"});
    const auto record = db->GetReplayUploadByPath(path);
    ASSERT_TRUE(record);
    EXPECT_EQ(record->state, "done");
}

TEST(ReplayUploaderTest, ScansWhileGameRunsAndOnceAfterExit) {
    using namespace std::chrono_literals;
    RestoreConfig restore;
    Config::Update([](ConfigData& conf) {
        conf.auto_save_replays = false;
        conf.analyze_saved_replays = false;
        conf.auto_upload_replays = true;
        conf.ballchasing_upload_notice_accepted = true;
        conf.privacy_policy_accepted_version = Config::CurrentPrivacyPolicyVersion;
        conf.terms_accepted_version = Config::CurrentTermsVersion;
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
        conf.analyze_saved_replays = false;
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
    Config::Update([](ConfigData& conf) { conf.analyze_saved_replays = true; }, false);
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

TEST(ReplayUploaderTest, QuotaIsNotAnInvalidTokenOrAFailedAttempt) {
    const auto daily = EvaluateUploadResponse(403, "Daily upload limit reached", 4, 5, 123);
    EXPECT_TRUE(daily.quotaLimited);
    EXPECT_FALSE(daily.tokenInvalid);
    EXPECT_EQ(daily.newState, "pending");
    EXPECT_EQ(daily.nextAttemptDelaySeconds, 123);
    const auto weekly = EvaluateUploadResponse(429, R"({"error":"weekly-quota-exceeded"})", 4);
    EXPECT_TRUE(weekly.quotaLimited);
    EXPECT_EQ(weekly.newState, "pending");
    EXPECT_EQ(weekly.nextAttemptDelaySeconds, 7 * 86400);
    EXPECT_NE(weekly.cooldownReason.find("weekly"), std::string::npos);
    EXPECT_TRUE(EvaluateUploadResponse(403, "Invalid API token", 0).tokenInvalid);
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
    EXPECT_EQ(EvaluateReplayFilter(ctxRanked), ReplayFilterResult::WaitForMatchResult);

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
    EXPECT_EQ(EvaluateReplayFilter(ctxWins), ReplayFilterResult::WaitForMatchResult);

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
