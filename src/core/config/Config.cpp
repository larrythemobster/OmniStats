#include "core/config/Config.hpp"
#include "core/config/ConfigSchema.hpp"
#include "core/config/SecretStore.hpp"
#include "utils/Storage.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <condition_variable>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iomanip>
#include <iostream>
#include <limits>
#include <mutex>
#include <nlohmann/json.hpp>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <type_traits>
#include <vector>

namespace fs = std::filesystem;

namespace Config {
    static ConfigData Current;
    static std::shared_mutex Mutex;
    static SecretStore s_secretStore;

    // Load and save take the file lock before Mutex. Updates never wait on a disk write.
    static std::mutex s_fileMutex;
    static std::condition_variable_any s_saverCv;
    static std::atomic<SaveState> s_saveState{SaveState::Saved};
    static uint64_t s_saveGeneration = 0;
    static unsigned s_failures = 0;
    static constexpr unsigned kAttemptLimit = 3;
    static std::atomic<uint64_t> s_revision{1};
    static std::atomic<HWND> s_revisionNotificationWindow{nullptr};
    static std::mutex s_revisionMutex;
    static std::vector<std::weak_ptr<const std::function<void()>>> s_revisionSubscribers;
    static LoadProblem s_loadProblem = LoadProblem::None;
    static std::mutex s_lifecycleMutex;
    static std::jthread s_saveThread;

    ConfigData Read() {
        std::shared_lock<std::shared_mutex> lock(Mutex);
        return Current;
    }

    bool ReadFlag(bool ConfigData::* flag) {
        std::shared_lock lock(Mutex);
        return Current.*flag;
    }

    bool HasAccountRefreshToken() {
        std::shared_lock lock(Mutex);
        return !Current.account_refresh_token.empty();
    }

    uint64_t Revision() {
        return s_revision.load(std::memory_order_acquire);
    }

    void SetRevisionNotificationWindow(HWND window) {
        s_revisionNotificationWindow.store(window);
    }

    RevisionSubscription SubscribeToRevision(std::function<void()> wake) {
        auto subscription = std::make_shared<const std::function<void()>>(std::move(wake));
        std::lock_guard lock(s_revisionMutex);
        std::erase_if(s_revisionSubscribers, [](const auto& subscriber) { return subscriber.expired(); });
        s_revisionSubscribers.emplace_back(subscription);
        return subscription;
    }

    static void WakeWindow() {
        if (const auto window = s_revisionNotificationWindow.load()) {
            PostMessageW(window, RevisionChangedMessage, 0, 0);
        }
    }

    static void PublishRevision() {
        s_revision.fetch_add(1, std::memory_order_release);
        WakeWindow();
        std::lock_guard lock(s_revisionMutex);
        std::erase_if(s_revisionSubscribers, [](const auto& subscriber) {
            if (const auto wake = subscriber.lock()) {
                (*wake)();
                return false;
            }
            return true;
        });
    }

    SaveState GetSaveState() {
        return s_saveState.load();
    }

    static void SetSaveStateLocked(SaveState state) {
        if (s_saveState.exchange(state) == state) return;
        WakeWindow();
        s_saverCv.notify_one();
    }

    static void MarkPendingSaveLocked() {
        if (GetSaveState() == SaveState::Blocked) return;
        ++s_saveGeneration;
        s_failures = 0;
        SetSaveStateLocked(SaveState::Saving);
    }

    static std::string GetConfigPath() {
        return Storage::GetDataDirectory() + "config.json";
    }

    static bool SavePendingLocked(std::unique_lock<std::shared_mutex>& lock, SecretStore& secrets) {
        if (GetSaveState() == SaveState::Blocked) return false;
        if (GetSaveState() == SaveState::Saved) return true;
        const auto generation = s_saveGeneration;
        bool saved = false;
        try {
            SecretStore::SaveBatch batch(secrets);
            const auto text = ConfigSchema::Encode(Current, secrets).dump(4);
            const fs::path path(GetConfigPath());
            lock.unlock();
            if (Storage::WriteFileAtomically(path, text)) {
                saved = batch.Commit();
            } else {
                const DWORD error = GetLastError();
                std::cerr << "[Config] Failed to write config.json. Error=" << error << "\n";
            }
        } catch (const std::exception& e) {
            std::cerr << "[Config] Failed to save config: " << e.what() << "\n";
        }
        if (!lock.owns_lock()) lock.lock();
        // A newer request may have arrived while the file was being replaced.
        if (generation == s_saveGeneration) {
            if (!saved) ++s_failures;
            SetSaveStateLocked(saved ? SaveState::Saved : SaveState::Failed);
        }
        return saved;
    }

