#pragma once

#include <RmlUi/Core/Property.h>
#include <RmlUi/Core/Tween.h>
#include <RmlUi/Core/Types.h>
#include <initializer_list>

namespace UiMotion {
    struct Key {
        Rml::Property value;
        float duration;
        Rml::Tween tween;
    };

    bool Full(Rml::Context* context);
    // Plays the keys in order. Supports transform and opacity.
    void Sequence(Rml::Element& element, Rml::PropertyId id, const Rml::Property& start, std::initializer_list<Key> keys, float delay = 0.f);
    void Slide(Rml::Element& element, float xDp, float yDp, float duration = 0.24f, float delay = 0.f);
    // Ends displaced. The caller moves the element's layout there, then calls Finish.
    void Shift(Rml::Element& element, float fromXDp, float toXDp, float duration);
    void Fade(Rml::Element& element, float from = 0.45f, float duration = 0.18f, float delay = 0.f);
    void Scale(Rml::Element& element, float fromX, float fromY, float duration = 0.24f, float delay = 0.f);
    void FromBox(Rml::Element& element, Rml::Vector2f oldOffset, Rml::Vector2f oldSize, float duration = 0.28f);
    void Finish(Rml::Element& subtree);
}
