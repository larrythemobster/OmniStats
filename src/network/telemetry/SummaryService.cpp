#include "network/telemetry/SummaryService.hpp"

#include "core/config/Config.hpp"
#include "core/pro/EntitlementService.hpp"
#include "core/state/MatchSaveSnapshot.hpp"
#include "network/api/AccountClient.hpp"
#include "network/api/DeviceIdentity.hpp"
#include "network/api/RemoteConfig.hpp"
#include "network/omninet/OmniNet.hpp"
#include "network/streaming/StreamingServer.hpp"
#include "network/telemetry/MatchSummary.hpp"
#include "utils/ShutdownJoin.hpp"
#include "utils/Storage.hpp"

#include <algorithm>
#include <atomic>
#include <bitset>
#include <condition_variable>
#include <ctime>
#include <deque>
#include <fstream>
#include <iostream>
#include <mutex>
#include <optional>
#include <unordered_set>

namespace {
    constexpr int64_t kMinBackoff = 60;
    constexpr int64_t kMaxBackoff = 1800;
    constexpr int64_t kDisabledRetry = 3600;
    constexpr int64_t kErrorRetry = 1800;

    bool ShareReplayStats(const ConfigData& config) {
        return config.analyze_saved_replays &&
               (config.auto_save_replays || (config.auto_upload_replays && config.ballchasing_upload_notice_accepted));
    }

    bool ValidInstall(std::string_view id) {
        return id.size() == 32 && id.find_first_not_of("0123456789abcdef") == std::string_view::npos;
    }

    bool Sharing(const ConfigData& config) {
        return Config::HasCurrentConsent(config) && config.optin_summaries;
    }

    ConfigData SharingConfig() {
        auto config = Config::Read();
        if (!Sharing(config) || ValidInstall(config.optin_install_id)) return config;
        const auto id = Streaming::GenerateToken().substr(0, 32);
        if (id.empty()) return config;
        Config::Update([&](ConfigData& c) {
            if (Sharing(c) && !ValidInstall(c.optin_install_id)) c.optin_install_id = id;
        });
        return Config::Read();
    }

    struct Queued {
        int64_t at = 0;
        nlohmann::json summary;
        std::string replayOwner;
        int64_t retryAloneAt = 0;
    };

    // A legacy receipt has only the two counts. Never infer success from HTTP status alone.
    std::optional<size_t> RejectedCount(const OmniNet::Response& response, size_t sent) {
        if (response.transportError || response.updateRequired || (response.status != 200 && response.status != 400)) return {};
        const auto receipt = nlohmann::json::parse(response.body, nullptr, false);
        if (!receipt.is_object()) return {};
        size_t accounted = 0;
        for (const auto* key : {"accepted", "duplicates"}) {
            const auto count = receipt.find(key);
            if (count == receipt.end() || !count->is_number_unsigned() || *count > sent - accounted) return {};
            accounted += count->get<size_t>();
        }
        if (response.status == 400 && accounted != 0) return {};
        std::bitset<SummaryService::kBatch> rejected;
        if (const auto rows = receipt.find("rejected"); rows != receipt.end()) {
            if (!rows->is_array()) return {};
            for (const auto& index : *rows) {
                if (!index.is_number_unsigned() || index >= sent || rejected.test(index.get<size_t>())) return {};
                rejected.set(index.get<size_t>());
            }
        }
        if (accounted + rejected.count() != sent) return {};
        return rejected.count();
    }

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
    const TargetKey noTarget{-1, {}};

    TargetKey Bucket(const nlohmann::json& row) {
        if (!row.is_object() || !row.contains("playlist") || !row["playlist"].is_number_integer() ||
            !row.contains("rank_group") || !row["rank_group"].is_string())
            return noTarget;
        return {row["playlist"].get<int>(), row["rank_group"].get<std::string>()};
    }

    // The v1 wire format can only carry one denominator. Keep the other measurement local.
    void AddLocalKickoffs(nlohmann::json& game, const MatchSaveSnapshot& match) {
        if (!match.analytics || !game.contains("kickoffs") ||
            (game.contains("kickoff_first_touch_won") && game.contains("kickoff_possession_won")))
            return;
        const auto ko = match.analytics->KickoffsFor(match.myTeam);
        if (ko.firstTouches > 0 && !game.contains("kickoff_first_touch_won")) {
            game["kickoff_first_touch_won"] = ko.firstTouchesWon;
            game["kickoff_first_touch_attempts"] = ko.firstTouches;
        }
        if (ko.possessions > 0 && !game.contains("kickoff_possession_won")) {
            game["kickoff_possession_won"] = ko.possessionsWon;
            game["kickoff_possession_attempts"] = ko.possessions;
        }
    }

