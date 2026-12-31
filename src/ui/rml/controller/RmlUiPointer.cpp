#include "ui/rml/RmlUiPch.hpp"
#include "ui/rml/controller/RmlUiController.hpp"
#include <RmlUi/Core/Transform.h>
#include <shobjidl.h>
#include <commdlg.h>

#include "core/config/AppVersion.hpp"
#include "utils/Storage.hpp"
#include "core/config/StatsApiConfig.hpp"
#include "database/DatabaseManager.hpp"
#include "network/ExternalUpdaterLauncher.hpp"
#include <string>
#include "ui/Formatting.hpp"
#include "ui/window/KeyNames.hpp"
#include "ui/rml/backend/RmlInputWin32.hpp"
#include "ui/rml/widgets/RmlMmrGraphLines.hpp"

#include "ui/rml/controller/RmlUiHelpers.hpp"
#include "ui/rml/controller/UiMotion.hpp"
#include "ui/config/WidgetSettings.hpp"

using namespace RmlUiDetail;

namespace {
    void PlaceInsertionLine(Rml::Element* line, Rml::Element* target, bool after) {
        line->SetClass("active", target != nullptr);
        if (!target) return;
        const float y = target->GetAbsoluteTop() + (after ? target->GetOffsetHeight() : 0);
        line->SetProperty(Rml::PropertyId::Transform, Rml::Transform::MakeProperty({Rml::Transforms::Translate2D(target->GetAbsoluteLeft(), y - 1),
                                                                                    Rml::Transforms::ScaleX(target->GetOffsetWidth())}));
    }

    struct SnapResult {
        float value;
        float guide = 0;
        bool snapped = false;
    };

    void ConsiderSnap(float source, float candidate, float guide, SnapResult& result, float& bestDistance) {
        const float distance = std::abs(source - candidate);
        if (distance < bestDistance) {
            bestDistance = distance;
            result = {candidate, guide, true};
        }
    }

    SnapResult SnapAxis(float start, float size, float extent, float threshold, const auto& neighbours, bool horizontal) {
        const float limit = std::max(0.0f, extent - size);
        if (start <= threshold && start <= limit * 0.5f) return {0, 0, true};
        if (start >= limit - threshold) return {limit, extent, true};
        SnapResult result{start};
        for (const auto& other : neighbours) {
            const float a = horizontal ? other.x : other.y;
            const float b = a + (horizontal ? other.w : other.h);
            for (float edge : {a, b}) {
                ConsiderSnap(start, edge, edge, result, threshold);
                ConsiderSnap(start, edge - size, edge, result, threshold);
            }
        }
        result.value = std::clamp(result.value, 0.0f, limit);
        return result;
    }

    void PlacePanel(OverlayLayout::LayoutConfig& layout, const auto& drag, float width, float height,
                    const auto* drop, bool before) {
        auto& panels = layout.containers;
        auto panel = std::ranges::find(panels, drag.containerId, &OverlayLayout::ContainerConfig::id);
        if (panel == panels.end()) return;
        if (!drop) {
            const auto& bounds = drag.geometry;
            panel->SetPosition(bounds.x, bounds.y);
            panel->alignRight = bounds.x > 0 && bounds.x + drag.startW >= width - 0.5f;
            panel->alignBottom = bounds.y > 0 && bounds.y + drag.startH >= height - 0.5f;
            return;
        }

        auto target = std::ranges::find(panels, Attribute(drop->card, "data-container"), &OverlayLayout::ContainerConfig::id);
        if (target == panels.end() || target == panel) return;
        for (auto id : panel->widgets)
            layout.widgetVisibility.try_emplace(id, OverlayLayout::GetWidgetVisibility(layout, id));
        target->widgets.insert(before ? target->widgets.begin() : target->widgets.end(), panel->widgets.begin(), panel->widgets.end());
        target->SetPosition(drop->x, drop->y);
        target->w = 0;
        target->h = 0;
        panels.erase(panel);
    }
}

void RmlUiController::LayoutDrag::BeginPreviewDrag(Rml::Element* block, Rml::Event& event) {
    auto* map = block->Closest(".layout-map");
    if (!map || map->IsClassSet("select-only") || map->GetClientWidth() <= 0 || map->GetClientHeight() <= 0) return;
    if (UiMotion::Full(map->GetContext())) UiMotion::Finish(*map);

    m_drag = {};
    if (map->IsClassSet("game")) {
        auto* stack = block->GetParentNode();
        const auto& containers = m_owner.m_config.overlay_layout.containers;
        auto it = std::ranges::find(containers, Attribute(stack, "data-container"), &OverlayLayout::ContainerConfig::id);
        if (it == containers.end()) return;
        m_drag.containerId = it->id;
        m_drag.element = stack;
        m_drag.startX = stack->GetAttribute("data-x", it->x);
        m_drag.startY = stack->GetAttribute("data-y", it->y);
        m_drag.geometry = {m_drag.startX, m_drag.startY, stack->GetAttribute("data-width", 0.0f), stack->GetAttribute("data-height", 0.0f)};
        m_drag.startW = m_drag.geometry.w;
        m_drag.startH = m_drag.geometry.h;
        m_drag.previewCanvas = {0, 0, map->GetAttribute("data-width", 0.0f), map->GetAttribute("data-height", 0.0f)};
        m_drag.guideX = map->QuerySelector(".vertical");
        m_drag.guideY = map->QuerySelector(".horizontal");
        Rml::ElementList stacks;
        map->QuerySelectorAll(stacks, ".layout-stack");
        for (auto* other : stacks) {
            if (other == stack) continue;
            m_drag.snapRects.push_back({{other->GetAttribute("data-x", 0.0f), other->GetAttribute("data-y", 0.0f),
                                         other->GetAttribute("data-width", 0.0f), other->GetAttribute("data-height", 0.0f)},
                                        other});
        }
    } else {
        m_drag.widget = WidgetFromDom(Attribute(block, "data-card"));
        m_drag.element = block;
    }
    m_drag.kind = DragKind::LayoutPreview;
    m_drag.previewMap = map;
    m_drag.startMouseX = event.GetParameter<float>("mouse_x", 0.0f);
    m_drag.startMouseY = event.GetParameter<float>("mouse_y", 0.0f);
}

