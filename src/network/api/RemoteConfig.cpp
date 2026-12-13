#include "network/api/RemoteConfig.hpp"
#include "utils/ShutdownJoin.hpp"
#include "network/api/AccountClient.hpp"
#include "core/config/AppVersion.hpp"
#include "utils/Storage.hpp"
#include "network/omninet/OmniNet.hpp"
#include <algorithm>
#include <cctype>
#include <chrono>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>

namespace fs = std::filesystem;

namespace {

    constexpr size_t kMaxDismissedIds = 256;

    bool ParseFixedDigits(std::string_view sv, size_t pos, size_t count, int& outVal) noexcept {
        if (pos + count > sv.size()) return false;
        int val = 0;
        for (size_t i = 0; i < count; ++i) {
            const char c = sv[pos + i];
            if (c < '0' || c > '9') return false;
            val = val * 10 + (c - '0');
        }
        outVal = val;
        return true;
    }

    bool IsLeapYear(int y) noexcept {
        return (y % 4 == 0) && (y % 100 != 0 || y % 400 == 0);
    }

    int DaysInMonth(int y, int m) noexcept {
        static constexpr int kDays[12] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
        if (m < 1 || m > 12) return 0;
        if (m == 2 && IsLeapYear(y)) return 29;
        return kDays[m - 1];
    }

    int64_t DaysFromCivil(int y, int m, int d) noexcept {
        y -= m <= 2;
        const int era = (y >= 0 ? y : y - 399) / 400;
        const unsigned yoe = static_cast<unsigned>(y - era * 400);
        const unsigned doy = (153u * static_cast<unsigned>(m > 2 ? m - 3 : m + 9) + 2u) / 5u + static_cast<unsigned>(d) - 1u;
        const unsigned doe = yoe * 365u + yoe / 4u - yoe / 100u + doy;
        return static_cast<int64_t>(era) * 146097LL + static_cast<int64_t>(doe) - 719468LL;
    }

    bool IsStrictInt(const nlohmann::json& j) noexcept {
        return j.is_number_integer() && !j.is_boolean();
    }

    bool ParseSeasonNumber(const nlohmann::json& value, int& out) {
        if (!IsStrictInt(value) || value < 1 || value > 1000) return false;
        out = value.get<int>();
        return true;
    }

    bool ParseSeasonEntry(const nlohmann::json& value, RemoteSeasonEntry& out, bool requireSource = true) {
        if (!value.is_object() || !value.contains("season") || !ParseSeasonNumber(value["season"], out.season) ||
            !value.contains("starts_at") || !value["starts_at"].is_string() ||
            !value.contains("ends_at") || !value["ends_at"].is_string() ||
            (requireSource && (!value.contains("source") || !value["source"].is_string())) ||
            (value.contains("source") && !value["source"].is_string())) return false;
        out.starts_at = value["starts_at"].get<std::string>();
        out.ends_at = value["ends_at"].get<std::string>();
        out.source = value.value("source", std::string("rocket_league"));
        int64_t start = 0, end = 0;
        return (out.source == "rocket_league" || out.source == "admin") &&
               RemoteConfig::ParseRfc3339Unix(out.starts_at, start) &&
               RemoteConfig::ParseRfc3339Unix(out.ends_at, end) && start < end;
    }

    std::optional<RemoteSeasonConfig> ParseSeasonConfig(const nlohmann::json& value) {
        if (!value.is_object() || !value.contains("current") || !value.contains("seasons") ||
            !value["seasons"].is_array() || value["seasons"].size() > 8) return std::nullopt;
        RemoteSeasonConfig result;
        if (!ParseSeasonNumber(value["current"], result.current)) return std::nullopt;
        std::unordered_set<int> seen;
        for (const auto& item : value["seasons"]) {
            RemoteSeasonEntry entry;
            if (!ParseSeasonEntry(item, entry) || !seen.insert(entry.season).second) return std::nullopt;
            result.seasons.push_back(std::move(entry));
        }
        if (value.contains("next")) {
            RemoteSeasonEntry entry;
            if (!ParseSeasonEntry(value["next"], entry, false) || !seen.insert(entry.season).second) return std::nullopt;
            result.next = std::move(entry);
        }
        return result;
    }

