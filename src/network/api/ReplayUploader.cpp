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
#include "database/sqlite/SqliteError.hpp"
#include "core/game/ReplayBoost.hpp"
#include "network/telemetry/TelemetryManager.hpp"
#include <nlohmann/json.hpp>
#include <iostream>
#include <chrono>
#include <thread>
#include <algorithm>
#include <string_view>
#include <random>
#include "network/http/CurlHttpClient.hpp"
#include <windows.h>
#include <filesystem>
#include <vector>
#include <optional>
#include <span>
#include <unordered_map>

namespace fs = std::filesystem;

static constexpr int kAnalysisBatch = 10;
static constexpr auto kAnalysisRetryDelay = std::chrono::seconds(30);
// RL can write the replay before the match save reaches the database.
static constexpr auto kAnalysisMatchWait = std::chrono::minutes(10);

namespace {
    bool AutoUploadEnabled() {
        return Config::ReadFlag(&ConfigData::auto_upload_replays) && Config::ReadFlag(&ConfigData::ballchasing_upload_notice_accepted);
    }

    fs::path ReplayPath(const std::string& utf8) {
        try {
            return fs::path(std::u8string_view(reinterpret_cast<const char8_t*>(utf8.data()), utf8.size()));
        } catch (const fs::filesystem_error&) {
            return {};
        }
    }

    std::string Utf8Path(const fs::path& path) {
        const auto text = path.u8string();
        return {reinterpret_cast<const char*>(text.data()), text.size()};
    }

    struct ReplayFile {
        using Handle = std::unique_ptr<void, decltype(&CloseHandle)>;
        Handle file{nullptr, CloseHandle};
        std::unique_ptr<void, decltype(&UnmapViewOfFile)> view{nullptr, UnmapViewOfFile};
        std::span<const unsigned char> bytes;
        bool missing = false;
        bool empty = false;

        ReplayFile(const fs::path& path, const std::vector<fs::path>& directories) {
            // Imported history can contain paths from another PC, including network shares.
            if (std::find(directories.begin(), directories.end(), path.parent_path()) == directories.end() ||
                _wcsicmp(path.extension().c_str(), L".replay") != 0 || path.native().find(L'\0') != std::wstring::npos) {
                missing = true;
                return;
            }
            const auto handle = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                                            FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
            if (handle == INVALID_HANDLE_VALUE) {
                const auto error = GetLastError();
                missing = error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND;
                return;
            }
            file.reset(handle);
            FILE_ATTRIBUTE_TAG_INFO attributes{};
            if (!GetFileInformationByHandleEx(handle, FileAttributeTagInfo, &attributes, sizeof(attributes))) return;
            if ((attributes.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) && IsReparseTagNameSurrogate(attributes.ReparseTag)) {
                missing = true;
                return;
            }
            LARGE_INTEGER size{};
            if (!GetFileSizeEx(handle, &size)) return;
            if (size.QuadPart == 0) {
                empty = true;
                return;
            }
            const Handle mapping(CreateFileMappingW(handle, nullptr, PAGE_READONLY, 0, 0, nullptr), CloseHandle);
            if (!mapping) return;
            view.reset(MapViewOfFile(mapping.get(), FILE_MAP_READ, 0, 0, 0));
            if (view) bytes = {static_cast<const unsigned char*>(view.get()), static_cast<size_t>(size.QuadPart)};
        }
    };
}

