#pragma once
#include <string>

namespace GamemodeUtils {
    std::string InferFromPlayerCount(int playerCount);
    bool IsTrackedCompetitiveMode(const std::string& mode);
    bool IsSessionBreakdownMode(const std::string& mode);
}