    nlohmann::json SerializeSeasonEntry(const RemoteSeasonEntry& entry) {
        return {{"season", entry.season}, {"starts_at", entry.starts_at}, {"ends_at", entry.ends_at}, {"source", entry.source}};
    }

} // namespace

struct RemoteConfig::WorkerState {
    void LoadInitialSnapshot();
    bool FetchOnce(bool worker);
    void SetSnapshotCallback(std::function<void(const RemoteConfigData&)> callback);
    RemoteConfigData GetSnapshot() const;
    bool IsBelowMinSupportedVersion(std::string_view currentVersion) const;
    std::vector<RemoteAnnouncement> ActiveAnnouncements(int64_t nowUnix) const;
    void DismissAnnouncement(const std::string& id);
    bool IsAnnouncementDismissed(const std::string& id) const;
    void ClearDismissedAnnouncements();
    void SetClockForTests(ClockFn clockFn);
    void SetCacheFilePathForTests(std::string path);
    void SetDismissedFilePathForTests(std::string path);
    void SetSnapshotForTests(const RemoteConfigData& data);
    void WorkerLoop();
    int64_t NowUnix() const;
    std::string CacheFilePath() const;
    std::string DismissedFilePath() const;
    bool LoadCachedConfigLocked(RemoteConfigData& outConfig, int64_t& outFetchedAt) const;
    void SaveCachedConfigLocked(const RemoteConfigData& config, int64_t fetchedAt) const;
    void LoadDismissedLocked() const;
    void SaveDismissedLocked() const;

    mutable std::mutex m_mutex;
    std::function<void(const RemoteConfigData&)> m_snapshotCallback;
    RemoteConfigData m_snapshot;
    int64_t m_lastFetchedAt = 0;
    bool m_hasCachedSnapshot = false;
    mutable std::unordered_set<std::string> m_dismissedIds;
    mutable bool m_dismissedLoaded = false;
    std::atomic<uint64_t> m_version{1};
    ClockFn m_clock;
    std::string m_cacheFileOverride;
    std::string m_dismissedFileOverride;

    std::mutex m_workerMutex;
    std::condition_variable m_workerCv;
    std::atomic<bool> m_stopRequested{false};
};

RemoteConfig::RemoteConfig(bool enableWorker)
    : m_state(std::make_shared<WorkerState>()), m_enableWorker(enableWorker) {}

RemoteConfig::~RemoteConfig() {
    Shutdown();
}

int RemoteConfig::ClampTtlSeconds(int ttl) noexcept {
    return std::clamp(ttl, kMinTtlSeconds, kMaxTtlSeconds);
}

bool RemoteConfig::IsAllowedAnnouncementLinkUrl(std::string_view url) noexcept {
    if (url.empty() || url.size() > 512) return false;
    for (unsigned char c : url) {
        if (c <= 0x20 || c == 0x7f || c == '"' || c == '\'' || c == '<' || c == '>') {
            return false;
        }
    }
    constexpr std::string_view kOmniPrefix = "https://omnistats.org/";
    constexpr std::string_view kOmniRoot = "https://omnistats.org";
    constexpr std::string_view kDiscordPrefix = "https://discord.gg/";
    if (url == kOmniRoot || url.rfind(kOmniPrefix, 0) == 0) {
        return true;
    }
    if (url.rfind(kDiscordPrefix, 0) == 0 && url.size() > kDiscordPrefix.size()) {
        return true;
    }
    return false;
}

