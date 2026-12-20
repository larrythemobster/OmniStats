#include "ui/rml/RmlUiPch.hpp"
#include "ui/rml/settings/SettingsPages.hpp"
#include "ui/rml/controller/RmlUiHelpers.hpp"
#include "ui/streaming/StreamingUrls.hpp"
#include "network/streaming/StreamingServer.hpp"
#include <sstream>

using namespace RmlUiDetail;

std::string SettingsPages::RenderStreaming(const ConfigData& c, int serverState, const EntitlementSnapshot& pro) {
    std::ostringstream out;
    out << SectionStart("OBS browser sources")
        << ToggleControl("streaming_enabled", "Enable streaming integration", "Adds independent browser sources to OBS. OmniStats must be running.", c.streaming_enabled)
        << ToggleControl("streaming_lan", "Allow a second streaming PC", "Private local networks only. Allow OmniStats through Windows Firewall on Private networks if prompted. Do not forward this port.", c.streaming_lan, !c.streaming_enabled)
        << ToggleControl("streaming_hide_names", "Hide player names in all stream widgets", "Player names and platform labels are removed from the streaming data.", c.streaming_hide_names)
        << SelectRow("streaming_port", "Server port", "Change this if another program is using the port.", {{"18765", "18765"}, {"18766", "18766"}, {"18767", "18767"}, {"18768", "18768"}}, std::to_string(c.streaming_port))
        << "<div class='setting-help'>" << (!c.streaming_enabled ? "Server disabled" : serverState == 1 ? "Server running"
                                                                                   : serverState == -1  ? "Could not start server. Change the port or regenerate the source key."
                                                                                                        : "Starting server...")
        << "</div>"
        << ActionRow("Source key", "URLs contain a private key. Regenerating it invalidates every previously copied source.", Button("streaming-rotate-key", "Regenerate key", "ghost", !c.streaming_enabled))
        << SectionEnd();
    auto playlists = MmrCategoryOptions(false, c.show_extra_playlists);
    playlists.insert(playlists.begin(), {"follow", "Follow current playlist"});
    out << SectionStart("Build a browser source")
        << SelectRow("streaming_widget", "Widget", "Each URL can be added separately to OBS.", {{"rank", "Current rank"}, {"mmr", "Session MMR"}, {"session", "Session statistics"}, {"history", "Recent games"}, {"graph", "MMR graph"}, {"match", "Live match"}, {"lobby", "Lobby ranks"}, {"streak", "Session streak"}}, c.streaming_widget)
        << SelectRow("streaming_playlist", "Playlist", "Used by rank, MMR, graph and lobby widgets.", playlists, c.streaming_playlist)
        << ToggleControl("streaming_vertical", "Vertical layout", "Stack statistics or lobby teams vertically.", c.streaming_vertical)
        << ToggleControl("streaming_title", "Show widget title", "", c.streaming_title)
        << SelectRow("streaming_font", "Font", "Use the OmniStats theme or a bundled font role.", {{"theme", "Follow theme"}, {"ui", "Inter"}, {"mono", "JetBrains Mono"}, {"display", "Russo One"}}, c.streaming_font)
        << SelectRow("streaming_text_size", "Text size", "", {{"12", "12 px"}, {"16", "16 px"}, {"20", "20 px"}, {"24", "24 px"}, {"32", "32 px"}, {"48", "48 px"}}, std::to_string(c.streaming_text_size));
    if (pro.IsPro()) {
        out << SelectRow("streaming_style", "Widget style", "Pro: no omnistats.org mark on your widgets.",
                         {{"default", "Default"}, {"minimal", "Minimal"}, {"neon", "Neon"}, {"broadcast", "Broadcast"}}, c.streaming_style);
    } else if (pro.state == EntitlementSnapshot::State::Error) {
        out << ActionRow("Widget style", "Couldn't verify Pro. OmniStats will retry automatically.",
                         Button("pro-refresh", "Refresh Pro status", "ghost"));
    } else if (pro.offerEnabled && pro.state != EntitlementSnapshot::State::Unknown) {
        out << ActionRow("Widget style", "Minimal, Neon and Broadcast styles, without the omnistats.org mark, come with OmniStats Pro.",
                         Button("pro-open-pricing", "See plans", "ghost"));
    }
    out
        << SelectRow("streaming_opacity", "Background opacity", "Text stays visible at every opacity.", {{"0", "Transparent"}, {"25", "25%"}, {"50", "50%"}, {"75", "75%"}, {"100", "100%"}}, std::to_string(c.streaming_opacity));
    if (c.streaming_widget == "lobby")
        out << ToggleControl("streaming_anonymous_source", "Anonymous names in this source", "Does not affect other sources unless global privacy is enabled.", c.streaming_anonymous_source);
    if (c.streaming_widget == "session") {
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
    out << SectionEnd() << SectionStart("Source colours")
        << "<div class='setting-help'>Leave colours on Theme to follow changes in Appearance. Overrides apply only to newly copied URLs, not existing OBS sources.</div>";
    for (const auto& color : Streaming::ColorOverrides()) {
        const auto& value = c.*color.value;
        const bool custom = Streaming::IsValidColorOverride(value);
        const auto swatch = custom ? value : CssColor(c.*color.fallback);
        const std::string key = color.key;
        out << ActionRow(color.label, custom ? value : "Follow theme",
                         "<button class='color-dot color-dot-button' style='background-color:" + swatch +
                             "' data-action='streaming-color:" + key + "' aria-label='Choose colour'></button>" +
                             Button("streaming-color:" + key, "Choose", "ghost compact") +
                             Button("streaming-color-reset:" + key, "Theme", "ghost compact", !custom));
    }
    const auto colors = Streaming::ColorOverrides();
    const bool hasOverrides = std::any_of(colors.begin(), colors.end(), [&](const auto& field) {
        return Streaming::IsValidColorOverride(c.*field.value);
    });
    out << Button("streaming-colors-reset", "Reset all source colours", "ghost", !hasOverrides)
        << SectionEnd() << SectionStart("Copy or preview source");
    const bool unavailable = !c.streaming_enabled || serverState != 1 || c.streaming_token.empty();
    out << ActionRow("Same-PC source", "Paste the copied URL into an OBS Browser Source. Set its width and height to fit the widget. Browser preview expires after ten minutes.",
                     Button("streaming-copy-local", "Copy URL", "ghost", unavailable) + Button("streaming-preview", "Preview", "ghost", unavailable));
    if (c.streaming_lan) {
        const auto addresses = Streaming::LanAddresses();
        if (addresses.empty()) out << "<div class='setting-help'>No private IPv4 address found. Connect both PCs to the same network.</div>";
        for (const auto& address : addresses) {
            out << ActionRow("Dual-PC source", address + " — use this URL on the streaming PC.",
                             "<button class='ghost' data-action='streaming-copy-lan' data-address='" + Escape(address) +
                                 "'" + (unavailable ? " disabled='disabled'" : "") + ">Copy URL</button>");
        }
    }
    out << "<div class='setting-help'>Each copied URL keeps its own layout and visible statistics. Colours follow your OmniStats theme automatically. Live match widgets retain their last match between games.</div>"
        << SectionEnd();
    return out.str();
}
