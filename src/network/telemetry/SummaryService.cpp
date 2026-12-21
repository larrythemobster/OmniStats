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
#include "utils/Storage.hpp"

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <ctime>
#include <deque>
#include <fstream>
#include <iostream>
#include <mutex>
#include <unordered_set>

namespace {
    constexpr int64_t kMinBackoff = 60;
    constexpr int64_t kMaxBackoff = 1800;
    constexpr int64_t kDisabledRetry = 3600;
    constexpr int64_t kErrorRetry = 1800;

    bool ShareReplayStats() {
        return Config::ReadFlag(&ConfigData::analyze_saved_replays) &&
               (Config::ReadFlag(&ConfigData::auto_save_replays) ||
                (Config::ReadFlag(&ConfigData::auto_upload_replays) && Config::ReadFlag(&ConfigData::ballchasing_upload_notice_accepted)));
    }

    struct Queued {
        int64_t at = 0;
        nlohmann::json summary;
        bool waitForReplay = false;
    };

    struct PromptReport {
        int64_t at;
        std::string event;
        std::string nonce;
    };

    RankBenchmark::Percentiles ParsePercentiles(const nlohmann::json& j) {
        RankBenchmark::Percentiles p;
        p.p5 = j.value("p5", 0.0);
        p.p10 = j.value("p10", 0.0);
        p.p25 = j.value("p25", 0.0);
        p.p50 = j.value("p50", 0.0);
        p.p75 = j.value("p75", 0.0);
        p.p90 = j.value("p90", 0.0);
        p.p95 = j.value("p95", 0.0);
        return p;
    }

    struct TargetAccess {
        bool pro, sharing;
        std::string install, device;
        bool operator==(const TargetAccess&) const = default;
    };

    using TargetKey = std::pair<int, std::string>;
    struct TargetEntry {
        std::shared_ptr<const RankBenchmark> snapshot;
        int64_t nextFetch = 0;
    };

