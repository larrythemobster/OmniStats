#include "network/api/ReplayUploader.hpp"
#include "core/config/Config.hpp"
#include "core/config/StatsApiConfig.hpp"
#include "platform/KeyPressSimulator.hpp"
#include "utils/PrivacyLog.hpp"
#include "utils/Storage.hpp"
#include "utils/ShutdownJoin.hpp"
#include "ui/UiStatus.hpp"
#include "core/state/LiveMatchStore.hpp"
#include "database/DatabaseManager.hpp"
#include "core/game/ReplayBoost.hpp"
#include "network/telemetry/TelemetryManager.hpp"
#include <nlohmann/json.hpp>
#include <iostream>
#include <chrono>
#include <thread>
#include <algorithm>
#include <cctype>
#include <random>
#include "network/http/CurlHttpClient.hpp"
#include <windows.h>
#include <filesystem>
#include <vector>
#include <fstream>
#include <optional>
#include <shared_mutex>
#include <unordered_map>

namespace fs = std::filesystem;

static constexpr int64_t kMatchResultWaitLimitSeconds = 30 * 60;
static constexpr int kAnalysisBatch = 10;
static constexpr auto kAnalysisRetryDelay = std::chrono::seconds(30);
// RL can write the replay before the match save reaches the database.
static constexpr auto kAnalysisMatchWait = std::chrono::minutes(10);

static std::optional<std::vector<unsigned char>> ReadReplayFile(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return std::nullopt;
    std::vector<unsigned char> bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    if (in.bad()) return std::nullopt;
    return bytes;
}

static bool WrittenWithin(const std::string& path, std::chrono::minutes window) {
    std::error_code ec;
    const auto written = fs::last_write_time(path, ec);
    return !ec && fs::file_time_type::clock::now() - written < window;
}

static std::string NormalizeVisibility(const std::string& visibility) {
    if (visibility == "private" || visibility == "unlisted" || visibility == "public") {
        return visibility;
    }
    return "unlisted";
}

ReplayUploadResponseDecision EvaluateUploadResponse(
    long httpStatus,
    const std::string& responseBody,
    int currentAttempts,
    int maxAttempts,
    int retryAfterHeaderSeconds,
    int jitterSeconds) {
    ReplayUploadResponseDecision decision;

    if (httpStatus == 201 || httpStatus == 409) {
        decision.newState = httpStatus == 201 ? "done" : "duplicate";
        if (httpStatus == 409) decision.errorMessage = "Duplicate replay";
        try {
            auto j = nlohmann::json::parse(responseBody, nullptr, false);
            if (!j.is_discarded()) {
                if (j.contains("id") && j["id"].is_string()) {
                    decision.ballchasingId = j["id"].get<std::string>();
                }
                if (j.contains("location") && j["location"].is_string()) {
                    decision.ballchasingUrl = j["location"].get<std::string>();
                }
            }
        } catch (...) {
        }
        if (decision.ballchasingUrl.empty() && !decision.ballchasingId.empty()) {
            decision.ballchasingUrl = "https://ballchasing.com/replay/" + decision.ballchasingId;
        }
        return decision;
    }

    if (httpStatus == 401 || httpStatus == 403) {
        decision.newState = "pending";
        decision.tokenInvalid = true;
        decision.errorMessage = "Invalid Ballchasing API token (HTTP " + std::to_string(httpStatus) + ")";
        return decision;
    }

    if (httpStatus == 400) {
        decision.newState = "failed";
        decision.errorMessage = "Bad request (400)";
        return decision;
    }

    if (httpStatus == 429 || (httpStatus >= 500 && httpStatus <= 599) || httpStatus == 0) {
        if (currentAttempts + 1 >= maxAttempts) {
            decision.newState = "failed";
            decision.errorMessage = "Exceeded retry limit (HTTP " + std::to_string(httpStatus) + ")";
            return decision;
        }

        decision.newState = "pending";
        int exponent = std::min(currentAttempts, 5);
        int delay = 5 * (1 << exponent) + jitterSeconds;
        if (retryAfterHeaderSeconds > 0) {
            delay = std::max(delay, retryAfterHeaderSeconds);
        }
        decision.nextAttemptDelaySeconds = delay;
        decision.errorMessage = "Retry scheduled (HTTP " + std::to_string(httpStatus) + ")";
        return decision;
    }

    decision.newState = "failed";
    decision.errorMessage = "HTTP error " + std::to_string(httpStatus);
    return decision;
}

