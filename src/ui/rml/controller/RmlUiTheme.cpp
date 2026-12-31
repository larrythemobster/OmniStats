#include "ui/rml/RmlUiPch.hpp"
#include "ui/rml/controller/RmlUiController.hpp"
#include <shobjidl.h>
#include <commdlg.h>

#include "core/config/AppVersion.hpp"
#include "utils/Storage.hpp"
#include "core/config/StatsApiConfig.hpp"
#include "database/DatabaseManager.hpp"
#include "network/ExternalUpdaterLauncher.hpp"
#include <string>
#include <string_view>
#include "ui/Formatting.hpp"
#include "ui/window/KeyNames.hpp"
#include "ui/rml/backend/RmlInputWin32.hpp"
#include "ui/rml/widgets/RmlMmrGraphLines.hpp"

#include "ui/rml/controller/RmlUiHelpers.hpp"
#include "core/config/Themes.hpp"
#include <cctype>
#include <charconv>
#include <map>
#include <regex>

namespace {
    ColorRGBA MixThemeColor(ColorRGBA a, ColorRGBA b, float t) {
        t = std::clamp(t, 0.0f, 1.0f);
        return {a.r + (b.r - a.r) * t, a.g + (b.g - a.g) * t,
                a.b + (b.b - a.b) * t, a.a + (b.a - a.a) * t};
    }

    ColorRGBA AccentOn(ColorRGBA accent, ColorRGBA background) {
        accent.a = 1.0f;
        background.a = 1.0f;
        const ColorRGBA ink = Themes::ReadableText(background);
        for (int i = 0; i < 20 && Themes::Contrast(accent, background) < 4.5; ++i)
            accent = MixThemeColor(accent, ink, 0.15f);
        return accent;
    }

    ColorRGBA SwatchColor(std::string_view hex) {
        unsigned value = 0;
        std::from_chars(hex.data() + 1, hex.data() + hex.size(), value, 16);
        return {((value >> 16) & 255) / 255.0f, ((value >> 8) & 255) / 255.0f, (value & 255) / 255.0f, 1.0f};
    }

    std::string CardTextStyleSheet(const std::string& source) {
        static const std::regex absoluteFontSize(R"(\bfont-size:\s*([0-9]+(?:\.[0-9]+)?)dp\b)");
        std::map<std::string, float> sizes;
        std::string css;
        css.reserve(source.size());
        auto tail = source.cbegin();
        for (std::sregex_iterator match(source.begin(), source.end(), absoluteFontSize), end; match != end; ++match) {
            const auto number = (*match)[1].str();
            float size = 0.0f;
            if (std::from_chars(number.data(), number.data() + number.size(), size).ec != std::errc{}) continue;
            std::string key = "--card-font-" + number;
            std::replace(key.begin(), key.end(), '.', '_');
            sizes.try_emplace(key, size);
            css.append(tail, (*match)[0].first);
            css.append("font-size: var(").append(key).append(", ").append(number).append("dp)");
            tail = (*match)[0].second;
        }
        css.append(tail, source.cend());

        std::ostringstream overrides;
        for (const int percent : ConfigData::CardTextPercentOptions) {
            if (percent == 100) continue;
            const float scale = percent / 100.0f;
            const float columnScale = std::max(scale, 1.0f);
            overrides << "\n.card-text-" << percent << " {font-size:" << 15.0f * scale << "dp;";
            for (const auto& [key, size] : sizes)
                overrides << key << ':' << size * scale << "dp;";
            overrides << "--card-lobby-name-width:" << 135.0f * columnScale << "dp;"
                      << "--card-lobby-rank-width:" << 68.0f * columnScale << "dp;}\n";
        }
        css += overrides.str();
        return css;
    }

