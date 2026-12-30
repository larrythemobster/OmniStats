#include "network/telemetry/TelemetryManager.hpp"
#include "database/DatabaseManager.hpp"
#include "core/config/AppVersion.hpp"
#include "core/config/Config.hpp"
#include "core/config/StatsApiConfig.hpp"
#include "network/api/AccountClient.hpp"
#include "network/omninet/OmniNet.hpp"
#include "updater/UpdaterEventLog.hpp"
#include "utils/PrivacyLog.hpp"
#include "utils/ShutdownJoin.hpp"
#include "utils/Storage.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <nlohmann/json.hpp>
#include <random>
#include <sstream>
#include <thread>
#include <vector>
#include <windows.h>

namespace fs = std::filesystem;

namespace {

    static uint64_t GetCurrentUnbiasedTime() {
        ULONGLONG t = 0;
        QueryUnbiasedInterruptTime(&t);
        return static_cast<uint64_t>(t);
    }

    static uint32_t LoadMaskFromJson(const std::string& jsonStr) {
        uint32_t mask = 0;
        if (jsonStr.empty()) return mask;
        try {
            const auto j = nlohmann::json::parse(jsonStr);
            if (j.is_array()) {
                for (const auto& item : j) {
                    std::string name;
                    if (item.is_object() && item.contains("name") && item["name"].is_string()) {
                        name = item["name"].get<std::string>();
                    } else if (item.is_string()) {
                        name = item.get<std::string>();
                    }
                    if (!name.empty()) {
                        for (uint8_t i = 0; i < static_cast<uint8_t>(TelemetryManager::Milestone::Count); ++i) {
                            const auto meta = TelemetryManager::MilestoneMetadata(static_cast<TelemetryManager::Milestone>(i));
                            if (meta.name == name) {
                                mask |= (1u << i);
                                break;
                            }
                        }
                    }
                }
            }
        } catch (...) {
        }
        return mask;
    }

    static std::string DumpMaskToJson(uint32_t mask) {
        nlohmann::json arr = nlohmann::json::array();
        for (uint8_t i = 0; i < static_cast<uint8_t>(TelemetryManager::Milestone::Count); ++i) {
            if (mask & (1u << i)) {
                const auto meta = TelemetryManager::MilestoneMetadata(static_cast<TelemetryManager::Milestone>(i));
                arr.push_back({{"kind", std::string(meta.kind)}, {"name", std::string(meta.name)}});
            }
        }
        return arr.dump();
    }
    constexpr const char* kUnreportedMatchesKey = "heartbeat_unreported_matches";
    // Must match the backend's per-heartbeat limit, or every heartbeat is rejected until the backlog clears.
    constexpr uint32_t kMaxHeartbeatMatches = 1000;
    constexpr uint32_t kMaxHeartbeatMinutes = TelemetryDetail::kMaxOpenMinutes;

    bool IsValidUuid(std::string_view uuid) {
        if (uuid.size() != 36) return false;
        for (size_t i = 0; i < uuid.size(); ++i) {
            const char c = uuid[i];
            if (i == 8 || i == 13 || i == 18 || i == 23) {
                if (c != '-') return false;
            } else if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'))) {
                return false;
            }
        }
        return true;
    }

    bool IsReceipt(std::string_view id) {
        return IsValidUuid(id) && id[14] == '4' && std::string_view("89abAB").find(id[19]) != std::string_view::npos;
    }

    // An acknowledgement consumes only the prefix frozen before the request.
    struct MatchBatch {
        uint32_t pending = 0;
        uint32_t prefix = 0;
        std::string id;

        void Freeze() {
            if (!id.empty()) return;
            prefix = std::min(pending, kMaxHeartbeatMatches);
            id = TelemetryManager::GenerateUUIDv4();
        }

        void Acknowledge() {
            pending -= prefix;
            prefix = 0;
            id.clear();
        }

        void Restore(uint32_t count, std::string receipt) {
            if (count <= std::min(pending, kMaxHeartbeatMatches) && IsReceipt(receipt)) {
                prefix = count;
                id = std::move(receipt);
            }
        }
    };

} // namespace

