#pragma once
#include <string>
#include <thread>
#include <atomic>
#include <mutex>
#include <memory>
#include <chrono>
#include <vector>
#include <condition_variable>
#include <functional>
#include <optional>

class LiveMatchStore;
struct UiStatus;
class DatabaseManager;
class TelemetryManager;

enum class ReplayFilterResult {
    Upload,
    Skip,
    WaitForMatchResult
};

struct ReplayFilterContext {
    bool filterRankedOnly = false;
    bool filterWinsOnly = false;
    bool isAttributed = false;
    bool hasMatchRecord = false;
    bool isRanked = false;
    bool isWin = false;
    bool isResultPending = false;
};

struct ReplayUploadResponseDecision {
    std::string newState; // done, duplicate, failed, pending
    int nextAttemptDelaySeconds = 0;
    bool tokenInvalid = false;
    std::string ballchasingId;
    std::string ballchasingUrl;
    std::string errorMessage;
};

ReplayUploadResponseDecision EvaluateUploadResponse(
    long httpStatus,
    const std::string& responseBody,
    int currentAttempts,
    int maxAttempts = 5,
    int retryAfterHeaderSeconds = -1,
    int jitterSeconds = 0);

ReplayFilterResult EvaluateReplayFilter(const ReplayFilterContext& ctx);

inline constexpr auto kSaveReplayDelay = std::chrono::seconds(3);

class ReplayUploader {
  public:
    ReplayUploader(std::shared_ptr<const LiveMatchStore> live = nullptr,
                   std::shared_ptr<UiStatus> status = nullptr,
                   std::shared_ptr<DatabaseManager> db = nullptr,
                   std::shared_ptr<TelemetryManager> telemetry = nullptr);
    ~ReplayUploader();

    void Start();
    void Stop();

  private:
    void WorkerLoop();
    void UploadLoop();
    void PublishUploadState();
    bool IsFileReady(const std::string& path);
    void CheckAndSaveReplay();
    void ScanReplayDirectories(const std::vector<std::string>& targetDirs, bool initialScan);
    void ProcessPendingUploads();
    void UploadReplayRecord(int64_t id, const std::string& path, const std::string& matchGuid, int currentAttempts);

    friend class ReplayUploaderTestAccess;

    std::jthread m_worker;
    std::jthread m_uploadWorker;
    std::atomic<bool> m_running{false};
    std::mutex m_mutex;
    std::condition_variable m_cv;
    std::function<void()> m_uploadTaskForTests;
    std::function<bool(int, int)> m_saveReplayKeyForTests;

    std::shared_ptr<const LiveMatchStore> m_live;
    std::shared_ptr<UiStatus> m_status;
    std::shared_ptr<DatabaseManager> m_db;

    std::shared_ptr<TelemetryManager> m_telemetry;
    std::string m_lastSavedGuid;
    std::string m_pendingSaveGuid;
    std::chrono::steady_clock::time_point m_pendingSaveSince{};

    std::string m_expectingReplayGuid;
    std::optional<std::chrono::steady_clock::time_point> m_expectingReplayUntil;
};