bool RemoteConfig::ParseRfc3339Unix(std::string_view text, int64_t& outUnix) noexcept {
    outUnix = 0;
    if (text.size() < 20 || text.size() > 64) return false;

    int year = 0, month = 0, day = 0, hour = 0, minute = 0, second = 0;
    if (!ParseFixedDigits(text, 0, 4, year) || text[4] != '-' ||
        !ParseFixedDigits(text, 5, 2, month) || text[7] != '-' ||
        !ParseFixedDigits(text, 8, 2, day) ||
        (text[10] != 'T' && text[10] != 't') ||
        !ParseFixedDigits(text, 11, 2, hour) || text[13] != ':' ||
        !ParseFixedDigits(text, 14, 2, minute) || text[16] != ':' ||
        !ParseFixedDigits(text, 17, 2, second)) {
        return false;
    }

    if (year < 1970 || year > 2200) return false;
    const int maxDay = DaysInMonth(year, month);
    if (maxDay == 0 || day < 1 || day > maxDay) return false;
    if (hour < 0 || hour > 23 || minute < 0 || minute > 59 || second < 0 || second > 60) return false;

    size_t pos = 19;
    if (pos < text.size() && text[pos] == '.') {
        ++pos;
        size_t fracDigits = 0;
        while (pos < text.size() && text[pos] >= '0' && text[pos] <= '9') {
            ++pos;
            ++fracDigits;
        }
        if (fracDigits == 0 || fracDigits > 9) return false;
    }

    if (pos >= text.size()) return false;
    int offsetSeconds = 0;
    const char tzChar = text[pos];
    if (tzChar == 'Z' || tzChar == 'z') {
        if (pos + 1 != text.size()) return false;
    } else if (tzChar == '+' || tzChar == '-') {
        int tzHour = 0, tzMin = 0;
        if (pos + 6 != text.size() ||
            !ParseFixedDigits(text, pos + 1, 2, tzHour) ||
            text[pos + 3] != ':' ||
            !ParseFixedDigits(text, pos + 4, 2, tzMin)) {
            return false;
        }
        if (tzHour > 23 || tzMin > 59) return false;
        offsetSeconds = (tzHour * 3600 + tzMin * 60) * (tzChar == '-' ? -1 : 1);
    } else {
        return false;
    }

    const int64_t days = DaysFromCivil(year, month, day);
    const int64_t utcSeconds = days * 86400LL + hour * 3600LL + minute * 60LL + second - offsetSeconds;
    outUnix = utcSeconds;
    return true;
}

bool RemoteConfig::IsValidVersionString(std::string_view version) noexcept {
    if (version.empty() || version.size() > 32) return false;
    int dots = 0;
    size_t partLen = 0;
    for (char c : version) {
        if (c == '.') {
            if (partLen == 0) return false;
            ++dots;
            partLen = 0;
        } else if (c >= '0' && c <= '9') {
            ++partLen;
            if (partLen > 6) return false;
        } else {
            return false;
        }
    }
    return partLen > 0 && dots >= 1 && dots <= 3;
}

int RemoteConfig::CompareVersions(std::string_view a, std::string_view b) noexcept {
    auto parseParts = [](std::string_view v, int parts[4]) {
        parts[0] = parts[1] = parts[2] = parts[3] = 0;
        if (!v.empty() && (v.front() == 'v' || v.front() == 'V')) {
            v.remove_prefix(1);
        }
        int idx = 0;
        int current = 0;
        bool hasDigit = false;
        for (char c : v) {
            if (c == '.') {
                if (idx < 4) parts[idx++] = current;
                current = 0;
                hasDigit = false;
            } else if (c >= '0' && c <= '9') {
                if (current <= 999999) {
                    current = current * 10 + (c - '0');
                }
                hasDigit = true;
            } else {
                break;
            }
        }
        if (hasDigit && idx < 4) {
            parts[idx] = current;
        }
    };

    int pa[4]{}, pb[4]{};
    parseParts(a, pa);
    parseParts(b, pb);
    for (int i = 0; i < 4; ++i) {
        if (pa[i] < pb[i]) return -1;
        if (pa[i] > pb[i]) return 1;
    }
    return 0;
}

bool RemoteConfig::IsVersionBelowMinimum(std::string_view currentVersion, std::string_view minSupportedVersion) noexcept {
    if (minSupportedVersion.empty() || !IsValidVersionString(minSupportedVersion)) {
        return false;
    }
    if (currentVersion.empty()) {
        return false;
    }
    return CompareVersions(currentVersion, minSupportedVersion) < 0;
}

