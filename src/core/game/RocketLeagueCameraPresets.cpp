#include "core/game/RocketLeagueCameraPresets.hpp"

#include "core/config/StatsApiConfig.hpp"
#include "core/game/RocketLeagueCameraSave.hpp"
#include "utils/Storage.hpp"

#include <windows.h>
#include <objbase.h>

#include <algorithm>
#include <chrono>
#include <fstream>
#include <optional>
#include <string_view>
#include <vector>

namespace RocketLeagueCameraPresets {
    namespace {
        namespace fs = std::filesystem;
        constexpr std::size_t kMaxSaveSize = 32 * 1024 * 1024;
        constexpr std::size_t kMaxPresetSize = 16 * 1024;
        constexpr auto kCloseGame = "Close Rocket League before transferring camera settings.";
        constexpr auto kNoAccount = "No account save found. Open Rocket League on the intended account, reach the main menu, then quit.";
        constexpr auto kUnsupportedSave = "OmniStats couldn't read the Rocket League camera save. No game files were changed.";

        struct Slot {
            fs::path path;
            fs::file_time_type modified;
            bool operator==(const Slot&) const = default;
        };

        struct AccountSaves {
            fs::path loadedPath;
            std::vector<Slot> slots;
            bool operator==(const AccountSaves&) const = default;
        };

        struct Update {
            const Slot& slot;
            std::string original;
            std::string changed;
        };

        struct WorkDirectory {
            fs::path path;
            bool keep = false;
            ~WorkDirectory() {
                if (path.empty() || keep) return;
                std::error_code ec;
                fs::remove_all(path, ec);
            }
        };

        fs::path FromUtf8(const std::string& path) {
            return fs::path(std::u8string(path.begin(), path.end()));
        }

        bool IsPresetFile(const fs::path& path) {
            return _wcsicmp(path.extension().c_str(), L".json") == 0;
        }

        std::optional<std::string> ReadFile(const fs::path& path, std::size_t limit) {
            std::ifstream in(path, std::ios::binary | std::ios::ate);
            const std::streamoff size = in.tellg();
            if (size < 0 || size > static_cast<std::streamoff>(limit)) return std::nullopt;
            std::string bytes(static_cast<std::size_t>(size), '\0');
            in.seekg(0);
            if (!in.read(bytes.data(), static_cast<std::streamsize>(size))) return std::nullopt;
            return bytes;
        }

        template <class Char>
        bool IsDigit(Char value) {
            return value >= '0' && value <= '9';
        }

        template <class Char>
        std::basic_string_view<Char> AccountStem(std::basic_string_view<Char> slotStem) {
            const auto sep = slotStem.rfind(static_cast<Char>('_'));
            if (sep != slotStem.npos && sep + 1 < slotStem.size() &&
                std::ranges::all_of(slotStem.substr(sep + 1), IsDigit<Char>)) return slotStem.substr(0, sep);
            return slotStem;
        }

        fs::path LastLoadedPath(const fs::path& gameDir) {
            constexpr std::string_view marker = "SaveGame: Load Player.ControllerId=(0) SaveFileName=(";
            constexpr std::string_view relativePrefix = "..\\..\\TAGame\\";
            std::ifstream log(gameDir / L"Logs" / L"Launch.log");
            std::string line;
            fs::path result;
            while (std::getline(log, line)) {
                const auto found = line.find(marker);
                if (found == std::string::npos) continue;
                result.clear();
                const auto first = found + marker.size();
                const auto last = line.find(')', first);
                if (last == std::string::npos) continue;
                std::string_view path(line.data() + first, last - first);
                if (!path.starts_with(relativePrefix)) continue;
                path.remove_prefix(relativePrefix.size());
                const auto slash = path.find('\\');
                if (slash == std::string_view::npos) continue;
                const auto store = path.substr(0, slash);
                if (store != "SaveDataEpic" && store != "SaveData") continue;
                constexpr std::string_view directory = "\\DBE_Production\\";
                const auto remainder = path.substr(slash);
                if (!remainder.starts_with(directory) || !remainder.ends_with(".save")) continue;
                const auto file = remainder.substr(directory.size());
                if (file.size() <= 5 || file.size() > 85) continue;
                const auto slotStem = file.substr(0, file.size() - 5);
                const auto account = AccountStem(slotStem);
                if (!account.empty() && std::ranges::all_of(account, [](char c) {
                        return IsDigit(c) || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '-';
                    })) result = gameDir / fs::path(path);
            }
            return result;
        }