    // Keep packaged state colors intact when the corresponding palette is unchanged.
    std::string ThemeStyleSheet(std::string_view source, const ConfigData& config, bool light) {
        static const ConfigData defaults;
        const RmlUiDetail::Hsv originalAccent = RmlUiDetail::RgbToHsv(defaults.themeAccent);
        const RmlUiDetail::Hsv chosenAccent = RmlUiDetail::RgbToHsv(config.themeAccent);
        const auto trim = [](std::string_view text) {
            while (!text.empty() && std::isspace(static_cast<unsigned char>(text.front())))
                text.remove_prefix(1);
            while (!text.empty() && std::isspace(static_cast<unsigned char>(text.back())))
                text.remove_suffix(1);
            return text;
        };
        std::string result;
        result.reserve(source.size());
        std::string_view selector;
        size_t statement = 0;
        bool inBlock = false;
        for (size_t i = 0; i < source.size();) {
            if (source[i] == '/' && i + 1 < source.size() && source[i + 1] == '*') {
                const size_t end = source.find("*/", i + 2);
                const size_t count = end == std::string_view::npos ? source.size() - i : end + 2 - i;
                result.append(source.substr(i, count));
                i += count;
                if (!inBlock) statement = i;
                continue;
            }
            if (source[i] == '{') {
                selector = source.substr(statement, i - statement);
                inBlock = true;
                statement = i + 1;
            } else if (source[i] == '}') {
                inBlock = false;
                statement = i + 1;
            } else if (source[i] == ';' && inBlock) {
                statement = i + 1;
            }
            if (inBlock && source[i] == '#') {
                size_t end = i + 1;
                while (end < source.size() && std::isxdigit(static_cast<unsigned char>(source[end])))
                    ++end;
                const size_t digits = end - i - 1;
                const auto decl = source.substr(statement, i - statement);
                const auto colon = decl.find(':');
                const bool picker = selector.find(".color-field") != std::string_view::npos ||
                                    selector.find(".color-hue") != std::string_view::npos ||
                                    selector.find(".color-dot") != std::string_view::npos;
                const bool scrim = selector.find("backdrop") != std::string_view::npos ||
                                   selector.find(".dashboard-modal") != std::string_view::npos;
                if ((digits == 6 || digits == 8) && colon != std::string_view::npos && !picker && !scrim) {
                    const auto hex = [&](size_t p) {
                        const auto digit = [](char c) { return c <= '9' ? c - '0' : (c | 32) - 'a' + 10; };
                        return (digit(source[p]) * 16 + digit(source[p + 1])) / 255.0f;
                    };
                    ColorRGBA c{hex(i + 1), hex(i + 3), hex(i + 5), digits == 8 ? hex(i + 7) : 1.0f};
                    const float lo = std::min({c.r, c.g, c.b});
                    const float hi = std::max({c.r, c.g, c.b});
                    const auto property = decl.substr(0, colon);
                    const bool foreground = property.find("color") != std::string_view::npos &&
                                            property.find("background") == std::string_view::npos &&
                                            property.find("border") == std::string_view::npos;
                    const bool shadow = property.find("shadow") != std::string_view::npos;
                    // Window icons are drawn with borders, so they take text colors.
                    const bool icon = selector.find(".win-icon") != std::string_view::npos;
                    const bool semantic = selector.find("loss") != std::string_view::npos ||
                                          selector.find("danger") != std::string_view::npos ||
                                          selector.find("error") != std::string_view::npos ||
                                          selector.find("platform-") != std::string_view::npos ||
                                          selector.find(".blue") != std::string_view::npos ||
                                          selector.find(".orange") != std::string_view::npos;
                    const auto name = trim(selector);
                    const auto prop = trim(property);
                    std::optional<ColorRGBA> control;
                    if (name == "button, .button") {
                        if (prop == "background-color") control = config.themeButtonBg;
                        if (prop == "border") control = config.themeButtonBorder;
                    } else if (name == "button:hover, .button:hover") {
                        if (prop == "background-color") control = config.themeButtonHover;
                        if (prop == "border-color") {
                            control = config.themeButtonBorder;
                            control->r = std::clamp(control->r * 80.0f / 57.0f, 0.0f, 1.0f);
                            control->g = std::clamp(control->g * 80.0f / 57.0f, 0.0f, 1.0f);
                            control->b = std::clamp(control->b * 80.0f / 57.0f, 0.0f, 1.0f);
                        }
                    } else if (name == "button:active, .button:active" && prop == "background-color") {
                        control = config.themeButtonPressed;
                    } else if (name == "input.text, input.password, select") {
                        if (prop == "background-color") control = config.themeInputBg;
                        if (prop == "border") control = config.themeInputBorder;
                        if (prop == "color") control = config.themeInputText;
                    } else if (name == ".badge" && prop == "background-color") {
                        control = config.themeBadgeBg;
                    }
                    if (control) {
                        result += RmlUiDetail::CssColor(*control);
                        i = end;
                        continue;
                    }
                    if (prop.find("border") != std::string_view::npos && hi - lo < 0.13f && !semantic && !icon) {
                        ColorRGBA mapped = config.themeBorder;
                        if (light) {
                            mapped.a *= c.a;
                        } else {
                            mapped.r = std::clamp(c.r * mapped.r / defaults.themeBorder.r, 0.0f, 1.0f);
                            mapped.g = std::clamp(c.g * mapped.g / defaults.themeBorder.g, 0.0f, 1.0f);
                            mapped.b = std::clamp(c.b * mapped.b / defaults.themeBorder.b, 0.0f, 1.0f);
                            mapped.a = std::clamp(c.a * mapped.a / defaults.themeBorder.a, 0.0f, 1.0f);
                        }
                        result += RmlUiDetail::CssColor(mapped);
                        i = end;
                        continue;
                    }
                    if (light && foreground && hi - lo >= 0.13f) {
                        ColorRGBA mapped = AccentOn(c, config.themeSettingsPanel);
                        mapped.a = c.a;
                        result += RmlUiDetail::CssColor(mapped);
                        i = end;
                        continue;
                    }
                    const bool red = c.r > 0.45f && c.r > c.g * 1.8f && c.r > c.b * 1.8f && c.g < 0.35f && c.b < 0.4f;
                    if (red && !semantic) {
                        RmlUiDetail::Hsv mappedHue = RmlUiDetail::RgbToHsv(c);
                        mappedHue.h = std::fmod(mappedHue.h + chosenAccent.h - originalAccent.h + 360.0f, 360.0f);
                        mappedHue.s *= chosenAccent.s;
                        mappedHue.v = std::clamp(mappedHue.v * chosenAccent.v / originalAccent.v, 0.0f, 1.0f);
                        ColorRGBA mapped = RmlUiDetail::HsvToRgb(mappedHue, c.a);
                        if (light && foreground) mapped = AccentOn(mapped, config.themeSettingsPanel);
                        mapped.a = c.a;
                        result += RmlUiDetail::CssColor(mapped);
                        i = end;
                        continue;
                    }
                    if (light && !foreground && !semantic && c.r > c.g * 1.25f && c.r > c.b * 1.15f && hi < 0.35f) {
                        ColorRGBA mapped = MixThemeColor(config.themeSettingsPanel, config.themeAccent, 0.12f);
                        mapped.a = c.a;
                        result += RmlUiDetail::CssColor(mapped);
                        i = end;
                        continue;
                    }
                    if (!light && hi - lo < 0.13f && !shadow && !semantic) {
                        ColorRGBA mapped = c;
                        if (foreground) {
                            const bool secondary = hi < 0.75f;
                            const ColorRGBA target = secondary ? config.themeMuted : config.themeText;
                            const ColorRGBA original = secondary ? defaults.themeMuted : defaults.themeText;
                            mapped.r *= target.r / original.r;
                            mapped.g *= target.g / original.g;
                            mapped.b *= target.b / original.b;
                        } else if (hi < 0.55f) {
                            mapped.r += config.themeSettingsPanel.r - defaults.themeSettingsPanel.r;
                            mapped.g += config.themeSettingsPanel.g - defaults.themeSettingsPanel.g;
                            mapped.b += config.themeSettingsPanel.b - defaults.themeSettingsPanel.b;
                        }
                        mapped.r = std::clamp(mapped.r, 0.0f, 1.0f);
                        mapped.g = std::clamp(mapped.g, 0.0f, 1.0f);
                        mapped.b = std::clamp(mapped.b, 0.0f, 1.0f);
                        result += RmlUiDetail::CssColor(mapped);
                        i = end;
                        continue;
                    }
                    if (light && hi - lo < 0.13f && !shadow) {
                        ColorRGBA mapped;
                        if (foreground) {
                            mapped = MixThemeColor(config.themeMuted, config.themeText, std::clamp((hi - 0.45f) / 0.5f, 0.0f, 1.0f));
                        } else if (hi > 0.65f) {
                            mapped = config.themeText;
                        } else {
                            const float adjustment = 0.10f - hi * 0.42f;
                            mapped = config.themeSettingsPanel;
                            mapped.r = std::clamp(mapped.r + adjustment, 0.0f, 1.0f);
                            mapped.g = std::clamp(mapped.g + adjustment, 0.0f, 1.0f);
                            mapped.b = std::clamp(mapped.b + adjustment, 0.0f, 1.0f);
                        }
                        mapped.a = c.a;
                        result += RmlUiDetail::CssColor(mapped);
                        i = end;
                        continue;
                    }
                }
            }
            result += source[i++];
        }
        return result;
    }
}

using namespace RmlUiDetail;

// Keeps an immutable copy of the document's packaged RCSS. Theme changes are
// layered on top as a stylesheet, so newly created DOM automatically gets the
// current colors without rescanning every matching element after each
// SetInnerRML call.
void RmlUiController::CaptureBaseStyleSheet() {
    m_baseStyleSheet.reset();
    m_baseStyleSheetSource.clear();
    m_scaledCardStyleSheetSource.clear();
    if (const auto file = m_fileInterface.Open("res://omnistats.rcss")) {
        m_baseStyleSheetSource.resize(m_fileInterface.Length(file));
        m_baseStyleSheetSource.resize(m_fileInterface.Read(m_baseStyleSheetSource.data(), m_baseStyleSheetSource.size(), file));
        m_fileInterface.Close(file);
    }
    if (!m_document) return;
    if (const auto* packagedStyle = m_document->GetStyleSheetContainer()) {
        if (auto emptyStyle = Rml::Factory::InstanceStyleSheetString("#__omnistats_theme_base__ { color: inherit; }"))
            m_baseStyleSheet = packagedStyle->CombineStyleSheetContainer(*emptyStyle);
    }
}

void RmlUiController::ReloadUiResources() {
    if (!m_document) return;
    Rml::Factory::ClearStyleSheetCache();
    Rml::Factory::ClearTemplateCache();
    m_document->ReloadStyleSheet();
    CaptureBaseStyleSheet();
    // View documents hold their markup in RML, so reload them whole.
    CloseViewDocuments();
    LoadViewDocuments();
    if (m_onboarding.IsVisible()) RefreshOnboarding();
    if (m_history.IsVisible()) RefreshHistory(true);
    if (m_accounts.IsVisible()) RefreshAccounts(true);
    UpdateThemeProperties();
    RebuildVisibleUi(true, true);
    if (m_state && m_state->ui.showMenu) RebuildSettings();
    ShowToast("Reloaded UI resources from " + m_fileInterface.OverrideDirectory());
}

