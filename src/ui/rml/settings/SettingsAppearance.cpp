#include "ui/rml/RmlUiPch.hpp"
#include "ui/rml/controller/RmlUiController.hpp"
#include "ui/rml/settings/SettingsPages.hpp"
#include "ui/rml/services/FontService.hpp"
#include <commdlg.h>

#include "core/config/AppVersion.hpp"
#include "utils/Storage.hpp"
#include "core/config/StatsApiConfig.hpp"
#include "core/config/Themes.hpp"
#include "database/DatabaseManager.hpp"
#include "network/ExternalUpdaterLauncher.hpp"
#include <string>
#include <vector>
#include "ui/Formatting.hpp"
#include "ui/window/KeyNames.hpp"
#include "ui/rml/backend/RmlInputWin32.hpp"

#include "ui/rml/controller/RmlUiHelpers.hpp"

using namespace RmlUiDetail;

namespace {
    void RenderCardSample(std::ostringstream& out, DashboardLayout::WidgetId widget) {
        const auto stat = [&](const char* label, const char* value) {
            out << "<div class='sample-stat'><span class='label'>" << label
                << "</span><span class='mono'>" << value << "</span></div>";
        };
        using Id = DashboardLayout::WidgetId;
        switch (widget) {
        case Id::LiveRoster:
            stat("You", "1248 MMR");
            stat("Teammate", "1217 MMR");
            break;
        case Id::LiveMatchStats:
            stat("Goals", "2");
            stat("Saves", "3");
            break;
        case Id::SessionStats:
            stat("Record", "6W 2L");
            stat("Goals", "12");
            break;
        case Id::MmrGraph:
            stat("Start", "1212 MMR");
            stat("Latest", "1248 MMR");
            break;
        case Id::StreaksStats:
            stat("Current streak", "+3");
            stat("Longest win streak", "3");
            break;
        case Id::GamemodeBreakdown:
            stat("2v2 record", "6W 2L");
            stat("Win rate", "75%");
            break;
        case Id::LobbyRanks:
            stat("You", "1248");
            stat("Teammate", "1217");
            break;
        case Id::DemoTracker:
            stat("Demos", "4");
            stat("Times demoed", "2");
            break;
        case Id::PreviousGames:
            stat("2v2", "W 3-1");
            stat("2v2", "W 2-1");
            break;
        case Id::RankProgress:
            stat("2v2 MMR", "1248");
            stat("To next division", "34");
            break;
        case Id::Tournaments:
            stat("Next event", "2v2");
            stat("Starts in", "20 min");
            break;
        }
    }

    void RenderAppearancePreview(std::ostringstream& out, const ConfigData& config, DashboardLayout::WidgetId widget) {
        // Fictional ratings only. Use the same curve, result markers and text scaling as the live cards.
        static const auto graph = [] {
            constexpr int ratings[] = {1212, 1222, 1230, 1222, 1231, 1221, 1229, 1240, 1248};
            std::ostringstream points, markers;
            for (size_t i = 0; i < std::size(ratings); ++i) {
                const float x = static_cast<float>(i) / (std::size(ratings) - 1);
                const float y = (1255 - ratings[i]) / 50.0f;
                if (i) points << ';';
                points << x << ',' << y;
                const char* result = i == 0 ? "start" : ratings[i] > ratings[i - 1] ? "win"
                                                                                    : "loss";
                markers << "<div class='graph-point " << result << "' style='left:" << x * 100 << "%;top:" << y * 100 << "%'></div>";
            }
            return "<mmrgraphlines class='graph-polyline' fill-to='1' points='" + points.str() + "'></mmrgraphlines>" + markers.str();
        }();

        out << "<div class='card appearance-preview'>"
            << "<div class='sample-card'><div class='sample-caption accent'>Sample session</div>"
            << "<div class='card-text-" << config.CardTextPercent(widget) << "'>"
            << "<div class='card-title'>" << Escape(DashboardLayout::GetWidgetDisplayName(widget)) << "</div>";
        RenderCardSample(out, widget);
        out << "</div></div><div class='sample-rating card-text-" << config.CardTextPercent(DashboardLayout::WidgetId::MmrGraph) << "'>"
            << "<div class='sample-record'><span class='label'>2v2</span><span class='win'>6W</span><span class='loss'>2L</span>"
            << "<span class='mono'>+36 MMR</span></div>"
            << "<div class='graph-wrap'><div class='sample-plot'>" << graph << "</div></div></div></div>";
    }
}