struct TelemetryManager::WorkerState {
    void Run(bool retryPending);
    bool ShouldAbort(bool shutdown) const;
    bool PrepareRequest(OmniNet::Request& request, bool shutdown) const;
    bool SendHeartbeat(bool shutdown, bool retryPending = false);
    bool SendActivity(bool shutdown, bool retryPending, const std::string& uuid);
    void SendReferral(bool shutdown, const std::string& uuid);
    void FlushPendingMilestones(bool shutdown = false);
    void FlushPendingUpdaterEvents();
    void CheckAndReportCrashes();
    void SendTelemetryAsync();
    void SendCrashAsync(const std::string& filePath);
    bool PersistMatchesLocked();
    bool RestoreMatches(const std::string& value);

    std::atomic<std::weak_ptr<DatabaseManager>> m_db;
    std::atomic<std::weak_ptr<AccountClient>> m_account;
    std::atomic<bool> m_isRunning{false};
    std::mutex m_workerMutex;
    std::condition_variable m_workerCv;
    ShutdownJoin::Clock::time_point m_deadline = ShutdownJoin::Clock::time_point::max();

    std::mutex m_milestonesMutex;
    std::atomic<uint32_t> m_knownMask{0};
    uint32_t m_reportedMask = 0;
    uint32_t m_pendingMask = 0;

    std::atomic_flag m_sending;
    std::mutex m_matchesMutex;
    uint64_t m_lastAccountingUnbiasedTime = GetCurrentUnbiasedTime();
    uint32_t m_minutes = 0;
    uint32_t m_reportMinutes = 0;
    MatchBatch m_activity;
    std::map<std::string, MatchBatch> m_referrals;
};

std::string TelemetryManager::GenerateUUIDv4() {
    std::random_device rd;
    std::mt19937 gen(rd());
    std::uniform_int_distribution<> dis(0, 15);
    std::uniform_int_distribution<> dis2(8, 11);

    std::stringstream ss;
    ss << std::hex;
    for (int i = 0; i < 8; i++)
        ss << dis(gen);
    ss << "-";
    for (int i = 0; i < 4; i++)
        ss << dis(gen);
    ss << "-4";
    for (int i = 0; i < 3; i++)
        ss << dis(gen);
    ss << "-";
    ss << dis2(gen);
    for (int i = 0; i < 3; i++)
        ss << dis(gen);
    ss << "-";
    for (int i = 0; i < 12; i++)
        ss << dis(gen);
    return ss.str();
}

TelemetryManager::TelemetryManager() : m_state(std::make_shared<WorkerState>()) {}

TelemetryManager::TelemetryManager(std::shared_ptr<DatabaseManager> db) : TelemetryManager() {
    Initialize(std::move(db));
}

TelemetryManager::~TelemetryManager() {
    Shutdown();
}

void TelemetryManager::RecordMilestone(Milestone m) {
    const auto idx = static_cast<uint8_t>(m);
    if (idx >= static_cast<uint8_t>(Milestone::Count)) return;
    const uint32_t bit = 1u << idx;
    auto& state = *m_state;
    if (state.m_knownMask.load(std::memory_order_relaxed) & bit) return;
    std::lock_guard lock(state.m_milestonesMutex);
    if ((state.m_reportedMask | state.m_pendingMask) & bit) return;
    state.m_pendingMask |= bit;
    state.m_knownMask.store(state.m_reportedMask | state.m_pendingMask, std::memory_order_release);
    if (const auto db = state.m_db.load().lock()) {
        db->AsyncSetSetting("milestones_pending", DumpMaskToJson(state.m_pendingMask));
    }
}

bool TelemetryManager::HasMilestone(Milestone m) const {
    const auto idx = static_cast<uint8_t>(m);
    if (idx >= static_cast<uint8_t>(Milestone::Count)) return false;
    return (m_state->m_knownMask.load(std::memory_order_acquire) & (1u << idx)) != 0;
}

void TelemetryManager::RecordSetupFriction(Milestone m) {
    if (!HasMilestone(Milestone::StatsApiConnected)) RecordMilestone(m);
}

void TelemetryManager::RecordStatsApiCheck(StatsApiConfig::Status status) {
    if (status == StatsApiConfig::Status::Valid) return;
    RecordSetupFriction(status == StatsApiConfig::Status::NotFound ? Milestone::SetupStatsApiNotFound
                                                                   : Milestone::SetupStatsApiInvalid);
}