void RmlUiController::UpdateThemeProperties() {
    if (!m_document || !m_baseStyleSheet) return;
    const ConfigData config = m_themeEditor.PreviewConfig();
    const ConfigData& m_config = config;
    const bool light = Themes::IsLight(config);
    Rml::SharedPtr<Rml::StyleSheetContainer> baseStyle = m_baseStyleSheet;
    m_scaledCardFonts = std::ranges::any_of(config.card_text_percent, [](int scale) { return scale != 100; });
    if (!m_baseStyleSheetSource.empty()) {
        // RmlUi invalidates variable-backed font sizes on every selector change, including hover.
        if (m_scaledCardFonts && m_scaledCardStyleSheetSource.empty())
            m_scaledCardStyleSheetSource = CardTextStyleSheet(m_baseStyleSheetSource);
        const auto& source = m_scaledCardFonts ? m_scaledCardStyleSheetSource : m_baseStyleSheetSource;
        if (auto mapped = Rml::Factory::InstanceStyleSheetString(ThemeStyleSheet(source, config, light))) {
            if (auto combined = m_baseStyleSheet->CombineStyleSheetContainer(*mapped)) baseStyle = std::move(combined);
        }
    }

    const std::string bg = CssColor(m_config.themeBg);
    const std::string panel = CssColor(m_config.themeSettingsPanel);
    const std::string text = CssColor(m_config.themeText);
    const std::string accent = CssColor(m_config.themeAccent);
    const std::string win = CssColor(m_config.themeWin);
    const std::string loss = CssColor(m_config.themeLoss);
    const std::string dim = CssColor(m_config.themeDim);
    const std::string muted = CssColor(m_config.themeMuted);
    const std::string graph = CssColor(AccentOn(m_config.themeGraphLine, m_config.themeGraphPanel));
    const std::string baseline = CssColor(m_config.themeGraphBaseline);
    const std::string topbar = CssColor(m_config.themeTopbar);
    const std::string graphPanel = CssColor(m_config.themeGraphPanel);
    const auto scaledColor = [light](ColorRGBA color, float rgbScale, float alpha = -1.0f) {
        if (light && std::min({color.r, color.g, color.b}) > 0.55f && rgbScale != 1.0f) {
            const float adjustment = (1.0f - rgbScale) * 0.25f;
            color.r = std::clamp(color.r + adjustment, 0.0f, 1.0f);
            color.g = std::clamp(color.g + adjustment, 0.0f, 1.0f);
            color.b = std::clamp(color.b + adjustment, 0.0f, 1.0f);
        } else {
            color.r = std::clamp(color.r * rgbScale, 0.0f, 1.0f);
            color.g = std::clamp(color.g * rgbScale, 0.0f, 1.0f);
            color.b = std::clamp(color.b * rgbScale, 0.0f, 1.0f);
        }
        if (alpha >= 0.0f) color.a = std::clamp(alpha, 0.0f, 1.0f);
        return CssColor(color);
    };
    const ColorRGBA accentFill = m_config.themeAccent;
    const std::string accentDark = CssColor(config.themeSelection);
    const ColorRGBA accentMidColor{accentFill.r * 0.62f, accentFill.g * 0.62f, accentFill.b * 0.62f, 1.0f};
    const std::string accentMid = CssColor(accentMidColor);
    const auto labelOn = [&](ColorRGBA requested, ColorRGBA background) {
        background = Themes::Composite(background, config.themeSettingsPanel);
        return CssColor(Themes::Contrast(requested, background) >= 4.5 ? requested : Themes::ReadableText(background));
    };
    const std::string accentInk = labelOn(config.themeText, accentMidColor);

    // Theme overrides are compiled only when a theme value actually changes.
    // Keeping them in the document stylesheet means structural DOM rebuilds do
    // not need class/selector scans or local-property reapplication.
    std::ostringstream css;
    const auto rule = [&](std::string_view selectors, std::string_view property, const std::string& value) {
        // Prefix theme rules with the document id so the dynamic theme has the
        // same practical precedence as the old local SetProperty() pass, even
        // over more-specific packaged hover/state rules.
        size_t begin = 0;
        bool first = true;
        while (begin < selectors.size()) {
            const size_t comma = selectors.find(',', begin);
            const size_t end = comma == std::string_view::npos ? selectors.size() : comma;
            std::string_view selector = selectors.substr(begin, end - begin);
            while (!selector.empty() && selector.front() == ' ')
                selector.remove_prefix(1);
            while (!selector.empty() && selector.back() == ' ')
                selector.remove_suffix(1);
            if (!first) css << ", ";
            if (selector == "#app")
                css << selector;
            else
                css << "#app " << selector;
            first = false;
            if (comma == std::string_view::npos) break;
            begin = comma + 1;
        }
        css << " { " << property << ": " << value << "; }\n";
    };

    rule("#app", "color", text);
    rule(".card", "background-color", bg);
    rule(".dashboard-shell", "background-color", scaledColor(m_config.themeBg, 0.55f, 1.0f));
    for (const char* selector : {".card", ".card-title", ".value", ".metric-value", ".setting-name", ".setting-title", ".debug-value",
                                 ".tooltip-bubble", ".color-editor-panel", ".setting-section"})
        rule(selector, "color", text);
    rule("button, .button", "color", CssColor(config.themeButtonText));
    rule("input.text, input.password, select, select selectvalue, select selectbox option, textarea", "color", CssColor(config.themeInputText));
    rule("select selectbox, textarea", "background-color", CssColor(config.themeInputBg));
    rule("select, input.text, input.password, textarea", "border-color", CssColor(config.themeInputBorder));

    rule(".settings-window", "background-color", panel);
    rule(".settings-header", "background-color", scaledColor(m_config.themeSettingsPanel, 1.08f, 1.0f));
    rule(".settings-sidebar", "background-color", scaledColor(m_config.themeSettingsPanel, 0.90f, 1.0f));
    const auto panelInk = Themes::ReadableText(config.themeSettingsPanel);
    const auto line = CssColor(config.themeBorder);
    rule(".settings-window, .settings-header, .settings-sidebar, .settings-footer, .settings-support, .settings-directory, .layout-summary", "border-color", line);
    rule(".settings-sidebar button", "color", labelOn(config.themeMuted, config.themeSettingsPanel));
    rule(".settings-sidebar button:hover, .settings-directory button:hover", "background-color", CssColor(config.themeRowHover));
    rule(".settings-sidebar button:hover", "color", labelOn(config.themeText, config.themeRowHover));
    rule(".settings-window .setting-help, .settings-header .label, .settings-page .destination-arrow", "color", labelOn(config.themeMuted, config.themeSettingsPanel));
    const auto moreHint = MixThemeColor(config.themeMuted, config.themeSettingsPanel, 0.22f);
    rule(".settings-sidebar .settings-more-hint", "color", CssColor(AccentOn(moreHint, config.themeSettingsPanel)));
    rule(".settings-sidebar .settings-more:hover .settings-more-hint", "color", CssColor(AccentOn(moreHint, Themes::Composite(config.themeRowHover, config.themeSettingsPanel))));
    rule(".settings-sidebar .settings-more.active .settings-more-hint", "color", CssColor(AccentOn(moreHint, Themes::Composite(config.themeSelection, config.themeSettingsPanel))));
    rule(".layout-map", "background-color", CssColor(MixThemeColor(config.themeSettingsPanel, panelInk, 0.04f)));
    rule(".layout-map, .layout-map .pitch, .layout-map .circle, .layout-map .box", "border-color", line);
    rule(".layout-map .halfway", "background-color", line);
    const auto diagram = AccentOn(config.themeAccent, config.themeSettingsPanel);
    rule("#drag-label", "background-color", panel);
    rule("#drag-label", "color", labelOn(config.themeText, config.themeSettingsPanel));
    rule("#drag-label", "border-color", CssColor(diagram));
    rule("#drag-insertion", "background-color", CssColor(diagram));
    rule(".layout-face, .layout-key", "background-color", CssColor(MixThemeColor(config.themeSettingsPanel, panelInk, 0.20f)));
    rule(".layout-face, .layout-key", "border-color", CssColor(MixThemeColor(config.themeSettingsPanel, panelInk, 0.62f)));
    const auto firstGroup = MixThemeColor(config.themeSettingsPanel, config.themeAccent, 0.38f);
    rule(".layout-face, .layout-key", "color", CssColor(panelInk));
    rule(".layout-face.first, .layout-key.first", "background-color", CssColor(firstGroup));
    rule(".layout-face.first, .layout-key.first", "border-color", CssColor(diagram));
    rule(".layout-face.first, .layout-key.first", "color", labelOn(config.themeText, firstGroup));
    rule(".card-member button.card-open", "background-color", "transparent");
    rule(".card-member button.card-open:hover, .card-member button.card-open:focus", "background-color", CssColor(config.themeRowHover));
    rule(".layout-stack.drop-before .layout-face, .layout-stack.drop-after .layout-face, .layout-block.selected .layout-face", "background-color", CssColor(diagram));
    rule(".layout-stack.drop-before .layout-face, .layout-stack.drop-after .layout-face, .layout-block.selected .layout-face", "color", CssColor(Themes::ReadableText(diagram)));
    rule(".settings-page .setting-row.matched-card", "background-color", accentDark);
    rule(".settings-page", "background-color", panel);
    rule(".settings-footer", "background-color", scaledColor(m_config.themeSettingsPanel, 1.05f, 1.0f));
    rule(".update-dialog", "background-color", panel);
    rule(".accounts-window", "background-color", panel);
    rule(".accounts-detail-card", "background-color", panel);
    rule(".accounts-dialog-card", "background-color", panel);

    // Top bar and graph panel are their own layers, deliberately not derived
    // from the shell background so each stays configurable on its own.
    rule(".dashboard-topbar", "background-color", topbar);
    rule(".topbar-actions button.ghost", "color", labelOn(config.themeButtonText, config.themeTopbar));
    rule(".topbar-actions button.ghost:hover", "background-color", CssColor(config.themeRowHover));
    rule(".topbar-actions button.ghost:hover", "color", labelOn(config.themeButtonText, Themes::Composite(config.themeRowHover, config.themeTopbar)));
    rule(".topbar-actions button.ghost:active", "background-color", CssColor(config.themeSelection));
    rule(".topbar-actions button.ghost:active", "color", labelOn(config.themeText, config.themeSelection));
    rule(".win-icon-restore .restore-front", "background-color", topbar);
    rule(".graph-wrap", "background-color", graphPanel);
    rule(".graph-band-label, .graph-band-short, .graph-rank-label, .graph-label", "font-effect",
         "outline(1dp " + scaledColor(m_config.themeGraphPanel, 1.0f, 0.85f) + ")");

    for (const char* selector : {".card-subtitle", ".stat-section-title", ".label", ".metric-label", ".muted", ".badge",
                                 ".running-indicator", ".roster-footer", ".rank-table-row", ".debug-label", ".match-mode",
                                 ".lobby-rank-header", ".setting-help"})
        rule(selector, "color", muted);
    for (const char* selector : {".dim", ".lobby-rank-matches", ".dashboard-edit-zone", ".match-time"})
        rule(selector, "color", dim);
    rule(".match-header .match-mode, .match-header .match-score, .match-header .match-mmr, .match-header .match-time", "color", muted);
    // The table paints the row color so its rounded corners stay visible.
    rule(".lobby-rank-table, .gamemode-breakdown, .match-stats .match-group", "background-color", CssColor(m_config.themeRosterCard));
    rule(".lobby-rank-table .lobby-rank-row", "background-color", "transparent");
    rule(".lobby-rank-table .lobby-rank-header, .gamemode-breakdown .gamemode-header, .match-stats .match-stat-header", "background-color", scaledColor(m_config.themeBg, 0.70f, 0.80f));
    const auto accentLabel = AccentOn(config.themeAccent, config.themeSettingsPanel);
    rule(".accent", "color", CssColor(accentLabel));
    rule(".tournament-countdown .tournament-remaining, .tournament-topbar .tournament-remaining, .tournament-topbar.starting-soon .tournament-remaining", "color",
         CssColor(MixThemeColor(accentLabel, Themes::ReadableText(config.themeSettingsPanel), 0.17f)));
    for (const char* selector : {".badge.accent", ".accounts-active-label", ".choice-check"}) {
        rule(selector, "color", accentInk);
        rule(selector, "background-color", accentMid);
        rule(selector, "border-color", accent);
    }
    rule(".accounts-active-dot", "background-color", accent);
    const bool raised = m_config.raised_cards;
    const auto gradient = [raised](ColorRGBA top, ColorRGBA bottom) {
        if (!raised) top = bottom = MixThemeColor(top, bottom, 0.5f);
        return "vertical-gradient(" + CssColor(top) + " " + CssColor(bottom) + ")";
    };
    const auto ink = [light](float alpha) { return light ? ColorRGBA{0, 0, 0, alpha} : ColorRGBA{1, 1, 1, alpha}; };
    const auto bevel = [&](std::string_view selectors, float strength) {
        const auto side = CssColor(ink((light ? 0.10f : 0.06f) * strength));
        rule(selectors, "border-top-color", CssColor(ink((light ? 0.07f : 0.16f) * strength)));
        rule(selectors, "border-left-color", side);
        rule(selectors, "border-right-color", side);
        rule(selectors, "border-bottom-color", CssColor({0, 0, 0, (light ? 0.24f : 0.70f) * strength}));
    };
    const std::string raisedCards = ".dashboard-widget, .overlay-card, [data-card='session-view'], .whats-new-card, .whats-new-tile, .appearance-preview";
    if (raised) {
        bevel(raisedCards + ", .team-block .player-row", 1.f);
        rule(raisedCards, "decorator", gradient({1.0f, 1.0f, 1.0f, light ? 0.45f : 0.07f}, {1.0f, 1.0f, 1.0f, light ? 0.10f : 0.03f}));
    } else {
        rule(raisedCards, "border-color", line);
        rule(".team-block .player-row", "border-color", "transparent");
    }
    rule(".whats-new-tile", "background-color", CssColor(config.themeRosterCard));
    rule(".whats-new-head", "decorator", "horizontal-gradient(" + CssColor({accentFill.r, accentFill.g, accentFill.b, 0.38f}) + " " + CssColor({accentFill.r, accentFill.g, accentFill.b, 0.04f}) + ")");
    rule(".whats-new-title, .whats-new-name", "color", text);
    rule(".whats-new-version, .whats-new-detail, .whats-new-section", "color", muted);
    rule(".overlay-card.overlay-edit", "border-color", accent);
    rule(".overlay-card.dock-hover-target", "border-color", accent);
    rule(".overlay-card.dock-hover-target", "background-color", CssColor(MixThemeColor(m_config.themeBg, accentFill, 0.12f)));
    rule(".dashboard-edit-active .dashboard-widget", "border-color", line);
    rule(".dashboard-widget.dragging", "border-color", accent);
    rule(".settings-nav button.search-result.active", "background-color", CssColor(config.themeRowHover));
    rule(".settings-nav button.search-result.active", "border-color", labelOn(config.themeText, config.themeSettingsPanel));
    rule(".settings-sidebar button.active, .settings-sidebar .settings-rail-ink", "background-color", accentDark);
    rule(".settings-sidebar button.active", "color", labelOn(config.themeText, config.themeSelection));
    rule(".choice-card.selected", "border-color", accent);
    rule(".choice-card.selected, .session-row.item.selected", "background-color", accentDark);
    rule("#app button:focus-visible", "border-color", labelOn(config.themeText, config.themeBg));
    rule(".session-row.item:hover, .history-row.item:hover, .accounts-row.item:hover, .people-row.item:hover, .settings-page .setting-row:hover", "background-color", CssColor(config.themeRowHover));
    rule("select selectbox option:checked", "background-color", accentDark);
    rule("select selectbox option:hover, select selectbox option:checked", "color", CssColor(config.themeInputText));
    // The rank art is mostly white, so it needs shading to show on a light card.
    if (light) rule(".rank-badge .rank-icon, .review-rank-icon", "image-color", "#9a94a8");
    rule(".player-row", "background-color", CssColor(m_config.themeRosterCard));
    rule(".player-row.self", "background-color", CssColor(m_config.themeRosterCardSelf));
    struct TeamTint {
        std::string block;
        ColorRGBA color, row;
    };
    std::array<TeamTint, 2> teamTints{{{".team-block.blue ", {0.29f, 0.588f, 1.0f, 1.0f}, {}},
                                       {".team-block.orange ", {1.0f, 0.588f, 0.243f, 1.0f}, {}}}};
    for (auto& team : teamTints) {
        const auto tint = [&](float alpha) { return ColorRGBA{team.color.r, team.color.g, team.color.b, alpha}; };
        team.row = Themes::Composite(tint(0.24f), Themes::Composite(config.themeRosterCard, config.themeBg));
        // The tint is a decorator so the user's row colors stay in effect underneath it.
        rule(team.block + ".player-row", "decorator", gradient(tint(0.24f), tint(0.14f)));
        rule(team.block + ".player-row", "border-left-color", CssColor(team.color));
        rule(team.block + ".team-header .value", "color", CssColor(AccentOn(team.color, config.themeBg)));
        rule(team.block + ".player-count", "color", CssColor(AccentOn(config.themeMuted, team.row)));
        rule(team.block + ".encounter-with", "color", CssColor(AccentOn({0.22f, 0.741f, 0.973f, 1.0f}, team.row)));
        rule(team.block + ".encounter-against", "color", CssColor(AccentOn({0.984f, 0.749f, 0.141f, 1.0f}, team.row)));
        for (const auto& swatch : kPlatformPalette)
            rule(team.block + "." + swatch.className, "color", CssColor(AccentOn(SwatchColor(swatch.color), team.row)));
    }
    constexpr std::string_view tiles = ".live-tiles .glance-metrics > .metric-row, .live-tiles .mini-metric";
    constexpr std::string_view liveCards = ".live-tiles .dashboard-widget, .overlay-card, [data-card='session-view']";
    rule(liveCards, "decorator",
         light ? gradient(ink(0.02f), ink(0.08f)) : gradient(ink(0.08f), ink(0.02f)));
    rule(tiles, "decorator", light ? gradient(ink(0.035f), ink(0.12f)) : gradient(ink(0.12f), ink(0.035f)));
    if (raised) {
        bevel(tiles, 0.8f);
    } else {
        rule(tiles, "border-color", "transparent");
        rule(liveCards, "border-color", "transparent");
    }
    if (config.font_display.empty())
        rule(".live-tiles .dashboard-widget-title .name, .live-tiles .overlay-widget-title, .live-tiles .card-title", "font-family", "\"Inter\"");
    rule(".live-tiles .lobby-rank-table .lobby-rank-row.self", "decorator", gradient(ink(0.065f), ink(0.065f)));
    rule(".roster-footer b", "background-color", CssColor(ink(0.09f)));
    rule(".roster-footer b", "color", labelOn(config.themeText, config.themeBg));

    for (const char* selector : {".note-badge", ".chip.chip-tag", ".scout-tag"}) {
        rule(selector, "background-color", CssColor(m_config.themeScoutTag));
        rule(selector, "color", CssColor(Themes::ReadableText(Themes::Composite(m_config.themeScoutTag, m_config.themeRosterCard))));
        rule(selector, "border-color", scaledColor(m_config.themeScoutTag, 1.35f, 1.0f));
    }
    rule(".note-badge:hover, .scout-tag:hover", "border-color", scaledColor(m_config.themeScoutTag, 1.9f, 1.0f));
    rule(".player-chip", "background-color", scaledColor(m_config.themeRosterCard, 1.3f, 0.85f));
    rule(".stat-cell, .mini-metric, .live-tiles .glance-metrics > .metric-row", "background-color", CssColor(m_config.themeStatBox));
    rule(".match-data", "background-color", CssColor(m_config.themeMatchRow));
    rule(".match-data.match-even", "background-color", CssColor(m_config.themeMatchRow));
    rule(".match-data.match-odd", "background-color", CssColor(m_config.themeMatchRowAlt));
    rule(".match-data:hover", "background-color", scaledColor(m_config.themeMatchRow, 1.35f, 0.85f));
    rule("button.primary, .button.primary", "background-color", CssColor(config.themePrimaryButton));
    rule("button.primary, .button.primary", "border-color", CssColor(config.themePrimaryBorder));
    rule("button.primary, .button.primary", "color", labelOn(config.themeButtonText, config.themePrimaryButton));
    rule("button.primary:hover, .button.primary:hover", "background-color", CssColor(config.themePrimaryHover));
    rule("button.primary:hover, .button.primary:hover", "color", labelOn(config.themeButtonText, config.themePrimaryHover));
    rule("button.primary:active, .button.primary:active", "background-color", CssColor(config.themePrimaryPressed));
    rule("button.primary:active, .button.primary:active", "color", labelOn(config.themeButtonText, config.themePrimaryPressed));
    rule("button.version-update", "color", accent);
    rule("button.version-update:hover", "color", accent);
    rule("button.version-update:hover", "background-color", accentDark);
    rule("button.version-update:hover", "border-color", accentMid);
    rule("button.version-update.failed", "color", loss);
    rule("input.text:focus, input.password:focus, select:focus, select:checked", "border-color", accent);
    rule("input.checkbox:checked", "border-color", scaledColor(m_config.themeAccent, 1.6f, 1.0f));
    rule("input.checkbox:checked", "background-color", accent);
    rule("input.checkbox:checked ~ .toggle-thumb", "background-color", accentInk);
    rule("input.range sliderprogress", "background-color", accentMid);
    rule("input.range sliderbar", "border-color", accent);
    rule("scrollbarvertical, scrollbarhorizontal", "background-color", panel);
    rule("scrollbarvertical sliderbar, scrollbarhorizontal sliderbar", "background-color", CssColor(AccentOn(config.themeMuted, config.themeSettingsPanel)));
    rule("scrollbarvertical sliderbar:hover, scrollbarhorizontal sliderbar:hover", "background-color", labelOn(config.themeText, config.themeSettingsPanel));
    rule("scrollbarvertical sliderbar:active, scrollbarhorizontal sliderbar:active", "background-color", CssColor(AccentOn(config.themeAccent, config.themeSettingsPanel)));

    ColorRGBA softBorder = config.themeBorder;
    softBorder.a *= 0.6f;
    const std::string lineSoft = CssColor(softBorder);
    const std::string accentBright = scaledColor(m_config.themeAccent, 1.6f, 1.0f);
    rule(".view-window", "background-color", panel);
    rule(".view-window", "border-color", line);
    rule(".view-header", "background-color", scaledColor(m_config.themeSettingsPanel, 1.08f, 1.0f));
    rule(".view-header", "border-bottom-color", line);
    rule(".view-tabs", "border-bottom-color", line);
    rule(".tab-button", "color", muted);
    rule(".tab-button:hover, .tab-button.active", "color", text);
    rule(".tab-button.active", "border-bottom-color", accentBright);
    rule(".tab-ink", "background-color", accentBright);
    rule(".tab-button.pill, .profile-playlist", "border-color", line);
    rule(".tab-button.pill.active, button.profile-playlist.active", "border-color", accentBright);
    rule(".tab-button.pill.active, button.profile-playlist.active", "background-color", accentDark);
    const auto reportInk = labelOn(config.themeText, config.themeSettingsPanel);
    const auto reportHint = labelOn(config.themeMuted, config.themeSettingsPanel);
    rule(".pro-picker button, .pro-window .label, .pro-preview-label, .pro-window .party-row.header, .pro-window .weekly-header", "color", reportHint);
    rule(".pro-picker button.active, .pro-picker button:focus-visible, .pro-window .trend-label, .pro-window .party-columns .party-name", "color", reportInk);
    rule(".pro-picker button:hover", "background-color", CssColor(config.themeRowHover));
    rule(".pro-picker button:hover", "color", labelOn(config.themeText, Themes::Composite(config.themeRowHover, config.themeSettingsPanel)));
    rule(".pro-picker button.active", "border-bottom-color", CssColor(diagram));
    rule(".pro-picker button:focus-visible", "border-color", reportInk);
    rule(".coach-top, .coach-finding, .pro-stat", "background-color", CssColor(MixThemeColor(config.themeSettingsPanel, panelInk, 0.035f)));
    rule(".coach-top, .coach-finding, .pro-stat, .pro-window .pro-summary, .pro-window .field-column", "border-color", lineSoft);
    rule(".coach-headline, .coach-summary, .coach-result, .coach-practice, .pro-stat-value, .roadmap-comparison", "color", reportInk);
    rule(".coach-context, .coach-section-title, .coach-progress, .coach-finding .label, .pro-stat .label", "color", reportHint);
    rule(".habit-goals .goal-cluster", "color", "#0b1620");
    rule(".recap-card", "background-color", scaledColor(m_config.themeBg, 1.0f, 1.0f));
    rule(".recap-card", "border-color", line);
    const auto plotBg = config.themeBg;
    const auto chartColor = [plotBg](ColorRGBA color, float intensity, float tint) {
        color.r = std::min(1.f, color.r * intensity);
        color.g = std::min(1.f, color.g * intensity);
        color.b = std::min(1.f, color.b * intensity);
        return CssColor(AccentOn(MixThemeColor(color, Themes::ReadableText(plotBg), tint), plotBg));
    };
    const auto chartLine = chartColor(config.themeGraphLine, 1.25f, 0.32f);
    m_chartLineColor = chartLine;
    const auto chartWin = chartColor(config.themeWin, 1.f, 0.13f);
    const auto chartLoss = chartColor(config.themeLoss, 1.f, 0.13f);
    rule(".review-axis", "background-color", line);
    rule(".review-curve", "color", chartLine);
    rule(".review-axis, .review-tick, .review-table-head, .review-no-ratings", "color", muted);
    rule(".review-threshold", "color", CssColor(AccentOn({0.90f, 0.81f, 0.50f, 1.0f}, plotBg)));
    rule(".review-stat, .review-details, .recap-head", "border-color", line);
    rule(".review-dot", "border-color", CssColor(plotBg));
    rule(".review-dot.won", "background-color", chartWin);
    rule(".review-dot.lost", "background-color", chartLoss);
    rule(".review-mark.current .review-dot, .review-mark.pinned .review-dot, .review-mark.current .review-missing, .review-halo", "border-color", text);
    rule(".review-mark.current .review-tick", "color", text);
    rule(".review-origin", "background-color", CssColor(plotBg));
    rule(".review-origin", "border-color", chartLine);
    rule(".review-callout", "background-color", text);
    rule(".review-callout", "color", CssColor(Themes::ReadableText(config.themeText)));
    rule(".review-cursor", "background-color", scaledColor(config.themeText, 1.0f, 0.35f));
    rule(".review-step", "border-color", "transparent");
    rule(".review-step:hover", "background-color", CssColor(config.themeRowHover));
    rule(".review-body .loss", "color", chartLoss);
    rule(".review-body .win", "color", chartWin);
    rule(".review-body .recap-bar-fill", "background-color", chartWin);
    rule(".review-body .recap-mode-track", "background-color", chartLoss);
    rule(".review-body .recap-mode-track.empty", "background-color", line);
    for (const char* selector : {".recap-title", ".recap-hero-value", ".recap-strip-value", ".recap-mode-name", ".recap-mode-record"})
        rule(selector, "color", text);
    for (const char* selector : {".recap-date", ".recap-brand", ".recap-dash", ".recap-games", ".recap-hero-label", ".recap-strip-label",
                                 ".recap-section-title", ".recap-mode-mmr", ".recap-empty"})
        rule(selector, "color", muted);
    rule(".recap-foot", "color", scaledColor(m_config.themeMuted, 1.0f, 0.6f));
    rule(".recap-hero-divider", "background-color", line);
    rule(".recap-mode-track", "background-color", scaledColor(m_config.themeLoss, 1.0f, 0.85f));
    rule(".recap-mode-track.empty", "background-color", line);
    rule(".recap-bar-fill", "background-color", win);
    rule(".recap-strip", "background-color", CssColor(m_config.themeStatBox));
    rule(".recap-strip", "border-color", lineSoft);
    rule(".recap-strip-cell", "border-left-color", lineSoft);
    rule(".recap-mode-row", "border-top-color", lineSoft);
    rule(".people-table", "border-color", line);
    rule(".people-row", "border-top-color", lineSoft);
    rule(".people-row.header", "background-color", scaledColor(m_config.themeText, 1.0f, 0.03f));
    rule(".sessions-table", "border-color", line);
    rule(".session-row", "border-top-color", lineSoft);
    rule(".session-row.header", "background-color", scaledColor(m_config.themeText, 1.0f, 0.03f));
    rule(".session-bar-track", "background-color", scaledColor(m_config.themeLoss, 1.0f, 0.85f));
    rule(".recap-compare", "border-top-color", line);
    rule(".recap-compare-row", "border-top-color", lineSoft);
    rule(".history-toolbar", "border-bottom-color", line);
    rule(".history-table, .history-scoreboard-table", "border-color", line);
    rule(".history-row, .history-scoreboard-row", "border-top-color", lineSoft);
    rule(".history-row.header, .history-scoreboard-row.header", "background-color", scaledColor(m_config.themeText, 1.0f, 0.03f));
    rule(".history-detail-card", "background-color", panel);
    rule(".history-detail-card", "border-color", line);
    rule(".history-detail-header", "border-bottom-color", line);
    rule(".trend-track", "background-color", lineSoft);
    rule(".trend-bar", "background-color", muted);
    rule(".trend-bar.win", "background-color", win);
    rule(".trend-bar.loss", "background-color", loss);

    rule(".win, .badge.win", "color", win);
    rule(".loss, .badge.loss", "color", loss);
    rule(".coach-practice-label", "color", win);
    rule(".coach-challenge", "border-color", scaledColor(m_config.themeWin, 1.0f, 0.25f));
    rule(".metric-value.roll-up", "color", win);
    rule(".metric-value.roll-down", "color", loss);
    rule(".match-win .match-score, .match-win .match-mmr, .history-row .win", "color", CssColor(AccentOn(config.themeWin, config.themeSettingsPanel)));
    rule(".match-loss .match-score, .match-loss .match-mmr, .history-row .loss", "color", CssColor(AccentOn(config.themeLoss, config.themeSettingsPanel)));

    for (const auto& swatch : kPlatformPalette) {
        const std::string selector = std::string(".") + swatch.className;
        const std::string color = swatch.color;
        if (!light) rule(selector, "color", color);
        rule(".badge" + selector, "border-color", color + "66");
        rule(".badge" + selector, "background-color", color + "1f");
    }

    rule(".graph-polyline", "color", graph);
    rule(".graph-point", "background-color", graph);
    rule(".graph-point", "border-color", graphPanel);
    rule(".graph-point.start", "border-color", muted);
    rule(".graph-point.start", "background-color", graphPanel);
    rule(".graph-point-halo", "background-color", graph);
    rule(".graph-baseline", "color", baseline);
    rule(".graph-point.win, .graph-point-halo.win", "background-color", win);
    rule(".graph-point.loss, .graph-point-halo.loss", "background-color", loss);
    rule(".graph-point.neutral, .graph-point-halo.neutral", "background-color", muted);
    rule(".graph-point.estimated", "background-color", std::string("transparent"));
    rule(".graph-point.estimated", "border-color", text);
    rule(".graph-point.estimated.win", "border-color", win);
    rule(".graph-point.estimated.loss", "border-color", loss);
    rule(".graph-gridline", "background-color", CssColor(config.themeGraphGrid));
    rule(".theme-preset.selected, .theme-group-toggle:focus, .theme-group-toggle.active", "border-color", accent);
    rule(".theme-group-toggle.active", "background-color", CssColor(config.themeSelection));
    rule(".theme-group-toggle.active", "color", text);
    rule(".theme-field-error, .theme-message.error, .theme-invalid", "color", loss);
    rule(".theme-invalid", "border-color", loss);
    rule(".settings-window button:focus, .settings-window input:focus, .settings-window select:focus, .settings-window .settings-sidebar button:focus", "border-color", labelOn(config.themeText, config.themeSettingsPanel));
    const ColorRGBA sample = Themes::Composite(config.themeBg, config.themeSettingsPanel);
    rule(".appearance-preview, .appearance-preview .card-title", "color", labelOn(config.themeText, config.themeBg));
    rule(".appearance-preview .label", "color", labelOn(config.themeMuted, config.themeBg));
    rule(".appearance-preview .accent", "color", CssColor(AccentOn(config.themeAccent, sample)));
    rule(".appearance-preview .win", "color", CssColor(AccentOn(config.themeWin, sample)));
    rule(".appearance-preview .loss", "color", CssColor(AccentOn(config.themeLoss, sample)));
    const auto scaledChipBackground = MixThemeColor(config.themeSettingsPanel, Themes::ReadableText(config.themeSettingsPanel), 0.08f);
    for (const char* tier : {"Unranked", "Bronze", "Silver", "Gold", "Platinum", "Diamond", "Champion", "Grand Champion", "Supersonic Legend"}) {
        const ColorRGBA rank = Format::RankColor(tier);
        const auto selector = "[data-rank-color='" + CssColor(rank) + "']";
        rule(selector, "color", CssColor(AccentOn(rank, config.themeSettingsPanel)));
        for (const auto& team : teamTints) {
            rule(team.block + selector, "color", CssColor(AccentOn(rank, team.row)));
            const auto division = MixThemeColor(rank, Themes::ReadableText(team.row), 0.55f);
            rule(team.block + ".division-emblem" + selector, "image-color", CssColor(AccentOn(division, team.row)));
        }
        rule(".chip" + selector, "color", CssColor(AccentOn(rank, scaledChipBackground)));
        const auto band = Themes::Composite(ColorRGBA{rank.r, rank.g, rank.b, 0.17f}, config.themeGraphPanel);
        rule(".graph-band " + selector, "color", CssColor(AccentOn(rank, band)));
    }
    rule(".graph-label", "color", labelOn(config.themeText, config.themeGraphPanel));
    rule(".settings-footer button.ghost", "color", labelOn(config.themeButtonText, config.themeSettingsPanel));
    rule(".settings-footer button:disabled", "opacity", "0.55");
    rule(".action-confirmed", "background-color", panel);
    rule(".tick-short, .tick-long", "background-color", CssColor(AccentOn(config.themeWin, config.themeSettingsPanel)));
    const auto toastBackground = Themes::Composite(config.themeBg, config.themeSettingsPanel);
    rule(".toast", "background-color", CssColor(toastBackground));
    rule(".toast", "border-color", line);
    rule(".toast-text", "color", labelOn(config.themeText, toastBackground));
    rule(".toast-count, .toast-close", "color", labelOn(config.themeMuted, toastBackground));
    const auto toastTone = [&](const std::string& kind, ColorRGBA color) {
        const auto tone = AccentOn(color, toastBackground);
        const auto tint = [&](float alpha) { return CssColor({tone.r, tone.g, tone.b, alpha}); };
        rule(kind, "border-left-color", CssColor(tone));
        rule(kind, "decorator", "horizontal-gradient(" + tint(0.16f) + " " + tint(0.0f) + ")");
        rule(kind + " .toast-icon", "background-color", tint(0.18f));
        rule(kind + " .toast-icon, " + kind + " .toast-title", "color", CssColor(tone));
        rule(kind + " .toast-tick-short, " + kind + " .toast-tick-long", "background-color", CssColor(tone));
    };
    toastTone(".toast.success", config.themeWin);
    toastTone(".toast.info", config.themeMuted);
    toastTone(".toast.error", config.themeLoss);
    // brighten a dark accent before the contrast pass, which would wash it out to pink
    auto eventTone = RgbToHsv(config.themeAccent);
    if (!light) eventTone.v = 1.0f;
    toastTone(".toast.event", HsvToRgb(eventTone, 1.0f));
    rule(".recap-rail", "background-color", line);
    rule(".recap-fill", "background-color", chartLine);
    rule(".recap-fill.previous", "background-color", muted);

    css << m_fontService.FontOverrideCss(m_config);

    auto themeStyle = Rml::Factory::InstanceStyleSheetString(css.str());
    if (!themeStyle) return;
    auto combined = baseStyle->CombineStyleSheetContainer(*themeStyle);
    if (combined) {
        // The view documents link the same packaged RCSS, so one combined
        // sheet serves all of them.
        m_document->SetStyleSheetContainer(combined);
        m_appliedRaisedCards = raised;
        if (m_toastDocument) m_toastDocument->SetStyleSheetContainer(combined);
        for (auto* view : ModalDocuments())
            if (auto* document = view->Document()) document->SetStyleSheetContainer(combined);
        m_renderDirty = true;
    }
}

