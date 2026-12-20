#pragma once

#include <map>
#include <string>

struct RankBenchmark {
    enum class State { None,
                       Loading,
                       Ready,
                       Collecting,
                       NeedsSharing,
                       Error };
    struct Percentiles {
        double p5 = 0, p10 = 0, p25 = 0, p50 = 0, p75 = 0, p90 = 0, p95 = 0;
    };
    State state = State::None;
    int playlist = -1;
    std::string rankGroup;
    std::map<std::string, Percentiles, std::less<>> metrics;
    // The API reports a bucket total, not a count for each optional metric.
    int matches = 0;
};
