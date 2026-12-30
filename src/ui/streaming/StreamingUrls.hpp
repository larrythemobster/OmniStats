#pragma once
#include <array>
#include <string>
#include <string_view>
#include <span>
#include "core/config/Config.hpp"

struct ConfigData;
struct UiStatus;

namespace Streaming {
    inline constexpr std::array<std::string_view, 8> kWidgets{"rank", "mmr", "session", "history", "graph", "match", "lobby", "streak"};

    struct SourceSize {
        int width;
        int height;
        int playersPerTeam;
    };
    SourceSize SuggestedSourceSize(const ConfigData& config, bool pro);

    struct ColorOverride {
        const char* key;
        const char* label;
        std::string ConfigData::* value;
        ColorRGBA ConfigData::* fallback;
    };
    std::span<const ColorOverride> ColorOverrides();
    bool IsValidColorOverride(std::string_view value);
    int ServerState(const UiStatus& status, const ConfigData& config);
    std::string PreviewUrl(UiStatus& status, const ConfigData& config);
    std::string SourceUrl(const ConfigData& config, std::string_view host);
}
