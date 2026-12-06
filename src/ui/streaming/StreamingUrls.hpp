#pragma once
#include <string>
#include <string_view>
#include <span>
#include "core/config/Config.hpp"

struct ConfigData;
struct UiStatus;

namespace Streaming {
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
