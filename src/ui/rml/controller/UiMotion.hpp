#pragma once

#include <RmlUi/Core/Types.h>

namespace UiMotion {
    bool Full(Rml::Context* context);
    void Slide(Rml::Element& element, float xDp, float yDp, float duration = 0.24f, float delay = 0.f);
    void Fade(Rml::Element& element, float from = 0.45f, float duration = 0.18f, float delay = 0.f);
    void Scale(Rml::Element& element, float fromX, float fromY, float duration = 0.24f, float delay = 0.f);
    void FromBox(Rml::Element& element, Rml::Vector2f oldOffset, Rml::Vector2f oldSize, float duration = 0.28f);
    void Finish(Rml::Element& subtree);
}
