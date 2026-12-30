#pragma once

#include "core/state/MatchSaveSnapshot.hpp"
#include "database/sqlite/Connection.hpp"
#include "network/telemetry/TelemetryManager.hpp"
#include <deque>
#include <functional>
#include <variant>

namespace database {
    struct PendingMatchWrite {
        struct Capture {
            MatchSaveSnapshot snapshot;
            std::optional<SessionBackfillContext> backfill;
            TelemetryManager::MatchAttribution attribution;
        };
        struct Decision {
            int64_t matchId;
            std::string account;
            bool won;
            std::function<void()> committed;
        };
        struct Recap {
            SessionRecap session;
            std::optional<SessionBackfillContext> backfill;
            bool update;
        };
        using Ratings = std::vector<MatchRatingWrite>;

        std::variant<Capture, Ratings, Decision, Recap> data;
        bool journaled = false;

        void AppendToJournal(sqlite::Connection& db);
        static void Acknowledge(sqlite::Connection& db);
        static std::deque<PendingMatchWrite> Restore(sqlite::Connection& db);
    };
}
