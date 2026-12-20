#include "ui/rml/RmlUiPch.hpp"
#include "ui/rml/controller/RmlUiController.hpp"
#include "ui/rml/settings/SettingsPages.hpp"
#include <shobjidl.h>
#include <commdlg.h>

#include "core/config/AppVersion.hpp"
#include "utils/Storage.hpp"
#include "core/config/StatsApiConfig.hpp"
#include "database/DatabaseManager.hpp"
#include "ui/UiState.hpp"
#include "network/ExternalUpdaterLauncher.hpp"
#include <string>
#include "ui/Formatting.hpp"
#include "ui/window/KeyNames.hpp"
#include "ui/rml/backend/RmlInputWin32.hpp"
#include "ui/rml/widgets/RmlMmrGraphLines.hpp"

#include "ui/rml/controller/RmlUiHelpers.hpp"

using namespace RmlUiDetail;

std::string SettingsPages::RenderData(const ConfigData& config, const DetailedStatsSummary* summary, bool busy) {
    const std::string detailedSummary =
        (summary && summary->matchCount > 0 && !summary->sinceDate.empty())
            ? ("Detailed stats recorded since " + summary->sinceDate + " · " + std::to_string(summary->matchCount) + " matches")
            : "Detailed stats not yet recorded";

    std::ostringstream out;
    out << SectionStart("Privacy and diagnostics")
        << "<div class='setting-help section-help'>Startup diagnostics are required after accepting the privacy notice. Match data and player names are not included.</div>"
        << ToggleControl("crash_reports_enabled", "Upload crash reports", "Pending minidumps are sent on the next startup.", config.crash_reports_enabled)
        << ToggleControl("optin_summaries", "Share match summaries for rank comparisons",
                         "Sends per-match numbers (boost, speed, touches, kickoffs, result, playlist and rank group) for ranked 1v1, 2v2 and 3v3 under a "
                         "random ID. No names or other players' IDs. Kept for 180 days. In return you see how you compare with players at your rank.",
                         config.optin_summaries)
        << SectionEnd();
    out << SectionStart("Local data")
        << ActionRow("Match history", detailedSummary, Button("open-data-folder", "Open folder", "ghost"))
        << "<div class='setting-path mono'>" << Escape(Storage::GetDataDirectory()) << "</div>"
        << ActionRow("Export matches", "CSV and JSON with events, player names and IDs. These files cannot be merged.",
                     Button("export-matches", "Export matches", "ghost", busy))
        << ActionRow("Full export", "Also includes sessions, tracked accounts, private notes, tags and replay paths.",
                     Button("export-data", "Export all", "ghost", busy))
        << ActionRow("Database backup", "Saves a private copy of omnistats.db. To restore on a new PC, close OmniStats and place the copy in its empty data folder.",
                     Button("backup-database", "Back up", "ghost", busy))
        << ActionRow("Merge another database", "Import matches from an older omnistats.db, such as a backup or another PC. Duplicates are skipped.",
                     Button("merge-database", "Merge", "ghost", busy))
        << ActionRow("Delete history and identity", "Removes local match history and the saved account identity. Settings, service tokens, and tracked accounts are kept.",
                     Button("delete-history", "Delete", "danger", busy))
        << SectionEnd();
    return out.str();
}
