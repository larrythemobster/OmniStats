#pragma once

#include <chrono>

namespace Rml {
    class Context;
    class Element;
    class ElementDocument;
}

class WindowMotion {
  public:
    void Enter(Rml::Element& root);
    bool Leave(Rml::Element& root);
    bool Finish(Rml::Element& root);
    bool Leaving() const {
        return m_deadline != Clock::time_point{};
    }

  private:
    using Clock = std::chrono::steady_clock;
    Clock::time_point m_deadline{};
};

class ModalDocument {
  public:
    explicit ModalDocument(const char* resource) : m_resource(resource) {}
    void Load(Rml::Context& context);
    void Unload();
    void Show();
    void Hide();
    void Dismiss();
    bool AdvanceExit();
    void Raise() const;
    bool IsVisible() const noexcept {
        return m_visible;
    }
    Rml::ElementDocument* Document() const noexcept {
        return m_document;
    }

  private:
    const char* m_resource;
    Rml::ElementDocument* m_document = nullptr;
    bool m_visible = false;
    WindowMotion m_motion;
};

template <class Model>
struct ModalView : ModalDocument {
    using ModalDocument::ModalDocument;
    Model model;
};
