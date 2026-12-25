#include "ui/rml/widgets/RmlMmrGraphLines.hpp"
#include "ui/Formatting.hpp"
#include "ui/rml/controller/UiMotion.hpp"
#include "ui/rml/widgets/RecapGraph.hpp"

#include <RmlUi/Core/ComputedValues.h>
#include <RmlUi/Core/Context.h>
#include <RmlUi/Core/Core.h>
#include <RmlUi/Core/ElementDocument.h>
#include <RmlUi/Core/ID.h>
#include <RmlUi/Core/Mesh.h>
#include <RmlUi/Core/PropertyIdSet.h>
#include <RmlUi/Core/RenderManager.h>
#include <RmlUi/Core/SystemInterface.h>
#include <RmlUi/Core/Transform.h>
#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <span>
#include <string>
#include <tuple>

namespace {
    void AddLineQuad(Rml::Mesh& mesh, Rml::Vector2f a, Rml::Vector2f b, float thickness, Rml::ColourbPremultiplied colour) {
        const float dx = b.x - a.x;
        const float dy = b.y - a.y;
        const float length = std::sqrt(dx * dx + dy * dy);
        if (!(length > 0.001f) || !std::isfinite(length)) return;

        const float half = thickness * 0.5f;
        const Rml::Vector2f normal{-dy / length * half, dx / length * half};
        const int first = static_cast<int>(mesh.vertices.size());

        auto vertex = [&](Rml::Vector2f position) {
            Rml::Vertex v;
            v.position = position;
            v.colour = colour;
            v.tex_coord = {};
            mesh.vertices.push_back(v);
        };

        vertex(a + normal);
        vertex(a - normal);
        vertex(b - normal);
        vertex(b + normal);
        mesh.indices.insert(mesh.indices.end(), {first, first + 1, first + 2, first, first + 2, first + 3});
    }

    // Each value holds until the next point, then moves straight up or down to it.
    void AddSteps(Rml::Mesh& mesh, std::span<const Rml::Vector2f> points, Rml::Vector2f size, float thickness,
                  Rml::ColourbPremultiplied colour, Rml::ColourbPremultiplied fill, float bottom) {
        mesh.vertices.reserve(points.size() * 12);
        mesh.indices.reserve(points.size() * 18);
        const auto rect = [&](float left, float top, float right, float base, Rml::ColourbPremultiplied upper, Rml::ColourbPremultiplied lower) {
            if (!(right > left) || !(base > top)) return;
            const int first = static_cast<int>(mesh.vertices.size());
            for (const auto& [x, y, tone] : {std::tuple{left, top, upper}, {right, top, upper}, {right, base, lower}, {left, base, lower}}) {
                Rml::Vertex v;
                v.position = {x, y};
                v.colour = tone;
                v.tex_coord = {};
                mesh.vertices.push_back(v);
            }
            mesh.indices.insert(mesh.indices.end(), {first, first + 1, first + 2, first, first + 2, first + 3});
        };
        const auto at = [&](size_t i) { return Rml::Vector2f{points[i].x * size.x, std::round(points[i].y * size.y)}; };
        if (bottom > 0.0f)
            for (size_t i = 1; i < points.size(); ++i)
                rect(at(i - 1).x, at(i - 1).y, at(i).x, bottom, fill, Rml::ColourbPremultiplied(0, 0, 0, 0));
        const float half = thickness * 0.5f;
        for (size_t i = 1; i < points.size(); ++i) {
            const auto a = at(i - 1), b = at(i);
            rect(a.x - half, a.y - half, b.x + half, a.y + half, colour, colour);
            rect(b.x - half, std::min(a.y, b.y) + half, b.x + half, std::max(a.y, b.y) - half, colour, colour);
        }
    }