TelemetryManager::MatchAttribution TelemetryManager::CaptureMatchAttribution() const {
    const auto account = m_state->m_account.load().lock();
    if (!account || !account->IsSignedIn()) return {};
    return {account->Tokens().AccountHolder()};
}

void TelemetryManager::RecordMatchTracked(MatchAttribution attribution) {
    RecordMilestone(Milestone::FirstMatchTracked);
    std::lock_guard lock(m_state->m_matchesMutex);
    ++m_state->m_activity.pending;
    if (!attribution.holder.empty()) ++m_state->m_referrals[std::move(attribution.holder)].pending;
    if (!m_state->PersistMatchesLocked()) {
        std::cerr << "[Telemetry] Failed to save pending match counts.\n";
    }
}

bool TelemetryManager::WorkerState::PersistMatchesLocked() {
    const auto db = m_db.load().lock();
    if (!db) return false;
    // The leading total remains readable by older clients. All receipts and counts commit together.
    auto value = std::to_string(m_activity.pending);
    if (!m_activity.id.empty() || m_minutes || !m_referrals.empty()) {
        auto referrals = nlohmann::json::object();
        for (const auto& [holder, batch] : m_referrals) {
            referrals[holder] = {{"matches", batch.pending}, {"prefix", batch.prefix}, {"id", batch.id}};
        }
        value += ":" + nlohmann::json{
                           {"prefix", m_activity.prefix}, {"id", m_activity.id}, {"minutes", m_minutes}, {"report_minutes", m_reportMinutes}, {"referrals", std::move(referrals)}}
                           .dump();
    }
    return db->SetSetting(kUnreportedMatchesKey, value);
}

bool TelemetryManager::WorkerState::RestoreMatches(const std::string& value) {
    std::lock_guard lock(m_matchesMutex);
    m_activity = {};
    m_minutes = m_reportMinutes = 0;
    m_referrals.clear();
    std::istringstream stored(value);
    uint32_t total = 0;
    if (stored.peek() == '-' || !(stored >> total)) return false;
    m_activity.pending = total;
    if (stored.get() != ':') return total != 0;
    if (stored.peek() != '{') {
        // Legacy receipt IDs covered ordinary games, with no reliable holder at match time.
        uint32_t prefix = 0;
        std::string id;
        if (stored >> prefix && prefix && stored.get() == ':' && stored >> id) m_activity.Restore(prefix, std::move(id));
        return total != 0;
    }
    try {
        const auto saved = nlohmann::json::parse(stored);
        m_minutes = saved.at("minutes").get<uint32_t>();
        const auto minutes = saved.at("report_minutes").get<uint32_t>();
        if (minutes <= std::min(m_minutes, kMaxHeartbeatMinutes)) {
            m_activity.Restore(saved.at("prefix").get<uint32_t>(), saved.at("id").get<std::string>());
            if (!m_activity.id.empty()) m_reportMinutes = minutes;
        }
        for (const auto& [holder, item] : saved.at("referrals").items()) {
            MatchBatch batch;
            batch.pending = item.at("matches").get<uint32_t>();
            if (!batch.pending || holder.empty()) continue;
            batch.Restore(item.at("prefix").get<uint32_t>(), item.at("id").get<std::string>());
            m_referrals.emplace(holder, std::move(batch));
        }
    } catch (const nlohmann::json::exception&) {
        std::cerr << "[Telemetry] Invalid pending heartbeat details.\n";
    }
    return total || m_minutes || !m_referrals.empty();
}

bool TelemetryManager::WorkerState::ShouldAbort(bool shutdown) const {
    return shutdown ? ShutdownJoin::Clock::now() >= m_deadline : !m_isRunning.load();
}

bool TelemetryManager::WorkerState::PrepareRequest(OmniNet::Request& request, bool shutdown) const {
    if (ShouldAbort(shutdown)) return false;
    if (shutdown) {
        const auto remaining = std::chrono::ceil<std::chrono::seconds>(m_deadline - ShutdownJoin::Clock::now());
        if (remaining.count() <= 0) return false;
        request.timeoutSeconds = static_cast<long>(remaining.count());
    }
    request.shouldAbort = [this, shutdown] { return ShouldAbort(shutdown); };
    return true;
}

