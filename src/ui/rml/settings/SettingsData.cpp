#include "ui/rml/RmlUiPch.hpp"
#include "ui/rml/controller/RmlUiController.hpp"
#include "ui/rml/settings/SettingsPages.hpp"
#include "database/AutoBackup.hpp"
#include "database/DatabaseManager.hpp"
#include "ui/rml/controller/RmlUiHelpers.hpp"

#include <ctime>
#include <format>
#include <sstream>
#include <string>

using namespace RmlUiDetail;

std::string SettingsPages::BackupDescription(const database::AutoBackup::Entry& backup) {
    const auto when = static_cast<std::time_t>(backup.createdAtUnix);
    std::tm local{};
    localtime_s(&local, &when);
    char date[64]{};
    std::strftime(date, sizeof(date), "%d %b %Y, %H:%M", &local);
    const auto size = backup.bytes < 1048576 ? std::format("{:.1f} KB", backup.bytes / 1024.0)
                                             : std::format("{:.1f} MB", backup.bytes / 1048576.0);
    return std::format("{} · {} · {}", date, backup.replaced ? "Before a restore" : "Weekly backup", size);
}

std::string SettingsPages::RenderData(const ConfigData& config, const DetailedStatsSummary* summary, bool busy,
                                      const std::optional<std::vector<database::AutoBackup::Entry>>& backups) {
    const std::string detailedSummary =
        (summary && summary->matchCount > 0 && !summary->sinceDate.empty())
            ? ("Detailed stats recorded since " + summary->sinceDate + " · " + std::to_string(summary->matchCount) + (summary->matchCount == 1 ? " match" : " matches"))
            : "Detailed stats not yet recorded";

    std::ostringstream out;
    out << SectionStart("What OmniStats sends")
        << "<div class='setting-help section-help'>After you accept the privacy notice, required startup diagnostics include the app version, a random install ID and feature settings. No names or match data. Crash reports and match sharing are optional.</div>"
        << ToggleControl("crash_reports_enabled", "Upload crash reports", "At next startup, OmniStats sends pending crash dumps. They can contain process memory.", config.crash_reports_enabled)
        << ToggleControl("optin_summaries", "Share match summaries for rank comparisons",
                         "For ranked 1v1, 2v2 and 3v3, OmniStats sends boost, speed, touches, kickoffs, result, playlist and rank group with a random install ID and a hashed match ID. "
                         "No names or other players' IDs. We delete summaries after 180 days.",
                         config.optin_summaries)
        << SectionEnd();
    out << SectionStart("Files on this PC")
        << ActionRow("Match history", detailedSummary, Button("open-data-folder", "Open folder", "ghost"))
        << ActionRow("Match export", "CSV and JSON include events, player names and IDs. You can't merge these files.",
                     Button("export-matches", "Export matches", "ghost", busy))
        << ActionRow("Full export", "Adds sessions, tracked accounts, private notes, tags, replay paths and upload links.",
                     Button("export-data", "Export all", "ghost", busy))
        << ActionRow("Database backup", "Keep this copy of omnistats.db private. To restore on a new PC, close OmniStats and put the copy in its empty data folder.",
                     Button("backup-database", "Back up", "ghost", busy))
        << ActionRow("Merge another database", "Import matches from a backup or another PC's omnistats.db. OmniStats skips duplicates.",
                     Button("merge-database", "Choose database...", "ghost", busy))
        << SectionEnd();
    out << SectionStart("Automatic backups")
        << ToggleControl("auto_backups", "Back up match history every week", "OmniStats keeps the last four weekly backups on this PC.", config.auto_backups);
    if (!backups) {
        out << "<div class='setting-help section-help'>Looking for backups...</div>";
    } else if (backups->empty()) {
        out << "<div class='setting-help section-help'>No backups found. OmniStats checks for one each time it starts.</div>";
    } else {
        for (const auto& backup : *backups) {
            out << ActionRow(BackupDescription(backup), backup.name,
                             "<button class='ghost' data-action='restore-backup' data-file='" + Escape(backup.name) + "'" + (busy ? " disabled='disabled'" : "") + ">Restore...</button>");
        }
    }
    out << SectionEnd();
    out << SectionStart("Delete history on this PC")
        << "<div class='setting-help section-help'>Review the records and automatic copies that will be deleted. This won't erase all personal data or delete your online account.</div>"
        << Button("delete-history", "Review deletion...", "danger", busy)
        << SectionEnd();
    return out.str();
}
