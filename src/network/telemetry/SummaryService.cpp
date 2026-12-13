#include "network/telemetry/SummaryService.hpp"

#include "core/config/Config.hpp"
#include "core/pro/EntitlementService.hpp"
#include "core/state/MatchSaveSnapshot.hpp"
#include "network/api/AccountClient.hpp"
#include "network/api/RemoteConfig.hpp"
#include "network/omninet/OmniNet.hpp"
#include "network/streaming/StreamingServer.hpp"
#include "network/telemetry/MatchSummary.hpp"
#include "utils/ShutdownJoin.hpp"

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <ctime>
#include <deque>
#include <fstream>
#include <iostream>
#include <mutex>

namespace {
    constexpr int64_t kMinBackoff = 60;
    constexpr int64_t kMaxBackoff = 1800;
    constexpr int64_t kDisabledRetry = 3600;
    constexpr int64_t kErrorRetry = 1800;

    struct Queued {
        int64_t at = 0;
        nlohmann::json summary;
    };

    SummaryService::Percentiles ParsePercentiles(const nlohmann::json& j) {
        SummaryService::Percentiles p;
        p.p5 = j.value("p5", 0.0);
        p.p10 = j.value("p10", 0.0);
        p.p25 = j.value("p25", 0.0);
        p.p50 = j.value("p50", 0.0);
        p.p75 = j.value("p75", 0.0);
        p.p90 = j.value("p90", 0.0);
        p.p95 = j.value("p95", 0.0);
        return p;
    }
}

struct SummaryService::State {
    std::filesystem::path file;
    std::shared_ptr<AccountClient> account;
    std::shared_ptr<EntitlementService> entitlements;
    std::function<int64_t()> clock = [] { return static_cast<int64_t>(std::time(nullptr)); };
    mutable std::mutex mutex;
    std::condition_variable cv;
    std::atomic<bool> stop{false};
    bool wake = false;

    std::deque<Queued> queue;
    std::map<int, std::deque<nlohmann::json>> recent;
    int bucketPlaylist = -1;
    std::string bucketRank;
    int64_t nextUpload = 0, backoff = 0;
    int64_t nextBenchmark = 0;
    std::string benchmarkKey;
    Benchmarks benchmarks;

    void Load() {
        std::ifstream in(file, std::ios::binary);
        if (!in) return;
        const auto j = nlohmann::json::parse(in, nullptr, false);
        if (!j.is_object()) return;
        for (const auto& q : j.value("queue", nlohmann::json::array()))
            if (q.is_object() && q.contains("m") && q["m"].is_object()) queue.push_back({q.value("at", int64_t{0}), q["m"]});
        if (const auto it = j.find("recent"); it != j.end() && it->is_object()) {
            for (const auto& [key, list] : it->items())
                if (list.is_array())
                    for (const auto& s : list)
                        recent[std::atoi(key.c_str())].push_back(s);
        }
        bucketPlaylist = j.value("bucket_playlist", -1);
        bucketRank = j.value("bucket_rank", std::string{});
    }

    void SaveLocked() const {
        nlohmann::json j;
        j["queue"] = nlohmann::json::array();
        for (const auto& q : queue)
            j["queue"].push_back({{"at", q.at}, {"m", q.summary}});
        j["recent"] = nlohmann::json::object();
        for (const auto& [playlist, list] : recent)
            j["recent"][std::to_string(playlist)] = nlohmann::json(std::vector<nlohmann::json>(list.begin(), list.end()));
        j["bucket_playlist"] = bucketPlaylist;
        j["bucket_rank"] = bucketRank;
        std::error_code ec;
        std::filesystem::create_directories(file.parent_path(), ec);
        const auto tmp = file.string() + ".tmp";
        {
            std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
            if (!out) return;
            out << j.dump();
        }
        std::filesystem::rename(tmp, file, ec);
        if (ec) std::cerr << "[Summaries] Could not save the summary queue: " << ec.message() << "\n";
    }