    static void FlushPending() {
        std::lock_guard file(s_fileMutex);
        std::unique_lock lock(Mutex);
        SavePendingLocked(lock, s_secretStore);
    }

    void InitSaver() {
        std::lock_guard lifecycle(s_lifecycleMutex);
        if (s_saveThread.joinable()) return;
        s_saveThread = std::jthread([](std::stop_token stop) {
            const auto ready = [] {
                return GetSaveState() == SaveState::Saving ||
                       (GetSaveState() == SaveState::Failed && s_failures < kAttemptLimit);
            };
            std::unique_lock lock(Mutex);
            while (s_saverCv.wait(lock, stop, ready)) {
                const auto failures = s_failures;
                const auto delay = std::chrono::milliseconds(500u << failures);
                if (s_saverCv.wait_for(lock, stop, delay, [&] { return !ready() || s_failures != failures; }))
                    continue;
                if (stop.stop_requested()) break;
                lock.unlock();
                FlushPending();
                lock.lock();
            }
        });
    }

    void ShutdownSaver() {
        std::lock_guard lifecycle(s_lifecycleMutex);
        if (!s_saveThread.joinable()) return;
        s_saveThread.request_stop();
        s_saveThread.join();
        // One final attempt, even after automatic retries have stopped.
        FlushPending();
    }

    void Update(std::function<void(ConfigData&)> fn, bool saveToDisk) {
        std::unique_lock<std::shared_mutex> lock(Mutex);
        const bool dashboard = Current.second_monitor_mode;
        const bool sharing = Current.optin_summaries;
        if (fn) fn(Current);
        if (sharing && !Current.optin_summaries) Current.optin_install_id.clear();
        if (Current.onboarding_checklist_pending && dashboard != Current.second_monitor_mode)
            Current.onboarding_layout_chosen = true;

        ConfigSchema::NormalizeLobbyRanks(Current);

        if (!Current.last_primary_id.empty()) {
            if (std::find(Current.known_primary_ids.begin(), Current.known_primary_ids.end(), Current.last_primary_id) == Current.known_primary_ids.end()) {
                Current.known_primary_ids.push_back(Current.last_primary_id);
            }
        }
        Current.match_summary_seconds = std::clamp(Current.match_summary_seconds, 5, 60);
        for (auto& container : Current.overlay_layout.containers) {
            OverlayLayout::Sanitize(container.visibility);
        }
        if (saveToDisk) MarkPendingSaveLocked();
        PublishRevision();
    }

    static std::optional<std::string> ReadConfigText(const std::string& path) {
        for (int attempt = 0; attempt < 5; ++attempt) {
            if (attempt > 0) std::this_thread::sleep_for(std::chrono::milliseconds(100));
            std::ifstream file(fs::path(path), std::ios::binary);
            if (!file.is_open()) continue;
            std::ostringstream text;
            text << file.rdbuf();
            if (!file.bad()) return text.str();
        }
        return std::nullopt;
    }

    void Load() {
        Load(s_secretStore);
    }

    enum class SaveAfterLoad { None,
                               Deferred,
                               Immediate,
                               Blocked };

