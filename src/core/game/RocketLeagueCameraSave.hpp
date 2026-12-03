#pragma once

#include <optional>
#include <string>
#include <string_view>

namespace RocketLeagueCameraSave {
    std::optional<std::string> ExportPreset(std::string_view encodedSave);
    bool IsValidPreset(std::string_view presetJson);
    std::optional<std::string> ApplyPreset(std::string_view encodedSave, std::string_view presetJson);
}
