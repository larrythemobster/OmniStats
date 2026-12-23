#pragma once

#include <cmath>
#include <string>

namespace DisplayText {
    // Shown wherever a value is missing or was never measured.
    inline constexpr char kNoValue[] = "–";
    inline constexpr float kMphPerKph = 0.621371f;

    inline const char* SpeedUnit(bool imperial) {
        return imperial ? "mph" : "km/h";
    }

    inline float SpeedIn(float kph, bool imperial) {
        return imperial ? kph * kMphPerKph : kph;
    }

    inline std::string Speed(float kph, bool imperial) {
        return std::to_string(std::lround(SpeedIn(kph, imperial))) + " " + SpeedUnit(imperial);
    }
}
