#include "network/telemetry/TelemetryManager.hpp"
#include "database/DatabaseManager.hpp"
#include "core/config/AppVersion.hpp"
#include "core/config/Config.hpp"
#include "core/config/StatsApiConfig.hpp"
#include "network/api/AccountClient.hpp"
#include "network/omninet/OmniNet.hpp"
#include "updater/UpdaterEventLog.hpp"
#include "utils/PrivacyLog.hpp"
#include "utils/Storage.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <fstream>
#include <iostream>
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

} // namespace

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

TelemetryManager::TelemetryManager() : m_lastAccountingUnbiasedTime(GetCurrentUnbiasedTime()) {}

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
    if (m_knownMask.load(std::memory_order_relaxed) & bit) {
        return;
    }

    std::string pendingJson;
    {
        std::lock_guard<std::mutex> lock(m_milestonesMutex);
        if ((m_reportedMask | m_pendingMask) & bit) {
            return;
        }
        m_pendingMask |= bit;
        m_knownMask.store(m_reportedMask | m_pendingMask, std::memory_order_release);
        pendingJson = DumpMaskToJson(m_pendingMask);
    }

    if (const auto db = m_db.load(std::memory_order_acquire)) {
        db->AsyncSetSetting("milestones_pending", pendingJson);
    }
}

bool TelemetryManager::HasMilestone(Milestone m) const {
    const auto idx = static_cast<uint8_t>(m);
    if (idx >= static_cast<uint8_t>(Milestone::Count)) return false;
    return (m_knownMask.load(std::memory_order_acquire) & (1u << idx)) != 0;
}

void TelemetryManager::RecordSetupFriction(Milestone m) {
    if (!HasMilestone(Milestone::StatsApiConnected)) RecordMilestone(m);
}

void TelemetryManager::RecordStatsApiCheck(StatsApiConfig::Status status) {
    if (status == StatsApiConfig::Status::Valid) return;
    RecordSetupFriction(status == StatsApiConfig::Status::NotFound ? Milestone::SetupStatsApiNotFound
                                                                   : Milestone::SetupStatsApiInvalid);
}

void TelemetryManager::RecordMatchTracked() {
    RecordMilestone(Milestone::FirstMatchTracked);
    std::lock_guard<std::mutex> lock(m_matchesMutex);
    ++m_unreportedMatches;
    PersistMatchesLocked();
}

bool TelemetryManager::PersistMatchesLocked() {
    const auto db = m_db.load(std::memory_order_acquire);
    if (!db) return false;
    // One setting keeps the prefix and UUID atomic. Older clients read the leading total.
    auto value = std::to_string(m_unreportedMatches);
    if (m_reportMatches) value += ":" + std::to_string(m_reportMatches) + ":" + m_reportId;
    return db->SetSetting(kUnreportedMatchesKey, value);
}