// Maps a pointer position inside the saturation/value field or hue strip onto the
// color being edited. The picker rect is captured once on mousedown. The color is
// previewed entirely in the persistent DOM while dragging, then committed once on
// mouse-up. In particular, do not rebuild the dynamic theme stylesheet here: this
// function runs synchronously from WM_MOUSEMOVE, and stylesheet compilation/layout
// on every pointer sample makes the picker visibly lag behind the cursor.
void RmlUiController::ThemeEditor::ApplyColorPick(float mouseX, float mouseY) {
    ColorRGBA* current = Color(m_editColorKey);
    if (!current) return;

    const float u = std::clamp((mouseX - m_owner.m_layoutDrag.m_drag.startX) / m_owner.m_layoutDrag.m_drag.startW, 0.0f, 1.0f);
    const float v = std::clamp((mouseY - m_owner.m_layoutDrag.m_drag.startY) / m_owner.m_layoutDrag.m_drag.startH, 0.0f, 1.0f);
    const Hsv existing = RgbToHsv(*current);
    Hsv picked = existing;
    picked.h = existing.s > 0.0f ? existing.h : m_editColorHue;
    if (m_owner.m_layoutDrag.m_drag.kind == DragKind::ColorHue) {
        picked.h = u * 360.0f;
        // A fully black or white swatch has nothing for a hue to act on; give the
        // dragged hue something visible instead of leaving the field blank.
        if (picked.v <= 0.0f) picked.v = 1.0f;
        if (picked.s <= 0.0f) picked.s = 1.0f;
    } else {
        picked.s = u;
        picked.v = 1.0f - v;
    }
    m_editColorHue = picked.h;

    *current = HsvToRgb(picked, current->a);
    m_colorPickDirty = true;
    RefreshColorPickPreview(m_owner.m_layoutDrag.m_drag.kind == DragKind::ColorHue);
}