        std::optional<AccountSaves> FindAccountSaves(const fs::path& gameDir) {
            if (gameDir.empty()) return std::nullopt;
            AccountSaves saves{LastLoadedPath(gameDir), {}};
            if (saves.loadedPath.empty()) return std::nullopt;
            const auto loadedStem = saves.loadedPath.stem().native();
            const auto account = AccountStem(std::wstring_view(loadedStem));
            std::error_code ec;
            for (fs::directory_iterator iter(saves.loadedPath.parent_path(), ec), end; !ec && iter != end; iter.increment(ec)) {
                const auto& entry = *iter;
                if (entry.path().extension() != L".save") continue;
                const auto stem = entry.path().stem().native();
                const auto slotAccount = AccountStem(std::wstring_view(stem));
                if (slotAccount != account) continue;
                if (entry.symlink_status(ec).type() != fs::file_type::regular || ec) return std::nullopt;
                const auto modified = entry.last_write_time(ec);
                if (ec) return std::nullopt;
                saves.slots.push_back({entry.path(), modified});
            }
            if (ec || saves.slots.empty()) return std::nullopt;
            std::ranges::sort(saves.slots, [&](const Slot& a, const Slot& b) {
                if (a.modified != b.modified) return a.modified > b.modified;
                const bool aLoaded = a.path == saves.loadedPath;
                const bool bLoaded = b.path == saves.loadedPath;
                if (aLoaded != bLoaded) return aLoaded;
                return a.path < b.path;
            });
            return saves;
        }

        fs::path CreateWorkDirectory(const fs::path& parent, std::wstring_view prefix = {}) {
            GUID guid{};
            wchar_t name[39]{};
            if (FAILED(CoCreateGuid(&guid)) || StringFromGUID2(guid, name, static_cast<int>(std::size(name))) <= 0) return {};
            auto path = parent / (std::wstring(prefix) + name);
            std::error_code ec;
            return fs::create_directory(path, ec) ? path : fs::path{};
        }

        bool WriteWithTimestamp(const fs::path& path, std::string_view bytes, fs::file_time_type modified) {
            if (!Storage::WriteFileAtomically(path, bytes)) return false;
            std::error_code ec;
            fs::last_write_time(path, modified, ec);
            return !ec;
        }

        Result ExportFrom(const fs::path& presetFile, const fs::path& gameDir) {
            if (!IsPresetFile(presetFile)) return {"Choose a .json file for the camera preset.", false};
            if (StatsApiConfig::IsRocketLeagueRunning()) return {kCloseGame, false};
            const auto account = FindAccountSaves(gameDir);
            if (!account) return {kNoAccount, false};
            const auto save = ReadFile(account->slots.front().path, kMaxSaveSize);
            if (!save) return {kUnsupportedSave, false};
            const auto preset = RocketLeagueCameraSave::ExportPreset(*save);
            if (!preset) return {kUnsupportedSave, false};
            if (!Storage::WriteFileAtomically(presetFile, *preset)) return {"Couldn't write the camera preset. Choose a writable location.", false};
            return {"Camera preset exported.", true};
        }