    struct PlayerHistory {
        TargetKey latest = noTarget;
        std::map<TargetKey, std::vector<nlohmann::json>> groups;

        bool Remember(const nlohmann::json& summary, const MatchSaveSnapshot* match = nullptr) {
            const auto key = Bucket(summary);
            if (!MatchSummary::SupportedPlaylist(key.first) || !summary.contains("mid") || !summary["mid"].is_string()) return false;
            for (const auto& [_, games] : groups)
                if (std::ranges::any_of(games, [&](const auto& row) { return row["mid"] == summary["mid"]; })) return false;
            auto& games = groups[key];
            if (games.size() == SummaryService::kRecent) games.erase(games.begin());
            games.push_back(summary);
            if (match) AddLocalKickoffs(games.back(), *match);
            latest = key;
            return true;
        }
    };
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
    std::string queueInstall;
    size_t batchLimit = kBatch;
    std::vector<PromptReport> prompts;
    bool promptDisplayed = false;
    bool storeDirty = false;
    int64_t nextPrompt = 0;
    // The local player key never goes in a queued summary or a benchmark request.
    std::map<std::string, PlayerHistory> players;
    int64_t nextUpload = 0, backoff = 0;
    std::map<TargetKey, TargetEntry> targets;
    TargetKey playstyle = noTarget, target = noTarget;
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
        const auto config = Config::Read();
        queueInstall = j.value("queue_install", config.optin_install_id);
        if (const auto pending = j.find("queue"); pending != j.end() && pending->is_array()) {
            std::unordered_set<std::string_view> mids;
            for (const auto& q : *pending) {
                const auto row = q.find("m");
                if (row == q.end() || !row->contains("mid") || !(*row)["mid"].is_string() ||
                    !mids.insert((*row)["mid"].get_ref<const std::string&>()).second)
                    continue;
                queue.push_back({q.value("at", int64_t{0}), *row, q.value("replay_owner", ""), q.value("retry_alone_at", int64_t{0})});
            }
        }
        // Older 'recent' lists mix accounts. Keep their pending uploads, not their averages.
        storeDirty = j.contains("recent") || (!queue.empty() && !j.contains("queue_install"));
        ReconcileQueueLocked(config);
        if (const auto saved = j.find("players"); saved != j.end() && saved->is_object()) {
            for (const auto& [owner, player] : saved->items()) {
                const auto games = player.find("matches");
                if (games == player.end() || !games->is_array()) continue;
                auto& history = players[owner];
                for (const auto& s : *games)
                    history.Remember(s);
                history.latest = Bucket(player);
            }
        }
        if (!config.last_primary_id.empty()) {
            const auto it = players.find(DeviceIdentity::Sha256Hex(config.last_primary_id));
            if (it != players.end()) playstyle = it->second.latest;
        }
    }

    void ReconcileQueueLocked(const ConfigData& config) {
        if (config.optin_summaries && ValidInstall(queueInstall) && queueInstall == config.optin_install_id) return;
        if (!queue.empty()) {
            ++historyRevision;
            queue.clear();
            storeDirty = true;
        }
        queueInstall = config.optin_install_id;
        batchLimit = kBatch;
        nextUpload = backoff = 0;
    }

    bool SaveLocked(bool clearHistory = false) {
        nlohmann::json j;
        j["prompt_displayed"] = promptDisplayed;
        for (const auto& report : prompts)
            j["prompt_events"].push_back({{"at", report.at}, {"event", report.event}, {"nonce", report.nonce}});
        if (!clearHistory) {
            if (!queue.empty()) j["queue_install"] = queueInstall;
            for (const auto& q : queue) {
                auto& entry = j["queue"].emplace_back(nlohmann::json{{"at", q.at}, {"m", q.summary}});
                if (!q.replayOwner.empty()) entry["replay_owner"] = q.replayOwner;
                if (q.retryAloneAt) entry["retry_alone_at"] = q.retryAloneAt;
            }
            for (const auto& [owner, history] : players) {
                auto& player = j["players"][owner];
                player["playlist"] = history.latest.first;
                player["rank_group"] = history.latest.second;
                for (const auto& [_, games] : history.groups)
                    for (const auto& game : games)
                        player["matches"].push_back(game);
            }
        }
        std::error_code ec;
        std::filesystem::create_directories(file.parent_path(), ec);
        if (ec || !Storage::WriteFileAtomically(file, j.dump())) return false;
        storeDirty = false;
        return true;
    }

    auto CancelIfChanged(std::string install = {}, std::string device = {}, std::optional<uint64_t> history = {}) {
        return [this, install = std::move(install), device = std::move(device), history, seen = uint64_t{0}]() mutable {
            if (stop || (history && historyRevision.load() != *history)) return true;
            const auto revision = Config::Revision();
            if (revision == seen) return false;
            const auto config = Config::Read();
            if (!Config::HasCurrentConsent(config) ||
                (!install.empty() && (!config.optin_summaries || config.optin_install_id != install)) ||
                (!device.empty() && (config.account_device_public_id != device || config.account_refresh_token.empty())))
                return true;
            seen = revision;
            return false;
        };
    }

    void UploadPrompts(int64_t now) {
        std::unique_lock lock(mutex);
        while (!prompts.empty() && !stop && now >= nextPrompt) {
            if (storeDirty) SaveLocked();
            OmniNet::Request request;
            request.op = OmniNet::Op::SummaryPrompt;
            request.payload = nlohmann::json{{"event", prompts.front().event}, {"nonce", prompts.front().nonce}}.dump();
            request.shouldAbort = CancelIfChanged();
            lock.unlock();
            if (request.shouldAbort()) return;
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

    void Upload(int64_t now) {
        std::unique_lock lock(mutex);
        if (queue.empty() || now < nextUpload) return;
        const auto config = Config::Read();
        ReconcileQueueLocked(config);
        if (queue.empty() || !Sharing(config)) return;
        const auto revision = historyRevision.load();
        nlohmann::json payload{{"v", 1}, {"install", queueInstall}};
        auto& batch = payload["matches"];
        const bool waitForReplay = ShareReplayStats(config);
        for (const auto& q : queue) {
            if (q.retryAloneAt > now || (q.retryAloneAt && !batch.empty())) continue;
            if (!q.replayOwner.empty() && waitForReplay && q.at > now - kReplayWaitSeconds) continue;
            batch.push_back(q.summary);
            if (q.retryAloneAt || batch.size() == batchLimit) break;
        }
        if (batch.empty()) return;
        OmniNet::Request request;
        request.op = OmniNet::Op::Summaries;
        request.shouldAbort = CancelIfChanged(queueInstall, {}, revision);
        lock.unlock();
        request.payload = payload.dump();
        if (request.shouldAbort()) return;
        const auto response = OmniNet::Send(request);
        const auto rejected = RejectedCount(response, batch.size());
        lock.lock();
        if (historyRevision.load() != revision) return;
        if (!rejected) {
            backoff = std::clamp(backoff * 2, kMinBackoff, kMaxBackoff);
            if (!response.transportError && !response.updateRequired && (response.status == 400 || response.status == 413)) {
                // An older server or a body limit can reject a whole request without a receipt.
                // Split it, then retry an unresolved singleton separately until it expires.
                batchLimit = batch.size() / 2;
                if (!batchLimit) {
                    batchLimit = kBatch;
                    for (auto& q : queue)
                        if (q.summary["mid"] == batch[0]["mid"]) q.retryAloneAt = now + kMaxBackoff;
                    storeDirty = true;
                    SaveLocked();
                }
                backoff = kMinBackoff;
            }
            if (response.status == 404) backoff = kDisabledRetry;
            nextUpload = now + std::max<int64_t>(backoff, response.retryAfterSeconds);
            return;
        }
        if (*rejected) std::cerr << "[Summaries] Server rejected " << *rejected << " of " << batch.size() << " matches.\n";
        std::unordered_set<std::string_view> sent;
        for (const auto& match : batch)
            sent.insert(match.at("mid").get_ref<const std::string&>());
        std::erase_if(queue, [&](const Queued& q) { return sent.contains(q.summary.at("mid").get_ref<const std::string&>()); });
        batchLimit = kBatch;
        backoff = nextUpload = 0;
        if (*rejected < batch.size()) {
            for (auto& [key, entry] : targets)
                if (entry.snapshot->state == RankBenchmark::State::NeedsSharing) entry.nextFetch = 0;
        }
        storeDirty = true;
        SaveLocked();
    }

    TargetAccess Access(const ConfigData& config) const {
        if (!Config::HasCurrentConsent(config)) return {};
        if (account && account->IsSignedIn(config) && entitlements && entitlements->Snapshot().IsPro())
            return {true, false, {}, config.account_device_public_id};
        if (config.optin_summaries && ValidInstall(config.optin_install_id))
            return {false, true, config.optin_install_id, {}};
        return {};
    }

    OmniNet::Response Download(const TargetAccess& access, const TargetKey& key, uint64_t revision) {
        OmniNet::Request request;
        request.op = OmniNet::Op::Benchmarks;
        request.query["playlist"] = std::to_string(key.first);
        request.query["rank_group"] = key.second;
        request.shouldAbort = CancelIfChanged(access.install, access.device, revision);
        if (access.sharing) request.query["install"] = access.install;
        if (request.shouldAbort()) return {};
        if (access.pro) return account->SendAuthenticated(std::move(request), AccountClient::AuthenticatedRequestPolicy::Benchmarks).response;
        return OmniNet::Send(request);
    }

    TargetEntry& SelectTargetLocked(const TargetKey& key, const TargetAccess& access) {
        if (targetAccess != access) {
            targets.clear();
            targetAccess = access;
            ++targetRevision;
        }
        auto& entry = targets[key];
        if (!entry.snapshot) {
            auto snapshot = std::make_shared<RankBenchmark>();
            snapshot->playlist = key.first;
            snapshot->rankGroup = key.second;
            if (key.first >= 0 && key.second != "unranked")
                snapshot->state = access.pro || access.sharing ? RankBenchmark::State::Loading : RankBenchmark::State::NeedsSharing;
            entry.snapshot = std::move(snapshot);
        }
        return entry;
    }

    void FetchTarget(const TargetKey& requested, int64_t now) {
        std::unique_lock lock(mutex);
        if (requested.first < 0 || requested.second == "unranked" || stop) return;
        const auto access = Access(Config::Read());
        const auto key = requested;
        auto& entry = SelectTargetLocked(key, access);
        if ((!access.pro && !access.sharing) || now < entry.nextFetch) return;
        const auto revision = historyRevision.load();
        lock.unlock();
        auto snapshot = std::make_shared<RankBenchmark>();
        snapshot->playlist = key.first;
        snapshot->rankGroup = key.second;
        const auto response = OmniNet::Available() ? Download(access, key, revision) : OmniNet::Response{};
        const auto delay = std::max<int64_t>(ReadTarget(response, *snapshot), response.retryAfterSeconds);
        if (access != Access(Config::Read())) return;
        lock.lock();
        if (access != targetAccess || historyRevision.load() != revision || stop) return;
        targets[key] = {std::move(snapshot), now + delay};
        if (key == target) ++targetRevision;
    }

    void Tick(int64_t now) {
        {
            std::lock_guard lock(mutex);
            const auto config = SharingConfig();
            ReconcileQueueLocked(config);
            const bool expiredPrompts = std::erase_if(prompts, [now](const PromptReport& report) {
                                            return report.at <= now - kMaxAgeSeconds;
                                        }) != 0;
            const bool expiredMatches = std::erase_if(queue, [now](const Queued& q) {
                                            return q.at <= now - kMaxAgeSeconds;
                                        }) != 0;
            storeDirty |= expiredPrompts || expiredMatches;
            if (storeDirty) SaveLocked();
            if (!Config::HasCurrentConsent(config) || stop) return;
        }
        if (OmniNet::Available()) {
            UploadPrompts(now);
            Upload(now);
        }
        FetchTarget(playstyle, now);
        FetchTarget(target, now);
        std::lock_guard lock(mutex);
        if (!queue.empty()) ReconcileQueueLocked(Config::Read());
        if (storeDirty) SaveLocked();
    }

    void Run() {
        auto seen = Config::Revision();
        while (true) {
            {
                std::unique_lock lock(mutex);
                cv.wait_for(lock, std::chrono::seconds(60), [&] { return stop || wake || Config::Revision() != seen; });
                seen = Config::Revision();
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
    m_thread = std::jthread([state = m_state] {
        const auto subscription = Config::SubscribeToRevision([weak = std::weak_ptr(state)] {
            if (const auto live = weak.lock()) live->cv.notify_one();
        });
        state->Run();
    });
}

void SummaryService::Stop() {
    {
        std::lock_guard lock(m_state->mutex);
        m_state->stop = true;
        m_state->ReconcileQueueLocked(Config::Read());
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
    m_state->players.clear();
    m_state->playstyle = noTarget;
    m_state->batchLimit = kBatch;
    m_state->nextUpload = m_state->backoff = 0;
    return true;
}

void SummaryService::OnMatchSaved(const MatchSaveSnapshot& match) {
    if (match.myPrimaryId.empty()) return;
    auto summary = MatchSummary::Build(match);
    if (!summary) return;
    const auto owner = DeviceIdentity::Sha256Hex(match.myPrimaryId);
    {
        std::lock_guard lock(m_state->mutex);
        auto& history = m_state->players[owner];
        if (!history.Remember(*summary, &match)) return;
        m_state->playstyle = history.latest;
        const auto config = SharingConfig();
        m_state->ReconcileQueueLocked(config);
        if (Sharing(config) && ValidInstall(config.optin_install_id) &&
            std::ranges::none_of(m_state->queue, [&](const auto& q) { return q.summary["mid"] == (*summary)["mid"]; })) {
            const bool waitForReplay = summary->contains("avg_boost") && !summary->contains("big_pads") && ShareReplayStats(config);
            m_state->queue.push_back({m_state->clock(), std::move(*summary), waitForReplay ? owner : std::string{}});
            while (m_state->queue.size() > kMaxQueue)
                m_state->queue.pop_front();
        }
        m_state->storeDirty = true;
        m_state->wake = true;
    }
    m_state->cv.notify_all();
}

void SummaryService::OnReplayAnalyzed(std::string_view matchGuid, std::string_view primaryId, const CarTelemetry* localCar) {
    if (primaryId.empty()) return;
    const auto owner = DeviceIdentity::Sha256Hex(primaryId);
    const auto mid = MatchSummary::MatchId(matchGuid);
    {
        std::lock_guard lock(m_state->mutex);
        const auto update = [&](nlohmann::json& summary) {
            if (!summary.contains("mid") || summary["mid"] != mid || !summary.contains("avg_boost")) return false;
            if (localCar) MatchSummary::AddPads(summary, *localCar);
            return true;
        };
        bool changed = false;
        if (!m_state->queue.empty() && ShareReplayStats(Config::Read())) {
            for (auto& q : m_state->queue) {
                if (q.replayOwner != owner || !update(q.summary)) continue;
                q.replayOwner.clear();
                changed = true;
            }
        }
        if (const auto it = m_state->players.find(owner); it != m_state->players.end())
            for (auto& [bucket, games] : it->second.groups)
                for (auto& summary : games)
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

SummaryService::Benchmarks SummaryService::Snapshot(std::string_view primaryId) const {
    const auto access = m_state->Access(Config::Read());
    const auto owner = DeviceIdentity::Sha256Hex(primaryId);
    std::lock_guard lock(m_state->mutex);
    const auto it = m_state->players.find(owner);
    m_state->playstyle = it != m_state->players.end() ? it->second.latest : noTarget;
    const auto& key = m_state->playstyle;
    if (key.first < 0 || key.second == "unranked") return {};
    const auto games = it->second.groups.find(key);
    if (games == it->second.groups.end()) return {};
    const auto& entry = m_state->SelectTargetLocked(key, access);
    if ((access.pro || access.sharing) && m_state->clock() >= entry.nextFetch) {
        m_state->wake = true;
        m_state->cv.notify_one();
    }
    Benchmarks out;
    static_cast<RankBenchmark&>(out) = *entry.snapshot;
    out.yours = Averages(games->second, &out.samples);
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
            if (key == "mid" || key == "playlist" || key == "rank_group" || key == "result" || key.ends_with("_attempts")) continue;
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
        const auto kickoffs = s.find("kickoffs");
        if (kickoffs == s.end() || !kickoffs->is_number_integer() || *kickoffs <= 0) continue;
        // Benchmarks weight each measured game equally. The UI also shows how many attempts it covers.
        for (const auto& [key, denominator] : {std::pair{"kickoff_first_touch_won", "kickoff_first_touch_attempts"},
                                               std::pair{"kickoff_possession_won", "kickoff_possession_attempts"}}) {
            const auto won = s.find(key);
            if (won == s.end() || !won->is_number()) continue;
            const int attempts = s.value(denominator, kickoffs->get<int>());
            if (attempts <= 0) continue;
            const auto rate = std::string(key) + "_rate";
            auto& [sum, n] = sums[rate];
            sum += won->get<double>() / attempts;
            ++n;
            if (samples) (*samples)[rate] += attempts;
        }
    }
    std::map<std::string, double> out;
    for (const auto& [key, sn] : sums) {
        out[key] = sn.first / sn.second;
        if (samples) samples->try_emplace(key, sn.second);
    }
    return out;
}