void TelemetryManager::WorkerState::FlushPendingMilestones(bool shutdown) {
    if (ShouldAbort(shutdown) || !OmniNet::Available()) return;
    uint32_t pendingSnapshot = 0;
    {
        std::lock_guard<std::mutex> lock(m_milestonesMutex);
        pendingSnapshot = m_pendingMask;
    }

    if (pendingSnapshot == 0) return;

    const ConfigData conf = Config::Read();
    if (conf.client_uuid.empty()) return;

    nlohmann::json items = nlohmann::json::array();
    uint32_t flushedMask = 0;
    for (uint8_t i = 0; i < static_cast<uint8_t>(Milestone::Count); ++i) {
        if (pendingSnapshot & (1u << i)) {
            const auto meta = MilestoneMetadata(static_cast<Milestone>(i));
            items.push_back({{"kind", std::string(meta.kind)}, {"name", std::string(meta.name)}});
            flushedMask |= (1u << i);
            if (items.size() >= 32) break;
        }
    }

    if (items.empty()) return;

    nlohmann::json j;
    j["client_uuid"] = conf.client_uuid;
    j["version"] = AppVersion::Current;
    j["items"] = items;

    OmniNet::Request req;
    req.op = OmniNet::Op::Milestones;
    req.payload = j.dump();
    if (!PrepareRequest(req, shutdown)) return;
    const auto resp = OmniNet::Send(req);
    if (ShouldAbort(shutdown)) return;
    if (resp.transportError == 0 && resp.status == 200) {
        std::lock_guard lock(m_milestonesMutex);
        m_pendingMask &= ~flushedMask;
        m_reportedMask |= flushedMask;
        m_knownMask.store(m_reportedMask | m_pendingMask, std::memory_order_release);
        if (const auto db = m_db.load().lock()) {
            db->AsyncSetSetting("milestones_reported", DumpMaskToJson(m_reportedMask));
            db->AsyncSetSetting("milestones_pending", DumpMaskToJson(m_pendingMask));
        }
        std::cout << "[Telemetry] Flushed " << items.size() << " milestones (HTTP 200)\n";
    } else {
        std::cerr << "[Telemetry] Milestone flush failed (HTTP " << resp.status
                  << ", transportError " << resp.transportError << ")\n";
    }
}

void TelemetryManager::RecordUpdaterEvent(const std::string& event,
                                          const std::string& targetVersion,
                                          const std::string& errorCategory,
                                          const std::string& version) {
    UpdaterEventLog::Append(Storage::GetDataDirectory(), event, targetVersion, errorCategory, version);
}

void TelemetryManager::WorkerState::FlushPendingUpdaterEvents() {
    if (!m_isRunning.load() || !OmniNet::Available()) {
        return;
    }

    const auto eventsPath = UpdaterEventLog::ClaimBatch(Storage::GetDataDirectory());
    if (eventsPath.empty()) return;
    const std::vector<std::string> lines = UpdaterEventLog::ReadLines(eventsPath);
    if (lines.empty()) {
        std::error_code ec;
        fs::remove(eventsPath, ec);
        return;
    }

    const ConfigData conf = Config::Read();
    if (conf.client_uuid.empty()) {
        return;
    }

    size_t sentCount = 0;
    for (size_t i = 0; i < lines.size(); ++i) {
        if (!m_isRunning.load()) break;

        try {
            const auto jLine = nlohmann::json::parse(lines[i]);
            nlohmann::json j;
            j["client_uuid"] = conf.client_uuid;
            // The sender may already be on the new release when it drains a legacy queue.
            std::string source = jLine.value("version", "");
            if (source.empty()) source = "unknown";
            j["version"] = std::move(source);
            j["event"] = jLine.value("event", "");
            j["target_version"] = jLine.value("target_version", "");
            j["error_category"] = jLine.value("error_category", "");
            j["update_checks_enabled"] = true;
            j["auto_updater_enabled"] = conf.enable_auto_updates;

            OmniNet::Request req;
            req.op = OmniNet::Op::UpdaterEvent;
            req.payload = j.dump();
            req.shouldAbort = [this]() { return !m_isRunning.load(); };

            const auto resp = OmniNet::Send(req);
            if (resp.transportError != 0 || resp.status == 429 || resp.status == 408 || resp.status >= 500) break;
            ++sentCount;
        } catch (...) {
            ++sentCount;
        }
    }

    if (sentCount == lines.size()) {
        std::error_code ec;
        fs::remove(eventsPath, ec);
        std::cout << "[Telemetry] All updater events sent and queue cleared.\n";
    } else if (sentCount > 0) {
        UpdaterEventLog::WriteLines(eventsPath, lines, sentCount);
    }
}