    void AddRatingCurve(Rml::Mesh& mesh, Rml::Mesh& area, std::span<const Rml::Vector2f> points, Rml::Vector2f size, float bottom,
                        float thickness, Rml::ColourbPremultiplied colour, Rml::ColourbPremultiplied fill) {
        const auto at = [&](size_t i) { return points[i] * size; };
        // Games are equally spaced. Limit the tangent so the curve cannot invent a rating extremum.
        const auto tangent = [&](size_t i) {
            if (i == 0) return at(1).y - at(0).y;
            if (i + 1 == points.size()) return at(i).y - at(i - 1).y;
            const float left = at(i).y - at(i - 1).y;
            const float right = at(i + 1).y - at(i).y;
            return left * right > 0.0f ? 2.0f * left * right / (left + right) : 0.0f;
        };

        const bool split = &area != &mesh;
        const int stride = split ? 4 : 6;
        const int subdivisions = points.size() == 2 ? 1 : std::clamp(static_cast<int>(std::ceil(std::sqrt(2.0f * size.y))), 8, 48);
        const size_t capacity = (points.size() - 1) * subdivisions + 1;
        mesh.vertices.reserve(capacity * stride);
        if (split) area.vertices.reserve(capacity * 2);
        const Rml::ColourbPremultiplied clear(0, 0, 0, 0);
        const float inner = thickness * 0.5f - 0.5f;
        const float outer = thickness * 0.5f + 0.5f;
        const auto sample = [&](Rml::Vector2f p, float dx, float dy) {
            const auto normal = Rml::Vector2f{-dy, dx}.Normalise();
            area.vertices.push_back({p, fill, {}});
            area.vertices.push_back({{p.x, bottom}, clear, {}});
            mesh.vertices.push_back({p - normal * outer, clear, {}});
            mesh.vertices.push_back({p - normal * inner, colour, {}});
            mesh.vertices.push_back({p + normal * inner, colour, {}});
            mesh.vertices.push_back({p + normal * outer, clear, {}});
        };

        float startSlope = tangent(0);
        sample(at(0), at(1).x - at(0).x, startSlope);
        for (size_t i = 1; i < points.size(); ++i) {
            const auto a = at(i - 1);
            const auto b = at(i);
            const auto delta = b - a;
            const float endSlope = tangent(i);
            const float quadratic = 3.0f * delta.y - 2.0f * startSlope - endSlope;
            const float cubic = startSlope + endSlope - 2.0f * delta.y;
            const int steps = startSlope == delta.y && endSlope == delta.y ? 1 : subdivisions;
            for (int j = 1; j < steps; ++j) {
                const float t = static_cast<float>(j) / steps;
                const float y = a.y + t * (startSlope + t * (quadratic + t * cubic));
                const float slope = startSlope + t * (2.0f * quadratic + t * 3.0f * cubic);
                sample({a.x + t * delta.x, y}, delta.x, slope);
            }
            sample(b, delta.x, endSlope);
            startSlope = endSlope;
        }

        // Draw the entire fill before the stroke and its one-pixel antialiasing fringes.
        const auto steps = mesh.vertices.size() / stride - 1;
        mesh.indices.reserve(steps * (split ? 18 : 24));
        if (split) area.indices.reserve(steps * 6);
        const auto strip = [](Rml::Mesh& target, int step, int offset) {
            const int end = static_cast<int>(target.vertices.size());
            for (int i = offset; i < end - step; i += step) {
                const int next = i + step;
                target.indices.insert(target.indices.end(), {i, next, next + 1, i, next + 1, i + 1});
            }
        };
        strip(area, split ? 2 : stride, 0);
        for (int i = stride - 4; i < stride - 1; ++i)
            strip(mesh, stride, i);
    }

    void DrawTo(Rml::RenderManager& manager, const Rml::Geometry& geometry, Rml::Vector2f offset, float width, float x) {
        if (x <= 0.f) return;
        if (x >= 1.f) {
            geometry.Render(offset);
            return;
        }
        const auto edge = manager.GetState().transform * Rml::Vector4f(offset.x + x * width, offset.y, 0.f, 1.f);
        const auto previous = manager.GetScissorRegion();
        auto clip = previous.Valid() ? previous : Rml::Rectanglei::FromSize(manager.GetViewport());
        clip.p1.x = std::clamp(static_cast<int>(std::ceil(edge.x)), clip.Left(), clip.Right());
        if (clip.Right() <= clip.Left()) return;
        manager.SetScissorRegion(clip);
        geometry.Render(offset);
        if (previous.Valid())
            manager.SetScissorRegion(previous);
        else
            manager.DisableScissorRegion();
    }

    constexpr float TraceSeconds = 0.26f;
    constexpr float FillSeconds = 0.12f;
    constexpr float LightSeconds = 0.16f;
    constexpr float RankDelay = 0.04f;
    constexpr float RankSeconds = 0.14f;