ReplayFilterResult EvaluateReplayFilter(const ReplayFilterContext& ctx) {
    if (!ctx.filterRankedOnly && !ctx.filterWinsOnly) {
        return ReplayFilterResult::Upload;
    }

    if (!ctx.isAttributed) {
        return ReplayFilterResult::Skip;
    }

    if (!ctx.hasMatchRecord || ctx.isResultPending) {
        return ReplayFilterResult::WaitForMatchResult;
    }

    if (ctx.filterRankedOnly && !ctx.isRanked) {
        return ReplayFilterResult::Skip;
    }

    if (ctx.filterWinsOnly && !ctx.isWin) {
        return ReplayFilterResult::Skip;
    }

    return ReplayFilterResult::Upload;
}

struct ReplayUploader::WorkerState : std::enable_shared_from_this<WorkerState> {
    void WorkerLoop();
    void UploadLoop(std::stop_token stopToken);
    void PublishUploadState();
    enum class FileReadiness { Ready,
                               Missing,
                               Unavailable };
    static FileReadiness CheckFileReadiness(const std::string& path);
    Config::RevisionSubscription WatchConfig();
    void CheckAndSaveReplay();
    void ScanReplayDirectories(const std::vector<std::string>& targetDirs, bool initialScan);
    void ProcessPendingUploads(Http::IHttpClient& client, std::stop_token stopToken);
    void UploadReplayRecord(const ReplayUploadRecord& rec, Http::IHttpClient& client, std::stop_token stopToken);
    // Reads pad pickups from saved replays, newest first, one full parse per call and never mid-match.
    void AnalyzeSavedReplays();

    std::atomic<bool> m_running{false};
    std::atomic<ShutdownJoin::Clock::time_point> m_deadline{ShutdownJoin::Clock::time_point::max()};
    std::mutex m_mutex;
    std::condition_variable m_cv;
    std::mutex m_publishMutex;
    std::function<void()> m_uploadTaskForTests;
    std::function<bool(int, int)> m_saveReplayKeyForTests;
    std::function<bool()> m_gameRunning = StatsApiConfig::IsRocketLeagueRunning;
    std::function<void(bool)> m_scanForTests;
    std::chrono::milliseconds m_scanInterval{1000};
    std::shared_ptr<const LiveMatchStore> m_live;
    std::shared_ptr<UiStatus> m_status;
    std::shared_ptr<DatabaseManager> m_db;
    std::shared_ptr<TelemetryManager> m_telemetry;
    std::string m_lastSavedGuid;
    std::string m_pendingSaveGuid;
    std::chrono::steady_clock::time_point m_pendingSaveSince{};
    std::string m_expectingReplayGuid;
    std::optional<std::chrono::steady_clock::time_point> m_expectingReplayUntil;
    std::unordered_map<int64_t, std::chrono::steady_clock::time_point> m_analysisRetryAt;
};

ReplayUploader::ReplayUploader(std::shared_ptr<const LiveMatchStore> live, std::shared_ptr<UiStatus> status,
                               std::shared_ptr<DatabaseManager> db, std::shared_ptr<TelemetryManager> telemetry)
    : m_state(std::make_shared<WorkerState>()) {
    m_state->m_live = std::move(live);
    m_state->m_status = std::move(status);
    m_state->m_db = std::move(db);
    m_state->m_telemetry = std::move(telemetry);
    if (m_state->m_db) {
        m_state->m_db->RecoverStuckUploadingReplays();
    }
}

