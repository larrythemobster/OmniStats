#include "ui/rml/views/PollView.hpp"

#include "ui/rml/controller/RmlUiHelpers.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>

using namespace RmlUiDetail;

namespace PollView {

    bool AnswerReady(const Poll& poll, const PollAnswer& answer) {
        if (poll.kind == Poll::Kind::Scale) return answer.scale >= 1 && answer.scale <= 5;
        const int limit = poll.kind == Poll::Kind::Multi ? poll.maxChoices : 1;
        return !answer.choices.empty() && static_cast<int>(answer.choices.size()) <= limit;
    }

    void Choose(const Poll& poll, PollAnswer& answer, const std::string& optionId) {
        const bool known = std::any_of(poll.options.begin(), poll.options.end(), [&](const PollOption& o) { return o.id == optionId; });
        if (!known) return;
        if (poll.kind != Poll::Kind::Multi) {
            answer.choices = {optionId};
            return;
        }
        const auto it = std::find(answer.choices.begin(), answer.choices.end(), optionId);
        if (it != answer.choices.end())
            answer.choices.erase(it);
        else if (static_cast<int>(answer.choices.size()) < poll.maxChoices)
            answer.choices.push_back(optionId);
    }

    std::string ClosesIn(int64_t endsAt, int64_t now) {
        const int64_t left = endsAt - now;
        if (left <= 0) return "Closed";
        if (left < 3600) return "Closes soon";
        if (left < 86400) {
            const int64_t hours = (left + 3599) / 3600;
            return "Closes in " + std::to_string(hours) + (hours == 1 ? " hour" : " hours");
        }
        const int64_t days = (left + 86399) / 86400;
        return "Closes in " + std::to_string(days) + (days == 1 ? " day" : " days");
    }

    namespace {
        std::string Lower(std::string text) {
            if (!text.empty() && text[0] >= 'A' && text[0] <= 'Z') text[0] = static_cast<char>(text[0] - 'A' + 'a');
            return text;
        }

        std::string Head(const std::string& note, bool thanks) {
            return "<div class='row poll-head'><span class='poll-tag'>POLL</span><span class='" + std::string(thanks ? "poll-thanks" : "poll-meta") + "'>" +
                   Escape(note) + "</span><div class='grow'></div>" + Button("poll-close", "\xC3\x97", "ghost poll-x") + "</div>";
        }

        std::string Question(const Poll& poll) {
            std::string html = "<div class='poll-question'>" + Escape(poll.question) + "</div>";
            if (!poll.description.empty()) html += "<div class='poll-desc'>" + Escape(poll.description) + "</div>";
            return html;
        }

        std::string Options(const PollPrompt& prompt) {
            const auto& poll = prompt.poll;
            std::string html;
            if (poll.kind == Poll::Kind::Scale) {
                html += "<div class='row poll-scale'>";
                for (int value = 1; value <= 5; ++value) {
                    const std::string v = std::to_string(value);
                    html += "<div class='poll-scale-btn" + std::string(prompt.answer.scale == value ? " selected" : "") +
                            "' data-action='poll-scale' data-value='" + v + "'>" + v + "</div>";
                }
                html += "</div><div class='row poll-scale-ends'><span class='grow'>" + Escape(poll.scaleMinLabel) + "</span><span>" +
                        Escape(poll.scaleMaxLabel) + "</span></div>";
                return html;
            }
            const char* mark = poll.kind == Poll::Kind::Multi ? "poll-check" : "poll-radio";
            for (const auto& option : poll.options) {
                const bool selected = std::find(prompt.answer.choices.begin(), prompt.answer.choices.end(), option.id) != prompt.answer.choices.end();
                html += "<div class='row poll-option" + std::string(selected ? " selected" : "") + "' data-action='poll-choice' data-value='" +
                        Escape(option.id) + "'><div class='" + mark + "'></div><span class='grow'>" + Escape(option.label) + "</span></div>";
            }
            return html;
        }

        std::string Percent(double value) {
            return std::to_string(static_cast<int>(std::lround(value))) + "%";
        }

        const char* ResultPolicy(Poll::Results mode) {
            if (mode == Poll::Results::Hidden) return "<div class='poll-note'>Only staff can see the results.</div>";
            if (mode == Poll::Results::AfterClose)
                return "<div class='poll-note'>No in-app results. With at least 10 responses, staff may share totals on Discord after the poll closes.</div>";
            return "<div class='poll-note'>With at least 10 responses, voters see totals when they vote. Staff may share those totals on Discord after the poll closes.</div>";
        }