    float EaseOut(float t) {
        const float left = 1.f - std::clamp(t, 0.f, 1.f);
        return 1.f - left * left * left;
    }

    class RecapLine final : public RmlMmrGraphLines {
      public:
        using RmlMmrGraphLines::RmlMmrGraphLines;
        float elapsed = -1.f;
        float lightAt = -1.f;

      protected:
        Rml::Geometry* SeparateFill() override {
            return &m_fill;
        }

        void OnPropertyChange(const Rml::PropertyIdSet& changed) override {
            // The window crossfade must not retessellate the series every frame.
            if (elapsed >= 0.f && m_geometry && changed.Contains(Rml::PropertyId::Opacity) && !changed.Contains(Rml::PropertyId::Color) &&
                GetParentNode()->GetComputedValues().opacity() < 1.f) {
                Element::OnPropertyChange(changed);
                return;
            }
            RmlMmrGraphLines::OnPropertyChange(changed);
        }

        void OnRender() override {
            if (!m_geometry) return;
            const auto offset = GetAbsoluteOffset(Rml::BoxArea::Content);
            if (elapsed < 0.f) {
                if (m_fill) m_fill.Render(offset);
                m_geometry.Render(offset);
                return;
            }
            auto& manager = *GetRenderManager();
            const float width = GetBox().GetSize().x;
            if (m_fill) {
                DrawTo(manager, m_fill, offset, width, EaseOut((elapsed - TraceSeconds) / FillSeconds));
                DrawTo(manager, m_geometry, offset, width, elapsed / TraceSeconds);
                return;
            }
            const float edge = EaseOut(elapsed / 0.32f);
            DrawTo(manager, m_geometry, offset, width, edge);
            if (lightAt < 0.f || elapsed < lightAt || elapsed >= lightAt + LightSeconds) return;
            const float pulse = 1.f - (elapsed - lightAt) / LightSeconds;
            const Rml::Vector2f halo{0.f, pulse * GetBox().GetSize().y};
            DrawTo(manager, m_geometry, offset - halo, width, edge);
            DrawTo(manager, m_geometry, offset + halo, width, edge);
        }

      private:
        Rml::Geometry m_fill;
    };

    class RecapPlot final : public Rml::Element {
      public:
        using Element::Element;

        void Start(Rml::Element& card, std::span<const RecapGraph::Boundary> boundaries, bool showPromotion) {
            Reset();
            if (!UiMotion::Full(GetContext()) || !IsVisible(true) || GetOffsetWidth() <= 0.f || GetOwnerDocument()->IsClassSet("recap-export")) return;
            m_start = Rml::GetSystemInterface()->GetElapsedTime();
            const float secondsPerPixel = TraceSeconds / GetOffsetWidth();
            size_t rule = 0;
            Rml::Element* cursor = nullptr;
            for (auto* child = GetFirstChild(); child; child = child->GetNextSibling()) {
                if (!child->IsVisible()) continue;
                if (child->IsClassSet("review-mark")) {
                    Queue(*child, secondsPerPixel * child->GetOffsetLeft());
                } else if (child->IsClassSet("review-cursor")) {
                    cursor = child;
                } else if (child->IsClassSet("review-curve")) {
                    Track(child, -1.f);
                } else if (child->IsClassSet("review-threshold") && rule < boundaries.size()) {
                    const auto& boundary = boundaries[rule++];
                    const float at = boundary.promotionX ? *boundary.promotionX * TraceSeconds : -1.f;
                    Track(child->QuerySelector(".review-dash"), at);
                    if (showPromotion && boundary.newTier && at >= 0.f) m_rankAt = std::max(m_rankAt, at + RankDelay);
                }
            }
            if (cursor) Queue(*cursor, TraceSeconds);
            if (m_rankAt >= 0.f) {
                if (auto* icon = card.QuerySelector(".review-rank-icon")) {
                    m_icon = icon->GetObserverPtr();
                    SetOpacity(*icon, 0.f);
                }
            }
            GetContext()->RequestNextUpdate(0.0);
        }