void TelemetryManager::FlushPendingMilestones(bool isShutdown) {
    if (m_isTestMode || !OmniNet::Available()) {
        return;
    }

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
    if (isShutdown) {
        req.timeoutSeconds = 3;
    } else {
        req.shouldAbort = [this]() { return !m_isRunning.load(); };
    }

    const auto resp = OmniNet::Send(req);
    if (resp.transportError == 0 && resp.status == 200) {
        std::string reportedJson;
        std::string pendingJson;
        {
            std::lock_guard<std::mutex> lock(m_milestonesMutex);
            m_pendingMask &= ~flushedMask;
            m_reportedMask |= flushedMask;
            m_knownMask.store(m_reportedMask | m_pendingMask, std::memory_order_release);
            reportedJson = DumpMaskToJson(m_reportedMask);
            pendingJson = DumpMaskToJson(m_pendingMask);
        }
        if (const auto db = m_db.load(std::memory_order_acquire)) {
            (void)db->SetSetting("milestones_reported", reportedJson);
            (void)db->SetSetting("milestones_pending", pendingJson);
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

void TelemetryManager::FlushPendingUpdaterEvents() {
    if (m_isTestMode || !OmniNet::Available()) {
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

bool TelemetryManager::SendHeartbeatInternal(bool isShutdown) {
    if (m_isTestMode || !OmniNet::Available()) {
        return false;
    }

    const ConfigData conf = Config::Read();
    if (conf.client_uuid.empty()) {
        return false;
    }

    std::lock_guard<std::mutex> lock(m_heartbeatMutex);
    if (!isShutdown && (!m_isRunning.load() || m_shutdownHeartbeatSent.load())) {
        return false;
    }

    const uint64_t now = GetCurrentUnbiasedTime();
    const uint64_t elapsed = (now >= m_lastAccountingUnbiasedTime) ? (now - m_lastAccountingUnbiasedTime) : 0;
    const auto accounting = TelemetryDetail::CalculateHeartbeatMinutes(elapsed);
    auto account = m_account.lock();
    if (account && !account->IsSignedIn(conf)) account.reset();
    uint32_t matches = 0;
    {
        std::lock_guard<std::mutex> matchesLock(m_matchesMutex);
        matches = std::min(m_unreportedMatches, kMaxHeartbeatMatches);
        if (account && matches) {
            if (!m_reportMatches) {
                m_reportId = GenerateUUIDv4();
                m_reportMatches = matches;
            }
            if (!PersistMatchesLocked()) return false;
            matches = m_reportMatches;
        }
    }

    nlohmann::json j;
    j["client_uuid"] = conf.client_uuid;
    j["version"] = AppVersion::Current;
    j["open_minutes"] = accounting.open_minutes;
    j["matches"] = matches;
    if (account && matches) j["referral_report_id"] = m_reportId;

    OmniNet::Request req;
    req.op = OmniNet::Op::Heartbeat;
    req.payload = j.dump();
    if (isShutdown) {
        req.timeoutSeconds = 3;
    } else {
        req.shouldAbort = [this]() { return !m_isRunning.load(); };
    }

    const auto resp = account && matches
                          ? account->SendAuthenticated(std::move(req), AccountClient::AuthenticatedRequestPolicy::Heartbeat).response
                          : OmniNet::Send(req);
    if (resp.transportError == 0 && resp.status == 200) {
        m_lastAccountingUnbiasedTime = now - accounting.remainder_100ns;
        if (matches > 0) {
            std::lock_guard<std::mutex> matchesLock(m_matchesMutex);
            m_unreportedMatches -= matches;
            m_reportMatches = 0;
            m_reportId.clear();
            PersistMatchesLocked();
        }
        std::cout << "[Telemetry] Heartbeat sent (HTTP 200, open_minutes " << accounting.open_minutes << ", matches " << matches << ")\n";
    } else {
        std::cerr << "[Telemetry] Heartbeat failed (HTTP " << resp.status
                  << ", transportError " << resp.transportError << ")\n";
    }
    return resp.transportError == 0 && resp.status != 0;
}

bool TelemetryManager::SendShutdownHeartbeat() {
    if (m_shutdownHeartbeatSent.exchange(true)) {
        return false;
    }
    return SendHeartbeatInternal(true);
}

void TelemetryManager::SendHeartbeat() {
    SendHeartbeatInternal(false);
}

void TelemetryManager::Initialize(std::shared_ptr<DatabaseManager> db, std::weak_ptr<AccountClient> account) {
    if (!db)
        return;

    m_account = std::move(account);
    m_db.store(db, std::memory_order_release);
    m_isTestMode = db->GetDatabasePath() == ":memory:";
    if (m_isTestMode) {
        std::cout << "[Telemetry] Test environment detected (:memory:). Live network transmissions disabled.\n";
    }

    {
        std::lock_guard<std::mutex> lock(m_milestonesMutex);
        m_reportedMask = LoadMaskFromJson(db->GetSetting("milestones_reported"));
        m_pendingMask = LoadMaskFromJson(db->GetSetting("milestones_pending"));
        m_knownMask.store(m_reportedMask | m_pendingMask, std::memory_order_release);
    }
    {
        std::istringstream stored(db->GetSetting(kUnreportedMatchesKey));
        uint32_t total = 0, batch = 0;
        char first, second;
        std::string id;
        std::lock_guard<std::mutex> lock(m_matchesMutex);
        m_unreportedMatches = stored >> total ? std::min(total, 10'000u) : 0;
        m_reportMatches = 0;
        m_reportId.clear();
        if (stored >> first >> batch >> second >> id && first == ':' && second == ':' &&
            batch > 0 && batch <= std::min(m_unreportedMatches, kMaxHeartbeatMatches) && IsValidUuid(id)) {
            m_reportMatches = batch;
            m_reportId = std::move(id);
        }
    }

    m_shutdownHeartbeatSent.store(false);
    if (m_lastAccountingUnbiasedTime == 0) {
        m_lastAccountingUnbiasedTime = GetCurrentUnbiasedTime();
    }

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

    if (m_isTestMode) {
        std::cout << "[Telemetry] Test environment detected. Skipping background telemetry worker thread.\n";
        return;
    }

    std::cout << "[Telemetry] Scheduling required startup diagnostics.\n";
    m_isRunning.store(true);
    if (!m_workerThread) {
        m_workerThread = std::make_unique<std::jthread>([this](std::stop_token stopToken) {
            try {
                SendTelemetryAsync();
                FlushPendingUpdaterEvents();
                FlushPendingMilestones();
                if (Config::ReadFlag(&ConfigData::crash_reports_enabled)) CheckAndReportCrashes();

                while (!stopToken.stop_requested() && m_isRunning.load()) {
                    std::unique_lock<std::mutex> lock(m_workerMutex);
                    if (m_workerCv.wait_for(lock, std::chrono::minutes(60), [&]() {
                            return stopToken.stop_requested() || !m_isRunning.load();
                        })) {
                        break;
                    }

                    SendHeartbeat();
                    FlushPendingUpdaterEvents();
                    FlushPendingMilestones();
                }
                // Milestones otherwise wait for the hourly flush, so an install closed within its first hour and never reopened would not report them.
                // Only when the heartbeat reached the server, so an offline exit waits for one timeout instead of two.
                if (SendShutdownHeartbeat()) FlushPendingMilestones(true);
            } catch (const std::exception& e) {
                std::cerr << "[Telemetry] Worker error: " << e.what() << "\n";
            } catch (...) {
                std::cerr << "[Telemetry] Worker error: unknown\n";
            }
        });
    }
}

void TelemetryManager::Shutdown() {
    {
        // Without the lock, the worker can miss the notification and sleep out its full hour.
        std::lock_guard lock(m_workerMutex);
        m_isRunning.store(false);
    }
    m_workerCv.notify_all();
    if (m_workerThread) {
        m_workerThread->request_stop();
        if (m_workerThread->joinable()) {
            m_workerThread->join();
        }
        m_workerThread.reset();
        std::cout << "[Telemetry] Worker thread joined.\n";
    }
    if (m_db.load(std::memory_order_acquire)) {
        SendShutdownHeartbeat();
    }
}

void TelemetryManager::CheckAndReportCrashes() {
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

void TelemetryManager::SendTelemetryAsync() {
    if (m_isTestMode || !OmniNet::Available()) {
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

void TelemetryManager::SendCrashAsync(const std::string& crashFilePath) {
    if (m_isTestMode || !OmniNet::Available()) {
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