    void Upload(const ConfigData& config, int64_t now) {
        std::vector<nlohmann::json> batch;
        {
            std::lock_guard lock(mutex);
            if (queue.empty() || now < nextUpload) return;
            for (size_t i = 0; i < queue.size() && batch.size() < kBatch; ++i)
                batch.push_back(queue[i].summary);
        }
        OmniNet::Request request;
        request.op = OmniNet::Op::Summaries;
        request.payload = nlohmann::json{{"v", 1}, {"install", config.optin_install_id}, {"matches", batch}}.dump();
        request.shouldAbort = [this] { return stop.load(); };
        const auto response = OmniNet::Send(request);
        std::lock_guard lock(mutex);
        if (response.transportError != 0 || response.status == 429 || response.status >= 500) {
            backoff = std::clamp(backoff * 2, kMinBackoff, kMaxBackoff);
            nextUpload = now + std::max<int64_t>(backoff, response.retryAfterSeconds);
            return;
        }
        if (response.status == 404) {
            nextUpload = now + kDisabledRetry;
            return;
        }
        // 200 stores the batch; 400 and 413 mean the batch itself is unusable, so retrying can't help.
        queue.erase(queue.begin(), queue.begin() + static_cast<std::ptrdiff_t>(std::min(batch.size(), queue.size())));
        backoff = 0;
        if (response.status == 200 && benchmarks.state == Benchmarks::State::NeedsSharing) nextBenchmark = 0;
        SaveLocked();
    }

    void FetchBenchmarks(const ConfigData& config, int64_t now) {
        const bool pro = entitlements && entitlements->Snapshot().IsPro();
        int playlist;
        std::string rank;
        {
            std::lock_guard lock(mutex);
            playlist = bucketPlaylist;
            rank = bucketRank;
            benchmarks.playlist = playlist;
            benchmarks.rankGroup = rank;
            if (playlist < 0) {
                benchmarks.state = Benchmarks::State::None;
                return;
            }
            if (!pro && !config.optin_summaries) {
                benchmarks.state = Benchmarks::State::NeedsSharing;
                benchmarks.metrics.clear();
                return;
            }
            const auto key = std::to_string(playlist) + "|" + rank + "|" + (pro ? "pro" : "free");
            if (key == benchmarkKey && now < nextBenchmark) return;
            benchmarkKey = key;
            if (benchmarks.state != Benchmarks::State::Ready) benchmarks.state = Benchmarks::State::Loading;
        }
        OmniNet::Request request;
        request.op = OmniNet::Op::Benchmarks;
        request.query["playlist"] = std::to_string(playlist);
        request.query["rank_group"] = rank;
        if (config.optin_summaries && config.optin_install_id.size() == 32) request.query["install"] = config.optin_install_id;
        request.shouldAbort = [this] { return stop.load(); };
        OmniNet::Response response;
        if (account && account->IsSignedIn(config)) {
            const auto auth = account->SendAuthenticated(request, AccountClient::AuthenticatedRequestPolicy::Benchmarks);
            response = auth.missingCredentials || auth.signedOut ? OmniNet::Send(request) : auth.response;
        } else {
            response = OmniNet::Send(request);
        }
        std::lock_guard lock(mutex);
        nextBenchmark = now + kBenchmarkTtlSeconds;
        if (response.transportError == 0 && response.status == 200) {
            const auto j = nlohmann::json::parse(response.body, nullptr, false);
            benchmarks.metrics.clear();
            if (j.is_object() && j.value("published", false) && j.contains("metrics") && j["metrics"].is_object()) {
                for (const auto& [key, value] : j["metrics"].items())
                    if (value.is_object()) benchmarks.metrics[key] = ParsePercentiles(value);
            }
            benchmarks.state = benchmarks.metrics.empty() ? Benchmarks::State::Collecting : Benchmarks::State::Ready;
        } else if (response.status == 403) {
            benchmarks.state = Benchmarks::State::NeedsSharing;
            nextBenchmark = now + kMinBackoff * 10;
        } else if (response.status == 404) {
            benchmarks.state = Benchmarks::State::None;
            nextBenchmark = now + kDisabledRetry;
        } else {
            benchmarks.state = Benchmarks::State::Error;
            nextBenchmark = now + kErrorRetry;
        }
    }

