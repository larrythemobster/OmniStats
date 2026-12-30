#pragma once

#include <string>
#include <windows.h>

namespace UpdaterStatsApiRepair {

    // Return codes are intentionally stable because OmniStats maps them back to
    // user-facing StatsApiConfig::Status values.
    // 0 = success
    // 2 = missing or unrecognized Stats API INI (TAStatsAPI.ini or DefaultStatsAPI.ini)
    // 3 = backup/write preparation failed
    // 4 = read failed
    // 5 = write, verification or replacement failed
    inline constexpr int kPermissionDenied = 6;

    int FixConfigStrictHeadless(const std::string& filePath, int expectedPort, decltype(&::WriteFile) write = ::WriteFile);

} // namespace UpdaterStatsApiRepair