ReplayUploader::~ReplayUploader() {
    Stop();
}

void ReplayUploader::SetTasksForTests(std::function<void()> upload, std::function<bool(int, int)> saveKey) {
    m_state->m_uploadTaskForTests = std::move(upload);
    m_state->m_saveReplayKeyForTests = std::move(saveKey);
}

void ReplayUploader::ProcessPendingUploadsForTests(Http::IHttpClient& client) {
    m_state->ProcessPendingUploads(client, {});
}

void ReplayUploader::AnalyzeSavedReplaysForTests() {
    m_state->m_running = true;
    m_state->AnalyzeSavedReplays();
    m_state->m_running = false;
}

void ReplayUploader::SetScanForTests(std::function<bool()> gameRunning, std::function<void(bool)> scan,
                                     std::chrono::milliseconds scanInterval) {
    m_state->m_gameRunning = std::move(gameRunning);
    m_state->m_scanForTests = std::move(scan);
    m_state->m_scanInterval = scanInterval;
}

void ReplayUploader::Start() {
    if (m_detached || m_state->m_running.exchange(true)) return;
    m_state->m_deadline.store(ShutdownJoin::Clock::time_point::max());
    try {
        m_worker = std::jthread([state = m_state] { state->WorkerLoop(); });
        m_uploadWorker = std::jthread([state = m_state](std::stop_token stopToken) { state->UploadLoop(stopToken); });
    } catch (...) {
        {
            std::lock_guard lock(m_state->m_mutex);
            m_state->m_running = false;
        }
        m_state->m_cv.notify_all();
        if (m_worker.joinable()) m_worker.join();
        throw;
    }
    std::cout << "[ReplayUploader] Started\n";
}

void ReplayUploader::Stop() {
    const auto deadline = ShutdownJoin::Deadline();
    {
        std::lock_guard lock(m_state->m_mutex);
        if (!m_state->m_running.load()) return;
        m_state->m_deadline.store(deadline);
        m_uploadWorker.request_stop();
        m_state->m_running.store(false);
    }
    m_state->m_cv.notify_all();
    const bool scanStopped = ShutdownJoin::JoinUntil(m_worker, deadline, "ReplayUploader: scan");
    const bool uploadStopped = ShutdownJoin::JoinUntil(m_uploadWorker, deadline, "ReplayUploader: upload");
    m_detached = !scanStopped || !uploadStopped;
}

ReplayUploader::WorkerState::FileReadiness ReplayUploader::WorkerState::CheckFileReadiness(const std::string& path) {
    HANDLE h = CreateFileA(path.c_str(), GENERIC_READ, 0, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        const auto error = GetLastError();
        return error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND
                   ? FileReadiness::Missing
                   : FileReadiness::Unavailable;
    }
    CloseHandle(h);
    return FileReadiness::Ready;
}

