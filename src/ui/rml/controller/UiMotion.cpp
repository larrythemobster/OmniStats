#include "ui/rml/controller/UiMotion.hpp"

#include <RmlUi/Core/Context.h>
#include <RmlUi/Core/Element.h>
#include <RmlUi/Core/EventListener.h>
#include <RmlUi/Core/Transform.h>
#include <algorithm>
#include <cmath>
#include <optional>
#include <vector>

namespace UiMotion {
    namespace {
        // RmlUi leaves script animation endpoints inline. Release them so the theme controls the resting state.
        class PropertyMotion final : public Rml::EventListener {
          public:
            PropertyMotion(Rml::PropertyId id, const char* name) : m_id(id), m_name(name) {}

            void Start(Rml::Element& element, const Rml::Property& start, const Rml::Property& end, float duration, float delay,
                       Rml::Tween tween = Rml::Tween::Quartic) {
                if (!element.Animate(m_id, end, duration, tween, 1, false, delay, &start)) return;
                element.AddEventListener(Rml::EventId::Animationend, this);
                element.SetProperty(m_id, start);
                element.GetContext()->RequestNextUpdate(0);
            }

            void OnAttach(Rml::Element* element) override {
                // GetLocalProperty also returns stylesheet values, which must not be pinned inline.
                const auto& local = element->GetLocalStyleProperties();
                const auto it = local.find(m_id);
                m_active.push_back({element, it != local.end() ? std::optional(it->second) : std::nullopt});
            }

            void OnDetach(Rml::Element* element) override {
                std::erase_if(m_active, [=](const Entry& entry) { return entry.element == element; });
            }

            void ProcessEvent(Rml::Event& event) override {
                auto* element = event.GetTargetElement();
                if (element != event.GetCurrentElement() || event.GetParameter<Rml::String>("property", "") != m_name) return;
                const auto it = std::ranges::find(m_active, element, &Entry::element);
                if (it != m_active.end()) Restore(*it);
                element->RemoveEventListener(Rml::EventId::Animationend, this);
            }

            void Finish(Rml::Element& root) {
                for (const auto& entry : m_active) {
                    auto* node = entry.element;
                    while (node && node != &root)
                        node = node->GetParentNode();
                    if (!node) continue;
                    Restore(entry);
                    const auto* value = entry.element->GetProperty(m_id);
                    entry.element->Animate(m_id, *value, 0.f, Rml::Tween::Linear, 1, false, 0.f, value);
                }
            }

          private:
            struct Entry {
                Rml::Element* element;
                std::optional<Rml::Property> original;
            };
            void Restore(const Entry& entry) const {
                if (entry.original)
                    entry.element->SetProperty(m_id, *entry.original);
                else
                    entry.element->RemoveProperty(m_id);
            }
            Rml::PropertyId m_id;
            const char* m_name;
            std::vector<Entry> m_active;
        };

        thread_local PropertyMotion transform(Rml::PropertyId::Transform, "transform");
        thread_local PropertyMotion opacity(Rml::PropertyId::Opacity, "opacity");
    }

    bool Full(Rml::Context* context) {
        return context && context->IsThemeActive("full-motion") && context->IsThemeActive("motion");
    }

    void Sequence(Rml::Element& element, Rml::PropertyId id, const Rml::Property& start, std::initializer_list<Key> keys, float delay) {
        if (!Full(element.GetContext())) return;
        auto& motion = id == Rml::PropertyId::Opacity ? opacity : transform;
        const auto* first = keys.begin();
        motion.Start(element, start, first->value, first->duration, delay, first->tween);
        for (const auto* key = first + 1; key != keys.end(); ++key)
            element.AddAnimationKey(id, key->value, key->duration, key->tween);
    }

    void Finish(Rml::Element& subtree) {
        if (subtree.IsClassSet("window-entering")) subtree.SetClass("window-entering", false);
        transform.Finish(subtree);
        opacity.Finish(subtree);
    }

    void Slide(Rml::Element& element, float xDp, float yDp, float duration, float delay) {
        if (!Full(element.GetContext())) return;
        const float ratio = element.GetContext()->GetDensityIndependentPixelRatio();
        using Rml::Transforms::Translate2D;
        transform.Start(element, Rml::Transform::MakeProperty({Translate2D(xDp * ratio, yDp * ratio)}),
                        Rml::Transform::MakeProperty({Translate2D(0.f, 0.f)}), duration, delay);
    }

    void Shift(Rml::Element& element, float fromXDp, float toXDp, float duration) {
        if (!Full(element.GetContext())) return;
        const float ratio = element.GetContext()->GetDensityIndependentPixelRatio();
        using Rml::Transforms::Translate2D;
        transform.Start(element, Rml::Transform::MakeProperty({Translate2D(fromXDp * ratio, 0.f)}),
                        Rml::Transform::MakeProperty({Translate2D(toXDp * ratio, 0.f)}), duration, 0.f);
    }

    void Fade(Rml::Element& element, float from, float duration, float delay) {
        if (!Full(element.GetContext())) return;
        opacity.Start(element, Rml::Property(from, Rml::Unit::NUMBER), Rml::Property(1.f, Rml::Unit::NUMBER), duration, delay);
    }

    void Scale(Rml::Element& element, float fromX, float fromY, float duration, float delay) {
        if (!Full(element.GetContext())) return;
        using Rml::Transforms::Scale2D;
        transform.Start(element, Rml::Transform::MakeProperty({Scale2D(fromX, fromY)}),
                        Rml::Transform::MakeProperty({Scale2D(1.f, 1.f)}), duration, delay);
    }

    void FromBox(Rml::Element& element, Rml::Vector2f oldOffset, Rml::Vector2f oldSize, float duration) {
        if (!Full(element.GetContext())) return;
        const auto size = element.GetBox().GetSize(Rml::BoxArea::Border);
        if (size.x <= 0 || size.y <= 0 || oldSize.x <= 0 || oldSize.y <= 0) return;
        const auto delta = oldOffset - element.GetAbsoluteOffset(Rml::BoxArea::Border) + (oldSize - size) * 0.5f;
        if (std::abs(delta.x) < 0.5f && std::abs(delta.y) < 0.5f && std::abs(size.x - oldSize.x) < 0.5f && std::abs(size.y - oldSize.y) < 0.5f) return;
        using namespace Rml::Transforms;
        transform.Start(element, Rml::Transform::MakeProperty({Translate2D(delta.x, delta.y), Scale2D(oldSize.x / size.x, oldSize.y / size.y)}),
                        Rml::Transform::MakeProperty({Translate2D(0.f, 0.f), Scale2D(1.f, 1.f)}), duration, 0.f);
    }
}
