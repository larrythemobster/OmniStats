#pragma once

#include <nlohmann/json_fwd.hpp>

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

class AccountClient;

struct PollOption {
    std::string id;
    std::string label;
};

struct Poll {
    enum class Kind { Single,
                      Multi,
                      Scale };
    enum class Results { AfterVote,
                         AfterClose,
                         Hidden };
    std::string id;
    std::string question;
    std::string description;
    Kind kind = Kind::Single;
    int maxChoices = 1;
    std::vector<PollOption> options;
    std::string scaleMinLabel;
    std::string scaleMaxLabel;
    bool allowComment = false;
    Results results = Results::AfterVote;
    int64_t endsAt = 0;
};

struct PollResults {
    struct Option {
        std::string id;
        int votes = 0;
        double percent = 0;
    };
    int total = 0;
    bool enough = false;
    std::vector<Option> options;
    std::optional<double> average;
    int64_t endsAt = 0;
};

struct PollAnswer {
    std::vector<std::string> choices;
    int scale = 0;
    std::string comment;
};

struct PollVoteOutcome {
    enum class Status { Voted,
                        AlreadyVoted,
                        Closed,
                        Failed };
    std::string pollId;
    Status status = Status::Failed;
    std::optional<PollResults> results;
};

// Fetches pending community polls, records which ones were shown, and submits votes.
// A poll id is shown at most once per install: seen ids persist locally before the server hears about them.
class PollService {
  public:
    static constexpr int64_t kRefreshSeconds = 15 * 60;
    static constexpr size_t kMaxRememberedSeen = 200;
    static constexpr int kMaxCommentChars = 280;

    explicit PollService(std::shared_ptr<AccountClient> account);
    ~PollService();
    void Start();
    void Stop();

    // Fetches pending polls on the next worker pass.
    void Refresh();
    // Oldest pending poll that this install has not been shown yet.
    std::optional<Poll> Next() const;
    void MarkSeen(const std::string& pollId);
    bool Seen(const std::string& pollId) const;
    void Vote(const std::string& pollId, PollAnswer answer);
    std::optional<PollVoteOutcome> TakeVoteOutcome();

    static std::optional<Poll> ParsePoll(const nlohmann::json& json);
    static std::vector<Poll> ParsePending(std::string_view body);
    static std::optional<PollResults> ParseResults(const nlohmann::json& json);
    static std::vector<std::string> SplitSeen(std::string_view stored);

    void TickForTesting(int64_t nowUnix);
    void SetClockForTesting(std::function<int64_t()> clock);

  private:
    struct State;
    std::shared_ptr<State> m_state;
    std::jthread m_thread;
    bool m_detached = false;
};