void ReplayUploader::WorkerState::CheckAndSaveReplay() {
    if (!m_live) return;
    const ConfigData conf = Config::Read();

    const auto liveSnap = m_live->GetSnapshot();
    const bool inMatch = liveSnap->inMatch;
    const int myTeam = liveSnap->myTeam;
    const auto& guid = liveSnap->matchGuid;
    const auto now = std::chrono::steady_clock::now();

    if (!m_expectingReplayGuid.empty() && !m_expectingReplayUntil && (!inMatch || guid != m_expectingReplayGuid)) {
        // RL writes the replay file when the match ends, long after the in-match save request.
        m_expectingReplayUntil = now + std::chrono::seconds(60);
    }

    if (!conf.auto_save_replays || !IsValidSaveReplayKey(conf.key_save_replay) || !inMatch || guid.empty() || myTeam == -1 ||
        guid == m_lastSavedGuid) {
        m_pendingSaveGuid.clear();
        return;
    }
    if (guid != m_pendingSaveGuid) {
        m_pendingSaveGuid = guid;
        m_pendingSaveSince = now;
    }
    if (now - m_pendingSaveSince < kSaveReplayDelay) {
        return;
    }

    // RL's in-match save replay requires holding the bind. A focused-away player gets
    // another attempt each tick until the match ends.
    const bool saved = m_saveReplayKeyForTests
                           ? m_saveReplayKeyForTests(conf.key_save_replay, 1500)
                           : ::SimulateSaveReplayKeyPress(conf.key_save_replay, 1500);
    if (!saved) {
        return;
    }
    m_lastSavedGuid = guid;
    m_pendingSaveGuid.clear();
    m_expectingReplayGuid = guid;
    m_expectingReplayUntil.reset();
    std::cout << "[ReplayUploader] Executed Save Replay keystroke (VK: " << conf.key_save_replay
              << ") for match " << PrivacyLog::Sensitive(guid, "match GUID") << "\n";
}

void ReplayUploader::WorkerState::ScanReplayDirectories(const std::vector<std::string>& targetDirs, bool initialScan) {
    if (m_scanForTests) {
        m_scanForTests(initialScan);
        return;
    }
    const bool uploadEnabled = Config::ReadFlag(&ConfigData::auto_upload_replays);
    if (!uploadEnabled && !Config::ReadFlag(&ConfigData::auto_save_replays)) return;
    const auto now = std::chrono::steady_clock::now();
    for (const auto& dir : targetDirs) {
        if (!m_running.load()) break;
        std::error_code ec;
        if (!fs::exists(dir, ec)) continue;

        for (auto it = fs::directory_iterator(dir, ec); it != fs::directory_iterator(); it.increment(ec)) {
            if (ec || !m_running.load()) break;
            if (!it->is_regular_file(ec)) continue;

            auto ext = it->path().extension().string();
            std::transform(ext.begin(), ext.end(), ext.begin(), [](unsigned char c) { return std::tolower(c); });
            if (ext != ".replay") continue;

            const std::string path = it->path().string();
            const std::string filename = it->path().filename().string();

            if (initialScan) {
                if (m_db) {
                    m_db->RecordDiscoveredReplay(path, filename, "", "skipped", "Existing file at startup");
                }
            } else {
                if (m_db && m_db->GetReplayUploadByPath(path).has_value()) {
                    continue;
                }

                if (CheckFileReadiness(path) != FileReadiness::Ready) {
                    continue;
                }
                if (!m_running.load()) return;

                std::string attributedGuid;
                if (!m_expectingReplayGuid.empty() && (!m_expectingReplayUntil || now <= *m_expectingReplayUntil)) {
                    attributedGuid = m_expectingReplayGuid;
                    m_expectingReplayGuid.clear();
                    m_expectingReplayUntil.reset();
                    std::cout << "[ReplayUploader] Confirmed save: attributed "
                              << PrivacyLog::Sensitive(path, "replay path") << " to match "
                              << PrivacyLog::Sensitive(attributedGuid, "match GUID") << "\n";
                }

                const std::string initialState = uploadEnabled ? "pending" : "skipped";
                const std::string initialError = uploadEnabled ? "" : "Auto-upload disabled";

                if (m_db) {
                    m_db->RecordDiscoveredReplay(path, filename, attributedGuid, initialState, initialError);
                }
                std::cout << "[ReplayUploader] Discovered replay: " << PrivacyLog::Sensitive(path, "replay path")
                          << " (state: " << initialState << ")\n";
            }
        }
    }
}