        std::string Results(const PollPrompt& prompt, int64_t now) {
            const auto& poll = prompt.poll;
            const auto& outcome = *prompt.outcome;
            std::string html;
            const auto& results = *outcome.results;
            const std::string closes = Lower(ClosesIn(poll.endsAt, now));
            const std::string responses = std::to_string(results.total) + (results.total == 1 ? " dashboard response" : " dashboard responses");
            html += "<div class='poll-desc'>" + Escape(responses + " \xC2\xB7 " + closes) + "</div>";
            if (!results.enough || results.total < 10) {
                html += "<div class='poll-note'>A breakdown needs at least 10 responses. This view won't refresh.</div>";
                return html;
            }
            if (poll.kind == Poll::Kind::Multi) html += "<div class='poll-desc'>Each response could include multiple choices.</div>";
            for (const auto& option : results.options) {
                std::string label = option.id;
                for (const auto& o : poll.options)
                    if (o.id == option.id) label = o.label;
                const bool mine = poll.kind == Poll::Kind::Scale
                                      ? option.id == std::to_string(prompt.answer.scale)
                                      : std::find(prompt.answer.choices.begin(), prompt.answer.choices.end(), option.id) != prompt.answer.choices.end();
                const std::string width = std::to_string(std::clamp(option.percent, 0.0, 100.0));
                html += "<div class='poll-result" + std::string(mine ? " mine" : "") + "'><div class='row'><span class='grow'>" + Escape(label) +
                        (mine ? "<span class='poll-yours'> \xC2\xB7 your vote</span>" : "") + "</span><span class='poll-pct'>" +
                        Percent(option.percent) + "</span></div><div class='poll-bar'><div class='poll-bar-fill' style='width: " + width +
                        "%;'></div></div></div>";
            }
            if (results.average) {
                char average[16];
                std::snprintf(average, sizeof average, "%.1f", *results.average);
                html += "<div class='poll-note'>Average " + std::string(average) + " out of 5. 1 = " + Escape(poll.scaleMinLabel) +
                        ", 5 = " + Escape(poll.scaleMaxLabel) + ".</div>";
            }
            return html;
        }

        std::string Done(const PollPrompt& prompt, int64_t now) {
            const auto& outcome = *prompt.outcome;
            std::string html;
            switch (outcome.status) {
            case PollVoteOutcome::Status::Voted:
                html += Head("Thanks for voting", true) + Question(prompt.poll);
                if (prompt.poll.results != Poll::Results::AfterVote)
                    html += ResultPolicy(prompt.poll.results);
                else if (outcome.results)
                    html += Results(prompt, now);
                else
                    html += "<div class='poll-note'>Your vote counted. Results aren't available right now.</div>";
                break;
            case PollVoteOutcome::Status::AlreadyVoted:
                html += Head("Poll", false) + Question(prompt.poll) + "<div class='poll-note'>You already voted in this poll.</div>";
                break;
            case PollVoteOutcome::Status::Closed:
                html += Head("Closed", false) + Question(prompt.poll) + "<div class='poll-note'>This poll has closed.</div>";
                break;
            case PollVoteOutcome::Status::Failed:
                break;
            }
            return html + "<div class='row poll-actions'>" + Button("poll-close", "Close", "") + "</div>";
        }
    }

    std::string Render(const PollPrompt& prompt, int64_t now) {
        const auto& poll = prompt.poll;
        std::string html = "<div class='prompt-backdrop'><div class='card prompt-card poll-card' data-poll-id='" + Escape(poll.id) + "'>";
        if (prompt.stage == PollPrompt::Stage::Done && prompt.outcome) return html + Done(prompt, now) + "</div></div>";

        html += Head(ClosesIn(poll.endsAt, now), false) + Question(poll) + Options(prompt);
        if (poll.allowComment) {
            html += "<div class='poll-comment-label'>Optional comment for staff only</div><textarea class='poll-comment' data-setting='poll_comment' maxlength='" +
                    std::to_string(PollService::kMaxCommentChars) + "' rows='2' cols='40'>" + Escape(prompt.answer.comment) + "</textarea>";
        }
        const bool sending = prompt.stage == PollPrompt::Stage::Sending;
        html += sending ? "<div class='poll-note'>Sending your vote. This can take a few seconds.</div>" : ResultPolicy(poll.results);
        if (prompt.stage == PollPrompt::Stage::Failed) html += "<div class='poll-error'>Couldn't send your vote. Check your connection and try again.</div>";
        const bool ready = AnswerReady(poll, prompt.answer);
        const char* label = sending ? "Sending..." : prompt.stage == PollPrompt::Stage::Failed ? "Try again"
                                                                                               : "Vote";
        html += "<div class='row poll-actions'>" + Button("poll-vote", label, "primary", sending || !ready) +
                Button("poll-skip", "Skip", "ghost", sending) + "<div class='grow'></div>";
        if (poll.kind == Poll::Kind::Multi) {
            html += "<span class='poll-meta'>" + std::to_string(prompt.answer.choices.size()) + " of " + std::to_string(poll.maxChoices) +
                    " selected</span>";
        }
        return html + "</div></div></div>";
    }
}