bool RemoteConfig::ParseConfigJson(std::string_view jsonText, RemoteConfigData& outConfig, std::string* outError) {
    auto fail = [&](const char* msg) {
        if (outError) *outError = msg;
        return false;
    };

    if (jsonText.empty()) return fail("empty payload");
    if (jsonText.size() > kMaxConfigPayloadBytes) return fail("payload exceeds size limit");

    nlohmann::json j;
    try {
        j = nlohmann::json::parse(jsonText.begin(), jsonText.end());
    } catch (...) {
        return fail("invalid json");
    }

    if (!j.is_object()) return fail("root is not an object");
    if (!j.contains("schema") || !IsStrictInt(j["schema"]) || j["schema"].get<int>() != 1) {
        return fail("unsupported or missing schema");
    }

    RemoteConfigData parsed;
    parsed.schema = 1;

    if (j.contains("ttl_seconds")) {
        if (!IsStrictInt(j["ttl_seconds"])) return fail("ttl_seconds must be an integer");
        parsed.ttl_seconds = ClampTtlSeconds(j["ttl_seconds"].get<int>());
    } else {
        parsed.ttl_seconds = kDefaultTtlSeconds;
    }

    if (j.contains("announcements")) {
        const auto& annArr = j["announcements"];
        if (!annArr.is_array()) return fail("announcements must be an array");
        if (annArr.size() > kMaxAnnouncementsInPayload) return fail("too many announcements");

        for (const auto& item : annArr) {
            if (!item.is_object()) return fail("announcement must be an object");
            if (!item.contains("id") || !item["id"].is_string()) return fail("announcement id must be string");
            if (!item.contains("severity") || !item["severity"].is_string()) return fail("announcement severity must be string");
            if (!item.contains("title") || !item["title"].is_string()) return fail("announcement title must be string");
            if (!item.contains("body") || !item["body"].is_string()) return fail("announcement body must be string");

            RemoteAnnouncement ann;
            ann.id = item["id"].get<std::string>();
            ann.severity = item["severity"].get<std::string>();
            ann.title = item["title"].get<std::string>();
            ann.body = item["body"].get<std::string>();

            if (ann.id.empty() || ann.id.size() > 64) return fail("announcement id out of bounds");
            if (ann.severity != "info" && ann.severity != "warning" && ann.severity != "critical") {
                return fail("invalid announcement severity");
            }
            if (ann.title.empty() || ann.title.size() > 80) return fail("announcement title out of bounds");
            if (ann.body.size() > 500) return fail("announcement body out of bounds");

            if (item.contains("link_url")) {
                if (!item["link_url"].is_string()) return fail("announcement link_url must be string");
                ann.link_url = item["link_url"].get<std::string>();
                if (ann.link_url.size() > 512) return fail("announcement link_url too long");
                if (!ann.link_url.empty() && !IsAllowedAnnouncementLinkUrl(ann.link_url)) {
                    return fail("announcement link_url not in allowlist");
                }
            }

            if (item.contains("dismissible")) {
                if (!item["dismissible"].is_boolean()) return fail("announcement dismissible must be boolean");
                ann.dismissible = item["dismissible"].get<bool>();
            }

            if (item.contains("ends_at")) {
                if (!item["ends_at"].is_string()) return fail("announcement ends_at must be string");
                ann.ends_at = item["ends_at"].get<std::string>();
                if (ann.ends_at.size() > 64) return fail("announcement ends_at too long");
                if (!ann.ends_at.empty()) {
                    int64_t dummyUnix = 0;
                    if (!ParseRfc3339Unix(ann.ends_at, dummyUnix)) {
                        return fail("announcement ends_at invalid RFC3339");
                    }
                }
            }

            if (parsed.announcements.size() < kMaxAnnouncements) {
                parsed.announcements.push_back(std::move(ann));
            }
        }
    }

    if (j.contains("min_supported_version")) {
        if (!j["min_supported_version"].is_string()) return fail("min_supported_version must be string");
        parsed.min_supported_version = j["min_supported_version"].get<std::string>();
        if (parsed.min_supported_version.size() > 32) return fail("min_supported_version too long");
        if (!parsed.min_supported_version.empty() && !IsValidVersionString(parsed.min_supported_version)) {
            return fail("min_supported_version invalid format");
        }
    }

    if (j.contains("min_version_message")) {
        if (!j["min_version_message"].is_string()) return fail("min_version_message must be string");
        parsed.min_version_message = j["min_version_message"].get<std::string>();
        if (parsed.min_version_message.size() > 300) return fail("min_version_message too long");
    }

    if (j.contains("season")) parsed.season = ParseSeasonConfig(j["season"]);
    if (const auto it = j.find("pro"); it != j.end() && it->is_object()) {
        const auto enabled = it->find("offer_enabled");
        const auto url = it->find("pricing_url");
        if (enabled != it->end() && enabled->is_boolean() && url != it->end() && url->is_string()) {
            const auto& link = url->get_ref<const std::string&>();
            if (link.starts_with("https://omnistats.org/") && IsAllowedAnnouncementLinkUrl(link))
                parsed.pro = {enabled->get<bool>(), link};
        }
        if (const auto summaries = it->find("summaries_enabled"); summaries != it->end() && summaries->is_boolean())
            parsed.pro.summaries_enabled = summaries->get<bool>();
    }

    outConfig = std::move(parsed);
    return true;
}

