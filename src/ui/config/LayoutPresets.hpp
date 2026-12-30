#pragma once

#include "ui/config/DashboardLayoutConfig.hpp"
#include <array>
#include <cstddef>
#include <memory>
#include <optional>
#include <string_view>

struct ConfigData;
namespace OverlayLayout {
    struct ContainerConfig;
}

namespace LayoutPresets {
    enum class Mode : size_t { Custom,
                               Competitive,
                               Analyst,
                               Streamer,
                               Minimal };

    struct Choice {
        const char* key;
        const char* label;
    };
    inline constexpr std::array kChoices{
        Choice{"custom", "Custom"},
        Choice{"competitive", "Competitive"},
        Choice{"analyst", "Analyst"},
        Choice{"streamer", "Streamer"},
        Choice{"minimal", "Minimal"}};

    constexpr std::optional<Mode> Parse(std::string_view key) {
        for (size_t i = 0; i < kChoices.size(); ++i)
            if (key == kChoices[i].key) return static_cast<Mode>(i);
        return std::nullopt;
    }

    // Only inactive layouts live here. Config reads share their immutable snapshots.
    template <typename Layout>
    struct Profiles {
        Mode active = Mode::Custom;
        std::array<std::shared_ptr<const Layout>, kChoices.size()> saved;
    };

    template <typename Layout>
    Mode Active(const std::shared_ptr<const Profiles<Layout>>& profiles) {
        return profiles ? profiles->active : Mode::Custom;
    }

    enum class OverlayPage { Both,
                             Roster,
                             Details };
    bool AutoFit(const ConfigData& config, const OverlayLayout::ContainerConfig& card);
    OverlayPage PageFor(const ConfigData& config, DashboardLayout::WidgetId widget);

    Mode Active(const ConfigData& config, bool dashboard);
    std::string_view Current(const ConfigData& config);
    bool HidesWidget(const ConfigData& config, DashboardLayout::WidgetId widget, bool dashboard);
    bool Apply(ConfigData& config, std::string_view key, float width, float height, float dpiScale = 1.0f);
    void Reset(ConfigData& config, bool dashboard, float width, float height, float dpiScale = 1.0f);
}