void RmlUiController::ThemeEditor::RefreshColorPickPreview(bool updateFieldGradient) {
    if (!m_owner.m_document || m_owner.m_settingsPage != SettingsPage::Appearance) return;

    const ColorRGBA* editing = Color(m_editColorKey);
    if (!editing) return;

    const Hsv hsv = RgbToHsv(*editing);
    const float hue = hsv.s > 0.0f ? hsv.h : m_editColorHue;
    const auto percent = [](float value) {
        char text[24]{};
        std::snprintf(text, sizeof(text), "%.2f%%", std::clamp(value, 0.0f, 1.0f) * 100.0f);
        return std::string(text);
    };

    // Updating the procedural SV image can require a texture lookup/upload. Six
    // degree buckets are visually indistinguishable at this control size, while
    // cutting a full hue sweep from hundreds of texture changes to at most 60.
    if (updateFieldGradient) {
        const int gradientHue = QuantizedPickerHue(hue);
        if (gradientHue != m_colorPickerGradientHue) {
            if (auto* field = m_owner.m_document->GetElementById("theme-color-field"))
                field->SetProperty("decorator", "image(gen://sv?h=" + std::to_string(gradientHue) + ")");
            m_colorPickerGradientHue = gradientHue;
        }
    }

    if (auto* marker = m_owner.m_document->GetElementById("theme-color-field-marker")) {
        marker->SetProperty("left", percent(hsv.s));
        marker->SetProperty("top", percent(1.0f - hsv.v));
    }
    if (auto* marker = m_owner.m_document->GetElementById("theme-color-hue-marker"))
        marker->SetProperty("left", percent(hue / 360.0f));

    const std::string css = CssColor(*editing);
    if (auto* preview = m_owner.m_document->GetElementById("theme-color-preview"))
        preview->SetProperty("background-color", css);
    if (auto* swatch = m_owner.m_document->GetElementById((std::string("theme-swatch-") + m_editColorKey).c_str()))
        swatch->SetProperty("background-color", css);
    if (auto* element = m_owner.m_document->GetElementById((std::string("theme-hex-") + m_editColorKey).c_str())) {
        if (auto* control = dynamic_cast<Rml::ElementFormControl*>(element)) control->SetValue(css);
    }
}