    static SaveAfterLoad LoadLocked(SecretStore& secrets) {
        const std::string configFile = GetConfigPath();
        std::error_code existsEc;
        s_loadProblem = LoadProblem::None;
        const bool exists = fs::exists(configFile, existsEc);
        if (!exists && !existsEc) {
            ConfigSchema::ResetPreservedThemes();
            std::cout << "[Config] No config found. Creating default config.\n";
            Current = ConfigData{};
            secrets.Reset();
            return SaveAfterLoad::Immediate;
        }

        const std::optional<std::string> text = exists ? ReadConfigText(configFile) : std::nullopt;
        if (!text) {
            std::cout << "[Config] config.json could not be read. Using defaults and leaving the file untouched.\n";
            s_loadProblem = LoadProblem::Unreadable;
            ConfigSchema::ResetPreservedThemes();
            Current = ConfigData{};
            secrets.Reset();
            return SaveAfterLoad::Blocked;
        }

        try {
            nlohmann::json j = nlohmann::json::parse(*text);
            if (!j.is_object()) throw std::invalid_argument("Configuration must be a JSON object");

            Current = ConfigData{};
            secrets.Reset();
            bool needsSave = false;
            bool needsLegacyMigration = false;

            ConfigSchema::Decode(j, Current, secrets, needsSave, needsLegacyMigration);
            if (const auto legacy = j.find("check_stats_api_config_on_startup"); legacy != j.end()) {
                if (!j.contains("stats_api_startup_behavior") && legacy->is_boolean() && !legacy->get<bool>())
                    Current.stats_api_startup_behavior = "never";
                needsSave = true;
            }

            if (j.contains("gamepad_overlay")) {
                bool migrated = false;
                if (j.contains("controller_default_back_migrated") && j["controller_default_back_migrated"].is_boolean()) {
                    migrated = j["controller_default_back_migrated"].get<bool>();
                }
                if (!migrated && Current.gamepad_overlay == 6) {
                    std::cout << "[Config] Migrating controller overlay bind from Start(6) to Back(4).\n";
                    Current.gamepad_overlay = 4;
                    needsSave = true;
                }
            } else {
                Current.gamepad_overlay = 4;
                needsSave = true;
            }

            if ((!j.contains("custom_api_key") || !j["custom_api_key"].is_string()) &&
                j.contains("pro_api_key") && j["pro_api_key"].is_string()) {
                secrets.LoadSecretField("custom_api_key", j["pro_api_key"].get<std::string>(), Current.custom_api_key, needsLegacyMigration, Current.credentials_decryption_failed);
                if (!Current.custom_api_key.empty()) needsLegacyMigration = true;
            }
            if ((!j.contains("custom_api_enabled") || !j["custom_api_enabled"].is_boolean()) &&
                j.contains("pro_account_enabled") && j["pro_account_enabled"].is_boolean()) {
                Current.custom_api_enabled = j["pro_account_enabled"].get<bool>();
            }

            if (!j.contains("onboarding_completed") || !j["onboarding_completed"].is_boolean()) {
                Current.onboarding_completed = !Current.privacy_policy_accepted_version.empty();
            }

            const auto nonEmptyJsonString = [&](const char* key) {
                return j.contains(key) && j[key].is_string() && !j[key].get<std::string>().empty();
            };
            const bool existingInstall =
                (j.contains("onboarding_completed") && j["onboarding_completed"].is_boolean() && j["onboarding_completed"].get<bool>()) ||
                nonEmptyJsonString("privacy_policy_accepted_version") ||
                nonEmptyJsonString("client_uuid") ||
                nonEmptyJsonString("last_primary_id") ||
                j.contains("overlay_layout") ||
                j.contains("dashboard_layout");

            if (!j.contains("match_summary_seconds") || !j["match_summary_seconds"].is_number_integer() ||
                j["match_summary_seconds"].get<long double>() < (std::numeric_limits<int>::lowest)() ||
                j["match_summary_seconds"].get<long double>() > (std::numeric_limits<int>::max)()) {
                Current.match_summary_seconds = existingInstall ? 30 : 20;
            }

            if (!j.contains("graph_mmr_category") || !j["graph_mmr_category"].is_string() ||
                !ConfigSchema::IsGraphMmrCategory(j["graph_mmr_category"].get<std::string>())) {
                Current.graph_mmr_category = ConfigSchema::IsGraphMmrCategory(Current.mmr_category) ? Current.mmr_category : "2v2";
                needsSave = true;
            }
            if (!j.contains("graph_follow_current_playlist") || !j["graph_follow_current_playlist"].is_boolean()) {
                Current.graph_follow_current_playlist = Current.auto_switch_mmr_category;
                needsSave = true;
            }
            if (!j.contains("rank_progress_mmr_category") || !j["rank_progress_mmr_category"].is_string() ||
                !ConfigSchema::IsKnownMmrCategory(j["rank_progress_mmr_category"].get<std::string>())) {
                Current.rank_progress_mmr_category = j.contains("rank_progress_mmr_category") ? "2v2" : (ConfigSchema::IsKnownMmrCategory(Current.mmr_category) ? Current.mmr_category : "2v2");
                needsSave = true;
            }
            if (!j.contains("rank_progress_follow_current_playlist") || !j["rank_progress_follow_current_playlist"].is_boolean()) {
                Current.rank_progress_follow_current_playlist = Current.auto_switch_mmr_category;
                needsSave = true;
            }
            if (const int minutes = Current.tournament_reminder_minutes; minutes % 5 != 0) {
                Current.tournament_reminder_minutes = 10;
            }

            if (j.contains("check_for_updates")) {
                needsSave = true;
            }

            if (!j.contains("overlay_layout")) {
                Current.overlay_layout = OverlayLayout::DefaultOverlayLayout();
                if (existingInstall) {
                    for (auto& c : Current.overlay_layout.containers) {
                        c.visibility = OverlayLayout::ContainerConfig::Visibility{};
                    }
                }
            }

            ConfigSchema::NormalizeLobbyRanks(Current);

            bool saveNow = Current.themeBg.a < 0.01f;
            if (saveNow) Current.themeBg.a = 0.85f;

            if (needsLegacyMigration) {
                const std::vector<std::pair<std::string, std::string>> secretsToMigrate = {
#define CONFIG_FIELD(type, name, initial, ...)
#define CONFIG_SECRET(name) {#name, Current.name},
#include "core/config/ConfigFields.inl"
#undef CONFIG_SECRET
#undef CONFIG_FIELD
                };
                if (secrets.MigrateLegacySecrets(secretsToMigrate)) {
                    saveNow = true;
                } else {
                    needsSave = true;
                    std::cerr << "[Config] Legacy credential migration encryption failed. Plaintext will not be rewritten.\n";
                }
            }

            std::cout << "[Config] Loaded config.json successfully.\n";
            if (saveNow) return SaveAfterLoad::Immediate;
            return needsSave ? SaveAfterLoad::Deferred : SaveAfterLoad::None;

        } catch (const std::exception& e) {
            std::cout << "[Config] Failed to parse config.json: " << e.what() << "\n";
            std::error_code ec;
            fs::rename(configFile, configFile + ".corrupt", ec);
            s_loadProblem = ec ? LoadProblem::Unreadable : LoadProblem::Damaged;
            ConfigSchema::ResetPreservedThemes();
            Current = ConfigData{};
            secrets.Reset();
            return ec ? SaveAfterLoad::Blocked : SaveAfterLoad::Immediate;
        }
    }

