#pragma once
#include <cstdint>
#include <optional>
#include <map>
#include <string>
#include <string_view>
#include <vector>
#include "ui/config/DashboardLayoutConfig.hpp"

struct LiveMatchSnapshot;

namespace OverlayLayout {

    inline constexpr int kMinVisibilitySeconds = 1;
    inline constexpr int kMaxVisibilitySeconds = 30;
    inline constexpr int kDefaultVisibilitySeconds = 8;
    inline constexpr int kCurrentLayoutVersion = 5;

    struct ContainerConfig {
        struct Visibility {
            enum Mode {
                KeyHeld = 0,
                AlwaysInMatch = 1,
                AfterEvent = 2,
                MenusOnly = 3,
                Always = 4
            };
            enum Event {
                MatchStart = 0,
                FirstCountdown = 1,
                Countdown = 2,
                Goal = 3,
                MatchEnd = 4,
                Podium = 5
            };

            Mode mode = KeyHeld;
            Event event = FirstCountdown;
            int seconds = kDefaultVisibilitySeconds;
            bool alsoWhileKeyHeld = true;
            bool hideDuringReplay = false;

            bool operator==(const Visibility&) const = default;
        };

        std::string id;
        float x = 0.0f;
        float y = 0.0f;
        float w = 0.0f;
        float h = 0.0f;
        std::vector<DashboardLayout::WidgetId> widgets;
        Visibility visibility{};
        bool alignRight = false;
        bool alignBottom = false;
        bool userPositioned = false;

        void SetPosition(float left, float top) {
            x = left;
            y = top;
            userPositioned = true;
        }
    };

    using Visibility = ContainerConfig::Visibility;
    using VisibilityMode = ContainerConfig::Visibility::Mode;
    using VisibilityEvent = ContainerConfig::Visibility::Event;

    struct VisibilityTimestamps {
        int64_t matchStartMs = 0;
        int64_t firstCountdownMs = 0;
        int64_t countdownMs = 0;
        int64_t goalMs = 0;
        int64_t matchEndMs = 0;
        int64_t podiumMs = 0;

        bool operator==(const VisibilityTimestamps&) const = default;
    };

    struct VisibilityState {
        VisibilityTimestamps timestamps{};
        bool keyHeld = false;
        bool inMatch = false;
        bool inReplay = false;
        bool inMenus = true;
        bool editMode = false;

        bool operator==(const VisibilityState&) const = default;
    };

    struct LayoutConfig {
        int version = 1;
        bool toolboxOpen = false;
        std::vector<ContainerConfig> containers;
        std::vector<DashboardLayout::WidgetId> disabledWidgets;
        std::map<DashboardLayout::WidgetId, ContainerConfig::Visibility> widgetVisibility;
    };

    LayoutConfig DefaultOverlayLayout();
    void Sanitize(ContainerConfig::Visibility& visibility);
    void Sanitize(LayoutConfig& layout);

    const char* ToConfigString(VisibilityMode mode) noexcept;
    const char* ToConfigString(VisibilityEvent event) noexcept;
    VisibilityMode VisibilityModeFromConfigString(std::string_view value) noexcept;
    VisibilityEvent VisibilityEventFromConfigString(std::string_view value) noexcept;

    VisibilityState SnapshotVisibilityState(const LiveMatchSnapshot& match, bool keyHeld, bool editMode) noexcept;
    Visibility GetWidgetVisibility(const LayoutConfig& layout, DashboardLayout::WidgetId widget);
    bool IsVisibilityActive(const Visibility& vis, const VisibilityState& state, int64_t nowMs) noexcept;
    std::optional<int64_t> NextVisibilityChangeMs(const Visibility& vis,
                                                  const VisibilityState& state,
                                                  int64_t nowMs) noexcept;
    bool ContainerVisible(const ContainerConfig& config, const VisibilityState& state, int64_t nowMs) noexcept;
    std::optional<int64_t> NextVisibilityChangeMs(const ContainerConfig& config,
                                                  const VisibilityState& state,
                                                  int64_t nowMs) noexcept;
    std::optional<int64_t> NextVisibilityChangeMs(const LayoutConfig& layout,
                                                  const VisibilityState& state,
                                                  int64_t nowMs) noexcept;

} // namespace OverlayLayout
