#pragma once

#include "core/game/RankBenchmark.hpp"

#include <nlohmann/json.hpp>

#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

class AccountClient;
class EntitlementService;
class RemoteConfig;
struct CarTelemetry;
struct MatchSaveSnapshot;

// Keeps recent opt-in match summaries, uploads them when the player opted in, and fetches rank benchmarks.
class SummaryService {
  public:
    struct Benchmarks : RankBenchmark {
        std::map<std::string, double> yours;
        std::map<std::string, int> samples;
    };

    static constexpr size_t kMaxQueue = 500;
    static constexpr size_t kBatch = 50;
    static constexpr size_t kRecent = 20;
    static constexpr int64_t kMaxAgeSeconds = 7 * 86400;
    static constexpr int64_t kReplayWaitSeconds = 10 * 60;
    static constexpr int64_t kBenchmarkTtlSeconds = 12 * 3600;

    SummaryService(std::filesystem::path storeFile, std::shared_ptr<AccountClient> account, std::shared_ptr<EntitlementService> entitlements,
                   std::shared_ptr<RemoteConfig> remoteConfig);
    ~SummaryService();
    void Start();
    void Stop();

    [[nodiscard]] bool ClearMatchHistory();
    void OnMatchSaved(const MatchSaveSnapshot& match);
    void OnReplayAnalyzed(std::string_view matchGuid, std::string_view primaryId, const CarTelemetry* localCar);
    enum class PromptEvent { Displayed,
                             Accepted,
                             Declined };
    void RecordPrompt(PromptEvent event);
    // The server currently accepts shared summaries, so asking players to share makes sense.
    bool AcceptingShares() const;
    // Only this player's games in their latest measured playlist and rank group.
    Benchmarks Snapshot(std::string_view primaryId) const;
    // Selects the target for background refresh and returns its current snapshot.
    std::shared_ptr<const RankBenchmark> RequestTarget(int playlist, std::string rankGroup);
    uint64_t TargetRevision() const;
    size_t PendingForTesting() const;
    // Runs one worker pass synchronously.
    void TickForTesting(int64_t nowUnix);
    void SetClockForTesting(std::function<int64_t()> clock);

    static std::map<std::string, double> Averages(const std::vector<nlohmann::json>& summaries, std::map<std::string, int>* samples = nullptr);

  private:
    struct State;
    std::shared_ptr<State> m_state;
    std::shared_ptr<RemoteConfig> m_remoteConfig;
    std::jthread m_thread;
    bool m_detached = false;
};
