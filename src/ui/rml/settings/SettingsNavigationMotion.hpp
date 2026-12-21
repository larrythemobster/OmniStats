#pragma once

#include <RmlUi/Core/ObserverPtr.h>
#include <RmlUi/Core/Types.h>

class SettingsNavigationMotion {
  public:
    struct RailBox {
        Rml::Vector2f offset{0.f, 0.f};
        Rml::Vector2f size{0.f, 0.f};
    };

    static RailBox CaptureRail(Rml::Element& root);
    static void MoveRail(Rml::Element& root, RailBox previous);
    static void Arrive(Rml::Element& root, Rml::Element& page, float direction);
    void Retire(Rml::Element& page, float direction);
    void Advance() {
        if (m_outgoing) FinishRetirement();
    }

  private:
    void FinishRetirement();
    Rml::ObserverPtr<Rml::Element> m_outgoing;
};
