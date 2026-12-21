#pragma once

#include <RmlUi/Core/ComputedValues.h>
#include <RmlUi/Core/Element.h>

namespace UiMotion {
    inline void SampleBox(Rml::Element& ink, Rml::Vector2f& offset, Rml::Vector2f& size) {
        offset = ink.GetAbsoluteOffset(Rml::BoxArea::Border);
        size = ink.GetBox().GetSize(Rml::BoxArea::Border);
        // Layout excludes the current center-origin FromBox transform on an interrupted switch.
        if (const auto transform = ink.GetComputedValues().transform()) {
            for (const auto& primitive : transform->GetPrimitives()) {
                if (primitive.type == Rml::TransformPrimitive::TRANSLATE2D) {
                    const auto& t = primitive.translate_2d.values;
                    offset += Rml::Vector2f(t[0].number, t[1].number);
                } else if (primitive.type == Rml::TransformPrimitive::SCALE2D) {
                    const auto& scale = primitive.scale_2d.values;
                    const Rml::Vector2f displayed(size.x * scale[0], size.y * scale[1]);
                    offset += (size - displayed) * 0.5f;
                    size = displayed;
                }
            }
        }
    }
}