nlohmann::json RemoteConfig::SerializeConfigJson(const RemoteConfigData& config) {
    nlohmann::json annArr = nlohmann::json::array();
    for (const auto& ann : config.announcements) {
        annArr.push_back({{"id", ann.id},
                          {"severity", ann.severity},
                          {"title", ann.title},
                          {"body", ann.body},
                          {"link_url", ann.link_url},
                          {"dismissible", ann.dismissible},
                          {"ends_at", ann.ends_at}});
    }
    nlohmann::json result = {
        {"schema", config.schema},
        {"ttl_seconds", ClampTtlSeconds(config.ttl_seconds)},
        {"announcements", std::move(annArr)},
        {"min_supported_version", config.min_supported_version},
        {"min_version_message", config.min_version_message}};
    if (!config.pro.pricing_url.empty())
        result["pro"] = {{"offer_enabled", config.pro.offer_enabled}, {"pricing_url", config.pro.pricing_url}};
    if (config.pro.summaries_enabled) result["pro"]["summaries_enabled"] = true;
    if (config.season) {
        nlohmann::json seasons = nlohmann::json::array();
        for (const auto& entry : config.season->seasons)
            seasons.push_back(SerializeSeasonEntry(entry));
        nlohmann::json season = {{"current", config.season->current}, {"seasons", std::move(seasons)}};
        if (config.season->next) {
            auto next = SerializeSeasonEntry(*config.season->next);
            next.erase("source");
            season["next"] = std::move(next);
        }
        result["season"] = std::move(season);
    }
    return result;
}

std::vector<RemoteAnnouncement> RemoteConfig::FilterActiveAnnouncements(
    const std::vector<RemoteAnnouncement>& announcements,
    const std::unordered_set<std::string>& dismissedIds,
    int64_t nowUnix) {
    std::vector<RemoteAnnouncement> result;
    for (const auto& ann : announcements) {
        if (ann.id.empty() || ann.title.empty()) continue;
        if (ann.dismissible && dismissedIds.count(ann.id) != 0) continue;
        if (!ann.ends_at.empty() && nowUnix > 0) {
            int64_t endsUnix = 0;
            if (ParseRfc3339Unix(ann.ends_at, endsUnix) && nowUnix >= endsUnix) {
                continue;
            }
        }
        RemoteAnnouncement copy = ann;
        if (!copy.link_url.empty() && !IsAllowedAnnouncementLinkUrl(copy.link_url)) {
            copy.link_url.clear();
        }
        result.push_back(std::move(copy));
        if (result.size() >= kMaxAnnouncements) break;
    }
    return result;
}

void RemoteConfig::WorkerState::SetSnapshotCallback(std::function<void(const RemoteConfigData&)> callback) {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_snapshotCallback = std::move(callback);
}

void RemoteConfig::WorkerState::LoadInitialSnapshot() {
    RemoteConfigData snapshot;
    std::function<void(const RemoteConfigData&)> callback;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        LoadDismissedLocked();
        RemoteConfigData cached;
        int64_t fetchedAt = 0;
        const int64_t now = NowUnix();
        if (LoadCachedConfigLocked(cached, fetchedAt) &&
            fetchedAt > 0 && now >= fetchedAt && (now - fetchedAt) < kMaxCacheAgeSeconds) {
            m_snapshot = std::move(cached);
            m_lastFetchedAt = fetchedAt;
            m_hasCachedSnapshot = true;
            m_version.fetch_add(1, std::memory_order_release);
            snapshot = m_snapshot;
            callback = m_snapshotCallback;
        }
    }
    if (callback) callback(snapshot);
}

void RemoteConfig::SetSnapshotCallback(std::function<void(const RemoteConfigData&)> callback) {
    m_state->SetSnapshotCallback(std::move(callback));
}

RemoteConfigData RemoteConfig::GetSnapshot() const {
    return m_state->GetSnapshot();
}

bool RemoteConfig::ProOfferEnabled() const {
    std::lock_guard lock(m_state->m_mutex);
    return m_state->m_snapshot.pro.offer_enabled;
}

