#include <benchmark/benchmark.h>
#include "network/telemetry/TelemetryEvents.hpp"

static void BM_ParseUpdateState(benchmark::State& state) {
    // Simulated Rocket League state update JSON line
    std::string line = R"({
        "Event": "UpdateState",
        "Data": {
            "Game": {
                "Arena": "stadium_p",
                "bReplay": false,
                "bSpectator": false,
                "Teams": [
                    {"TeamNum": 0, "Score": 3},
                    {"TeamNum": 1, "Score": 2}
                ]
            },
            "Players": [
                {
                    "PrimaryId": "steam|123456789",
                    "Name": "Player1",
                    "TeamNum": 0,
                    "Boost": 100
                },
                {
                    "PrimaryId": "epic|987654321",
                    "Name": "Player2",
                    "TeamNum": 1,
                    "Boost": 50
                }
            ]
        }
    })";

    for (auto _ : state) {
        benchmark::DoNotOptimize(TelemetryEvents::ParseWireLine(line));
    }
}
BENCHMARK(BM_ParseUpdateState)->Unit(benchmark::kMicrosecond);

static void BM_ParseStatFeed(benchmark::State& state) {

    std::string line = R"({
        "Event": "StatfeedEvent",
        "Data": {
            "EventName": "Save",
            "Player": {
                "PrimaryId": "steam|123456789",
                "Name": "Player1"
            }
        }
    })";

    for (auto _ : state) {
        benchmark::DoNotOptimize(TelemetryEvents::ParseWireLine(line));
    }
}
BENCHMARK(BM_ParseStatFeed)->Unit(benchmark::kMicrosecond);