bool TelemetryManager::WorkerState::SendHeartbeat(bool shutdown, bool retryPending) {
    if (ShouldAbort(shutdown) || !OmniNet::Available() || m_sending.test_and_set()) return false;
    struct ClearOnExit {
        std::atomic_flag& flag;
        ~ClearOnExit() {
            flag.clear();
        }
    } clear{m_sending};

    const auto uuid = Config::Read().client_uuid;
    if (uuid.empty() || !SendActivity(shutdown, retryPending, uuid)) return false;
    SendReferral(shutdown, uuid);
    return true;
}

bool TelemetryManager::WorkerState::SendActivity(bool shutdown, bool retryPending, const std::string& uuid) {
    nlohmann::json body;
    {
        std::lock_guard lock(m_matchesMutex);
        if (retryPending && !m_activity.pending && !m_minutes) return true;
        body = {{"client_uuid", uuid}, {"version", AppVersion::Current}};
        const auto now = GetCurrentUnbiasedTime();
        const auto elapsed = now >= m_lastAccountingUnbiasedTime ? now - m_lastAccountingUnbiasedTime : 0;
        const auto accounting = TelemetryDetail::CalculateHeartbeatMinutes(elapsed);
        m_lastAccountingUnbiasedTime = now - accounting.remainder_100ns;
        m_minutes += accounting.open_minutes;
        if (m_activity.id.empty() && (m_activity.pending || m_minutes)) {
            m_activity.Freeze();
            m_reportMinutes = std::min(m_minutes, kMaxHeartbeatMinutes);
        }
        if (!m_activity.id.empty()) {
            if (!PersistMatchesLocked()) return false;
            body["match_report_id"] = m_activity.id;
        }
        body["matches"] = m_activity.prefix;
        body["open_minutes"] = m_reportMinutes;
    }

    OmniNet::Request req;
    req.op = OmniNet::Op::Heartbeat;
    req.payload = body.dump();
    if (!PrepareRequest(req, shutdown)) return false;
    const auto resp = OmniNet::Send(req);
    if (ShouldAbort(shutdown)) return false;
    if (resp.transportError != 0 || resp.status != 200) {
        std::cerr << "[Telemetry] Heartbeat failed (HTTP " << resp.status
                  << ", transportError " << resp.transportError << ")\n";
        return false;
    }
    if (body.contains("match_report_id")) {
        std::lock_guard lock(m_matchesMutex);
        m_activity.Acknowledge();
        m_minutes -= m_reportMinutes;
        m_reportMinutes = 0;
        PersistMatchesLocked();
    }
    return true;
}

void TelemetryManager::WorkerState::SendReferral(bool shutdown, const std::string& uuid) {
    if (ShouldAbort(shutdown)) return;
    const auto account = m_account.load().lock();
    if (!account) return;
    const auto generation = account->Tokens().AuthGeneration();
    if (!account->IsSignedIn()) return;
    const auto holder = account->Tokens().AccountHolder();
    if (holder.empty()) return;

    nlohmann::json body;
    {
        std::lock_guard lock(m_matchesMutex);
        auto it = m_referrals.find(holder);
        if (it == m_referrals.end()) return;
        auto& batch = it->second;
        batch.Freeze();
        if (!PersistMatchesLocked()) return;
        body = {{"client_uuid", uuid}, {"version", AppVersion::Current}, {"referral_matches", batch.prefix}, {"referral_report_id", batch.id}};
    }

    OmniNet::Request req;
    req.op = OmniNet::Op::Heartbeat;
    req.payload = body.dump();
    if (!PrepareRequest(req, shutdown)) return;
    req.shouldAbort = [this, shutdown, account, generation] {
        return ShouldAbort(shutdown) || account->Tokens().AuthGeneration() != generation || !account->IsSignedIn();
    };
    using Policy = AccountClient::AuthenticatedRequestPolicy;
    const auto resp = account->SendAuthenticated(std::move(req), shutdown ? Policy::ShutdownHeartbeat : Policy::Heartbeat);
    if (ShouldAbort(shutdown) || resp.response.transportError != 0 || resp.response.status != 200) return;
    std::lock_guard lock(m_matchesMutex);
    auto it = m_referrals.find(holder);
    it->second.Acknowledge();
    if (!it->second.pending) m_referrals.erase(it);
    PersistMatchesLocked();
}