void RmlUiController::LayoutDrag::SetPreviewPosition(float x, float y) {
    const auto& canvas = m_drag.previewCanvas;
    if (x != m_drag.geometry.x) {
        m_drag.element->SetProperty(Rml::PropertyId::Left, {100.0f * (x - canvas.x) / canvas.w, Rml::Unit::PERCENT});
        m_drag.geometry.x = x;
    }
    if (y != m_drag.geometry.y) {
        m_drag.element->SetProperty(Rml::PropertyId::Top, {100.0f * (y - canvas.y) / canvas.h, Rml::Unit::PERCENT});
        m_drag.geometry.y = y;
    }
}

void RmlUiController::LayoutDrag::FollowPointer(float x, float y) {
    if (!m_drag.dragLabel) {
        m_drag.dragLabel = m_owner.Root("drag-label");
        m_owner.SetElementText(m_drag.dragLabel, DashboardLayout::GetWidgetDisplayName(m_drag.widget));
        m_drag.dragLabel->SetClass("active", true);
    }
    const float scale = SanitizedScale(m_owner.m_dpiScale) * SanitizedUiScale(m_owner.m_config.ui_scale);
    const float left = std::clamp(x - 88 * scale, 0.0f, std::max(0.0f, m_owner.m_width - 176 * scale));
    const float top = y > 48 * scale ? y - 46 * scale : y + 16 * scale;
    m_drag.dragLabel->SetProperty(Rml::PropertyId::Transform, Rml::Transform::MakeProperty({Rml::Transforms::Translate2D(left, top)}));
    m_owner.RequestRender();
}

void RmlUiController::LayoutDrag::ClearDashboardFeedback() {
    if (m_drag.dragLabel) m_drag.dragLabel->SetClass("active", false);
    if (m_drag.element) m_drag.element->SetClass("dragging", false);
    if (m_drag.previewMap) {
        m_drag.previewMap->SetClass("dragging", false);
        SetPreviewDrop(nullptr);
    } else if (m_drag.dropTarget) {
        m_drag.dropTarget->SetClass("drag-target", false);
    }
    if (m_drag.guideY) m_drag.guideY->SetClass("active", false);
    m_owner.m_systemInterface.UnlockCursor();
    m_owner.RequestRender();
}

void RmlUiController::LayoutDrag::SetPreviewDrop(Rml::Element* target, bool after) {
    if (target == m_drag.dropTarget && after == m_drag.dropAfter) return;
    const auto mark = [&](Rml::Element* element, bool below, bool active) {
        if (!element) return;
        if (element->HasAttribute("data-order")) {
            if (active && !UiMotion::Full(element->GetContext())) return;
            auto* upper = below ? element : element->GetPreviousSibling();
            auto* lower = below ? element->GetNextSibling() : element;
            if (upper && upper != m_drag.element) upper->SetClass("make-room-below", active);
            if (lower && lower != m_drag.element) lower->SetClass("make-room-above", active);
            return;
        }
        element->SetClass(element->HasAttribute("data-zone") ? "drop-empty" : below ? "drop-after"
                                                                                    : "drop-before",
                          active);
    };
    mark(m_drag.dropTarget, m_drag.dropAfter, false);
    m_drag.dropTarget = target;
    m_drag.dropAfter = after;
    mark(target, after, true);
    if (m_drag.containerId.empty()) {
        m_drag.guideY = m_owner.Root("drag-insertion");
        PlaceInsertionLine(m_drag.guideY, target && !target->HasAttribute("data-zone") ? target : nullptr, after);
    }
}

void RmlUiController::LayoutDrag::UpdatePreviewDrag(Rml::Event& event) {
    auto* map = m_drag.previewMap;
    const float x = event.GetParameter<float>("mouse_x", 0.0f);
    const float y = event.GetParameter<float>("mouse_y", 0.0f);
    const float dx = x - m_drag.startMouseX;
    const float dy = y - m_drag.startMouseY;
    if (!m_suppressPreviewClick) {
        if (dx * dx + dy * dy < 9.0f) return;
        // RmlUi can send click after mouseup, even if the stack followed the pointer.
        m_suppressPreviewClick = true;
        map->SetClass("dragging", true);
        if (m_drag.containerId.empty()) {
            m_drag.element->SetClass("landed", false);
        } else {
            for (auto* block = m_drag.element->GetFirstChild(); block; block = block->GetNextSibling())
                block->SetClass("landed", false);
        }
        m_drag.element->SetClass("dragging", true);
        m_owner.m_systemInterface.LockCursor("move");
    }

    auto* hovered = event.GetTargetElement();
    Rml::Element* stack = nullptr;
    while (hovered && hovered != map) {
        if (hovered->HasAttribute("data-zone")) stack = hovered;
        hovered = hovered->GetParentNode();
    }
    const bool inside = map->IsPointWithinElement({x, y});
    if (!m_drag.containerId.empty()) {
        const auto& canvas = m_drag.previewCanvas;
        const float sx = canvas.w / map->GetClientWidth(), sy = canvas.h / map->GetClientHeight();
        const float px = (x - map->GetAbsoluteLeft() - map->GetClientLeft()) * sx;
        const float py = (y - map->GetAbsoluteTop() - map->GetClientTop()) * sy;
        const auto* drop = inside && event.GetParameter<int>("shift_key", 0) ? OverlayTargetAt(px, py) : nullptr;
        SetPreviewDrop(drop ? drop->card : nullptr, drop && py >= drop->y + drop->h * 0.5f);

        const float snap = 5.0f * SanitizedScale(m_owner.m_dpiScale);
        const auto horizontal = SnapAxis(m_drag.startX + dx * sx, m_drag.startW, canvas.w, snap * sx, m_drag.snapRects, true);
        const auto vertical = SnapAxis(m_drag.startY + dy * sy, m_drag.startH, canvas.h, snap * sy, m_drag.snapRects, false);
        const auto guide = [&](Rml::Element* line, Rml::PropertyId axis, const SnapResult& result, float extent) {
            const bool visible = !drop && result.snapped && (dx != 0 || dy != 0);
            line->SetClass("active", visible);
            if (visible) line->SetProperty(axis, {std::min(99.0f, 100 * result.guide / extent), Rml::Unit::PERCENT});
        };
        guide(m_drag.guideX, Rml::PropertyId::Left, horizontal, canvas.w);
        guide(m_drag.guideY, Rml::PropertyId::Top, vertical, canvas.h);
        SetPreviewPosition(dx == 0 && dy == 0 ? m_drag.startX : horizontal.value, dx == 0 && dy == 0 ? m_drag.startY : vertical.value);
        return;
    }

    if (UiMotion::Full(map->GetContext()) && (dx != m_drag.geometry.x || dy != m_drag.geometry.y)) {
        m_drag.geometry.x = dx;
        m_drag.geometry.y = dy;
        m_drag.element->SetProperty(Rml::PropertyId::Transform, Rml::Transform::MakeProperty({Rml::Transforms::Translate2D(dx, dy)}));
    }
    FollowPointer(x, y);
    if (!inside || !hovered || !stack) {
        SetPreviewDrop(nullptr);
        return;
    }
    auto* target = stack->GetFirstChild();
    if (!target) {
        SetPreviewDrop(stack);
        return;
    }
    while (target->GetNextSibling() && y > target->GetAbsoluteTop() + target->GetOffsetHeight())
        target = target->GetNextSibling();
    const bool after = y > target->GetAbsoluteTop() + target->GetOffsetHeight() * 0.5f;
    // Adjacent visible cards may have disabled cards between them in the config.
    // Don't move those hidden cards or write a revision for a visual no-op.
    if (target == m_drag.element || (after ? target->GetNextSibling() : target->GetPreviousSibling()) == m_drag.element)
        SetPreviewDrop(nullptr);
    else
        SetPreviewDrop(target, after);
}