static bool WrittenWithin(const fs::path& path, std::chrono::minutes window) {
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

    if (!ctx.isAttributed || !ctx.hasMatchRecord || ctx.isResultPending) {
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
    Config::RevisionSubscription WatchConfig();
    void CheckAndSaveReplay(std::chrono::steady_clock::time_point now);
    // Reports a save key that Rocket League ignored.
    void CheckReplayWasSaved(std::chrono::steady_clock::time_point now);
    const std::vector<fs::path>& ReplayDirectories();
    void ScanReplayDirectories(bool initialScan, bool uploadEnabled);
    void ProcessPendingUploads(Http::IHttpClient& client, std::stop_token stopToken);
    void UploadReplayRecord(const ReplayUploadRecord& rec, std::span<const unsigned char> bytes, const ConfigData& conf,
                            uint64_t revision, Http::IHttpClient& client, std::stop_token stopToken);
    // One full parse per call and never mid-match.
    bool AnalyzeSavedReplays(std::chrono::steady_clock::time_point now);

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
    struct SaveCheck {
        std::string guid;
        int key = 0;
        fs::file_time_type pressedAt;
        std::optional<std::chrono::steady_clock::time_point> endedAt;
    };
    std::optional<SaveCheck> m_saveCheck;
    std::once_flag m_directoryInit;
    std::vector<fs::path> m_directories;
    int64_t m_analysisBeforeId = 0;
    struct AnalysisRetry {
        std::chrono::steady_clock::time_point after;
        int parseFailures = 0;
    };
    std::unordered_map<int64_t, AnalysisRetry> m_analysisRetries;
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

void ReplayUploader::AnalyzeSavedReplaysForTests(std::chrono::steady_clock::time_point now) {
    m_state->m_running = true;
    m_state->AnalyzeSavedReplays(now);
    m_state->m_running = false;
}

void ReplayUploader::SaveReplayTickForTests(std::chrono::steady_clock::time_point now) {
    m_state->CheckAndSaveReplay(now);
    m_state->CheckReplayWasSaved(now);
}

void ReplayUploader::SetReplayDirectoryForTests(const std::string& directory) {
    m_state->m_directories = {ReplayPath(directory)};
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

const std::vector<fs::path>& ReplayUploader::WorkerState::ReplayDirectories() {
    std::call_once(m_directoryInit, [&] {
        if (!m_directories.empty()) return;
        const auto base = ReplayPath(Storage::GetRocketLeagueTAGameDirectory());
        if (!base.empty()) m_directories = {base / L"Demos", base / L"DemosEpic"};
    });
    return m_directories;
}

void ReplayUploader::WorkerState::CheckAndSaveReplay(std::chrono::steady_clock::time_point now) {
    if (!m_live) return;
    const ConfigData conf = Config::Read();

    const auto liveSnap = m_live->GetSnapshot();
    const bool inMatch = liveSnap->inMatch;
    const int myTeam = liveSnap->myTeam;
    const auto& guid = liveSnap->matchGuid;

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
    const auto pressedAt = fs::file_time_type::clock::now();
    const bool saved = m_saveReplayKeyForTests
                           ? m_saveReplayKeyForTests(conf.key_save_replay, 1500)
                           : ::SimulateSaveReplayKeyPress(conf.key_save_replay, 1500);
    if (!saved) {
        return;
    }
    m_lastSavedGuid = guid;
    m_pendingSaveGuid.clear();
    if (!m_saveCheck) m_saveCheck = SaveCheck{guid, conf.key_save_replay, pressedAt, {}};
    std::cout << "[ReplayUploader] Executed Save Replay keystroke (VK: " << conf.key_save_replay
              << ") for match " << PrivacyLog::Sensitive(guid, "match GUID") << "\n";
}

void ReplayUploader::WorkerState::CheckReplayWasSaved(std::chrono::steady_clock::time_point now) {
    if (!m_saveCheck || !m_live || !m_status || !m_db) return;
    const auto live = m_live->GetSnapshot();
    if (!m_saveCheck->endedAt) {
        if (live->inMatch && live->matchGuid == m_saveCheck->guid) return;
        m_saveCheck->endedAt = now;
    }
    if (now - *m_saveCheck->endedAt < kSavedReplayWait) return;
    const auto check = *std::exchange(m_saveCheck, std::nullopt);

    bool readable = false;
    for (const auto& dir : ReplayDirectories()) {
        std::error_code ec;
        readable = readable || fs::is_directory(dir.parent_path(), ec);
        for (auto it = fs::directory_iterator(dir, ec); !ec && it != fs::directory_iterator(); it.increment(ec)) {
            std::error_code fileError;
            if (_wcsicmp(it->path().extension().c_str(), L".replay") != 0) continue;
            if (const auto written = it->last_write_time(fileError); fileError || written < check.pressedAt) continue;
            m_status->replaySaveMissedKey.store(0);
            return;
        }
    }
    // A match left early has no result, and Rocket League saves no replay for it.
    const auto match = m_db->QueryMatchReplayInfo(check.guid);
    if (!readable || !match || !match->win) return;
    m_status->replaySaveMissedKey.store(check.key);
    std::cout << "[ReplayUploader] Rocket League saved no replay after the Save Replay keystroke\n";
}

void ReplayUploader::WorkerState::ScanReplayDirectories(bool initialScan, bool uploadEnabled) {
    if (m_scanForTests) {
        m_scanForTests(initialScan);
        return;
    }
    if (!m_db) return;
    const bool enqueue = !initialScan && uploadEnabled;
    for (const auto& dir : ReplayDirectories()) {
        std::error_code ec;
        for (auto it = fs::directory_iterator(dir, ec); it != fs::directory_iterator(); it.increment(ec)) {
            if (ec || !m_running.load()) break;
            if (_wcsicmp(it->path().extension().c_str(), L".replay") != 0 || !it->is_regular_file(ec) || it->is_symlink(ec)) continue;
            const auto path = Utf8Path(it->path());
            if (!initialScan && m_db->GetReplayUploadByPath(path)) continue;
            if (!AutoUploadEnabled() && (enqueue || !Config::ReadFlag(&ConfigData::analyze_saved_replays))) return;
            m_db->RecordDiscoveredReplay(path, Utf8Path(it->path().filename()), "", enqueue ? "pending" : "skipped",
                                         enqueue ? "" : initialScan ? "Existing replay"
                                                                    : "Auto-upload disabled");
        }
    }
}

bool ReplayUploader::WorkerState::AnalyzeSavedReplays(std::chrono::steady_clock::time_point now) {
    if (!m_db || !Config::ReadFlag(&ConfigData::analyze_saved_replays)) return false;
    if (m_live && m_live->GetSnapshot()->inMatch) return true;
    const auto targets = m_db->ListReplaysNeedingAnalysis(kReplayAnalysisVersion, kAnalysisBatch, m_analysisBeforeId);
    const bool hadCursor = m_analysisBeforeId != 0;
    m_analysisBeforeId = 0;
    for (const auto& target : targets) {
        if (!m_running.load() || !Config::ReadFlag(&ConfigData::analyze_saved_replays)) return false;
        if (m_live && m_live->GetSnapshot()->inMatch) return true;
        if (const auto it = m_analysisRetries.find(target.id); it != m_analysisRetries.end() && now < it->second.after) continue;
        const auto retry = [&] { m_analysisRetries[target.id].after = now + kAnalysisRetryDelay; };
        const auto finish = [&](const std::string& matchGuid = {}) {
            if (m_db->MarkReplayAnalyzed(target.id, kReplayAnalysisVersion, matchGuid))
                m_analysisRetries.erase(target.id);
            else
                retry();
        };
        const auto path = ReplayPath(target.filePath);
        const ReplayFile file(path, ReplayDirectories());
        if (file.missing || (file.empty && !WrittenWithin(path, kAnalysisMatchWait))) {
            finish();
            continue;
        }
        if (file.bytes.empty()) {
            retry();
            continue;
        }
        std::string error;
        const auto guid = ReadReplayMatchGuid(file.bytes, error);
        if (!guid || guid->empty()) {
            if (!guid && WrittenWithin(path, kAnalysisMatchWait))
                retry();
            else
                finish();
            continue;
        }
        try {
            if (!m_db->HasMatchAnalytics(*guid)) {
                if (WrittenWithin(path, kAnalysisMatchWait))
                    retry();
                else
                    finish(*guid);
                continue;
            }
        } catch (const database::sqlite::SqliteError& e) {
            std::cerr << "[ReplayUploader] Could not look up match analytics: " << e.what() << "\n";
            retry();
            continue;
        }
        if (m_live && m_live->GetSnapshot()->inMatch) return true;
        if (const auto report = AnalyzeReplayBoost(file.bytes, error)) {
            if (!m_running.load() || !Config::ReadFlag(&ConfigData::analyze_saved_replays)) return false;
            if (!m_db->ApplyReplayBoost(*report)) {
                retry();
                return true;
            }
        } else {
            std::cout << "[ReplayUploader] Could not analyze replay " << PrivacyLog::Sensitive(target.filePath, "replay path")
                      << ": " << error << "\n";
            // A complete header can precede the last network frames on disk.
            if (++m_analysisRetries[target.id].parseFailures < 3) {
                retry();
                return true;
            }
        }
        finish(*guid);
        return true;
    }
    // A page of locked files or late match saves must not hide older replays.
    if (targets.size() == kAnalysisBatch) m_analysisBeforeId = targets.back().id;
    return hadCursor || m_analysisBeforeId != 0 || !m_analysisRetries.empty();
}

void ReplayUploader::WorkerState::ProcessPendingUploads(Http::IHttpClient& client, std::stop_token stopToken) {
    if (!m_db) return;
    const auto revision = Config::Revision();
    const auto conf = Config::Read();
    if (!conf.auto_upload_replays || !conf.ballchasing_upload_notice_accepted || conf.ballchasing_token.empty()) return;
    if (m_status && m_status->ballchasingTokenRejected.load()) return;

    auto pending = m_db->GetPendingReplayUploads(5);
    for (auto& rec : pending) {
        if (stopToken.stop_requested() || Config::Revision() != revision ||
            (m_status && m_status->ballchasingTokenRejected.load())) break;

        const auto defer = [&](const char* reason) {
            const auto now = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
            const auto age = now - rec.createdAt;
            const int delay = age > 1800 ? 3600 : age > 60 ? 30
                                                           : 5;
            m_db->UpdateReplayUploadState(rec.id, "pending", rec.attempts, now + delay, 0, reason);
        };
        const ReplayFile file(ReplayPath(rec.filePath), ReplayDirectories());
        if (file.missing) {
            m_db->UpdateReplayUploadState(rec.id, "failed", rec.attempts, 0, 0, "Replay file no longer exists");
            continue;
        }
        if (file.bytes.empty()) {
            defer("Waiting for replay file");
            continue;
        }
        std::string error;
        auto guid = ReadReplayMatchGuid(file.bytes, error);
        const bool validHeader = guid.has_value();
        auto match = guid && !guid->empty() ? m_db->QueryMatchReplayInfo(*guid) : std::nullopt;
        auto verified = match ? std::move(match->matchGuid) : std::move(guid).value_or("");
        if (rec.matchGuid != verified) {
            if (!m_db->SetReplayMatchGuid(rec.id, verified)) continue;
            rec.matchGuid = std::move(verified);
        }
        if (!validHeader) {
            defer("Waiting for replay header");
            continue;
        }

        ReplayFilterContext ctx;
        ctx.filterRankedOnly = conf.ballchasing_filter_ranked_only;
        ctx.filterWinsOnly = conf.ballchasing_filter_wins_only;
        ctx.isAttributed = !rec.matchGuid.empty();
        ctx.hasMatchRecord = match.has_value();
        if (match) {
            ctx.isRanked = match->ranked.value_or(false);
            ctx.isWin = match->win.value_or(false);
            ctx.isResultPending = !match->win || (ctx.filterRankedOnly && !match->ranked);
        }
        if (stopToken.stop_requested() || Config::Revision() != revision) break;
        const auto decision = EvaluateReplayFilter(ctx);
        if (decision == ReplayFilterResult::WaitForMatchResult) {
            defer(ctx.isAttributed ? "Waiting for match result" : "Waiting for replay match ID");
        } else if (decision == ReplayFilterResult::Skip) {
            m_db->UpdateReplayUploadState(rec.id, "skipped", rec.attempts, 0, 0, "Filtered out by upload settings");
        } else if (m_db->SetReplayUploading(rec.id)) {
            UploadReplayRecord(rec, file.bytes, conf, revision, client, stopToken);
        }
    }
    if (!pending.empty() && m_running.load()) PublishUploadState();
}

void ReplayUploader::WorkerState::UploadReplayRecord(const ReplayUploadRecord& rec, std::span<const unsigned char> bytes,
                                                     const ConfigData& conf, uint64_t revision, Http::IHttpClient& client, std::stop_token stopToken) {
    Http::HttpRequest request;
    request.url = "https://ballchasing.com/api/v2/upload?visibility=" + NormalizeVisibility(conf.ballchasing_visibility);
    request.headers.emplace_back("Authorization: " + conf.ballchasing_token);
    request.multipartFile = bytes;
    request.multipartFileName = "replay.replay";
    request.timeout = std::chrono::seconds(60);
    request.lowSpeedLimit = 1000;
    request.lowSpeedTime = 10;
    request.nativeCa = true;
    request.httpsOnly = true;
    request.followLocation = false;
    request.maxResponseBytes = 1024 * 1024;
    request.shouldAbort = [stopToken, &conf, revision]() mutable {
        if (stopToken.stop_requested()) return true;
        const auto latest = Config::Revision();
        if (latest == revision) return false;
        const auto current = Config::Read();
        if (!current.auto_upload_replays || !current.ballchasing_upload_notice_accepted ||
            current.ballchasing_token != conf.ballchasing_token || current.ballchasing_visibility != conf.ballchasing_visibility ||
            current.ballchasing_filter_ranked_only != conf.ballchasing_filter_ranked_only ||
            current.ballchasing_filter_wins_only != conf.ballchasing_filter_wins_only) return true;
        revision = latest;
        return false;
    };

    const auto response = client.Request(request);
    if (ShutdownJoin::Clock::now() >= m_deadline.load()) return;
    if (response.cancelled) {
        m_db->UpdateReplayUploadState(rec.id, "pending", rec.attempts, 0, 0, "Upload interrupted");
        return;
    }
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
    bool gameWasRunning = false;
    bool uploadWasEnabled = false;
    bool analysisPending = false;
    bool analysisWasEnabled = false;
    while (m_running.load()) {
        const auto revision = Config::Revision();
        const bool analyze = Config::ReadFlag(&ConfigData::analyze_saved_replays);
        const bool upload = AutoUploadEnabled();
        const bool save = Config::ReadFlag(&ConfigData::auto_save_replays);
        if (!analyze) {
            analysisWasEnabled = false;
            analysisPending = false;
            m_analysisBeforeId = 0;
            m_analysisRetries.clear();
        }
        if (!save) {
            m_pendingSaveGuid.clear();
            m_saveCheck.reset();
        }
        if (!upload) uploadWasEnabled = false;
        if (!analyze && !upload && !save) {
            gameWasRunning = false;
            std::unique_lock lock(m_mutex);
            m_cv.wait(lock, [&] { return !m_running.load() || Config::Revision() != revision; });
            continue;
        }

        const bool gameRunning = m_gameRunning();
        try {
            if (save && gameRunning) {
                const auto now = std::chrono::steady_clock::now();
                CheckAndSaveReplay(now);
                CheckReplayWasSaved(now);
            }
            if ((analyze || upload) && (gameRunning || gameWasRunning || (analyze && !analysisWasEnabled))) {
                const bool initialScan = upload ? !uploadWasEnabled : !analysisWasEnabled;
                ScanReplayDirectories(initialScan, upload);
                uploadWasEnabled = upload && gameRunning;
                analysisWasEnabled = analyze;
                analysisPending = analyze;
            }
            if (!m_running.load()) return;
            if (analysisPending) analysisPending = AnalyzeSavedReplays(std::chrono::steady_clock::now());
            if (upload && (gameRunning || gameWasRunning)) PublishUploadState();
        } catch (const std::exception& e) {
            std::cout << "[ReplayUploader] Worker loop error: " << e.what() << "\n";
        }
        if (!gameRunning) {
            m_pendingSaveGuid.clear();
            m_saveCheck.reset();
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
        if (!m_uploadTaskForTests && !AutoUploadEnabled()) {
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
