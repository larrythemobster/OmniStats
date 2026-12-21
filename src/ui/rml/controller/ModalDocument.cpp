#include "ui/rml/controller/ModalDocument.hpp"
#include "ui/rml/controller/UiMotion.hpp"

#include <RmlUi/Core/Context.h>
#include <RmlUi/Core/ElementDocument.h>

#include <utility>

void WindowMotion::Enter(Rml::Element& root) {
    m_deadline = {};
    root.SetClass("window-leaving", false);
    root.SetClass("window-entering", root.GetContext()->IsThemeActive("motion"));
}

bool WindowMotion::Leave(Rml::Element& root) {
    if (!root.GetContext()->IsThemeActive("motion")) return false;
    if (auto* focus = root.GetFocusLeafNode()) focus->Blur();
    root.SetClass("window-entering", false);
    root.SetClass("window-leaving", true);
    m_deadline = Clock::now() + std::chrono::milliseconds(UiMotion::Full(root.GetContext()) ? 180 : 100);
    return true;
}

bool WindowMotion::Finish(Rml::Element& root) {
    if (Clock::now() < m_deadline && root.GetContext()->IsThemeActive("motion")) return false;
    m_deadline = {};
    root.SetClass("window-leaving", false);
    return true;
}

void ModalDocument::Load(Rml::Context& context) {
    m_document = context.LoadDocument(m_resource);
    if (m_visible && m_document) m_document->Show();
}

void ModalDocument::Unload() {
    m_motion = {};
    if (auto* document = std::exchange(m_document, nullptr)) document->Close();
}

void ModalDocument::Show() {
    if (!m_document || m_visible) return;
    m_motion.Enter(*m_document);
    m_document->Show();
    m_visible = true;
}

void ModalDocument::Hide() {
    m_motion = {};
    if (m_document) {
        m_document->Hide();
        m_document->SetClass("window-entering", false);
        m_document->SetClass("window-leaving", false);
    }
    m_visible = false;
}

void ModalDocument::Dismiss() {
    if (!m_visible) return;
    m_visible = false;
    if (!m_document || !m_motion.Leave(*m_document)) Hide();
}

bool ModalDocument::AdvanceExit() {
    if (!m_motion.Leaving()) return false;
    if (!m_motion.Finish(*m_document)) return true;
    m_document->Hide();
    return false;
}

void ModalDocument::Raise() const {
    if (m_visible && m_document) m_document->PullToFront();
}