void TelemetryManager::SendHeartbeat() {
    const auto state = m_state;
    state->SendHeartbeat(false);
}

void TelemetryManager::Initialize(std::shared_ptr<DatabaseManager> db, std::weak_ptr<AccountClient> account) {
    if (!db || m_workerThread.joinable()) return;
    m_state->m_account.store(std::move(account));
    m_state->m_db.store(db);
    {
        std::lock_guard lock(m_state->m_milestonesMutex);
        m_state->m_reportedMask = LoadMaskFromJson(db->GetSetting("milestones_reported"));
        m_state->m_pendingMask = LoadMaskFromJson(db->GetSetting("milestones_pending"));
        m_state->m_knownMask.store(m_state->m_reportedMask | m_state->m_pendingMask, std::memory_order_release);
    }
    const bool retryPending = m_state->RestoreMatches(db->GetSetting(kUnreportedMatchesKey));

    bool isFreshUUID = false;
    const std::string configUuid = Config::Read().client_uuid;
    std::string dbUuid = db->GetSetting("client_uuid");
    if (IsValidUuid(configUuid)) {
        if (dbUuid != configUuid) {
            (void)db->SetSetting("client_uuid", configUuid);
            std::cout << "[Telemetry] Synced client UUID from config: " << PrivacyLog::Sensitive(configUuid, "client UUID") << "\n";
        }
    } else {
        if (dbUuid.empty()) {
            dbUuid = GenerateUUIDv4();
            isFreshUUID = true;
            (void)db->SetSetting("client_uuid", dbUuid);
            std::cout << "[Telemetry] Generated new client UUID: " << PrivacyLog::Sensitive(dbUuid, "client UUID") << "\n";
        } else {
            std::cout << "[Telemetry] Loaded existing client UUID: " << PrivacyLog::Sensitive(dbUuid, "client UUID") << "\n";
        }
        if (dbUuid != configUuid) {
            Config::Update([&dbUuid](ConfigData& c) { c.client_uuid = dbUuid; });
        }
    }

    const std::string lastRunVersion = db->GetSetting("last_run_version");
    const std::string currentVersion = AppVersion::Current;
    if (lastRunVersion.empty()) {
        (void)db->SetSetting("last_run_version", currentVersion);
        if (isFreshUUID) {
            RecordMilestone(Milestone::FirstLaunch);
        }
    } else if (lastRunVersion != currentVersion) {
        (void)db->SetSetting("last_run_version", currentVersion);
        RecordUpdaterEvent("updated_successfully", currentVersion, "", lastRunVersion);
    }

    if (db->GetDatabasePath() == ":memory:") return;
    m_state->m_isRunning.store(true);
    m_workerThread = std::jthread([state = m_state, retryPending] { state->Run(retryPending); });
}

void TelemetryManager::WorkerState::Run(bool retryPending) {
    try {
        SendTelemetryAsync();
        if (retryPending) SendHeartbeat(false, true);
        FlushPendingUpdaterEvents();
        FlushPendingMilestones();
        if (m_isRunning.load() && Config::ReadFlag(&ConfigData::crash_reports_enabled)) CheckAndReportCrashes();

        while (m_isRunning.load()) {
            {
                std::unique_lock lock(m_workerMutex);
                if (m_workerCv.wait_for(lock, std::chrono::minutes(60), [this] { return !m_isRunning.load(); })) break;
            }
            SendHeartbeat(false);
            FlushPendingUpdaterEvents();
            FlushPendingMilestones();
        }
        if (SendHeartbeat(true)) FlushPendingMilestones(true);
    } catch (const std::exception& e) {
        std::cerr << "[Telemetry] Worker error: " << e.what() << "\n";
    }
}