    int64_t ReadTarget(const OmniNet::Response& response, RankBenchmark& out) {
        using State = RankBenchmark::State;
        out.state = State::Error;
        if (response.transportError != 0) return kErrorRetry;
        if (response.status == 403) {
            out.state = State::NeedsSharing;
            return kMinBackoff * 10;
        }
        if (response.status == 404) return kDisabledRetry;
        if (response.status != 200) return kErrorRetry;
        const auto j = nlohmann::json::parse(response.body, nullptr, false);
        if (!j.is_object() || !j.contains("playlist") || j["playlist"] != out.playlist ||
            !j.contains("rank_group") || j["rank_group"] != out.rankGroup || !j.contains("published") || !j["published"].is_boolean())
            return kErrorRetry;
        if (!j["published"].get<bool>()) {
            out.state = State::Collecting;
            return SummaryService::kBenchmarkTtlSeconds;
        }
        if (!j.contains("matches") || !j["matches"].is_number_integer() || j["matches"] <= 0 ||
            !j.contains("metrics") || !j["metrics"].is_object())
            return kErrorRetry;
        out.matches = j["matches"].get<int>();
        for (const auto& [name, value] : j["metrics"].items()) {
            if (!value.is_object() || !value.contains("p25") || !value.contains("p50") || !value.contains("p75")) continue;
            if (std::ranges::any_of(value, [](const auto& v) { return !v.is_number(); })) continue;
            const auto p = ParsePercentiles(value);
            if (p.p25 <= p.p50 && p.p50 <= p.p75) out.metrics.emplace(name, p);
        }
        out.state = out.metrics.empty() ? State::Collecting : State::Ready;
        return SummaryService::kBenchmarkTtlSeconds;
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

    std::atomic<uint64_t> historyRevision{0};
    std::deque<Queued> queue;
    std::vector<PromptReport> prompts;
    bool promptDisplayed = false;
    bool storeDirty = false;
    int64_t nextPrompt = 0;
    std::map<int, std::deque<nlohmann::json>> recent;
    int bucketPlaylist = -1;
    std::string bucketRank;
    int64_t nextUpload = 0, backoff = 0;
    int64_t nextBenchmark = 0;
    std::string benchmarkKey;
    Benchmarks benchmarks;
    std::map<TargetKey, TargetEntry> targets;
    TargetKey target{-1, {}};
    TargetAccess targetAccess{};
    std::atomic<uint64_t> targetRevision{0};

    void Load() {
        std::ifstream in(file, std::ios::binary);
        if (!in) return;
        const auto j = nlohmann::json::parse(in, nullptr, false);
        if (!j.is_object()) return;
        promptDisplayed = j.value("prompt_displayed", false);
        for (const auto& item : j.value("prompt_events", nlohmann::json::array())) {
            if (!item.is_object()) continue;
            const auto event = item.value("event", "");
            const auto nonce = item.value("nonce", "");
            if ((event == "displayed" || event == "accepted" || event == "declined") &&
                nonce.size() == 32 && nonce.find_first_not_of("0123456789abcdef") == std::string::npos)
                prompts.push_back({item.value("at", int64_t{0}), event, nonce});
        }
        for (const auto& q : j.value("queue", nlohmann::json::array()))
            if (q.is_object() && q.contains("m") && q["m"].is_object() && q["m"].contains("mid") && q["m"]["mid"].is_string())
                queue.push_back({q.value("at", int64_t{0}), q["m"], q.value("wait_for_replay", false)});
        if (const auto it = j.find("recent"); it != j.end() && it->is_object()) {
            for (const auto& [key, list] : it->items())
                if (list.is_array())
                    for (const auto& s : list)
                        recent[std::atoi(key.c_str())].push_back(s);
        }
        bucketPlaylist = j.value("bucket_playlist", -1);
        bucketRank = j.value("bucket_rank", std::string{});
    }

    bool SaveLocked(bool clearHistory = false) {
        nlohmann::json j;
        j["prompt_displayed"] = promptDisplayed;
        for (const auto& report : prompts)
            j["prompt_events"].push_back({{"at", report.at}, {"event", report.event}, {"nonce", report.nonce}});
        if (!clearHistory) {
            j["queue"] = nlohmann::json::array();
            for (const auto& q : queue)
                j["queue"].push_back({{"at", q.at}, {"m", q.summary}, {"wait_for_replay", q.waitForReplay}});
            j["recent"] = nlohmann::json::object();
            for (const auto& [playlist, list] : recent)
                j["recent"][std::to_string(playlist)] = list;
            j["bucket_playlist"] = bucketPlaylist;
            j["bucket_rank"] = bucketRank;
        }
        std::error_code ec;
        std::filesystem::create_directories(file.parent_path(), ec);
        if (ec || !Storage::WriteFileAtomically(file, j.dump())) return false;
        storeDirty = false;
        return true;
    }

    void UploadPrompts(int64_t now) {
        std::unique_lock lock(mutex);
        while (!prompts.empty() && !stop && now >= nextPrompt) {
            if (storeDirty) SaveLocked();
            OmniNet::Request request;
            request.op = OmniNet::Op::SummaryPrompt;
            request.payload = nlohmann::json{{"event", prompts.front().event}, {"nonce", prompts.front().nonce}}.dump();
            request.shouldAbort = [this] { return stop.load(); };
            lock.unlock();
            const auto response = OmniNet::Send(request);
            lock.lock();
            if (response.transportError != 0 || response.status == 429 || response.status >= 500 || response.status == 404) {
                nextPrompt = now + std::max<int64_t>(response.status == 404 ? kDisabledRetry : kMinBackoff, response.retryAfterSeconds);
                return;
            }
            prompts.erase(prompts.begin());
            SaveLocked();
        }
    }

    void Upload(const ConfigData& config, int64_t now) {
        std::vector<nlohmann::json> batch;
        uint64_t revision;
        {
            std::lock_guard lock(mutex);
            if (queue.empty() || now < nextUpload) return;
            revision = historyRevision.load();
            for (const auto& q : queue) {
                if (q.waitForReplay && config.analyze_saved_replays &&
                    (config.auto_save_replays || (config.auto_upload_replays && config.ballchasing_upload_notice_accepted)) &&
                    q.at > now - kReplayWaitSeconds)
                    continue;
                batch.push_back(q.summary);
                if (batch.size() == kBatch) break;
            }
            if (batch.empty()) return;
        }
        OmniNet::Request request;
        request.op = OmniNet::Op::Summaries;
        request.payload = nlohmann::json{{"v", 1}, {"install", config.optin_install_id}, {"matches", batch}}.dump();
        request.shouldAbort = [this, revision] { return stop.load() || historyRevision.load() != revision; };
        if (request.shouldAbort()) return;
        const auto response = OmniNet::Send(request);
        std::lock_guard lock(mutex);
        if (historyRevision.load() != revision) return;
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
        std::unordered_set<std::string_view> sent;
        for (const auto& match : batch)
            sent.insert(match.at("mid").get_ref<const std::string&>());
        std::erase_if(queue, [&](const Queued& q) { return sent.contains(q.summary.at("mid").get_ref<const std::string&>()); });
        backoff = 0;
        if (response.status == 200) {
            if (benchmarks.state == Benchmarks::State::NeedsSharing) nextBenchmark = 0;
            for (auto& [key, entry] : targets)
                if (entry.snapshot->state == RankBenchmark::State::NeedsSharing) entry.nextFetch = 0;
        }
        SaveLocked();
    }

    OmniNet::Response Download(const ConfigData& config, int playlist, const std::string& rank) {
        OmniNet::Request request;
        request.op = OmniNet::Op::Benchmarks;
        request.query["playlist"] = std::to_string(playlist);
        request.query["rank_group"] = rank;
        if (config.optin_summaries && config.optin_install_id.size() == 32) request.query["install"] = config.optin_install_id;
        request.shouldAbort = [this] { return stop.load(); };
        if (account && account->IsSignedIn(config)) {
            auto auth = account->SendAuthenticated(request, AccountClient::AuthenticatedRequestPolicy::Benchmarks);
            if (!auth.missingCredentials && !auth.signedOut) return std::move(auth.response);
        }
        return OmniNet::Send(request);
    }

    TargetAccess Access(const ConfigData& config) const {
        return {entitlements && entitlements->Snapshot().IsPro(), config.optin_summaries,
                config.optin_install_id, config.account_device_public_id};
    }

    TargetEntry& SelectTargetLocked(const TargetKey& key, const TargetAccess& access) {
        if (targetAccess != access) {
            targets.clear();
            targetAccess = access;
        }
        auto& entry = targets[key];
        if (!entry.snapshot) {
            auto snapshot = std::make_shared<RankBenchmark>();
            snapshot->playlist = key.first;
            snapshot->rankGroup = key.second;
            snapshot->state = access.pro || access.sharing ? RankBenchmark::State::Loading : RankBenchmark::State::NeedsSharing;
            entry.snapshot = std::move(snapshot);
        }
        return entry;
    }

    void FetchTarget(const ConfigData& config, int64_t now) {
        const auto access = Access(config);
        std::unique_lock lock(mutex);
        if (target.first < 0 || stop) return;
        const auto key = target;
        const bool changed = access != targetAccess;
        auto& entry = SelectTargetLocked(key, access);
        if (!access.pro && !access.sharing) {
            if (changed) ++targetRevision;
            return;
        }
        if (now < entry.nextFetch) return;
        lock.unlock();
        auto snapshot = std::make_shared<RankBenchmark>();
        snapshot->playlist = key.first;
        snapshot->rankGroup = key.second;
        const auto response = OmniNet::Available() ? Download(config, key.first, key.second) : OmniNet::Response{};
        const auto delay = std::max<int64_t>(ReadTarget(response, *snapshot), response.retryAfterSeconds);
        lock.lock();
        if (access != targetAccess || stop) return;
        targets[key] = {std::move(snapshot), now + delay};
        if (key == target) ++targetRevision;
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
        const auto response = Download(config, playlist, rank);
        std::lock_guard lock(mutex);
        if (playlist != bucketPlaylist || rank != bucketRank) return;
        nextBenchmark = now + kBenchmarkTtlSeconds;
        if (response.transportError == 0 && response.status == 200) {
            const auto j = nlohmann::json::parse(response.body, nullptr, false);
            benchmarks.metrics.clear();
            if (j.is_object() && j.value("published", false) && j.contains("metrics") && j["metrics"].is_object()) {
                benchmarks.matches = j.value("matches", 0);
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
            bool dirty = std::erase_if(prompts, [now](const PromptReport& report) {
                             return report.at <= now - kMaxAgeSeconds;
                         }) != 0;
            if (!config.optin_summaries && !queue.empty()) {
                queue.clear();
                dirty = true;
            }
            while (!queue.empty() && queue.front().at < now - kMaxAgeSeconds) {
                queue.pop_front();
                dirty = true;
            }
            if (dirty || storeDirty) SaveLocked();
        }
        if (config.optin_summaries && config.optin_install_id.size() != 32) {
            const auto id = Streaming::GenerateToken().substr(0, 32);
            if (id.size() != 32) return;
            Config::Update([&](ConfigData& c) {
                if (c.optin_install_id.size() != 32) c.optin_install_id = id;
            });
            config = Config::Read();
        }
        if (OmniNet::Available()) {
            if (Config::HasCurrentConsent(config)) UploadPrompts(now);
            if (config.optin_summaries) Upload(config, now);
            FetchBenchmarks(config, now);
        }
        FetchTarget(config, now);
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
        if (m_state->storeDirty) m_state->SaveLocked();
    }
    m_state->cv.notify_all();
    if (!ShutdownJoin::JoinUntil(m_thread, ShutdownJoin::Deadline(), "Summaries")) m_detached = true;
}

bool SummaryService::ClearMatchHistory() {
    std::lock_guard lock(m_state->mutex);
    if (!m_state->SaveLocked(true)) return false;
    ++m_state->historyRevision;
    m_state->queue.clear();
    m_state->recent.clear();
    m_state->bucketPlaylist = -1;
    m_state->bucketRank.clear();
    m_state->benchmarks = {};
    m_state->benchmarkKey.clear();
    m_state->nextBenchmark = m_state->nextUpload = m_state->backoff = 0;
    return true;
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
            const bool waitForReplay = summary->contains("avg_boost") && !summary->contains("big_pads") && ShareReplayStats();
            m_state->queue.push_back({m_state->clock(), std::move(*summary), waitForReplay});
            while (m_state->queue.size() > kMaxQueue)
                m_state->queue.pop_front();
        }
        m_state->storeDirty = true;
        m_state->wake = true;
    }
    m_state->cv.notify_all();
}