void RmlUiController::LayoutDrag::CancelPreviewDrag() {
    if (m_drag.kind == DragKind::LayoutPreview) FinishPreviewDrag(false);
}

void RmlUiController::LayoutDrag::Cancel() {
    const auto kind = m_drag.kind;
    if (kind == DragKind::None) return;
    if (kind == DragKind::LayoutPreview) {
        FinishPreviewDrag(false);
        return;
    }
    if (kind == DragKind::DashboardWidget) ClearDashboardFeedback();
    if (kind == DragKind::DashboardGraphResize && m_drag.element)
        m_drag.element->SetProperty(Rml::PropertyId::Height, {m_drag.startH * m_owner.DashboardGraphScale(), Rml::Unit::DP});
    m_drag = {};
    m_owner.m_pointerPressed = false;
    m_owner.m_systemInterface.UnlockCursor();
    if (kind == DragKind::OverlayMove || kind == DragKind::OverlayResize ||
        kind == DragKind::OverlayWidget || kind == DragKind::OverlayToolboxWidget || kind == DragKind::FloatingCard)
        m_owner.RebuildOverlay();
    m_owner.RequestRender();
}

void RmlUiController::LayoutDrag::FinishPreviewDrag(bool commit) {
    bool changed = false;
    std::optional<DashboardLayout::Zone> zone;
    int index = 0;
    const auto widget = m_drag.widget;
    if (m_suppressPreviewClick) {
        if (!m_drag.containerId.empty()) {
            m_drag.guideX->SetClass("active", false);
            m_drag.guideY->SetClass("active", false);
            if (!commit) {
                SetPreviewPosition(m_drag.startX, m_drag.startY);
            } else if (m_drag.dropTarget || m_drag.geometry.x != m_drag.startX || m_drag.geometry.y != m_drag.startY) {
                const auto drop = std::ranges::find(m_drag.snapRects, m_drag.dropTarget, &DragState::OverlayTarget::card);
                Config::Update([&](ConfigData& c) {
                    PlacePanel(c.overlay_layout, m_drag, m_drag.previewCanvas.w, m_drag.previewCanvas.h,
                               drop == m_drag.snapRects.end() ? nullptr : &*drop, !m_drag.dropAfter);
                });
                m_owner.m_config = Config::Read();
                changed = true;
            }
        } else if (commit && m_drag.dropTarget) {
            auto* target = m_drag.dropTarget;
            auto* stack = target->HasAttribute("data-zone") ? target : target->GetParentNode();
            zone = ZoneFromDom(Attribute(stack, "data-zone"));
            index = target->GetAttribute("data-order", 0) + (m_drag.dropAfter ? 1 : 0);
        }
        if ((changed || zone) && UiMotion::Full(m_drag.previewMap->GetContext())) {
            Rml::Vector2f displacement{m_drag.geometry.x, m_drag.geometry.y};
            if (!m_drag.containerId.empty()) {
                auto* map = m_drag.previewMap;
                const auto size = Rml::Vector2f(map->GetClientWidth(), map->GetClientHeight());
                const auto canvas = Rml::Vector2f(m_drag.previewCanvas.w, m_drag.previewCanvas.h);
                displacement = map->GetAbsoluteOffset(Rml::BoxArea::Padding) + displacement * size / canvas -
                               m_drag.element->GetAbsoluteOffset(Rml::BoxArea::Border);
            }
            m_owner.m_layoutMotion.Capture(m_owner.Root("settings-root"), m_drag.element, displacement);
        }
        if (m_drag.containerId.empty()) m_drag.element->RemoveProperty(Rml::PropertyId::Transform);
        ClearDashboardFeedback();
    }
    if (!commit) m_suppressPreviewClick = true;
    m_drag = {};
    m_owner.m_pointerPressed = false;
    if (zone)
        m_owner.MoveDashboardWidget(widget, *zone, index);
    else if (changed)
        m_owner.RebuildVisibleUi(false, true);
}

