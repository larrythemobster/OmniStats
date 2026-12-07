#include "core/game/GamemodeUtils.hpp"
#include "core/game/PlaylistMetadata.hpp"

namespace GamemodeUtils {

    std::string InferFromPlayerCount(int playerCount) {
        if (playerCount <= 0) return "Unknown";
        if (playerCount <= 2) return "1v1";
        if (playerCount <= 4) return "2v2";
        if (playerCount <= 6) return "3v3";
        return "Unknown";
    }

    bool IsTrackedCompetitiveMode(const std::string& mode) {
        return PlaylistMetadata::IsRankedMode(mode) || mode == "t";
    }

    bool IsSessionBreakdownMode(const std::string& mode) {
        return IsTrackedCompetitiveMode(mode) || mode == "casual";
    }

} // namespace GamemodeUtils