void TelemetryManager::Shutdown() {
    if (!m_workerThread.joinable()) return;
    const auto deadline = ShutdownJoin::Deadline();
    {
        std::lock_guard lock(m_state->m_workerMutex);
        m_state->m_deadline = deadline;
        m_state->m_isRunning.store(false);
    }
    m_state->m_workerCv.notify_one();
    ShutdownJoin::JoinUntil(m_workerThread, deadline, "TelemetryManager");
}

void TelemetryManager::WorkerState::CheckAndReportCrashes() {
    std::string crashFile = Storage::GetDataDirectory() + "crash_pending.dmp";
    if (fs::exists(crashFile)) {
        if (!Config::ReadFlag(&ConfigData::crash_reports_enabled)) {
            std::cout << "[Telemetry] Pending crash file detected, but crash reports are disabled. Leaving local dump in place.\n";
            return;
        }
        std::cout << "[Telemetry] Pending crash file detected on startup!\n";
        SendCrashAsync(crashFile);
    }
}

void TelemetryManager::WorkerState::SendTelemetryAsync() {
    if (!m_isRunning.load() || !OmniNet::Available()) {
        return;
    }

    ConfigData conf = Config::Read();

    nlohmann::json j;
    j["client_uuid"] = conf.client_uuid;
    j["version"] = AppVersion::Current;
    j["ballchasing_enabled"] = conf.auto_upload_replays;
    j["discord_rpc_enabled"] = conf.discord_rpc_enabled;
    j["update_checks_enabled"] = true;
    j["auto_updater_enabled"] = conf.enable_auto_updates;
    j["crash_reports_enabled"] = conf.crash_reports_enabled;
    OmniNet::Request req;
    req.op = OmniNet::Op::Telemetry;
    req.payload = j.dump();
    req.shouldAbort = [this]() { return !m_isRunning.load(); };

    const auto resp = OmniNet::Send(req);
    if (resp.transportError == 0) {
        std::cout << "[Telemetry] Telemetry ping sent (HTTP " << resp.status << ")\n";
    } else {
        std::cerr << "[Telemetry] Telemetry ping failed (error " << resp.transportError << ")\n";
    }
}

void TelemetryManager::WorkerState::SendCrashAsync(const std::string& crashFilePath) {
    if (!m_isRunning.load() || !OmniNet::Available()) {
        return;
    }

    ConfigData conf = Config::Read();
    if (!conf.crash_reports_enabled) {
        std::cout << "[Telemetry] Crash report upload skipped because crash reports are disabled.\n";
        return;
    }

    std::ifstream file(crashFilePath, std::ios::binary);
    if (!file) {
        std::cerr << "[Telemetry] Failed to open crash dump file.\n";
        return;
    }
    std::string dumpBytes((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
    file.close();

    OmniNet::Request req;
    req.op = OmniNet::Op::Crash;
    req.payload = std::move(dumpBytes);
    req.fields["client_uuid"] = conf.client_uuid;
    req.fields["version"] = AppVersion::Current;
    req.timeoutSeconds = 15;
    req.shouldAbort = [this]() { return !m_isRunning.load(); };

    const auto resp = OmniNet::Send(req);
    if (!m_isRunning.load()) return;
    const long code = resp.status;

    const bool accepted = (resp.transportError == 0 && code == 200);
    const bool permanentlyRejected = (code >= 400 && code < 500 && code != 429);
    if (accepted || permanentlyRejected) {
        if (accepted) {
            std::cout << "[Telemetry] Crash report processed by server. Clearing local dump.\n";
        } else {
            std::cerr << "[Telemetry] Crash report rejected (HTTP " << code << "). Discarding local dump.\n";
        }
        std::error_code ec;
        fs::remove(crashFilePath, ec);
    } else {
        std::cerr << "[Telemetry] Crash report not delivered (HTTP " << code << "); will retry next launch.\n";
    }
}