void RmlUiController::ThemeEditor::RefreshThemeEditorControls(std::string_view preserveHexKey) {
    if (!m_owner.m_document || m_owner.m_settingsPage != SettingsPage::Appearance) return;

    const ConfigData config = PreviewConfig();
    RefreshStatus();
    for (const auto& field : Themes::Fields()) {
        const char* key = field.key;
        const ColorRGBA* color = &(config.*field.member);
        if (!color) continue;
        const std::string css = CssColor(*color);
        if (auto* swatch = m_owner.m_document->GetElementById((std::string("theme-swatch-") + key).c_str()))
            swatch->SetProperty("background-color", css);
        if (preserveHexKey != key && !m_invalidColors.contains(key)) {
            if (auto* element = m_owner.m_document->GetElementById((std::string("theme-hex-") + key).c_str())) {
                if (auto* control = dynamic_cast<Rml::ElementFormControl*>(element)) control->SetValue(css);
            }
        }
    }

    const ColorRGBA* editing = ThemeColorForKey(config, m_editColorKey);
    if (!editing) return;
    const Hsv hsv = RgbToHsv(*editing);
    const float hue = hsv.s > 0.0f ? hsv.h : m_editColorHue;
    const auto channelByte = [](float value) {
        if (!std::isfinite(value)) return 0;
        return std::clamp(static_cast<int>(std::lround(value * 255.0f)), 0, 255);
    };
    const auto percent = [](float value) {
        char text[24]{};
        std::snprintf(text, sizeof(text), "%.2f%%", std::clamp(value, 0.0f, 1.0f) * 100.0f);
        return std::string(text);
    };

    const int gradientHue = QuantizedPickerHue(hue);
    if (auto* field = m_owner.m_document->GetElementById("theme-color-field"))
        field->SetProperty("decorator", "image(gen://sv?h=" + std::to_string(gradientHue) + ")");
    m_colorPickerGradientHue = gradientHue;
    if (auto* marker = m_owner.m_document->GetElementById("theme-color-field-marker")) {
        marker->SetProperty("left", percent(hsv.s));
        marker->SetProperty("top", percent(1.0f - hsv.v));
    }
    if (auto* marker = m_owner.m_document->GetElementById("theme-color-hue-marker"))
        marker->SetProperty("left", percent(hue / 360.0f));
    if (auto* preview = m_owner.m_document->GetElementById("theme-color-preview"))
        preview->SetProperty("background-color", CssColor(*editing));

    const std::array<std::pair<char, int>, 4> channels = {{{'r', channelByte(editing->r)},
                                                           {'g', channelByte(editing->g)},
                                                           {'b', channelByte(editing->b)},
                                                           {'a', channelByte(editing->a)}}};
    for (const auto [component, value] : channels) {
        const std::string id = std::string("theme-color-") + component;
        if (auto* element = m_owner.m_document->GetElementById(id.c_str())) {
            if (auto* control = dynamic_cast<Rml::ElementFormControl*>(element)) control->SetValue(std::to_string(value));
        }
        if (auto* label = m_owner.m_document->GetElementById((id + "-value").c_str())) m_owner.SetElementText(label, std::to_string(value));
    }
}

void RmlUiController::ThemeEditor::CommitColorPick() {
    if (!m_colorPickDirty) return;
    const ColorRGBA* current = Color(m_editColorKey);
    if (!current) {
        m_colorPickDirty = false;
        return;
    }
    if (m_editColorKey == "theme_accent") {
        ConfigData config = PreviewConfig();
        Themes::SetAccent(config, *current);
        m_draft = Themes::Read(config);
    }
    Themes::LinkColor(EnsureDraft(), m_editColorKey);
    m_invalidColors.erase(m_editColorKey);
    m_colorPickDirty = false;
    // The picker itself stays lightweight while the mouse is down. Apply the
    // selected color to the rest of the app once, after the drag has finished.
    m_owner.UpdateThemeProperties();
    RefreshThemeEditorControls();
}