    void Load(SecretStore& secrets) {
        std::lock_guard file(s_fileMutex);
        std::unique_lock lock(Mutex);
        const auto save = LoadLocked(secrets);
        s_failures = 0;
        SetSaveStateLocked(save == SaveAfterLoad::Blocked ? SaveState::Blocked
                           : save == SaveAfterLoad::None  ? SaveState::Saved
                                                          : SaveState::Saving);
        PublishRevision();
        if (save == SaveAfterLoad::Immediate) SavePendingLocked(lock, secrets);
    }

    LoadProblem LastLoadProblem() {
        std::shared_lock lock(Mutex);
        return s_loadProblem;
    }

    bool Save() {
        return Save(s_secretStore);
    }

    bool Save(SecretStore& secrets) {
        std::lock_guard file(s_fileMutex);
        std::unique_lock lock(Mutex);
        MarkPendingSaveLocked();
        return SavePendingLocked(lock, secrets);
    }

    void RequestSave() {
        std::unique_lock lock(Mutex);
        MarkPendingSaveLocked();
    }

    LSTATUS SetWindowsAutoStart(bool enable, HKEY userRoot) {
        constexpr auto runKey = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
        HKEY key;
        LSTATUS result;
        if (enable) {
            std::wstring exePath(MAX_PATH, L'\0');
            const DWORD length = GetModuleFileNameW(nullptr, exePath.data(), static_cast<DWORD>(exePath.size()));
            if (!length) return GetLastError();
            // Windows Run entries are limited to 260 characters including quotes.
            if (length + 2 > MAX_PATH) return ERROR_FILENAME_EXCED_RANGE;
            exePath.resize(length);
            const std::wstring command = L"\"" + exePath + L"\"";
            result = RegCreateKeyExW(userRoot, runKey, 0, nullptr, 0, KEY_SET_VALUE, nullptr, &key, nullptr);
            if (result != ERROR_SUCCESS) return result;
            result = RegSetValueExW(key, L"OmniStats", 0, REG_SZ, reinterpret_cast<const BYTE*>(command.c_str()),
                                    static_cast<DWORD>((command.size() + 1) * sizeof(wchar_t)));
        } else {
            result = RegOpenKeyExW(userRoot, runKey, 0, KEY_SET_VALUE, &key);
            if (result == ERROR_FILE_NOT_FOUND || result == ERROR_PATH_NOT_FOUND) return ERROR_SUCCESS;
            if (result != ERROR_SUCCESS) return result;
            result = RegDeleteValueW(key, L"OmniStats");
            if (result == ERROR_FILE_NOT_FOUND) result = ERROR_SUCCESS;
        }
        RegCloseKey(key);
        return result;
    }

} // namespace Config