void ReplayUploader::WorkerState::AnalyzeSavedReplays() {
    if (!m_db || (m_live && m_live->GetSnapshot()->inMatch)) return;
    const auto now = std::chrono::steady_clock::now();
    for (const auto& target : m_db->ListReplaysNeedingAnalysis(kReplayAnalysisVersion, kAnalysisBatch)) {
        if (!m_running.load()) return;
        if (const auto retry = m_analysisRetryAt.find(target.id); retry != m_analysisRetryAt.end() && now < retry->second) continue;
        const auto finish = [&](const std::string& matchGuid = {}) {
            m_analysisRetryAt.erase(target.id);
            m_db->MarkReplayAnalyzed(target.id, kReplayAnalysisVersion, matchGuid);
        };
        std::error_code ec;
        if (!fs::exists(target.filePath, ec)) {
            finish();
            continue;
        }
        const auto bytes = ReadReplayFile(target.filePath);
        if (!bytes) {
            m_analysisRetryAt[target.id] = now + kAnalysisRetryDelay;
            continue;
        }
        std::string error;
        const auto guid = ReadReplayMatchGuid(*bytes, error);
        if (!guid || guid->empty()) {
            finish();
            continue;
        }
        // Version 2 only adds the header GUID to replays already parsed for pad counts.
        if (target.version == 1 && kReplayAnalysisVersion == 2) {
            finish(*guid);
            continue;
        }
        if (!m_db->HasMatchAnalytics(*guid)) {
            if (WrittenWithin(target.filePath, kAnalysisMatchWait))
                m_analysisRetryAt[target.id] = now + kAnalysisRetryDelay;
            else
                finish(*guid);
            continue;
        }
        if (const auto report = AnalyzeReplayBoost(*bytes, error)) {
            m_db->ApplyReplayBoost(*report);
        } else {
            std::cout << "[ReplayUploader] Could not analyze replay " << PrivacyLog::Sensitive(target.filePath, "replay path")
                      << ": " << error << "\n";
        }
        finish(*guid);
        return;
    }
}

void ReplayUploader::WorkerState::ProcessPendingUploads(Http::IHttpClient& client, std::stop_token stopToken) {
    if (!m_db) return;
    ConfigData conf = Config::Read();
    if (!conf.auto_upload_replays) return;
    if (conf.ballchasing_token.empty()) return;
    if (m_status && m_status->ballchasingTokenRejected.load()) return;

    auto pending = m_db->GetPendingReplayUploads(5);
    for (const auto& rec : pending) {
        if (stopToken.stop_requested()) break;

        ReplayFilterContext ctx;
        ctx.filterRankedOnly = conf.ballchasing_filter_ranked_only;
        ctx.filterWinsOnly = conf.ballchasing_filter_wins_only;
        ctx.isAttributed = !rec.matchGuid.empty();

        if (ctx.isAttributed) {
            bool found = false, ranked = false, win = false, resultPending = false;
            int playlistId = -1;
            if (m_db->QueryMatchReplayInfo(rec.matchGuid, found, ranked, win, resultPending, playlistId)) {
                ctx.hasMatchRecord = found;
                ctx.isRanked = ranked;
                ctx.isWin = win;
                ctx.isResultPending = resultPending;
            } else {
                ctx.hasMatchRecord = false;
            }
        }

        ReplayFilterResult filterRes = EvaluateReplayFilter(ctx);
        if (filterRes == ReplayFilterResult::Skip) {
            m_db->UpdateReplayUploadState(rec.id, "skipped", rec.attempts, 0, 0, "Filtered out by upload settings");
            std::cout << "[ReplayUploader] Filter skipped upload for " << PrivacyLog::Sensitive(rec.filePath, "replay path") << "\n";
            continue;
        } else if (filterRes == ReplayFilterResult::WaitForMatchResult) {
            const int64_t nowUnix = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
            if (nowUnix - rec.createdAt > kMatchResultWaitLimitSeconds) {
                m_db->UpdateReplayUploadState(rec.id, "skipped", rec.attempts, 0, 0, "Match result unavailable for upload filters");
            } else {
                m_db->UpdateReplayUploadState(rec.id, "pending", rec.attempts, nowUnix + 5, 0, "Waiting for match result");
            }
            continue;
        }

        const auto readiness = CheckFileReadiness(rec.filePath);
        if (stopToken.stop_requested()) return;
        if (readiness == FileReadiness::Missing) {
            m_db->UpdateReplayUploadState(rec.id, "failed", rec.attempts, 0, 0, "Replay file no longer exists");
            continue;
        }
        if (readiness != FileReadiness::Ready) continue;

        m_db->SetReplayUploading(rec.id);
        UploadReplayRecord(rec, client, stopToken);
    }
    if (!pending.empty() && m_running.load()) PublishUploadState();
}

