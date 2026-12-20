#include "network/api/PollService.hpp"

#include "core/config/Config.hpp"
#include "network/api/AccountClient.hpp"
#include "network/api/RemoteConfig.hpp"
#include "network/omninet/OmniNet.hpp"
#include "network/streaming/StreamingServer.hpp"
#include "utils/ShutdownJoin.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <condition_variable>
#include <ctime>
#include <deque>
#include <mutex>
#include <unordered_set>

namespace {
    constexpr int64_t kRetrySeconds = 5 * 60;

    bool ValidId(std::string_view id, size_t maxLength) {
        if (id.empty() || id.size() > maxLength) return false;
        return std::all_of(id.begin(), id.end(), [](char c) { return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-'; });
    }

    std::string NonEmptyString(const nlohmann::json& json, const char* key) {
        const auto it = json.find(key);
        return it != json.end() && it->is_string() ? it->get<std::string>() : std::string{};
    }

    std::string JoinSeen(const std::deque<std::string>& ids) {
        std::string out;
        for (const auto& id : ids) {
            if (!out.empty()) out += ',';
            out += id;
        }
        return out;
    }
}

struct PollService::State {
    std::shared_ptr<AccountClient> account;
    std::function<int64_t()> clock = [] { return static_cast<int64_t>(std::time(nullptr)); };
    mutable std::mutex mutex;
    std::condition_variable cv;
    bool stop = false;
    bool wake = false;
    bool refreshRequested = true;
    int64_t nextFetch = 0;

    std::vector<Poll> pending;
    std::deque<std::string> seenOrder;
    std::unordered_set<std::string> seen;
    std::deque<std::string> seenToSend;
    std::optional<std::pair<std::string, PollAnswer>> vote;
    std::optional<PollVoteOutcome> outcome;

    void LoadSeen() {
        for (auto& id : SplitSeen(Config::Read().seen_poll_ids)) {
            if (seen.insert(id).second) seenOrder.push_back(std::move(id));
        }
    }

    std::string InstallId() {
        std::string id = Config::Read().poll_install_id;
        if (id.size() == 32) return id;
        const auto generated = Streaming::GenerateToken().substr(0, 32);
        if (generated.size() != 32) return {};
        Config::Update([&](ConfigData& c) {
            if (c.poll_install_id.size() != 32) c.poll_install_id = generated;
        });
        return Config::Read().poll_install_id;
    }

    // Signed-in players vote as their account, so a poll stays answered across PCs.
    OmniNet::Response Send(OmniNet::Request request) {
        request.timeoutSeconds = 10;
        if (account) {
            auto auth = account->SendAuthenticated(request, AccountClient::AuthenticatedRequestPolicy::Polls);
            if (!auth.missingCredentials && !auth.signedOut) return auth.response;
        }
        return OmniNet::Send(request);
    }

    void FetchPending(const std::string& install, int64_t now) {
        OmniNet::Request request;
        request.op = OmniNet::Op::PollsPending;
        request.query["install"] = install;
        const auto response = Send(std::move(request));
        std::lock_guard lock(mutex);
        if (response.transportError != 0 || response.status != 200) {
            nextFetch = now + kRetrySeconds;
            return;
        }
        pending = ParsePending(response.body);
        nextFetch = now + kRefreshSeconds;
    }

    void SendSeen(const std::string& install) {
        while (true) {
            std::string id;
            {
                std::lock_guard lock(mutex);
                if (stop || seenToSend.empty()) return;
                id = seenToSend.front();
            }
            OmniNet::Request request;
            request.op = OmniNet::Op::PollSeen;
            request.payload = nlohmann::json{{"install", install}, {"poll_id", id}}.dump();
            const auto response = Send(std::move(request));
            // Network failures retry later; any server answer, even an error, settles this id.
            if (response.transportError != 0 || response.status == 429 || response.status >= 500) return;
            std::lock_guard lock(mutex);
            if (!seenToSend.empty() && seenToSend.front() == id) seenToSend.pop_front();
        }
    }

    void SendVote(const std::string& install) {
        std::pair<std::string, PollAnswer> job;
        {
            std::lock_guard lock(mutex);
            if (!vote) return;
            job = *vote;
        }
        nlohmann::json body{{"install", install}, {"poll_id", job.first}};
        const auto poll = [&]() -> std::optional<Poll> {
            std::lock_guard lock(mutex);
            for (const auto& p : pending)
                if (p.id == job.first) return p;
            return std::nullopt;
        }();
        if (poll && poll->kind == Poll::Kind::Scale)
            body["scale"] = job.second.scale;
        else
            body["choices"] = job.second.choices;
        if (!job.second.comment.empty()) body["comment"] = job.second.comment;

        OmniNet::Request request;
        request.op = OmniNet::Op::PollVote;
        request.payload = body.dump();
        const auto response = Send(std::move(request));

        PollVoteOutcome result;
        result.pollId = job.first;
        if (response.transportError == 0 && response.status == 200) {
            result.status = PollVoteOutcome::Status::Voted;
            const auto json = nlohmann::json::parse(response.body, nullptr, false);
            if (json.is_object() && json.contains("results")) result.results = ParseResults(json["results"]);
        } else if (response.transportError == 0 && response.status == 409) {
            result.status = PollVoteOutcome::Status::AlreadyVoted;
        } else if (response.transportError == 0 && response.status == 404) {
            result.status = PollVoteOutcome::Status::Closed;
        }
        std::lock_guard lock(mutex);
        if (vote && vote->first == job.first) vote.reset();
        if (result.status != PollVoteOutcome::Status::Failed)
            pending.erase(std::remove_if(pending.begin(), pending.end(), [&](const Poll& p) { return p.id == job.first; }), pending.end());
        outcome = std::move(result);
    }

    void Tick(int64_t now) {
        if (!OmniNet::Available()) return;
        bool fetch;
        {
            std::lock_guard lock(mutex);
            fetch = refreshRequested || now >= nextFetch;
            refreshRequested = false;
        }
        const std::string install = InstallId();
        if (install.empty()) return;
        SendVote(install);
        SendSeen(install);
        if (fetch) FetchPending(install, now);
    }

    void Run() {
        while (true) {
            {
                std::unique_lock lock(mutex);
                cv.wait_for(lock, std::chrono::seconds(60), [this] { return stop || wake; });
                if (stop) return;
                wake = false;
            }
            Tick(clock());
        }
    }
};

PollService::PollService(std::shared_ptr<AccountClient> account) : m_state(std::make_shared<State>()) {
    m_state->account = std::move(account);
    m_state->LoadSeen();
}

PollService::~PollService() {
    Stop();
}

void PollService::Start() {
    if (m_thread.joinable() || m_detached) return;
    {
        std::lock_guard lock(m_state->mutex);
        m_state->stop = false;
        m_state->wake = true;
    }
    m_thread = std::jthread([state = m_state] { state->Run(); });
}

void PollService::Stop() {
    {
        std::lock_guard lock(m_state->mutex);
        m_state->stop = true;
    }
    m_state->cv.notify_all();
    if (!ShutdownJoin::JoinUntil(m_thread, ShutdownJoin::Deadline(), "Polls")) m_detached = true;
}

void PollService::Refresh() {
    {
        std::lock_guard lock(m_state->mutex);
        m_state->refreshRequested = true;
        m_state->wake = true;
    }
    m_state->cv.notify_one();
}

std::optional<Poll> PollService::Next() const {
    std::lock_guard lock(m_state->mutex);
    const int64_t now = m_state->clock();
    for (const auto& poll : m_state->pending)
        if (!m_state->seen.contains(poll.id) && poll.endsAt > now) return poll;
    return std::nullopt;
}

bool PollService::Seen(const std::string& pollId) const {
    std::lock_guard lock(m_state->mutex);
    return m_state->seen.contains(pollId);
}

void PollService::MarkSeen(const std::string& pollId) {
    std::string stored;
    {
        std::lock_guard lock(m_state->mutex);
        if (!m_state->seen.insert(pollId).second) return;
        m_state->seenOrder.push_back(pollId);
        while (m_state->seenOrder.size() > kMaxRememberedSeen) {
            m_state->seen.erase(m_state->seenOrder.front());
            m_state->seenOrder.pop_front();
        }
        stored = JoinSeen(m_state->seenOrder);
        m_state->seenToSend.push_back(pollId);
        m_state->wake = true;
    }
    Config::Update([&](ConfigData& c) { c.seen_poll_ids = stored; });
    m_state->cv.notify_one();
}

void PollService::Vote(const std::string& pollId, PollAnswer answer) {
    {
        std::lock_guard lock(m_state->mutex);
        m_state->vote = std::make_pair(pollId, std::move(answer));
        m_state->outcome.reset();
        m_state->wake = true;
    }
    m_state->cv.notify_one();
}

std::optional<PollVoteOutcome> PollService::TakeVoteOutcome() {
    std::lock_guard lock(m_state->mutex);
    auto out = std::move(m_state->outcome);
    m_state->outcome.reset();
    return out;
}

std::optional<Poll> PollService::ParsePoll(const nlohmann::json& json) {
    if (!json.is_object()) return std::nullopt;
    Poll poll;
    poll.id = NonEmptyString(json, "id");
    poll.question = NonEmptyString(json, "question");
    poll.description = NonEmptyString(json, "description");
    if (!ValidId(poll.id, 64) || poll.question.empty()) return std::nullopt;
    const auto kind = NonEmptyString(json, "kind");
    if (kind == "single")
        poll.kind = Poll::Kind::Single;
    else if (kind == "multi")
        poll.kind = Poll::Kind::Multi;
    else if (kind == "scale")
        poll.kind = Poll::Kind::Scale;
    else
        return std::nullopt;
    const auto results = NonEmptyString(json, "results");
    if (results == "after_vote")
        poll.results = Poll::Results::AfterVote;
    else if (results == "after_close")
        poll.results = Poll::Results::AfterClose;
    else if (results == "hidden")
        poll.results = Poll::Results::Hidden;
    else
        return std::nullopt;
    if (!RemoteConfig::ParseRfc3339Unix(NonEmptyString(json, "ends_at"), poll.endsAt)) return std::nullopt;
    poll.allowComment = json.value("allow_comment", false);

    if (poll.kind == Poll::Kind::Scale) {
        const auto it = json.find("scale");
        if (it == json.end() || !it->is_object()) return std::nullopt;
        poll.scaleMinLabel = NonEmptyString(*it, "min_label");
        poll.scaleMaxLabel = NonEmptyString(*it, "max_label");
        if (poll.scaleMinLabel.empty() || poll.scaleMaxLabel.empty()) return std::nullopt;
        return poll;
    }
    const auto options = json.find("options");
    if (options == json.end() || !options->is_array() || options->size() < 2 || options->size() > 8) return std::nullopt;
    for (const auto& item : *options) {
        if (!item.is_object()) return std::nullopt;
        PollOption option{NonEmptyString(item, "id"), NonEmptyString(item, "label")};
        if (!ValidId(option.id, 32) || option.label.empty()) return std::nullopt;
        for (const auto& existing : poll.options)
            if (existing.id == option.id) return std::nullopt;
        poll.options.push_back(std::move(option));
    }
    if (poll.kind == Poll::Kind::Multi) {
        const auto max = json.find("max_choices");
        if (max == json.end() || !max->is_number_integer()) return std::nullopt;
        poll.maxChoices = max->get<int>();
        if (poll.maxChoices < 1 || poll.maxChoices > static_cast<int>(poll.options.size())) return std::nullopt;
    }
    return poll;
}

std::vector<Poll> PollService::ParsePending(std::string_view body) {
    std::vector<Poll> polls;
    const auto json = nlohmann::json::parse(body, nullptr, false);
    if (!json.is_object() || !json.contains("polls") || !json["polls"].is_array()) return polls;
    for (const auto& item : json["polls"])
        if (auto poll = ParsePoll(item)) polls.push_back(std::move(*poll));
    return polls;
}

std::optional<PollResults> PollService::ParseResults(const nlohmann::json& json) {
    if (!json.is_object() || !json.contains("options") || !json["options"].is_array()) return std::nullopt;
    PollResults results;
    results.total = json.value("total", 0);
    results.enough = json.value("enough", false);
    for (const auto& item : json["options"]) {
        if (!item.is_object()) return std::nullopt;
        results.options.push_back({NonEmptyString(item, "id"), item.value("votes", 0), item.value("percent", 0.0)});
    }
    if (const auto it = json.find("average"); it != json.end() && it->is_number()) results.average = it->get<double>();
    RemoteConfig::ParseRfc3339Unix(NonEmptyString(json, "ends_at"), results.endsAt);
    return results;
}

std::vector<std::string> PollService::SplitSeen(std::string_view stored) {
    std::vector<std::string> ids;
    size_t start = 0;
    while (start <= stored.size()) {
        const size_t end = std::min(stored.find(',', start), stored.size());
        const auto id = stored.substr(start, end - start);
        if (ValidId(id, 64)) ids.emplace_back(id);
        start = end + 1;
    }
    return ids;
}

void PollService::TickForTesting(int64_t nowUnix) {
    m_state->Tick(nowUnix);
}

void PollService::SetClockForTesting(std::function<int64_t()> clock) {
    std::lock_guard lock(m_state->mutex);
    m_state->clock = std::move(clock);
}