void RmlUiController::LayoutDrag::HandleMouseDown(Rml::Element* target, Rml::Event& event) {
    const bool left = event.GetParameter<int>("button", 0) == 0;
    if (!left) return;
    m_suppressPreviewClick = false;
    for (Rml::Element* cur = target; cur; cur = cur->GetParentNode()) {
        const std::string tag = cur->GetTagName();
        if (tag == "button" || tag == "select" || tag == "option" || tag == "selectvalue" ||
            tag == "selectarrow" || tag == "selectbox" || tag == "input" || tag == "label") {
            return;
        }
        if (cur->HasAttribute("data-setting")) return;
        const std::string curAction = Attribute(cur, "data-action");
        if (curAction == "overlay-remove-widget" || curAction == "overlay-remove-container" ||
            curAction == "player-note-open" || curAction == "player-profile-open") {
            return;
        }
    }

    auto isDragAction = [](const std::string& a) {
        return a == "preview-select" || a == "dashboard-drag" || a == "graph-resize" || a == "overlay-toolbox-drag" ||
               a == "overlay-widget-drag" || a == "settings-drag" ||
               a == "overlay-drag" || a == "overlay-resize" ||
               a == "floating-card-drag" || a == "color-field" || a == "color-hue";
    };

    Rml::Element* actionElement = target;
    std::string action = Attribute(actionElement, "data-action");
    while (!isDragAction(action) && actionElement && actionElement->GetParentNode()) {
        actionElement = actionElement->GetParentNode();
        action = Attribute(actionElement, "data-action");
    }
    if (action == "preview-select") {
        BeginPreviewDrag(actionElement, event);
    } else if (action == "graph-resize") {
        if (!m_owner.m_config.second_monitor_mode || !actionElement->GetParentNode()) return;
        auto* graph = actionElement->GetParentNode()->QuerySelector(".graph-wrap");
        if (!graph) graph = actionElement->GetParentNode()->QuerySelector(".graph-empty");
        if (!graph) return;
        const float scale = SanitizedScale(m_owner.m_dpiScale) * SanitizedUiScale(m_owner.m_config.ui_scale);
        m_drag = {};
        m_drag.kind = DragKind::DashboardGraphResize;
        m_drag.element = graph;
        m_drag.startMouseY = event.GetParameter<float>("mouse_y", 0.0f);
        m_drag.startH = DashboardLayout::GraphHeight(graph->GetOffsetHeight() / (scale * m_owner.DashboardGraphScale()));
        m_drag.geometry.h = m_drag.startH;
        m_owner.m_systemInterface.LockCursor("resize-vertical");
    } else if (action == "dashboard-drag") {
        m_drag = {};
        m_drag.kind = DragKind::DashboardWidget;
        m_drag.widget = WidgetFromDom(Attribute(actionElement, "data-widget"));
        m_drag.startMouseX = event.GetParameter<float>("mouse_x", 0.0f);
        m_drag.startMouseY = event.GetParameter<float>("mouse_y", 0.0f);
        m_drag.element = actionElement->Closest(".dashboard-widget");
    } else if (action == "overlay-toolbox-drag" || action == "overlay-widget-drag") {
        m_drag = {};
        m_drag.kind = action == "overlay-toolbox-drag" ? DragKind::OverlayToolboxWidget : DragKind::OverlayWidget;
        m_drag.widget = WidgetFromDom(Attribute(actionElement, "data-widget"));
        m_drag.sourceContainerId = Attribute(actionElement, "data-container");
        m_drag.startMouseX = event.GetParameter<float>("mouse_x", 0.0f);
        m_drag.startMouseY = event.GetParameter<float>("mouse_y", 0.0f);
        m_drag.element = actionElement->Closest(".overlay-card");
        CollectOverlayTargets(m_drag.element);
        m_owner.m_systemInterface.LockCursor("move");
    } else if (action == "settings-drag") {
        auto* window = actionElement->GetParentNode();
        m_owner.m_settingsPositioned = true;
        m_drag = {};
        m_drag.kind = DragKind::SettingsMove;
        m_drag.startMouseX = event.GetParameter<float>("mouse_x", 0.0f);
        m_drag.startMouseY = event.GetParameter<float>("mouse_y", 0.0f);
        m_drag.startX = m_owner.m_settingsX;
        m_drag.startY = m_owner.m_settingsY;
        m_drag.startW = window->GetOffsetWidth();
        m_drag.startH = window->GetOffsetHeight();
        m_drag.element = window;
        m_owner.m_systemInterface.LockCursor("move");
    } else if (action == "overlay-drag" || action == "overlay-resize") {
        const std::string id = Attribute(actionElement, "data-container");
        auto it = std::find_if(m_owner.m_config.overlay_layout.containers.begin(), m_owner.m_config.overlay_layout.containers.end(), [&](const auto& c) { return c.id == id; });
        if (it == m_owner.m_config.overlay_layout.containers.end()) return;
        m_drag = {};
        m_drag.kind = action == "overlay-drag" ? DragKind::OverlayMove : DragKind::OverlayResize;
        m_drag.containerId = id;
        m_drag.startMouseX = event.GetParameter<float>("mouse_x", 0.0f);
        m_drag.startMouseY = event.GetParameter<float>("mouse_y", 0.0f);
        m_drag.allowDock = m_owner.m_state && m_owner.m_state->ui.dashboardLayoutEditMode;
        auto* card = action == "overlay-drag" ? actionElement : actionElement->Closest(".overlay-card");
        m_drag.element = card;
        m_drag.startX = card->GetAbsoluteLeft();
        m_drag.startY = card->GetAbsoluteTop();
        m_drag.startW = card->GetOffsetWidth();
        m_drag.startH = card->GetOffsetHeight();
        m_drag.geometry = {m_drag.startX, m_drag.startY, it->w, it->h};
        m_drag.guideX = m_owner.m_document->GetElementById("overlay-snap-x");
        m_drag.guideY = m_owner.m_document->GetElementById("overlay-snap-y");
        CollectOverlayTargets(card);
        m_owner.m_systemInterface.LockCursor(action == "overlay-resize" ? "resize" : "move");
    } else if (action == "floating-card-drag") {
        const std::string card = Attribute(actionElement, "data-card");
        if (card.empty()) return;
        m_drag = {};
        m_drag.kind = DragKind::FloatingCard;
        m_drag.floatingPositions = {m_owner.m_config.session_view_x, m_owner.m_config.session_view_y,
                                    m_owner.m_config.match_summary_x, m_owner.m_config.match_summary_y};
        m_drag.containerId = card;
        m_drag.startMouseX = event.GetParameter<float>("mouse_x", 0.0f);
        m_drag.startMouseY = event.GetParameter<float>("mouse_y", 0.0f);
        // Centered cards have no stored position yet, so seed the drag from where
        // the card is actually drawn.
        m_drag.startX = actionElement->GetAbsoluteLeft();
        m_drag.startY = actionElement->GetAbsoluteTop();
        m_drag.startW = actionElement->GetOffsetWidth();
        m_drag.startH = actionElement->GetOffsetHeight();
        m_drag.element = actionElement;
        m_owner.m_systemInterface.LockCursor("move");
    } else if (action == "color-field" || action == "color-hue") {
        m_drag = {};
        m_drag.kind = action == "color-field" ? DragKind::ColorField : DragKind::ColorHue;
        m_owner.m_themeEditor.m_colorPickDirty = false;
        // Capture the picker rect once so pointer math stays stable while only
        // the existing marker/preview controls are updated during the drag.
        m_drag.startX = actionElement->GetAbsoluteLeft();
        m_drag.startY = actionElement->GetAbsoluteTop();
        m_drag.startW = std::max(actionElement->GetClientWidth(), 1.0f);
        m_drag.startH = std::max(actionElement->GetClientHeight(), 1.0f);
        m_owner.m_systemInterface.LockCursor("cross");
        m_owner.m_themeEditor.ApplyColorPick(event.GetParameter<float>("mouse_x", 0.0f), event.GetParameter<float>("mouse_y", 0.0f));
    }
}