        Result ImportInto(const fs::path& presetFile, const fs::path& gameDir, const fs::path& backupRoot) {
            if (StatsApiConfig::IsRocketLeagueRunning()) return {kCloseGame, false};
            const auto preset = IsPresetFile(presetFile) ? ReadFile(presetFile, kMaxPresetSize) : std::nullopt;
            if (!preset || !RocketLeagueCameraSave::IsValidPreset(*preset)) return {"Choose a valid OmniStats camera preset (.json).", false};
            const auto account = FindAccountSaves(gameDir);
            if (!account) return {kNoAccount, false};
            std::vector<Update> updates;
            updates.reserve(account->slots.size());
            for (const auto& slot : account->slots) {
                auto original = ReadFile(slot.path, kMaxSaveSize);
                if (!original) return {kUnsupportedSave, false};
                auto changed = RocketLeagueCameraSave::ApplyPreset(*original, *preset);
                if (!changed) return {kUnsupportedSave, false};
                updates.push_back({slot, std::move(*original), std::move(*changed)});
            }
            if (std::ranges::all_of(updates, [](const auto& file) { return file.original == file.changed; }))
                return {"This account already uses the selected camera preset.", true};

            std::error_code ec;
            fs::create_directories(backupRoot, ec);
            WorkDirectory backup{ec ? fs::path{} : CreateWorkDirectory(backupRoot)};
            if (backup.path.empty()) return {"Couldn't create a camera save backup. No game files were changed.", false};
            for (const auto& update : updates) {
                if (!WriteWithTimestamp(backup.path / update.slot.path.filename(), update.original, update.slot.modified))
                    return {"Couldn't back up the camera saves. No game files were changed.", false};
            }

            WorkDirectory staged{CreateWorkDirectory(account->loadedPath.parent_path(), L".omnistats-camera-")};
            if (staged.path.empty()) return {"Couldn't stage the camera saves. No game files were changed.", false};
            // Give the launcher new timestamps without changing which rotating slot is newest.
            const auto newestTime = fs::file_time_type::clock::now();
            for (std::size_t i = 0; i < updates.size(); ++i) {
                const auto& update = updates[i];
                const auto time = newestTime - std::chrono::milliseconds(static_cast<std::chrono::milliseconds::rep>(i));
                if (!WriteWithTimestamp(staged.path / update.slot.path.filename(), update.changed, time))
                    return {"Couldn't stage the camera saves. No game files were changed.", false};
            }
            if (FindAccountSaves(gameDir) != account) return {"The Rocket League save changed during import. Close the game and try again.", false};
            for (const auto& update : updates) {
                const auto snapshot = ReadFile(update.slot.path, kMaxSaveSize);
                if (!snapshot || *snapshot != update.original) return {"The Rocket League save changed during import. Close the game and try again.", false};
            }
            if (StatsApiConfig::IsRocketLeagueRunning()) return {kCloseGame, false};

            backup.keep = true;
            std::size_t replaced = 0;
            for (auto it = updates.rbegin(); it != updates.rend(); ++it, ++replaced) {
                const auto from = staged.path / it->slot.path.filename();
                if (MoveFileExW(from.c_str(), it->slot.path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) continue;
                bool restored = true;
                for (std::size_t i = updates.size() - replaced; i < updates.size(); ++i) {
                    const auto& update = updates[i];
                    const auto snapshot = ReadFile(update.slot.path, kMaxSaveSize);
                    if (!snapshot || *snapshot != update.changed || !WriteWithTimestamp(update.slot.path, update.original, update.slot.modified))
                        restored = false;
                }
                if (!restored) return {"Import couldn't finish or restore all saves. Backups are in your OmniStats data folder under camera-save-backups.", false};
                return {"Couldn't replace the camera saves. The original saves are unchanged.", false};
            }
            return {"Camera preset imported. Relaunch Rocket League on this account to use it.", true};
        }
    }

    Result Export(const fs::path& presetFile) {
        return ExportFrom(presetFile, FromUtf8(Storage::GetRocketLeagueTAGameDirectory()));
    }

    Result Import(const fs::path& presetFile) {
        return ImportInto(presetFile, FromUtf8(Storage::GetRocketLeagueTAGameDirectory()),
                          FromUtf8(Storage::GetDataDirectory()) / L"camera-save-backups");
    }
}