void SummaryService::OnReplayAnalyzed(std::string_view matchGuid, const CarTelemetry* localCar) {
    const auto mid = MatchSummary::MatchId(matchGuid);
    {
        std::lock_guard lock(m_state->mutex);
        const auto update = [&](nlohmann::json& summary) {
            if (!summary.contains("mid") || summary["mid"] != mid || !summary.contains("avg_boost")) return false;
            if (localCar) MatchSummary::AddPads(summary, *localCar);
            return true;
        };
        bool changed = false;
        if (ShareReplayStats()) {
            for (auto& q : m_state->queue) {
                if (!q.waitForReplay || !update(q.summary)) continue;
                q.waitForReplay = false;
                changed = true;
            }
        }
        for (auto& [playlist, list] : m_state->recent)
            for (auto& summary : list)
                if (update(summary)) changed = true;
        if (!changed) return;
        m_state->storeDirty = true;
        m_state->wake = true;
    }
    m_state->cv.notify_one();
}

void SummaryService::RecordPrompt(PromptEvent event) {
    {
        std::lock_guard lock(m_state->mutex);
        if (event == PromptEvent::Displayed && m_state->promptDisplayed) return;
        auto nonce = Streaming::GenerateToken().substr(0, 32);
        if (nonce.empty()) return;
        const char* name = event == PromptEvent::Displayed ? "displayed" : event == PromptEvent::Accepted ? "accepted"
                                                                                                          : "declined";
        m_state->prompts.push_back({m_state->clock(), name, std::move(nonce)});
        m_state->promptDisplayed = true;
        m_state->storeDirty = true;
        m_state->wake = true;
    }
    m_state->cv.notify_one();
}

