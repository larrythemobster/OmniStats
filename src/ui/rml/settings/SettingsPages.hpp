#pragma once

#include <array>
#include <iosfwd>
#include <memory>
#include <optional>
#include <string_view>
#include <set>
#include <string>

#include "core/config/Config.hpp"
#include "core/pro/Entitlement.hpp"
#include "database/AutoBackup.hpp"
#include "network/api/DeviceAuthFlow.hpp"
#include "ui/rml/services/InputCaptureService.hpp"

class UiState;
struct DetailedStatsSummary;
struct RmlRenderSnapshot;
namespace Tournaments {
    struct ScheduleSnapshot;
}

namespace SettingsPages {
    std::string RenderGeneral(const ConfigData& config, int width, int height, float dpiScale, bool signedIn);
    std::string RenderBehavior(const ConfigData& config);
    std::string RenderLayoutPreset(const ConfigData& config);
    struct CardLegend {
        std::array<char, static_cast<size_t>(DashboardLayout::WidgetId::Tournaments) + 1> keys{};
        std::string bindings;
        bool keyHeld = false;
    };
    CardLegend RenderCardLegend(std::ostringstream& out, const ConfigData& config, bool signedIn, bool editable);
    std::string RenderLayoutMap(const ConfigData& config, const CardLegend& legend, int width, int height, float dpiScale, bool signedIn);
    std::string RenderStreaming(const ConfigData& config, int serverState, const EntitlementSnapshot& pro,
                                const std::set<std::string>& openGroups);
    std::string RenderSeasons(const ConfigData& config);
    std::string RenderFormatting(const ConfigData& config);
    enum class StatGroup { Session,
                           Ranks,
                           Details,
                           Roster };
    std::string OverlayBindings(const ConfigData& config);
    std::optional<DashboardLayout::WidgetId> FindCardByName(std::string_view query, bool dashboard);
    std::string RenderStatistics(const ConfigData& config, StatGroup group, bool showSessionFields);
    std::string RenderAppearance(const ConfigData& config, const std::string& editColorKey, float editColorHue, bool showAdvanced,
                                 bool pending, const std::string& nameDraft, const std::string& importDraft,
                                 const std::string& message, bool messageError, bool canUndo,
                                 const std::set<std::string>& openGroups, DashboardLayout::WidgetId cardTextWidget);
    std::string RenderCards(const ConfigData& config, bool showDetails, bool signedIn, int width, int height, float dpiScale);
    std::string RenderReminders(const ConfigData& config, bool signedIn, const Tournaments::ScheduleSnapshot& tournaments);
    std::string RenderAccounts(const ConfigData& config, const AccountStatusSnapshot& accountStatus, bool showFallback, bool pro);
    std::string RenderPro(const EntitlementSnapshot& pro, bool signedIn);
    std::string RenderReplays(const ConfigData& config, const std::string& pendingToken, bool showToken,
                              const std::shared_ptr<UiState>& state, BindCaptureTarget bindCaptureTarget,
                              const std::set<std::string>& openGroups);
    std::string RenderTroubleshooting(const ConfigData& config, const std::shared_ptr<UiState>& state, const std::string& statsApiPathError, bool showPath);
    std::string BackupDescription(const database::AutoBackup::Entry& backup);
    std::string RenderData(const ConfigData& config, const DetailedStatsSummary* summary, bool busy,
                           const std::optional<std::vector<database::AutoBackup::Entry>>& backups);
    std::string RenderShortcuts(const ConfigData& config, const std::shared_ptr<UiState>& state, BindCaptureTarget bindCaptureTarget, bool showController);
    std::string RenderRanks(const ConfigData& config, const RmlRenderSnapshot& snap);
}