        void Reset() {
            if (m_start < 0.0) return;
            for (auto& line : m_lines)
                if (line) static_cast<RecapLine*>(line.get())->elapsed = -1.f;
            for (auto& mark : m_marks)
                if (mark.element) mark.element->RemoveProperty(Rml::PropertyId::Opacity);
            if (m_icon) {
                m_icon->RemoveProperty(Rml::PropertyId::Opacity);
                m_icon->RemoveProperty(Rml::PropertyId::Transform);
            }
            m_lines.clear();
            m_marks.clear();
            m_icon.reset();
            m_rankAt = -1.f;
            m_start = -1.0;
            m_next = 0;
            // This hook runs after child styles, so flush their restored values on the next update.
            if (auto* context = GetContext()) context->RequestNextUpdate(0.0);
        }

      protected:
        void OnUpdate() override {
            if (m_start < 0.0) return;
            const float elapsed = static_cast<float>(Rml::GetSystemInterface()->GetElapsedTime() - m_start);
            if (elapsed >= std::max(TraceSeconds + LightSeconds, m_rankAt + RankSeconds) ||
                !UiMotion::Full(GetContext()) || !IsVisible(true) || GetOwnerDocument()->IsClassSet("recap-export")) {
                Reset();
                return;
            }
            for (auto& line : m_lines)
                if (line) static_cast<RecapLine*>(line.get())->elapsed = elapsed;
            for (size_t i = m_next; i < m_marks.size() && m_marks[i].at <= elapsed; ++i) {
                auto& mark = m_marks[i];
                const float t = (elapsed - mark.at) / 0.13f;
                if (t >= 1.f) {
                    if (mark.element) mark.element->RemoveProperty(Rml::PropertyId::Opacity);
                    mark.element.reset();
                    m_next = i + 1;
                } else if (mark.element) {
                    SetOpacity(*mark.element.get(), EaseOut(t));
                }
            }
            if (m_icon && elapsed >= m_rankAt + RankSeconds) {
                m_icon->RemoveProperty(Rml::PropertyId::Opacity);
                m_icon->RemoveProperty(Rml::PropertyId::Transform);
                m_icon.reset();
            } else if (m_icon && elapsed >= m_rankAt) {
                const float t = EaseOut((elapsed - m_rankAt) / RankSeconds);
                SetOpacity(*m_icon.get(), t);
                m_icon->SetProperty(Rml::PropertyId::Transform, Rml::Transform::MakeProperty({Rml::Transforms::Scale2D(std::lerp(0.25f, 1.f, t))}));
            }
            GetContext()->RequestNextUpdate(0.0);
        }

      private:
        using Observer = Rml::ObserverPtr<Rml::Element>;
        struct Mark {
            Observer element;
            float at;
        };

        static void SetOpacity(Rml::Element& element, float opacity) {
            element.SetProperty(Rml::PropertyId::Opacity, Rml::Property(opacity, Rml::Unit::NUMBER));
        }

        void Queue(Rml::Element& element, float at) {
            SetOpacity(element, 0.f);
            m_marks.push_back({element.GetObserverPtr(), at});
        }

        void Track(Rml::Element* element, float lightAt) {
            if (auto* line = dynamic_cast<RecapLine*>(element)) {
                line->elapsed = 0.f;
                line->lightAt = lightAt;
                m_lines.push_back(line->GetObserverPtr());
            }
        }

        double m_start = -1.0;
        float m_rankAt = -1.f;
        size_t m_next = 0;
        Observer m_icon;
        std::vector<Observer> m_lines;
        std::vector<Mark> m_marks;
    };

    class ShortRank final : public Rml::Element {
      public:
        using Element::Element;

      protected:
        void OnAttributeChange(const Rml::ElementAttributes& changed) override {
            Element::OnAttributeChange(changed);
            if (changed.find("rank") != changed.end())
                SetInnerRML(Format::AbbreviateRank(GetAttribute<Rml::String>("rank", "")));
        }
    };

    // Measures the actual labels, including custom fonts, to pick full or short rank names.
    class GraphPlot final : public Rml::Element {
      public:
        GraphPlot(const Rml::String& tag, bool& layoutDirty) : Element(tag), m_layoutDirty(layoutDirty) {}

        float TailProgress() const {
            return m_tailProgress;
        }