std::string SettingsPages::RenderAppearance(const ConfigData& config, const std::string& editColorKey, float editColorHue, bool showAdvanced,
                                            bool pending, const std::string& nameDraft, const std::string& importDraft,
                                            const std::string& message, bool messageError, bool canUndo,
                                            const std::set<std::string>& openGroups, DashboardLayout::WidgetId cardTextWidget) {
    auto rangeRow = [&](const char* channel, char component, int value) {
        std::ostringstream html;
        html << "<div class='color-channel'><span class='color-channel-label'>" << channel << "</span>"
             << "<input id='theme-color-" << component << "' type='range' class='range color-range' min='0' max='255' step='1' data-setting='"
             << editColorKey << ':' << component << "' value='" << value << "'/>"
             << "<span id='theme-color-" << component << "-value' class='mono color-channel-value'>" << value << "</span></div>";
        return html.str();
    };
    auto channelByte = [](float value) {
        if (!std::isfinite(value)) return 0;
        return std::clamp(static_cast<int>(std::lround(value * 255.0f)), 0, 255);
    };
    auto renderColorEditor = [&](const char* key, const ColorRGBA& color) {
        const Hsv hsv = RgbToHsv(color);
        const float hue = hsv.s > 0.0f ? hsv.h : editColorHue;
        const auto percent = [](float value) {
            std::ostringstream text;
            text << std::fixed << std::setprecision(2) << std::clamp(value, 0.0f, 1.0f) * 100.0f;
            return text.str();
        };
        std::ostringstream ed;
        ed << "<div class='color-editor-panel' id='active-color-editor'>"
           << "<div class='row' style='margin-bottom:6dp'><div class='setting-name grow'>Editing "
           << Escape(ThemeColorLabel(key)) << "</div>"
           << "<button class='ghost compact' data-action='close-color-editor'>Close</button></div>"
           << "<div class='color-picker'>"
           << "<div id='theme-color-field' class='color-field' data-action='color-field' style='decorator: image(gen://sv?h="
           << QuantizedPickerHue(hue) << ");'>"
           << "<div id='theme-color-field-marker' class='color-field-marker' style='left:" << percent(hsv.s) << "%;top:" << percent(1.0f - hsv.v) << "%'></div>"
           << "</div>"
           << "<div id='theme-color-hue' class='color-hue' data-action='color-hue'>"
           << "<div id='theme-color-hue-marker' class='color-hue-marker' style='left:" << percent(hue / 360.0f) << "%'></div>"
           << "</div></div>"
           << "<div id='theme-color-preview' class='color-editor-preview' style='background-color:" << CssColor(color) << "'></div>"
           << rangeRow("R", 'r', channelByte(color.r))
           << rangeRow("G", 'g', channelByte(color.g))
           << rangeRow("B", 'b', channelByte(color.b))
           << rangeRow("A", 'a', channelByte(color.a))
           << "<div class='row gap-sm' style='margin-top:8dp'>" << Button("close-color-editor", "Done", "ghost") << "</div>"
           << "</div>";
        return ed.str();
    };
    auto colorRow = [&](const Themes::ColorField& field) {
        const char* key = field.key;
        const ColorRGBA& color = config.*(field.member);
        std::ostringstream html;
        const bool isEditing = (editColorKey == key);
        html << "<div class='theme-color-row'><div class='setting-row"
             << (isEditing ? " color-row-active" : "") << "'><div class='setting-info'><div class='setting-name'>" << Escape(field.label)
             << "</div><div class='setting-help'>" << Escape(field.help) << "</div></div>"
             << "<button id='theme-swatch-" << key << "' class='color-dot color-dot-button" << (isEditing ? " active" : "") << "' style='background-color:" << CssColor(color)
             << "' data-action='edit-color' data-color-key='" << key << "' aria-label='Edit " << Escape(field.label) << "'></button>"
             << "<input id='theme-hex-" << key << "' type='text' class='text mono theme-hex' data-setting='" << key
             << "' value='" << CssColor(color) << "'/></div><div id='theme-error-" << key << "' class='theme-field-error'></div>";
        if (isEditing && editColorKey != "theme_accent") html << renderColorEditor(key, color);
        html << "</div>";
        return html.str();
    };

    struct ScaleChoice {
        float scale;
        const char* value;
        const char* label;
    };
    static constexpr ScaleChoice kScales[] = {
        {0.75f, "0.75", "75%"}, {0.8f, "0.8", "80%"}, {0.85f, "0.85", "85%"}, {0.9f, "0.9", "90%"}, {0.95f, "0.95", "95%"}, {1.0f, "1.0", "100%"}, {1.1f, "1.1", "110%"}, {1.25f, "1.25", "125%"}, {1.5f, "1.5", "150%"}};
    std::vector<SelectOption> scales;
    std::string currentScale;
    for (const auto& choice : kScales) {
        scales.push_back({choice.value, choice.label});
        if (std::fabs(config.ui_scale - choice.scale) < .01f) currentScale = choice.value;
    }
    static const auto cards = [] {
        std::vector<SelectOption> options;
        options.reserve(ConfigData::CardTextSizes{}.size());
        for (size_t i = 0; i < ConfigData::CardTextSizes{}.size(); ++i) {
            const auto widget = static_cast<DashboardLayout::WidgetId>(i);
            options.push_back({WidgetDomId(widget), DashboardLayout::GetWidgetDisplayName(widget)});
        }
        std::sort(options.begin(), options.end(), [](const auto& a, const auto& b) { return a.label < b.label; });
        return options;
    }();
    static const auto cardTextSizes = [] {
        std::vector<SelectOption> options;
        options.reserve(ConfigData::CardTextPercentOptions.size());
        for (const int percent : ConfigData::CardTextPercentOptions) {
            const auto value = std::to_string(percent);
            options.push_back({value, value + "%"});
        }
        return options;
    }();

    std::ostringstream out;
    RenderAppearancePreview(out, config, cardTextWidget);
    out << "<div class='row theme-picker-head'><div class='setting-title grow'>Theme presets</div>"
        << "<button class='row gap-sm theme-accent-button' data-action='edit-color' data-color-key='theme_accent' aria-label='Edit accent color'>"
        << "<span id='theme-accent-swatch' class='color-dot' style='background-color:" << CssColor(config.themeAccent) << "'></span>"
        << "<span>Accent color</span></button></div><div class='theme-presets'>";
    const auto current = Themes::Read(config);
    for (const auto& preset : Themes::Presets()) {
        const auto& p = preset.colors;
        out << "<button class='theme-preset" << (Themes::Equal(current, p) ? " selected" : "")
            << "' data-action='theme-preset' data-theme-id='" << Escape(preset.id) << "'>"
            << "<div class='preset-sample' aria-hidden='true' style='background-color:" << CssColor(p[0]) << ";color:" << CssColor(p[10]) << "'>"
            << "<span>Aa</span><div class='preset-swatch' style='background-color:" << CssColor(p[11]) << "'>"
            << "<span class='preset-mark' style='background-color:" << CssColor(Themes::ReadableText(p[11])) << "'></span></div></div>"
            << "<div class='theme-preset-name'>" << Escape(preset.name) << "</div></button>";
    }
    out << "</div>";
    if (editColorKey == "theme_accent") out << renderColorEditor("theme_accent", config.themeAccent);
    out << "<div id='theme-draft-status' class='setting-help'>"
        << (pending ? "Apply to keep these colors. Closing Settings discards them." : "")
        << "</div><div class='appearance-size'>"
        << "<div class='size-field'><div class='setting-name'>App scale</div>"
        << SelectControl("ui_scale", scales, currentScale) << "</div>"
        << "<div class='size-field size-card'><div class='setting-name'>Card to adjust</div>"
        << SelectControl("card_text_widget", cards, WidgetDomId(cardTextWidget)) << "</div>"
        << "<div class='size-field'><div class='setting-name'>Card text size</div>"
        << SelectControl("widget_text_percent", cardTextSizes, std::to_string(config.CardTextPercent(cardTextWidget)))
        << "</div></div><div class='setting-help'>At 100%, card text follows the app scale in both display modes.</div>"
        << SelectRow("motion_level", "Animations", "Full adds page transitions and chart animations. Windows can disable both.",
                     {{"0", "Off"}, {"1", "Subtle"}, {"2", "Full"}}, std::to_string(config.motion_level))
        << ToggleControl("compact_dashboard", "Compact dashboard", "Put stats on one line instead of separate tiles to fit more on screen.", config.compact_dashboard)
        << ToggleControl("raised_cards", "3D card edges", "Add shading and raised edges to cards, stat tiles and player rows.", config.raised_cards)
        << "<div class='settings-disclosure appearance-options'>"
        << Button("toggle-advanced-appearance", showAdvanced ? "Hide saved themes, colors and fonts" : "Show saved themes, colors and fonts", "ghost")
        << "<div id='theme-validation-message' class='theme-message" << (messageError ? " error" : "") << "'>" << Escape(message) << "</div>"
        << "<div id='theme-warnings' class='theme-warning'>";
    for (const auto& warning : Themes::Warnings(config))
        out << Escape(warning) << " ";
    out << "</div></div>";
    if (!showAdvanced) return out.str();

    out << "<div class='fold-options' id='advanced-appearance'><div id='theme-management'>" << SectionStart("Saved themes")
        << "<div class='theme-input-row'><input type='text' class='text' data-setting='theme_name' value='" << Escape(nameDraft)
        << "' placeholder='Theme name' aria-label='Theme name'/>" << Button("theme-save", "Save theme", "ghost")
        << Button("theme-copy", "Copy code", "ghost") << "</div>"
        << "<div class='theme-input-row'><input type='text' class='text mono theme-import' data-setting='theme_import' value='" << Escape(importDraft)
        << "' placeholder='Paste theme code' aria-label='Theme code'/>" << Button("theme-import", "Import", "ghost") << "</div>"
        << "<div class='setting-help'>Load or import a theme to preview it. Select Apply to keep it.</div>";
    for (size_t i = 0; i < config.custom_themes.size(); ++i) {
        out << "<div class='theme-saved-row'><span class='grow'>" << Escape(config.custom_themes[i].name)
            << "</span><button class='ghost' data-action='theme-load' data-theme-index='" << i << "'>Load</button>"
            << "<button class='ghost' data-action='theme-delete' data-theme-index='" << i << "'>Delete</button></div>";
    }
    out << ActionRow("Default colors", "Keeps your layout and saved themes.",
                     Button("reset-theme-colors", "Reset colors", "ghost") + (canUndo ? Button("theme-undo-reset", "Undo reset", "ghost") : std::string{}))
        << SectionEnd() << "</div>";

    out << "<div id='theme-colors'>" << SectionStart("Advanced colors")
        << "<div class='setting-help section-help'>Click a swatch or edit its hex value.</div>";
    const std::string_view activeGroup = openGroups.empty() ? std::string_view("Surfaces") : *openGroups.begin();
    std::set<std::string_view> renderedGroups;
    out << "<div class='theme-group-tabs'>";
    for (const auto& field : Themes::Fields()) {
        if (field.linkedTo != nullptr || !renderedGroups.insert(field.group).second) continue;
        out << "<button class='theme-group-toggle ghost" << (field.group == activeGroup ? " active" : "")
            << "' data-action='theme-toggle-group' data-theme-group='" << Escape(field.group) << "'>"
            << Escape(field.group) << "</button>";
    }
    out << "</div><div class='theme-group'>";
    for (const auto& field : Themes::Fields()) {
        if (field.linkedTo == nullptr && activeGroup == field.group) out << colorRow(field);
    }
    out << "</div>" << SectionEnd() << "</div>";

    auto fontOptions = [](const std::string& current) {
        static constexpr const char* kBundled[] = {"Inter", "JetBrains Mono", "Russo One"};
        std::vector<SelectOption> options;
        options.push_back({"", "Default"});
        for (const char* family : kBundled)
            options.push_back({family, std::string(family) + " (bundled)"});
        bool currentListed = current.empty() || std::any_of(std::begin(kBundled), std::end(kBundled), [&](const char* family) { return current == family; });
        for (const auto& family : FontService::SystemFontFamilies()) {
            if (std::any_of(std::begin(kBundled), std::end(kBundled), [&](const char* bundled) { return family == bundled; })) continue;
            currentListed |= family == current;
            options.push_back({family, family});
        }
        if (!currentListed) options.push_back({current, current + " (not installed)"});
        return options;
    };
    out << "<div id='appearance-fonts'>" << SectionStart("Fonts")
        << SelectRow("font_ui", "Text", "Labels and names. Default: Inter.", fontOptions(config.font_ui), config.font_ui)
        << SelectRow("font_mono", "Numbers", "Scores, MMR and stats. Default: JetBrains Mono.", fontOptions(config.font_mono), config.font_mono)
        << SelectRow("font_display", "Titles", "Card titles and headlines. Default: Russo One.", fontOptions(config.font_display), config.font_display)
        << ActionRow("Default fonts", "Restores all three fonts.", Button("reset-fonts", "Reset fonts", "ghost"))
        << SectionEnd() << "</div></div>";

    return out.str();
}

std::string SettingsPages::RenderFormatting(const ConfigData& config) {
    std::ostringstream out;
    out << SectionStart("Units and formatting")
        << SelectRow("speed_units", "Speed units", "", {{"metric", "Kilometers per hour"}, {"imperial", "Miles per hour"}}, config.imperial_units ? "imperial" : "metric")
        << SelectRow("crossbar_display_mode", "Crossbar hit display", "", {{"raw", "Raw Force (UU/s)"}, {"speed", "Speed (MPH/KPH)"}}, config.crossbar_display_mode)
        << ToggleControl("use_roman_numerals", "Use Roman numerals", "I, II, III in rank labels.", config.use_roman_numerals)
        << SectionEnd();
    return out.str();
}
