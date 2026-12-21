#pragma once

#include <RmlUi/Core/ObserverPtr.h>
#include <RmlUi/Core/Types.h>

class ControlMotion {
  public:
    void Fold(Rml::Element* root, const Rml::String& id);
    void Unfold(Rml::Element* root, const Rml::String& id);
    void PreviewPalette(Rml::Element* root);
    void Confirm(Rml::Element* button);
    void Advance();
    static void ResetControls(Rml::Element* root);

    struct Slider {
        Rml::ObserverPtr<Rml::Element> bar;
        float left = 0;
        void Play() const;
    };
    static Slider CaptureSlider(Rml::Context* context);

  private:
    Rml::ObserverPtr<Rml::Element> m_departing, m_badge, m_palette;
    double m_badgeEnd = 0, m_paletteEnd = 0;
};
