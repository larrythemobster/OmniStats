#pragma once

#include <chrono>
#include <variant>

#include "core/effects/SideEffects.hpp"
#include "network/telemetry/TelemetryEvents.hpp"

struct SessionTimestamp {
    std::chrono::steady_clock::time_point steady;
    std::chrono::system_clock::time_point wall;

    static SessionTimestamp Now() {
        return {std::chrono::steady_clock::now(), std::chrono::system_clock::now()};
    }
};

struct TelemetryDisconnected {
    bool resetSession = false;
    bool closeIfInactive = false;
    bool showRecap = false;
};

struct SessionMessage {
    using Payload = std::variant<TelemetryEvents::TelemetryEvent, DestroyedMatchConfirmed, TelemetryDisconnected>;

    Payload payload;
    SessionTimestamp postedAt;
};
