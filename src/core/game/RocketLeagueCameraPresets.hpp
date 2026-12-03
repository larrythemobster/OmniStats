#pragma once

#include <filesystem>
#include <string>

namespace RocketLeagueCameraPresets {
    struct Result {
        std::string message;
        bool ok;
    };

    Result Export(const std::filesystem::path& presetFile);
    Result Import(const std::filesystem::path& presetFile);
}
