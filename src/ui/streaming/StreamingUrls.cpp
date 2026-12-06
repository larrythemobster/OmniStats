#include "ui/streaming/StreamingUrls.hpp"
#include "core/config/Config.hpp"
#include "core/game/MmrCategories.hpp"
#include <algorithm>
#include <array>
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

    std::string SourceUrl(const ConfigData& c, std::string_view host) {
        if (c.streaming_token.size() != 64 || host.empty()) return {};
        for (const char ch : c.streaming_token)
            if (!(ch >= 'a' && ch <= 'f') && !(ch >= '0' && ch <= '9')) return {};
        static constexpr std::array<std::string_view, 8> widgets{"rank", "mmr", "session", "history", "graph", "match", "lobby", "streak"};
        const auto widget = std::find(widgets.begin(), widgets.end(), c.streaming_widget) != widgets.end() ? c.streaming_widget : "session";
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
