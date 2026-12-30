#pragma once
#include <array>
#include "core/game/MmrCategories.hpp"
#include <string>
#include <cstdint>
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
// rpcndr.h (included transitively via windows.h) defines 'small' as a macro that
// collides with field names. Undefine it after windows.h is fully processed.
#ifdef small
#undef small
#endif
#include <memory>
#include <shared_mutex>
#include <vector>
#include "ui/config/DashboardLayoutConfig.hpp"
#include "ui/config/LayoutPresets.hpp"
#include "ui/config/OverlayLayoutConfig.hpp"
#include "core/config/Themes.hpp"

// Holds all user preferences
struct ConfigData {
#define CONFIG_FIELD(type, name, initial, ...) type name = initial;
#define CONFIG_SECRET(name) std::string name;
#include "core/config/ConfigFields.inl"
#undef CONFIG_SECRET
#undef CONFIG_FIELD

    std::vector<std::string> known_primary_ids; // previously used/seen accounts for faster identity detection

    bool credentials_decryption_failed = false;

    // Theme colors
    ColorRGBA themeBg = {0.05254244804382324f, 0.05254244804382324f, 0.05254244804382324f, 0.9843137264251709f};
    ColorRGBA themeSettingsPanel = {0.048387110233306885f, 0.048387110233306885f, 0.048387110233306885f, 1.00f};
    // Dashboard top bar and graph panel: shades of black, kept independent of
    // the main background so both read as their own layer.
    ColorRGBA themeTopbar = {0.05098039284348488f, 0.05098039284348488f, 0.05098039284348488f, 1.00f};
    ColorRGBA themeGraphPanel = {0.03921568766236305f, 0.03921568766236305f, 0.03921568766236305f, 1.00f};
    ColorRGBA themeText = {0.9200000166893005f, 0.9399999976158142f, 0.9599999785423279f, 1.00f};
    ColorRGBA themeAccent = {0.4646187424659729f, 0.0f, 0.0f, 1.00f};
    ColorRGBA themeWin = {46.0f / 255, 204.0f / 255, 113.0f / 255, 1.00f};
    ColorRGBA themeLoss = {1.00f, 82.0f / 255, 82.0f / 255, 1.00f};
    ColorRGBA themeDim = {138.0f / 255, 148.0f / 255, 161.0f / 255, 1.00f};
    ColorRGBA themeMuted = {0.6499999761581421f, 0.699999988079071f, 0.75f, 1.00f};
    ColorRGBA themeGraphLine = {0.20201940834522247f, 0.36447927355766296f, 0.7056452035903931f, 1.00f};
    ColorRGBA themeGraphBaseline = {0.913241446018219f, 0.9516128897666931f, 0.0f, 1.00f};

    // Component background colors
    ColorRGBA themeRosterCard = {0.05635613203048706f, 0.05635613203048706f, 0.05635613203048706f, 0.75f};
    ColorRGBA themeRosterCardSelf = {0.054901961237192154f, 0.054901961237192154f, 0.054901961237192154f, 0.7490196228027344f};
    ColorRGBA themeScoutTag = {0.2654656767845154f, 0.02215452492237091f, 0.041800737380981445f, 1.00f};
    ColorRGBA themeStatBox = {0.054901961237192154f, 0.054901961237192154f, 0.054901961237192154f, 0.7490196228027344f};
    ColorRGBA themeMatchRow = {0.06927955150604248f, 0.06927955150604248f, 0.06927955150604248f, 0.7490196228027344f};
    ColorRGBA themeMatchRowAlt = {0.05098039284348488f, 0.05098039284348488f, 0.05098039284348488f, 0.9843137264251709f};
    ColorRGBA themePrimaryButton = {themeAccent.r * 0.62f, themeAccent.g * 0.62f, themeAccent.b * 0.62f, 1};
    ColorRGBA themePrimaryBorder = themeAccent;
    ColorRGBA themePrimaryHover = themePrimaryButton;
    ColorRGBA themePrimaryPressed = themePrimaryButton;
    ColorRGBA themeButtonText = themeText;
    ColorRGBA themeButtonBg = {37.0f / 255, 37.0f / 255, 37.0f / 255, 1};
    ColorRGBA themeButtonBorder = {57.0f / 255, 57.0f / 255, 57.0f / 255, 1};
    ColorRGBA themeButtonHover = {48.0f / 255, 48.0f / 255, 48.0f / 255, 1};
    ColorRGBA themeInputBg = {18.0f / 255, 18.0f / 255, 18.0f / 255, 1};
    ColorRGBA themeInputBorder = {59.0f / 255, 59.0f / 255, 59.0f / 255, 1};
    ColorRGBA themeInputText = themeText;
    ColorRGBA themeBorder = {themeText.r, themeText.g, themeText.b, 0.10f};
    ColorRGBA themeSelection = {themeAccent.r * 0.28f, themeAccent.g * 0.28f, themeAccent.b * 0.28f, 0.95f};
    ColorRGBA themeRowHover = {238.0f / 255, 241.0f / 255, 245.0f / 255, 13.0f / 255};
    ColorRGBA themeBadgeBg = {20.0f / 255, 20.0f / 255, 20.0f / 255, 204.0f / 255};
    ColorRGBA themeGraphGrid = {105.0f / 255, 114.0f / 255, 128.0f / 255, 64.0f / 255};
    ColorRGBA themeButtonPressed = {28.0f / 255, 28.0f / 255, 28.0f / 255, 1};
    std::vector<Themes::SavedTheme> custom_themes;
    bool custom_themes_unreadable = false;
    std::array<bool, PlaylistMetadata::kRatingModes.size()> lobby_rank_columns = [] {
        std::array<bool, PlaylistMetadata::kRatingModes.size()> columns{};
        for (const auto& mode : PlaylistMetadata::kRatingModes) {
            columns[static_cast<size_t>(mode.category)] = *mode.lobbySetting && !mode.extra;
        }
        return columns;
    }();

