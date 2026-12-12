#pragma once

#include <cstdint>
#include <optional>
#include <string>

struct EntitlementSnapshot {
    enum class State { Unknown,
                       SignedOut,
                       Inactive,
                       Active,
                       Error };
    State state = State::Unknown;
    std::string status, source, plan;
    std::optional<int64_t> expiresAtUnix;
    bool cancelAtPeriodEnd = false;
    bool offerEnabled = false;
    int64_t checkedAtUnix = 0;
    bool IsPro() const {
        return state == State::Active;
    }
};
