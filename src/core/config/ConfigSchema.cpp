#include "core/config/ConfigSchema.hpp"
#include "core/game/MmrCategories.hpp"

#include "core/config/Config.hpp"
#include "core/config/SecretStore.hpp"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <functional>
#include <iostream>
#include <limits>
#include <nlohmann/json.hpp>
#include <optional>
#include <stdexcept>
#include <string_view>
#include <type_traits>

namespace ConfigSchema {
    bool IsKnownMmrCategory(const std::string& category) {
        return PlaylistMetadata::FindRatingMode(category) != nullptr;
    }

    bool IsGraphMmrCategory(const std::string& category) {
        return category != "best" && IsKnownMmrCategory(category);
    }

    bool IsExtraMmrCategory(const std::string& category) {
        return ::IsExtraMmrCategory(StringToMmrCategory(category));
    }

    void NormalizeLobbyRanks(ConfigData& config) {
        if (std::none_of(config.lobby_rank_columns.begin(), config.lobby_rank_columns.end(), [](bool enabled) { return enabled; })) {
            config.LobbyRankColumn(MmrCategory::TwoVTwo) = true;
        }
    }
}

namespace {
    using namespace ConfigSchema;

    static bool IsValidStreamingWidget(const std::string& value) {
        return value == "rank" || value == "mmr" || value == "session" || value == "history" ||
               value == "graph" || value == "match" || value == "lobby" || value == "streak";
    }

    static bool IsValidStreamingPlaylist(const std::string& value) {
        return value == "follow" || IsGraphMmrCategory(value);
    }

    static bool IsValidStreamingFont(const std::string& value) {
        return value == "theme" || value == "ui" || value == "mono" || value == "display";
    }

    static bool IsValidStreamingStyle(const std::string& value) {
        return value == "default" || value == "minimal" || value == "neon" || value == "broadcast";
    }