bool RemoteConfig::SummariesEnabled() const {
    std::lock_guard lock(m_state->m_mutex);
    return m_state->m_snapshot.pro.summaries_enabled;
}

bool RemoteConfig::IsBelowMinSupportedVersion(std::string_view currentVersion) const {
    return m_state->IsBelowMinSupportedVersion(currentVersion);
}

std::vector<RemoteAnnouncement> RemoteConfig::ActiveAnnouncements(int64_t nowUnix) const {
    return m_state->ActiveAnnouncements(nowUnix);
}

void RemoteConfig::DismissAnnouncement(const std::string& id) {
    m_state->DismissAnnouncement(id);
}

bool RemoteConfig::IsAnnouncementDismissed(const std::string& id) const {
    return m_state->IsAnnouncementDismissed(id);
}

void RemoteConfig::ClearDismissedAnnouncements() {
    m_state->ClearDismissedAnnouncements();
}

void RemoteConfig::SetClockForTests(ClockFn clockFn) {
    m_state->SetClockForTests(std::move(clockFn));
}

void RemoteConfig::SetCacheFilePathForTests(std::string path) {
    m_state->SetCacheFilePathForTests(std::move(path));
}

void RemoteConfig::SetDismissedFilePathForTests(std::string path) {
    m_state->SetDismissedFilePathForTests(std::move(path));
}

void RemoteConfig::SetSnapshotForTests(const RemoteConfigData& data) {
    m_state->SetSnapshotForTests(data);
}

uint64_t RemoteConfig::Version() const noexcept {
    return m_state->m_version.load(std::memory_order_acquire);
}

bool RemoteConfig::FetchOnce() {
    return m_state->FetchOnce(false);
}

void RemoteConfig::Start() {
    if (m_workerThread.joinable() || m_detached) return;
    m_state->LoadInitialSnapshot();
    if (!m_enableWorker) return;
    m_state->m_stopRequested.store(false, std::memory_order_relaxed);
    m_workerThread = std::jthread([state = m_state] { state->WorkerLoop(); });
}

void RemoteConfig::Shutdown() {
    {
        std::lock_guard lock(m_state->m_workerMutex);
        m_state->m_stopRequested.store(true, std::memory_order_relaxed);
    }
    m_state->m_workerCv.notify_all();
    if (!ShutdownJoin::JoinUntil(m_workerThread, ShutdownJoin::Deadline(), "RemoteConfig")) {
        m_detached = true;
    }
}

void RemoteConfig::WorkerState::WorkerLoop() {
    while (!m_stopRequested.load(std::memory_order_relaxed)) {
        (void)FetchOnce(true);
        if (m_stopRequested.load(std::memory_order_relaxed)) break;

        int ttlSeconds = kDefaultTtlSeconds;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            ttlSeconds = ClampTtlSeconds(m_snapshot.ttl_seconds);
        }

        std::unique_lock<std::mutex> lock(m_workerMutex);
        m_workerCv.wait_for(lock, std::chrono::seconds(ttlSeconds), [this]() {
            return m_stopRequested.load(std::memory_order_relaxed);
        });
    }
}

bool RemoteConfig::WorkerState::FetchOnce(bool worker) {
    if (!OmniNet::Available()) {
        return false;
    }

    OmniNet::Request req;
    req.op = OmniNet::Op::ClientConfig;
    if (worker) req.shouldAbort = [this]() { return m_stopRequested.load(std::memory_order_relaxed); };

    const OmniNet::Response resp = OmniNet::Send(req);
    if (worker && m_stopRequested.load(std::memory_order_relaxed)) return false;
    const int64_t now = NowUnix();

    RemoteConfigData parsed;
    if (resp.transportError == 0 && resp.status == 200 && ParseConfigJson(resp.body, parsed)) {
        std::function<void(const RemoteConfigData&)> callback;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            const bool changed = !(m_snapshot == parsed);
            m_snapshot = parsed;
            m_lastFetchedAt = now;
            m_hasCachedSnapshot = true;
            SaveCachedConfigLocked(m_snapshot, now);
            if (changed) m_version.fetch_add(1, std::memory_order_release);
            callback = m_snapshotCallback;
        }
        if (callback) callback(parsed);
        return true;
    }

    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_hasCachedSnapshot && m_lastFetchedAt > 0 && now >= m_lastFetchedAt &&
        (now - m_lastFetchedAt) < kMaxCacheAgeSeconds) {
        return false;
    }

    RemoteConfigData cached;
    int64_t fetchedAt = 0;
    if (LoadCachedConfigLocked(cached, fetchedAt) &&
        fetchedAt > 0 && now >= fetchedAt && (now - fetchedAt) < kMaxCacheAgeSeconds) {
        const bool changed = !(m_snapshot == cached);
        m_snapshot = std::move(cached);
        m_lastFetchedAt = fetchedAt;
        m_hasCachedSnapshot = true;
        if (changed) {
            m_version.fetch_add(1, std::memory_order_release);
        }
        return false;
    }

    RemoteConfigData defaults;
    const bool changed = !(m_snapshot == defaults);
    m_snapshot = std::move(defaults);
    m_hasCachedSnapshot = false;
    m_lastFetchedAt = 0;
    if (changed) {
        m_version.fetch_add(1, std::memory_order_release);
    }
    return false;
}

