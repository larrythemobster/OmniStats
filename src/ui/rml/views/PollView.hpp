#pragma once

#include "network/api/PollService.hpp"

#include <cstdint>
#include <optional>
#include <string>

struct PollPrompt {
    enum class Stage { Asking,
                       Sending,
                       Failed,
                       Done };
    Poll poll;
    PollAnswer answer;
    Stage stage = Stage::Asking;
    std::optional<PollVoteOutcome> outcome;
};

namespace PollView {
    bool AnswerReady(const Poll& poll, const PollAnswer& answer);
    // Single choice replaces the selection; multi choice toggles within max_choices.
    void Choose(const Poll& poll, PollAnswer& answer, const std::string& optionId);
    std::string ClosesIn(int64_t endsAt, int64_t now);
    std::string Render(const PollPrompt& prompt, int64_t now);
}
