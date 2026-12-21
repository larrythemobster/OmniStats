#include "ui/rml/widgets/RmlMmrGraphLines.hpp"

#include <RmlUi/Core/ComputedValues.h>
#include <RmlUi/Core/Context.h>
#include <RmlUi/Core/Core.h>
#include <RmlUi/Core/ID.h>
#include <RmlUi/Core/Mesh.h>
#include <RmlUi/Core/RenderManager.h>
#include <RmlUi/Core/SystemInterface.h>
#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <span>
#include <string>

#include "ui/Formatting.hpp"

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

    void AddRatingCurve(Rml::Mesh& mesh, std::span<const Rml::Vector2f> points, Rml::Vector2f size, float bottom,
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

        constexpr int stride = 6;
        const int subdivisions = points.size() == 2 ? 1 : std::clamp(static_cast<int>(std::ceil(std::sqrt(2.0f * size.y))), 8, 48);
        mesh.vertices.reserve(((points.size() - 1) * subdivisions + 1) * stride);
        const Rml::ColourbPremultiplied clear(0, 0, 0, 0);
        const float inner = thickness * 0.5f - 0.5f;
        const float outer = thickness * 0.5f + 0.5f;
        const auto sample = [&](Rml::Vector2f p, float dx, float dy) {
            const auto normal = Rml::Vector2f{-dy, dx}.Normalise();
            mesh.vertices.push_back({p, fill, {}});
            mesh.vertices.push_back({{p.x, bottom}, clear, {}});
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
        const int end = static_cast<int>(mesh.vertices.size());
        mesh.indices.reserve((end / stride - 1) * 24);
        const auto strip = [&](int offset) {
            for (int i = offset; i < end - stride; i += stride) {
                const int next = i + stride;
                mesh.indices.insert(mesh.indices.end(), {i, next, next + 1, i, next + 1, i + 1});
            }
        };
        strip(0);
        strip(2);
        strip(3);
        strip(4);
    }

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

    // The rank bands span the panel. Only the series, baseline and hit targets
    // share the inset track. Measure the actual labels, including custom fonts.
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
            // Leave room for the outer padding, the current point's 8dp halo and a gap.
            const float right = std::ceil(ratingWidth + (ratingWidth > 0.0f ? 18.0f : 12.0f) * dp);
            // A resizable overlay can be just 220dp wide. Keep both text sizes
            // measurable so switching to the lobby notation never oscillates.
            const bool compact = shortWidth > 0.0f && GetClientWidth() - nameWidth - right - 18.0f * dp < 144.0f * dp;
            if (compact != IsClassSet("short-ranks")) {
                SetClass("short-ranks", compact);
                m_layoutDirty = true;
            }
            if (compact) nameWidth = shortWidth;
            const float left = std::ceil(nameWidth + (nameWidth > 0.0f ? 18.0f : 12.0f) * dp);
            if (left == m_left && right == m_right) return;
            track->SetProperty(Rml::PropertyId::Left, Rml::Property(left, Rml::Unit::PX));
            track->SetProperty(Rml::PropertyId::Right, Rml::Property(right, Rml::Unit::PX));
            m_left = left;
            m_right = right;
            m_layoutDirty = true;
        }

      private:
        bool& m_layoutDirty;
        float m_left = 0.0f;
        float m_right = 0.0f;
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
            if (before == IsClassSet("before-divider")) return;
            SetClass("before-divider", before);
            m_layoutDirty = true;
        }

      private:
        bool& m_layoutDirty;
    };
} // namespace

Rml::ElementPtr RmlMmrGraphLineInstancer::InstanceElement(Rml::Element* parent, const Rml::String& tag, const Rml::XMLAttributes& attributes) {
    if (tag == "mmrgraphupgradelabel") return Rml::ElementPtr(new UpgradeLabel(tag, m_upgradeLayoutDirty));
    if (attributes.find("plot") != attributes.end()) return Rml::ElementPtr(new GraphPlot(tag, m_upgradeLayoutDirty));
    if (attributes.find("short-rank") != attributes.end()) return Rml::ElementPtr(new ShortRank(tag));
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
            auto* manager = GetRenderManager();
            const auto edge = manager->GetState().transform * Rml::Vector4f(offset.x + x * GetBox().GetSize().x, offset.y, 0.0f, 1.0f);
            const auto previous = manager->GetScissorRegion();
            auto clip = previous.Valid() ? previous : Rml::Rectanglei::FromSize(manager->GetViewport());
            clip.p1.x = std::clamp(static_cast<int>(std::ceil(edge.x)), clip.Left(), clip.Right());
            manager->SetScissorRegion(clip);
            m_geometry.Render(offset);
            if (previous.Valid())
                manager->SetScissorRegion(previous);
            else
                manager->DisableScissorRegion();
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

    const float thickness = 2.5f * std::max(dpRatio, 0.5f);
    const auto& computed = GetComputedValues();
    const Rml::ColourbPremultiplied colour = computed.color().ToPremultiplied(computed.opacity() * 0.95f);
    const Rml::ColourbPremultiplied fillColour = computed.color().ToPremultiplied(computed.opacity() * 0.22f);
    const float fillTo = GetAttribute<float>("fill-to", -1.0f);

    Rml::Mesh mesh;
    if (fillTo > 0.0f && std::isfinite(fillTo)) {
        AddRatingCurve(mesh, m_points, size, fillTo * size.y, thickness, colour, fillColour);
    } else {
        mesh.vertices.reserve((m_points.size() - 1) * 4);
        mesh.indices.reserve((m_points.size() - 1) * 6);
        for (size_t i = 1; i < m_points.size(); ++i)
            AddLineQuad(mesh, m_points[i - 1] * size, m_points[i] * size, thickness, colour);
    }
    if (mesh) m_geometry = GetRenderManager()->MakeGeometry(std::move(mesh));
}