RemoteConfigData RemoteConfig::WorkerState::GetSnapshot() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_snapshot;
}

bool RemoteConfig::WorkerState::IsBelowMinSupportedVersion(std::string_view currentVersion) const {
    const std::string_view effectiveVersion = currentVersion.empty() ? std::string_view(AppVersion::Current) : currentVersion;
    std::lock_guard<std::mutex> lock(m_mutex);
    return IsVersionBelowMinimum(effectiveVersion, m_snapshot.min_supported_version);
}

std::vector<RemoteAnnouncement> RemoteConfig::WorkerState::ActiveAnnouncements(int64_t nowUnix) const {
    const int64_t effectiveNow = nowUnix > 0 ? nowUnix : NowUnix();
    std::lock_guard<std::mutex> lock(m_mutex);
    if (!m_dismissedLoaded) {
        LoadDismissedLocked();
    }
    return FilterActiveAnnouncements(m_snapshot.announcements, m_dismissedIds, effectiveNow);
}

void RemoteConfig::WorkerState::DismissAnnouncement(const std::string& id) {
    if (id.empty() || id.size() > 64) return;
    std::lock_guard<std::mutex> lock(m_mutex);
    if (!m_dismissedLoaded) {
        LoadDismissedLocked();
    }
    if (m_dismissedIds.size() >= kMaxDismissedIds && m_dismissedIds.count(id) == 0) {
        m_dismissedIds.erase(m_dismissedIds.begin());
    }
    if (m_dismissedIds.insert(id).second) {
        SaveDismissedLocked();
        m_version.fetch_add(1, std::memory_order_release);
    }
}

bool RemoteConfig::WorkerState::IsAnnouncementDismissed(const std::string& id) const {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (!m_dismissedLoaded) {
        LoadDismissedLocked();
    }
    return m_dismissedIds.count(id) != 0;
}

void RemoteConfig::WorkerState::ClearDismissedAnnouncements() {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_dismissedIds.clear();
    m_dismissedLoaded = true;
    SaveDismissedLocked();
    m_version.fetch_add(1, std::memory_order_release);
}

int64_t RemoteConfig::WorkerState::NowUnix() const {
    if (m_clock) {
        return m_clock();
    }
    return static_cast<int64_t>(std::time(nullptr));
}

std::string RemoteConfig::WorkerState::CacheFilePath() const {
    if (!m_cacheFileOverride.empty()) {
        return m_cacheFileOverride;
    }
    return Storage::GetDataDirectory() + "remote_config_cache.json";
}

std::string RemoteConfig::WorkerState::DismissedFilePath() const {
    if (!m_dismissedFileOverride.empty()) {
        return m_dismissedFileOverride;
    }
    return Storage::GetDataDirectory() + "remote_config_dismissed.json";
}