    bool& LobbyRankColumn(MmrCategory category) {
        return lobby_rank_columns[static_cast<size_t>(category)];
    }
    bool LobbyRankColumn(MmrCategory category) const {
        return lobby_rank_columns[static_cast<size_t>(category)];
    }
    bool ShowsLobbyRankColumn(const PlaylistMetadata::RatingMode& mode) const {
        return *mode.lobbySetting && (!mode.extra || show_extra_playlists) && LobbyRankColumn(mode.category);
    }
    MmrCategory VisibleMmrCategory(MmrCategory selected, MmrCategory fallback) const {
        return !show_extra_playlists && IsExtraMmrCategory(selected) ? fallback : selected;
    }

    static constexpr std::array CardTextPercentOptions{75, 85, 100, 110, 125, 150};
    using CardTextSizes = std::array<int, static_cast<size_t>(DashboardLayout::WidgetId::Tournaments) + 1>;
    CardTextSizes card_text_percent = [] {
        CardTextSizes sizes{};
        sizes.fill(100);
        return sizes;
    }();

    static constexpr int NormalizeCardTextPercent(int percent) {
        for (const int option : CardTextPercentOptions)
            if (option == percent) return percent;
        return 100;
    }

    int CardTextPercent(DashboardLayout::WidgetId widget) const {
        return NormalizeCardTextPercent(card_text_percent[static_cast<size_t>(widget)]);
    }

    DashboardLayout::LayoutConfig dashboard_layout = DashboardLayout::DefaultLayout();
    OverlayLayout::LayoutConfig overlay_layout = OverlayLayout::DefaultOverlayLayout();
    std::shared_ptr<const LayoutPresets::Profiles<DashboardLayout::LayoutConfig>> dashboard_profiles;
    std::shared_ptr<const LayoutPresets::Profiles<OverlayLayout::LayoutConfig>> overlay_profiles;

    void ResetThemeColors() {
        Themes::Apply(*this, Themes::Read(ConfigData{}));
    }
    void ResetLayouts() {
        const ConfigData defaults;
        dashboard_layout = defaults.dashboard_layout;
        overlay_layout = defaults.overlay_layout;
        dashboard_profiles.reset();
        overlay_profiles.reset();
        session_view_x = defaults.session_view_x;
        session_view_y = defaults.session_view_y;
        match_summary_x = defaults.match_summary_x;
        match_summary_y = defaults.match_summary_y;
    }
    void ResetFonts() {
        font_ui.clear();
        font_mono.clear();
        font_display.clear();
    }

    void ResetThemeAndLayout() {
        ResetThemeColors();
        ResetFonts();
        ResetLayouts();
    }
};

#include <functional>
class SecretStore;
namespace Config {
    inline constexpr const char* CurrentPrivacyPolicyVersion = "2026-12-25";
    inline constexpr const char* CurrentTermsVersion = "2026-12-21";

    inline bool HasCurrentConsent(const ConfigData& config) {
        return config.privacy_policy_accepted_version == CurrentPrivacyPolicyVersion &&
               config.terms_accepted_version == CurrentTermsVersion;
    }

    // Safely reads a point-in-time snapshot of the configuration under a shared lock
    ConfigData Read();
    bool ReadFlag(bool ConfigData::* flag);
    bool HasAccountRefreshToken();

    // Monotonic in-process revision. Readers can cheaply avoid copying the full
    // ConfigData object every render frame when nothing has changed.
    uint64_t Revision();

    inline constexpr UINT RevisionChangedMessage = WM_APP + 0x200;
    void SetRevisionNotificationWindow(HWND window);
    // Keep the returned subscription alive; callbacks may only signal waiters.
    using RevisionSubscription = std::shared_ptr<const std::function<void()>>;
    RevisionSubscription SubscribeToRevision(std::function<void()> wake);

    // Safely updates the configuration under an exclusive lock and saves to disk
    void Update(std::function<void(ConfigData&)> fn, bool saveToDisk = true);

    bool ApplyControl(ConfigData& config, std::string_view key, const std::string& value, bool checked);
    uint64_t RenderScalarHash(const ConfigData& config);

    // Loads data/config.json from disk (or creates it with defaults if missing)
    void Load();
    enum class LoadProblem { None,
                             // reset to defaults, with the old file kept as config.json.corrupt
                             Damaged,
                             // defaults in use and nothing is saved, so the file stays as it was
                             Unreadable };
    LoadProblem LastLoadProblem();
    void Load(SecretStore& secrets);

    // Initializes the background thread for saving config to disk asynchronously
    void InitSaver();

    // Shuts down the background save thread safely
    void ShutdownSaver();

    enum class SaveState { Saved,
                           Saving,
                           Failed,
                           Blocked };
    SaveState GetSaveState();

    // False if any part of the requested snapshot could not be saved.
    bool Save();
    bool Save(SecretStore& secrets);

    // Requests an asynchronous save without blocking the caller
    void RequestSave();

    // Sets or removes the Windows registry key for running on startup
    [[nodiscard]] LSTATUS SetWindowsAutoStart(bool enable, HKEY userRoot = HKEY_CURRENT_USER);
}