      protected:
        void OnAttributeChange(const Rml::ElementAttributes& changed) override {
            Element::OnAttributeChange(changed);
            if (changed.find("arrival") == changed.end()) return;
            const int arrival = GetAttribute<int>("arrival", 0);
            if (arrival == m_arrival) return;
            // A newly mounted plot binds the current value, not a new result.
            const bool animate = m_arrival >= 0 && arrival > 0 && GetContext()->IsThemeActive("motion");
            m_arrival = arrival;
            m_arrivalStart = animate ? Rml::GetSystemInterface()->GetElapsedTime() : -1.0;
            m_tailProgress = animate ? 0.0f : 1.0f;
            SetClass("graph-arrival", animate);
        }

        void OnUpdate() override {
            if (m_arrivalStart < 0.0) return;
            const double elapsed = Rml::GetSystemInterface()->GetElapsedTime() - m_arrivalStart;
            if (elapsed >= 0.34 || !GetContext()->IsThemeActive("motion") || !IsVisible(true)) {
                m_arrivalStart = -1.0;
                m_tailProgress = 1.0f;
                SetClass("graph-arrival", false);
                return;
            }
            const float remaining = std::max(0.0f, 1.0f - static_cast<float>(elapsed / 0.20));
            m_tailProgress = 1.0f - remaining * remaining * remaining;
            GetContext()->RequestNextUpdate(0.0);
        }

        void OnLayout() override {
            if (!IsVisible(true)) return;
            auto* track = GetLastChild();
            if (!track || !track->IsClassSet("graph-track")) return;

            float nameWidth = 0.0f;
            float shortWidth = 0.0f;
            float ratingWidth = 0.0f;
            for (auto* row = GetFirstChild(); row != track; row = row->GetNextSibling()) {
                if (row->IsClassSet("graph-band")) {
                    for (auto* label = row->GetFirstChild(); label; label = label->GetNextSibling()) {
                        if (label->IsClassSet("graph-band-label"))
                            nameWidth = std::max(nameWidth, label->GetOffsetWidth());
                        else if (label->IsClassSet("graph-band-short"))
                            shortWidth = std::max(shortWidth, label->GetOffsetWidth());
                        else if (label->IsClassSet("graph-rank-label"))
                            ratingWidth = std::max(ratingWidth, label->GetOffsetWidth());
                    }
                } else if (row->IsClassSet("graph-label") && row->IsVisible()) {
                    ratingWidth = std::max(ratingWidth, row->GetOffsetWidth());
                }
            }

            const float dp = GetContext()->GetDensityIndependentPixelRatio();
            // A resizable overlay can be just 220dp wide. Keep both text sizes
            // measurable so switching to the lobby notation never oscillates.
            const bool compact = shortWidth > 0.0f && GetClientWidth() - nameWidth - ratingWidth - 36.0f * dp < 144.0f * dp;
            if (compact != IsClassSet("short-ranks")) {
                SetClass("short-ranks", compact);
                m_layoutDirty = true;
            }
            // Start the line to the right of the rank names it would otherwise cross.
            const float inset = nameWidth > 0.0f ? std::ceil((compact ? shortWidth : nameWidth) + 16.0f * dp) : 0.0f;
            if (inset == m_trackInset) return;
            m_trackInset = inset;
            if (inset > 0.0f)
                track->SetProperty(Rml::PropertyId::Left, Rml::Property(inset, Rml::Unit::PX));
            else
                track->RemoveProperty(Rml::PropertyId::Left);
            m_layoutDirty = true;
        }

      private:
        bool& m_layoutDirty;
        float m_trackInset = 0.0f;
        int m_arrival = -1;
        double m_arrivalStart = -1.0;
        float m_tailProgress = 1.0f;
    };

    class UpgradeLabel final : public Rml::Element {
      public:
        UpgradeLabel(const Rml::String& tag, bool& layoutDirty) : Element(tag), m_layoutDirty(layoutDirty) {}

