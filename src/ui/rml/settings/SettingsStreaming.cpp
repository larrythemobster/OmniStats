#include "ui/rml/RmlUiPch.hpp"
#include "ui/rml/settings/SettingsPages.hpp"
#include "ui/rml/controller/RmlUiHelpers.hpp"
#include "ui/streaming/StreamingUrls.hpp"
#include "network/streaming/StreamingServer.hpp"
#include <sstream>

using namespace RmlUiDetail;

std::string SettingsPages::RenderStreaming(const ConfigData& c, int serverState, const EntitlementSnapshot& pro,
                                           const std::set<std::string>& openGroups) {
    const bool serverOpen = openGroups.contains("obs-server");
    const bool designOpen = openGroups.contains("obs-design");
    const bool ready = c.streaming_enabled && serverState == 1 && !c.streaming_token.empty();
    const auto port = std::to_string(c.streaming_port);
    std::ostringstream out;
    out << SectionStart("OBS browser sources")
        << ToggleControl("streaming_enabled", "Enable streaming integration",
                         !c.streaming_enabled ? "Keep OmniStats open while using browser sources in OBS."
                         : ready              ? "Server running. Keep OmniStats open while streaming."
                         : serverState == -1  ? "Server failed to start. Change the port or regenerate the source key."
                                              : "Starting server...",
                         c.streaming_enabled)
        << ToggleControl("streaming_hide_names", "Hide player names in OBS",
                         "Hides names and platforms on all browser sources. Exports and shared files are unchanged.", c.streaming_hide_names)
        << ActionRow("Second PC, port and source key",
                     (c.streaming_lan ? "Private network when streaming, port " : "This PC only, port ") + port,
                     Button("settings-group:obs-server", serverOpen ? "Hide server settings" : "Server settings", "ghost"));
    if (serverOpen) {
        out << "<div class='fold-options' id='options-obs-server'>" << ToggleControl("streaming_lan", "Allow a second streaming PC", "Use a trusted private network. Traffic is unencrypted. Allow OmniStats through Windows Firewall on Private networks only. Never forward this port.", c.streaming_lan)
            << SelectRow("streaming_port", "Server port", "Change this if another app uses the port. Copy new URLs after changing it.",
                         {{"18765", "18765"}, {"18766", "18766"}, {"18767", "18767"}, {"18768", "18768"}}, port)
            << ActionRow("Source key", "Every URL contains a private key. Regenerating it invalidates all copied URLs.",
                         Button("streaming-rotate-key", "Regenerate key", "ghost", !c.streaming_enabled))
            << "</div>";
    }

    const auto designButton = Button("settings-group:obs-design", designOpen ? "Hide options" : "Source options", "ghost");
    if (!c.streaming_enabled) {
        out << ActionRow("Widget, layout and colors", "Set up your source without starting the server.", designButton);
    }
    out << SectionEnd();
    if (!c.streaming_enabled && !designOpen) return out.str();

    out << SectionStart("Browser source")
        << SelectRow("streaming_widget", "Widget",
                     c.streaming_widget == "match"   ? "Final marks the last game, even with the title hidden."
                     : c.streaming_widget == "lobby" ? "The lobby clears between games."
                                                     : "",
                     {{"rank", "Current rank"}, {"mmr", "Session MMR"}, {"session", "Session statistics"}, {"history", "Recent games"}, {"graph", "MMR graph"}, {"match", "Live match"}, {"lobby", "Lobby ranks"}, {"streak", "Session streak"}},
                     c.streaming_widget);
    if (c.streaming_widget == "rank" || c.streaming_widget == "mmr" || c.streaming_widget == "graph" || c.streaming_widget == "lobby") {
        auto playlists = MmrCategoryOptions(false, c.show_extra_playlists);
        playlists.insert(playlists.begin(), {"follow", "Follow current playlist"});
        const bool hidden = !c.show_extra_playlists && IsExtraMmrCategory(StringToMmrCategory(c.streaming_playlist));
        out << SelectRow("streaming_playlist", "Playlist", hidden ? "Your saved extra playlist returns when you show extra playlists." : "",
                         playlists, hidden ? "follow" : c.streaming_playlist);
    }
    if (c.streaming_widget == "lobby") {
        out << ToggleControl("streaming_anonymous_source", "Hide names in this source",
                             "Keeps names hidden even if you turn off privacy for other sources.", c.streaming_anonymous_source);
    } else if (c.streaming_widget == "session") {
        out << ToggleControl("streaming_show_wins", "Show wins", "", c.streaming_show_wins)
            << ToggleControl("streaming_show_losses", "Show losses", "", c.streaming_show_losses)
            << ToggleControl("streaming_show_winrate", "Show win rate", "", c.streaming_show_winrate);
    } else if (c.streaming_widget == "mmr") {
        out << ToggleControl("streaming_show_change", "Show MMR change", "", c.streaming_show_change)
            << ToggleControl("streaming_show_start", "Show starting MMR", "", c.streaming_show_start)
            << ToggleControl("streaming_show_current", "Show current MMR", "", c.streaming_show_current);
    } else if (c.streaming_widget == "match") {
        out << ToggleControl("streaming_show_goals", "Show goals", "", c.streaming_show_goals)
            << ToggleControl("streaming_show_assists", "Show assists", "", c.streaming_show_assists)
            << ToggleControl("streaming_show_saves", "Show saves", "", c.streaming_show_saves)
            << ToggleControl("streaming_show_shots", "Show shots", "", c.streaming_show_shots);
    }
    const auto size = Streaming::SuggestedSourceSize(c, pro.IsPro());
    const auto dimensions = std::to_string(size.width) + " x " + std::to_string(size.height) + " px";
    const auto capacity = size.playersPerTeam ? " for " + std::to_string(size.playersPerTeam) + " per team" : std::string{};
    if (c.streaming_enabled) {
        out << ActionRow("OBS on this PC", "Suggested browser size: " + dimensions + capacity + ". Preview lasts up to 10 minutes.",
                         Button("streaming-copy-local", "Copy URL", "ghost", !ready) + Button("streaming-preview", "Preview", "ghost", !ready));
        if (ready && c.streaming_lan) {
            const auto addresses = Streaming::LanAddresses();
            if (addresses.empty()) out << "<div class='setting-help'>No private IPv4 address found. Connect both PCs to the same private network.</div>";
            for (const auto& address : addresses) {
                out << ActionRow("OBS on a second PC", address + " | " + dimensions + capacity,
                                 "<button class='ghost' data-action='streaming-copy-lan' data-address='" + Escape(address) + "'>Copy URL</button>");
            }
        }
        out << "<div class='setting-help section-help'>Keep URLs private. Each key can read all widgets, including fields hidden in this source.</div>"
            << ActionRow("Layout, text and colors", "After edits, copy the URL again and set Width and Height in OBS Browser Source properties.", designButton);
    } else {
        out << "<div class='setting-help section-help'>Suggested OBS browser size: " << dimensions << capacity << ".</div>";
    }
    out << SectionEnd();
    if (!designOpen) return out.str();

    out << "<div class='fold-options' id='options-obs-design'>" << SectionStart("Source appearance");
    if (c.streaming_widget != "history" && c.streaming_widget != "graph" && c.streaming_widget != "streak") {
        out << ToggleControl("streaming_vertical", "Vertical layout", "", c.streaming_vertical);
    }
    out << ToggleControl("streaming_title", "Show widget title", "", c.streaming_title)
        << SelectRow("streaming_font", "Font", "", {{"theme", "Follow theme"}, {"ui", "Inter"}, {"mono", "JetBrains Mono"}, {"display", "Russo One"}}, c.streaming_font)
        << SelectRow("streaming_text_size", "Text size", "", {{"12", "12 px"}, {"16", "16 px"}, {"20", "20 px"}, {"24", "24 px"}, {"32", "32 px"}, {"48", "48 px"}}, std::to_string(c.streaming_text_size))
        << SelectRow("streaming_opacity", "Background opacity", "Check the preview over bright and dark scenes. Raise opacity if labels blend in.", {{"0", "Transparent"}, {"25", "25%"}, {"50", "50%"}, {"75", "75%"}, {"100", "100%"}}, std::to_string(c.streaming_opacity));
    if (pro.IsPro()) {
        out << SelectRow("streaming_style", "Widget style", "Applies to all sources. Pro removes the omnistats.org mark.",
                         {{"default", "Default"}, {"minimal", "Minimal"}, {"neon", "Neon"}, {"broadcast", "Broadcast"}}, c.streaming_style);
    } else if (pro.state == EntitlementSnapshot::State::Error) {
        out << ActionRow("Widget style", "Couldn't verify Pro. OmniStats will retry automatically.",
                         Button("pro-refresh", "Refresh Pro status", "ghost"));
    } else if (pro.offerEnabled && pro.state != EntitlementSnapshot::State::Unknown) {
        out << ActionRow("Widget style", "Pro adds Minimal, Neon and Broadcast styles and removes the omnistats.org mark.",
                         Button("pro-open-pricing", "See plans", "ghost"));
    }
    out << SectionEnd() << SectionStart("Source colors")
        << "<div class='setting-help'>Colors follow your theme unless you choose an override. Overrides apply only to new URLs.</div>";
    bool hasOverrides = false;
    for (const auto& color : Streaming::ColorOverrides()) {
        const auto& value = c.*color.value;
        const bool custom = Streaming::IsValidColorOverride(value);
        hasOverrides |= custom;
        const auto swatch = custom ? value : CssColor(c.*color.fallback);
        const std::string key = color.key;
        out << ActionRow(color.label, custom ? value : "Follow theme",
                         "<button class='color-dot color-dot-button' style='background-color:" + swatch +
                             "' data-action='streaming-color:" + key + "' aria-label='Choose " + Escape(color.label) + " color'></button>" +
                             (custom ? Button("streaming-color-reset:" + key, "Use theme", "ghost compact") : "") +
                             Button("streaming-color:" + key, "Choose", "ghost compact"));
    }
    if (hasOverrides) out << Button("streaming-colors-reset", "Reset all source colors", "ghost");
    out << SectionEnd() << "</div>";
    return out.str();
}