void ReplayUploader::WorkerState::UploadReplayRecord(const ReplayUploadRecord& rec, Http::IHttpClient& client,
                                                     std::stop_token stopToken) {
    ConfigData conf = Config::Read();
    if (conf.ballchasing_token.empty()) return;

    Http::HttpRequest request;
    request.url = "https://ballchasing.com/api/v2/upload?visibility=" + NormalizeVisibility(conf.ballchasing_visibility);
    request.headers.emplace_back("Authorization: " + conf.ballchasing_token);
    request.multipartFile = true;
    request.multipartFilePath = rec.filePath;
    request.timeout = std::chrono::seconds(60);
    request.lowSpeedLimit = 1000;
    request.lowSpeedTime = 10;
    request.nativeCa = true;
    request.httpsOnly = true;
    request.followLocation = false;
    request.maxResponseBytes = 1024 * 1024;
    request.shouldAbort = [stopToken]() { return stopToken.stop_requested(); };

    const auto response = client.Request(request);
    if (ShutdownJoin::Clock::now() >= m_deadline.load()) return;
    if (response.transportError == -1) return;
    long http_code = response.statusCode;
    if (response.transportError != 0) {
        http_code = 0;
        std::cout << "[ReplayUploader] curl error: " << response.errorMessage << "\n";
    }

    static thread_local std::mt19937 rng(std::random_device{}());
    std::uniform_int_distribution<int> dist(0, 3);
    int jitter = dist(rng);

    auto decision = EvaluateUploadResponse(http_code, response.body, rec.attempts, 5, static_cast<int>(response.retryAfterSeconds), jitter);

    if (decision.tokenInvalid && m_status) {
        m_status->ballchasingTokenRejected.store(true);
        m_status->replayUploadVersion.fetch_add(1, std::memory_order_relaxed);
    }

    int64_t nextAttemptAt = 0;
    if (decision.newState == "pending") {
        nextAttemptAt = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count() + decision.nextAttemptDelaySeconds;
    }

    if (m_db) {
        const int attempts = decision.tokenInvalid ? rec.attempts : rec.attempts + 1;
        m_db->UpdateReplayUploadState(rec.id, decision.newState, attempts, nextAttemptAt, http_code, decision.errorMessage, decision.ballchasingId, decision.ballchasingUrl);
    }

    if (m_status && !rec.matchGuid.empty() && !decision.ballchasingUrl.empty() &&
        (decision.newState == "done" || decision.newState == "duplicate")) {
        std::lock_guard lock(m_status->replayUploadMutex);
        m_status->lastBallchasingMatchGuid = rec.matchGuid;
        m_status->lastBallchasingUrl = decision.ballchasingUrl;
        m_status->replayUploadVersion.fetch_add(1, std::memory_order_relaxed);
        if (m_telemetry) m_telemetry->RecordMilestone(TelemetryManager::Milestone::ReplayUploadBallchasing);
    }

    std::cout << "[ReplayUploader] Upload result for " << PrivacyLog::Sensitive(rec.filePath, "replay path")
              << " -> state: " << decision.newState << " (HTTP " << http_code << ")\n";
}

