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
    static bool ReadLayoutValue(const nlohmann::json& j, T& value) {
        if constexpr (std::is_same_v<T, OverlayLayout::VisibilityMode>) {
            value = j.is_string()           ? OverlayLayout::VisibilityModeFromConfigString(j.get<std::string>())
                    : j.is_number_integer() ? static_cast<T>(j.get<int>())
                                            : OverlayLayout::Visibility::KeyHeld;
        } else if constexpr (std::is_same_v<T, OverlayLayout::VisibilityEvent>) {
            value = j.is_string()           ? OverlayLayout::VisibilityEventFromConfigString(j.get<std::string>())
                    : j.is_number_integer() ? static_cast<T>(j.get<int>())
                                            : OverlayLayout::Visibility::FirstCountdown;
        } else if constexpr (std::is_same_v<T, DashboardLayout::WidgetId> || std::is_same_v<T, DashboardLayout::Zone>) {
            if (!j.is_string()) return false;
            if constexpr (std::is_same_v<T, DashboardLayout::WidgetId>)
                value = DashboardLayout::WidgetIdFromConfigString(j.get<std::string>());
            else
                value = DashboardLayout::ZoneFromConfigString(j.get<std::string>());
        } else if constexpr (std::is_same_v<T, std::vector<DashboardLayout::WidgetId>>) {
            if (!j.is_array()) return false;
            value.clear();
            for (const auto& entry : j) {
                if (entry.is_string()) value.push_back(DashboardLayout::WidgetIdFromConfigString(entry.get<std::string>()));
            }
        } else {
            const bool valid = std::is_same_v<T, bool>          ? j.is_boolean()
                               : std::is_same_v<T, std::string> ? j.is_string()
                               : std::is_integral_v<T>          ? j.is_number_integer()
                                                                : j.is_number();
            if (!valid) return false;
            value = j.get<T>();
        }
        return true;
    }

    static auto ReadLayoutFields(const nlohmann::json& j) {
        return [&j](const char* key, auto& value, const char* legacyKey = nullptr) {
            const auto entry = j.find(key);
            if (entry != j.end() && ReadLayoutValue(*entry, value)) return;
            if (legacyKey) {
                const auto legacy = j.find(legacyKey);
                if (legacy != j.end()) ReadLayoutValue(*legacy, value);
            }
        };
    }

    static auto WriteLayoutFields(nlohmann::json& j) {
        return [&j](const char* key, const auto& value, const char* = nullptr) {
            using T = std::remove_cvref_t<decltype(value)>;
            if constexpr (std::is_enum_v<T>) {
                j[key] = ToConfigString(value);
            } else if constexpr (std::is_same_v<T, std::vector<DashboardLayout::WidgetId>>) {
                auto& array = j[key] = nlohmann::json::array();
                for (auto widget : value)
                    array.push_back(DashboardLayout::ToConfigString(widget));
            } else {
                j[key] = value;
            }
        };
    }

    static void VisibilityFields(auto& vis, auto field) {
        field("mode", vis.mode);
        field("event", vis.event);
        field("seconds", vis.seconds);
        field("also_while_key_held", vis.alsoWhileKeyHeld, "alsoWhileKeyHeld");
        field("hide_during_replay", vis.hideDuringReplay, "hideDuringReplay");
    }

    static void ReadContainerVisibility(const nlohmann::json& j, OverlayLayout::Visibility& vis) {
        VisibilityFields(vis, ReadLayoutFields(j));
        OverlayLayout::Sanitize(vis);
    }

    static nlohmann::json ContainerVisibilityToJson(OverlayLayout::Visibility vis) {
        OverlayLayout::Sanitize(vis);
        nlohmann::json j;
        VisibilityFields(vis, WriteLayoutFields(j));
        return j;
    }

    static void PlacementFields(auto& placement, auto field) {
        field("id", placement.id);
        field("zone", placement.zone);
        field("order", placement.order);
        field("height", placement.height);
        field("collapsed", placement.collapsed);
        field("enabled", placement.enabled);
    }

    static void ContainerFields(auto& container, auto field) {
        field("id", container.id);
        field("x", container.x);
        field("y", container.y);
        field("w", container.w);
        field("h", container.h);
        field("widgets", container.widgets);
    }

    static void DashboardFields(auto& layout, auto field) {
        field("version", layout.version);
        field("left_column_weight", layout.leftColumnWeight);
    }

    static void OverlayFields(auto& layout, auto field) {
        field("version", layout.version);
        field("toolbox_open", layout.toolboxOpen);
        field("disabled_widgets", layout.disabledWidgets);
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
                     if (!j.contains("dashboard_layout") || !j["dashboard_layout"].is_object()) return;
                     const auto& jl = j["dashboard_layout"];
                     DashboardFields(cfg.dashboard_layout, ReadLayoutFields(jl));
                     if (jl.contains("widgets") && jl["widgets"].is_array()) {
                         cfg.dashboard_layout.widgets.clear();
                         for (const auto& jw : jl["widgets"]) {
                             if (!jw.is_object()) continue;
                             DashboardLayout::WidgetPlacement w;
                             PlacementFields(w, ReadLayoutFields(jw));
                             cfg.dashboard_layout.widgets.push_back(w);
                         }
                     }
                     DashboardLayout::Sanitize(cfg.dashboard_layout);
                 },
                 [](nlohmann::json& j, const ConfigData& cfg, SecretStore&) {
                     nlohmann::json jl;
                     DashboardFields(cfg.dashboard_layout, WriteLayoutFields(jl));
                     nlohmann::json jw_arr = nlohmann::json::array();
                     for (const auto& w : cfg.dashboard_layout.widgets) {
                         nlohmann::json placement;
                         PlacementFields(w, WriteLayoutFields(placement));
                         jw_arr.push_back(std::move(placement));
                     }
                     jl["widgets"] = jw_arr;
                     j["dashboard_layout"] = jl;
                 }},

                {"overlay_layout",
                 [](const nlohmann::json& j, ConfigData& cfg, SecretStore&, bool&, bool&) {
                     if (!j.contains("overlay_layout") || !j["overlay_layout"].is_object()) return;
                     const auto& jl = j["overlay_layout"];
                     cfg.overlay_layout.disabledWidgets.clear();
                     OverlayFields(cfg.overlay_layout, ReadLayoutFields(jl));
                     if (jl.contains("containers") && jl["containers"].is_array()) {
                         cfg.overlay_layout.containers.clear();
                         for (const auto& jc : jl["containers"]) {
                             if (!jc.is_object()) continue;
                             OverlayLayout::ContainerConfig c;
                             ContainerFields(c, ReadLayoutFields(jc));
                             if (jc.contains("visibility") && jc["visibility"].is_object()) {
                                 ReadContainerVisibility(jc["visibility"], c.visibility);
                             }
                             cfg.overlay_layout.containers.push_back(c);
                         }
                     }
                     cfg.overlay_layout.widgetVisibility.clear();
                     if (jl.contains("widget_visibility") && jl["widget_visibility"].is_object()) {
                         for (const auto& [key, jv] : jl["widget_visibility"].items()) {
                             if (!jv.is_object()) continue;
                             const auto wid = DashboardLayout::WidgetIdFromConfigString(key);
                             OverlayLayout::ContainerConfig::Visibility vis;
                             ReadContainerVisibility(jv, vis);
                             cfg.overlay_layout.widgetVisibility[wid] = vis;
                         }
                     }
                     OverlayLayout::Sanitize(cfg.overlay_layout);
                 },
                 [](nlohmann::json& j, const ConfigData& cfg, SecretStore&) {
                     nlohmann::json jol;
                     OverlayFields(cfg.overlay_layout, WriteLayoutFields(jol));
                     nlohmann::json jwv = nlohmann::json::object();
                     for (const auto& [wid, vis] : cfg.overlay_layout.widgetVisibility) {
                         jwv[DashboardLayout::ToConfigString(wid)] = ContainerVisibilityToJson(vis);
                     }
                     jol["widget_visibility"] = jwv;
                     nlohmann::json jc_arr = nlohmann::json::array();
                     for (const auto& c : cfg.overlay_layout.containers) {
                         nlohmann::json jc;
                         ContainerFields(c, WriteLayoutFields(jc));
                         jc["visibility"] = ContainerVisibilityToJson(c.visibility);
                         jc_arr.push_back(jc);
                     }
                     jol["containers"] = jc_arr;
                     j["overlay_layout"] = jol;
                 }}};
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
    }

    nlohmann::json Encode(const ConfigData& config, SecretStore& secrets) {
        if (!ValidSavedThemes(config.custom_themes) || (invalidCustomThemes && !config.custom_themes.empty())) {
            throw std::invalid_argument("Cannot save invalid custom themes or replace unrecognized saved themes.");
        }
        nlohmann::json json;
        for (const auto& field : GetFieldDescriptors())
            field.save(json, config, secrets);
        json["controller_default_back_migrated"] = true;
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
