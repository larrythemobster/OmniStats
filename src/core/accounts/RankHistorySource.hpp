#pragma once

#include "core/accounts/TrackedAccounts.hpp"

#include <functional>
#include <map>
#include <optional>
#include <string>
#include <vector>

// Rank history kept outside this PC. Fetch blocks, so call it from a worker thread.
class IRankHistorySource {
  public:
    using Histories = std::map<std::string, TrackedAccounts::RankHistoryByPlaylist>;

    static constexpr size_t kMaxAccounts = 5;

    virtual ~IRankHistorySource() = default;
    virtual bool Available() const = 0;
    // Returns nullopt when the history could not be read. Accounts without history are left out.
    virtual std::optional<Histories> Fetch(const std::vector<std::string>& primaryIds,
                                           const std::function<bool()>& shouldAbort) = 0;
};