      protected:
        void OnLayout() override {
            auto* plot = GetParentNode();
            auto* divider = GetPreviousSibling();
            if (!plot || !divider || !IsVisible(true)) return;
            const float right = plot->GetAbsoluteOffset().x + plot->GetClientWidth();
            const float gap = 4.0f * divider->GetOffsetWidth();
            const bool before = divider->GetAbsoluteOffset().x + gap + GetOffsetWidth() > right;
            if (before != IsClassSet("before-divider")) {
                SetClass("before-divider", before);
                m_layoutDirty = true;
            }

            const float dp = GetContext()->GetDensityIndependentPixelRatio();
            const float x = divider->GetAbsoluteOffset().x + (before ? -gap - GetOffsetWidth() : gap);
            const float origin = plot->GetAbsoluteOffset().y;
            float top = 3.0f * dp;
            for (auto* band = plot->GetParentNode()->GetFirstChild(); band && band != plot; band = band->GetNextSibling()) {
                if (!band->IsClassSet("graph-band")) continue;
                for (auto* label = band->GetFirstChild(); label; label = label->GetNextSibling()) {
                    if (!label->IsVisible(true)) continue;
                    const auto at = label->GetAbsoluteOffset();
                    const float labelTop = at.y - origin;
                    const float labelBottom = labelTop + label->GetOffsetHeight();
                    if (x < at.x + label->GetOffsetWidth() && at.x < x + GetOffsetWidth() &&
                        top < labelBottom && labelTop < top + GetOffsetHeight())
                        top = labelBottom + 4.0f * dp;
                }
            }
            if (top == m_top) return;
            m_top = top;
            SetProperty(Rml::PropertyId::Top, Rml::Property(top, Rml::Unit::PX));
            m_layoutDirty = true;
        }

      private:
        bool& m_layoutDirty;
        float m_top = -1.0f;
    };
} // namespace

void StartRecapPlotMotion(Rml::Element& card, std::span<const RecapGraph::Boundary> boundaries, bool showPromotion) {
    if (auto* plot = dynamic_cast<RecapPlot*>(card.GetElementById("recap-plot")))
        plot->Start(card, boundaries, showPromotion);
}

void ResetRecapPlotMotion(Rml::Element& card) {
    if (auto* plot = dynamic_cast<RecapPlot*>(card.GetElementById("recap-plot")))
        plot->Reset();
}

Rml::ElementPtr RmlMmrGraphLineInstancer::InstanceElement(Rml::Element* parent, const Rml::String& tag, const Rml::XMLAttributes& attributes) {
    if (tag == "mmrgraphupgradelabel") return Rml::ElementPtr(new UpgradeLabel(tag, m_upgradeLayoutDirty));
    if (attributes.find("plot") != attributes.end()) return Rml::ElementPtr(new GraphPlot(tag, m_upgradeLayoutDirty));
    if (attributes.find("short-rank") != attributes.end()) return Rml::ElementPtr(new ShortRank(tag));
    if (attributes.find("recap-plot") != attributes.end()) return Rml::ElementPtr(new RecapPlot(tag));
    if (attributes.find("recap-line") != attributes.end()) return Rml::ElementPtr(new RecapLine(tag));
    return Rml::ElementInstancerGeneric<RmlMmrGraphLines>::InstanceElement(parent, tag, attributes);
}

RmlMmrGraphLines::RmlMmrGraphLines(const Rml::String& tag) : Rml::Element(tag) {}

void RmlMmrGraphLines::OnRender() {
    if (!m_geometry) return;
    const auto offset = GetAbsoluteOffset(Rml::BoxArea::Content);
    // Only the unbroken segment ending at the right edge can contain the new match.
    if (m_points.size() >= 2 && m_points.back().x == 1.0f) {
        const auto* plot = dynamic_cast<GraphPlot*>(GetParentNode()->GetParentNode());
        if (plot && plot->TailProgress() < 1.0f) {
            const float x = std::lerp(m_points[m_points.size() - 2].x, 1.0f, plot->TailProgress());
            DrawTo(*GetRenderManager(), m_geometry, offset, GetBox().GetSize().x, x);
            return;
        }
    }
    m_geometry.Render(offset);
}

void RmlMmrGraphLines::OnResize() {
    Rml::Element::OnResize();
    RebuildGeometry();
}

void RmlMmrGraphLines::OnAttributeChange(const Rml::ElementAttributes& changedAttributes) {
    Rml::Element::OnAttributeChange(changedAttributes);
    if (changedAttributes.find("points") != changedAttributes.end() || changedAttributes.find("fill-to") != changedAttributes.end() ||
        changedAttributes.find("dashed") != changedAttributes.end()) {
        ParsePoints();
        RebuildGeometry();
    }
}

