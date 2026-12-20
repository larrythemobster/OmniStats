#include "ui/rml/RmlUiPch.hpp"
#include "ui/rml/controller/RmlUiController.hpp"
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

using namespace RmlUiDetail;

void RmlUiController::LayoutDrag::BeginPreviewDrag(Rml::Element* block, Rml::Event& event) {
    auto* map = block->Closest(".layout-map");
    if (!map || map->GetClientWidth() <= 0 || map->GetClientHeight() <= 0) return;

    m_drag = {};
    if (map->IsClassSet("game")) {
        auto* stack = block->GetParentNode();
        const auto& containers = m_owner.m_config.overlay_layout.containers;
        auto it = std::ranges::find(containers, Attribute(stack, "data-container"), &OverlayLayout::ContainerConfig::id);
        if (it == containers.end()) return;
        m_drag.containerId = it->id;
        m_drag.element = stack;
        m_drag.startX = it->x;
        m_drag.startY = it->y;
        m_drag.geometry = {it->x, it->y, stack->GetAttribute("data-width", 0.0f), stack->GetAttribute("data-height", 0.0f)};
        // The map also fits saved stacks beyond the current viewport. Its two
        // axes scale independently, and the rendered stack size already includes DPI.
        m_drag.previewCanvas = {map->GetAttribute("data-left", 0.0f), map->GetAttribute("data-top", 0.0f),
                                map->GetAttribute("data-width", 0.0f), map->GetAttribute("data-height", 0.0f)};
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

void RmlUiController::LayoutDrag::SetPreviewDrop(Rml::Element* target, bool after) {
    if (target == m_drag.dropTarget && after == m_drag.dropAfter) return;
    const auto mark = [](Rml::Element* element, bool below, bool active) {
        if (!element) return;
        element->SetClass(element->HasAttribute("data-zone") ? "drop-empty" : below ? "drop-after"
                                                                                    : "drop-before",
                          active);
    };
    mark(m_drag.dropTarget, m_drag.dropAfter, false);
    m_drag.dropTarget = target;
    m_drag.dropAfter = after;
    mark(target, after, true);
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
        m_drag.element->SetClass("dragging", true);
        m_owner.m_systemInterface.LockCursor("move");
    }

    auto* hovered = event.GetTargetElement();
    Rml::Element* stack = nullptr;
    while (hovered && hovered != map) {
        if (hovered->HasAttribute("data-zone")) stack = hovered;
        hovered = hovered->GetParentNode();
    }
    const bool inside = hovered && map->IsPointWithinElement({x, y});
    if (!m_drag.containerId.empty()) {
        if (!inside || (dx == 0 && dy == 0)) {
            SetPreviewPosition(m_drag.startX, m_drag.startY);
            return;
        }
        const float maxX = std::max(0.0f, m_owner.m_width - m_drag.geometry.w);
        const float maxY = std::max(0.0f, m_owner.m_height - m_drag.geometry.h);
        SetPreviewPosition(std::clamp(m_drag.startX + dx * m_drag.previewCanvas.w / map->GetClientWidth(), 0.0f, maxX),
                           std::clamp(m_drag.startY + dy * m_drag.previewCanvas.h / map->GetClientHeight(), 0.0f, maxY));
        return;
    }

    if (!inside || !stack) {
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

void RmlUiController::LayoutDrag::FinishPreviewDrag(bool commit) {
    bool changed = false;
    if (m_suppressPreviewClick) {
        m_drag.previewMap->SetClass("dragging", false);
        m_drag.element->SetClass("dragging", false);
        m_owner.m_systemInterface.UnlockCursor();
        if (!m_drag.containerId.empty()) {
            if (!commit) {
                SetPreviewPosition(m_drag.startX, m_drag.startY);
            } else if (m_drag.geometry.x != m_drag.startX || m_drag.geometry.y != m_drag.startY) {
                Config::Update([&](ConfigData& c) {
                    auto& containers = c.overlay_layout.containers;
                    auto it = std::ranges::find(containers, m_drag.containerId, &OverlayLayout::ContainerConfig::id);
                    if (it == containers.end()) return;
                    it->x = m_drag.geometry.x;
                    it->y = m_drag.geometry.y;
                });
                m_owner.m_config = Config::Read();
                changed = true;
            }
        } else if (auto* target = m_drag.dropTarget) {
            if (commit) {
                auto* stack = target->HasAttribute("data-zone") ? target : target->GetParentNode();
                const int index = target->GetAttribute("data-order", 0) + (m_drag.dropAfter ? 1 : 0);
                m_owner.MoveDashboardWidget(m_drag.widget, ZoneFromDom(Attribute(stack, "data-zone")), index);
                changed = true;
            }
            SetPreviewDrop(nullptr);
        }
        m_owner.RequestRender();
    }
    if (!commit) m_suppressPreviewClick = true;
    m_drag = {};
    m_owner.m_pointerPressed = false;
    if (changed) m_owner.RebuildVisibleUi(false, true);
}

void RmlUiController::LayoutDrag::HandleMouseDown(Rml::Element* target, Rml::Event& event) {
    const bool left = event.GetParameter<int>("button", 0) == 0;
    if (left)
        m_suppressPreviewClick = false;
    else if (m_drag.kind == DragKind::LayoutPreview)
        return;
    for (Rml::Element* cur = target; cur; cur = cur->GetParentNode()) {
        const std::string tag = cur->GetTagName();
        if (tag == "button" || tag == "select" || tag == "option" || tag == "selectvalue" ||
            tag == "selectarrow" || tag == "selectbox" || tag == "input" || tag == "label") {
            return;
        }
        if (cur->HasAttribute("data-setting")) return;
        const std::string curAction = Attribute(cur, "data-action");
        if (curAction == "overlay-remove-widget" || curAction == "overlay-remove-container" ||
            curAction == "player-note-open" || curAction == "open-player-tracker") {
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
        if (left) BeginPreviewDrag(actionElement, event);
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
        m_drag.startH = DashboardLayout::GraphHeight(graph->GetOffsetHeight() / scale);
        m_drag.geometry.h = m_drag.startH;
        m_owner.m_systemInterface.LockCursor("resize-vertical");
    } else if (action == "dashboard-drag") {
        m_drag = {};
        m_drag.kind = DragKind::DashboardWidget;
        m_drag.widget = WidgetFromDom(Attribute(actionElement, "data-widget"));
        m_drag.startMouseX = event.GetParameter<float>("mouse_x", 0.0f);
        m_drag.startMouseY = event.GetParameter<float>("mouse_y", 0.0f);
        if (auto* root = m_owner.Root("dashboard-root")) {
            const std::string draggedDomId = WidgetDomId(m_drag.widget);
            m_drag.element = root->QuerySelector(("[data-widget='" + draggedDomId + "']").c_str());
            if (m_drag.element) m_drag.element->SetClass("dragging", true);
        }
        m_owner.m_systemInterface.LockCursor("move");
    } else if (action == "overlay-toolbox-drag") {
        m_drag = {};
        m_drag.kind = DragKind::OverlayToolboxWidget;
        m_drag.widget = WidgetFromDom(Attribute(actionElement, "data-widget"));
        m_drag.startMouseX = event.GetParameter<float>("mouse_x", 0.0f);
        m_drag.startMouseY = event.GetParameter<float>("mouse_y", 0.0f);
        m_owner.m_systemInterface.LockCursor("move");
    } else if (action == "overlay-widget-drag") {
        m_drag = {};
        m_drag.kind = DragKind::OverlayWidget;
        m_drag.widget = WidgetFromDom(Attribute(actionElement, "data-widget"));
        m_drag.sourceContainerId = Attribute(actionElement, "data-container");
        m_drag.startMouseX = event.GetParameter<float>("mouse_x", 0.0f);
        m_drag.startMouseY = event.GetParameter<float>("mouse_y", 0.0f);
        m_drag.dockGuide = m_owner.m_document ? m_owner.m_document->GetElementById("overlay-dock-indicator") : nullptr;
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
        m_drag.startX = it->x;
        m_drag.startY = it->y;
        m_drag.geometry = {it->x, it->y, it->w, it->h};
        m_drag.allowDock = m_owner.m_state && m_owner.m_state->ui.dashboardLayoutEditMode;
        const auto [resolvedWidth, resolvedHeight] = OverlayContainerSize(*it, m_owner.m_dpiScale, &m_owner.m_config);
        m_drag.startW = resolvedWidth;
        m_drag.startH = resolvedHeight;
        if (auto* root = m_owner.Root("overlay-root")) {
            // The overlay DOM is deliberately held stable for the duration of a
            // drag, so these pointers remain valid until mouse-up. Resolve them
            // once instead of running selectors for every WM_MOUSEMOVE.
            m_drag.element = root->QuerySelector(("[data-container='" + id + "']").c_str());
            m_drag.guideX = m_owner.m_document ? m_owner.m_document->GetElementById("overlay-snap-x") : nullptr;
            m_drag.guideY = m_owner.m_document ? m_owner.m_document->GetElementById("overlay-snap-y") : nullptr;
            m_drag.dockGuide = m_owner.m_document ? m_owner.m_document->GetElementById("overlay-dock-indicator") : nullptr;
            m_drag.dockTarget = nullptr;
            if (m_drag.element) {
                // Outside edit mode a container auto-fits its visible widgets, so
                // use its actual rendered bounds instead of the saved/default size.
                const float renderedWidth = m_drag.element->GetOffsetWidth();
                const float renderedHeight = m_drag.element->GetOffsetHeight();
                if (renderedWidth > 1.0f) m_drag.startW = renderedWidth;
                if (renderedHeight > 1.0f) m_drag.startH = renderedHeight;
            }

            m_drag.snapRects.reserve(m_owner.m_config.overlay_layout.containers.size());
            for (const auto& other : m_owner.m_config.overlay_layout.containers) {
                if (other.id == id) continue;
                auto [ow, oh] = OverlayContainerSize(other, m_owner.m_dpiScale, &m_owner.m_config);
                if (auto* element = root->QuerySelector(("[data-container='" + other.id + "']").c_str()); element && element->IsVisible()) {
                    if (element->GetOffsetWidth() > 1.0f) ow = element->GetOffsetWidth();
                    if (element->GetOffsetHeight() > 1.0f) oh = element->GetOffsetHeight();
                }
                m_drag.snapRects.push_back({other.x, other.y, ow, oh});
            }
        }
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
        m_drag.geometry.h = DashboardLayout::GraphHeight(std::max(1.0f, m_drag.startH + dy / scale));
        m_drag.element->SetProperty("height", std::to_string(static_cast<int>(std::lround(m_drag.geometry.h))) + "dp");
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
        if (auto* root = m_owner.Root("dashboard-root")) {
            Rml::Element* hovered = m_owner.m_context ? m_owner.m_context->GetElementAtPoint(Rml::Vector2f(mouseX, mouseY)) : nullptr;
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
            if (targetSlot != m_drag.dropTarget) {
                if (m_drag.dropTarget) m_drag.dropTarget->SetClass("drag-target", false);
                if (targetSlot) targetSlot->SetClass("drag-target", true);
                m_drag.dropTarget = targetSlot;
            }
        }
        return;
    }
    if (m_drag.kind == DragKind::OverlayWidget) {
        UpdateOverlayDockHover(event.GetParameter<float>("mouse_x", 0.0f), event.GetParameter<float>("mouse_y", 0.0f), m_drag.sourceContainerId);
        return;
    }
    if (m_drag.kind != DragKind::OverlayMove && m_drag.kind != DragKind::OverlayResize) return;
    const float dpi = SanitizedScale(m_owner.m_dpiScale);
    const float rmlScale = dpi * SanitizedUiScale(m_owner.m_config.ui_scale);
    const float mouseX = event.GetParameter<float>("mouse_x", 0.0f);
    const float mouseY = event.GetParameter<float>("mouse_y", 0.0f);
    const float dx = mouseX - m_drag.startMouseX;
    const float dy = mouseY - m_drag.startMouseY;
    const float screenWidth = static_cast<float>(m_owner.m_width);
    const float screenHeight = static_cast<float>(m_owner.m_height);
    const float moveMargin = 0.0f;
    const float resizeMargin = 24.0f * dpi;
    const float snap = 12.0f * dpi;

    auto it = std::find_if(m_owner.m_config.overlay_layout.containers.begin(), m_owner.m_config.overlay_layout.containers.end(), [&](const auto& c) { return c.id == m_drag.containerId; });
    if (it == m_owner.m_config.overlay_layout.containers.end()) return;

    struct SnapResult {
        float value;
        float guide;
        bool snapped;
    };
    const auto considerSnap = [&](float source, float candidate, float guide, SnapResult& result, float& bestDistance) {
        const float distance = std::abs(source - candidate);
        if (distance < bestDistance) {
            bestDistance = distance;
            result = {candidate, guide, true};
        }
    };

    SnapResult xSnap{0.0f, 0.0f, false};
    SnapResult ySnap{0.0f, 0.0f, false};
    if (m_drag.kind == DragKind::OverlayMove) {
        const float x = std::max(0.0f, m_drag.startX + dx);
        const float y = std::max(0.0f, m_drag.startY + dy);
        xSnap = {x, 0.0f, false};
        ySnap = {y, 0.0f, false};
        float bestX = snap;
        float bestY = snap;
        considerSnap(x, moveMargin, moveMargin, xSnap, bestX);
        considerSnap(x, screenWidth - moveMargin - m_drag.startW, screenWidth - moveMargin, xSnap, bestX);
        considerSnap(y, moveMargin, moveMargin, ySnap, bestY);
        considerSnap(y, screenHeight - moveMargin - m_drag.startH, screenHeight - moveMargin, ySnap, bestY);

        // Neighbour bounds were resolved once on mouse-down. Check candidates
        // directly so mouse motion does not allocate temporary vectors.
        for (const auto& other : m_drag.snapRects) {
            considerSnap(x, other.x, other.x, xSnap, bestX);
            considerSnap(x, other.x + other.w, other.x + other.w, xSnap, bestX);
            considerSnap(x, other.x - m_drag.startW, other.x, xSnap, bestX);
            considerSnap(x, other.x + other.w - m_drag.startW, other.x + other.w, xSnap, bestX);
            considerSnap(y, other.y, other.y, ySnap, bestY);
            considerSnap(y, other.y + other.h, other.y + other.h, ySnap, bestY);
            considerSnap(y, other.y - m_drag.startH, other.y, ySnap, bestY);
            considerSnap(y, other.y + other.h - m_drag.startH, other.y + other.h, ySnap, bestY);
        }
        m_drag.geometry.x = std::clamp(xSnap.value, 0.0f, std::max(0.0f, screenWidth - m_drag.startW));
        m_drag.geometry.y = std::clamp(ySnap.value, 0.0f, std::max(0.0f, screenHeight - m_drag.startH));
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
        considerSnap(right, screenWidth - resizeMargin, screenWidth - resizeMargin, rightSnap, bestRight);
        considerSnap(bottom, screenHeight - resizeMargin, screenHeight - resizeMargin, bottomSnap, bestBottom);
        for (const auto& other : m_drag.snapRects) {
            considerSnap(right, other.x, other.x, rightSnap, bestRight);
            considerSnap(right, other.x + other.w, other.x + other.w, rightSnap, bestRight);
            considerSnap(bottom, other.y, other.y, bottomSnap, bestBottom);
            considerSnap(bottom, other.y + other.h, other.y + other.h, bottomSnap, bestBottom);
        }
        if (rightSnap.snapped) xSnap = rightSnap;
        if (bottomSnap.snapped) ySnap = bottomSnap;
        const float snappedRight = rightSnap.snapped ? rightSnap.value : right;
        const float snappedBottom = bottomSnap.snapped ? bottomSnap.value : bottom;
        // Every value above is in rendered screen pixels; stored geometry is
        // design pixels at 100% text size, so divide the scale back out.
        const float uiScale = SanitizedUiScale(m_owner.m_config.ui_scale);
        m_drag.geometry.w = std::clamp(snappedRight - m_drag.geometry.x, minWidth, std::max(minWidth, screenWidth - resizeMargin - m_drag.geometry.x)) / uiScale;
        m_drag.geometry.h = std::clamp(snappedBottom - m_drag.geometry.y, minHeight, std::max(minHeight, screenHeight - resizeMargin - m_drag.geometry.y)) / uiScale;
    }

    const auto toDp = [rmlScale](float pixels) { return pixels / std::max(rmlScale, 0.5f); };
    if (m_drag.element) {
        m_drag.element->SetProperty("left", std::to_string(toDp(m_drag.geometry.x)) + "dp");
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
        if (xSnap.snapped) m_drag.guideX->SetProperty("left", std::to_string(toDp(xSnap.guide)) + "dp");
    }
    if (m_drag.guideY) {
        m_drag.guideY->SetProperty("display", ySnap.snapped ? "block" : "none");
        if (ySnap.snapped) m_drag.guideY->SetProperty("top", std::to_string(toDp(ySnap.guide)) + "dp");
    }
    if (m_drag.kind == DragKind::OverlayMove && m_drag.allowDock)
        UpdateOverlayDockHover(mouseX, mouseY, m_drag.containerId);
}

void RmlUiController::LayoutDrag::UpdateOverlayDockHover(float mouseX, float mouseY, const std::string& excludeId) {
    const float dpi = SanitizedScale(m_owner.m_dpiScale);
    const float rmlScale = dpi * SanitizedUiScale(m_owner.m_config.ui_scale);
    const auto toDp = [rmlScale](float pixels) { return pixels / std::max(rmlScale, 0.5f); };
    std::string hoverTargetId;
    bool dockAtTop = false;
    float dockX = 0.0f, dockY = 0.0f, dockW = 0.0f, dockH = 0.0f;
    for (const auto& other : m_owner.m_config.overlay_layout.containers) {
        if (other.id == excludeId) continue;
        const auto [width, height] = OverlayContainerSize(other, m_owner.m_dpiScale, &m_owner.m_config);
        if (mouseX >= other.x && mouseX <= other.x + width && mouseY >= other.y && mouseY <= other.y + height) {
            hoverTargetId = other.id;
            dockAtTop = mouseY < other.y + height * 0.25f;
            dockX = other.x;
            dockY = other.y;
            dockW = width;
            dockH = height;
            break;
        }
    }
    auto* overlayRoot = m_owner.Root("overlay-root");
    auto* hoverElem = (!hoverTargetId.empty() && overlayRoot) ? overlayRoot->QuerySelector(("[data-container='" + hoverTargetId + "']").c_str()) : nullptr;
    if (hoverElem && !hoverElem->IsVisible()) hoverElem = nullptr;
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
            m_drag.dockGuide->SetProperty("left", std::to_string(toDp(dockX)) + "dp");
            m_drag.dockGuide->SetProperty("top", std::to_string(toDp(dockAtTop ? dockY : dockY + dockH - 4.0f * dpi)) + "dp");
            m_drag.dockGuide->SetProperty("width", std::to_string(toDp(dockW)) + "dp");
        } else {
            m_drag.dockGuide->SetProperty("display", "none");
        }
    }
}

void RmlUiController::LayoutDrag::HandleMouseUp(Rml::Event& event) {
    if (m_drag.kind == DragKind::LayoutPreview) {
        if (event.GetParameter<int>("button", 0) != 0) return;
        UpdatePreviewDrag(event);
        FinishPreviewDrag(true);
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
    } else if (m_drag.kind == DragKind::DashboardWidget) {
        Rml::Element* element = m_owner.m_context ? m_owner.m_context->GetElementAtPoint(Rml::Vector2f(mouseX, mouseY)) : nullptr;
        if (!element) element = event.GetTargetElement();
        DashboardLayout::Zone targetZone = DashboardLayout::Zone::Left;
        int targetIndex = -1;
        bool found = false;

        Rml::Element* cur = element;
        while (cur) {
            const std::string dropIndex = Attribute(cur, "data-drop-index");
            const std::string zone = Attribute(cur, "data-zone");
            if (!zone.empty() && !dropIndex.empty()) {
                targetZone = ZoneFromDom(zone);
                targetIndex = std::max(0, std::atoi(dropIndex.c_str()));
                found = true;
                break;
            }
            const std::string widgetAttr = Attribute(cur, "data-widget");
            const std::string orderAttr = Attribute(cur, "data-order");
            if (!zone.empty() && !widgetAttr.empty() && !orderAttr.empty()) {
                targetZone = ZoneFromDom(zone);
                const int order = std::atoi(orderAttr.c_str());
                const float top = cur->GetAbsoluteTop();
                const float height = cur->GetOffsetHeight();
                targetIndex = (mouseY > top + height * 0.5f) ? (order + 1) : order;
                found = true;
                break;
            }
            if (!zone.empty() && !found) {
                targetZone = ZoneFromDom(zone);
                found = true;
            }
            cur = cur->GetParentNode();
        }

        if (found) {
            m_owner.MoveDashboardWidget(m_drag.widget, targetZone, targetIndex);
            Config::RequestSave();
        }
        m_owner.RebuildDashboard();
    } else if (m_drag.kind == DragKind::OverlayToolboxWidget || m_drag.kind == DragKind::OverlayWidget) {
        const bool fromToolbox = m_drag.kind == DragKind::OverlayToolboxWidget;
        const std::string sourceId = m_drag.sourceContainerId;
        std::string targetId;
        bool insertAtTop = false;
        bool overSource = false;
        for (const auto& container : m_owner.m_config.overlay_layout.containers) {
            const auto [width, height] = OverlayContainerSize(container, m_owner.m_dpiScale, &m_owner.m_config);
            const bool inside = mouseX >= container.x && mouseX <= container.x + width && mouseY >= container.y && mouseY <= container.y + height;
            if (!inside) continue;
            if (!fromToolbox && container.id == sourceId) {
                overSource = true;
                continue;
            }
            targetId = container.id;
            insertAtTop = mouseY < container.y + height * (fromToolbox ? 0.5f : 0.25f);
            break;
        }
        if (targetId.empty() && overSource) {
            m_drag = {};
            m_owner.m_pointerPressed = false;
            return;
        }

        const auto widget = m_drag.widget;
        Config::Update([=](ConfigData& c) {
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
                        it->widgets.erase(widgetIt);
                        removed = true;
                    }
                    if (it->widgets.empty()) containers.erase(it);
                    break;
                }
                if (!removed) return;
            }

            if (!targetId.empty()) {
                for (auto& target : containers) {
                    if (target.id != targetId) continue;
                    if (insertAtTop)
                        target.widgets.insert(target.widgets.begin(), widget);
                    else
                        target.widgets.push_back(widget);
                    target.w = 0.0f;
                    target.h = 0.0f;
                    OverlayLayout::Sanitize(c.overlay_layout);
                    return;
                }
            }
            OverlayLayout::ContainerConfig detached;
            detached.id = "container_" + std::to_string(GetTickCount64()) + "_" + std::to_string(static_cast<int>(widget));
            detached.x = std::max(0.0f, mouseX - 24.0f * SanitizedScale(m_owner.m_dpiScale));
            detached.y = std::max(0.0f, mouseY - 24.0f * SanitizedScale(m_owner.m_dpiScale));
            const auto [width, height] = OverlayWidgetDefaultSize(widget, m_owner.m_dpiScale);
            detached.w = width;
            detached.h = height;
            detached.widgets = {widget};
            containers.push_back(std::move(detached));
            OverlayLayout::Sanitize(c.overlay_layout);
        });
        m_owner.m_config = Config::Read();
        m_owner.RebuildOverlay();
    } else if (m_drag.kind == DragKind::OverlayMove || m_drag.kind == DragKind::OverlayResize) {
        auto layout = m_owner.m_config.overlay_layout;
        for (auto& container : layout.containers) {
            if (container.id != m_drag.containerId) continue;
            container.x = m_drag.geometry.x;
            container.y = m_drag.geometry.y;
            container.w = m_drag.geometry.w;
            container.h = m_drag.geometry.h;
            break;
        }
        if (m_drag.kind == DragKind::OverlayMove && m_drag.allowDock) {
            std::string targetId;
            bool dockAtTop = false;
            for (const auto& container : m_owner.m_config.overlay_layout.containers) {
                if (container.id == m_drag.containerId) continue;
                const auto [width, height] = OverlayContainerSize(container, m_owner.m_dpiScale, &m_owner.m_config);
                if (mouseX >= container.x && mouseX <= container.x + width && mouseY >= container.y && mouseY <= container.y + height) {
                    targetId = container.id;
                    // Match the legacy container docking preview: only the top
                    // quarter inserts above; the center and lower region stack
                    // the dragged container below the target.
                    dockAtTop = mouseY < container.y + height * 0.25f;
                    break;
                }
            }
            if (!targetId.empty()) {
                const std::string draggedId = m_drag.containerId;
                OverlayLayout::ContainerConfig dragged;
                bool found = false;
                for (auto it = layout.containers.begin(); it != layout.containers.end(); ++it) {
                    if (it->id == draggedId) {
                        dragged = *it;
                        layout.containers.erase(it);
                        found = true;
                        break;
                    }
                }
                if (found) {
                    for (auto& target : layout.containers) {
                        if (target.id != targetId) continue;
                        if (dockAtTop)
                            target.widgets.insert(target.widgets.begin(), dragged.widgets.begin(), dragged.widgets.end());
                        else
                            target.widgets.insert(target.widgets.end(), dragged.widgets.begin(), dragged.widgets.end());
                        target.w = 0.0f;
                        target.h = 0.0f;
                        break;
                    }
                    OverlayLayout::Sanitize(layout);
                }
            }
        }
        Config::Update([&](ConfigData& c) { c.overlay_layout = layout; });
        m_owner.m_config = Config::Read();
        m_owner.RebuildOverlay();
    }
    m_drag = {};
    m_owner.m_pointerPressed = false;
}