void RmlUiController::LayoutDrag::HandleMouseMove(Rml::Event& event) {
    m_owner.m_lastPointerX = static_cast<int>(std::lround(event.GetParameter<float>("mouse_x", 0.0f)));
    m_owner.m_lastPointerY = static_cast<int>(std::lround(event.GetParameter<float>("mouse_y", 0.0f)));
    m_owner.m_hasPointerPosition = true;
    if (m_drag.kind == DragKind::LayoutPreview) {
        UpdatePreviewDrag(event);
        return;
    }
    if (m_drag.kind == DragKind::DashboardGraphResize) {
        const float scale = SanitizedScale(m_owner.m_dpiScale) * SanitizedUiScale(m_owner.m_config.ui_scale);
        const float dy = event.GetParameter<float>("mouse_y", 0.0f) - m_drag.startMouseY;
        const float graphScale = m_owner.DashboardGraphScale();
        m_drag.geometry.h = DashboardLayout::GraphHeight(std::max(1.0f, m_drag.startH + dy / (scale * graphScale)));
        m_drag.element->SetProperty(Rml::PropertyId::Height, {m_drag.geometry.h * graphScale, Rml::Unit::DP});
        m_owner.RequestRender();
        return;
    }
    if (m_drag.kind == DragKind::SettingsMove) {
        const float mouseX = event.GetParameter<float>("mouse_x", 0.0f);
        const float mouseY = event.GetParameter<float>("mouse_y", 0.0f);
        const float dx = mouseX - m_drag.startMouseX;
        const float dy = mouseY - m_drag.startMouseY;
        m_owner.m_settingsX = std::clamp(m_drag.startX + dx, 0.0f, std::max(0.0f, static_cast<float>(m_owner.m_width) - m_drag.startW));
        m_owner.m_settingsY = std::clamp(m_drag.startY + dy, 0.0f, std::max(0.0f, static_cast<float>(m_owner.m_height) - m_drag.startH));

        if (m_drag.element) {
            const float rmlScale = SanitizedScale(m_owner.m_dpiScale) * SanitizedUiScale(m_owner.m_config.ui_scale);
            m_drag.element->SetProperty("left", std::to_string(m_owner.m_settingsX / std::max(rmlScale, 0.01f)) + "dp");
            m_drag.element->SetProperty("top", std::to_string(m_owner.m_settingsY / std::max(rmlScale, 0.01f)) + "dp");
        }
        return;
    }
    if (m_drag.kind == DragKind::ColorField || m_drag.kind == DragKind::ColorHue) {
        m_owner.m_themeEditor.ApplyColorPick(event.GetParameter<float>("mouse_x", 0.0f), event.GetParameter<float>("mouse_y", 0.0f));
        return;
    }
    if (m_drag.kind == DragKind::FloatingCard) {
        const float rmlScale = SanitizedScale(m_owner.m_dpiScale) * SanitizedUiScale(m_owner.m_config.ui_scale);
        const float dx = event.GetParameter<float>("mouse_x", 0.0f) - m_drag.startMouseX;
        const float dy = event.GetParameter<float>("mouse_y", 0.0f) - m_drag.startMouseY;
        const float x = std::clamp(m_drag.startX + dx, 0.0f, std::max(0.0f, static_cast<float>(m_owner.m_width) - m_drag.startW));
        const float y = std::clamp(m_drag.startY + dy, 0.0f, std::max(0.0f, static_cast<float>(m_owner.m_height) - m_drag.startH));
        if (m_drag.containerId == "session-view") {
            m_drag.floatingPositions.sessionX = x;
            m_drag.floatingPositions.sessionY = y;
        } else {
            m_drag.floatingPositions.summaryX = x;
            m_drag.floatingPositions.summaryY = y;
        }
        if (m_drag.element) {
            m_drag.element->SetProperty("left", std::to_string(x / std::max(rmlScale, 0.01f)) + "dp");
            m_drag.element->SetProperty("top", std::to_string(y / std::max(rmlScale, 0.01f)) + "dp");
            m_drag.element->SetProperty("margin-left", "0");
        }
        return;
    }
    if (m_drag.kind == DragKind::DashboardWidget) {
        const float mouseX = event.GetParameter<float>("mouse_x", 0.0f);
        const float mouseY = event.GetParameter<float>("mouse_y", 0.0f);
        if (!m_drag.moved) {
            const float dx = mouseX - m_drag.startMouseX, dy = mouseY - m_drag.startMouseY;
            if (dx * dx + dy * dy < 9.0f) return;
            m_drag.moved = true;
            m_drag.element->SetClass("dragging", true);
            m_owner.m_systemInterface.LockCursor("move");
        }
        FollowPointer(mouseX, mouseY);
        if (auto* root = m_owner.Root("dashboard-root")) {
            Rml::Element* hovered = event.GetTargetElement();
            Rml::Element* targetSlot = nullptr;
            while (hovered && hovered != root) {
                if (hovered->HasAttribute("data-drop-index")) {
                    targetSlot = hovered;
                    break;
                }
                if (hovered->HasAttribute("data-widget") && hovered->HasAttribute("data-order")) {
                    targetSlot = hovered;
                    break;
                }
                hovered = hovered->GetParentNode();
            }
            if (targetSlot == m_drag.element) targetSlot = nullptr;
            const bool after = targetSlot && mouseY > targetSlot->GetAbsoluteTop() + targetSlot->GetOffsetHeight() * 0.5f;
            if (targetSlot != m_drag.dropTarget || m_drag.dropAfter != after) {
                if (m_drag.dropTarget) m_drag.dropTarget->SetClass("drag-target", false);
                m_drag.dropTarget = targetSlot;
                m_drag.dropAfter = after;
                m_drag.guideY = m_owner.Root("drag-insertion");
                const bool onCard = targetSlot && targetSlot->HasAttribute("data-order");
                PlaceInsertionLine(m_drag.guideY, onCard ? targetSlot : nullptr, after);
                if (targetSlot && !onCard) targetSlot->SetClass("drag-target", true);
            }
        }
        return;
    }
    const bool widget = m_drag.kind == DragKind::OverlayWidget || m_drag.kind == DragKind::OverlayToolboxWidget;
    if (!widget && m_drag.kind != DragKind::OverlayMove && m_drag.kind != DragKind::OverlayResize) return;
    const float dpi = SanitizedScale(m_owner.m_dpiScale);
    const float rmlScale = dpi * SanitizedUiScale(m_owner.m_config.ui_scale);
    const float mouseX = event.GetParameter<float>("mouse_x", 0.0f);
    const float mouseY = event.GetParameter<float>("mouse_y", 0.0f);
    const float dx = mouseX - m_drag.startMouseX;
    const float dy = mouseY - m_drag.startMouseY;
    if (!m_drag.moved && dx * dx + dy * dy < 9.0f) return;
    m_drag.moved = true;
    if (widget) {
        UpdateOverlayDockHover(mouseX, mouseY);
        return;
    }
    const float screenWidth = static_cast<float>(m_owner.m_width);
    const float screenHeight = static_cast<float>(m_owner.m_height);
    const float snap = 12.0f * dpi;

    auto it = std::find_if(m_owner.m_config.overlay_layout.containers.begin(), m_owner.m_config.overlay_layout.containers.end(), [&](const auto& c) { return c.id == m_drag.containerId; });
    if (it == m_owner.m_config.overlay_layout.containers.end()) return;

    SnapResult xSnap{}, ySnap{};
    if (m_drag.kind == DragKind::OverlayMove) {
        xSnap = SnapAxis(m_drag.startX + dx, m_drag.startW, screenWidth, snap, m_drag.snapRects, true);
        ySnap = SnapAxis(m_drag.startY + dy, m_drag.startH, screenHeight, snap, m_drag.snapRects, false);
        m_drag.geometry.x = xSnap.value;
        m_drag.geometry.y = ySnap.value;
    } else {
        const auto [minWidth, minHeight] = OverlayContainerMinSize(*it, dpi, &m_owner.m_config);
        float newWidth = std::max(minWidth, m_drag.startW + dx);
        float newHeight = std::max(minHeight, m_drag.startH + dy);
        for (const auto& other : m_drag.snapRects) {
            if (std::abs(newWidth - other.w) < snap) {
                newWidth = other.w;
                xSnap = {m_drag.geometry.x + newWidth, m_drag.geometry.x + newWidth, true};
            }
            if (std::abs(newHeight - other.h) < snap) {
                newHeight = other.h;
                ySnap = {m_drag.geometry.y + newHeight, m_drag.geometry.y + newHeight, true};
            }
        }

        const float right = m_drag.geometry.x + newWidth;
        const float bottom = m_drag.geometry.y + newHeight;
        SnapResult rightSnap{right, 0.0f, false};
        SnapResult bottomSnap{bottom, 0.0f, false};
        float bestRight = snap;
        float bestBottom = snap;
        ConsiderSnap(right, screenWidth, screenWidth, rightSnap, bestRight);
        ConsiderSnap(bottom, screenHeight, screenHeight, bottomSnap, bestBottom);
        for (const auto& other : m_drag.snapRects) {
            ConsiderSnap(right, other.x, other.x, rightSnap, bestRight);
            ConsiderSnap(right, other.x + other.w, other.x + other.w, rightSnap, bestRight);
            ConsiderSnap(bottom, other.y, other.y, bottomSnap, bestBottom);
            ConsiderSnap(bottom, other.y + other.h, other.y + other.h, bottomSnap, bestBottom);
        }
        if (rightSnap.snapped) xSnap = rightSnap;
        if (bottomSnap.snapped) ySnap = bottomSnap;
        const float snappedRight = rightSnap.snapped ? rightSnap.value : right;
        const float snappedBottom = bottomSnap.snapped ? bottomSnap.value : bottom;
        // Every value above is in rendered screen pixels; stored geometry is
        // design pixels at 100% text size, so divide the scale back out.
        const float uiScale = SanitizedUiScale(m_owner.m_config.ui_scale);
        m_drag.geometry.w = std::clamp(snappedRight - m_drag.geometry.x, minWidth, std::max(minWidth, screenWidth - m_drag.geometry.x)) / uiScale;
        m_drag.geometry.h = std::clamp(snappedBottom - m_drag.geometry.y, minHeight, std::max(minHeight, screenHeight - m_drag.geometry.y)) / uiScale;
    }

    const auto toDp = [rmlScale](float pixels) { return pixels / std::max(rmlScale, 0.5f); };
    if (m_drag.element) {
        m_drag.element->SetProperty("left", std::to_string(toDp(m_drag.geometry.x)) + "dp");
        m_drag.element->SetProperty("bottom", "auto");
        m_drag.element->SetProperty("top", std::to_string(toDp(m_drag.geometry.y)) + "dp");
        if (m_drag.kind == DragKind::OverlayResize) {
            const auto [minWidth, minHeight] = OverlayContainerMinSize(*it, dpi, &m_owner.m_config);
            const float uiScale = SanitizedUiScale(m_owner.m_config.ui_scale);
            const float resolvedWidth = std::max(m_drag.geometry.w * uiScale, minWidth);
            const float resolvedHeight = std::max(m_drag.geometry.h * uiScale, minHeight);
            m_drag.element->SetProperty("width", std::to_string(toDp(resolvedWidth)) + "dp");
            m_drag.element->SetProperty("min-height", std::to_string(toDp(resolvedHeight)) + "dp");
        }
    }
    if (m_drag.guideX) {
        m_drag.guideX->SetProperty("display", xSnap.snapped ? "block" : "none");
        if (xSnap.snapped) m_drag.guideX->SetProperty("left", std::to_string(std::min(toDp(xSnap.guide), toDp(screenWidth) - 2)) + "dp");
    }
    if (m_drag.guideY) {
        m_drag.guideY->SetProperty("display", ySnap.snapped ? "block" : "none");
        if (ySnap.snapped) m_drag.guideY->SetProperty("top", std::to_string(std::min(toDp(ySnap.guide), toDp(screenHeight) - 2)) + "dp");
    }
    if (m_drag.kind == DragKind::OverlayMove && m_drag.allowDock) {
        const bool docking = event.GetParameter<int>("shift_key", 0) != 0;
        if (docking || m_drag.dockTarget) UpdateOverlayDockHover(docking ? mouseX : -1, mouseY);
    }
}

