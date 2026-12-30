#pragma once

#include <span>
#include <string>

#include "core/game/SeasonWrapped.hpp"
#include "ui/rml/backend/RmlCapture.hpp"

// Draws the Season Wrapped share card from omnistats.org/wrapped
// (Web/src/pages/SeasonWrapped.jsx) as a 1080x1350 image.
namespace WrappedCardImage {
    inline constexpr unsigned kWidth = 1080;
    inline constexpr unsigned kHeight = 1350;

    // `displayFont` is the Russo One TTF; the body text uses Segoe UI.
    bool Render(const OmniStats::SeasonWrapped::Payload& payload, std::span<const unsigned char> displayFont, bool imperial,
                RmlCapture::Image& image, std::string& error, bool hideNames = true);
}
