#pragma once

#include "core/accounts/TrackedAccounts.hpp"

#include <functional>
#include <string>
#include <vector>

class IPlayerSearch {
  public:
    struct Match {
        TrackedAccounts::Identity identity;
        std::string displayName;
    };

    struct Result {
        std::vector<Match> players;
        std::string error;
    };

    virtual ~IPlayerSearch() = default;
    virtual Result Search(TrackedAccounts::Platform platform, const std::string& name,
                          const std::function<bool()>& shouldAbort) = 0;
};