void RmlUiController::LayoutDrag::CollectOverlayTargets(Rml::Element* source) {
    m_drag.dockGuide = m_owner.m_document->GetElementById("overlay-dock-indicator");
    Rml::ElementList cards;
    m_owner.Root("overlay-root")->QuerySelectorAll(cards, ".overlay-card");
    m_drag.snapRects.reserve(cards.size());
    for (auto* card : cards) {
        if (card == source || !card->IsVisible(true)) continue;
        m_drag.snapRects.push_back({{card->GetAbsoluteLeft(), card->GetAbsoluteTop(), card->GetOffsetWidth(), card->GetOffsetHeight()}, card});
    }
}

const RmlUiController::DragState::OverlayTarget* RmlUiController::LayoutDrag::OverlayTargetAt(float x, float y) const {
    for (auto it = m_drag.snapRects.rbegin(); it != m_drag.snapRects.rend(); ++it)
        if (x >= it->x && x < it->x + it->w && y >= it->y && y < it->y + it->h) return &*it;
    return nullptr;
}

void RmlUiController::LayoutDrag::UpdateOverlayDockHover(float mouseX, float mouseY) {
    const float dpi = SanitizedScale(m_owner.m_dpiScale);
    const float rmlScale = dpi * SanitizedUiScale(m_owner.m_config.ui_scale);
    const auto toDp = [rmlScale](float pixels) { return pixels / std::max(rmlScale, 0.5f); };
    const auto* target = OverlayTargetAt(mouseX, mouseY);
    auto* hoverElem = target ? target->card : nullptr;
    if (m_drag.dockTarget && m_drag.dockTarget != hoverElem) {
        m_drag.dockTarget->SetClass("dock-hover-target", false);
    }
    m_drag.dockTarget = hoverElem;
    if (hoverElem) {
        hoverElem->SetClass("dock-hover-target", true);
    }
    if (m_drag.dockGuide) {
        if (hoverElem) {
            m_drag.dockGuide->SetProperty("display", "block");
            const bool above = mouseY < target->y + target->h * 0.25f;
            m_drag.dockGuide->SetProperty("left", std::to_string(toDp(target->x)) + "dp");
            m_drag.dockGuide->SetProperty("top", std::to_string(toDp(above ? target->y : target->y + target->h - 4.0f * rmlScale)) + "dp");
            m_drag.dockGuide->SetProperty("width", std::to_string(toDp(target->w)) + "dp");
        } else {
            m_drag.dockGuide->SetProperty("display", "none");
        }
    }
}