    static bool IsValidStreamingColor(const std::string& value) {
        if (value.empty()) return true;
        if (value.size() != 7 || value.front() != '#') return false;
        return std::all_of(value.begin() + 1, value.end(), [](char ch) {
            return (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f') || (ch >= 'A' && ch <= 'F');
        });
    }

    static bool IsValidStatsApiStartupBehavior(const std::string& value) {
        return value == "ask" || value == "auto_fix" || value == "never";
    }

    static bool IsValidBallchasingVisibility(const std::string& visibility) {
        return visibility == "private" || visibility == "unlisted" || visibility == "public";
    }

    static bool IsValidTournamentRegion(const std::string& region) {
        return region == "auto" || region == "US" || region == "EU" || region == "OCE" ||
               region == "SAM" || region == "ASIA" || region == "ME" || region == "SAF";
    }

    static nlohmann::json ColorToJson(const ColorRGBA& c) {
        return nlohmann::json::array({c.r, c.g, c.b, c.a});
    }

    static std::optional<ColorRGBA> ParseColor(const nlohmann::json& j) {
        if (!j.is_array() || j.size() < 4) return std::nullopt;
        for (size_t i = 0; i < 4; ++i) {
            if (!j[i].is_number()) return std::nullopt;
            const double component = j[i].get<double>();
            if (!std::isfinite(component) || component < 0.0 || component > 1.0) return std::nullopt;
        }
        return ColorRGBA{j[0].get<float>(), j[1].get<float>(), j[2].get<float>(), j[3].get<float>()};
    }

    template <typename T>
    static bool ReadLayoutField(const nlohmann::json& object, const char* key, T& value) {
        const auto entry = object.find(key);
        if (entry == object.end()) return false;
        bool valid;
        if constexpr (std::is_same_v<T, bool>)
            valid = entry->is_boolean();
        else if constexpr (std::is_same_v<T, std::string>)
            valid = entry->is_string();
        else if constexpr (std::is_integral_v<T>)
            valid = entry->is_number_integer();
        else {
            static_assert(std::is_floating_point_v<T>);
            valid = entry->is_number();
        }
        if (!valid) return false;
        value = entry->get<T>();
        return true;
    }

    static void ReadContainerVisibility(const nlohmann::json& j, OverlayLayout::Visibility& vis) {
        if (const auto mode = j.find("mode"); mode != j.end()) {
            if (mode->is_string())
                vis.mode = OverlayLayout::VisibilityModeFromConfigString(mode->get<std::string>());
            else if (mode->is_number_integer())
                vis.mode = static_cast<OverlayLayout::VisibilityMode>(mode->get<int>());
            else
                vis.mode = OverlayLayout::Visibility::KeyHeld;
        }
        if (const auto event = j.find("event"); event != j.end()) {
            if (event->is_string())
                vis.event = OverlayLayout::VisibilityEventFromConfigString(event->get<std::string>());
            else if (event->is_number_integer())
                vis.event = static_cast<OverlayLayout::VisibilityEvent>(event->get<int>());
            else
                vis.event = OverlayLayout::Visibility::FirstCountdown;
        }
        ReadLayoutField(j, "seconds", vis.seconds);
        if (!ReadLayoutField(j, "also_while_key_held", vis.alsoWhileKeyHeld))
            ReadLayoutField(j, "alsoWhileKeyHeld", vis.alsoWhileKeyHeld);
        if (!ReadLayoutField(j, "hide_during_replay", vis.hideDuringReplay))
            ReadLayoutField(j, "hideDuringReplay", vis.hideDuringReplay);
        OverlayLayout::Sanitize(vis);
    }

    static nlohmann::json ContainerVisibilityToJson(OverlayLayout::Visibility vis) {
        OverlayLayout::Sanitize(vis);
        return {
            {"mode", OverlayLayout::ToConfigString(vis.mode)},
            {"event", OverlayLayout::ToConfigString(vis.event)},
            {"seconds", vis.seconds},
            {"also_while_key_held", vis.alsoWhileKeyHeld},
            {"hide_during_replay", vis.hideDuringReplay}};
    }

    static std::vector<DashboardLayout::WidgetId> ReadWidgetIds(const nlohmann::json& object, const char* key) {
        std::vector<DashboardLayout::WidgetId> widgets;
        const auto entry = object.find(key);
        if (entry != object.end() && entry->is_array()) {
            for (const auto& value : *entry)
                if (value.is_string()) widgets.push_back(DashboardLayout::WidgetIdFromConfigString(value.get<std::string>()));
        }
        return widgets;
    }

    static nlohmann::json WriteWidgetIds(const std::vector<DashboardLayout::WidgetId>& widgets) {
        auto result = nlohmann::json::array();
        for (auto widget : widgets)
            result.push_back(DashboardLayout::ToConfigString(widget));
        return result;
    }

    static void ReadDashboardLayout(const nlohmann::json& j, DashboardLayout::LayoutConfig& layout) {
        ReadLayoutField(j, "version", layout.version);
        ReadLayoutField(j, "left_column_weight", layout.leftColumnWeight);
        if (const auto widgets = j.find("widgets"); widgets != j.end() && widgets->is_array()) {
            layout.widgets.clear();
            for (const auto& entry : *widgets) {
                if (!entry.is_object()) continue;
                DashboardLayout::WidgetPlacement placement;
                std::string name;
                if (ReadLayoutField(entry, "id", name))
                    placement.id = DashboardLayout::WidgetIdFromConfigString(name);
                if (ReadLayoutField(entry, "zone", name))
                    placement.zone = DashboardLayout::ZoneFromConfigString(name);
                ReadLayoutField(entry, "order", placement.order);
                ReadLayoutField(entry, "height", placement.height);
                ReadLayoutField(entry, "collapsed", placement.collapsed);
                ReadLayoutField(entry, "enabled", placement.enabled);
                layout.widgets.push_back(placement);
            }
        }
        DashboardLayout::Sanitize(layout);
    }

    static nlohmann::json WriteDashboardLayout(const DashboardLayout::LayoutConfig& layout) {
        auto widgets = nlohmann::json::array();
        for (const auto& placement : layout.widgets) {
            widgets.push_back({{"id", DashboardLayout::ToConfigString(placement.id)},
                               {"zone", DashboardLayout::ToConfigString(placement.zone)},
                               {"order", placement.order},
                               {"height", placement.height},
                               {"collapsed", placement.collapsed},
                               {"enabled", placement.enabled}});
        }
        return {{"version", layout.version}, {"left_column_weight", layout.leftColumnWeight}, {"widgets", std::move(widgets)}};
    }

    static void ReadOverlayLayout(const nlohmann::json& j, OverlayLayout::LayoutConfig& layout) {
        ReadLayoutField(j, "version", layout.version);
        ReadLayoutField(j, "toolbox_open", layout.toolboxOpen);
        layout.disabledWidgets = ReadWidgetIds(j, "disabled_widgets");
        if (const auto containers = j.find("containers"); containers != j.end() && containers->is_array()) {
            layout.containers.clear();
            for (const auto& entry : *containers) {
                if (!entry.is_object()) continue;
                OverlayLayout::ContainerConfig container;
                ReadLayoutField(entry, "id", container.id);
                ReadLayoutField(entry, "x", container.x);
                ReadLayoutField(entry, "y", container.y);
                ReadLayoutField(entry, "w", container.w);
                ReadLayoutField(entry, "h", container.h);
                ReadLayoutField(entry, "align_right", container.alignRight);
                ReadLayoutField(entry, "align_bottom", container.alignBottom);
                ReadLayoutField(entry, "user_positioned", container.userPositioned);
                container.widgets = ReadWidgetIds(entry, "widgets");
                if (const auto visibility = entry.find("visibility"); visibility != entry.end() && visibility->is_object())
                    ReadContainerVisibility(*visibility, container.visibility);
                layout.containers.push_back(std::move(container));
            }
        }
        layout.widgetVisibility.clear();
        if (const auto widgets = j.find("widget_visibility"); widgets != j.end() && widgets->is_object()) {
            for (const auto& [key, entry] : widgets->items()) {
                if (!entry.is_object()) continue;
                OverlayLayout::Visibility vis;
                ReadContainerVisibility(entry, vis);
                layout.widgetVisibility[DashboardLayout::WidgetIdFromConfigString(key)] = vis;
            }
        }
        OverlayLayout::Sanitize(layout);
    }

    static nlohmann::json WriteOverlayLayout(const OverlayLayout::LayoutConfig& layout) {
        auto visibility = nlohmann::json::object();
        for (const auto& [widget, vis] : layout.widgetVisibility)
            visibility[DashboardLayout::ToConfigString(widget)] = ContainerVisibilityToJson(vis);

        auto containers = nlohmann::json::array();
        for (const auto& container : layout.containers) {
            containers.push_back({{"id", container.id},
                                  {"x", container.x},
                                  {"y", container.y},
                                  {"w", container.w},
                                  {"h", container.h},
                                  {"align_right", container.alignRight},
                                  {"align_bottom", container.alignBottom},
                                  {"user_positioned", container.userPositioned},
                                  {"widgets", WriteWidgetIds(container.widgets)},
                                  {"visibility", ContainerVisibilityToJson(container.visibility)}});
        }
        return {
            {"version", layout.version},
            {"toolbox_open", layout.toolboxOpen},
            {"disabled_widgets", WriteWidgetIds(layout.disabledWidgets)},
            {"widget_visibility", std::move(visibility)},
            {"containers", std::move(containers)}};
    }

    template <typename Layout>
    static std::shared_ptr<const LayoutPresets::Profiles<Layout>> ReadProfiles(
        const nlohmann::json& layout, const char* itemsKey, void (*read)(const nlohmann::json&, Layout&)) {
        using namespace LayoutPresets;
        const auto preset = layout.find("preset");
        const auto saved = layout.find("saved_layouts");
        if (preset == layout.end() || !preset->is_string() || saved == layout.end() || !saved->is_object()) return {};
        const auto active = Parse(preset->get_ref<const std::string&>());
        if (!active) return {};

        auto profiles = std::make_shared<Profiles<Layout>>();
        profiles->active = *active;
        for (const auto& [key, value] : saved->items()) {
            const auto mode = Parse(key);
            if (!mode || mode == active || !value.is_object()) continue;
            const auto items = value.find(itemsKey);
            if (items == value.end() || !items->is_array()) continue;
            auto snapshot = std::make_shared<Layout>();
            read(value, *snapshot);
            profiles->saved[static_cast<size_t>(*mode)] = std::move(snapshot);
        }
        if (*active != Mode::Custom && !profiles->saved[static_cast<size_t>(Mode::Custom)]) return {};
        return profiles;
    }

    template <typename Layout>
    static nlohmann::json WriteProfiles(const Layout& layout, const std::shared_ptr<const LayoutPresets::Profiles<Layout>>& profiles,
                                        nlohmann::json (*write)(const Layout&)) {
        auto result = write(layout);
        if (!profiles) return result;
        result["preset"] = LayoutPresets::kChoices[static_cast<size_t>(profiles->active)].key;
        auto& saved = result["saved_layouts"] = nlohmann::json::object();
        for (size_t i = 0; i < profiles->saved.size(); ++i) {
            if (const auto& snapshot = profiles->saved[i])
                saved[LayoutPresets::kChoices[i].key] = write(*snapshot);
        }
        return result;
    }

    enum FieldUse { Stored = 0,
                    Control = 1,
                    Structure = 2,
                    ControlAndStructure = Control | Structure };

    struct NumberRange {
        double minimum = -(std::numeric_limits<double>::infinity)();
        double maximum = (std::numeric_limits<double>::infinity)();
        bool clampOnLoad = false;
    };

    struct FieldDescriptor {
        std::string_view key;
        std::function<void(const nlohmann::json&, ConfigData&, SecretStore&, bool&, bool&)> load;
        std::function<void(nlohmann::json&, const ConfigData&, SecretStore&)> save;
        std::function<void(ConfigData&, const std::string&, bool)> applyControl{};
        std::function<size_t(const ConfigData&)> renderHash{};
    };

    static const ConfigData& Defaults() {
        static const ConfigData config{};
        return config;
    }

    template <auto Member>
    static FieldDescriptor MakeField(const char* key, FieldUse use = Stored, NumberRange range = {},
                                     bool (*validate)(const std::string&) = nullptr) {
        using T = std::remove_cvref_t<decltype(Defaults().*Member)>;
        FieldDescriptor field{
            key,
            [key, range, validate](const nlohmann::json& j, ConfigData& config, SecretStore&, [[maybe_unused]] bool& needsSave, bool&) {
                const auto entry = j.find(key);
                if (entry != j.end()) {
                    if constexpr (std::is_same_v<T, bool>) {
                        if (entry->is_boolean()) {
                            config.*Member = entry->get<bool>();
                            return;
                        }
                    } else if constexpr (std::is_same_v<T, std::string>) {
                        if (entry->is_string()) {
                            const auto& value = entry->get_ref<const std::string&>();
                            if (!validate || validate(value)) {
                                config.*Member = value;
                                return;
                            }
                            needsSave = true;
                        }
                    } else {
                        const bool number = std::is_integral_v<T> ? entry->is_number_integer() : entry->is_number();
                        if (number) {
                            const long double raw = entry->get<long double>();
                            if (std::isfinite(raw) && raw >= (std::numeric_limits<T>::lowest)() && raw <= (std::numeric_limits<T>::max)()) {
                                const T value = static_cast<T>(raw);
                                const double bounded = std::clamp(static_cast<double>(value), range.minimum, range.maximum);
                                if (range.clampOnLoad || bounded == value) {
                                    needsSave |= bounded != value;
                                    config.*Member = static_cast<T>(bounded);
                                    return;
                                }
                            }
                        }
                    }
                }
                config.*Member = Defaults().*Member;
            },
            [key](nlohmann::json& j, const ConfigData& config, SecretStore&) { j[key] = config.*Member; }};
        if (use & Control) {
            field.applyControl = [range]([[maybe_unused]] ConfigData& config, [[maybe_unused]] const std::string& value, [[maybe_unused]] bool checked) {
                if constexpr (std::is_same_v<T, bool>) {
                    config.*Member = checked;
                } else if constexpr (std::is_same_v<T, std::string>) {
                    config.*Member = value;
                } else if constexpr (std::is_integral_v<T>) {
                    const double raw = static_cast<double>(std::strtol(value.c_str(), nullptr, 10));
                    config.*Member = static_cast<T>(std::clamp(raw, range.minimum, range.maximum));
                }
            };
        }
        if (use & Structure) {
            field.renderHash = [](const ConfigData& config) { return std::hash<T>{}(config.*Member); };
        }
        return field;
    }

    static FieldDescriptor MakeSecretField(const char* key, std::string ConfigData::* member) {
        return {
            key,
            [key, member](const nlohmann::json& j, ConfigData& cfg, SecretStore& secrets, bool&, bool& needsLegacyMigration) {
                if (j.contains(key) && j[key].is_string()) {
                    secrets.LoadSecretField(key, j[key].get<std::string>(), cfg.*member, needsLegacyMigration, cfg.credentials_decryption_failed);
                } else {
                    std::string empty;
                    secrets.LoadSecretField(key, "", empty, needsLegacyMigration, cfg.credentials_decryption_failed);
                    (cfg.*member).clear();
                }
            },
            [key, member](nlohmann::json& j, const ConfigData& cfg, SecretStore& secrets) {
                std::string diskVal;
                secrets.SaveSecretField(key, cfg.*member, diskVal);
                j[key] = diskVal;
            }};
    }

    static std::optional<nlohmann::json> invalidCustomThemes;

    static std::string ThemeDiskKey(std::string_view key) {
        if (key == "theme_panel") return "settings_panel";
        if (key == "theme_graph") return "graph_line";
        if (key == "theme_baseline") return "graph_baseline";
        return std::string(key.substr(6));
    }

    static bool ValidSavedThemes(const std::vector<Themes::SavedTheme>& themes) {
        if (themes.size() > 32) return false;
        for (size_t i = 0; i < themes.size(); ++i) {
            const auto& theme = themes[i];
            if (theme.name.empty() || theme.name.size() > 80 || Themes::Encode(theme.colors).empty()) return false;
            try {
                (void)nlohmann::json(theme.name).dump();
            } catch (const nlohmann::json::exception&) {
                return false;
            }
            for (size_t k = 0; k < i; ++k)
                if (themes[k].name == theme.name) return false;
        }
        return true;
    }

    static bool ParseSavedThemes(const nlohmann::json& value, std::vector<Themes::SavedTheme>& result) {
        if (!value.is_array() || value.size() > 32) return false;
        std::vector<Themes::SavedTheme> parsed;
        for (const auto& item : value) {
            if (!item.is_object() || !item.contains("name") || !item["name"].is_string() ||
                !item.contains("colors") || !item["colors"].is_array() ||
                (item["colors"].size() != Themes::kLegacyPaletteSize && item["colors"].size() != Themes::Palette{}.size())) return false;
            Themes::SavedTheme saved{};
            saved.name = item["name"].get<std::string>();
            for (size_t i = 0; i < item["colors"].size(); ++i) {
                const auto& color = item["colors"][i];
                if (!color.is_array() || color.size() != 4) return false;
                const auto parsedColor = ParseColor(color);
                if (!parsedColor) return false;
                saved.colors[i] = *parsedColor;
            }
            if (item["colors"].size() == Themes::kLegacyPaletteSize) {
                ConfigData config{};
                Themes::Apply(config, saved.colors);
                Themes::CompleteLegacy(config);
                saved.colors = Themes::Read(config);
            }
            parsed.push_back(std::move(saved));
        }
        if (!ValidSavedThemes(parsed)) return false;
        result = std::move(parsed);
        return true;
    }

    static const std::vector<FieldDescriptor>& GetFieldDescriptors() {
        static const std::vector<FieldDescriptor> descriptors = [] {
            std::vector<FieldDescriptor> fields = {
#define CONFIG_FIELD(type, name, initial, ...) MakeField<&ConfigData::name>(#name, __VA_ARGS__),
#define CONFIG_SECRET(name) MakeSecretField(#name, &ConfigData::name),
#include "core/config/ConfigFields.inl"
#undef CONFIG_SECRET
#undef CONFIG_FIELD

                {"known_primary_ids",
                 [](const nlohmann::json& j, ConfigData& cfg, SecretStore&, bool&, bool&) {
                     cfg.known_primary_ids.clear();
                     if (j.contains("known_primary_ids") && j["known_primary_ids"].is_array()) {
                         for (const auto& item : j["known_primary_ids"]) {
                             if (item.is_string()) cfg.known_primary_ids.push_back(item.get<std::string>());
                         }
                     }
                 },
                 [](nlohmann::json& j, const ConfigData& cfg, SecretStore&) {
                     j["known_primary_ids"] = cfg.known_primary_ids;
                 }},

                {"theme",
                 [](const nlohmann::json& j, ConfigData& cfg, SecretStore&, bool&, bool&) {
                     if (!j.contains("theme") || !j["theme"].is_object()) return;
                     const auto fields = Themes::Fields();
                     const auto& theme = j["theme"];
                     const auto readColors = [&](size_t begin, size_t end) {
                         for (size_t i = begin; i < end; ++i) {
                             const auto& field = fields[i];
                             const auto entry = theme.find(ThemeDiskKey(field.key));
                             if (entry != theme.end()) {
                                 if (const auto color = ParseColor(*entry)) cfg.*field.member = *color;
                             }
                         }
                     };
                     readColors(0, Themes::kLegacyPaletteSize);
                     Themes::CompleteLegacy(cfg);
                     readColors(Themes::kLegacyPaletteSize, fields.size());
                 },
                 [](nlohmann::json& j, const ConfigData& cfg, SecretStore&) {
                     for (const auto& field : Themes::Fields())
                         j["theme"][ThemeDiskKey(field.key)] = ColorToJson(cfg.*field.member);
                 }},
                {"custom_themes",
                 [](const nlohmann::json& j, ConfigData& cfg, SecretStore&, bool&, bool&) {
                     invalidCustomThemes.reset();
                     if (!j.contains("custom_themes")) return;
                     if (!ParseSavedThemes(j["custom_themes"], cfg.custom_themes)) {
                         invalidCustomThemes = j["custom_themes"];
                         cfg.custom_themes_unreadable = true;
                         std::cerr << "[Config] Invalid custom themes preserved without loading.\n";
                     }
                 },
                 [](nlohmann::json& j, const ConfigData& cfg, SecretStore&) {
                     if (invalidCustomThemes) {
                         j["custom_themes"] = *invalidCustomThemes;
                         return;
                     }
                     auto& output = j["custom_themes"];
                     output = nlohmann::json::array();
                     for (const auto& theme : cfg.custom_themes) {
                         nlohmann::json colors = nlohmann::json::array();
                         for (const auto& color : theme.colors)
                             colors.push_back(ColorToJson(color));
                         output.push_back({{"name", theme.name}, {"colors", std::move(colors)}});
                     }
                 }},

                {"card_text_percent",
                 [](const nlohmann::json& j, ConfigData& cfg, SecretStore&, bool&, bool&) {
                     const auto field = j.find("card_text_percent");
                     if (field == j.end() || !field->is_object()) return;
                     for (size_t i = 0; i < cfg.card_text_percent.size(); ++i) {
                         const auto entry = field->find(DashboardLayout::ToConfigString(static_cast<DashboardLayout::WidgetId>(i)));
                         if (entry != field->end() && entry->is_number_integer() && *entry >= 75 && *entry <= 150)
                             cfg.card_text_percent[i] = ConfigData::NormalizeCardTextPercent(entry->get<int>());
                     }
                 },
                 [](nlohmann::json& j, const ConfigData& cfg, SecretStore&) {
                     auto sizes = nlohmann::json::object();
                     for (size_t i = 0; i < cfg.card_text_percent.size(); ++i) {
                         const auto widget = static_cast<DashboardLayout::WidgetId>(i);
                         if (const int percent = cfg.CardTextPercent(widget); percent != 100)
                             sizes[DashboardLayout::ToConfigString(widget)] = percent;
                     }
                     j["card_text_percent"] = std::move(sizes);
                 }},

                {"dashboard_layout",
                 [](const nlohmann::json& j, ConfigData& cfg, SecretStore&, bool&, bool&) {
                     if (const auto entry = j.find("dashboard_layout"); entry != j.end() && entry->is_object()) {
                         ReadDashboardLayout(*entry, cfg.dashboard_layout);
                         cfg.dashboard_profiles = ReadProfiles(*entry, "widgets", ReadDashboardLayout);
                     }
                 },
                 [](nlohmann::json& j, const ConfigData& cfg, SecretStore&) {
                     j["dashboard_layout"] = WriteProfiles(cfg.dashboard_layout, cfg.dashboard_profiles, WriteDashboardLayout);
                 },
                 {},
                 [](const ConfigData& cfg) { return static_cast<size_t>(LayoutPresets::Active(cfg.dashboard_profiles)); }},
                {"overlay_layout",
                 [](const nlohmann::json& j, ConfigData& cfg, SecretStore&, bool&, bool&) {
                     if (const auto entry = j.find("overlay_layout"); entry != j.end() && entry->is_object()) {
                         ReadOverlayLayout(*entry, cfg.overlay_layout);
                         cfg.overlay_profiles = ReadProfiles(*entry, "containers", ReadOverlayLayout);
                     }
                 },
                 [](nlohmann::json& j, const ConfigData& cfg, SecretStore&) {
                     j["overlay_layout"] = WriteProfiles(cfg.overlay_layout, cfg.overlay_profiles, WriteOverlayLayout);
                 },
                 {},
                 [](const ConfigData& cfg) { return static_cast<size_t>(LayoutPresets::Active(cfg.overlay_profiles)); }}};
            for (const auto& mode : PlaylistMetadata::kRatingModes) {
                if (!*mode.lobbySetting) continue;
                fields.push_back({mode.lobbySetting,
                                  [key = mode.lobbySetting, category = mode.category](const nlohmann::json& json, ConfigData& config, SecretStore&, bool&, bool&) {
                                      const auto entry = json.find(key);
                                      config.LobbyRankColumn(category) = entry != json.end() && entry->is_boolean()
                                                                             ? entry->get<bool>()
                                                                             : Defaults().LobbyRankColumn(category);
                                  },
                                  [key = mode.lobbySetting, category = mode.category](nlohmann::json& json, const ConfigData& config, SecretStore&) {
                                      json[key] = config.LobbyRankColumn(category);
                                  },
                                  [category = mode.category](ConfigData& config, const std::string&, bool checked) {
                                      config.LobbyRankColumn(category) = checked;
                                  },
                                  [category = mode.category](const ConfigData& config) { return config.LobbyRankColumn(category); }});
            }
            return fields;
        }();
        return descriptors;
    }

}

namespace ConfigSchema {
    void Decode(const nlohmann::json& json, ConfigData& config, SecretStore& secrets, bool& needsSave, bool& needsLegacyMigration) {
        for (const auto& field : GetFieldDescriptors())
            field.load(json, config, secrets, needsSave, needsLegacyMigration);
        if (!json.contains("default_text_colors_migrated") && Themes::UpgradeDefaultColors(config)) needsSave = true;
        // Older clients analyzed saved replays whenever either automation was enabled.
        if (!json.contains("analyze_saved_replays") &&
            (config.auto_save_replays || (config.auto_upload_replays && config.ballchasing_upload_notice_accepted))) {
            config.analyze_saved_replays = true;
            needsSave = true;
        }
    }

    nlohmann::json Encode(const ConfigData& config, SecretStore& secrets) {
        if (!ValidSavedThemes(config.custom_themes) || (invalidCustomThemes && !config.custom_themes.empty())) {
            throw std::invalid_argument("Cannot save invalid custom themes or replace unrecognized saved themes.");
        }
        nlohmann::json json;
        for (const auto& field : GetFieldDescriptors())
            field.save(json, config, secrets);
        json["controller_default_back_migrated"] = true;
        json["default_text_colors_migrated"] = true;
        return json;
    }

    void ResetPreservedThemes() {
        invalidCustomThemes.reset();
    }
}

bool Config::ApplyControl(ConfigData& config, std::string_view key, const std::string& value, bool checked) {
    for (const auto& field : GetFieldDescriptors()) {
        if (field.key != key || !field.applyControl) continue;
        field.applyControl(config, value, checked);
        return true;
    }
    return false;
}

uint64_t Config::RenderScalarHash(const ConfigData& config) {
    uint64_t hash = 0xcbf29ce484222325ull;
    for (const auto& field : GetFieldDescriptors()) {
        if (field.renderHash) hash = (hash ^ field.renderHash(config)) * 0x100000001b3ull;
    }
    return hash;
}
