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
namespace Http {
    class IHttpClient;
}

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
    bool quotaLimited = false;
    std::string cooldownReason;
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

std::string ReplayDestinationFingerprint(const std::string& token);

inline constexpr auto kSaveReplayDelay = std::chrono::seconds(3);
// Rocket League writes the file when the match ends, usually within 15 seconds.
inline constexpr auto kSavedReplayWait = std::chrono::seconds(60);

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
    struct WorkerState;
    void SetTasksForTests(std::function<void()> upload, std::function<bool(int, int)> saveKey);
    void ProcessPendingUploadsForTests(Http::IHttpClient& client);
    void ScanReplayDirectoriesForTests(bool initialScan);
    void AnalyzeSavedReplaysForTests(std::chrono::steady_clock::time_point now);
    void SaveReplayTickForTests(std::chrono::steady_clock::time_point now);
    void SetReplayDirectoryForTests(const std::string& directory);
    void SetScanForTests(std::function<bool()> gameRunning, std::function<void(bool)> scan,
                         std::chrono::milliseconds scanInterval);

    friend class ReplayUploaderTestAccess;

    std::shared_ptr<WorkerState> m_state;
    std::jthread m_worker;
    std::jthread m_uploadWorker;
    bool m_detached = false;
};