bool SummaryService::AcceptingShares() const {
    return m_remoteConfig && m_remoteConfig->SummariesEnabled();
}

SummaryService::Benchmarks SummaryService::Snapshot() const {
    std::lock_guard lock(m_state->mutex);
    auto out = m_state->benchmarks;
    if (const auto it = m_state->recent.find(m_state->bucketPlaylist); it != m_state->recent.end())
        out.yours = Averages(std::vector<nlohmann::json>(it->second.begin(), it->second.end()), &out.samples);
    return out;
}

std::shared_ptr<const RankBenchmark> SummaryService::RequestTarget(int playlist, std::string rankGroup) {
    const auto access = m_state->Access(Config::Read());
    std::lock_guard lock(m_state->mutex);
    m_state->target = {playlist, std::move(rankGroup)};
    const auto& entry = m_state->SelectTargetLocked(m_state->target, access);
    if ((access.pro || access.sharing) && m_state->clock() >= entry.nextFetch) {
        m_state->wake = true;
        m_state->cv.notify_one();
    }
    return entry.snapshot;
}

uint64_t SummaryService::TargetRevision() const {
    return m_state->targetRevision.load();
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

std::map<std::string, double> SummaryService::Averages(const std::vector<nlohmann::json>& summaries, std::map<std::string, int>* samples) {
    std::map<std::string, std::pair<double, int>> sums;
    if (samples) samples->clear();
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
        const int kickoffs = s.value("kickoffs", 0);
        if (kickoffs <= 0) continue;
        for (const char* key : {"kickoff_first_touch_won", "kickoff_possession_won"}) {
            const auto won = s.find(key);
            if (won == s.end() || !won->is_number()) continue;
            auto& [sum, n] = sums[std::string(key) + "_rate"];
            sum += won->get<double>();
            n += kickoffs;
        }
    }
    std::map<std::string, double> out;
    for (const auto& [key, sn] : sums) {
        out[key] = sn.first / sn.second;
        if (samples) (*samples)[key] = sn.second;
    }
    return out;
}