void ReplayUploader::WorkerState::PublishUploadState() {
    if (!m_db || !m_status) return;
    std::lock_guard publishLock(m_publishMutex);
    const ReplayUploadStatus status = m_db->GetReplayUploadStatus();
    std::lock_guard statusLock(m_status->replayUploadMutex);
    if (status == m_status->replayUploadStatus) return;
    m_status->replayUploadStatus = status;
    m_status->replayUploadVersion.fetch_add(1, std::memory_order_relaxed);
}

Config::RevisionSubscription ReplayUploader::WorkerState::WatchConfig() {
    return Config::SubscribeToRevision([weak = weak_from_this()] {
        if (const auto state = weak.lock()) {
            std::lock_guard lock(state->m_mutex);
            state->m_cv.notify_all();
        }
    });
}

void ReplayUploader::WorkerState::WorkerLoop() {
    const auto subscription = WatchConfig();
    std::vector<std::string> targetDirs;
    bool initialized = false;
    bool gameWasRunning = false;
    while (m_running.load()) {
        const auto revision = Config::Revision();
        if (!Config::ReadFlag(&ConfigData::auto_upload_replays) &&
            !Config::ReadFlag(&ConfigData::auto_save_replays)) {
            initialized = false;
            gameWasRunning = false;
            m_pendingSaveGuid.clear();
            m_expectingReplayGuid.clear();
            m_expectingReplayUntil.reset();
            std::unique_lock lock(m_mutex);
            m_cv.wait(lock, [&] { return !m_running.load() || Config::Revision() != revision; });
            continue;
        }

        const bool gameRunning = m_gameRunning();
        if (gameRunning || gameWasRunning) {
            try {
                if (!initialized) {
                    initialized = true;
                    if (!m_scanForTests && targetDirs.empty()) {
                        const auto base = Storage::GetRocketLeagueTAGameDirectory();
                        if (!base.empty()) targetDirs = {base + "Demos\\", base + "DemosEpic\\"};
                    }
                    ScanReplayDirectories(targetDirs, true);
                    if (!m_running.load()) return;
                }
                if (gameRunning) CheckAndSaveReplay();
                if (m_expectingReplayUntil && std::chrono::steady_clock::now() > *m_expectingReplayUntil) {
                    m_expectingReplayGuid.clear();
                    m_expectingReplayUntil.reset();
                }
                ScanReplayDirectories(targetDirs, false);
                if (!m_running.load()) return;
                AnalyzeSavedReplays();
                if (!m_running.load()) return;
                PublishUploadState();
            } catch (const std::exception& e) {
                std::cout << "[ReplayUploader] Worker loop error: " << e.what() << "\n";
            }
            if (!gameRunning) {
                m_pendingSaveGuid.clear();
                m_expectingReplayGuid.clear();
                m_expectingReplayUntil.reset();
            }
        }
        gameWasRunning = gameRunning;

        std::unique_lock lock(m_mutex);
        m_cv.wait_for(lock, m_scanInterval, [this] { return !m_running.load(); });
    }
}

void ReplayUploader::WorkerState::UploadLoop(std::stop_token stopToken) {
    Http::CurlHttpClient client;
    const auto subscription = WatchConfig();
    bool published = false;
    while (m_running.load()) {
        const auto revision = Config::Revision();
        if (!m_uploadTaskForTests && !Config::ReadFlag(&ConfigData::auto_upload_replays)) {
            published = false;
            std::unique_lock lock(m_mutex);
            m_cv.wait(lock, [&] { return !m_running.load() || Config::Revision() != revision; });
            continue;
        }
        try {
            if (m_uploadTaskForTests) {
                m_uploadTaskForTests();
            } else {
                if (!published) {
                    PublishUploadState();
                    published = true;
                }
                ProcessPendingUploads(client, stopToken);
            }
        } catch (const std::exception& e) {
            std::cout << "[ReplayUploader] Upload loop error: " << e.what() << "\n";
        }

        std::unique_lock<std::mutex> lock(m_mutex);
        m_cv.wait_for(lock, std::chrono::milliseconds(1000), [this]() { return !m_running.load(); });
    }
}