bool RemoteConfig::WorkerState::LoadCachedConfigLocked(RemoteConfigData& outConfig, int64_t& outFetchedAt) const {
    outFetchedAt = 0;
    const std::string path = CacheFilePath();
    std::error_code ec;
    if (!fs::exists(path, ec) || ec) return false;
    const auto fileSize = fs::file_size(path, ec);
    if (ec || fileSize == 0 || fileSize > kMaxConfigPayloadBytes * 2) return false;

    try {
        std::ifstream in(path);
        if (!in.is_open()) return false;
        nlohmann::json wrapper;
        in >> wrapper;
        if (!wrapper.is_object() || !wrapper.contains("fetched_at") || !IsStrictInt(wrapper["fetched_at"]) ||
            !wrapper.contains("config") || !wrapper["config"].is_object()) {
            return false;
        }
        const int64_t fetchedAt = wrapper["fetched_at"].get<int64_t>();
        if (fetchedAt <= 0) return false;
        const std::string dumped = wrapper["config"].dump();
        RemoteConfigData parsed;
        if (!ParseConfigJson(dumped, parsed)) return false;
        outConfig = std::move(parsed);
        outFetchedAt = fetchedAt;
        return true;
    } catch (...) {
        return false;
    }
}

void RemoteConfig::WorkerState::SaveCachedConfigLocked(const RemoteConfigData& config, int64_t fetchedAt) const {
    try {
        Storage::InitializeEnvironment();
        const std::string path = CacheFilePath();
        const fs::path fsPath(path);
        if (fsPath.has_parent_path()) {
            std::error_code ec;
            fs::create_directories(fsPath.parent_path(), ec);
        }
        const nlohmann::json wrapper = {
            {"fetched_at", fetchedAt},
            {"config", SerializeConfigJson(config)}};
        (void)Storage::WriteFileAtomically(fsPath, wrapper.dump(2));
    } catch (...) {
    }
}

void RemoteConfig::WorkerState::LoadDismissedLocked() const {
    m_dismissedLoaded = true;
    m_dismissedIds.clear();
    const std::string path = DismissedFilePath();
    std::error_code ec;
    if (!fs::exists(path, ec) || ec) return;
    const auto fileSize = fs::file_size(path, ec);
    if (ec || fileSize == 0 || fileSize > 32768) return;

    try {
        std::ifstream in(path);
        if (!in.is_open()) return;
        nlohmann::json j;
        in >> j;
        if (!j.is_object() || !j.contains("dismissed") || !j["dismissed"].is_array()) return;
        for (const auto& item : j["dismissed"]) {
            if (item.is_string()) {
                const std::string id = item.get<std::string>();
                if (!id.empty() && id.size() <= 64 && m_dismissedIds.size() < kMaxDismissedIds) {
                    m_dismissedIds.insert(id);
                }
            }
        }
    } catch (...) {
    }
}

void RemoteConfig::WorkerState::SaveDismissedLocked() const {
    try {
        Storage::InitializeEnvironment();
        const std::string path = DismissedFilePath();
        const fs::path fsPath(path);
        if (fsPath.has_parent_path()) {
            std::error_code ec;
            fs::create_directories(fsPath.parent_path(), ec);
        }
        nlohmann::json arr = nlohmann::json::array();
        for (const auto& id : m_dismissedIds) {
            arr.push_back(id);
        }
        const nlohmann::json wrapper = {{"dismissed", std::move(arr)}};
        (void)Storage::WriteFileAtomically(fsPath, wrapper.dump());
    } catch (...) {
    }
}

void RemoteConfig::WorkerState::SetClockForTests(ClockFn clockFn) {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_clock = std::move(clockFn);
}

void RemoteConfig::WorkerState::SetCacheFilePathForTests(std::string path) {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_cacheFileOverride = std::move(path);
}

void RemoteConfig::WorkerState::SetDismissedFilePathForTests(std::string path) {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_dismissedFileOverride = std::move(path);
    m_dismissedLoaded = false;
}

void RemoteConfig::WorkerState::SetSnapshotForTests(const RemoteConfigData& data) {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_snapshot = data;
    m_hasCachedSnapshot = true;
    m_lastFetchedAt = NowUnix();
    m_version.fetch_add(1, std::memory_order_release);
}

void RemoteConfig::ResetForTests() {
    Shutdown();
    if (m_detached) return;
    std::lock_guard<std::mutex> lock(m_state->m_mutex);
    m_state->m_snapshot = RemoteConfigData{};
    m_state->m_lastFetchedAt = 0;
    m_state->m_hasCachedSnapshot = false;
    m_state->m_dismissedIds.clear();
    m_state->m_dismissedLoaded = false;
    m_state->m_clock = nullptr;
    m_state->m_cacheFileOverride.clear();
    m_state->m_dismissedFileOverride.clear();
    m_state->m_version.fetch_add(1, std::memory_order_release);
}