    void Tick(int64_t now) {
        auto config = Config::Read();
        {
            std::lock_guard lock(mutex);
            bool dirty = false;
            if (!config.optin_summaries && !queue.empty()) {
                queue.clear();
                dirty = true;
            }
            while (!queue.empty() && queue.front().at < now - kMaxAgeSeconds) {
                queue.pop_front();
                dirty = true;
            }
            if (dirty) SaveLocked();
        }
        if (config.optin_summaries && config.optin_install_id.size() != 32) {
            const auto id = Streaming::GenerateToken().substr(0, 32);
            if (id.size() != 32) return;
            Config::Update([&](ConfigData& c) {
                if (c.optin_install_id.size() != 32) c.optin_install_id = id;
            });
            config = Config::Read();
        }
        if (!OmniNet::Available()) return;
        if (config.optin_summaries) Upload(config, now);
        FetchBenchmarks(config, now);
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

SummaryService::SummaryService(std::filesystem::path storeFile, std::shared_ptr<AccountClient> account, std::shared_ptr<EntitlementService> entitlements,
                               std::shared_ptr<RemoteConfig> remoteConfig)
    : m_state(std::make_shared<State>()), m_remoteConfig(std::move(remoteConfig)) {
    m_state->file = std::move(storeFile);
    m_state->account = std::move(account);
    m_state->entitlements = std::move(entitlements);
    m_state->Load();
}

SummaryService::~SummaryService() {
    Stop();
}

void SummaryService::Start() {
    if (m_thread.joinable() || m_detached) return;
    {
        std::lock_guard lock(m_state->mutex);
        m_state->stop = false;
        m_state->wake = true;
    }
    m_thread = std::jthread([state = m_state] { state->Run(); });
}

void SummaryService::Stop() {
    {
        std::lock_guard lock(m_state->mutex);
        m_state->stop = true;
    }
    m_state->cv.notify_all();
    if (!ShutdownJoin::JoinUntil(m_thread, ShutdownJoin::Deadline(), "Summaries")) m_detached = true;
}

void SummaryService::OnMatchSaved(const MatchSaveSnapshot& match) {
    auto summary = MatchSummary::Build(match);
    if (!summary) return;
    const bool optedIn = Config::ReadFlag(&ConfigData::optin_summaries);
    {
        std::lock_guard lock(m_state->mutex);
        const int playlist = (*summary)["playlist"].get<int>();
        auto& list = m_state->recent[playlist];
        list.push_back(*summary);
        while (list.size() > kRecent)
            list.pop_front();
        m_state->bucketPlaylist = playlist;
        m_state->bucketRank = (*summary)["rank_group"].get<std::string>();
        if (optedIn) {
            m_state->queue.push_back({m_state->clock(), std::move(*summary)});
            while (m_state->queue.size() > kMaxQueue)
                m_state->queue.pop_front();
        }
        m_state->SaveLocked();
        m_state->wake = true;
    }
    m_state->cv.notify_all();
}

bool SummaryService::AcceptingShares() const {
    return m_remoteConfig && m_remoteConfig->SummariesEnabled();
}

SummaryService::Benchmarks SummaryService::Snapshot() const {
    std::lock_guard lock(m_state->mutex);
    auto out = m_state->benchmarks;
    if (const auto it = m_state->recent.find(m_state->bucketPlaylist); it != m_state->recent.end())
        out.yours = Averages(std::vector<nlohmann::json>(it->second.begin(), it->second.end()));
    return out;
}

size_t SummaryService::PendingForTesting() const {
    std::lock_guard lock(m_state->mutex);
    return m_state->queue.size();
}

void SummaryService::TickForTesting(int64_t nowUnix) {
    m_state->Tick(nowUnix);
}

void SummaryService::SetClockForTesting(std::function<int64_t()> clock) {
    std::lock_guard lock(m_state->mutex);
    m_state->clock = std::move(clock);
}

std::map<std::string, double> SummaryService::Averages(const std::vector<nlohmann::json>& summaries) {
    std::map<std::string, std::pair<double, int>> sums;
    double kickoffs = 0, possessionWon = 0, firstTouchWon = 0;
    for (const auto& s : summaries) {
        for (const auto& [key, value] : s.items()) {
            if (key == "mid" || key == "playlist" || key == "rank_group" || key == "result") continue;
            if (value.is_number()) {
                auto& [sum, n] = sums[key];
                sum += value.get<double>();
                ++n;
            } else if (value.is_array()) {
                for (size_t i = 0; i < value.size(); ++i)
                    if (value[i].is_number()) {
                        auto& [sum, n] = sums[key + "_" + std::to_string(i)];
                        sum += value[i].get<double>();
                        ++n;
                    }
            }
        }
        if (s.contains("kickoffs")) {
            kickoffs += s.value("kickoffs", 0.0);
            possessionWon += s.value("kickoff_possession_won", 0.0);
            firstTouchWon += s.value("kickoff_first_touch_won", 0.0);
        }
    }
    std::map<std::string, double> out;
    for (const auto& [key, sn] : sums)
        out[key] = sn.first / sn.second;
    if (kickoffs > 0) {
        out["kickoff_possession_won_rate"] = possessionWon / kickoffs;
        out["kickoff_first_touch_won_rate"] = firstTouchWon / kickoffs;
    }
    return out;
}
