#pragma once

#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include "network/streaming/StreamingServer.hpp"

#include "core/config/StatsApiConfig.hpp"
#include "core/state/SessionTypes.hpp"

struct UiStatus {
    enum InputView : unsigned { OverlayHeldView = 1,
                                GraphView = 2 };
    std::atomic<unsigned> inputView{0};
    std::atomic<bool> inputCaptureActive{false};
    std::atomic<int> lastControllerButtonPressed{-1};
    std::atomic<int> lastRawControllerButtonPressed{-1};

    std::atomic<bool> updateChecked{false};
    std::atomic<bool> autoUpdateRequested{false};
    std::atomic<bool> updateAvailable{false};
    std::atomic<bool> updateDownloadFailed{false};
    mutable std::mutex updateMutex;
    std::string updateAvailableVersion;

    mutable std::mutex statsApiMutex;
    StatsApiConfig::CheckResult statsApiResult;
    std::atomic<bool> statsApiChecked{false};
    bool statsApiAutoRepairAttempted = false;
    std::atomic<StatsApiConfig::Connection> statsApiConnection{StatsApiConfig::Connection::Disconnected};
    std::atomic<int64_t> statsApiLastEventUnix{0};

    std::atomic<int> streamingServerState{0};
    mutable std::mutex streamingMutex;
    Streaming::ServerOptions streamingActiveOptions;

    std::atomic<bool> ballchasingTokenRejected{false};
    mutable std::mutex replayUploadMutex;
    ReplayUploadStatus replayUploadStatus;
    std::string lastBallchasingMatchGuid;
    std::string lastBallchasingUrl;
    std::atomic<uint64_t> replayUploadVersion{0};
    // The save-replay key that was pressed when Rocket League last saved nothing; 0 once a save works.
    std::atomic<int> replaySaveMissedKey{0};
};