void RmlMmrGraphLines::OnPropertyChange(const Rml::PropertyIdSet& changedProperties) {
    Rml::Element::OnPropertyChange(changedProperties);
    // The graph line color and opacity are theme-driven RCSS properties. Rebuild
    // when computed styling changes so live theme edits affect cached geometry.
    RebuildGeometry();
}

void RmlMmrGraphLines::ParsePoints() {
    m_points.clear();
    const std::string encoded = GetAttribute<Rml::String>("points", "");
    const char* cursor = encoded.c_str();

    while (*cursor) {
        char* end = nullptr;
        const float x = std::strtof(cursor, &end);
        if (end == cursor || !std::isfinite(x)) break;
        cursor = end;
        if (*cursor != ',') break;
        ++cursor;

        const float y = std::strtof(cursor, &end);
        if (end == cursor || !std::isfinite(y)) break;
        cursor = end;
        m_points.push_back({std::clamp(x, 0.0f, 1.0f), std::clamp(y, 0.0f, 1.0f)});

        if (*cursor == ';')
            ++cursor;
        else if (*cursor != '\0')
            break;
    }
}

void RmlMmrGraphLines::RebuildGeometry() {
    m_geometry = {};
    auto* fill = SeparateFill();
    if (fill) *fill = {};
    if (!GetRenderManager()) return;

    const Rml::Vector2f size = GetBox().GetSize();
    if (!(size.x > 0.0f) || !(size.y > 0.0f) || !std::isfinite(size.x) || !std::isfinite(size.y)) return;
    const float dpRatio = GetContext() ? GetContext()->GetDensityIndependentPixelRatio() : 1.0f;
    if (HasAttribute("dashed")) {
        const auto& computed = GetComputedValues();
        const auto colour = computed.color().ToPremultiplied(computed.opacity());
        Rml::Mesh mesh;
        // Use the same dash length on a legend swatch and a wide dashboard.
        const int count = std::max(1, static_cast<int>(std::round(size.x / (12.0f * std::max(dpRatio, 0.5f)))));
        const float step = size.x / count;
        mesh.vertices.reserve(count * 4);
        mesh.indices.reserve(count * 6);
        for (int i = 0; i < count; ++i) {
            const float left = (i + 0.25f) * step;
            AddLineQuad(mesh, {left, size.y * 0.5f}, {left + 0.5f * step, size.y * 0.5f}, size.y, colour);
        }
        if (mesh) m_geometry = GetRenderManager()->MakeGeometry(std::move(mesh));
        return;
    }
    if (m_points.size() < 2) return;
    if (HasAttribute("steps")) {
        const auto& computed = GetComputedValues();
        Rml::Mesh mesh;
        AddSteps(mesh, m_points, size, std::max(2.0f, std::round(2.0f * dpRatio)), computed.color().ToPremultiplied(computed.opacity()),
                 computed.color().ToPremultiplied(computed.opacity() * 0.20f), GetAttribute<float>("fill-to", 0.0f) * size.y);
        m_geometry = GetRenderManager()->MakeGeometry(std::move(mesh));
        return;
    }

    const float thickness = 2.5f * std::max(dpRatio, 0.5f);
    const auto& computed = GetComputedValues();
    const Rml::ColourbPremultiplied colour = computed.color().ToPremultiplied(computed.opacity() * 0.95f);
    const Rml::ColourbPremultiplied fillColour = computed.color().ToPremultiplied(computed.opacity() * 0.22f);
    const float fillTo = GetAttribute<float>("fill-to", -1.0f);

    Rml::Mesh mesh;
    if (fillTo > 0.0f && std::isfinite(fillTo)) {
        if (fill) {
            Rml::Mesh area;
            AddRatingCurve(mesh, area, m_points, size, fillTo * size.y, thickness, colour, fillColour);
            *fill = GetRenderManager()->MakeGeometry(std::move(area));
        } else {
            AddRatingCurve(mesh, mesh, m_points, size, fillTo * size.y, thickness, colour, fillColour);
        }
    } else {
        mesh.vertices.reserve((m_points.size() - 1) * 4);
        mesh.indices.reserve((m_points.size() - 1) * 6);
        for (size_t i = 1; i < m_points.size(); ++i)
            AddLineQuad(mesh, m_points[i - 1] * size, m_points[i] * size, thickness, colour);
    }
    if (mesh) m_geometry = GetRenderManager()->MakeGeometry(std::move(mesh));
}
