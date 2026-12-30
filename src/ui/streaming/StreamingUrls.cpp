#include "ui/streaming/StreamingUrls.hpp"
#include "core/config/Config.hpp"
#include "core/game/MmrCategories.hpp"
#include <algorithm>
#include <cmath>
#include "ui/UiStatus.hpp"

namespace Streaming {
    std::span<const ColorOverride> ColorOverrides() {
        static constexpr ColorOverride fields[]{
            {"bg", "Background", &ConfigData::streaming_color_bg, &ConfigData::themeBg},
            {"card", "Statistic / player card", &ConfigData::streaming_color_card, &ConfigData::themeStatBox},
            {"text", "Text", &ConfigData::streaming_color_text, &ConfigData::themeText},
            {"accent", "Accent", &ConfigData::streaming_color_accent, &ConfigData::themeAccent},
            {"win", "Win / positive", &ConfigData::streaming_color_win, &ConfigData::themeWin},
            {"loss", "Loss / negative", &ConfigData::streaming_color_loss, &ConfigData::themeLoss},
            {"graph", "MMR graph line", &ConfigData::streaming_color_graph, &ConfigData::themeGraphLine}};
        return fields;
    }

    bool IsValidColorOverride(std::string_view value) {
        if (value.size() != 7 || value.front() != '#') return false;
        return std::all_of(value.begin() + 1, value.end(), [](char ch) {
            return (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f') || (ch >= 'A' && ch <= 'F');
        });
    }
    namespace {
        bool Matches(const ServerOptions& active, const ConfigData& c) {
            return active.port == std::clamp(c.streaming_port, 1024, 65535) &&
                   active.lan == c.streaming_lan && active.token == c.streaming_token;
        }
    }

    int ServerState(const UiStatus& status, const ConfigData& c) {
        if (!c.streaming_enabled) return 0;
        std::lock_guard lock(status.streamingMutex);
        return Matches(status.streamingActiveOptions, c) ? status.streamingServerState.load() : 0;
    }

    std::string PreviewUrl(UiStatus& status, const ConfigData& c) {
        std::lock_guard lock(status.streamingMutex);
        const auto& active = status.streamingActiveOptions;
        if (!c.streaming_enabled || status.streamingServerState.load() != 1 || !Matches(active, c) || !active.preview) return {};
        auto preview = c;
        preview.streaming_token = active.preview->Issue();
        return SourceUrl(preview, "127.0.0.1");
    }

    SourceSize SuggestedSourceSize(const ConfigData& c, bool pro) {
        // Mirror overlay.css line boxes and gaps. Reserve room for all selected
        // stats, even before there is a match to show in the browser preview.
        const double size = std::clamp(c.streaming_text_size, 10, 72);
        const auto& widget = c.streaming_widget;
        const auto customFont = [](const std::string& family) { return !family.empty() && family != "Inter"; };
        const bool custom = c.streaming_font == "theme" && (customFont(c.font_ui) || customFont(c.font_display) || customFont(c.font_mono));
        const bool wide = c.streaming_font == "mono" || c.streaming_font == "display";
        const double em = size * (custom ? 1.2 : wide ? 1.08
                                                      : 1.0);
        double width = 32 + 17 * em;
        double height = 26 + 4; // Frame and rounding allowance.
        if (c.streaming_title) height += pro && c.streaming_style == "broadcast" ? 16 + size : 10 + 1.2 * size;
        if (!pro) height += 8 + 1.25 * std::max(11.0, .64 * size);
        int players = 0;
        const double label = 1.35 * std::max(11.0, .75 * size);
        if (widget == "lobby") {
            const auto* mode = PlaylistMetadata::FindRatingMode(c.streaming_playlist);
            players = mode && mode->teamSize && (!mode->extra || c.show_extra_playlists) ? mode->teamSize : 4;
            const double teamWidth = std::max(379.0, 100 + 17 * em);
            width = c.streaming_vertical ? 32 + teamWidth : 42 + 2 * teamWidth;
            const double name = std::max(1.17 * size, 6 + 1.35 * std::max(10.0, .61 * size));
            const double chips = 10 + 1.35 * std::max(11.0, .66 * size);
            const double row = std::max(52.0, 14 + name + (c.show_account_wins_overlay ? 2 : 1) * chips);
            const double team = 1.02 * size + players * (row + 5);
            height += c.streaming_vertical ? 2 * team + 10 : team;
        } else if (widget == "graph") {
            width = 32 + 28 * em;
            height += std::max(136.0, 8.5 * size) + 2.5 * std::max(12.0, .8 * size) + 4;
        } else if (widget == "history") {
            // Fit twenty results in two rows.
            width = 32 + 45 + 10 * std::max(29.0, 16 + em);
            height += 2 * (12 + 1.17 * size) + 5;
        } else if (widget == "rank") {
            const double tier = 1.44 * size + label;
            width = c.streaming_vertical ? 32 + 20 * em : 114 + 24 * em;
            height += c.streaming_vertical ? 82 + tier + 1.86 * size : std::max(58.0, tier);
        } else {
            int count = 1;
            if (widget == "session") count = c.streaming_show_wins + c.streaming_show_losses + c.streaming_show_winrate;
            if (widget == "mmr") count = c.streaming_show_change + c.streaming_show_start + c.streaming_show_current;
            if (widget == "match") {
                count = c.streaming_show_goals + c.streaming_show_assists + c.streaming_show_saves + c.streaming_show_shots;
                height += 10 + 1.56 * size;
            }
            const int rows = c.streaming_vertical ? count : std::min(count, 1);
            const int columns = c.streaming_vertical ? std::min(count, 1) : count;
            const double card = widget == "match" ? 6 * em : 22 + 6.5 * em;
            width = std::max(width, 24 + columns * (card + 8));
            height += rows ? rows * (16 + label + 1.86 * size) + (rows - 1) * 8 : 16 + 1.35 * size;
        }
        const auto roundUp = [](double px) { return 10 * static_cast<int>(std::ceil(px / 10)); };
        return {std::max(500, roundUp(width)), roundUp(height), players};
    }

    std::string SourceUrl(const ConfigData& c, std::string_view host) {
        if (c.streaming_token.size() != 64 || host.empty()) return {};
        for (const char ch : c.streaming_token)
            if (!(ch >= 'a' && ch <= 'f') && !(ch >= '0' && ch <= '9')) return {};
        const auto widget = std::find(kWidgets.begin(), kWidgets.end(), c.streaming_widget) != kWidgets.end() ? c.streaming_widget : "session";
        const auto playlist = PlaylistMetadata::FindRatingMode(c.streaming_playlist) && c.streaming_playlist != "best" ? c.streaming_playlist : "follow";
        const auto font = c.streaming_font == "mono" || c.streaming_font == "display" || c.streaming_font == "ui" ? c.streaming_font : "theme";
        auto url = "http://" + std::string(host) + ":" + std::to_string(std::clamp(c.streaming_port, 1024, 65535)) +
                   "/streaming/index.html?widget=" + widget + "&token=" + c.streaming_token + "&playlist=" + playlist +
                   "&layout=" + (c.streaming_vertical ? "vertical" : "horizontal") +
                   "&size=" + std::to_string(std::clamp(c.streaming_text_size, 10, 72)) +
                   "&opacity=" + std::to_string(std::clamp(c.streaming_opacity, 0, 100) / 100.0) +
                   "&title=" + (c.streaming_title ? "1" : "0") + "&font=" + font;
        if (widget == "lobby" && c.streaming_anonymous_source) url += "&hideNames=1";
        std::string fields;
        auto add = [&](bool enabled, const char* field) { if (enabled) { if (!fields.empty()) fields += ','; fields += field; } };
        if (widget == "session") {
            add(c.streaming_show_wins, "wins");
            add(c.streaming_show_losses, "losses");
            add(c.streaming_show_winrate, "winrate");
        } else if (widget == "mmr") {
            add(c.streaming_show_change, "change");
            add(c.streaming_show_start, "start");
            add(c.streaming_show_current, "current");
        } else if (widget == "match") {
            add(c.streaming_show_goals, "goals");
            add(c.streaming_show_assists, "assists");
            add(c.streaming_show_saves, "saves");
            add(c.streaming_show_shots, "shots");
        }
        if (widget == "session" || widget == "mmr" || widget == "match") url += "&fields=" + fields;
        for (const auto& color : ColorOverrides()) {
            const auto& value = c.*color.value;
            if (IsValidColorOverride(value)) url += "&" + std::string(color.key) + "=%23" + value.substr(1);
        }
        return url;
    }
}
