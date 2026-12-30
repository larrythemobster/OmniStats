#pragma once

#include <chrono>
#include <filesystem>
#include <stop_token>
#include <string>

// Plays a moment of a saved replay in Rocket League through the Stats API's WebSocket commands.
namespace ReplayWatcher {
    struct Target {
        std::filesystem::path file;
        std::string matchGuid;
        // The player the camera follows.
        std::string primaryId;
        int frame = 0;
    };

    enum class Result { Playing,
                        Unreachable,
                        InMatch,
                        NotOpened,
                        SeekFailed,
                        CameraFailed,
                        ResumeFailed,
                        Cancelled };

    struct Timing {
        std::chrono::milliseconds load{20000};
        std::chrono::milliseconds step{1500};
    };

    // Blocks until the replay plays or a step times out. Run on a background task.
    Result Watch(const Target& target, const std::string& host, int port, std::stop_token stop, const Timing& timing = {});
}