void RmlUiController::LayoutDrag::HandleMouseUp(Rml::Event& event) {
    if (event.GetParameter<int>("button", 0) != 0) return;
    if (m_drag.kind == DragKind::LayoutPreview) {
        UpdatePreviewDrag(event);
        FinishPreviewDrag(true);
        return;
    }
    if (m_drag.kind == DragKind::DashboardWidget) {
        HandleMouseMove(event);
        const auto widget = m_drag.widget;
        auto* target = m_drag.dropTarget;
        ClearDashboardFeedback();
        const bool after = m_drag.dropAfter;
        m_drag = {};
        m_owner.m_pointerPressed = false;
        if (target) {
            const int index = target->HasAttribute("data-drop-index") ? target->GetAttribute("data-drop-index", 0)
                                                                      : target->GetAttribute("data-order", 0) + (after ? 1 : 0);
            m_owner.MoveDashboardWidget(widget, ZoneFromDom(Attribute(target, "data-zone")), index);
        }
        return;
    }
    m_owner.m_systemInterface.UnlockCursor();
    const float mouseX = event.GetParameter<float>("mouse_x", 0.0f);
    const float mouseY = event.GetParameter<float>("mouse_y", 0.0f);
    if (m_drag.guideX) m_drag.guideX->SetProperty("display", "none");
    if (m_drag.guideY) m_drag.guideY->SetProperty("display", "none");
    if (m_drag.dockTarget) {
        m_drag.dockTarget->SetClass("dock-hover-target", false);
        m_drag.dockTarget = nullptr;
    }
    if (m_drag.dockGuide) {
        m_drag.dockGuide->SetProperty("display", "none");
        m_drag.dockGuide = nullptr;
    }

    if (!m_drag.moved && (m_drag.kind == DragKind::OverlayMove || m_drag.kind == DragKind::OverlayResize ||
                          m_drag.kind == DragKind::OverlayToolboxWidget || m_drag.kind == DragKind::OverlayWidget)) {
        m_drag = {};
        m_owner.m_pointerPressed = false;
        return;
    }

    // Component sliders do not use our DragState, but they share the same
    // staged color model. Commit them once when the pointer is released.
    if (m_owner.m_themeEditor.m_colorPickDirty && m_drag.kind != DragKind::ColorField && m_drag.kind != DragKind::ColorHue)
        m_owner.m_themeEditor.CommitColorPick();

    if (m_drag.kind == DragKind::SettingsMove) {
        // Position is intentionally session-local; reopening Settings keeps the
        // user's last placement without changing the existing config format.
    } else if (m_drag.kind == DragKind::ColorField || m_drag.kind == DragKind::ColorHue) {
        m_owner.m_themeEditor.CommitColorPick();
    } else if (m_drag.kind == DragKind::FloatingCard) {
        const auto positions = m_drag.floatingPositions;
        Config::Update([=](ConfigData& c) {
            c.session_view_x = positions.sessionX;
            c.session_view_y = positions.sessionY;
            c.match_summary_x = positions.summaryX;
            c.match_summary_y = positions.summaryY;
        });
        m_owner.m_config = Config::Read();
        m_owner.RebuildOverlay();
    } else if (m_drag.kind == DragKind::DashboardGraphResize) {
        const float height = m_drag.geometry.h;
        if (height != m_drag.startH) {
            Config::Update([height](ConfigData& c) {
                DashboardLayout::Sanitize(c.dashboard_layout);
                for (auto& widget : c.dashboard_layout.widgets) {
                    if (widget.id == DashboardLayout::WidgetId::MmrGraph) {
                        widget.height = height;
                        break;
                    }
                }
            });
            m_owner.m_config = Config::Read();
            m_owner.RebuildDashboard();
        }
    } else if (m_drag.kind == DragKind::OverlayToolboxWidget || m_drag.kind == DragKind::OverlayWidget) {
        const bool fromToolbox = m_drag.kind == DragKind::OverlayToolboxWidget;
        const std::string sourceId = m_drag.sourceContainerId;
        const auto* drop = OverlayTargetAt(mouseX, mouseY);
        const std::string targetId = drop ? Attribute(drop->card, "data-container") : "";
        const bool insertAtTop = drop && mouseY < drop->y + drop->h * 0.25f;
        if (!drop && m_drag.element && m_drag.element->IsPointWithinElement({mouseX, mouseY})) {
            m_drag = {};
            m_owner.m_pointerPressed = false;
            return;
        }

        const auto widget = m_drag.widget;
        Config::Update([&](ConfigData& c) {
            auto& containers = c.overlay_layout.containers;
            if (fromToolbox) {
                for (const auto& container : containers) {
                    if (std::find(container.widgets.begin(), container.widgets.end(), widget) != container.widgets.end()) return;
                }
            } else {
                bool removed = false;
                for (auto it = containers.begin(); it != containers.end(); ++it) {
                    if (it->id != sourceId) continue;
                    const auto widgetIt = std::find(it->widgets.begin(), it->widgets.end(), widget);
                    if (widgetIt != it->widgets.end()) {
                        c.overlay_layout.widgetVisibility.try_emplace(widget, OverlayLayout::GetWidgetVisibility(c.overlay_layout, widget));
                        it->SetPosition(m_drag.element->GetAbsoluteLeft(), m_drag.element->GetAbsoluteTop());
                        it->widgets.erase(widgetIt);
                        removed = true;
                    }
                    if (it->widgets.empty()) containers.erase(it);
                    break;
                }
                if (!removed) return;
            }

            if (drop) {
                for (auto& target : containers) {
                    if (target.id != targetId) continue;
                    target.SetPosition(drop->x, drop->y);
                    if (insertAtTop)
                        target.widgets.insert(target.widgets.begin(), widget);
                    else
                        target.widgets.push_back(widget);
                    target.w = 0.0f;
                    target.h = 0.0f;
                    if (fromToolbox) WidgetSettings::SetEnabled(c, widget, false, true, 0, 0);
                    OverlayLayout::Sanitize(c.overlay_layout);
                    return;
                }
            }
            OverlayLayout::ContainerConfig detached;
            detached.id = "container_" + std::to_string(GetTickCount64()) + "_" + std::to_string(static_cast<int>(widget));
            const float inset = 24.0f * SanitizedScale(m_owner.m_dpiScale);
            detached.SetPosition(std::max(0.0f, mouseX - inset), std::max(0.0f, mouseY - inset));
            const auto [width, height] = OverlayWidgetDefaultSize(widget, m_owner.m_dpiScale);
            detached.w = width;
            detached.h = height;
            detached.widgets = {widget};
            containers.push_back(std::move(detached));
            if (fromToolbox) WidgetSettings::SetEnabled(c, widget, false, true, 0, 0);
            OverlayLayout::Sanitize(c.overlay_layout);
        });
        m_owner.m_config = Config::Read();
        m_owner.RebuildOverlay();
    } else if (m_drag.kind == DragKind::OverlayMove || m_drag.kind == DragKind::OverlayResize) {
        const bool moving = m_drag.kind == DragKind::OverlayMove;
        const bool docking = moving && m_drag.allowDock && event.GetParameter<int>("shift_key", 0);
        const auto* drop = docking ? OverlayTargetAt(mouseX, mouseY) : nullptr;
        Config::Update([&](ConfigData& c) {
            if (moving) {
                PlacePanel(c.overlay_layout, m_drag, static_cast<float>(m_owner.m_width), static_cast<float>(m_owner.m_height),
                           drop, drop && mouseY < drop->y + drop->h * 0.25f);
            } else {
                for (auto& container : c.overlay_layout.containers) {
                    if (container.id != m_drag.containerId) continue;
                    const float scale = SanitizedUiScale(c.ui_scale);
                    container.SetPosition(m_drag.geometry.x, m_drag.geometry.y);
                    container.w = m_drag.geometry.w;
                    container.h = m_drag.geometry.h;
                    container.alignRight = container.x + container.w * scale >= m_owner.m_width - 0.5f;
                    container.alignBottom = container.y + container.h * scale >= m_owner.m_height - 0.5f;
                    break;
                }
            }
        });
        m_owner.m_config = Config::Read();
        m_owner.RebuildOverlay();
    }
    m_drag = {};
    m_owner.m_pointerPressed = false;
}
