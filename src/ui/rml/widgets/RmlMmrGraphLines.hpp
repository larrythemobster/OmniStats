#pragma once

#include <RmlUi/Core/Element.h>
#include <RmlUi/Core/ElementInstancer.h>
#include <RmlUi/Core/Geometry.h>
#include <RmlUi/Core/Types.h>
#include <span>
#include <vector>

namespace RecapGraph {
    struct Boundary;
}

void StartRecapPlotMotion(Rml::Element& card, std::span<const RecapGraph::Boundary> boundaries, bool showPromotion);
void ResetRecapPlotMotion(Rml::Element& card);

// Renders the MMR graph polyline and dashed baseline at the resolved element size.
class RmlMmrGraphLines : public Rml::Element {
  public:
    explicit RmlMmrGraphLines(const Rml::String& tag);

  protected:
    void OnRender() override;
    void OnResize() override;
    void OnAttributeChange(const Rml::ElementAttributes& changedAttributes) override;
    void OnPropertyChange(const Rml::PropertyIdSet& changedProperties) override;

    virtual Rml::Geometry* SeparateFill() {
        return nullptr;
    }
    Rml::Geometry m_geometry;

  private:
    void ParsePoints();
    void RebuildGeometry();

    std::vector<Rml::Vector2f> m_points;
};

class RmlMmrGraphLineInstancer final : public Rml::ElementInstancerGeneric<RmlMmrGraphLines> {
  public:
    explicit RmlMmrGraphLineInstancer(bool& upgradeLayoutDirty) : m_upgradeLayoutDirty(upgradeLayoutDirty) {}
    Rml::ElementPtr InstanceElement(Rml::Element* parent, const Rml::String& tag, const Rml::XMLAttributes& attributes) override;

  private:
    bool& m_upgradeLayoutDirty;
};
